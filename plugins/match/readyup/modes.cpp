#include "readyup/modes.h"
#include "readyup/text.h"

#include "readyup/coach.h"
#include "readyup/scrim_flow.h"
#include "readyup/server_settings.h"

#include "readyup/map_names.h"
#include "readyup/demo_recorder.h"
#include "readyup/match_end.h"
#include "readyup/match_stats.h"
#include "readyup/ready_hud.h"

#include "readyup/engine.h"
#include "readyup/esports.h"
#include "readyup/golive_card.h"
#include "readyup/welcome.h"
#include "readyup/config.h"
#include "readyup/cvar_snapshot.h"
#include "readyup/match_events.h"
#include "readyup/match_features.h"
#include "readyup/match_recovery.h"
#include "readyup/match_signals.h"
#include "readyup/game_timers.h"
#include "readyup/knife_tracker.h"
#include "readyup/logging.h"
#include "readyup/match_rules.h"
#include "readyup/fleet_bridge.h"
#include "readyup/match_settings.h"
#include "readyup/match_state.h"
#include "readyup/match_status.h"
#include "readyup/pause_state.h"
#include "readyup/admin_check.h"
#include "readyup/mat_admins.h"
#include "readyup/persisted_match_state.h"
#include "readyup/players.h"
#include "readyup/round_restore.h"
#include "readyup/mode_cvars.h"
#include "readyup/simulation.h"
#include "readyup/team_lock.h"
#include "readyup/status_snapshot.h"
#include "readyup/warmup_clock.h"
#include "readyup/warmup_spawn.h"
#include "readyup/weapon_cleanup.h"
#include "readyup/webhook.h"
#include "readyup/wingman.h"
#include "readyup/host.h"
#include "readyup/hud_screens.h"
#include "readyup/practice_iface.h"
#include "readyup/whitelist_iface.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstring>
#include <random>
#include <unordered_set>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>


namespace {
// readyup.practice.v1 dry_run: a .dryrun round is under way (the practice plugin).
bool PracticeDryRun() {
  const ru_api* a = readyup::host::Api();
  if (!a) return false;
  const auto* p = static_cast<const ru_practice_v1*>(a->get_interface(a->self, RU_PRACTICE_IFACE_NAME, 1));
  return p && RU_API_HAS(p, dry_run) && p->dry_run && p->dry_run() == 1;
}
// readyup.whitelist.v1 is_guest: a player another plugin lets in (tv.so's casters,
// docs/design/tv-plugin.md). They join as spectators, like the match's own `spectators`.
bool WhitelistGuest(uint64_t steamid64) {
  const ru_api* a = readyup::host::Api();
  if (!a || steamid64 == 0) return false;
  const auto* w = static_cast<const ru_whitelist_v1*>(a->get_interface(a->self, RU_WHITELIST_IFACE_NAME, 1));
  return w && RU_API_HAS(w, is_guest) && w->is_guest && w->is_guest(steamid64) == 1;
}
}  // namespace

namespace readyup {
namespace {

struct State {
  std::mutex mu;
  // Boot in idle. With no match loaded, the scrim flow (scrim_flow.cpp) moves
  // idle -> scrim_warmup as soon as a human joins CT/T; a match load moves
  // straight to match_warmup.
  ReadyUpMode mode = ReadyUpMode::Idle;

  bool warmupEnabled = true;
  std::string warmupHtml;
  // Optional: exec mode cfg files (MatchZy-style).
  // Default OFF so Ready Up uses its built-in (custom) warmup that doesn't rely
  // on CS2's engine warmup and can suppress round termination.
  bool cfgExecEnabled = false;
  // Run once per idle entry (avoid spamming `exec` every tick).
  bool idleCfgExecuted = false;
  // Idle as a waiting room (scrim_auto on): rounds cannot end, so the first player taking a bot's
  // place does not hand the other side a round before scrim warmup starts. -1 = not sent yet.
  int idleIgnoreWinSent = -1;
  // The bot_quota MaybeFillScrimBotsLocked last sent (-1 = none since the map loaded).
  int scrimBotQuotaSent = -1;
  // When ApplyScrimWarmupRulesLocked last ran: its mp_restartgame 1 restarts the round a second later.
  std::chrono::steady_clock::time_point scrimRulesAt{};
  bool warmupRespawn = true;
  bool warmupIgnoreWin = true;
  int warmupRoundTimeMinutes = 60;
  int warmupStartMoney = 16000;
  int warmupMaxMoney = 16000;
  bool warmupBuyAnywhere = true;
  bool warmupInfiniteAmmo = true;

  // steamid64 -> ready
  std::unordered_map<uint64_t, bool> ready;

  // rate limit: steamid64 -> last send time
  std::unordered_map<uint64_t, std::chrono::steady_clock::time_point> lastUi;

  // rate limit: steamid64 -> last kick time (whitelist enforcement)
  std::unordered_map<uint64_t, std::chrono::steady_clock::time_point> lastKick;

  // rate limit: steamid64 -> last forced jointeam time (roster enforcement)
  std::unordered_map<uint64_t, std::chrono::steady_clock::time_point> lastForceJoin;

  // One-time / rate-limited user-facing chat prompts.
  bool matchLoadedChatSent = false;
  std::chrono::steady_clock::time_point lastNotReadyChat{};

  // Track current map so cfg baselines are re-executed on map changes (MatchZy behavior).
  std::string lastSeenMap;
  std::string mapBefore;  // the same, but a map start does not forget it

  // Best-effort warmup rules + transition into live.
  bool warmupRulesApplied = false;
  bool startTriggered = false;
  ReadyCountdown startSoon;  // RequestMatchStart: started by hand, ready or not
  bool startSoonForce = false, startSoonKnife = false, startSoonAdmin = false;
  ReadyCountdown readyCountdown;  // everyone is ready: a few seconds to take it back
  bool liveRulesAgain = false;  // a forced start: the live rules once more at its first round start
  std::chrono::steady_clock::time_point lastGateCmd{};
  // Players who joined a team in match warmup and have not been seen alive yet.
  WarmupSpawns warmupSpawns;

  // Boot-time recovery gate (pause + wait for ready) for mid-match restart.
  bool recoveryGate = false;

  // Lifecycle webhook idempotency.
  int lifecycleMapNumber = 0;
  bool warmupEndedSent = false;
  bool goingLiveSent = false;

  // External mode (SetModeExternal): the owning plugin mode's name.
  std::string externalName;
  // An external mode was on since the last match load: it may have changed game_type /
  // game_mode (the deathmatch plugin does), so the next match load puts competitive back.
  bool externalTouchedGameMode = false;
  // A wingman match load switched CS2 to game_mode 2: back to competitive once the server is idle
  // (it takes effect on the next map load).
  bool wingmanGameMode = false;

  // Practice mode rules.
  bool practiceRulesApplied = false;
  bool practiceResetPending = false;

  // Demo recording (per map).
  bool demoRecording = false;
  int demoMapNumber = 0;
  std::string demoName;

  // Map result idempotency.
  int mapResultEmittedForMapNumber = 0;

  // Series score (maps won), maintained by RU while match is loaded.
  int seriesWinsTeam1 = 0;
  int seriesWinsTeam2 = 0;

  // Knife decider state (per map).
  int knifeMapNumber = 0;
  bool knifeRulesApplied = false;
  bool knifeStartedSent = false;
  bool knifeEndedSent = false;
  WebhookTeam knifeWinner = WebhookTeam::Unknown;
  bool knifeAwaitingPick = false;
  std::chrono::steady_clock::time_point knifePickDeadline{};
  // The knife round ended and the winner is known, but the pick only opens with the next round:
  // picking during the round's end let the side swap clash with CS2's own round restart (Sivert,
  // 2026-11-26). knifePickSeconds / knifePickBotsOnly: the window, set at the end.
  bool knifePickWaiting = false;
  int knifePickSeconds = 0;
  bool knifePickBotsOnly = false;
  std::chrono::steady_clock::time_point knifeEndedAt{};
  KnifePhase knifePhase = KnifePhase::None;
  std::chrono::steady_clock::time_point knifeTriggeredAt{};
  int knifeWinnerCs = 0;
  std::string knifeReasonShort;
  bool knifeReminderSent = false;
  // mp_logdetail 3 was set for the knife round (reset to 0 afterwards).
  bool knifeLogdetailSet = false;

  // Admin-set `ru_warmup_message_html` (shown as a footer in the ready HUD).
  bool warmupHtmlCustom = false;

  // Last time CS2's native warmup was ended in reaction to Warmup_Start.
  std::chrono::steady_clock::time_point lastNativeWarmupEnd{};
};

State& St() {
  static State st;
  if (st.warmupHtml.empty()) {
    st.warmupHtml = "<b><font color='yellow'>Ready Up</font></b><br>"
                    "You are not ready yet.<br>"
                    "Type <b>.r</b> to ready up.";
  }
  return st;
}

static const char* ModeToString(ReadyUpMode m) {
  switch (m) {
    case ReadyUpMode::Idle: return "idle";
    case ReadyUpMode::Practice: return "practice";
    case ReadyUpMode::MatchWarmup: return "match_warmup";
    case ReadyUpMode::MatchKnife: return "match_knife";
    case ReadyUpMode::MatchLive: return "match_live";
    case ReadyUpMode::Postgame: return "postgame";
    case ReadyUpMode::ScrimWarmup: return "scrim_warmup";
    case ReadyUpMode::External: return "external";
    default: return "unknown";
  }
}

static bool IsKnifeForMap(const WebhookMatchContext& ctx, int mapNumber) {
  if (mapNumber <= 0) return false;
  const size_t idx = static_cast<size_t>(mapNumber - 1);
  if (idx >= ctx.map_sides.size()) return false;
  if (ctx.map_sides[idx] != "knife") return false;
  // Knife feature off (log listener / command buffer missing): the map goes live with default
  // sides instead of waiting in warmup for a knife round that cannot be run.
  return FeatureEnabled(Feature::Knife);
}

static void ResetKnifeStateForMapLocked(State& st, int mapNumber) {
  st.knifeMapNumber = mapNumber;
  st.knifeRulesApplied = false;
  st.knifeStartedSent = false;
  st.knifeEndedSent = false;
  st.knifeWinner = WebhookTeam::Unknown;
  st.knifePickWaiting = false;
  st.knifePickSeconds = 0;
  st.knifePickBotsOnly = false;
  st.knifeEndedAt = {};
  st.knifeAwaitingPick = false;
  st.knifePickDeadline = {};
  st.knifePhase = KnifePhase::None;
  st.knifeTriggeredAt = {};
  st.knifeWinnerCs = 0;
  st.knifeReasonShort.clear();
  st.knifeReminderSent = false;
  KnifeTrackerReset(/*active=*/false);
  if (st.knifeLogdetailSet) {
    (void)EnqueueServerCommand("mp_logdetail 0");
    st.knifeLogdetailSet = false;
  }
}

static const char* CsSideName(int cs) {
  return cs == 3 ? "CT" : cs == 2 ? "T" : "?";
}

// Knife winner display name: team name for real matches, the side for scrims.
static std::string KnifeWinnerNameLocked(const State& st, const WebhookMatchContext& ctx) {
  if (ctx.slug == "scrim") return CsSideName(st.knifeWinnerCs);
  const std::string& n = (st.knifeWinner == WebhookTeam::Team2) ? ctx.team2_name : ctx.team1_name;
  return n.empty() ? std::string(CsSideName(st.knifeWinnerCs)) : n;
}

// Forward declarations (defined later in this file).
static void ApplyWarmupRulesLocked(State& st);
static void AppendTeamNameCmds(std::vector<std::string>* cmds);
static bool AllRosterReadyAndConnectedLocked(State& st, const WebhookMatchContext& ctx);
static void ApplyMatchCvarsLocked(const WebhookMatchContext& ctx);
static void FinishMapLocked(State& st, const WebhookMatchContext& ctx, int map_number, const std::string& map,
                            int team1_score, int team2_score, const char* winner, bool forfeit);

// Knife-round rules. knife.cfg is the baseline; the overrides undo what
// Ready Up's (emulated) warmup set and knife.cfg does not touch, so the round
// can actually end and nobody keeps a gun. mp_logdetail 3 adds `attacked`
// log lines (with the victim's remaining health) for the time-out tiebreak.
// Commands that must win over a phase's built-in lines (and over CS2 game mode cfgs a phase execs)
// go out this much later, well before the mp_restartgame 1 that follows.
constexpr double kAfterCfgSeconds = 0.25;

static void EnqueueAfterCfg(std::vector<std::string> cmds) {
  if (cmds.empty()) return;
  ScheduleOnGameThread(kAfterCfgSeconds, [cmds = std::move(cmds)]() {
    for (const auto& c : cmds) (void)EnqueueServerCommand(c.c_str());
  });
}

static bool IsSafeConvarValue(const std::string& s);

// A phase's built-in commands (phase_cvars.h). A line whose cvar the match config sets is left out:
// ApplyMatchCvarsLocked sends the platform's value instead. That runs at go-live, so a phase before
// it (the knife round) asks for the platform's value here (matchValueForOwned): left out, the
// warmup's value stayed, and a match that set mp_roundtime got a 60-minute knife round that
// bots never ended (live test, 2026-12-07).
static bool ApplyPhase(const phase_cvars::Phase& phase, bool matchValueForOwned = false) {
  const auto ctx = WebhookGetMatchContext();
  bool any = false;
  for (size_t i = 0; i < phase.count; ++i) {
    const std::string line = phase.lines[i];
    const std::string name = line.substr(0, line.find(' '));
    if (ctx) {
      const auto owned = ctx->cvars.find(name);
      if (owned != ctx->cvars.end()) {
        if (matchValueForOwned && IsSafeConvarValue(owned->second)) {
          if (EnqueueServerCommand((name + " " + owned->second).c_str())) any = true;
        }
        continue;
      }
    }
    if (EnqueueServerCommand(line.c_str())) any = true;
  }
  Debug("modes: applied %s (%zu lines)\n", phase.name, phase.count);
  return any;
}

// Server setting scrim_bots_per_team (for testing alone, Sivert 2026-12-11: "me with 4 bots vs 5"):
// a scrim, warmup to the last round, has that many on each side, bots making up the rest. In
// bot_quota_mode normal the quota is the bot count, so it follows the players on CT/T: one joins,
// a bot goes. Only the quota: the engine adds and removes the bots, GOTV stays.
static void MaybeFillScrimBotsLocked(State& st) {
  const int perTeam = settings::Int("scrim_bots_per_team");
  bool scrim = st.mode == ReadyUpMode::ScrimWarmup;
  if (!scrim && (st.mode == ReadyUpMode::MatchKnife || st.mode == ReadyUpMode::MatchLive)) {
    const auto ctx = WebhookGetMatchContext();
    scrim = ctx && ctx->slug == "scrim";
  }
  if (perTeam <= 0 || !scrim) return;
  // Not until the warmup's round restart is over: eight bots that joined in the restart's tick
  // crashed the joining player's game (CopyExistingEntity: missing client entity, 2026-12-11).
  if (st.mode == ReadyUpMode::ScrimWarmup &&
      (!st.warmupRulesApplied || std::chrono::steady_clock::now() - st.scrimRulesAt < std::chrono::seconds(4))) {
    return;
  }
  int humans = 0;
  for (const auto& h : ListHumans()) {
    if (h.team == 2 || h.team == 3) ++humans;
  }
  const int want = std::max(0, 2 * perTeam - humans);
  if (want == st.scrimBotQuotaSent) return;
  if (EnqueueServerCommand(("bot_quota " + std::to_string(want)).c_str())) st.scrimBotQuotaSent = want;
}

static bool AnyHumanOnCtOrT() {
  for (const auto& h : ListHumans()) {
    if (h.team == 2 || h.team == 3) return true;
  }
  return false;
}

static void ApplyKnifeRulesLocked(State& st) {
  bool any = false;
  KeepRoundOpenUntilRestart(1);
  if (ApplyPhase(phase_cvars::kKnifePhase, /*matchValueForOwned=*/true)) any = true;
  // Dev flags (dev_bots_ready / dev_bots_scrim) or a simulated match with nobody human on CT/T:
  // bots do not knife each other, so the round would run knife.cfg's full 1:55 to a time-out.
  // Cut it to 30s. live.cfg (and match cvars) set the real round time before going live.
  const bool simulated = SimulationActive();
  if ((DevBotsReadyEnabled() || DevBotsScrimEnabled() || simulated) && !AnyHumanOnCtOrT()) {
    EnqueueAfterCfg({"mp_roundtime 0.5", "mp_roundtime_defuse 0.5", "mp_roundtime_hostage 0.5"});
    PrintLine(simulated ? "knife: simulation and no humans on CT/T - knife round time 0.5 min (bots do not knife)."
                        : "knife: dev flag on and no humans on CT/T - knife round time 0.5 min (bots do not knife).");
  }
  const char* cmds[] = {
      "mp_warmup_pausetimer 0",
      "mp_ignore_round_win_conditions 0",
      "mp_respawn_on_death_ct 0",
      "mp_respawn_on_death_t 0",
      "mp_buy_anywhere 0",
      "mp_respawn_immunitytime 0",
      "mp_buy_during_immunity 0",
      "mp_buytime 0",
      "mp_startmoney 0",
      "mp_maxmoney 0",
      "mp_give_player_c4 0",
      "mp_ct_default_primary \"\"",
      "mp_t_default_primary \"\"",
      "mp_ct_default_secondary \"\"",
      "mp_t_default_secondary \"\"",
      "mp_ct_default_grenades \"\"",
      "mp_t_default_grenades \"\"",
      "mp_ct_default_melee weapon_knife",
      "mp_t_default_melee weapon_knife",
      "mp_team_intro_time 0",
      "mp_logdetail 3",
      "mp_warmup_end",
      "mp_restartgame 1",
  };
  for (const char* c : cmds) {
    if (EnqueueServerCommand(c)) any = true;
  }
  if (any) {
    st.knifeRulesApplied = true;
    st.knifeLogdetailSet = true;
  }
}

static bool StartKnifeLocked(State& st, const WebhookMatchContext& ctx) {
  if (st.mode != ReadyUpMode::MatchWarmup) return false;
  if (!FeatureEnabled(Feature::Knife)) return false;  // callers go live without a knife round
  const auto ms = MatchStateGet();
  const int mapNumber = ms.map_number <= 0 ? 1 : ms.map_number;
  ResetKnifeStateForMapLocked(st, mapNumber);

  const auto now = std::chrono::steady_clock::now();
  st.mode = ReadyUpMode::MatchKnife;
  st.startTriggered = false;
  st.lastUi.clear();
  st.lastGateCmd = now;
  ApplyKnifeRulesLocked(st);
  if (!st.knifeRulesApplied) {
    // Command buffer not ready; stay in warmup and retry on a later tick.
    st.mode = ReadyUpMode::MatchWarmup;
    return false;
  }
  st.knifePhase = KnifePhase::Starting;
  st.knifeTriggeredAt = now;
  WebhookSetHeartbeatStatus("warmup");
  Print("knife: starting knife round (map %d, match %s) - exec knife.cfg + mp_restartgame 1\n", mapNumber,
        ctx.slug.empty() ? "?" : ctx.slug.c_str());
  if (!HudReplacesChat()) text::ChatAll("knife.after_restart");
  return true;
}

static long long SteadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// The match warmup's own start: true once everyone has been ready for the whole countdown.
// Somebody un-readies or leaves: it stops, and starts over when everyone is ready again.
static bool ReadyToStartLocked(State& st, const WebhookMatchContext& ctx, bool knife) {
  if (!AllRosterReadyAndConnectedLocked(st, ctx)) {
    if (st.readyCountdown.Cancel()) {
      Print("match: countdown stopped, not everyone is ready\n");
      st.lastUi.clear();
    }
    return false;
  }
  const bool first = !st.readyCountdown.Active();
  // valve: GOTV must be up before the match starts (esports.h). Asked once, before the countdown.
  if (first && !EsportsGoLiveAllowed(/*forced=*/false)) {
    st.lastGateCmd = std::chrono::steady_clock::now();
    return false;
  }
  const long long unixMs =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  const long long now = SteadyMs();
  const bool go = st.readyCountdown.Step(now, ctx.auto_start_at_ms > 0 ? ctx.auto_start_at_ms - unixMs : 0);
  if (first) {
    const int secs = static_cast<int>((st.readyCountdown.MsLeft(now) + 999) / 1000);
    Print("match: everyone is ready; %s in %ds\n", knife ? "knife round" : "going live", secs);
    st.lastUi.clear();
    if (!HudReplacesChat()) {
      int ready = 0;
      for (const auto& kv : st.ready) ready += kv.second ? 1 : 0;
      text::ChatAll(knife ? "scrim.all_ready_knife" : "scrim.all_ready_live",
                    {{"count", std::to_string(ready)}, {"seconds", std::to_string(secs)}});
    }
  }
  return go;
}

static void MaybeEnterKnifeModeLocked(State& st) {
  if (st.mode != ReadyUpMode::MatchWarmup) return;
  if (!st.warmupEnabled || st.recoveryGate || st.startTriggered) return;
  // Warmup rules first (applied by MaybeGateMatchLocked on an earlier tick).
  if (!st.warmupRulesApplied) return;
  auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt) return;
  const auto& ctx = *ctxOpt;
  // (Scrims normally start it right away via StartKnifeRound(); this path
  // covers real matches and a knife round interrupted by a map change.)
  const auto ms = MatchStateGet();
  const int mapNumber = ms.map_number <= 0 ? 1 : ms.map_number;
  if (!IsKnifeForMap(ctx, mapNumber)) return;

  const auto now = std::chrono::steady_clock::now();
  if (st.lastGateCmd.time_since_epoch().count() != 0 && (now - st.lastGateCmd) < std::chrono::milliseconds(800)) return;
  if (!ReadyToStartLocked(st, ctx, /*knife=*/true)) return;
  (void)StartKnifeLocked(st, ctx);
}

static bool ApplyKnifeSideChoiceLocked(State& st,
                                      const WebhookMatchContext& ctx,
                                      int mapNumber,
                                      const std::string& choice,
                                      uint64_t pickerSteamid64,
                                      const std::string& pickerName);

// The side pick is played as warmup. Every line, also the cvars the match config sets (ApplyPhase
// leaves those out): the knife round has just put the money and the buy time to 0. The go-live after
// the pick sends the match's own values.
static void SendPickWarmup(bool respawn) {
  for (size_t i = 0; i < phase_cvars::kWarmupPhase.count; ++i) {
    std::string line = phase_cvars::kWarmupPhase.lines[i];
    if (!respawn && line.rfind("mp_respawn_on_death_", 0) == 0) line = line.substr(0, line.find(' ')) + " 0";
    (void)EnqueueServerCommand(line.c_str());
  }
}

// Opens the side pick the knife round's end set up: the window starts now. Locked.
static void OpenKnifePickLocked(State& st, const WebhookMatchContext& ctx, const char* why) {
  st.knifePickWaiting = false;
  st.knifeAwaitingPick = true;
  if (!st.knifePickBotsOnly) SendPickWarmup(/*respawn=*/true);
  st.knifeReminderSent = false;
  st.knifePickDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(st.knifePickSeconds);
  const std::string name = KnifeWinnerNameLocked(st, ctx);
  Print("knife: side pick open (%s): %s picks, %ds%s\n", why, name.c_str(), st.knifePickSeconds,
        st.knifePickBotsOnly ? " (no humans on the winning side)" : "");
  if (st.knifePickBotsOnly) {
    text::ChatAll("knife.bots_only");
  } else if (!HudReplacesChat()) {
    text::ChatAll("knife.pick_prompt", {{"team", name}, {"seconds", std::to_string(st.knifePickSeconds)}});
  }
}

static void MaybeAutoPickKnifeSideLocked(State& st) {
  if (st.mode != ReadyUpMode::MatchKnife) return;
  // No round start after the knife round's end (it should come within the round restart delay):
  // open the pick anyway rather than hold the match.
  if (st.knifePickWaiting && std::chrono::steady_clock::now() - st.knifeEndedAt > std::chrono::seconds(15)) {
    if (auto ctx = WebhookGetMatchContext()) OpenKnifePickLocked(st, *ctx, "no round start in 15 s");
  }
  if (!st.knifeAwaitingPick) return;
  if (st.knifeWinner == WebhookTeam::Unknown) return;
  if (st.knifePickDeadline.time_since_epoch().count() == 0) return;
  const auto now = std::chrono::steady_clock::now();

  auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt) return;
  const auto& ctx = *ctxOpt;

  if (now < st.knifePickDeadline) {
    const auto left = std::chrono::duration_cast<std::chrono::seconds>(st.knifePickDeadline - now).count();
    if (!st.knifeReminderSent && left <= 15 && left >= 5) {
      st.knifeReminderSent = true;
      if (!HudReplacesChat())
        text::ChatAll("knife.pick_reminder", {{"team", KnifeWinnerNameLocked(st, ctx)}, {"seconds", std::to_string(left + 1)}});
    }
    return;
  }

  const auto ms = MatchStateGet();
  const int mapNumber = ms.map_number <= 0 ? 1 : ms.map_number;
  // No decision in time: keep the current sides.
  Print("knife: pick window expired -> stay\n");
  (void)ApplyKnifeSideChoiceLocked(st, ctx, mapNumber, "stay", /*pickerSteamid64=*/0, /*pickerName=*/"timeout");
}

// Team1's side right now: the map's start side, flipped by every side swap so far (half time,
// overtime). The same rule as simulation.cpp's, which is private to that file.
static bool Team1IsCtNow(const WebhookMatchContext& ctx) {
  const int mapNumber = std::max(1, MatchStateGet().map_number);
  bool team1Ct = true;
  if (static_cast<size_t>(mapNumber) <= ctx.map_sides.size()) {
    team1Ct = ctx.map_sides[static_cast<size_t>(mapNumber - 1)] != "team2_ct";
  }
  if (MatchEventsSnapshot().swapCount % 2 != 0) team1Ct = !team1Ct;
  return team1Ct;
}

// Moves tried per player and target while their cached team stays the same (team_lock.h).
// Guarded by the state lock MaybeForceRosterTeamsLocked runs under.
static MoveRetryCap g_moveCap(3);

// mp_swapteams swaps at the restart a second later, not at once. Moved to their new side before
// that, a player was swapped back with the rest and started in the other team's spawn (2027-01-01).
static std::atomic<double> g_teamSwapUntil{-100};

static void MaybeForceRosterTeamsLocked(State& st) {
  // Live too: a roster player who switched team mid-map (2026-10-12, a BO3's
  // second map) goes back. Switching team already killed them, so moving
  // them back costs nothing more; someone on their side is never touched.
  const bool live = st.mode == ReadyUpMode::MatchLive;
  if (st.mode != ReadyUpMode::MatchWarmup && st.mode != ReadyUpMode::MatchKnife && !live) return;
  auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt) return;
  const auto& ctx = *ctxOpt;
  if (ctx.roster_team.empty() && ctx.spectators.empty()) return;
  if (host::NowSeconds() < g_teamSwapUntil.load()) return;  // CS2 is about to move everyone
  // Scrims are built from the current teams; never force-swap anyone.
  if (ctx.slug == "scrim") return;

  const auto ms = MatchStateGet();
  const int mapNum = ms.map_number <= 0 ? 1 : ms.map_number;

  auto team1IsCtForMap = [&]() -> bool {
    if (mapNum >= 1 && static_cast<size_t>(mapNum) <= ctx.map_sides.size()) {
      const std::string& side = ctx.map_sides[static_cast<size_t>(mapNum - 1)];
      if (side == "team1_ct") return true;
      if (side == "team2_ct") return false;
      // For "knife" (and unknown tokens), default to team1=CT for enforcement.
    }
    return true;
  };

  // While live the sides may have swapped (half time, overtime): use the current ones.
  const bool team1IsCt = live ? Team1IsCtNow(ctx) : team1IsCtForMap();
  const auto now = std::chrono::steady_clock::now();
  const auto minInterval = std::chrono::milliseconds(900);

  // Roster players go to their team's side for this map (team lock). Only players on the wrong
  // side (or none yet) are moved: a change of team kills a live player, so someone already in
  // place is never touched. Others are left to the whitelist.
  for (const auto& h : ListHumans()) {
    if (h.steamid64 == 0 || h.slot < 0) continue;

    int join = 1;  // spectators
    if (ctx.spectators.find(h.steamid64) == ctx.spectators.end()) {
      auto it = ctx.roster_team.find(h.steamid64);
      // Not on the roster (an admin the whitelist lets in, a player still in the server
      // from the match before): spectators. An admin in a team played in someone else's
      // match and bot fill counted them (2026-10-15).
      if (it == ctx.roster_team.end()) join = 1;
      else if (it->second == WebhookTeam::Team1) join = team1IsCt ? 3 : 2;  // CT : T
      else if (it->second == WebhookTeam::Team2) join = team1IsCt ? 2 : 3;  // T : CT
      else continue;
    }
    // The cached team agrees: nothing to read or do (the common case, every tick).
    if (h.team == join) {
      g_moveCap.Forget(h.steamid64);
      continue;
    }
    // It does not: throttled, then the engine's team (a byte of the controller) decides. A map
    // load leaves the cache at 0 for a player who stays on their side (team_lock.h).
    auto lastIt = st.lastForceJoin.find(h.steamid64);
    if (lastIt != st.lastForceJoin.end() && (now - lastIt->second) < minInterval) continue;
    st.lastForceJoin[h.steamid64] = now;
    if (!TeamMoveNeeded(h.team, EngineTeamForSlot(h.slot), join)) {
      g_moveCap.Forget(h.steamid64);
      continue;
    }
    if (!g_moveCap.Allow(h.steamid64, join, h.team)) continue;

    // Not here: ChangeTeam fires the engine's team/death callbacks synchronously, and those
    // take Ready Up's locks, which this tick holds, so a move from inside it froze the game
    // thread (a live test hung on a map change). The move runs on the next frame, outside
    // every lock; the throttle keeps it to one per player per interval.
    ScheduleOnGameThread(0.0, [slot = h.slot, steamid = h.steamid64, join, name = h.name]() {
      // The slot may have changed hands in between: only move the same player.
      bool same = false;
      for (const auto& x : ListHumans()) {
        if (x.slot == slot) {
          same = x.steamid64 == steamid && TeamMoveNeeded(x.team, EngineTeamForSlot(slot), join);
          break;
        }
      }
      if (!same) return;
      if (ForceJoinTeamForSlot(slot, join)) {
        Print(join == 1 ? "ready: moved %s to %s (not on this match's roster)\n" : "ready: moved %s to %s (their team's side this map)\n", name.c_str(),
              join == 3 ? "CT" : join == 2 ? "T" : "spectators");
      }
    });
  }
}

static bool ApplyKnifeSideChoiceLocked(State& st,
                                      const WebhookMatchContext& ctx,
                                      int mapNumber,
                                      const std::string& choice,
                                      uint64_t pickerSteamid64,
                                      const std::string& pickerName) {
  if (st.knifeWinner == WebhookTeam::Unknown) return false;
  if (!st.knifeAwaitingPick) return false;

  auto lower = [](std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
  };

  const std::string c = lower(choice);
  const bool winnerIsTeam1 = (st.knifeWinner == WebhookTeam::Team1);

  // Interpret choice as the side the knife winner wants to START on.
  std::optional<bool> winnerWantsCt;
  if (c == "ct") winnerWantsCt = true;
  else if (c == "t") winnerWantsCt = false;
  else if (c == "stay") winnerWantsCt = winnerIsTeam1;          // team1 starts CT in knife
  else if (c == "switch") winnerWantsCt = !winnerIsTeam1;
  else return false;

  // Determine whether team1 should start CT.
  const bool team1StartsCt = (*winnerWantsCt) ? winnerIsTeam1 : (!winnerIsTeam1);
  const char* mapSide = team1StartsCt ? "team1_ct" : "team2_ct";

  // Persist: update stored match context so jointeam enforcement + WinnerToTeamString() work.
  (void)WebhookUpdateMapSide(mapNumber, mapSide);

  // If team1 is not starting CT, swap teams once to reflect the choice immediately.
  if (!team1StartsCt) {
    (void)SwapTeamsNow();
  }

  // Emit MatchZy-style side pick event.
  const MatchStateSnapshot ms = MatchStateGet();
  const std::string mapName = ms.current_map;
  const char* teamStr = winnerIsTeam1 ? "team1" : "team2";
  const char* sideStr = (*winnerWantsCt) ? "ct" : "t";
  const std::string by = !pickerName.empty() ? pickerName : (pickerSteamid64 ? std::to_string(pickerSteamid64) : "server");
  WebhookEmitSidePicked(mapNumber, mapName.c_str(), sideStr, by.c_str(), teamStr);
  if (signals::Enabled()) {
    status::Json d = status::Json::Object();
    d["team"] = teamStr;
    d["side"] = sideStr;
    d["picked_by"] = pickerSteamid64 ? std::to_string(pickerSteamid64)
                                     : (pickerName == "timeout" ? std::string("timeout") : std::string("console"));
    signals::Emit("side_picked", std::move(d), -1, mapNumber);
  }

  // Straight to live (everyone readied up before the knife round): live.cfg is
  // the baseline (it undoes knife.cfg), then match cvars, then a clean restart.
  // Mode goes back to match_warmup with go-live pending; the next Round_Start
  // flips it to match_live (OnMatchRoundStarted).
  const std::string winnerName = KnifeWinnerNameLocked(st, ctx);
  const bool stayed = (team1StartsCt == true);  // knife round had team1 on CT
  ResetKnifeStateForMapLocked(st, mapNumber);    // also resets mp_logdetail
  st.mode = ReadyUpMode::MatchWarmup;
  st.lastUi.clear();
  st.warmupRulesApplied = true;   // don't re-apply warmup rules
  st.matchLoadedChatSent = true;  // no "type .r" prompt
  bool any = false;
  if (ApplyPhase(LivePhase())) any = true;
  ApplyMatchCvarsLocked(ctx);
  if (EnqueueServerCommand("mp_warmup_pausetimer 0")) any = true;
  if (EnqueueServerCommand("mp_warmup_end")) any = true;
  round_restore::EnableRoundBackups(ctx.matchid, std::max(1, mapNumber));
  if (EnqueueServerCommand("mp_restartgame 1")) any = true;
  st.startTriggered = any;
  st.lastGateCmd = std::chrono::steady_clock::now();
  Print("knife: side picked by %s: %s (%s) -> %s; live rules + mp_restartgame 1\n", by.c_str(), c.c_str(),
        winnerName.c_str(), stayed ? "stay" : "mp_swapteams");

  // Let players know: the Sides card with the HUD, chat without it.
  if (!HudScreensOn())
    text::ChatAll(std::string(pickerName == "timeout" ? "knife.picked_timeout" : "knife.picked") + (stayed ? "_stay" : "_swap"),
                  {{"team", winnerName}, {"side", *winnerWantsCt ? "CT" : "T"}});
  if (HudScreensOn()) {
    const bool timedOut = pickerName == "timeout";
    const std::string side = *winnerWantsCt ? "CT" : "T";
    const std::string otherSide = *winnerWantsCt ? "T" : "CT";
    const std::string head = std::string("id=sides\ncolor=") + (timedOut ? "muted" : (*winnerWantsCt ? "ct" : "t")) + "\n";
    const char* kind = timedOut ? "walkover.time_up" : "notice.sides_chosen";
    // Each player reads it from their own team: "You chose CT" / "Opponents chose CT" (Sivert,
    // 2026-11-24: "Knife winners start CT" read as nonsense). The swap is still queued, so the
    // players are on their knife sides here: team1 had CT in the knife round.
    const int winnerKnifeTeam = winnerIsTeam1 ? 3 : 2;
    for (const auto& h : ListHumans()) {
      const int slot = h.slot >= 0 ? h.slot : h.userid;
      if (HudOffFor(h.steamid64)) {
        text::ChatSlot(slot, std::string(timedOut ? "knife.picked_timeout" : "knife.picked") + (stayed ? "_stay" : "_swap"),
                       {{"team", winnerName}, {"side", side}});
        continue;
      }
      if (h.team != 2 && h.team != 3) {
        // Spectators: the team line. A scrim's teams are called CT and T: "CT stays CT" made no sense.
        HudScreensNotice(slot,
                         NoticeSpec(head, kind,
                                    (winnerName == "CT" || winnerName == "T")
                                        ? (stayed ? "notice.winners_stay" : "notice.winners_start")
                                        : (stayed ? "notice.team_stays" : "notice.team_starts"),
                                    {}, {{"team", winnerName}, {"side", side}}),
                         8.0);
        continue;
      }
      const bool won = h.team == winnerKnifeTeam;
      if (timedOut)
        HudScreensNotice(slot, NoticeSpec(head, kind, "notice.you_start", {}, {{"side", won ? side : otherSide}}), 8.0);
      else
        HudScreensNotice(slot, NoticeSpec(head, kind, won ? "notice.you_chose" : "notice.opponents_chose", {}, {{"side", side}}),
                         8.0);
    }
  }
  return true;
}

static void MaybeShowWarmupUiLocked(State& st) {
  if (!st.warmupEnabled) return;
  if (st.mode != ReadyUpMode::MatchWarmup) return;

  auto ctx = WebhookGetMatchContext();
  if (!ctx) return;

  const auto now = std::chrono::steady_clock::now();
  const auto minInterval = std::chrono::milliseconds(1200);

  // One-time user-facing instruction.
  if (!st.matchLoadedChatSent) {
    text::ChatAll("match.loaded");
    st.matchLoadedChatSent = true;
  }

  // Counts for banner tokens: per team, ready players up to a full team over the full team, so
  // substitutes never count toward the players the match waits for (match_rules.h TeamReadyTally).
  int rosterTotal = 0;
  int rosterReady = 0;
  int rosterConnected = 0;
  {
    std::unordered_set<uint64_t> connected;
    for (const auto& s : ListSlotIdentities()) {
      if (s.steamid64 != 0) connected.insert(s.steamid64);
    }
    int teamRoster[2] = {0, 0}, teamReady[2] = {0, 0}, teamPresent[2] = {0, 0}, teamPresentReady[2] = {0, 0};
    for (const auto& kv : ctx->roster_team) {
      const uint64_t sid = kv.first;
      if (sid == 0) continue;
      const int t = kv.second == WebhookTeam::Team2 ? 1 : 0;
      ++teamRoster[t];
      const bool here = connected.find(sid) != connected.end();
      if (here) {
        rosterConnected++;
        ++teamPresent[t];
      }
      auto it = st.ready.find(sid);
      if (it != st.ready.end() && it->second) {
        ++teamReady[t];
        if (here) ++teamPresentReady[t];
      }
    }
    for (int t = 0; t < 2; ++t) {
      const ReadyTally tally = ctx->bot_fill
                                   ? BotFillReadyTally(teamPresent[t], teamPresentReady[t])
                                   : TeamReadyTally(teamRoster[t], teamReady[t], ctx->players_per_team);
      rosterTotal += tally.total;
      rosterReady += tally.ready;
    }
  }

  // Periodic chat reminder listing who is not ready yet (cap for spam). Only
  // when the ready HUD is not on screen: the HUD is the ready-up UI.
  const auto chatInterval = std::chrono::seconds(12);
  if (st.lastNotReadyChat.time_since_epoch().count() == 0 || (now - st.lastNotReadyChat) >= chatInterval) {
    std::string list;
    int count = 0;
    const int maxNames = 6;
    for (const auto& kv : ctx->roster_team) {
      const uint64_t sid = kv.first;
      if (sid == 0) continue;
      if (ctx->substitutes.count(sid)) continue;  // nobody waits for a substitute
      const bool ready = (st.ready.find(sid) != st.ready.end() && st.ready[sid]);
      if (ready) continue;
      std::string name;
      for (const auto& s : ListSlotIdentities()) {
        if (s.steamid64 == sid && !s.name.empty()) {
          name = s.name;
          break;
        }
      }
      if (name.empty()) name = std::to_string(static_cast<unsigned long long>(sid));
      if (!list.empty()) list += ", ";
      list += name;
      count += 1;
      if (count >= maxNames) break;
    }

    if (!list.empty() && rosterTotal > 0 && rosterReady < rosterTotal) {
      // The ready HUD shows this; players who turned it off get it in chat.
      ChatUnlessHud(ReadyHudShowing(), "match.waiting_for",
                    {{"ready", std::to_string(rosterReady)}, {"total", std::to_string(rosterTotal)}, {"names", list}});
      st.lastNotReadyChat = now;
    }
  }

  // The center panel belongs to the ready HUD (ready_hud.cpp): per-player ready
  // list in scrim and match warmup. Only the chat reminder lives here.
  (void)rosterConnected;
  (void)now;
  (void)minInterval;
}

static void EnforceWhitelistLocked(State& st) {
  auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt) return;
  const auto& ctx = *ctxOpt;
  // Pickup scrims are open: late joiners are not kicked.
  if (ctx.slug == "scrim") return;
  // whitelist_enabled_default / the match's `whitelist` (match_settings.h).
  if (!match_settings::WhitelistOn(ctx)) return;

  // Allow roster players and configured spectators only.
  std::unordered_set<uint64_t> allowed;
  allowed.reserve(ctx.roster_team.size() + ctx.spectators.size() + 8);
  for (const auto& kv : ctx.roster_team) allowed.insert(kv.first);
  for (const uint64_t sid : ctx.spectators) allowed.insert(sid);

  const auto now = std::chrono::steady_clock::now();
  const auto minKickInterval = std::chrono::seconds(3);

  // Match admins, MAT admins and the (cached) database admins; never waits on the database.
  auto isAdmin = [&](uint64_t steamid64) -> bool { return IsReadyUpAdmin(steamid64); };

  auto slots = ListSlotIdentities();
  std::unordered_set<uint64_t> seenSteam;
  for (const auto& s : slots) {
    if (s.steamid64 == 0) continue;
    if (s.slot < 0) continue;
    if (!seenSteam.insert(s.steamid64).second) continue;
    if (allowed.find(s.steamid64) != allowed.end()) continue;
    if (isAdmin(s.steamid64)) continue;
    if (CoachAllowedOnServer(s.steamid64)) continue;  // an admin made them a coach (coach.h)
    if (WhitelistGuest(s.steamid64)) continue;        // a caster (tv.so via whitelist.so)

    auto it = st.lastKick.find(s.steamid64);
    if (it != st.lastKick.end() && (now - it->second) < minKickInterval) continue;

    const std::string cmd =
        "kickid " + std::to_string(s.slot) + " \"Not whitelisted for this match\"";
    if (EnqueueServerCommand(cmd.c_str())) {
      st.lastKick[s.steamid64] = now;
    }
  }
}

// Bot fill's empty-server grace (BotFillEmptyMayGoLive). A new match starts it over: a match
// loaded on a server that had been empty since the last one went live at once, before anyone
// could join (2026-10-14).
static bool g_botFillWasEmpty = false;
static std::chrono::steady_clock::time_point g_botFillEmptySince;

static bool GoLiveCheckLocked(State& st, const WebhookMatchContext& ctx, std::string* why) {
  // Nobody goes live on the wrong side: a player who switched team and typed .ready before the
  // team lock moved them back would start the match there. Wait for the lock (it moves them
  // within a second; MaybeForceRosterTeamsLocked).
  {
    const bool team1Ct = Team1IsCtNow(ctx);
    for (const auto& h : ListHumans()) {
      auto it = ctx.roster_team.find(h.steamid64);
      if (it == ctx.roster_team.end() || (h.team != 2 && h.team != 3)) continue;
      const bool isTeam1 = it->second == WebhookTeam::Team1;
      const int want = (isTeam1 == team1Ct) ? 3 : 2;
      if (h.team != want) {
        *why = h.name + " is on " + (h.team == 3 ? "CT" : "T") + " but their team plays " + (want == 3 ? "CT" : "T");
        return false;
      }
    }
  }
  // min_spectators_to_ready: that many of the match's spectators (casters) typed .ready.
  if (const int needSpec = EffectiveRules().min_spectators_to_ready; needSpec > 0) {
    int readySpec = 0;
    for (const uint64_t sid : ctx.spectators) {
      auto it = st.ready.find(sid);
      if (it != st.ready.end() && it->second) ++readySpec;
    }
    if (!SpectatorsReadyToGoLive(needSpec, readySpec)) {
      *why = "spectators ready " + std::to_string(readySpec) + "/" + std::to_string(needSpec);
      return false;
    }
  }
  if (ctx.roster_team.empty()) return true;

  // Build connected set from observed slots.
  std::unordered_set<uint64_t> connected;
  for (const auto& s : ListSlotIdentities()) {
    if (s.steamid64 != 0) connected.insert(s.steamid64);
  }
  // Simulation: the roster players bots play as are there.
  SimulationAddConnected(&connected);

  // Each team has min_players_to_ready ready (0 = a full team: players_per_team, else 5), and every
  // connected player a full team needs is ready; a connected substitute beyond it does not hold
  // the match up (match_rules.h TeamReadyToGoLive).
  const int minPlayers = EffectiveRules().min_players_to_ready;
  int roster[2] = {0, 0}, present[2] = {0, 0}, ready[2] = {0, 0};
  for (const auto& kv : ctx.roster_team) {
    const uint64_t sid = kv.first;
    if (sid == 0) continue;
    const int t = kv.second == WebhookTeam::Team2 ? 1 : 0;
    ++roster[t];
    if (connected.find(sid) == connected.end()) continue;
    ++present[t];
    auto it = st.ready.find(sid);
    if (it != st.ready.end() && it->second) ++ready[t];
  }
  // Bot fill with nobody connected yet: the match does not go live the moment
  // it loads (2026-10-12: it went live before the humans joined). A
  // bots-only match goes after BotFillEmptyGraceSeconds with nobody joining.
  // The grace counts from when the server last became empty: a new map (the
  // players reconnect after the change) or the last human leaving starts it
  // over (2026-10-12: map 2 went live at once, timed from the match load).
  // A failover resume restores a round: every roster player back first, then the normal ready-up
  // below (.r from everyone present). Live as soon as anyone was back skipped both, and a match
  // came back live with a player missing and nobody ready (2026-10-15). An admin start is the
  // way on without someone.
  // Bot fill: absent roster players never come back (bots hold their seats); the grace below waits instead.
  if (fleet_bridge::ResumeWaiting() && !ctx.bot_fill) {
    const ResumeHeadcount head = ResumeCount(roster, present, ctx.players_per_team);
    if (!ResumeMayGoLive(head.needed, head.back)) {
      *why = "failover resume: " + std::to_string(head.back) + "/" + std::to_string(head.needed) + " players back";
      return false;
    }
  }
  // Bot fill with nobody on the server yet: wait before the bots play alone. A match with players on
  // its roster gives them kBotFillRosterGraceSeconds to join (60 s started a match before its player
  // got in, 2026-10-14; waiting forever never started a bot team's match whose roster holds a
  // placeholder player, 2026-10-15); a match with nobody rostered goes after the short grace.
  bool& wasEmpty = g_botFillWasEmpty;
  std::chrono::steady_clock::time_point& emptySince = g_botFillEmptySince;
  if (ctx.bot_fill && present[0] + present[1] == 0) {
    const auto nowTp = std::chrono::steady_clock::now();
    if (!wasEmpty) {
      wasEmpty = true;
      emptySince = nowTp;
    }
    const double waited = std::chrono::duration<double>(nowTp - emptySince).count();
    const bool rostered = roster[0] + roster[1] > 0;
    if (rostered ? waited < kBotFillRosterGraceSeconds : !BotFillEmptyMayGoLive(waited)) {
      *why = rostered ? "bot fill: waiting for the rostered players to join" : "bot fill: waiting for a human to join";
      return false;
    }
  } else {
    wasEmpty = false;
  }
  // Bot fill: both sides need someone in game (a bot or a human). Going live on an empty server
  // left the map in warmup: CS2 starts a warmup when the first players join an empty server, so
  // the bots that joined after the go-live put it back in warmup while Ready Up counted it live
  // (2026-10-13: map 2 of a bots-only Bo3 stuck in warmup for 20 minutes).
  // A match with nobody on its roster counts every team as ready, so it went to the knife round
  // on an empty map the moment the map started, and the players who joined after it restarted
  // the game under it: the knife round never ended (live test, 2026-11-27 on). It waits the same way.
  if (ctx.bot_fill || roster[0] + roster[1] == 0) {
    int ct = 0, t = 0;
    for (const auto& h : ListHumans()) {
      if (h.team == 3) ++ct;
      else if (h.team == 2) ++t;
    }
    for (const auto& b : ListBots()) {
      if (b.team == 3) ++ct;
      else if (b.team == 2) ++t;
    }
    if (ct == 0 || t == 0) {
      *why = std::string(ctx.bot_fill ? "bot fill" : "no roster") + ": waiting for players or bots on both sides (CT " + std::to_string(ct) + ", T " +
             std::to_string(t) + ")";
      return false;
    }
  }
  for (int t = 0; t < 2; ++t) {
    // Bot fill: bots are always ready, so only the connected humans hold a team up. A rostered
    // player who is not on the server is not waited for once everyone here is ready: a bot team's
    // placeholder player never joins, so every bot-fill match needed an admin start (2026-11-03).
    if (ctx.bot_fill) {
      if (!BotFillTeamReady(present[t], ready[t])) {
        *why = std::string(t == 0 ? "team1" : "team2") + ": " + std::to_string(ready[t]) + "/" +
               std::to_string(present[t]) + " connected players ready";
        return false;
      }
      continue;
    }
    if (!TeamReadyToGoLive(roster[t], present[t], ready[t], minPlayers, ctx.players_per_team)) {
      *why = std::string(t == 0 ? "team1" : "team2") + ": " + std::to_string(ready[t]) + " ready, " +
             std::to_string(present[t]) + " connected, " + std::to_string(roster[t]) + " on the roster";
      return false;
    }
  }
  return true;
}

// Why the match is not going live, said once per change in the console without debug=1, once
// anybody typed .ready (before that, waiting is the normal state and would only be noise).
static bool AllRosterReadyAndConnectedLocked(State& st, const WebhookMatchContext& ctx) {
  static std::string lastWhy;
  std::string why;
  const bool go = GoLiveCheckLocked(st, ctx, &why);
  bool anyReady = false;
  for (const auto& kv : st.ready) anyReady = anyReady || kv.second;
  if (go) {
    if (!lastWhy.empty()) Print("match: everyone is ready\n");
    lastWhy.clear();
  } else if (anyReady && why != lastWhy) {
    Print("match: not going live yet: %s\n", why.empty() ? "waiting" : why.c_str());
    lastWhy = why;
  } else if (!anyReady) {
    lastWhy.clear();
  }
  return go;
}

static bool IsSafeConvarValue(const std::string& s);

// Observers whose CS2 runs -insecure (HLAE, HUD tools) may watch over GOTV; the game port stays
// VAC-secured. Sent in warmup and again after every go-live cfg, which resets it.
static constexpr const char* kTvSecureBypass = "tv_secure_bypass 1";

// GOTV's password from warmup on: the other match cvars wait for go-live, but spectators join
// in warmup, and until then the server kept the previous match's password.
static void ApplyTvPasswordLocked() {
  const auto ctx = WebhookGetMatchContext();
  if (!ctx) return;
  (void)EnqueueServerCommand(kTvSecureBypass);
  const auto it = ctx->cvars.find("tv_password");
  if (it == ctx->cvars.end() || !IsSafeConvarValue(it->second)) return;
  (void)EnqueueServerCommand(("tv_password " + it->second).c_str());
}

static void ApplyWarmupRulesLocked(State& st) {
  ApplyTvPasswordLocked();
  // In MatchZy-compat mode, cfg files are authoritative.
  if (st.cfgExecEnabled) {
    bool any = false;
    if (ApplyPhase(phase_cvars::kWarmupPhase)) any = true;
    // Emulated warmup: CS2's own warmup text hides Ready Up's center HTML, so
    // it is ended even if an older warmup.cfg still starts it.
    const char* off[] = {"mp_warmup_pausetimer 0", "mp_warmuptime 0", "mp_team_intro_time 0", "mp_warmup_end"};
    for (const char* c : off) {
      if (EnqueueServerCommand(c)) any = true;
    }
    // No death drops even with an older warmup.cfg that lacks them (weapon_cleanup.h), and
    // no team damage even with an older warmup.cfg or a game mode cfg that turns it on.
    EnqueueAfterCfg(std::vector<std::string>(std::begin(kWarmupNoDropCmds), std::end(kWarmupNoDropCmds)));
    EnqueueAfterCfg({"mp_friendlyfire 0"});
    // The scoreboard shows the teams' names from warmup on, not only once live.
    std::vector<std::string> names;
    AppendTeamNameCmds(&names);
    EnqueueAfterCfg(std::move(names));
    if (any) {
      st.warmupRulesApplied = true;
      DebugLine("modes: warmup cfg executed (CS2 warmup off)");
    }
    return;
  }

  // Keep warmup playable: respawns on, ignore win conditions, long round time.
  // Do NOT enable CS2 built-in warmup. Best-effort force it off so Ready Up warmup
  // is the only warmup behavior (some builds may ignore/unknown these cvars).
  const std::string respawnCt = std::string("mp_respawn_on_death_ct ") + (st.warmupRespawn ? "1" : "0");
  const std::string respawnT = std::string("mp_respawn_on_death_t ") + (st.warmupRespawn ? "1" : "0");
  const std::string ignoreWin = std::string("mp_ignore_round_win_conditions ") + (st.warmupIgnoreWin ? "1" : "0");
  const std::string buyAny = std::string("mp_buy_anywhere ") + (st.warmupBuyAnywhere ? "1" : "0");
  // Note: sv_infinite_ammo is cheat-protected in CS2 builds; see below.
  const int rt = std::max(1, std::min(120, st.warmupRoundTimeMinutes));
  const std::string roundTime = "mp_roundtime " + std::to_string(rt);
  const std::string roundTimeDefuse = "mp_roundtime_defuse " + std::to_string(rt);
  const std::string roundTimeHostage = "mp_roundtime_hostage " + std::to_string(rt);
  const int startMoney = std::max(0, std::min(60000, st.warmupStartMoney));
  const int maxMoney = std::max(startMoney, std::min(60000, st.warmupMaxMoney));
  const std::string startMoneyCmd = "mp_startmoney " + std::to_string(startMoney);
  const std::string maxMoneyCmd = "mp_maxmoney " + std::to_string(maxMoney);

  bool any = false;
  // Disable built-in warmup (best-effort). Note: `mp_do_warmup_period` is an
  // unknown command on current CS2 builds (1.41.8.3); `mp_warmup_end` does the job.
  if (EnqueueServerCommand("mp_warmup_pausetimer 0")) any = true;
  if (EnqueueServerCommand("mp_warmuptime 0")) any = true;
  if (EnqueueServerCommand("mp_team_intro_time 0")) any = true;
  if (EnqueueServerCommand("mp_warmup_end")) any = true;
  if (EnqueueServerCommand(respawnCt.c_str())) any = true;
  if (EnqueueServerCommand(respawnT.c_str())) any = true;
  if (EnqueueServerCommand(ignoreWin.c_str())) any = true;
  if (EnqueueServerCommand("mp_freezetime 0")) any = true;
  // Buy for the whole warmup: it is one round that can run for hours (8 h, tested in game).
  if (EnqueueServerCommand("mp_buytime 28800")) any = true;
  // And players who join it spawn on their own (warmup_spawn.h); going live sets 0.
  if (EnqueueServerCommand("mp_join_grace_time 28800")) any = true;
  if (EnqueueServerCommand(roundTime.c_str())) any = true;
  if (EnqueueServerCommand(roundTimeDefuse.c_str())) any = true;
  if (EnqueueServerCommand(roundTimeHostage.c_str())) any = true;
  if (EnqueueServerCommand(startMoneyCmd.c_str())) any = true;
  if (EnqueueServerCommand(maxMoneyCmd.c_str())) any = true;
  if (EnqueueServerCommand(buyAny.c_str())) any = true;
  // Spawn protection (warmup.cfg: a spawn killer can't keep anyone from Ready). Buying is the
  // buy time's: mp_buy_during_immunity 1 makes CS2 allow buying ONLY while immune (20 s).
  if (EnqueueServerCommand("mp_respawn_immunitytime 20")) any = true;
  if (EnqueueServerCommand("mp_buy_during_immunity 0")) any = true;
  // Warmup runs for hours: nothing drops on death (weapon_cleanup.h).
  for (const char* c : kWarmupNoDropCmds) {
    if (EnqueueServerCommand(c)) any = true;
  }
  // The scoreboard shows the teams' names from warmup on, not only once live.
  {
    std::vector<std::string> names;
    AppendTeamNameCmds(&names);
    for (const auto& c : names) {
      if (EnqueueServerCommand(c.c_str())) any = true;
    }
  }
  if (st.warmupInfiniteAmmo) {
    // Enable cheats so sv_infinite_ammo can apply.
    if (EnqueueServerCommand("sv_cheats 1")) any = true;
    if (EnqueueServerCommand("sv_infinite_ammo 2")) any = true;
    // Try to keep cheats OFF for players; many servers still keep the cvar value.
    if (EnqueueServerCommand("sv_cheats 0")) any = true;
  } else {
    // Best-effort ensure infinite ammo is OFF, then keep cheats off during warmup by default.
    // We briefly enable cheats to ensure the cheat-protected cvar can be set back to 0.
    if (EnqueueServerCommand("sv_cheats 1")) any = true;
    if (EnqueueServerCommand("sv_infinite_ammo 0")) any = true;
    if (EnqueueServerCommand("sv_cheats 0")) any = true;
  }
  if (any) {
    st.warmupRulesApplied = true;
    DebugLine("modes: warmup rules applied (respawn/ignorewin/long time)");
  }
}

// Scrim (pickup) warmup, emulated instead of CS2's own warmup. CS2's warmup
// text shares the center panel with Ready Up's HTML (welcome/ready screen) and
// wins, so warmup is kept off and its effects are reproduced: rounds can't
// end, players respawn, buy anywhere with full money. live.cfg resets these
// (mp_ignore_round_win_conditions 0, normal round/freeze times) on go-live.
static void ApplyScrimWarmupRulesLocked(State& st) {
  st.scrimRulesAt = std::chrono::steady_clock::now();
  bool any = false;
  // cfg-exec mode: warmup.cfg is the baseline; the lines below override it,
  // including ending the real warmup that warmup.cfg starts.
  if (st.cfgExecEnabled) {
    if (ApplyPhase(phase_cvars::kWarmupPhase)) any = true;
  }
  const char* cmds[] = {
      "mp_autoteambalance 0",
      "mp_limitteams 0",
      // gamemode_competitive.cfg's bot_quota_mode competitive left warmup bots standing in spawn
      // (2026-12-11). Not fill: it counts the GOTV client as a bot and kicked SourceTV when the
      // first player joined, in the round restart that crashed their game. scrim_bots_per_team
      // sets the count (MaybeFillScrimBotsLocked).
      "bot_quota_mode normal",
      // Ending CS2 warmup restarts the round, which plays the team intro and
      // covers Ready Up HTML; skip it.
      "mp_team_intro_time 0",
      "mp_ignore_round_win_conditions 1",
      "mp_freezetime 0",
      "mp_roundtime 60",
      "mp_roundtime_defuse 60",
      "mp_roundtime_hostage 60",
      "mp_respawn_on_death_ct 1",
      "mp_respawn_on_death_t 1",
      "mp_buy_anywhere 1",
      // Spawn protection (warmup.cfg). Not mp_buy_during_immunity 1: CS2 then allows buying ONLY
      // while immune, so the buy menu closed 20 s after each spawn. 8 h of buy time instead.
      "mp_respawn_immunitytime 20",
      "mp_buy_during_immunity 0",
      "mp_buytime 28800",
      "mp_startmoney 16000",
      "mp_maxmoney 16000",
      "mp_warmup_pausetimer 0",
      "mp_warmuptime 0",
      "mp_warmup_end",
      // Idle is plain CS2: a round can end before warmup starts (the first player takes a bot's
      // place and a side is briefly empty), leaving a 1:0 that the warmup never clears.
      "mp_restartgame 1",
  };
  for (const char* c : cmds) {
    if (EnqueueServerCommand(c)) any = true;
  }
  // Warmup runs for hours: nothing drops on death (weapon_cleanup.h). After warmup.cfg, if it ran.
  if (st.cfgExecEnabled) {
    EnqueueAfterCfg(std::vector<std::string>(std::begin(kWarmupNoDropCmds), std::end(kWarmupNoDropCmds)));
  } else {
    for (const char* c : kWarmupNoDropCmds) {
      if (EnqueueServerCommand(c)) any = true;
    }
  }
  if (any) {
    st.warmupRulesApplied = true;
    DebugLine("modes: scrim warmup rules applied (emulated warmup, CS2 warmup off)");
  }
}

static bool IsSafeConvarKey(const std::string& s) {
  if (s.empty()) return false;
  for (unsigned char c : s) {
    if (!(std::isalnum(c) != 0 || c == '_')) return false;
  }
  return true;
}

static bool IsSafeConvarValue(const std::string& s) {
  if (s.empty()) return false;
  // Keep strict to prevent command injection (`;`, newlines, quotes, spaces).
  for (unsigned char c : s) {
    if (c == ';' || c == '\n' || c == '\r' || c == '"' || c == '\\' || std::isspace(c) != 0) return false;
    // Allow a common subset of value chars.
    if (!(std::isalnum(c) != 0 || c == '_' || c == '.' || c == '-' || c == '/' || c == ':')) return false;
  }
  return true;
}

// Match config cvars win over live.cfg / knife.cfg: they go out after the cfg ran
// (EnqueueAfterCfg), whichever order the callers queue them in.
// mp_teamname_1 is the team that starts the map on CT (the engine keeps the names with the teams
// at halftime); after a knife `.switch` (mp_swapteams) the map side, and so the names, change.
// Scrims keep CS2's default names. Queued with the match cvars (after the cfg).
static void AppendTeamNameCmds(std::vector<std::string>* cmds) {
  const auto ctx = WebhookGetMatchContext();  // fresh: the knife pick just updated map_sides
  std::string n1, n2, f1, f2;
  if (ctx && ctx->slug != "scrim") {
    const int mapNum = std::max(1, MatchStateGet().map_number);
    const bool team1Ct = !(static_cast<size_t>(mapNum) <= ctx->map_sides.size() &&
                           ctx->map_sides[static_cast<size_t>(mapNum - 1)] == "team2_ct");
    n1 = SanitizeTeamName(team1Ct ? ctx->team1_name : ctx->team2_name);
    n2 = SanitizeTeamName(team1Ct ? ctx->team2_name : ctx->team1_name);
    f1 = SanitizeTeamName(team1Ct ? ctx->team1_flag : ctx->team2_flag);
    f2 = SanitizeTeamName(team1Ct ? ctx->team2_flag : ctx->team1_flag);
    if (f1.size() > 3) f1.clear();
    if (f2.size() > 3) f2.clear();
  }
  cmds->push_back("mp_teamname_1 \"" + n1 + "\"");
  cmds->push_back("mp_teamname_2 \"" + n2 + "\"");
  cmds->push_back("mp_teamflag_1 \"" + f1 + "\"");
  cmds->push_back("mp_teamflag_2 \"" + f2 + "\"");
  Debug("modes: team names ct-start=\"%s\" t-start=\"%s\"\n", n1.c_str(), n2.c_str());
}

static void ApplyMatchCvarsLocked(const WebhookMatchContext& ctx) {
  // Normally read at match load already; this catches names added later (match.update) or a read
  // that could not go out then. The reads are queued now, the cvars below only after the cfg.
  cvar_snapshot::CaptureMatchCvars(ctx.cvars);
  std::vector<std::string> cmds;
  cmds.push_back(kTvSecureBypass);  // first, so a match cvar can still turn it off
  AppendTeamNameCmds(&cmds);
  // Playout (match_settings.h): the engine must not end the map at the clinch either. A match
  // cvar mp_match_can_clinch wins (it follows below).
  if (!ctx.cvars.count("mp_match_can_clinch")) {
    cmds.push_back(match_settings::PlayoutOn(&ctx) ? "mp_match_can_clinch 0" : "mp_match_can_clinch 1");
  }
  // And overtime: CS2 plays it by default, so a match without it has to say so.
  if (!ctx.cvars.count("mp_overtime_enable")) cmds.push_back(ctx.overtime_enabled ? "mp_overtime_enable 1" : "mp_overtime_enable 0");
  if (!ctx.cvars.count("mp_overtime_maxrounds"))
    cmds.push_back("mp_overtime_maxrounds " + std::to_string(2 * std::max(1, ctx.overtimeSegments)));
  if (ctx.cvars.empty()) {
    AppendRuleCommands(&cmds);  // ruleset overrides win over the cfg (esports.h)
    if (SimulationActive()) cmds.push_back("sv_matchpause_auto_5v5 0");
    EnqueueAfterCfg(std::move(cmds));
    return;
  }
  if (DebugEnabled()) {
    Debug("modes: applying %zu match cvars\n", ctx.cvars.size());
  }
  for (const auto& kv : ctx.cvars) {
    const std::string& key = kv.first;
    const std::string& val = kv.second;
    // tv_password (and any other *password*): never in the log, not even at debug=1.
    const bool secret = key.find("password") != std::string::npos;
    if (!IsSafeConvarKey(key) || !IsSafeConvarValue(val)) {
      Debug("modes: skipped unsafe cvar key=\"%s\" val=\"%s\"\n", key.c_str(), secret ? "<hidden>" : val.c_str());
      continue;
    }
    const std::string cmd = key + " " + val;
    if (DebugEnabled()) {
      Debug("modes: cvar: %s\n", secret ? (key + " <hidden>").c_str() : cmd.c_str());
    }
    cmds.push_back(cmd);
  }
  AppendRuleCommands(&cmds);
  // CS2 counts only people for this pause, so a bots-only match would stay paused for good.
  if (SimulationActive()) cmds.push_back("sv_matchpause_auto_5v5 0");
  EnqueueAfterCfg(std::move(cmds));
}

static void StopDemoLocked(State& st) {
  // Admin restart / end: stop now, no upload (map ends go through match_end.cpp).
  demo::StopNowWithoutUpload();
  st.demoRecording = false;
  st.demoMapNumber = 0;
  st.demoName.clear();
}

static void StartDemoForMapLocked(State& st, int mapNumber, const std::string& mapName) {
  auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt) return;
  const auto& ctx = *ctxOpt;
  if (mapNumber <= 0) mapNumber = 1;
  // Idempotent per map.
  if (st.demoRecording && st.demoMapNumber == mapNumber && demo::IsRecording()) return;

  demo::RecordingInfo info;
  info.matchid = static_cast<long long>(ctx.matchid);
  info.slug = ctx.slug;
  info.mapNumber = mapNumber;
  info.mapName = mapName;
  if (info.mapName.empty() && static_cast<size_t>(mapNumber) <= ctx.maplist.size()) {
    info.mapName = mapnames::DisplayName(ctx.maplist[static_cast<size_t>(mapNumber - 1)]);
  }
  info.team1 = ctx.team1_name;
  info.team2 = ctx.team2_name;
  info.record = ctx.demo_record;
  info.upload = ctx.demo_upload;
  if (demo::StartRecording(info)) {
    st.demoRecording = true;
    st.demoMapNumber = mapNumber;
    st.demoName = info.mapName;
  }
}

// A map went live: per-map stats start from zero (warmup and knife rounds never count).
static void BeginMapStats(const WebhookMatchContext& ctx, int mapNumber) {
  bool team1IsCt = true;
  if (mapNumber >= 1 && static_cast<size_t>(mapNumber) <= ctx.map_sides.size()) {
    team1IsCt = ctx.map_sides[static_cast<size_t>(mapNumber - 1)] != "team2_ct";
  }
  std::lock_guard<std::recursive_mutex> lk(stats::Mutex());
  stats::Current().BeginMap(team1IsCt);
}

static void ClearMapStats() {
  std::lock_guard<std::recursive_mutex> lk(stats::Mutex());
  stats::Current().Clear();
}

static void ApplyLiveRulesAndRestartLocked(State& st, const WebhookMatchContext& ctx) {
  bool any = false;
  KeepRoundOpenUntilRestart(1);
  ApplyMatchCvarsLocked(ctx);
  // The whole live phase, whatever ru_cfg_exec_enable says: it undoes the knife round and the warmup.
  // A shorter list here left a start forced in the knife round without pistols, with free armor.
  if (ApplyPhase(LivePhase())) any = true;
  round_restore::EnableRoundBackups(ctx.matchid, std::max(1, MatchStateGet().map_number));
  // Start clean (also effectively clears warmup scoreboard noise).
  if (EnqueueServerCommand("mp_restartgame 1")) any = true;
  if (any) {
    st.startTriggered = true;
    DebugLine("modes: all ready -> applied live rules + mp_restartgame 1");
  }
}

static bool ResetServerRulesAndRestartLocked(State& st) {
  // Revert any warmup/practice-esque cvars and restart.
  std::vector<std::string> cmds = {
      "mp_respawn_on_death_ct 0",
      "mp_respawn_on_death_t 0",
      "mp_ignore_round_win_conditions 0",
      "mp_buy_anywhere 0",
      "mp_respawn_immunitytime 0",
      "mp_buy_during_immunity 0",
      "mp_buytime 20",
      "mp_join_grace_time 0",
      "sv_infinite_ammo 0",
      "sv_cheats 0",
      "mp_teamname_1 \"\"",
      "mp_teamname_2 \"\"",
      "mp_teamflag_1 \"\"",
      "mp_teamflag_2 \"\"",
  };
  // The match config's own cvars{} go back to their pre-match values (cvar_snapshot.h), after the
  // fixed resets so a config that set one of those gets its original back too.
  // reset_cvars_on_series_end 0: the match values stay and the snapshot is dropped.
  if (match_settings::ResetCvarsOnSeriesEnd()) {
    for (auto& c : cvar_snapshot::TakeRestoreCommands()) cmds.push_back(std::move(c));
  } else {
    cvar_snapshot::Discard();
  }
  cmds.emplace_back("mp_restartgame 1");

  bool any = false;
  for (const auto& c : cmds) {
    if (EnqueueServerCommand(c.c_str())) any = true;
  }
  (void)st;
  return any;
}

static void MaybeGateMatchLocked(State& st) {
  if (st.mode != ReadyUpMode::MatchWarmup) return;
  if (!st.warmupEnabled) return;

  const auto now = std::chrono::steady_clock::now();
  const auto minCmdInterval = std::chrono::milliseconds(800);
  if (st.lastGateCmd.time_since_epoch().count() != 0 && (now - st.lastGateCmd) < minCmdInterval) return;

  // Recovery gate: keep match state/cvars and just wait for players to connect + ready.
  if (st.recoveryGate) {
    auto ctxOpt = WebhookGetMatchContext();
    if (!ctxOpt) return;
    const bool allReady = AllRosterReadyAndConnectedLocked(st, *ctxOpt);
    if (!allReady) return;

    (void)EnqueueServerCommand("mp_unpause_match");
    if (PauseStateGet().paused) PauseStateOnUnpaused();  // the restore's autopause
    WebhookSetHeartbeatStatus("live");
    st.mode = ReadyUpMode::MatchLive;
    st.recoveryGate = false;
    st.lastUi.clear();

    const auto ms = MatchStateGet();
    const int mapNumber = ms.map_number <= 0 ? 1 : ms.map_number;
    // match_recovery.h put the map's stats back (live): they continue; else the map starts over.
    bool statsLive = false;
    {
      std::lock_guard<std::recursive_mutex> slk(stats::Mutex());
      statsLive = stats::Current().Live();
    }
    if (!statsLive) BeginMapStats(*ctxOpt, mapNumber);
    match_recovery::NoteProgress();
    StartDemoForMapLocked(st, mapNumber, ms.current_map);

    DebugLine("modes: recovery gate cleared -> mp_unpause_match");
    st.lastGateCmd = now;
    return;
  }

  // Apply warmup rules once (best-effort; can retry if command buffer unavailable early).
  if (!st.warmupRulesApplied) {
    ApplyWarmupRulesLocked(st);
    st.lastGateCmd = now;
    return;
  }

  // No match loaded yet: keep warmup rules active but do not attempt to gate start.
  auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt) {
    // No active match context => server is allocatable (MAT should see "idle").
    // We still keep the warmup/freeplay rules applied so players can run around.
    WebhookSetHeartbeatStatus("idle");
    return;
  }

  // When all roster players are connected + ready, flip to live rules and restart.
  if (!st.startTriggered) {
    // Knife maps go live through the knife round (MaybeEnterKnifeModeLocked).
    {
      const auto ms = MatchStateGet();
      if (IsKnifeForMap(*ctxOpt, ms.map_number <= 0 ? 1 : ms.map_number)) return;
    }
    if (ReadyToStartLocked(st, *ctxOpt, /*knife=*/false)) {
      st.lastGateCmd = now;
      ApplyLiveRulesAndRestartLocked(st, *ctxOpt);
    }
  }
}

// Match warmup: a player who joined and still did not spawn gets a round restart (warmup_spawn.h).
static void MaybeRestartWarmupForJoinersLocked(State& st) {
  // startTriggered: the go-live restart is on its way and spawns everyone. It is also set while a
  // restored match waits for its players: a restart there would throw the restored round away.
  if (st.mode != ReadyUpMode::MatchWarmup || st.startTriggered) {
    st.warmupSpawns.Clear();
    return;
  }
  if (st.warmupSpawns.Empty()) return;
  using Player = WarmupSpawns::Player;
  std::unordered_map<uint64_t, Player> players;
  bool anyAlive = false;
  for (const auto& h : ListHumans()) {
    if (h.steamid64 == 0) continue;
    Player p = Player::Waiting;
    if (EngineTeamForSlot(h.slot).value_or(h.team) == 1) p = Player::Gone;
    else if (EnginePawnAlive(h.slot)) p = Player::Alive;
    anyAlive = anyAlive || p == Player::Alive;
    players[h.steamid64] = p;
  }
  const bool restart = st.warmupSpawns.RestartDue(host::NowSeconds(), anyAlive, [&](uint64_t steamid64) {
    const auto it = players.find(steamid64);
    return it == players.end() ? Player::Gone : it->second;
  });
  if (!restart) return;
  (void)EnqueueServerCommand("mp_restartgame 1");
  DebugLine("modes: warmup round restarted: a joining player did not spawn");
}

static void ApplyPracticeRulesLocked(State& st) {
  bool any = false;
  if (st.cfgExecEnabled) {
    // In MatchZy-compat mode, cfg files are authoritative.
    if (ApplyPhase(phase_cvars::kPracPhase)) any = true;
  } else {
    const char* cmds[] = {
        "sv_cheats 1",
        "mp_respawn_on_death_ct 1",
        "mp_respawn_on_death_t 1",
        "mp_ignore_round_win_conditions 1",
        "mp_freezetime 0",
        "mp_buy_anywhere 1",
        "mp_buytime 9999",
        // infinite ammo with reload
        "sv_infinite_ammo 2",
        // long-ish round time
        "mp_roundtime 60",
        "mp_roundtime_defuse 60",
        "mp_roundtime_hostage 60",
    };
    for (const char* c : cmds) {
      if (EnqueueServerCommand(c)) any = true;
    }
  }
  if (any) {
    st.practiceRulesApplied = true;
    st.practiceResetPending = true;
    DebugLine("modes: practice rules applied");
  }
}

static void ResetPracticeRulesLocked(State& st) {
  if (!st.practiceResetPending) return;
  const char* cmds[] = {
      "mp_respawn_on_death_ct 0",
      "mp_respawn_on_death_t 0",
      "mp_ignore_round_win_conditions 0",
      "mp_buy_anywhere 0",
      "mp_respawn_immunitytime 0",
      "mp_buy_during_immunity 0",
      "mp_buytime 20",
      "sv_infinite_ammo 0",
      "sv_cheats 0",
  };
  bool any = false;
  for (const char* c : cmds) {
    if (EnqueueServerCommand(c)) any = true;
  }
  if (any) {
    st.practiceResetPending = false;
    DebugLine("modes: practice rules reset");
  }
}

}  // namespace

void ModesOnMapStart() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  // A match loaded on the map the server already had reloads that map: same name, so the map-change
  // check in Tick() never fired and the warmup ran on competitive defaults (no respawn, 15 s freeze
  // time; 2026-10-14). Forgetting the map makes Tick() treat it as new.
  st.lastSeenMap.clear();
  st.warmupSpawns.Clear();  // joins on the map before; the level load spawns everyone
}

void ModesOnHumanJoinedTeam(int team, uint64_t steamid64) {
  if ((team != 2 && team != 3) || steamid64 == 0) return;
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  if (st.mode == ReadyUpMode::MatchWarmup) st.warmupSpawns.Joined(steamid64, host::NowSeconds());
}

void ModesOnEngineGameOver(int ctScore, int tScore) {
  // Later, not now: the final round_end normally decides the map itself just after this line.
  ScheduleOnGameThread(2.0, [ctScore, tScore]() {
    // Scrims too: a scrim the engine ended (mp_maxrounds lowered mid-map) stayed live after Game
    // Over, with no leaderboard and no way back to warmup (2026-11-07).
    auto ctxOpt = WebhookGetMatchContext();
    if (!ctxOpt) return;
    auto& st = St();
    std::lock_guard<std::mutex> lk(st.mu);
    if (st.mode != ReadyUpMode::MatchLive) return;
    const auto ms = MatchStateGet();
    const int map = ms.map_number <= 0 ? 1 : ms.map_number;
    if (st.mapResultEmittedForMapNumber == map) return;
    bool team1Ct = true;
    {
      std::lock_guard<std::recursive_mutex> slk(stats::Mutex());
      team1Ct = stats::Current().Snapshot().team1_is_ct;
    }
    const int t1 = std::max(0, team1Ct ? ctScore : tScore);
    const int t2 = std::max(0, team1Ct ? tScore : ctScore);
    const char* winner = t1 > t2 ? "team1" : t2 > t1 ? "team2" : "none";
    std::string mapName = ms.current_map;
    if (mapName.empty() && static_cast<size_t>(map) <= ctxOpt->maplist.size()) {
      mapName = ctxOpt->maplist[static_cast<size_t>(map - 1)];
    }
    Print("map-end: the engine ended map %d (%d-%d) and Ready Up had not; finishing it from the engine's score\n",
          map, t1, t2);
    FinishMapLocked(st, *ctxOpt, map, mapName, t1, t2, winner, /*forfeit=*/false);
  });
}

ReadyUpMode GetMode() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.mode;
}

const char* GetModeString() {
  return ModeToString(GetMode());
}

void SetModeIdle() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  StopDemoLocked(st);  // a dropped match must not leave its demo recording
  if (st.mode == ReadyUpMode::Practice) {
    // reset will happen from Tick (server thread), but we can mark it here.
    st.practiceResetPending = true;
  }
  st.mode = ReadyUpMode::Idle;
  st.externalName.clear();
  st.idleCfgExecuted = false;
  st.lastUi.clear();
  st.warmupRulesApplied = false;
  st.startTriggered = false;
  st.lifecycleMapNumber = 0;
  st.warmupEndedSent = false;
  st.goingLiveSent = false;
  st.mapResultEmittedForMapNumber = 0;
  st.seriesWinsTeam1 = 0;
  st.seriesWinsTeam2 = 0;
  ResetKnifeStateForMapLocked(st, /*mapNumber=*/0);
}

bool SetModeExternal(const std::string& name) {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  if (st.mode != ReadyUpMode::Idle && st.mode != ReadyUpMode::ScrimWarmup && st.mode != ReadyUpMode::External) {
    return false;
  }
  StopDemoLocked(st);
  st.mode = ReadyUpMode::External;
  st.externalName = name;
  st.externalTouchedGameMode = true;
  st.idleCfgExecuted = false;
  st.ready.clear();
  st.lastUi.clear();
  st.warmupRulesApplied = false;
  st.startTriggered = false;
  st.lifecycleMapNumber = 0;
  st.warmupEndedSent = false;
  st.goingLiveSent = false;
  st.mapResultEmittedForMapNumber = 0;
  st.seriesWinsTeam1 = 0;
  st.seriesWinsTeam2 = 0;
  ResetKnifeStateForMapLocked(st, /*mapNumber=*/0);
  return true;
}

std::string ExternalModeName() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.mode == ReadyUpMode::External ? st.externalName : std::string();
}

void SetModePractice() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  StopDemoLocked(st);
  st.mode = ReadyUpMode::Practice;
  st.externalName.clear();
  st.idleCfgExecuted = false;
  st.lastUi.clear();
  st.warmupRulesApplied = false;
  st.startTriggered = false;
  st.lifecycleMapNumber = 0;
  st.warmupEndedSent = false;
  st.goingLiveSent = false;
  st.practiceRulesApplied = false;
  st.practiceResetPending = false;
  st.mapResultEmittedForMapNumber = 0;
  st.seriesWinsTeam1 = 0;
  st.seriesWinsTeam2 = 0;
  ResetKnifeStateForMapLocked(st, /*mapNumber=*/0);
}

bool SetModeScrimWarmup() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  if (st.mode != ReadyUpMode::Idle) return false;
  st.mode = ReadyUpMode::ScrimWarmup;
  st.idleCfgExecuted = false;
  st.lastUi.clear();
  st.warmupRulesApplied = false;  // Tick() applies scrim warmup rules
  st.startTriggered = false;
  st.lastNotReadyChat = {};
  return true;
}

void SetModeMatchWarmupForRecovery() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  st.mode = ReadyUpMode::MatchWarmup;
  st.idleCfgExecuted = false;
  st.warmupRulesApplied = false;
  st.startTriggered = false;
}

bool ScrimGoLive(int restartSeconds) {
  auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt) return false;
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  if (st.mode != ReadyUpMode::MatchWarmup) return false;
  restartSeconds = std::max(1, std::min(10, restartSeconds));

  // Don't let MaybeGateMatchLocked re-apply (code-side) warmup rules or send the
  // "match loaded, type .r" prompt: everyone is already ready.
  st.warmupRulesApplied = true;
  st.matchLoadedChatSent = true;
  st.lastUi.clear();

  ApplyMatchCvarsLocked(*ctxOpt);
  bool any = false;
  // Always use the live baseline cfg for scrims (it ends with mp_warmup_end).
  if (ApplyPhase(LivePhase())) any = true;
  if (EnqueueServerCommand("mp_warmup_pausetimer 0")) any = true;
  if (EnqueueServerCommand("mp_warmup_end")) any = true;
  round_restore::EnableRoundBackups(ctxOpt->matchid, std::max(1, MatchStateGet().map_number));
  KeepRoundOpenUntilRestart(restartSeconds);
  const std::string restart = "mp_restartgame " + std::to_string(restartSeconds);
  if (EnqueueServerCommand(restart.c_str())) any = true;
  if (any) {
    st.startTriggered = true;
    st.lastGateCmd = std::chrono::steady_clock::now();
    DebugLine("modes: scrim go-live -> live rules + mp_warmup_end + mp_restartgame");
  }
  return any;
}

bool SwapTeamsNow() {
  if (!EnqueueServerCommand("mp_swapteams")) return false;
  g_teamSwapUntil.store(host::NowSeconds() + 3.0);
  return true;
}

bool GoLiveTriggered() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.startTriggered;
}

void OnMatchLoaded() {
  MatchEndCancelPending();
  ClearMapStats();
  PauseStateOnUnpaused();  // a new match never starts as paused (the last one's pause, if any)
  PauseStateResetUsage();
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  if (st.externalTouchedGameMode) {
    // An external mode (deathmatch) may have switched CS2's game mode. game_type / game_mode
    // take effect on the next map load, which the match load issues right after this: a match is
    // classic competitive.
    (void)EnqueueServerCommand("game_type 0");
    (void)EnqueueServerCommand("game_mode 1");
    st.externalTouchedGameMode = false;
    Print("modes: an external mode was on; game_type 0 / game_mode 1 (competitive) for the match\n");
  }
  if (const auto ctx = WebhookGetMatchContext(); ctx && ctx->wingman) st.wingmanGameMode = true;
  st.mode = ReadyUpMode::MatchWarmup;
  st.externalName.clear();
  st.idleCfgExecuted = false;
  st.ready.clear();
  st.lastUi.clear();
  st.warmupRulesApplied = false;
  st.startTriggered = false;
  (void)st.startSoon.Cancel();  // another match's start
  g_botFillWasEmpty = false;  // the empty-server grace counts from this match's load
  st.lifecycleMapNumber = 0;
  st.warmupEndedSent = false;
  st.goingLiveSent = false;
  st.mapResultEmittedForMapNumber = 0;
  st.seriesWinsTeam1 = 0;
  st.seriesWinsTeam2 = 0;
  ResetKnifeStateForMapLocked(st, /*mapNumber=*/0);
  readyup::persisted_match_state::PersistLiveFlag(false);
  st.recoveryGate = false;
  st.lastForceJoin.clear();
  st.matchLoadedChatSent = false;
  st.lastNotReadyChat = {};

  // Refresh MAT admins once per match load (best-effort) so admin status/prefixes
  // reflect recent changes without periodic polling.
  readyup::mat_admins::RefreshNow();
}

void OnMatchRoundStarted() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  if (st.mode == ReadyUpMode::MatchLive && st.liveRulesAgain) {
    // A forced start is live already. CS2 still puts its own values back on Match_Start (below).
    if (std::chrono::steady_clock::now() - st.lastGateCmd < std::chrono::milliseconds(900)) return;
    st.liveRulesAgain = false;
    (void)ApplyPhase(LivePhase());
    if (const auto ctx = WebhookGetMatchContext()) ApplyMatchCvarsLocked(*ctx);
    return;
  }
  if (st.mode != ReadyUpMode::MatchWarmup) return;

  // When warmup gating is enabled, a map's initial Round_Start (or other spurious
  // round starts) should NOT automatically mark the match as live. Only transition
  // once Ready Up actually triggered going-live (startTriggered), or when warmup
  // gating is disabled.
  if (st.warmupEnabled && !st.startTriggered) {
    // Warmup has no team damage. The map's game mode cfg (wingman: competitive2v2) can run
    // after warmup.cfg and turn friendly fire back on, so every warmup round says it again
    // (2026-10-15: teammates hurt each other in a wingman warmup).
    (void)EnqueueServerCommand("mp_friendlyfire 0");
    return;
  }
  // mp_restartgame 1 needs a second: a Round_Start inside that window belongs
  // to the round being replaced (e.g. the knife side-pick round), not to live.
  if (st.startTriggered && st.lastGateCmd.time_since_epoch().count() != 0 &&
      (std::chrono::steady_clock::now() - st.lastGateCmd) < std::chrono::milliseconds(900)) {
    DebugLine("modes: ignoring Round_Start right after the go-live restart");
    return;
  }

  st.mode = ReadyUpMode::MatchLive;
  st.warmupRulesApplied = false;
  st.startTriggered = false;
  st.liveRulesAgain = false;
  // CS2 (1.42) puts mp_maxrounds, mp_friendlyfire, mp_c4timer and mp_roundtime_defuse back to the
  // server's values on Match_Start, after the go-live restart: the live rules and the match's
  // cvars again, now that it has (CS2 dynamic check 2026-11-24: mp_maxrounds 4 -> 30 a second
  // after going live, so the 4-round live test never reached Game Over).
  (void)ApplyPhase(LivePhase());
  if (const auto ctx = WebhookGetMatchContext()) ApplyMatchCvarsLocked(*ctx);
  readyup::persisted_match_state::PersistLiveFlag(true);
  match_recovery::NoteProgress();
  WebhookSetHeartbeatStatus("live");
  // With the HUD the LIVE card says it (and .menu has the rules): no chat lines (Sivert,
  // 2026-11-24: "why does it spam the chat"). Without it, chat as before.
  // Players who turned the HUD off get the chat lines either way (ChatHudOff).
  const bool hudSays = HudScreensOn();
  if (!hudSays) text::ChatAll("match.live");
  else ChatHudOff("match.live");
  if (const auto ctx = WebhookGetMatchContext()) {
    const int mapNo = std::max(1, MatchStateGet().map_number);
    const std::string mapName = mapNo - 1 < static_cast<int>(ctx->maplist.size()) ? ctx->maplist[mapNo - 1] : "";
    for (const auto& line : GoLiveRulesLines(mapNo, std::max(1, ctx->num_maps), mapName, ctx->maxRounds,
                                              ctx->overtime_enabled, ctx->overtimeSegments, ctx->maxOvertimes,
                                              ctx->damageTiebreakEnabled)) {
      if (!hudSays) text::ChatAll(line.key, line.args);
      else ChatHudOff(line.key, line.args);
    }
  }
  GoLiveCardArm("go-live round start", /*restartPending=*/false);  // "LIVE · GO GO GO" + commands

  // Emit warmup/live lifecycle events once per map transition.
  // MatchZy-style semantics: warmup_ended then going_live.
  const auto ms = MatchStateGet();
  const int mapNumber = ms.map_number <= 0 ? 1 : ms.map_number;
  if (st.lifecycleMapNumber != mapNumber) {
    st.lifecycleMapNumber = mapNumber;
    st.warmupEndedSent = false;
    st.goingLiveSent = false;
  }
  if (!st.warmupEndedSent) {
    WebhookEmitWarmupEnded(mapNumber);
    st.warmupEndedSent = true;
  }
  if (!st.goingLiveSent) {
    WebhookEmitGoingLive(mapNumber);
    st.goingLiveSent = true;
    if (auto ctxLive = WebhookGetMatchContext()) BeginMapStats(*ctxLive, mapNumber);
  }

  // Start per-map demo recording when map goes live.
  StartDemoForMapLocked(st, mapNumber, ms.current_map);
}

bool ForceStartMatch(bool force) {
  auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt) return false;
  if (!EsportsGoLiveAllowed(force)) return false;  // valve without GOTV needs `force`
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);

  // Apply live rules + restart immediately.
  ApplyLiveRulesAndRestartLocked(st, *ctxOpt);
  st.mode = ReadyUpMode::MatchLive;
  st.lastUi.clear();
  st.warmupRulesApplied = false;
  st.startTriggered = false;
  st.liveRulesAgain = true;
  st.lastGateCmd = std::chrono::steady_clock::now();
  readyup::persisted_match_state::PersistLiveFlag(true);
  match_recovery::NoteProgress();
  WebhookSetHeartbeatStatus("live");

  // Emit warmup/live lifecycle events for force-start as well.
  const auto ms = MatchStateGet();
  const int mapNumber = ms.map_number <= 0 ? 1 : ms.map_number;
  if (st.lifecycleMapNumber != mapNumber) {
    st.lifecycleMapNumber = mapNumber;
    st.warmupEndedSent = false;
    st.goingLiveSent = false;
  }
  if (!st.warmupEndedSent) {
    WebhookEmitWarmupEnded(mapNumber);
    st.warmupEndedSent = true;
  }
  if (!st.goingLiveSent) {
    WebhookEmitGoingLive(mapNumber);
    st.goingLiveSent = true;
    if (auto ctxLive = WebhookGetMatchContext()) BeginMapStats(*ctxLive, mapNumber);
  }

  GoLiveCardArm("ru match start", /*restartPending=*/true);  // after the queued restart

  // Start per-map demo recording when map goes live (force-start path).
  StartDemoForMapLocked(st, mapNumber, ms.current_map);
  // Knife flow is irrelevant once we're forcing live.
  ResetKnifeStateForMapLocked(st, /*mapNumber=*/0);
  return true;
}

bool StartMatchKnifeFirst(bool force) {
  const auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt) return false;
  if (!EsportsGoLiveAllowed(force)) return false;
  {
    auto& st = St();
    std::lock_guard<std::mutex> lk(st.mu);
    // Everyone readied up just before the timer ran out: the knife round or the match is on already.
    if (st.startTriggered || st.mode == ReadyUpMode::MatchKnife || st.mode == ReadyUpMode::MatchLive) return true;
    const auto ms = MatchStateGet();
    if (IsKnifeForMap(*ctxOpt, ms.map_number <= 0 ? 1 : ms.map_number) && StartKnifeLocked(st, *ctxOpt)) return true;
  }
  return ForceStartMatch(force);
}

bool RequestMatchStart(bool force, bool knife, bool byAdmin) {
  const auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt) return false;
  if (!EsportsGoLiveAllowed(force)) return false;
  const long long unixMs =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  const long long notice = StartNoticeMs(ctxOpt->auto_start_at_ms, unixMs);
  bool counting = false, knifeRound = false;
  {
    auto& st = St();
    std::lock_guard<std::mutex> lk(st.mu);
    if (st.mode == ReadyUpMode::MatchWarmup && !st.startTriggered && notice > 0) {
      if (st.startSoon.Active()) {
        st.startSoonForce = st.startSoonForce || force;
        return true;
      }
      const auto ms = MatchStateGet();
      knifeRound = knife && FeatureEnabled(Feature::Knife) && IsKnifeForMap(*ctxOpt, ms.map_number <= 0 ? 1 : ms.map_number);
      st.startSoonForce = force;
      st.startSoonKnife = knifeRound;
      st.startSoonAdmin = byAdmin;
      (void)st.startSoon.Step(SteadyMs(), notice);
      st.lastUi.clear();
      counting = true;
    }
  }
  if (!counting) return knife ? StartMatchKnifeFirst(force) : ForceStartMatch(force);
  const int secs = static_cast<int>((notice + 999) / 1000);
  Print("match: started %s; %s in %ds\n", byAdmin ? "by an admin" : "by the platform", knifeRound ? "knife round" : "going live", secs);
  ChatUnlessHud(HudReplacesChat(), knifeRound ? "spec.knife_in" : "spec.live_in", {{"seconds", std::to_string(secs)}});
  return true;
}

// The countdown of RequestMatchStart is over: start. Before Tick takes the lock, the starts take it.
static void StartSoonTick() {
  bool force = false, knife = false;
  {
    auto& st = St();
    std::lock_guard<std::mutex> lk(st.mu);
    if (!st.startSoon.Active()) return;
    // Everyone got ready in the meantime, or the match is gone.
    if (st.mode != ReadyUpMode::MatchWarmup || st.startTriggered || !WebhookGetMatchContext()) {
      (void)st.startSoon.Cancel();
      return;
    }
    if (!st.startSoon.Step(SteadyMs(), 0)) return;
    (void)st.startSoon.Cancel();
    force = st.startSoonForce;
    knife = st.startSoonKnife;
  }
  if (knife ? StartMatchKnifeFirst(force) : ForceStartMatch(force)) return;
  PrintLine("match: the start did not go through (GOTV went away under the valve ruleset?)");
  text::ChatAll("reply.start_needs_gotv");
}

bool RestartMatch() {
  auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt) return false;
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  (void)st.startSoon.Cancel();

  // Stop any running demo when restarting back to warmup.
  StopDemoLocked(st);
  MatchEndCancelPending();
  ClearMapStats();

  // Return to warmup gating and restart.
  st.mode = ReadyUpMode::MatchWarmup;
  st.idleCfgExecuted = false;
  st.ready.clear();
  st.lastUi.clear();
  st.warmupRulesApplied = false;
  st.startTriggered = false;
  st.lifecycleMapNumber = 0;
  st.warmupEndedSent = false;
  st.goingLiveSent = false;
  st.mapResultEmittedForMapNumber = 0;
  st.seriesWinsTeam1 = 0;
  st.seriesWinsTeam2 = 0;
  ResetKnifeStateForMapLocked(st, /*mapNumber=*/0);
  readyup::persisted_match_state::PersistLiveFlag(false);
  st.recoveryGate = false;
  WebhookSetHeartbeatStatus("warmup");

  // Best-effort reset scoreboard state.
  (void)EnqueueServerCommand("mp_restartgame 1");
  return true;
}

bool TeamLockRefusesJoin(uint64_t steamid64, int team) {
  if (steamid64 == 0) return false;
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  if (st.mode != ReadyUpMode::MatchWarmup && st.mode != ReadyUpMode::MatchKnife &&
      st.mode != ReadyUpMode::MatchLive) {
    return false;
  }
  const auto ctx = WebhookGetMatchContext();
  if (!ctx || ctx->slug == "scrim") return false;
  if (ctx->spectators.count(steamid64)) return team != 1;  // casters stay spectators
  if (!ctx->roster_team.count(steamid64) && WhitelistGuest(steamid64)) return team != 1;  // tv.so casters too
  auto it = ctx->roster_team.find(steamid64);
  if (it == ctx->roster_team.end()) return false;  // not on the roster: the whitelist handles them
  const bool team1Ct = st.mode == ReadyUpMode::MatchLive ? Team1IsCtNow(*ctx) : [&] {
    const int mapNum = std::max(1, MatchStateGet().map_number);
    if (static_cast<size_t>(mapNum) <= ctx->map_sides.size()) {
      return ctx->map_sides[static_cast<size_t>(mapNum - 1)] != "team2_ct";
    }
    return true;
  }();
  const int want = ((it->second == WebhookTeam::Team1) == team1Ct) ? 3 : 2;
  return team != want;
}

bool EndMatchResetServer() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  (void)st.startSoon.Cancel();

  // Stop any running demo when ending match/resetting server.
  StopDemoLocked(st);
  MatchEndCancelPending();
  ClearMapStats();
  // A pause belongs to its match (an admin pause, a failover resume's pause): the next match on
  // this server must not start as paused.
  PauseStateOnUnpaused();
  PauseStateResetUsage();

  // Put server back into a neutral state regardless of match context.
  const bool ok = ResetServerRulesAndRestartLocked(st);
  st.mode = ReadyUpMode::Idle;
  st.externalName.clear();  // externalTouchedGameMode stays for the next match load
  st.idleCfgExecuted = false;
  st.ready.clear();
  st.lastUi.clear();
  st.warmupRulesApplied = false;
  st.startTriggered = false;
  st.practiceRulesApplied = false;
  st.practiceResetPending = false;
  st.lifecycleMapNumber = 0;
  st.warmupEndedSent = false;
  st.goingLiveSent = false;
  st.mapResultEmittedForMapNumber = 0;
  st.seriesWinsTeam1 = 0;
  st.seriesWinsTeam2 = 0;
  ResetKnifeStateForMapLocked(st, /*mapNumber=*/0);
  WebhookSetHeartbeatStatus("idle");
  readyup::persisted_match_state::ClearActiveMatch();
  st.recoveryGate = false;
  return ok;
}

void ModesSetSeriesWins(int team1, int team2) {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  st.seriesWinsTeam1 = std::max(0, team1);
  st.seriesWinsTeam2 = std::max(0, team2);
}

std::pair<int, int> ModesGetSeriesWins() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return {st.seriesWinsTeam1, st.seriesWinsTeam2};
}

void SetRecoveryGate(bool enabled) {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  st.recoveryGate = enabled;
  if (enabled) {
    st.warmupHtml = "<b><font color='yellow'>Ready Up</font></b><br>"
                    "Recovered match.<br>"
                    "Waiting for all players to connect + ready.<br>"
                    "Type <b>.r</b> to ready up.";
    // Prevent warmup rule application from overriding recovered match state.
    st.warmupRulesApplied = true;
    // Prevent warmup->live transition logic from firing implicitly.
    st.startTriggered = true;
  } else if (st.warmupHtml.find("Recovered match") != std::string::npos) {
    // Restore default message if we previously set a recovery banner.
    st.warmupHtml = "<b><font color='yellow'>Ready Up</font></b><br>"
                    "You are not ready yet.<br>"
                    "Type <b>.r</b> to ready up.";
  }
}

bool RecoveryGateEnabled() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.recoveryGate;
}

long long MatchCountdownMsLeft() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  const long long now = SteadyMs();
  const long long ready = st.readyCountdown.MsLeft(now), soon = st.startSoon.MsLeft(now);
  return ready < 0 ? soon : soon < 0 ? ready : std::min(ready, soon);
}

StartSoonInfo StartSoonGet() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  StartSoonInfo out;
  const long long now = SteadyMs();
  const long long ready = st.readyCountdown.MsLeft(now);
  out.msLeft = st.startSoon.MsLeft(now);
  if (ready >= 0 && ready < out.msLeft) out.msLeft = -1;  // everyone is ready, and that is sooner
  out.knife = st.startSoonKnife;
  out.byAdmin = st.startSoonAdmin;
  return out;
}

void ApplyTeamNamesNow() {
  std::vector<std::string> cmds;
  AppendTeamNameCmds(&cmds);
  for (const auto& c : cmds) (void)EnqueueServerCommand(c.c_str());
}

void ApplyMatchCvarsNow() {
  auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt) return;
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  ApplyMatchCvarsLocked(*ctxOpt);
}

static std::optional<const char*> DetermineMapWinnerIfComplete(const WebhookMatchContext& ctx,
                                                              int team1Score,
                                                              int team2Score) {
  team1Score = std::max(0, team1Score);
  team2Score = std::max(0, team2Score);
  const int maxRounds = std::max(1, ctx.maxRounds);
  const int winTargetReg = (maxRounds / 2) + 1;

  const int sum = team1Score + team2Score;

  // Playout: every regulation round (and every round of an overtime block) is played.
  if (match_settings::PlayoutOn(&ctx) &&
      PlayoutRoundsLeft(maxRounds, ctx.overtime_enabled, ctx.overtimeSegments, ctx.maxOvertimes, team1Score, team2Score)) {
    return std::nullopt;
  }

  auto winnerByDamage = [&]() -> std::optional<const char*> {
    if (!ctx.damageTiebreakEnabled) return std::nullopt;
    const auto dmg = GetRosterTeamDamageTotals();
    if (dmg.first > dmg.second) return "team1";
    if (dmg.second > dmg.first) return "team2";
    return std::nullopt;
  };

  // Regulation win (including clinch before maxRounds and the final maxRounds round).
  if (sum <= maxRounds) {
    if (team1Score >= winTargetReg && team1Score != team2Score) return "team1";
    if (team2Score >= winTargetReg && team1Score != team2Score) return "team2";
    // Not complete yet.
    if (sum < maxRounds) return std::nullopt;
  }

  // No overtime: allow draw at maxRounds tie.
  if (!ctx.overtime_enabled) {
    if (team1Score != team2Score) {
      return team1Score > team2Score ? "team1" : "team2";
    }
    // Regulation tie: resolve via damage when enabled.
    if (auto w = winnerByDamage()) return *w;
    // If damage is tied and sudden death is enabled, keep playing (requires server OT enabled).
    if (ctx.damageTiebreakEnabled && ctx.suddenDeathOnDamageTie) return std::nullopt;
    return "none";
  }

  const int seg = std::max(1, ctx.overtimeSegments);
  const int roundsPastReg = std::max(0, sum - maxRounds);
  const int blockSize = 2 * seg;
  if (blockSize <= 0) return std::nullopt;

  // Overtime cap reached: resolve ties by damage, or sudden-death if damage tied.
  if (ctx.maxOvertimes >= 0) {
    const int capRounds = ctx.maxOvertimes * blockSize;
    if (roundsPastReg >= capRounds) {
      if (team1Score != team2Score) {
        // Sudden death beyond the cap: first team to lead wins.
        return team1Score > team2Score ? "team1" : "team2";
      }
      if (auto w = winnerByDamage()) return *w;
      if (ctx.damageTiebreakEnabled && ctx.suddenDeathOnDamageTie) return std::nullopt;
      return "none";
    }
  }

  // Overtime enabled: first team to reach tieStart + seg + 1 wins the OT block.
  if (team1Score != team2Score) {
    // 0-based OT index of the round that just ended: the last round of a block (roundsPastReg ==
    // blockSize, e.g. 16-14 in MR12 + MR3 OT) still belongs to that block, not the next one.
    const int blockIndex = roundsPastReg > 0 ? (roundsPastReg - 1) / blockSize : 0;
    const int tieStart = (maxRounds / 2) + (blockIndex * seg);
    const int winTargetOt = tieStart + seg + 1;
    if (team1Score >= winTargetOt) return "team1";
    if (team2Score >= winTargetOt) return "team2";
  }

  return std::nullopt;
}

void OnMatchRoundEnded(int map_number, int team1_score, int team2_score, const std::string& map_name) {
  auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt) return;

  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);

  if (map_number <= 0) map_number = 1;
  if (st.mapResultEmittedForMapNumber == map_number) {
    return;
  }

  const auto winnerOpt = DetermineMapWinnerIfComplete(*ctxOpt, team1_score, team2_score);
  if (!winnerOpt) return;
  const char* winner = *winnerOpt;

  // Prefer config maplist name for this map number.
  std::string map = map_name;
  if (map.empty()) {
    if (static_cast<size_t>(map_number) >= 1 && static_cast<size_t>(map_number) <= ctxOpt->maplist.size()) {
      map = ctxOpt->maplist[static_cast<size_t>(map_number - 1)];
    }
  }

  FinishMapLocked(st, *ctxOpt, map_number, map, team1_score, team2_score, winner, /*forfeit=*/false);
}

namespace {
// The map is decided: map_result, series score, postgame, MatchEndOnMapComplete. forfeit: the
// series ends here with `winner` as the series winner.
static void FinishMapLocked(State& st, const WebhookMatchContext& ctx, int map_number, const std::string& map,
                            int team1_score, int team2_score, const char* winner, bool forfeit) {
  const WebhookMatchContext* ctxOpt = &ctx;
  // Update series score (maps won). A drawn map counts as played.
  if (std::strcmp(winner, "team1") == 0) st.seriesWinsTeam1 += 1;
  else if (std::strcmp(winner, "team2") == 0) st.seriesWinsTeam2 += 1;

  // map_result with the map's final player stats (the round that decided it is already closed in
  // the stats model) and the series score after this map.
  stats::MapStats mapStats;
  {
    std::lock_guard<std::recursive_mutex> slk(stats::Mutex());
    mapStats = stats::Current().Snapshot();
  }
  WebhookEmitMapResult(map_number, map.empty() ? "" : map.c_str(), std::max(0, team1_score), std::max(0, team2_score),
                       winner, mapStats, st.seriesWinsTeam1, st.seriesWinsTeam2);
  st.mapResultEmittedForMapNumber = map_number;

  const int totalMaps =
      ctxOpt->num_maps > 0 ? ctxOpt->num_maps : static_cast<int>(ctxOpt->maplist.size());
  const int remaining = RemainingMaps(totalMaps, static_cast<int>(ctxOpt->maplist.size()), map_number);
  bool seriesOver =
      forfeit || IsSeriesOver(totalMaps, remaining, st.seriesWinsTeam1, st.seriesWinsTeam2, ctxOpt->clinch_series);

  // map_number is 1-based; the next map is maplist[map_number].
  std::string nextMap;
  if (!seriesOver) {
    const size_t nextIndex = static_cast<size_t>(map_number);
    if (nextIndex < ctxOpt->maplist.size()) nextMap = ctxOpt->maplist[nextIndex];
    // No next map in the list: end the series instead of getting stuck.
    if (nextMap.empty()) seriesOver = true;
  }

  // Postgame until match_end.cpp starts the next map (ModesBeginNextMapWarmup) or unloads
  // the match (ModesFinishSeriesResetToIdle) once the demo is flushed.
  st.mode = ReadyUpMode::Postgame;
  st.startTriggered = false;
  st.warmupRulesApplied = false;
  st.demoRecording = false;  // demo_recorder stops it after the GOTV flush
  WebhookSetHeartbeatStatus("postgame");

  MapEndInput in;
  in.mapNumber = map_number;
  in.mapName = map;
  in.winner = winner;
  in.team1Score = std::max(0, team1_score);
  in.team2Score = std::max(0, team2_score);
  in.team1SeriesScore = st.seriesWinsTeam1;
  in.team2SeriesScore = st.seriesWinsTeam2;
  in.seriesOver = seriesOver;
  in.nextMap = nextMap;
  if (forfeit) in.seriesWinner = winner;
  // Tied after the overtimes and still won: the damage tiebreak decided it. Say so, with the numbers.
  const bool won = std::strcmp(winner, "team1") == 0 || std::strcmp(winner, "team2") == 0;
  if (!forfeit && won && in.team1Score == in.team2Score) {
    const auto dmg = GetRosterTeamDamageTotals();
    in.decidedByDamage = true;
    in.team1Damage = dmg.first;
    in.team2Damage = dmg.second;
    const std::string winnerName = std::strcmp(winner, "team1") == 0 ? ctx.team1_name : ctx.team2_name;
    text::EventAll("match.damage_decides",
                       {{"score1", std::to_string(in.team1Score)}, {"score2", std::to_string(in.team2Score)},
                        {"winner", winnerName}, {"team1", ctx.team1_name}, {"damage1", std::to_string(dmg.first)},
                        {"damage2", std::to_string(dmg.second)}, {"team2", ctx.team2_name}});
  }
  (void)MatchEndOnMapComplete(in);
  match_recovery::NoteProgress();  // map_over + the series score (crash recovery)
}
}  // namespace

bool ForfeitCurrentMap(WebhookTeam loser, const char* reason) {
  auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt || (loser != WebhookTeam::Team1 && loser != WebhookTeam::Team2)) return false;
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  if (st.mode != ReadyUpMode::MatchLive) return false;
  const auto ms = MatchStateGet();
  const int mapNumber = ms.map_number <= 0 ? 1 : ms.map_number;
  if (st.mapResultEmittedForMapNumber == mapNumber) return false;
  const char* loserStr = loser == WebhookTeam::Team1 ? "team1" : "team2";
  const char* winner = loser == WebhookTeam::Team1 ? "team2" : "team1";
  const std::string why = reason ? reason : "";
  if (PauseStateGet().paused) {
    (void)EnqueueServerCommand("mp_unpause_match");
    PauseStateOnUnpaused();
  }
  std::string map = ms.current_map;
  if (map.empty() && static_cast<size_t>(mapNumber) <= ctxOpt->maplist.size()) {
    map = ctxOpt->maplist[static_cast<size_t>(mapNumber - 1)];
  }
  Print("forfeit: %s (%s) forfeits map %d (%s) at %d-%d -> %s wins\n", loserStr, why.c_str(), mapNumber,
        map.c_str(), ms.team1_score, ms.team2_score, winner);
  WebhookEnqueueEvent(std::string("{\"event\":\"match_forfeit\",\"matchid\":") + std::to_string(ctxOpt->matchid) +
                      ",\"map_number\":" + std::to_string(mapNumber) + ",\"team\":\"" + loserStr +
                      "\",\"reason\":\"" + why + "\"}");
  if (signals::Enabled()) {
    status::Json d = status::Json::Object();
    d["team"] = loserStr;
    d["reason"] = why;
    signals::Emit("forfeit", std::move(d));
  }
  FinishMapLocked(st, *ctxOpt, mapNumber, map, ms.team1_score, ms.team2_score, winner, /*forfeit=*/true);
  return true;
}

// Unloads the match and returns to idle (series over; match_end.cpp calls this after the
// kick delay).
static void ResetToIdleAfterSeriesLocked(State& st) {
  // reset_cvars_on_series_end 0: the cvars stay as the match left them (match_settings.h); the
  // team names go (they are the match's) and the game restarts as usual.
  if (match_settings::ResetCvarsOnSeriesEnd()) {
    (void)ResetServerRulesAndRestartLocked(st);
  } else {
    Print("match: series over; cvars kept (ru_reset_cvars_on_series_end 0)\n");
    cvar_snapshot::Discard();  // the match values are the server's values from now on
    for (const char* c : {"mp_teamname_1 \"\"", "mp_teamname_2 \"\"", "mp_teamflag_1 \"\"", "mp_teamflag_2 \"\"",
                          "mp_restartgame 1"}) {
      (void)EnqueueServerCommand(c);
    }
  }
  st.mode = ReadyUpMode::Idle;
  st.idleCfgExecuted = false;
  st.ready.clear();
  st.lastUi.clear();
  st.warmupRulesApplied = false;
  st.startTriggered = false;
  st.practiceRulesApplied = false;
  st.practiceResetPending = false;
  st.lifecycleMapNumber = 0;
  st.warmupEndedSent = false;
  st.goingLiveSent = false;
  st.mapResultEmittedForMapNumber = 0;
  st.seriesWinsTeam1 = 0;
  st.seriesWinsTeam2 = 0;
  st.demoRecording = false;
  ResetKnifeStateForMapLocked(st, /*mapNumber=*/0);
  st.recoveryGate = false;
  WebhookSetHeartbeatStatus("idle");
}

void ModesBeginNextMapWarmup() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  if (st.mode != ReadyUpMode::Postgame) return;
  PauseStateResetUsage();
  st.mode = ReadyUpMode::MatchWarmup;
  st.idleCfgExecuted = false;
  st.ready.clear();
  st.lastUi.clear();
  st.warmupRulesApplied = false;
  st.startTriggered = false;
  st.lifecycleMapNumber = 0;
  st.warmupEndedSent = false;
  st.goingLiveSent = false;
  WebhookSetHeartbeatStatus("warmup");
}

void ModesFinishSeriesResetToIdle() {
  WebhookClearMatchContext();
  readyup::persisted_match_state::ClearActiveMatch();
  ClearMapStats();
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  ResetToIdleAfterSeriesLocked(st);
}

bool KnifeForCurrentMap(const WebhookMatchContext& ctx) {
  const auto ms = MatchStateGet();
  return IsKnifeForMap(ctx, ms.map_number <= 0 ? 1 : ms.map_number);
}

bool StartKnifeRound() {
  auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt) return false;
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return StartKnifeLocked(st, *ctxOpt);
}

KnifePhase GetKnifePhase() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.mode == ReadyUpMode::MatchKnife ? st.knifePhase : KnifePhase::None;
}

const char* KnifePhaseString() {
  switch (GetKnifePhase()) {
    case KnifePhase::Starting: return "starting";
    case KnifePhase::Running: return "running";
    case KnifePhase::Picking: return "pick";
    default: return nullptr;
  }
}

void KnifeOnRoundStart(int map_number, const char* source) {
  auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt) return;
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  if (st.mode != ReadyUpMode::MatchKnife) return;
  if (st.knifePhase == KnifePhase::Picking && st.knifePickWaiting) {
    OpenKnifePickLocked(st, *ctxOpt, source ? source : "round start");
    return;
  }
  if (st.knifePhase != KnifePhase::Starting) return;  // running (dup source) or the pick round

  // mp_restartgame 1 takes a second; a Round_Start before that is stale.
  const auto now = std::chrono::steady_clock::now();
  if ((now - st.knifeTriggeredAt) < std::chrono::milliseconds(800)) {
    Debug("knife: ignoring Round_Start (%s) right after the knife restart\n", source ? source : "?");
    return;
  }
  if (map_number <= 0) map_number = 1;
  st.knifeMapNumber = map_number;
  st.knifePhase = KnifePhase::Running;
  KnifeTrackerReset(/*active=*/true);

  if (!st.knifeStartedSent) {
    WebhookEmitKnifeRoundStarted(map_number);
    st.knifeStartedSent = true;
  }
  Print("knife: round started (via %s)\n", source ? source : "?");
  if (!HudReplacesChat()) text::ChatAll("knife.started");
}

void KnifeOnRoundEnd(int map_number, int csWinnerTeamNum, bool elimination, const char* source,
                     const std::string& notice) {
  auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt) return;
  const auto& ctx = *ctxOpt;

  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  if (st.mode != ReadyUpMode::MatchKnife) return;
  if (st.knifePhase != KnifePhase::Running) {
    Debug("knife: round end (%s %s) ignored in phase %d\n", source ? source : "?", notice.c_str(),
          static_cast<int>(st.knifePhase));
    return;
  }
  if (map_number <= 0) map_number = 1;

  int winnerCs = 0;
  std::string why;     // the log line
  std::string whyKey;  // knife.won_<reason> (locales)
  text::Args whyArgs;
  if (elimination && (csWinnerTeamNum == 2 || csWinnerTeamNum == 3)) {
    winnerCs = csWinnerTeamNum;
    st.knifeReasonShort = "elimination";
    why = std::string(CsSideName(winnerCs)) + " eliminated the other team";
    whyKey = "knife.won_elimination";
    whyArgs = {{"side", CsSideName(winnerCs)}};
  } else {
    // Time ran out / draw: more players alive, then more HP left, then random.
    const KnifeSideStats ct = KnifeTrackerStats(3);
    const KnifeSideStats t = KnifeTrackerStats(2);
    const std::string counts = "CT " + std::to_string(ct.alive) + " alive/" + std::to_string(ct.hp) + " HP vs T " +
                               std::to_string(t.alive) + " alive/" + std::to_string(t.hp) + " HP";
    whyArgs = {{"ct_alive", std::to_string(ct.alive)}, {"ct_hp", std::to_string(ct.hp)},
               {"t_alive", std::to_string(t.alive)}, {"t_hp", std::to_string(t.hp)}};
    if (ct.alive != t.alive) {
      winnerCs = ct.alive > t.alive ? 3 : 2;
      st.knifeReasonShort = "more alive";
      why = "time ran out, more players alive (" + counts + ")";
      whyKey = "knife.won_more_alive";
    } else if (ct.hp != t.hp) {
      winnerCs = ct.hp > t.hp ? 3 : 2;
      st.knifeReasonShort = "more HP";
      why = "time ran out, more HP left (" + counts + ")";
      whyKey = "knife.won_more_hp";
    } else {
      std::random_device rd;
      std::mt19937 gen(rd());
      winnerCs = std::uniform_int_distribution<int>(0, 1)(gen) == 0 ? 3 : 2;
      st.knifeReasonShort = "coin flip";
      why = "time ran out, dead even (" + counts + "), random pick";
      whyKey = "knife.won_coin_flip";
    }
  }

  st.knifeWinnerCs = winnerCs;
  // Knife round is played with team1 on CT.
  st.knifeWinner = (winnerCs == 3) ? WebhookTeam::Team1 : WebhookTeam::Team2;
  st.knifeEndedSent = true;
  st.knifePhase = KnifePhase::Picking;
  st.knifeAwaitingPick = false;  // opens with the next round (OpenKnifePickLocked)
  st.knifePickWaiting = true;
  st.knifeEndedAt = std::chrono::steady_clock::now();
  st.knifeReminderSent = false;
  KnifeTrackerReset(/*active=*/false);
  WebhookEmitKnifeRoundEnded(map_number, st.knifeWinner == WebhookTeam::Team2 ? "team2" : "team1");

  if (st.knifeLogdetailSet) {
    (void)EnqueueServerCommand("mp_logdetail 0");
    st.knifeLogdetailSet = false;
  }

  int sec = (ctx.slug == "scrim") ? Cfg().knife_pick_seconds : ctx.knifeDecisionSeconds;
  sec = std::max(5, std::min(300, sec));
  int humansOnWinner = 0;
  for (const auto& h : ListHumans()) {
    if (h.team == winnerCs) humansOnWinner++;
  }
  const bool botsOnly = (humansOnWinner == 0);
  if (botsOnly) sec = 3;  // nobody to ask (bots won): keep sides
  st.knifePickSeconds = sec;
  st.knifePickBotsOnly = botsOnly;
  // Back to warmup while the winners pick (Sivert, 2027-01-01): the next round has guns and money
  // (warmup_money.h fills it up). It was the knife round going on, with everybody respawning in it
  // right after "CTs win". Nobody respawns until that round has started (OpenKnifePickLocked). No
  // mp_restartgame: it cut the "CTs win" off, and CS2's match start banner covered the side menu.
  if (botsOnly) (void)EnqueueServerCommand("mp_ignore_round_win_conditions 1");
  else SendPickWarmup(/*respawn=*/false);
  st.knifePickDeadline = {};  // set when the pick opens

  const std::string name = KnifeWinnerNameLocked(st, ctx);
  Print("knife: winner=%s (%s) via %s notice=%s: %s; pick window %ds from the next round%s\n", CsSideName(winnerCs),
        st.knifeWinner == WebhookTeam::Team2 ? "team2" : "team1", source ? source : "?", notice.c_str(), why.c_str(),
        sec, botsOnly ? " (no humans on the winning side)" : "");
  if (!HudReplacesChat()) {
    whyArgs.emplace_back("team", name);
    text::ChatAll(whyKey, whyArgs);
  }
  // The pick prompt (or "bots won, sides stay") comes when the pick opens, with the next round.
}

bool KnifeApplySideChoice(const std::string& choice,
                          uint64_t pickerSteamid64,
                          const std::string& pickerName,
                          bool isAdminOverride) {
  (void)isAdminOverride;
  auto ctxOpt = WebhookGetMatchContext();
  if (!ctxOpt) return false;
  const auto& ctx = *ctxOpt;

  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  if (st.mode != ReadyUpMode::MatchKnife) return false;

  const int mapNumber = st.knifeMapNumber > 0 ? st.knifeMapNumber : 1;
  return ApplyKnifeSideChoiceLocked(st, ctx, mapNumber, choice, pickerSteamid64, pickerName);
}

bool KnifeIsAwaitingPick() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.mode == ReadyUpMode::MatchKnife && st.knifeAwaitingPick;
}

KnifeHudInfo KnifeHudSnapshot() {
  KnifeHudInfo out;
  auto ctxOpt = WebhookGetMatchContext();
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  if (st.mode != ReadyUpMode::MatchKnife) return out;
  out.phase = st.knifePhase;
  out.winnerCs = st.knifeWinnerCs;
  out.reasonShort = st.knifeReasonShort;
  out.pickOpen = st.knifeAwaitingPick;
  if (ctxOpt && st.knifePhase == KnifePhase::Picking) {
    out.winnerName = KnifeWinnerNameLocked(st, *ctxOpt);
    // Only the captain picks when the match names one (Sivert, 2026-11-24).
    out.captain = st.knifeWinner == WebhookTeam::Team1   ? ctxOpt->team1_captain_steamid64
                  : st.knifeWinner == WebhookTeam::Team2 ? ctxOpt->team2_captain_steamid64
                                                         : 0;
    if (out.captain) {
      const auto n = ctxOpt->roster_names.find(out.captain);
      out.captainName = n != ctxOpt->roster_names.end() && !n->second.empty() ? n->second : out.winnerName;
    }
  }
  if (st.knifePhase == KnifePhase::Picking && st.knifePickDeadline.time_since_epoch().count() != 0) {
    const auto left =
        std::chrono::duration_cast<std::chrono::milliseconds>(st.knifePickDeadline - std::chrono::steady_clock::now())
            .count();
    out.secondsLeft = static_cast<int>(std::max<long long>(0, (left + 999) / 1000));
  }
  return out;
}

uint64_t KnifeWinnerCaptain() { return KnifeHudSnapshot().captain; }

const char* KnifeWinnerTeamString() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  if (st.knifeWinner == WebhookTeam::Team1) return "team1";
  if (st.knifeWinner == WebhookTeam::Team2) return "team2";
  return "unknown";
}

bool ToggleReady(uint64_t steamid64) {
  if (steamid64 == 0) return false;
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  const bool cur = (st.ready.find(steamid64) != st.ready.end() && st.ready[steamid64]);
  st.ready[steamid64] = !cur;
  return !cur;
}

bool IsReady(uint64_t steamid64) {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  auto it = st.ready.find(steamid64);
  return it != st.ready.end() && it->second;
}

bool SetReady(uint64_t steamid64, bool ready) {
  if (steamid64 == 0) return false;
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  const bool prev = (st.ready.find(steamid64) != st.ready.end() && st.ready[steamid64]);
  st.ready[steamid64] = ready;
  return prev;
}

void ClearReady(uint64_t steamid64) {
  if (steamid64 == 0) return;
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  st.ready.erase(steamid64);
  st.lastUi.erase(steamid64);
}

void ClearReadyStates() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  st.ready.clear();
  st.lastUi.clear();
}

void SetWarmupEnabled(bool enabled) {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  st.warmupEnabled = enabled;
}

bool WarmupEnabled() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.warmupEnabled;
}

void SetWarmupHtmlMessage(std::string html) {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  if (html.empty()) {
    st.warmupHtml = "<b><font color='yellow'>Ready Up</font></b><br>"
                    "You are not ready yet.<br>"
                    "Type <b>.r</b> to ready up.";
    st.warmupHtmlCustom = false;
    return;
  }
  st.warmupHtml = std::move(html);
  st.warmupHtmlCustom = true;
}

std::string WarmupHtmlCustom() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.warmupHtmlCustom ? st.warmupHtml : std::string();
}

std::string WarmupHtmlMessage() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.warmupHtml;
}

void SetCfgExecEnabled(bool enabled) {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  st.cfgExecEnabled = enabled;
  // If enabling while already idle, allow idle cfg to run once.
  if (enabled && st.mode == ReadyUpMode::Idle) {
    st.idleCfgExecuted = false;
  }
}

bool CfgExecEnabled() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.cfgExecEnabled;
}

void SetWarmupRespawnEnabled(bool enabled) {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  st.warmupRespawn = enabled;
  st.warmupRulesApplied = false;  // re-apply
}

bool WarmupRespawnEnabled() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.warmupRespawn;
}

void SetWarmupIgnoreWinConditions(bool enabled) {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  st.warmupIgnoreWin = enabled;
  st.warmupRulesApplied = false;
}

bool WarmupIgnoreWinConditions() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.warmupIgnoreWin;
}

void SetWarmupRoundTimeMinutes(int minutes) {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  st.warmupRoundTimeMinutes = std::max(1, std::min(120, minutes));
  st.warmupRulesApplied = false;
}

int WarmupRoundTimeMinutes() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.warmupRoundTimeMinutes;
}

void SetWarmupStartMoney(int amount) {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  st.warmupStartMoney = std::max(0, std::min(60000, amount));
  // Keep invariant: max >= start
  st.warmupMaxMoney = std::max(st.warmupMaxMoney, st.warmupStartMoney);
  st.warmupRulesApplied = false;
}

int WarmupStartMoney() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.warmupStartMoney;
}

void SetWarmupMaxMoney(int amount) {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  st.warmupMaxMoney = std::max(0, std::min(60000, amount));
  // Keep invariant: max >= start
  st.warmupStartMoney = std::min(st.warmupStartMoney, st.warmupMaxMoney);
  st.warmupRulesApplied = false;
}

int WarmupMaxMoney() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.warmupMaxMoney;
}

void SetWarmupBuyAnywhereEnabled(bool enabled) {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  st.warmupBuyAnywhere = enabled;
  st.warmupRulesApplied = false;
}

bool WarmupBuyAnywhereEnabled() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.warmupBuyAnywhere;
}

void SetWarmupInfiniteAmmoEnabled(bool enabled) {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  st.warmupInfiniteAmmo = enabled;
  st.warmupRulesApplied = false;
}

bool WarmupInfiniteAmmoEnabled() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  return st.warmupInfiniteAmmo;
}

std::atomic<double> g_lastRoundStartAt{0};

void ModesObserveRoundStart() { g_lastRoundStartAt = host::NowSeconds(); }

// CS2's BeginMatch after the warmup end usually restarts the round. On some maps
// (surf_utopia_njv, 2026-10-27) no round follows, and a player who joined stays in the team-select
// view, unspawned, for good. Practice: no round_start within 3 s, restart it ourselves.
// round_start fires just before begin_new_match in the same frame, so "after" allows a second; and
// our own restart's BeginMatch never restarts again (at most one per 10 s).
std::atomic<double> g_lastFallbackRestartAt{-100};

void ModesObserveBeginMatch() {
  const double at = host::NowSeconds();
  ScheduleOnGameThread(3.0, [at]() {
    if (g_lastRoundStartAt.load() >= at - 1.0) return;
    const double now = host::NowSeconds();
    if (now - g_lastFallbackRestartAt.load() < 10.0) return;
    auto& st = St();
    std::lock_guard<std::mutex> lk(st.mu);
    if (st.mode != ReadyUpMode::Practice) return;
    if (EnqueueServerCommand("mp_restartgame 1")) {
      g_lastFallbackRestartAt = now;
      PrintLine("practice: no round after BeginMatch; mp_restartgame 1");
    }
  });
}

void OnNativeWarmupStarted(const char* source) {
  if (IsDisabled()) return;
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  const ReadyUpMode m = st.mode;
  const bool emulated = (m == ReadyUpMode::Idle || m == ReadyUpMode::ScrimWarmup || m == ReadyUpMode::MatchWarmup ||
                         m == ReadyUpMode::MatchKnife);
  // Practice has no warmup either. After a map change or a restart, CS2 starts its warmup after
  // prac.cfg (and its mp_warmup_end) already ran, so practice sat in CS2's warmup until `.prac`.
  // A live map has no warmup either: CS2 starts one when players join an empty server, which put a
  // map that went live before its bots joined back in warmup for good (2026-10-13). End it.
  const bool live = m == ReadyUpMode::MatchLive;
  if (!emulated && !live && m != ReadyUpMode::Practice) {
    Debug("warmup: CS2 warmup started (%s) in mode=%s; left alone\n", source ? source : "?", ModeToString(m));
    return;
  }
  // The log line and the event both fire for the same start: act once.
  const auto now = std::chrono::steady_clock::now();
  if (st.lastNativeWarmupEnd.time_since_epoch().count() != 0 &&
      (now - st.lastNativeWarmupEnd) < std::chrono::seconds(2)) {
    return;
  }
  bool any = false;
  const char* cmds[] = {"mp_warmup_pausetimer 0", "mp_warmuptime 0", "mp_team_intro_time 0", "mp_warmup_end"};
  for (const char* c : cmds) {
    if (EnqueueServerCommand(c)) any = true;
  }
  if (any) st.lastNativeWarmupEnd = now;
  // CS2's warmup starting (bots or the first player joining) and ending puts competitive defaults
  // back: no respawn, no buy anywhere, rounds end (2026-10-14, a match warmup that played like a
  // normal match). Ready Up's warmup rules go on again once the end has gone through.
  if (m == ReadyUpMode::MatchWarmup || m == ReadyUpMode::ScrimWarmup) {
    ScheduleOnGameThread(1.0, []() {
      auto& st2 = St();
      std::lock_guard<std::mutex> lk2(st2.mu);
      if (st2.mode == ReadyUpMode::MatchWarmup || st2.mode == ReadyUpMode::ScrimWarmup) st2.warmupRulesApplied = false;
    });
  }
  Print("warmup: CS2 warmup started (%s) in mode=%s; ending it (%s)%s\n", source ? source : "?", ModeToString(m),
        m == ReadyUpMode::Practice ? "practice has no warmup"
        : live                     ? "the map is live"
                                   : "Ready Up emulates warmup",
        any ? "" : " - command buffer not ready");
}

void Tick() {
  // (The core registers the engine event listener; this plugin only consumes events.)
  static const auto s_boot = std::chrono::steady_clock::now();
  static std::atomic<bool> s_warned{false};
  if (!GameEventsListenerInstalled()) {
    const auto elapsed = std::chrono::steady_clock::now() - s_boot;
    if (elapsed > std::chrono::seconds(20) && !s_warned.exchange(true)) {
      // Don't fail-close: keep Ready Up warmup + chat commands alive even if engine events
      // cannot be resolved on this build. Some environments don't expose a compatible
      // GAMEEVENTS interface, but Ready Up can still function in a degraded mode.
      PrintLine("WARNING: engine game events unavailable; running in degraded mode (no engine events).");
    }
  }
  if (IsDisabled()) {
    // Ensure we don't keep suppressing termination when disabled.
    SetRoundTerminationSuppressed(false);
    return;
  }
  StartSoonTick();

  auto& st = St();
  static std::atomic<int> s_lastSuppress{-1};
  const bool scrimAuto = ScrimAutoEnabled();  // before st.mu (scrim_flow has its own lock)
  std::unique_lock<std::mutex> lk(st.mu);

  // MatchZy behavior: treat map changes as a fresh baseline and re-exec cfgs once.
  {
    const auto ms = MatchStateGet();
    if (!ms.current_map.empty() && ms.current_map != st.lastSeenMap) {
      st.lastSeenMap = ms.current_map;
      (void)st.startSoon.Cancel();  // the players are loading: the start was for the map before
      // A surf map (an empty server's home map) sets its own physics, and CS2 keeps them on the next
      // map: the match after it was played with sv_airaccelerate 150 (ready-up #494).
      if (ModeCvars::MapHasPhysics(st.mapBefore) && !ModeCvars::MapHasPhysics(ms.current_map)) {
        for (const auto& line : ModeCvars::Physics()) (void)EnqueueServerCommand(line.c_str());
      }
      st.mapBefore = ms.current_map;
      // Force re-application of cfg-driven baselines on the new map.
      st.idleCfgExecuted = false;
      st.idleIgnoreWinSent = -1;
      st.scrimBotQuotaSent = -1;  // the gamemode cfg set its own quota
      st.warmupRulesApplied = false;
      st.practiceRulesApplied = false;
      st.practiceResetPending = false;
      ResetKnifeStateForMapLocked(st, /*mapNumber=*/ms.map_number <= 0 ? 1 : ms.map_number);
      // Baseline: CS2's own warmup stays off (Ready Up emulates it). If CS2
      // starts it anyway, OnNativeWarmupStarted ends it.
      if (st.mode != ReadyUpMode::External) {
        (void)EnqueueServerCommand("mp_warmup_pausetimer 0");
        (void)EnqueueServerCommand("mp_warmuptime 0");
      }
      if (st.mode == ReadyUpMode::MatchKnife) {
        // Map changed mid-knife: back to warmup; the knife round restarts once
        // everyone is ready again.
        st.mode = ReadyUpMode::MatchWarmup;
        st.startTriggered = false;
        PrintLine("knife: map changed during the knife round; back to match_warmup.");
      }
      if (DebugEnabled()) {
        Debug("modes: map changed -> will reapply cfg baselines (map=%s)\n", st.lastSeenMap.c_str());
      }
    }
  }

  if (st.mode == ReadyUpMode::Idle) {
    if (st.wingmanGameMode && !WebhookGetMatchContext()) {
      for (const auto& c : wingman::GameModeCommands(false)) (void)EnqueueServerCommand(c.c_str());
      st.wingmanGameMode = false;
      PrintLine("modes: wingman match over; game_type 0 / game_mode 1 (competitive) from the next map load");
    }
    if (st.cfgExecEnabled && !st.idleCfgExecuted) {
      if (ApplyPhase(phase_cvars::kIdlePhase)) {
        st.idleCfgExecuted = true;
        st.idleIgnoreWinSent = -1;  // idle.cfg may set it: send ours after
      }
    }
    // Waiting for players (scrim_auto): no round can end. `ru mode idle` (scrim_auto off) is plain
    // CS2 again: rounds end normally.
    const int want = scrimAuto ? 1 : 0;
    if (st.idleIgnoreWinSent != want &&
        EnqueueServerCommand(want ? "mp_ignore_round_win_conditions 1" : "mp_ignore_round_win_conditions 0")) {
      st.idleIgnoreWinSent = want;
    }
  } else {
    st.idleIgnoreWinSent = -1;
  }
  if (st.mode == ReadyUpMode::ScrimWarmup && !st.warmupRulesApplied) {
    const auto now = std::chrono::steady_clock::now();
    if (st.lastGateCmd.time_since_epoch().count() == 0 || (now - st.lastGateCmd) >= std::chrono::milliseconds(800)) {
      ApplyScrimWarmupRulesLocked(st);
      st.lastGateCmd = now;
    }
  }
  if (st.mode == ReadyUpMode::Practice) {
    if (!st.practiceRulesApplied) ApplyPracticeRulesLocked(st);
  } else {
    ResetPracticeRulesLocked(st);
  }
  MaybeFillScrimBotsLocked(st);
  // Started, forced, unloaded or another map: nothing left to count down to.
  if (st.mode != ReadyUpMode::MatchWarmup || st.startTriggered || st.recoveryGate || !st.warmupRulesApplied) {
    (void)st.readyCountdown.Cancel();
  }
  MaybeEnterKnifeModeLocked(st);
  MaybeAutoPickKnifeSideLocked(st);
  MaybeForceRosterTeamsLocked(st);
  MaybeGateMatchLocked(st);
  MaybeRestartWarmupForJoinersLocked(st);
  MaybeShowWarmupUiLocked(st);
  EnforceWhitelistLocked(st);

  bool suppressRoundEnd =
      (!st.cfgExecEnabled) && ((st.mode == ReadyUpMode::Practice) || (st.mode == ReadyUpMode::MatchWarmup));
  const bool practiceMode = st.mode == ReadyUpMode::Practice;
  if (DebugEnabled()) {
    const int cur = suppressRoundEnd ? 1 : 0;
    const int prev = s_lastSuppress.exchange(cur);
    if (prev != cur) {
      Debug("modes: roundterm suppress=%d mode=%s\n", cur, ModeToString(st.mode));
    }
  }
  lk.unlock();
  // A practice dry run (practice plugin .dryrun) plays one normal round: its end must go through.
  if (suppressRoundEnd && practiceMode && PracticeDryRun()) suppressRoundEnd = false;
  SetRoundTerminationSuppressed(suppressRoundEnd);
}

// ---------------------------------------------------------------------------- reload state
// steady_clock time points are CLOCK_MONOTONIC: the same process, so their raw counts stay
// valid from one plugin image to the next.

namespace {
long long Tp(std::chrono::steady_clock::time_point t) { return static_cast<long long>(t.time_since_epoch().count()); }
std::chrono::steady_clock::time_point FromTp(long long v) {
  return std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(v));
}
}  // namespace

status::Json ModesSnapshotJson() {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  status::Json j = status::Json::Object();
  j["mode"] = static_cast<int>(st.mode);
  j["external_name"] = st.externalName;
  j["external_touched_game_mode"] = st.externalTouchedGameMode;
  j["wingman_game_mode"] = st.wingmanGameMode;
  j["warmup_enabled"] = st.warmupEnabled;
  j["warmup_html"] = st.warmupHtml;
  j["warmup_html_custom"] = st.warmupHtmlCustom;
  j["cfg_exec_enabled"] = st.cfgExecEnabled;
  j["idle_cfg_executed"] = st.idleCfgExecuted;
  j["warmup_respawn"] = st.warmupRespawn;
  j["warmup_ignore_win"] = st.warmupIgnoreWin;
  j["warmup_round_time_minutes"] = st.warmupRoundTimeMinutes;
  j["warmup_start_money"] = st.warmupStartMoney;
  j["warmup_max_money"] = st.warmupMaxMoney;
  j["warmup_buy_anywhere"] = st.warmupBuyAnywhere;
  j["warmup_infinite_ammo"] = st.warmupInfiniteAmmo;
  status::Json ready = status::Json::Array();
  for (const auto& kv : st.ready) {
    if (kv.second) ready.Push(std::to_string(kv.first));
  }
  j["ready"] = std::move(ready);
  j["match_loaded_chat_sent"] = st.matchLoadedChatSent;
  j["last_not_ready_chat"] = Tp(st.lastNotReadyChat);
  j["last_seen_map"] = st.lastSeenMap;
  j["map_before"] = st.mapBefore;
  j["warmup_rules_applied"] = st.warmupRulesApplied;
  j["start_triggered"] = st.startTriggered;
  j["last_gate_cmd"] = Tp(st.lastGateCmd);
  j["recovery_gate"] = st.recoveryGate;
  j["lifecycle_map_number"] = st.lifecycleMapNumber;
  j["warmup_ended_sent"] = st.warmupEndedSent;
  j["going_live_sent"] = st.goingLiveSent;
  j["practice_rules_applied"] = st.practiceRulesApplied;
  j["practice_reset_pending"] = st.practiceResetPending;
  j["demo_recording"] = st.demoRecording;
  j["demo_map_number"] = st.demoMapNumber;
  j["demo_name"] = st.demoName;
  j["map_result_emitted_for"] = st.mapResultEmittedForMapNumber;
  j["series_wins_team1"] = st.seriesWinsTeam1;
  j["series_wins_team2"] = st.seriesWinsTeam2;
  status::Json k = status::Json::Object();
  k["map_number"] = st.knifeMapNumber;
  k["rules_applied"] = st.knifeRulesApplied;
  k["started_sent"] = st.knifeStartedSent;
  k["ended_sent"] = st.knifeEndedSent;
  k["winner"] = static_cast<int>(st.knifeWinner);
  k["awaiting_pick"] = st.knifeAwaitingPick;
  k["pick_deadline"] = Tp(st.knifePickDeadline);
  k["phase"] = static_cast<int>(st.knifePhase);
  k["triggered_at"] = Tp(st.knifeTriggeredAt);
  k["winner_cs"] = st.knifeWinnerCs;
  k["reason_short"] = st.knifeReasonShort;
  k["reminder_sent"] = st.knifeReminderSent;
  k["logdetail_set"] = st.knifeLogdetailSet;
  j["knife"] = std::move(k);
  j["last_native_warmup_end"] = Tp(st.lastNativeWarmupEnd);
  return j;
}

void ModesRestoreJson(const status::Json& j) {
  auto& st = St();
  std::lock_guard<std::mutex> lk(st.mu);
  auto b = [&](const status::Json* o, const char* key, bool& out) {
    if (const auto* v = o ? o->Find(key) : nullptr) out = v->AsBool();
  };
  auto i = [&](const status::Json* o, const char* key, int& out) {
    if (const auto* v = o ? o->Find(key) : nullptr) out = static_cast<int>(v->AsInt());
  };
  auto s = [&](const status::Json* o, const char* key, std::string& out) {
    if (const auto* v = o ? o->Find(key) : nullptr) out = v->AsString();
  };
  auto t = [&](const status::Json* o, const char* key, std::chrono::steady_clock::time_point& out) {
    if (const auto* v = o ? o->Find(key) : nullptr) out = FromTp(v->AsInt());
  };
  int mode = static_cast<int>(st.mode);
  i(&j, "mode", mode);
  st.mode = static_cast<ReadyUpMode>(mode);
  s(&j, "external_name", st.externalName);
  b(&j, "external_touched_game_mode", st.externalTouchedGameMode);
  b(&j, "wingman_game_mode", st.wingmanGameMode);
  b(&j, "warmup_enabled", st.warmupEnabled);
  s(&j, "warmup_html", st.warmupHtml);
  b(&j, "warmup_html_custom", st.warmupHtmlCustom);
  b(&j, "cfg_exec_enabled", st.cfgExecEnabled);
  b(&j, "idle_cfg_executed", st.idleCfgExecuted);
  b(&j, "warmup_respawn", st.warmupRespawn);
  b(&j, "warmup_ignore_win", st.warmupIgnoreWin);
  i(&j, "warmup_round_time_minutes", st.warmupRoundTimeMinutes);
  i(&j, "warmup_start_money", st.warmupStartMoney);
  i(&j, "warmup_max_money", st.warmupMaxMoney);
  b(&j, "warmup_buy_anywhere", st.warmupBuyAnywhere);
  b(&j, "warmup_infinite_ammo", st.warmupInfiniteAmmo);
  st.ready.clear();
  if (const auto* r = j.Find("ready")) {
    for (const auto& v : r->Items()) {
      const uint64_t sid = std::strtoull(v.AsString().c_str(), nullptr, 10);
      if (sid) st.ready[sid] = true;
    }
  }
  b(&j, "match_loaded_chat_sent", st.matchLoadedChatSent);
  t(&j, "last_not_ready_chat", st.lastNotReadyChat);
  s(&j, "last_seen_map", st.lastSeenMap);
  s(&j, "map_before", st.mapBefore);
  b(&j, "warmup_rules_applied", st.warmupRulesApplied);
  b(&j, "start_triggered", st.startTriggered);
  t(&j, "last_gate_cmd", st.lastGateCmd);
  b(&j, "recovery_gate", st.recoveryGate);
  i(&j, "lifecycle_map_number", st.lifecycleMapNumber);
  b(&j, "warmup_ended_sent", st.warmupEndedSent);
  b(&j, "going_live_sent", st.goingLiveSent);
  b(&j, "practice_rules_applied", st.practiceRulesApplied);
  b(&j, "practice_reset_pending", st.practiceResetPending);
  b(&j, "demo_recording", st.demoRecording);
  i(&j, "demo_map_number", st.demoMapNumber);
  s(&j, "demo_name", st.demoName);
  i(&j, "map_result_emitted_for", st.mapResultEmittedForMapNumber);
  i(&j, "series_wins_team1", st.seriesWinsTeam1);
  i(&j, "series_wins_team2", st.seriesWinsTeam2);
  const status::Json* k = j.Find("knife");
  i(k, "map_number", st.knifeMapNumber);
  b(k, "rules_applied", st.knifeRulesApplied);
  b(k, "started_sent", st.knifeStartedSent);
  b(k, "ended_sent", st.knifeEndedSent);
  int winner = static_cast<int>(st.knifeWinner);
  i(k, "winner", winner);
  st.knifeWinner = static_cast<WebhookTeam>(winner);
  b(k, "awaiting_pick", st.knifeAwaitingPick);
  t(k, "pick_deadline", st.knifePickDeadline);
  int phase = static_cast<int>(st.knifePhase);
  i(k, "phase", phase);
  st.knifePhase = static_cast<KnifePhase>(phase);
  t(k, "triggered_at", st.knifeTriggeredAt);
  i(k, "winner_cs", st.knifeWinnerCs);
  s(k, "reason_short", st.knifeReasonShort);
  b(k, "reminder_sent", st.knifeReminderSent);
  b(k, "logdetail_set", st.knifeLogdetailSet);
  t(&j, "last_native_warmup_end", st.lastNativeWarmupEnd);
}

}  // namespace readyup

