// Offline tests for readyup/match_rules.h: rule resolution, technical pause limits, the unpause
// rule, the auto-unpause countdown, the engine's auto 5v5 pause, the .forceready threshold, team
// name sanitizing and the team-left forfeit timer, warmup money and the warmup weapon cleanup.
// ctest `match_rules`.
#include "readyup/phase_cvars.h"
#include "readyup/match_rules.h"
#include "readyup/warmup_money.h"
#include "readyup/weapon_cleanup.h"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace readyup;

extern const i18n::Locale kReadyUpLocales[];  // plugins/match/locales
extern const size_t kReadyUpLocaleCount;

// The English text of rule lines (the keys must exist: a missing key would come back as the key).
static std::vector<std::string> En(const std::vector<text::Msg>& lines) {
  static const i18n::Catalog c = [] {
    i18n::Catalog x;
    x.Load(kReadyUpLocales, kReadyUpLocaleCount);
    return x;
  }();
  std::vector<std::string> out;
  for (const auto& l : lines) out.push_back(c.Tr("en", l.key, l.args));
  return out;
}

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                                 \
  do {                                                                              \
    ++g_checks;                                                                     \
    if (!(cond)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
      ++g_failures;                                                                 \
    }                                                                               \
  } while (0)

static void TestResolve() {
  const MatchRules d = BuiltinDefaultRules();
  CHECK(d.tech_pauses_per_team == 0 && d.tech_pause_max_seconds == 300 && d.both_teams_unpause == 1);
  CHECK(d.tech_pause_budget_seconds == 120);
  CHECK(d.allow_force_ready == 1 && d.min_players_to_ready == 0 && d.forfeit_after_seconds == 240);

  // Nothing set anywhere: defaults.
  MatchRules r = ResolveRules(MatchRules{}, MatchRules{});
  CHECK(r.tech_pauses_per_team == 0 && r.forfeit_after_seconds == 240);

  // config.json (base) over defaults, the match over both; 0 is a value, not "unset".
  MatchRules cfg;
  cfg.tech_pauses_per_team = 5;
  cfg.forfeit_after_seconds = 0;
  cfg.both_teams_unpause = 0;
  MatchRules match;
  match.tech_pauses_per_team = 1;
  match.tech_pause_max_seconds = 0;
  r = ResolveRules(match, cfg);
  CHECK(r.tech_pauses_per_team == 1);
  CHECK(r.tech_pause_max_seconds == 0);
  CHECK(r.forfeit_after_seconds == 0);
  CHECK(r.both_teams_unpause == 0);
  CHECK(r.allow_force_ready == 1);
  // Booleans normalize to 0/1.
  match.allow_force_ready = 7;
  CHECK(ResolveRules(match, cfg).allow_force_ready == 1);
}

static void TestPauses() {
  // Limit 2: the third technical pause is refused.
  CHECK(TechPauseAllowed(0, 2));
  CHECK(TechPauseAllowed(1, 2));
  CHECK(!TechPauseAllowed(2, 2));
  CHECK(TechPausesLeft(1, 2) == 1);
  CHECK(TechPausesLeft(2, 2) == 0);
  CHECK(TechPausesLeft(5, 2) == 0);
  // 0 = unlimited.
  CHECK(TechPauseAllowed(100, 0));
  CHECK(TechPausesLeft(100, 0) == -1);

  // Auto-unpause countdown.
  CHECK(TechPauseSecondsLeft(0, 300) == 300);
  CHECK(TechPauseSecondsLeft(299, 300) == 1);
  CHECK(TechPauseSecondsLeft(300, 300) == 0);
  CHECK(TechPauseSecondsLeft(1000, 300) == 0);
  CHECK(TechPauseSecondsLeft(-5, 300) == 300);
  CHECK(TechPauseSecondsLeft(50, 0) == -1);  // no limit

  // Tech pause time per team per map (FACEIT-style budget).
  {
    MatchRules m, c;
    c.tech_pause_budget_seconds = 120;
    CHECK(ResolveRules(m, c).tech_pause_budget_seconds == 120);
    m.tech_pause_budget_seconds = 0;
    CHECK(ResolveRules(m, c).tech_pause_budget_seconds == 0);  // the match turns it off
  }
  CHECK(TechPauseBudgetLeft(0, 120) == 120);
  CHECK(TechPauseBudgetLeft(90, 120) == 30);
  CHECK(TechPauseBudgetLeft(200, 120) == 0);
  CHECK(TechPauseBudgetLeft(30, 0) == -1);  // no budget
  // The per-pause limit or the team's time left, whichever ends first.
  CHECK(TechPauseEndsIn(10, 300, 100, 120) == 20);   // budget first
  CHECK(TechPauseEndsIn(290, 300, 10, 1000) == 10);  // per-pause limit first
  CHECK(TechPauseEndsIn(10, 0, 100, 120) == 20);     // no per-pause limit
  CHECK(TechPauseEndsIn(10, 300, 100, 0) == 290);    // no budget
  CHECK(TechPauseEndsIn(10, 0, 100, 0) == -1);       // neither
  CHECK(TechPauseEndsIn(10, 300, 500, 120) == 0);    // budget used up

  // Unpause: both teams, or the pausing team alone.
  CHECK(!UnpauseSatisfied(true, false, true, 1));
  CHECK(UnpauseSatisfied(true, true, true, 1));
  CHECK(UnpauseSatisfied(true, false, false, 1));
  CHECK(!UnpauseSatisfied(false, true, false, 1));  // the other team cannot end team1's pause
  CHECK(UnpauseSatisfied(false, true, false, 2));
  CHECK(UnpauseSatisfied(false, true, false, 0));  // no pausing team: either one
  CHECK(!UnpauseSatisfied(false, false, false, 0));
}

// An engine pause Ready Up did not start: cleared at go-live when both sides are full (the stale
// map-load pause, 2026-10-17), recorded when a side is short or outside the go-live window.
static void TestEnginePause() {
  using A = EnginePauseAction;
  // The final: paused since map load, 5v5, live just started, no Ready Up pause -> clear it.
  CHECK(DecideEnginePause(1, false, true, true, true, 5, 5, 5, 0) == A::Clear);
  CHECK(DecideEnginePause(1, false, true, true, false, 5, 5, 5, 0) == A::Clear);
  // A side short at go-live: a real auto_5v5 pause, recorded, not fought.
  CHECK(DecideEnginePause(1, false, true, true, true, 4, 5, 5, 0) == A::MarkAuto5v5);
  CHECK(DecideEnginePause(1, false, true, true, true, 5, 3, 5, 0) == A::MarkAuto5v5);
  CHECK(DecideEnginePause(1, false, true, true, false, 4, 5, 5, 0) == A::MarkEngine);
  // Ready Up's own pause, the engine not paused or unknown, warmup: nothing.
  CHECK(DecideEnginePause(1, true, true, true, true, 5, 5, 5, 0) == A::None);
  CHECK(DecideEnginePause(0, false, true, true, true, 5, 5, 5, 99) == A::None);
  CHECK(DecideEnginePause(-1, false, true, true, true, 5, 5, 5, 99) == A::None);
  CHECK(DecideEnginePause(1, false, false, true, true, 5, 5, 5, 99) == A::None);
  // Outside the window: recorded once held for the hold time (Ready Up's own pause commands
  // race the engine for a frame or two), never cleared.
  CHECK(DecideEnginePause(1, false, true, false, true, 5, 5, 5, 0) == A::None);
  CHECK(DecideEnginePause(1, false, true, false, true, 5, 5, 5, kEnginePauseMarkHoldSeconds - 0.1) == A::None);
  CHECK(DecideEnginePause(1, false, true, false, true, 5, 5, 5, kEnginePauseMarkHoldSeconds) == A::MarkEngine);
  CHECK(DecideEnginePause(1, false, true, false, true, 4, 5, 5, kEnginePauseMarkHoldSeconds) == A::MarkAuto5v5);
  // Wingman: full is players_per_team (2), not 5.
  CHECK(DecideEnginePause(1, false, true, true, false, 2, 2, 2, 0) == A::Clear);
  CHECK(DecideEnginePause(1, false, true, true, false, 1, 2, 2, 0) == A::MarkEngine);
  CHECK(DecideEnginePause(1, false, true, true, true, 5, 5, 0, 0) == A::Clear);  // 0 = 5
}

static void TestAuto5v5() {
  // Rule on, live, not paused: a side short of 5 players at a round start means the engine pauses.
  CHECK(!Auto5v5PauseExpected(true, true, false, 5, 5));
  CHECK(!Auto5v5PauseExpected(true, true, false, 6, 5));  // more than 5 is not "short"
  CHECK(Auto5v5PauseExpected(true, true, false, 4, 5));
  CHECK(Auto5v5PauseExpected(true, true, false, 5, 4));
  CHECK(Auto5v5PauseExpected(true, true, false, 0, 0));
  // Off, not live, or a pause already running: nothing to mark.
  CHECK(!Auto5v5PauseExpected(false, true, false, 4, 5));
  CHECK(!Auto5v5PauseExpected(true, false, false, 4, 5));
  CHECK(!Auto5v5PauseExpected(true, true, true, 4, 5));
  // Only when CS2 really paused (2026-10-17, server-2: a stale count of 4 v 4 with 10 players on
  // teams marked a pause at every round start, ended at freeze end).
  CHECK(Auto5v5Decide(true, true, false, 0, 4, 4) == Auto5v5Check::Wait);
  CHECK(Auto5v5Decide(true, true, false, 1, 4, 5) == Auto5v5Check::Mark);
  CHECK(Auto5v5Decide(true, true, false, 1, 5, 5) == Auto5v5Check::Done);  // an admin's pause
  CHECK(Auto5v5Decide(true, true, true, 1, 4, 5) == Auto5v5Check::Done);
  CHECK(Auto5v5Decide(false, true, false, 1, 4, 5) == Auto5v5Check::Done);
  CHECK(Auto5v5Decide(true, false, false, 1, 4, 5) == Auto5v5Check::Done);
  // Engine state unknown: the counts, as before.
  CHECK(Auto5v5Decide(true, true, false, -1, 4, 5) == Auto5v5Check::Mark);
  CHECK(Auto5v5Decide(true, true, false, -1, 5, 5) == Auto5v5Check::Done);
  // The short side: the one with fewer players, CT on a tie; 0 when both are full.
  CHECK(Auto5v5ShortSide(5, 5) == 0);
  // An auto_5v5 pause ends by itself: both sides full for 5 s, or the time cap.
  CHECK(Auto5v5UnpauseReason(5, 5, kAuto5v5FullHoldSeconds, 30, 300) == "full");
  CHECK(Auto5v5UnpauseReason(5, 5, 1, 30, 300).empty());  // just back: hold on a moment
  CHECK(Auto5v5UnpauseReason(4, 5, 0, 30, 300).empty());
  CHECK(Auto5v5UnpauseReason(4, 5, 0, 300, 300) == "timeout");
  CHECK(Auto5v5UnpauseReason(4, 5, 0, 9999, 0).empty());  // 0: no limit
  CHECK(Auto5v5ShortSide(4, 5) == 3);
  CHECK(Auto5v5ShortSide(5, 3) == 2);
  CHECK(Auto5v5ShortSide(4, 4) == 3);
  CHECK(Auto5v5ShortSide(2, 7) == 3);
  // Going live: what is played and for how long, one chat message per line.
  CHECK((En(GoLiveRulesLines(1, 1, "de_inferno", 16, true, 3, -1, false)) ==
         std::vector<std::string>{"one map: Inferno.", "16 rounds, first to 9 wins.", "sides switch after 8 rounds.",
                                  "at 8-8, overtime: 6 rounds, first to 4, until someone wins."}));
  CHECK((En(GoLiveRulesLines(2, 3, "de_nuke", 24, false, 3, -1, false)) ==
         std::vector<std::string>{"map 2 of 3 (first to 2 maps): Nuke.", "24 rounds, first to 13 wins.",
                                  "sides switch after 12 rounds.", "at 12-12, the map is a draw."}));
  CHECK(En(GoLiveRulesLines(1, 1, "de_dust2", 24, true, 3, 2, true)).back() ==
        "at 12-12, overtime: 6 rounds, first to 4, at most 2, then total damage decides.");
  CHECK(En(GoLiveRulesLines(1, 1, "", 0, false, 0, 0, false)) == std::vector<std::string>{"one map."});
  // A rostered player leaving a live map: what chat says will happen.
  CHECK(En({PlayerLeftChatLine("Emil", "Team Emil", false, 0)})[0] ==
        "Emil (Team Emil) left the server. The match goes on; they can rejoin with the same connect link.");
  CHECK(En({PlayerLeftChatLine("Emil", "Team Emil", true, 0)})[0] ==
        "Emil (Team Emil) left the server. The match pauses at the next freeze time until they are back.");
  CHECK(En({PlayerLeftChatLine("Emil", "Team Emil", true, 300)})[0] ==
        "Emil (Team Emil) left the server. The match pauses at the next freeze time until they are back "
        "(at most 5 min).");
  // Both teams resume it (it belongs to nobody): the pauser is ignored when both are required.
  CHECK(!UnpauseSatisfied(true, false, true, 1));
  CHECK(UnpauseSatisfied(true, true, true, 2));
}

static void TestForceReady() {
  // min 0 = the full roster.
  CHECK(ForceReadyRequired(5, 0) == 5);
  CHECK(!ForceReadyAllowed(4, 5, 0));
  CHECK(ForceReadyAllowed(5, 5, 0));
  // min 4 of 5.
  CHECK(ForceReadyRequired(5, 4) == 4);
  CHECK(ForceReadyAllowed(4, 5, 4));
  CHECK(!ForceReadyAllowed(3, 5, 4));
  // min above the roster: the roster.
  CHECK(ForceReadyRequired(2, 5) == 2);
  CHECK(ForceReadyAllowed(2, 2, 5));
  // Empty roster never qualifies.
  CHECK(!ForceReadyAllowed(0, 0, 0));
}

static void TestTeamReady() {
  // Off by default; the match config wins over config.json.
  CHECK(BuiltinDefaultRules().team_ready == 0);
  MatchRules m, base;
  CHECK(ResolveRules(m, base).team_ready == 0);
  base.team_ready = 1;
  CHECK(ResolveRules(m, base).team_ready == 1);
  m.team_ready = 0;
  CHECK(ResolveRules(m, base).team_ready == 0);
  // Rule off: always the player alone.
  CHECK(DecideTeamReady(false, true, 5, 5, 0) == TeamReadyAction::Single);
  CHECK(DecideTeamReady(false, false, 5, 5, 0) == TeamReadyAction::Single);
  // On: the whole team once .forceready's threshold is met.
  CHECK(DecideTeamReady(true, true, 5, 5, 0) == TeamReadyAction::Team);
  CHECK(DecideTeamReady(true, true, 4, 5, 0) == TeamReadyAction::NotEnough);
  CHECK(DecideTeamReady(true, true, 4, 5, 4) == TeamReadyAction::Team);
  CHECK(DecideTeamReady(true, true, 5, 7, 0, 5) == TeamReadyAction::Team);  // substitutes
  CHECK(DecideTeamReady(true, true, 0, 0, 0) == TeamReadyAction::NotEnough);
  // .unready un-readies the team whoever is connected.
  CHECK(DecideTeamReady(true, false, 1, 5, 0) == TeamReadyAction::Team);
}

static void TestTeamNames() {
  CHECK(SanitizeTeamName("Team Alpha") == "Team Alpha");
  CHECK(SanitizeTeamName("  Bad\";quit\n ") == "Badquit");
  CHECK(SanitizeTeamName("") == "");
  CHECK(SanitizeTeamName("   ") == "");
  const std::string longName(40, 'x');
  CHECK(SanitizeTeamName(longName).size() == 32);
  // Cut on a UTF-8 boundary: 31 ASCII bytes + a 2-byte character must not be split.
  const std::string utf = std::string(31, 'a') + "\xC3\xA6" + "b";
  CHECK(SanitizeTeamName(utf) == std::string(31, 'a'));
}

static void TestForfeit() {
  using A = ForfeitTimer::Action;
  ForfeitTimer t;
  // Both present: nothing.
  auto r = t.Update(0, true, 240, true, true);
  CHECK(r.action == A::None && !t.Running());
  // Team2 leaves at t=10.
  r = t.Update(10, true, 240, true, false);
  CHECK(r.action == A::Started && r.absentTeam == 2 && r.secondsLeft == 240);
  CHECK(t.Running());
  r = t.Update(100.2, true, 240, true, false);
  CHECK(r.action == A::None && r.secondsLeft == 150);
  // Someone reconnects: cancelled.
  r = t.Update(120, true, 240, true, true);
  CHECK(r.action == A::Cancelled && r.absentTeam == 2 && !t.Running());
  // Leaves again: a fresh countdown.
  r = t.Update(130, true, 240, true, false);
  CHECK(r.action == A::Started && r.secondsLeft == 240);
  r = t.Update(369.9, true, 240, true, false);
  CHECK(r.action == A::None && r.secondsLeft == 1);
  r = t.Update(370, true, 240, true, false);
  CHECK(r.action == A::Expired && r.absentTeam == 2);
  // Fires once.
  r = t.Update(371, true, 240, true, false);
  CHECK(r.action == A::None && !t.Running());
  // The map ended (not live): reset without a "cancelled".
  r = t.Update(372, false, 240, true, false);
  CHECK(r.action == A::None);
  CHECK(!t.Running() && t.AbsentTeam() == 0);

  // Everyone gone (empty server) and rule off: no countdown.
  ForfeitTimer u;
  CHECK(u.Update(0, true, 240, false, false).action == A::None);
  CHECK(u.Update(0, true, 0, true, false).action == A::None);
  CHECK(u.Update(0, false, 240, true, false).action == A::None);
  // Team1 leaves, then the whole server empties: cancelled; team1 still gone later restarts.
  CHECK(u.Update(1, true, 60, false, true).action == A::Started);
  CHECK(u.Update(2, true, 60, false, false).action == A::Cancelled);
  r = u.Update(3, true, 60, false, true);
  CHECK(r.action == A::Started && r.absentTeam == 1);
  // The other team leaving instead restarts the countdown for it.
  r = u.Update(4, true, 60, true, false);
  CHECK(r.action == A::Started && r.absentTeam == 2 && r.secondsLeft == 60);
  // Leaving the live map while counting cancels it.
  CHECK(u.Update(5, false, 60, true, false).action == A::Cancelled);
}

// The built-in phase commands (phase_cvars.h) by their old file name, one per line.
static std::string ReadCfg(const char* name) {
  using namespace phase_cvars;
  const std::string n = std::string(name).substr(0, std::string(name).find(".cfg"));
  for (const Phase* p : {&kIdlePhase, &kWarmupPhase, &kKnifePhase, &kPracPhase, &kLivePhase, &kLiveWingmanPhase,
                         &kEsportsLivePhase}) {
    if (n != p->name) continue;
    std::string out;
    for (size_t i = 0; i < p->count; ++i) out += std::string(p->lines[i]) + "\n";
    return out;
  }
  return "";
}

// "cvar value" appears as a line of the cfg (columns may be padded with spaces).
static bool CfgSets(const std::string& cfg, const std::string& cmd) {
  const size_t sp = cmd.find(' ');
  const std::string cvar = cmd.substr(0, sp), value = cmd.substr(sp + 1);
  std::istringstream in(cfg);
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream ls(line);
    std::string k, v;
    if ((ls >> k >> v) && k == cvar && v == value) return true;
  }
  return false;
}

static void TestWeaponCleanup() {
  // Sweep: idle, scrim warmup, match warmup; not once go-live is pending, not when off.
  CHECK(WeaponCleanupActive("idle", false, true) && WeaponCleanupActive("scrim_warmup", false, true));
  CHECK(WeaponCleanupActive("match_warmup", false, true));
  CHECK(!WeaponCleanupActive("match_warmup", true, true) && !WeaponCleanupActive("scrim_warmup", false, false));
  CHECK(!WeaponCleanupActive("match_live", false, true) && !WeaponCleanupActive("match_knife", false, true));
  CHECK(!WeaponCleanupActive("practice", false, true) && !WeaponCleanupActive("postgame", false, true));
  CHECK(!WeaponCleanupActive(nullptr, false, true));

  // Classes: every weapon, the C4 too (no bomb in warmup); no projectiles, players or items.
  CHECK(WeaponCleanupClass("weapon_ak47") && WeaponCleanupClass("weapon_hegrenade") && WeaponCleanupClass("weapon_knife"));
  CHECK(WeaponCleanupClass("weapon_taser") && WeaponCleanupClass("weapon_m4a1_silencer"));
  CHECK(WeaponCleanupClass("weapon_c4") && !WeaponCleanupClass("hegrenade_projectile") && !WeaponCleanupClass("planted_c4"));
  CHECK(!WeaponCleanupClass("cs_player_pawn") && !WeaponCleanupClass("weaponworldmodel") && !WeaponCleanupClass(nullptr));

  // Grace: removed only after kWeaponCleanupGraceSeconds unowned; a pickup starts it over.
  DroppedWeaponTracker t;
  const double g = kWeaponCleanupGraceSeconds;
  CHECK(!t.Unowned(100, 10.0));            // first seen on the ground
  CHECK(!t.Unowned(100, 10.0 + g - 0.1));  // not yet
  CHECK(t.Unowned(100, 10.0 + g));         // on the ground long enough
  CHECK(!t.Unowned(200, 11.0));
  t.Owned(200);                            // picked up
  CHECK(!t.Unowned(200, 11.0 + g));        // dropped again: grace starts over
  CHECK(t.Unowned(200, 11.0 + 2 * g));
  t.Forget(100);
  CHECK(!t.Unowned(100, 20.0));  // removed; a new entity with that handle starts over
  // Prune: handles not seen for a while (the entity is gone) are forgotten.
  CHECK(!t.Unowned(300, 30.0));
  t.Prune(30.0 + 2 * g + 1);
  CHECK(t.Size() == 0);
  CHECK(!t.Unowned(300, 40.0));

  // The warmup cvars stop death drops; the go-live list puts every one of them back.
  for (const char* w : kWarmupNoDropCmds) {
    const std::string cvar = std::string(w).substr(0, std::string(w).find(' '));
    bool restored = false;
    for (const char* l : kLiveDropCmds) restored = restored || std::string(l).rfind(cvar + " ", 0) == 0;
    CHECK(restored);
  }
  // No bomb in warmup / idle (idle.cfg repeats it for an older warmup.cfg), practice keeps it.
  CHECK(CfgSets(ReadCfg("idle.cfg"), "mp_give_player_c4 0") && CfgSets(ReadCfg("knife.cfg"), "mp_give_player_c4 0"));
  CHECK(CfgSets(ReadCfg("prac.cfg"), "mp_give_player_c4 \"1\""));
  // And the shipped cfgs agree: warmup.cfg sets the warmup values, live.cfg and esports_live.cfg
  // the go-live ones.
  const std::string warmup = ReadCfg("warmup.cfg"), live = ReadCfg("live.cfg"), esports = ReadCfg("esports_live.cfg");
  CHECK(!warmup.empty() && !live.empty() && !esports.empty());
  for (const char* w : kWarmupNoDropCmds) {
    if (!CfgSets(warmup, w)) std::fprintf(stderr, "warmup.cfg lacks `%s`\n", w);
    CHECK(CfgSets(warmup, w));
  }
  for (const char* l : kLiveDropCmds) {
    if (!CfgSets(live, l)) std::fprintf(stderr, "live.cfg lacks `%s`\n", l);
    if (!CfgSets(esports, l)) std::fprintf(stderr, "esports_live.cfg lacks `%s`\n", l);
    CHECK(CfgSets(live, l) && CfgSets(esports, l));
  }

  // Going live undoes the knife round: every cvar it sets is set again, pistols and armor included.
  // The esports phase starts with CS2's own gamemode_competitive, which does that.
  CHECK(esports.find("exec gamemode_competitive\n") != std::string::npos);
  for (const char* name : {"live.cfg", "live_wingman.cfg"}) {
    const std::string cfg = "\n" + ReadCfg(name);
    std::istringstream knife(ReadCfg("knife.cfg"));
    std::string line;
    while (std::getline(knife, line)) {
      const std::string cvar = line.substr(0, line.find(' '));
      if (cvar == "mp_restartgame") continue;
      if (cfg.find("\n" + cvar) == std::string::npos) std::fprintf(stderr, "%s lacks `%s`\n", name, cvar.c_str());
      CHECK(cfg.find("\n" + cvar) != std::string::npos);
    }
    CHECK(CfgSets(cfg, "mp_ct_default_secondary weapon_hkp2000") && CfgSets(cfg, "mp_t_default_secondary weapon_glock"));
    CHECK(CfgSets(cfg, "mp_free_armor 0"));
  }
}

static void TestTeamHudStatus() {
  TeamHudState a = TeamHudStatus(5, 5, 5);
  CHECK(a.ready && a.allHere && a.here == 5 && a.total == 5);
  a = TeamHudStatus(5, 5, 1);
  CHECK(!a.ready && a.allHere);
  a = TeamHudStatus(5, 4, 4);
  CHECK(!a.ready && !a.allHere && a.here == 4 && a.total == 5);
  a = TeamHudStatus(7, 7, 5, 5);  // substitutes: 5 ready of a full team of 5
  CHECK(a.ready && a.allHere && a.here == 5 && a.total == 5);
  a = TeamHudStatus(7, 6, 3, 5);
  CHECK(!a.ready && a.allHere && a.here == 5);
  a = TeamHudStatus(0, 0, 0);
  CHECK(!a.ready && !a.allHere && a.total == 0);
  a = TeamHudStatus(2, 2, 2, 5);  // 2-player roster in a 5-per-team match
  CHECK(a.ready && a.allHere && a.total == 2);
}

static void TestSpectators() {
  CHECK(BuiltinDefaultRules().min_spectators_to_ready == 0);
  MatchRules m;
  m.min_spectators_to_ready = 2;
  CHECK(ResolveRules(m, MatchRules{}).min_spectators_to_ready == 2);
  CHECK(ResolveRules(MatchRules{}, MatchRules{}).min_spectators_to_ready == 0);
  CHECK(SpectatorsReadyToGoLive(0, 0));   // default: never holds the match up
  CHECK(!SpectatorsReadyToGoLive(2, 1));
  CHECK(SpectatorsReadyToGoLive(2, 2) && SpectatorsReadyToGoLive(2, 3));
  CHECK(SpecCommandAllowed(false) && !SpecCommandAllowed(true));  // .spec
}

int main() {
  TestResolve();
  TestSpectators();
  TestPauses();
  TestAuto5v5();
  TestEnginePause();
  TestForceReady();
  TestTeamReady();
  TestTeamHudStatus();
  TestTeamNames();
  TestForfeit();
  // Warmup money top-up: scrim and match warmup only, and only when enabled.
  CHECK(WarmupMoneyActive("scrim_warmup", true) && WarmupMoneyActive("match_warmup", true));
  CHECK(WarmupMoneyActive("match_knife", true, true) && !WarmupMoneyActive("match_knife", true, false));
  CHECK(!WarmupMoneyActive("match_live", true, true) && !WarmupMoneyActive("match_knife", false, true));
  CHECK(!WarmupMoneyActive("scrim_warmup", false) && !WarmupMoneyActive("match_live", true));
  CHECK(!WarmupMoneyActive("practice", true) && !WarmupMoneyActive("idle", true) && !WarmupMoneyActive(nullptr, true));
  TestWeaponCleanup();
  std::printf("match_rules: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
