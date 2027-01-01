// Tactical / technical pauses, .forceready and the team-left forfeit (see match_features.h).
#include "readyup/match_features.h"
#include "readyup/text.h"
#include "readyup/match_status.h"

#include "readyup/config.h"
#include "readyup/engine.h"
#include "readyup/esports.h"
#include "readyup/fleet_bridge.h"
#include "readyup/host.h"
#include "readyup/hud_screens.h"
#include "readyup/logging.h"
#include "readyup/match_events.h"
#include "readyup/match_state.h"
#include "readyup/modes.h"
#include "readyup/pause_state.h"
#include "readyup/players.h"
#include "readyup/scrim_flow.h"
#include "readyup/simulation.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

namespace readyup {
namespace {

// Engine events (game thread) -> tick.
std::atomic<int> g_roundStartSeq{0};
std::atomic<int> g_freezeEndSeq{0};
std::atomic<bool> g_inFreeze{false};
std::atomic<bool> g_roundOver{false};  // round_end .. round_start

// Game thread only.
int g_rsSeqAuto5v5 = 0;  // the round start the auto_5v5 check last ran for
bool g_auto5v5Pending = false;  // this round's auto_5v5 check still runs (until freeze time ends)
double g_auto5v5NextAt = 0;
double g_auto5v5CountAt = 0;  // the paused branch's side count, every 250 ms
int g_auto5v5Ct = 0, g_auto5v5T = 0;
double g_auto5v5FullSince = 0;  // when both sides were last seen full during an auto_5v5 pause (0: not)
// A disconnect pause (MatchFeaturesOnPlayerLeft): the rostered players it waits for. Not empty =
// the auto_5v5 pause running is Ready Up's own, under any ruleset and team size, and it ends when
// these players are back on a side rather than when both sides have 5.
std::set<uint64_t> g_waitFor;
bool g_wasPaused = false;
// Engine pauses Ready Up did not start (EnginePauseTick).
ReadyUpMode g_epMode = ReadyUpMode::Idle;  // the mode at the last check
double g_epWindowFrom = 0, g_epWindowUntil = 0;  // the go-live window (0: none)
bool g_epCleared = false;                         // this window already sent mp_unpause_match
double g_epNextAt = 0;
double g_epUnmarkedSince = 0;  // engine paused, no Ready Up pause, since (0: not)
double g_epEngineFreeSince = 0;  // an "engine" pause recorded, engine not paused, since (0: not)
double g_playedOnSince = 0;      // a pause recorded, a round's freeze time ended since, engine not paused
double g_effectiveAt = 0;  // technical: when the pause took effect (0 = waiting for freeze time)
int g_rsSeqAtPause = 0;
int g_feSeqAtPause = 0;
bool g_warnedAutoUnpause = false;
// tech_pause_budget_seconds: the running technical pause's time is put on its team's clock
// (PauseStateAddTechSeconds) a second at a time, so every way a pause ends (.unpause, an admin,
// the platform, a restore) counts it. Counted up to here (0 = no technical pause running).
double g_techCountedTo = 0;
ForfeitTimer g_ff;
uint64_t g_ffMatch = 0;
int g_ffAnnounced = -1;
double g_ffLastEval = 0;

// HUD view (any thread).
std::mutex g_hudMu;
LiveHudInfo g_hud;

const char* TeamKey(WebhookTeam t) {
  return t == WebhookTeam::Team1 ? "team1" : t == WebhookTeam::Team2 ? "team2" : "unknown";
}
int TeamNum(WebhookTeam t) { return t == WebhookTeam::Team1 ? 1 : t == WebhookTeam::Team2 ? 2 : 0; }

std::string TeamName(const WebhookMatchContext& ctx, WebhookTeam t) {
  const std::string& n = t == WebhookTeam::Team1 ? ctx.team1_name : ctx.team2_name;
  if (!n.empty()) return n;
  return t == WebhookTeam::Team1 ? "Team1" : "Team2";
}

int SlotOf(uint64_t steamid64) {
  if (steamid64 == 0) return -1;
  for (const auto& h : ListHumans())
    if (h.steamid64 == steamid64) return h.slot >= 0 ? h.slot : h.userid;
  return -1;
}

// An answer to the player who typed it, nobody else: "no pause time left" is not for the other team.
void Reply(uint64_t steamid64, const std::string& key, text::Args args = {}) {
  if (const int slot = SlotOf(steamid64); slot >= 0) text::ChatSlot(slot, key, std::move(args));
  else if (steamid64 != 0) text::ChatAll(key, std::move(args));
  else PrintLine(text::ForLang("en", key, args).c_str());
}

bool LiveMap() { return GetMode() == ReadyUpMode::MatchLive; }

// Current CS side of a team (3 CT / 2 T) from the map side and the swaps so far.
int CsSideOf(const WebhookMatchContext& ctx, WebhookTeam team) {
  const int mapNum = std::max(1, MatchStateGet().map_number);
  bool team1Ct = !(static_cast<size_t>(mapNum) <= ctx.map_sides.size() &&
                   ctx.map_sides[static_cast<size_t>(mapNum - 1)] == "team2_ct");
  if (MatchEventsSnapshot().swapCount % 2 != 0) team1Ct = !team1Ct;
  const bool ct = (team == WebhookTeam::Team1) == team1Ct;
  return ct ? 3 : 2;
}

// A side card with that answer (refusals of .tech / .tac / .p: hud_screens.h placement rule).
void ReplyCard(uint64_t steamid64, HudSpecBuild spec, double seconds = 5.0) {
  if (const int slot = SlotOf(steamid64); slot >= 0 && HudScreensOn()) HudScreensNotice(slot, std::move(spec), seconds);
}

// Typed before the match: what it is, when it works and what it is for. It said "Not now", of nothing
// (play-test, 2027-01-01). Longer on screen, as it is a sentence to read.
void ReplyNotLive(uint64_t steamid64, const char* what, const char* whatFor) {
  ReplyCard(steamid64, NoticeSpec("id=notice\nwhere=card\ncolor=muted\n", what, "notice.works_when_live", whatFor), 8.0);
}


void Unpause(const char* why) {
  const int dur = PauseStatePauseDurationSeconds();
  PauseStateOnUnpaused();
  g_wasPaused = false;
  WebhookEmitMatchUnpaused(MatchStateGet().map_number, dur);
  Print("pause: ended (%s) after %ds\n", why, dur);
}

// A team is there if one of its roster players is connected. Teams without a roster (bot tests:
// livetest's empty roster, dev_bots_scrim), the dev bot flags and simulated matches count bots on
// the team's side.
bool TeamPresent(const WebhookMatchContext& ctx, WebhookTeam team, const std::unordered_set<uint64_t>& connected,
                 const std::vector<BotIdentity>& bots) {
  bool hasRoster = false;
  for (const auto& kv : ctx.roster_team) {
    if (kv.second != team) continue;
    hasRoster = true;
    if (connected.count(kv.first)) return true;
  }
  if (hasRoster && !DevBotsReadyEnabled() && !DevBotsScrimEnabled() && !SimulationActive()) return false;
  const int side = CsSideOf(ctx, team);
  for (const auto& b : bots) {
    if (b.team == side) return true;
  }
  return false;
}

void ForfeitTick(double now) {
  if (now - g_ffLastEval < 0.25) return;
  g_ffLastEval = now;
  const auto ctx = WebhookGetMatchContext();
  const uint64_t mid = ctx ? ctx->matchid : 0;
  if (mid != g_ffMatch) {
    g_ff.Reset();
    g_ffMatch = mid;
    g_ffAnnounced = -1;
  }
  const int limit = EffectiveRules().forfeit_after_seconds;
  // A scrim has no roster and nothing to forfeit: a human taking a bot's place
  // must not start a countdown for the team the bot left.
  const bool active = ctx && limit > 0 && LiveMap() && ctx->slug != "scrim";
  bool p1 = true, p2 = true;
  if (active) {
    std::unordered_set<uint64_t> connected;
    for (const auto& h : ListHumans()) connected.insert(h.steamid64);
    const auto bots = ListBots();
    p1 = TeamPresent(*ctx, WebhookTeam::Team1, connected, bots);
    p2 = TeamPresent(*ctx, WebhookTeam::Team2, connected, bots);
  }
  const auto r = g_ff.Update(now, active, limit, p1, p2);
  const WebhookTeam absent = r.absentTeam == 1 ? WebhookTeam::Team1 : r.absentTeam == 2 ? WebhookTeam::Team2
                                                                                        : WebhookTeam::Unknown;
  const std::string name = ctx && absent != WebhookTeam::Unknown ? TeamName(*ctx, absent) : std::string();
  switch (r.action) {
    case ForfeitTimer::Action::Started:
      Print("forfeit: %s has nobody connected; forfeit in %ds\n", TeamKey(absent), r.secondsLeft);
      text::ChatAll("forfeit.team_empty", {{"team", name}, {"seconds", std::to_string(r.secondsLeft)}});
      g_ffAnnounced = r.secondsLeft;
      break;
    case ForfeitTimer::Action::Cancelled:
      Print("forfeit: %s is back; countdown cancelled\n", TeamKey(absent));
      text::ChatAll("forfeit.team_back", {{"team", name}});
      g_ffAnnounced = -1;
      break;
    case ForfeitTimer::Action::Expired:
      Print("forfeit: %s did not come back in %ds\n", TeamKey(absent), limit);
      text::ChatAll("forfeit.team_forfeits", {{"team", name}});
      if (!ForfeitCurrentMap(absent, "team_absent")) Print("forfeit: no live map to forfeit\n");
      g_ffAnnounced = -1;
      break;
    case ForfeitTimer::Action::None:
      if (g_ff.Running()) {
        for (int mark : {120, 60, 30, 10}) {
          if (r.secondsLeft <= mark && g_ffAnnounced > mark) {
            text::ChatAll("forfeit.team_forfeits_in", {{"team", name}, {"seconds", std::to_string(r.secondsLeft)}});
            g_ffAnnounced = mark;
            break;
          }
        }
      }
      break;
  }
}

// sv_matchpause_auto_5v5 (on under the valve ruleset, esports.h): at a round start of a live map
// with a side short of 5 players the engine pauses the match in freeze time. Ready Up marks that
// pause "auto_5v5" (it belongs to nobody: both teams .unpause, or an admin; it counts against
// neither team). If the engine did not pause after all, the freeze time ends and the tick clears it.
// People on each side. CS2 counts only people for this pause: a side of one player and four bots
// is paused (2026-10-14), so bots counted here left that pause unmarked and unexplained in chat.
void CountSides(int* ct, int* t) {
  *ct = 0;
  *t = 0;
  // The engine's team (a byte per player) over the cached one, which a map load leaves at 0 for a
  // player who stays on their side (team_lock.h). Called at most every 250 ms.
  for (const auto& h : ListHumans()) {
    const int team = EngineTeamForSlot(h.slot).value_or(h.team);
    if (team == 3) ++*ct;
    else if (team == 2) ++*t;
  }
}

std::mutex g_leftMu;
std::set<uint64_t> g_left;  // rostered players who left a knife round or a live map, for the "back" line
// Who left during the knife round or the side pick, with their name: paused for in the first live
// round's freeze time when they are not back on a side by then (KnifeLeaversTick).
std::map<uint64_t, std::string> g_leftInKnife;

// How many of these players are connected and on T or CT.
size_t CountOnASide(const std::set<uint64_t>& ids) {
  size_t back = 0;
  for (const auto& h : ListHumans()) {
    if (!ids.count(h.steamid64)) continue;
    const int team = h.slot >= 0 ? EngineTeamForSlot(h.slot).value_or(h.team) : h.team;
    if (team == 2 || team == 3) ++back;
  }
  return back;
}

// Every player a disconnect pause waits for is back.
bool WaitedForAreBack() { return g_waitFor.empty() || CountOnASide(g_waitFor) >= g_waitFor.size(); }

// CS2 counts only people, so a seat a bot fills keeps this pause on for good (bot fill, restore).
// Lifts it for the rest of the map when bots sit on the short side `side` (2 T, 3 CT).
bool LiftAuto5v5ForBots(const WebhookMatchContext& ctx, int side) {
  if (!ctx.bot_fill && !ctx.simulation) return false;
  const auto bots = ListBots();
  if (std::none_of(bots.begin(), bots.end(), [side](const BotIdentity& b) { return b.team == side; })) return false;
  (void)EnqueueServerCommand("sv_matchpause_auto_5v5 0");
  (void)EnqueueServerCommand("mp_unpause_match");
  Print("pause: auto_5v5 lifted: bots fill seats on the short side; sv_matchpause_auto_5v5 0 for the rest of the map\n");
  return true;
}

// True when the check is over for this round (marked, or nothing to mark); false = look again.
bool MaybeMarkAuto5v5Pause() {
  const auto ctx = WebhookGetMatchContext();
  if (!ctx) return true;
  int ct = 0, t = 0;
  CountSides(&ct, &t);
  const Auto5v5Check c = Auto5v5Decide(AutoPause5v5Enabled(), LiveMap(), PauseStateGet().paused, EngineMatchPaused(), ct, t);
  if (c == Auto5v5Check::Wait) return false;
  if (c == Auto5v5Check::Done) return true;
  const int side = Auto5v5ShortSide(ct, t);
  if (LiftAuto5v5ForBots(*ctx, side)) return true;
  const WebhookTeam shortTeam = CsSideOf(*ctx, WebhookTeam::Team1) == side ? WebhookTeam::Team1 : WebhookTeam::Team2;
  PauseStateOnPaused("auto_5v5", "server", shortTeam);
  WebhookEmitMatchPaused(MatchStateGet().map_number, WebhookPlayer{0, "server", shortTeam}, /*is_tactical=*/false,
                         /*is_admin=*/false, /*pause_time=*/0);
  Print("pause: auto_5v5 (sv_matchpause_auto_5v5 1): CT %d, T %d players; %s is short\n", ct, t, TeamKey(shortTeam));
  const int maxSeconds = EffectiveRules().disconnect_pause_max_seconds;
  text::ChatAll(maxSeconds > 0 ? "pause.auto_missing_max" : "pause.auto_missing",
                {{"team", TeamName(*ctx, shortTeam)}, {"minutes", std::to_string(maxSeconds / 60)}});
  return true;
}


// The go-live window: from 1 s after the knife round starts / the map goes live / a resume goes
// live (the go-live's own commands land first: the recovery gate sends mp_unpause_match itself)
// until 10 s after.
constexpr double kGoLiveWindowDelay = 1.0, kGoLiveWindowSeconds = 10.0;

bool Playing(ReadyUpMode m) { return m == ReadyUpMode::MatchKnife || m == ReadyUpMode::MatchLive; }

// Pauses the match until this rostered player is back (or the wait is over). One more player gone
// joins the wait. Game thread.
void PauseForLeaver(const WebhookMatchContext& ctx, uint64_t steamid64, const std::string& who, WebhookTeam team) {
  // Bot fill and simulated matches put a bot in the seat instead.
  if (ctx.bot_fill || ctx.simulation || SimulationActive()) return;
  const int maxSeconds = EffectiveRules().disconnect_pause_max_seconds;
  const PauseSnapshot ps = PauseStateGet();
  if (ps.paused) {
    if (ps.type == "auto_5v5" && !g_waitFor.empty()) g_waitFor.insert(steamid64);
    return;
  }
  if (!EnqueueServerCommand("mp_pause_match")) return;
  g_waitFor = {steamid64};
  PauseStateOnPaused("auto_5v5", "server", team);
  WebhookEmitMatchPaused(MatchStateGet().map_number, WebhookPlayer{0, "server", team}, /*is_tactical=*/false,
                         /*is_admin=*/false, /*pause_time=*/maxSeconds);
  Print("pause: %s (%llu) left: paused (%s) until they are back, at most %ds\n", who.c_str(),
        static_cast<unsigned long long>(steamid64), g_inFreeze.load() ? "now" : "from the next freeze time", maxSeconds);
}

// Someone left during the knife round or the side pick: the match went live without them. It is held
// in the first live round's freeze time, once the go-live's own restart (a second) has happened.
void KnifeLeaversTick(double now) {
  static double liveAt = 0;  // 0: not live
  const ReadyUpMode mode = GetMode();
  if (!Playing(mode)) {
    liveAt = 0;
    std::lock_guard<std::mutex> lk(g_leftMu);
    g_leftInKnife.clear();
    return;
  }
  if (mode != ReadyUpMode::MatchLive) {
    liveAt = 0;
    return;
  }
  if (liveAt == 0) liveAt = now;
  if (now - liveAt < 2.0 || !g_inFreeze.load()) return;
  std::map<uint64_t, std::string> left;
  {
    std::lock_guard<std::mutex> lk(g_leftMu);
    left.swap(g_leftInKnife);
  }
  if (left.empty()) return;
  const auto ctx = WebhookGetMatchContext();
  if (!ctx) return;
  for (const auto& [id, who] : left) {
    const auto it = ctx->roster_team.find(id);
    if (it != ctx->roster_team.end() && !CountOnASide({id})) PauseForLeaver(*ctx, id, who, it->second);
  }
}

// An engine pause Ready Up did not start (match_rules.h DecideEnginePause): the map-load
// auto_5v5 pause cleared at go-live, else recorded so the platform shows it and `.up` works.
// Every 250 ms; game thread.
void EnginePauseTick(double now) {
  const ReadyUpMode mode = GetMode();
  // From match warmup only: a plugin reload mid-map (Idle -> live) is no go-live.
  if (Playing(mode) && g_epMode == ReadyUpMode::MatchWarmup) {
    g_epWindowFrom = now + kGoLiveWindowDelay;
    g_epWindowUntil = now + kGoLiveWindowDelay + kGoLiveWindowSeconds;
    g_epCleared = false;
  }
  if (!Playing(mode)) g_epWindowUntil = 0;
  g_epMode = mode;
  if (now < g_epNextAt) return;
  g_epNextAt = now + 0.25;
  const auto ctx = WebhookGetMatchContext();
  if (!ctx) {
    g_epUnmarkedSince = g_epEngineFreeSince = 0;
    return;
  }
  const int engine = EngineMatchPaused();
  const PauseSnapshot ps = PauseStateGet();
  // A recorded engine pause the engine no longer has (an admin's console unpause): over.
  if (ps.paused && ps.type == "engine" && engine == 0) {
    if (g_epEngineFreeSince == 0) g_epEngineFreeSince = now;
    if (now - g_epEngineFreeSince >= 1.0) {
      g_epEngineFreeSince = 0;
      Unpause("the engine is not paused any more");
    }
    return;
  }
  g_epEngineFreeSince = 0;
  if (engine == 1 && !ps.paused && Playing(mode)) {
    if (g_epUnmarkedSince == 0) g_epUnmarkedSince = now;
  } else {
    g_epUnmarkedSince = 0;
  }
  if (now < g_epWindowFrom && g_epWindowUntil > 0) return;  // the go-live's own commands first
  const bool window = !g_epCleared && g_epWindowUntil > 0 && now <= g_epWindowUntil;
  int ct = 0, t = 0;
  if (engine == 1 && !ps.paused) CountSides(&ct, &t);
  const int full = ctx->players_per_team > 0 ? ctx->players_per_team : kFullTeamPlayers;
  const EnginePauseAction a = DecideEnginePause(engine, ps.paused, Playing(mode), window, AutoPause5v5Enabled(), ct, t,
                                                full, g_epUnmarkedSince > 0 ? now - g_epUnmarkedSince : 0);
  if (a == EnginePauseAction::None) return;
  if (a == EnginePauseAction::Clear) {
    if (!EnqueueServerCommand("mp_unpause_match")) return;  // tried again next check
    g_epCleared = true;
    g_epUnmarkedSince = 0;
    Print("pause: cleared a stale engine pause at go-live (auto_5v5 from map load): CT %d, T %d players, mode %s\n",
          ct, t, mode == ReadyUpMode::MatchKnife ? "knife" : "live");
    return;
  }
  const bool autoType = a == EnginePauseAction::MarkAuto5v5;
  WebhookTeam shortTeam = WebhookTeam::Unknown;
  if (ct < full || t < full) {
    const int side = ct <= t ? 3 : 2;
    if (autoType && LiftAuto5v5ForBots(*ctx, side)) return;
    shortTeam = CsSideOf(*ctx, WebhookTeam::Team1) == side ? WebhookTeam::Team1 : WebhookTeam::Team2;
  }
  PauseStateOnPaused(autoType ? "auto_5v5" : "engine", "server", shortTeam);
  WebhookEmitMatchPaused(MatchStateGet().map_number, WebhookPlayer{0, "server", shortTeam}, /*is_tactical=*/false,
                         /*is_admin=*/false, /*pause_time=*/0);
  g_epUnmarkedSince = 0;
  Print("pause: %s (engine paused, not by Ready Up%s): CT %d, T %d players%s%s\n", autoType ? "auto_5v5" : "engine",
        window ? ", at go-live" : "", ct, t, shortTeam != WebhookTeam::Unknown ? "; short: " : "",
        shortTeam != WebhookTeam::Unknown ? TeamKey(shortTeam) : "");
  if (shortTeam != WebhookTeam::Unknown) {
    text::ChatAll("pause.missing", {{"team", TeamName(*ctx, shortTeam)}});
  } else {
    text::ChatAll("pause.engine");
  }
}

}  // namespace

// The ruleset (esports.h): preset, the match config and config.json keys, overrides.
MatchRules EffectiveRules() { return CurrentEffectiveRules().match_rules; }

void MatchFeaturesOnGameEvent(const char* name) {
  if (!name) return;
  if (std::strcmp(name, "round_start") == 0) {
    g_inFreeze.store(true);
    g_roundOver.store(false);
    g_roundStartSeq.fetch_add(1);
  } else if (std::strcmp(name, "round_end") == 0) {
    g_roundOver.store(true);
  } else if (std::strcmp(name, "round_announce_warmup") == 0) {
    g_roundOver.store(false);
  } else if (std::strcmp(name, "round_freeze_end") == 0) {
    g_inFreeze.store(false);
    g_freezeEndSeq.fetch_add(1);
  }
}

bool MatchFeaturesInFreeze() { return g_inFreeze.load(); }

bool MatchFeaturesRoundOver() { return g_roundOver.load(); }

void MatchFeaturesTechPause(WebhookTeam team, uint64_t steamid64, const std::string& name) {
  const auto ctx = WebhookGetMatchContext();
  if (!ctx) return Reply(steamid64, "reply.no_match");
  if (!LiveMap()) {
    ReplyNotLive(steamid64, "notice.tech_pause", "book.tech_1");
    return Reply(steamid64, "pause.live_only");
  }
  if (PauseStateGet().paused) return Reply(steamid64, "reply.already_paused");
  const MatchRules rules = EffectiveRules();
  const int used = PauseStateUsed(team, "technical");
  const std::string tn = TeamName(*ctx, team);
  if (!TechPauseAllowed(used, rules.tech_pauses_per_team)) {
    Print("pause: technical refused for %s (%d/%d used)\n", TeamKey(team), used, rules.tech_pauses_per_team);
    // "(3/3)" read as three left; say it in words (2026-10-15).
    ReplyCard(steamid64, NoticeSpec("id=notice\nwhere=card\ncolor=ban\n", "notice.tech_pause", "notice.no_tech_pauses",
                                      "notice.team_used", {{"team", tn}, {"used", std::to_string(used)},
                                                           {"max", std::to_string(rules.tech_pauses_per_team)}}));
    return Reply(steamid64, "pause.tech_none_left", {{"team", tn}, {"count", std::to_string(rules.tech_pauses_per_team)}});
  }
  const int budgetLeft = TechPauseBudgetLeft(PauseStateTechSeconds(team), rules.tech_pause_budget_seconds);
  if (budgetLeft == 0) {
    Print("pause: technical refused for %s (all %ds of tech pause time used)\n", TeamKey(team),
          rules.tech_pause_budget_seconds);
    const std::string budget = std::to_string(rules.tech_pause_budget_seconds) + "s";
    ReplyCard(steamid64, NoticeSpec("id=notice\nwhere=card\ncolor=ban\n", "notice.tech_pause", "notice.no_tech_pauses",
                                      "notice.team_used", {{"team", tn}, {"used", budget}, {"max", budget}}));
    return Reply(steamid64, "pause.tech_no_time_left",
                 {{"team", tn}, {"seconds", std::to_string(rules.tech_pause_budget_seconds)}});
  }
  if (!EnqueueServerCommand("mp_pause_match")) return Reply(steamid64, "reply.pause_unavailable");
  PauseStateOnPaused("technical", steamid64 ? std::to_string(steamid64) : std::string("Console"), team);
  PauseStateCountUse(team, "technical");
  WebhookEmitMatchPaused(MatchStateGet().map_number, WebhookPlayer{steamid64, name, team}, /*is_tactical=*/false,
                         /*is_admin=*/steamid64 == 0, /*pause_time=*/rules.tech_pause_max_seconds);
  const int left = TechPausesLeft(used + 1, rules.tech_pauses_per_team);
  Print("pause: technical by %s (%s) used=%d/%d max_seconds=%d\n", TeamKey(team), name.c_str(), used + 1,
        rules.tech_pauses_per_team, rules.tech_pause_max_seconds);
  text::ChatAll(std::string(g_inFreeze.load() ? "pause.tech_by" : "pause.tech_by_freeze") + (left >= 0 ? "_left" : ""),
                {{"team", tn}, {"count", std::to_string(left)}});
  if (budgetLeft > 0) text::ChatAll("pause.tech_time_left", {{"team", tn}, {"seconds", std::to_string(budgetLeft)}});
}

void MatchFeaturesTacticalTimeout(WebhookTeam team, uint64_t steamid64, const std::string& name) {
  const auto ctx = WebhookGetMatchContext();
  if (!ctx) return Reply(steamid64, "reply.no_match");
  if (!LiveMap()) {
    ReplyNotLive(steamid64, "notice.timeout", "book.timeout_1");
    return Reply(steamid64, "pause.timeout_live_only");
  }
  if (PauseStateGet().paused) return Reply(steamid64, "reply.already_paused");
  // The caller's side (a player), else the team's side from the map sides and swaps.
  int side = 0;
  if (steamid64 != 0) {
    for (const auto& h : ListHumans()) {
      if (h.steamid64 == steamid64) side = h.team;
    }
  }
  if (side != 2 && side != 3) side = CsSideOf(*ctx, team);
  // The engine enforces mp_team_timeout_max; refuse early when the match config sets it.
  const int used = PauseStateUsed(team, "tactical");
  if (auto it = ctx->cvars.find("mp_team_timeout_max"); it != ctx->cvars.end()) {
    const int max = std::atoi(it->second.c_str());
    if (used >= max) {
      ReplyCard(steamid64, NoticeSpec("id=notice\nwhere=card\ncolor=ban\n", "notice.timeout", "notice.no_timeouts",
                                        "notice.team_used", {{"team", TeamName(*ctx, team)}, {"used", std::to_string(used)},
                                                             {"max", std::to_string(max)}}));
      return Reply(steamid64, "pause.tac_none_left", {{"team", TeamName(*ctx, team)}});
    }
  }
  int seconds = 30;
  if (auto it = ctx->cvars.find("mp_team_timeout_time"); it != ctx->cvars.end()) seconds = std::atoi(it->second.c_str());
  if (!EnqueueServerCommand(side == 3 ? "timeout_ct_start" : "timeout_terrorist_start")) {
    return Reply(steamid64, "pause.timeout_unavailable");
  }
  PauseStateOnPaused("tactical", steamid64 ? std::to_string(steamid64) : std::string("Console"), team);
  PauseStateCountUse(team, "tactical");
  WebhookEmitMatchPaused(MatchStateGet().map_number, WebhookPlayer{steamid64, name, team}, /*is_tactical=*/true,
                         /*is_admin=*/steamid64 == 0, /*pause_time=*/seconds);
  Print("pause: tactical timeout by %s (%s) side=%s used=%d\n", TeamKey(team), name.c_str(), side == 3 ? "CT" : "T",
        used + 1);
  text::ChatAll(g_inFreeze.load() ? "pause.tac_for" : "pause.tac_for_freeze", {{"team", TeamName(*ctx, team)}});
}

void MatchFeaturesUnpause(WebhookTeam team, uint64_t steamid64, const std::string& name) {
  (void)name;
  const auto ctx = WebhookGetMatchContext();
  if (!ctx) return Reply(steamid64, "reply.no_match");
  const PauseSnapshot cur = PauseStateGet();
  if (!cur.paused) return Reply(steamid64, "pause.not_paused");
  if (cur.type == "tactical") return Reply(steamid64, "pause.tac_ends_itself");
  if (cur.type == "admin") return Reply(steamid64, "pause.admin_only");
  const MatchRules rules = EffectiveRules();
  const int mapNumber = MatchStateGet().map_number;
  auto snap = PauseStateRequestUnpause(team);
  // dev_bots_ready / simulation: a team with no connected human on the roster is all bots (or
  // empty); nobody can confirm for it, so confirm on its behalf.
  if (DevBotsReadyEnabled() || SimulationActive()) {
    std::unordered_set<uint64_t> connected;
    for (const auto& h : ListHumans()) connected.insert(h.steamid64);
    auto botOnly = [&](WebhookTeam t) {
      for (const auto& kv : ctx->roster_team) {
        if (kv.second == t && connected.count(kv.first)) return false;
      }
      return true;
    };
    const std::pair<WebhookTeam, bool> teams[] = {{WebhookTeam::Team1, snap.team1_ready_to_unpause},
                                                  {WebhookTeam::Team2, snap.team2_ready_to_unpause}};
    for (const auto& t : teams) {
      if (t.second || !botOnly(t.first)) continue;
      snap = PauseStateRequestUnpause(t.first);
      Print("dev_bots_ready: auto-confirmed unpause for bot-only %s\n", TeamKey(t.first));
      SendToChat(("Ready Up: dev_bots_ready - unpause confirmed for bot-only team " + TeamName(*ctx, t.first) + ".")
                     .c_str());
    }
  }
  // The halftime pause (mp_halftime_pausematch, esports.h) and the engine's auto 5v5 pause
  // (sv_matchpause_auto_5v5) belong to nobody: both teams resume them.
  // A restore pause (fleet_bridge DoRestoreNow) is nobody's either: both teams confirm, and so is
  // an engine pause Ready Up did not start (EnginePauseTick).
  const bool both = rules.both_teams_unpause != 0 || cur.type == "halftime" || cur.type == "auto_5v5" ||
                    cur.type == "restore" || cur.type == "engine";
  const int teamsReady = (snap.team1_ready_to_unpause ? 1 : 0) + (snap.team2_ready_to_unpause ? 1 : 0);
  WebhookEmitUnpauseRequested(mapNumber, team, teamsReady, both ? 2 : 1);
  if (UnpauseSatisfied(snap.team1_ready_to_unpause, snap.team2_ready_to_unpause, both, TeamNum(cur.team))) {
    if (!EnqueueServerCommand("mp_unpause_match")) return Reply(steamid64, "reply.unpause_unavailable");
    Unpause("players");
    text::ChatAll("pause.unpause_accepted");
    if (HudScreensOn()) HudScreensNoticeAll(NoticeSpec("id=unpause\ncolor=live\n", "notice.both_ready", "notice.unpausing"), 3.0);
  } else if (both) {
    text::ChatAll("pause.wants_unpause", {{"team", TeamName(*ctx, team)}});
  } else {
    text::ChatAll("pause.waiting_pauser", {{"team", TeamName(*ctx, cur.team)}});
  }
}

void MatchFeaturesForceReady(uint64_t steamid64, const std::string& name) {
  const MatchRules rules = EffectiveRules();
  if (!rules.allow_force_ready) return Reply(steamid64, "forceready.disabled");
  const auto ctx = WebhookGetMatchContext();
  const ReadyUpMode mode = GetMode();
  const auto humans = ListHumans();
  int readied = 0;
  std::string teamName;
  if (!ctx) {
    // Scrim warmup: everyone on the caller's side.
    if (mode != ReadyUpMode::ScrimWarmup) return Reply(steamid64, "forceready.warmup_only");
    const ScrimRoster roster = BuildScrimRoster();
    const auto me = roster.teamNum.find(steamid64);
    if (me == roster.teamNum.end()) return Reply(steamid64, "ready.join_team");
    for (const auto& kv : roster.teamNum) {
      if (kv.second == me->second && !SetReady(kv.first, true)) ++readied;
    }
    teamName = me->second == 3 ? "CT" : "T";
  } else {
    if (mode != ReadyUpMode::MatchWarmup || GoLiveTriggered() || KnifeIsAwaitingPick()) {
      return Reply(steamid64, "forceready.warmup_only");
    }
    const auto it = ctx->roster_team.find(steamid64);
    if (it == ctx->roster_team.end()) return Reply(steamid64, "ready.not_on_roster");
    const WebhookTeam team = it->second;
    std::unordered_set<uint64_t> connected;
    for (const auto& h : humans) connected.insert(h.steamid64);
    int rosterSize = 0, present = 0;
    for (const auto& kv : ctx->roster_team) {
      if (kv.second != team) continue;
      ++rosterSize;
      if (connected.count(kv.first)) ++present;
    }
    teamName = TeamName(*ctx, team);
    if (!ForceReadyAllowed(present, rosterSize, rules.min_players_to_ready, ctx->players_per_team)) {
      return Reply(steamid64, "forceready.needs_players",
                   {{"team", teamName},
                    {"count", std::to_string(ForceReadyRequired(rosterSize, rules.min_players_to_ready, ctx->players_per_team))},
                    {"present", std::to_string(present)}});
    }
    for (const auto& kv : ctx->roster_team) {
      if (kv.second == team && connected.count(kv.first) && !SetReady(kv.first, true)) ++readied;
    }
  }
  ScrimNoteReadyChanged();
  Print("ready: .forceready by %s -> %s, %d player(s) readied\n", name.c_str(), teamName.c_str(), readied);
  text::ChatAll("forceready.readied", {{"name", name}, {"team", teamName}, {"count", std::to_string(readied)}});
}

bool MatchFeaturesTeamReady(uint64_t steamid64, const std::string& name, bool ready, std::vector<uint64_t>* changed) {
  const MatchRules rules = EffectiveRules();
  if (!rules.team_ready) return false;
  const auto ctx = WebhookGetMatchContext();
  if (!ctx || ctx->slug == "scrim") return false;
  if (GetMode() != ReadyUpMode::MatchWarmup || GoLiveTriggered() || KnifeIsAwaitingPick()) return false;
  const auto it = ctx->roster_team.find(steamid64);
  if (it == ctx->roster_team.end()) return false;
  const WebhookTeam team = it->second;
  // The same count as .forceready's.
  std::unordered_set<uint64_t> connected;
  for (const auto& h : ListHumans()) connected.insert(h.steamid64);
  int rosterSize = 0, present = 0;
  for (const auto& kv : ctx->roster_team) {
    if (kv.second != team) continue;
    ++rosterSize;
    if (connected.count(kv.first)) ++present;
  }
  const std::string teamName = TeamName(*ctx, team);
  switch (DecideTeamReady(true, ready, present, rosterSize, rules.min_players_to_ready, ctx->players_per_team)) {
    case TeamReadyAction::Single: return false;
    case TeamReadyAction::NotEnough:
      Reply(steamid64, "teamready.needs_players",
            {{"team", teamName},
             {"count", std::to_string(ForceReadyRequired(rosterSize, rules.min_players_to_ready, ctx->players_per_team))},
             {"present", std::to_string(present)}});
      return false;
    case TeamReadyAction::Team: break;
  }
  int n = 0;
  for (const auto& kv : ctx->roster_team) {
    if (kv.second != team || !connected.count(kv.first)) continue;
    if (SetReady(kv.first, ready) != ready) {
      ++n;
      if (changed) changed->push_back(kv.first);
    }
  }
  ScrimNoteReadyChanged();
  Print("ready: team_ready %s by %s -> %s, %d player(s)\n", ready ? ".ready" : ".unready", name.c_str(),
        teamName.c_str(), n);
  text::ChatAll(ready ? "teamready.readied" : "teamready.unreadied", {{"name", name}, {"team", teamName}, {"count", std::to_string(n)}});
  return true;
}

bool MatchFeaturesSwapTeams(std::string* why) {
  const auto ctx = WebhookGetMatchContext();
  if (!ctx || ctx->slug == "scrim") {
    if (why) *why = "no match loaded";
    return false;
  }
  if (GetMode() != ReadyUpMode::MatchWarmup || GoLiveTriggered() || KnifeIsAwaitingPick()) {
    if (why) *why = "teams can only be swapped in warmup";
    return false;
  }
  const auto ms = MatchStateGet();
  const int mapNumber = std::max(1, ms.map_number);
  const size_t idx = static_cast<size_t>(mapNumber - 1);
  if (idx < ctx->map_sides.size()) {
    const std::string& side = ctx->map_sides[idx];
    if (side == "team1_ct") WebhookUpdateMapSide(mapNumber, "team2_ct");
    else if (side == "team2_ct") WebhookUpdateMapSide(mapNumber, "team1_ct");
  }
  if (!SwapTeamsNow()) {
    if (why) *why = "the command could not be queued";
    return false;
  }
  ApplyTeamNamesNow();  // team names follow the sides
  Print("match: teams swapped (map %d)\n", mapNumber);
  return true;
}

bool MatchFeaturesRenameTeam(int team, const std::string& name, std::string* why) {
  auto ctx = WebhookGetMatchContext();
  if (!ctx || ctx->slug == "scrim") {
    if (why) *why = "no match loaded";
    return false;
  }
  if (fleet_bridge::Assigned()) {
    if (why) *why = "this match comes from the platform: rename the team there";
    return false;
  }
  const std::string clean = SanitizeTeamName(name);
  if (clean.empty() || (team != 1 && team != 2)) {
    if (why) *why = "usage: .team1 <name> / .team2 <name>";
    return false;
  }
  (team == 1 ? ctx->team1_name : ctx->team2_name) = clean;
  WebhookSetMatchContext(*ctx);
  ApplyTeamNamesNow();  // mp_teamname_1 / _2
  Print("match: team%d renamed to \"%s\"\n", team, clean.c_str());
  return true;
}

void MatchFeaturesTick() {
  const double now = host::NowSeconds();
  // auto_5v5: from the round start until the freeze time ends, every 250 ms, until CS2 paused
  // (marked) or the check is over. Two byte reads of the game rules and one per player.
  if (const int rs = g_roundStartSeq.load(); rs != g_rsSeqAuto5v5) {
    g_rsSeqAuto5v5 = rs;
    g_auto5v5Pending = true;
    g_auto5v5NextAt = 0;
  }
  if (g_auto5v5Pending && !g_inFreeze.load()) g_auto5v5Pending = false;
  if (g_auto5v5Pending && now >= g_auto5v5NextAt) {
    g_auto5v5NextAt = now + 0.25;
    if (MaybeMarkAuto5v5Pause()) g_auto5v5Pending = false;
  }
  EnginePauseTick(now);
  KnifeLeaversTick(now);
  const PauseSnapshot ps = PauseStateGet();
  const auto ctx = WebhookGetMatchContext();
  const MatchRules rules = EffectiveRules();

  if (ps.paused && !g_wasPaused) {
    g_wasPaused = true;
    g_effectiveAt = g_inFreeze.load() ? now : 0;
    g_rsSeqAtPause = g_roundStartSeq.load();
    g_feSeqAtPause = g_freezeEndSeq.load();
    g_warnedAutoUnpause = false;
  } else if (!ps.paused) {
    g_wasPaused = false;
    g_auto5v5FullSince = 0;
    g_waitFor.clear();
  }
  int secondsLeft = -1;
  // A pause holds freeze time, so a round being played means the game was unpaused without Ready
  // Up (the console, another plugin, a failover resume): the pause is over, and the platform stops
  // showing it (Vikunja 1828). The engine check keeps a pause that still waits for the next freeze
  // time (mp_pause_match sent in the tick the freeze ended).
  const bool playedOn =
      ps.paused && g_freezeEndSeq.load() != g_feSeqAtPause && !g_inFreeze.load() && EngineMatchPaused() == 0;
  if (ps.paused && ps.type == "technical" && g_effectiveAt > 0 && ps.team != WebhookTeam::Unknown && LiveMap()) {
    if (g_techCountedTo == 0) g_techCountedTo = g_effectiveAt;
    const int whole = static_cast<int>(now - g_techCountedTo);
    if (whole > 0) {
      PauseStateAddTechSeconds(ps.team, whole);
      g_techCountedTo += whole;
    }
  } else {
    g_techCountedTo = 0;
  }
  if (!playedOn) g_playedOnSince = 0;
  if (ps.paused) {
    if (g_effectiveAt == 0 && g_roundStartSeq.load() != g_rsSeqAtPause) g_effectiveAt = now;
    if (ps.type == "tactical" && g_freezeEndSeq.load() != g_feSeqAtPause) {
      Unpause("tactical timeout over");
    } else if (ps.type == "auto_5v5" && g_freezeEndSeq.load() != g_feSeqAtPause) {
      Unpause("freeze time ended: the engine is not paused (auto_5v5)");
    } else if (playedOn) {
      if (g_playedOnSince == 0) g_playedOnSince = now;
      if (now - g_playedOnSince >= 1.0) {
        g_playedOnSince = 0;
        Unpause("a round is being played: the game was unpaused outside Ready Up");
      }
    } else if (ps.type == "auto_5v5" && LiveMap()) {
      // The player is back (or the wait is over): on with the round, nobody has to .unpause.
      if (now >= g_auto5v5CountAt) {
        g_auto5v5CountAt = now + 0.25;
        CountSides(&g_auto5v5Ct, &g_auto5v5T);
      }
      const int ct = g_auto5v5Ct, t = g_auto5v5T;
      // A disconnect pause ends when its players are back; CS2's own when both sides have 5.
      const bool full = g_waitFor.empty() ? Auto5v5ShortSide(ct, t) == 0 : WaitedForAreBack();
      if (full) {
        if (g_auto5v5FullSince == 0) {
          g_auto5v5FullSince = now;
          text::ChatAll("pause.full_again");
          if (HudScreensOn()) {
            HudScreensNoticeAll(NoticeSpec("id=unpause\ncolor=live\ntimer=5\n", "notice.both_full", "notice.going_live"), 5.0);
          }
        }
      } else {
        g_auto5v5FullSince = 0;
      }
      const double paused = g_effectiveAt > 0 ? now - g_effectiveAt : 0;
      const double fullFor = g_auto5v5FullSince > 0 ? now - g_auto5v5FullSince : 0;
      const std::string why = g_waitFor.empty()
                                  ? Auto5v5UnpauseReason(ct, t, fullFor, paused, rules.disconnect_pause_max_seconds)
                                  : Auto5v5UnpauseReason(full ? 5 : 0, full ? 5 : 0, fullFor, paused,
                                                         rules.disconnect_pause_max_seconds);
      if (!why.empty() && EnqueueServerCommand("mp_unpause_match")) {
        g_auto5v5FullSince = 0;
        g_waitFor.clear();
        Unpause(why == "full" ? "both teams are full again (auto_5v5)" : "the disconnect pause time is up");
        if (why == "timeout") text::ChatAll("pause.missing_wait_over");
      }
    } else if (ps.type == "technical" && (rules.tech_pause_max_seconds > 0 || rules.tech_pause_budget_seconds > 0) &&
               g_effectiveAt > 0 && LiveMap()) {
      secondsLeft = TechPauseEndsIn(static_cast<int>(now - g_effectiveAt), rules.tech_pause_max_seconds,
                                    PauseStateTechSeconds(ps.team), rules.tech_pause_budget_seconds);
      if (secondsLeft <= 10 && secondsLeft > 0 && !g_warnedAutoUnpause) {
        g_warnedAutoUnpause = true;
        text::ChatAll("pause.tech_ends_in", {{"seconds", std::to_string(secondsLeft)}});
      }
      if (secondsLeft == 0 && EnqueueServerCommand("mp_unpause_match")) {
        Unpause("technical pause time is up");
        text::ChatAll("pause.tech_time_up");
      }
    }
  }

  ForfeitTick(now);

  LiveHudInfo h;
  const PauseSnapshot cur = PauseStateGet();
  if (ctx && LiveMap()) {
    h.team1 = TeamName(*ctx, WebhookTeam::Team1);
    h.team2 = TeamName(*ctx, WebhookTeam::Team2);
    h.bothRequired = rules.both_teams_unpause != 0;
    if (cur.paused) {
      h.paused = true;
      h.type = cur.type.empty() ? "admin" : cur.type;
      if (cur.team != WebhookTeam::Unknown) h.byTeam = TeamName(*ctx, cur.team);
      h.pendingFreeze = g_effectiveAt == 0;
      h.secondsLeft = secondsLeft;
      // A second of slack: with both limits equal the two round apart.
      const int budgetLeft = TechPauseBudgetLeft(PauseStateTechSeconds(cur.team), rules.tech_pause_budget_seconds);
      h.sharedLeft = secondsLeft >= 0 && budgetLeft >= 0 && budgetLeft <= secondsLeft + 1;
      h.team1Confirmed = cur.team1_ready_to_unpause;
      h.team2Confirmed = cur.team2_ready_to_unpause;
    }
    if (g_ff.Running()) {
      h.forfeit = true;
      h.forfeitTeam = g_ff.AbsentTeam() == 1 ? h.team1 : h.team2;
      h.forfeitSecondsLeft = g_ff.SecondsLeft(now);
    }
  }
  std::lock_guard<std::mutex> lk(g_hudMu);
  g_hud = std::move(h);
}

LiveHudInfo MatchFeaturesHud() {
  std::lock_guard<std::mutex> lk(g_hudMu);
  return g_hud;
}

void MatchFeaturesAdminUnpausing() {
  if (PauseStateGet().type != "auto_5v5") return;
  // Ready Up's own disconnect pause: nothing of CS2's to turn off, the next drop pauses again.
  if (!g_waitFor.empty()) {
    g_waitFor.clear();
    return;
  }
  // An unpause while a side is still short was undone by CS2 at once (2026-10-14: a bot-filled
  // test match stayed paused after the admin unpause).
  if (EnqueueServerCommand("sv_matchpause_auto_5v5 0")) {
    text::ChatAll("pause.admin_unpaused_auto_off");
    Print("pause: admin unpause of auto_5v5; sv_matchpause_auto_5v5 0 for the rest of the map\n");
  }
}

void MatchFeaturesOnPlayerLeft(uint64_t steamid64, const std::string& name) {
  const auto ctx = WebhookGetMatchContext();
  const bool knife = GetMode() == ReadyUpMode::MatchKnife;
  if (!ctx || !steamid64 || (!LiveMap() && !knife) || ctx->slug == "scrim") return;
  const auto it = ctx->roster_team.find(steamid64);
  if (it == ctx->roster_team.end()) return;
  const std::string who = name.empty() ? "A player" : name;
  {
    std::lock_guard<std::mutex> lk(g_leftMu);
    if (!g_left.insert(steamid64).second) return;
    if (knife) g_leftInKnife[steamid64] = who;
  }
  // Ready Up pauses for every ruleset and team size (CS2's sv_matchpause_auto_5v5 counts to 5 and
  // looks only at round starts, so a player who crashed in freeze time left their team a man down
  // for the round; Sivert, 2026-12-03). In freeze time it holds at once, mid-round from the next
  // freeze time, and in the knife round from the first live one.
  const bool pauses = !ctx->bot_fill && !ctx->simulation && !SimulationActive();
  const MatchRules rules = EffectiveRules();
  if (pauses && !knife) PauseForLeaver(*ctx, steamid64, who, it->second);
  const text::Msg m = PlayerLeftChatLine(who, TeamName(*ctx, it->second), pauses, rules.disconnect_pause_max_seconds);
  text::ChatAll(m.key, m.args);
}

void MatchFeaturesOnPlayerBack(uint64_t steamid64, const std::string& name) {
  {
    std::lock_guard<std::mutex> lk(g_leftMu);
    if (!g_left.erase(steamid64)) return;
  }
  if (!Playing(GetMode())) return;
  text::ChatAll(name.empty() ? "player.someone_back" : "player.back", {{"name", name}});
}

}  // namespace readyup
