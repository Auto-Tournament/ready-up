#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace readyup {

// Pickup/scrim flow (no match config loaded):
//
//   idle --(human on CT/T, scrim auto on)--> scrim_warmup
//   scrim_warmup --(no human on CT/T for 5s)--> idle
//   scrim_warmup --(all humans on CT/T ready + both sides populated)--> 5s countdown
//   countdown --(someone .ur / leaves / side empties)--> scrim_warmup (cancelled)
//   countdown --(expires)--> scrim match context created -> match_warmup, then
//       scrim_knife=1 (default): knife round (log-driven, see modes.h KnifePhase)
//           -> winner .stay/.switch (timeout: stay) -> live.cfg + restart
//       scrim_knife=0: go-live right away (live.cfg + mp_warmup_end + mp_restartgame 1)
//   match_warmup (go-live pending) --(Round_Start log line)--> match_live
//   scrim match, no humans connected for 60s --> idle (scrim ended)
//
// dev_bots_scrim=1 (testing only): with no humans on CT/T but bots on both sides,
// idle -> scrim_warmup, the bots count as everyone ready (countdown, knife, live as
// above) and the 60s empty-scrim timeout is skipped.
//
// `.ru mode idle` pauses the idle -> scrim_warmup auto-entry until `.ru mode scrim` or
// the next map change.

struct ScrimRoster {
  // Humans on CT/T: steamid64 -> cs team num (2=T, 3=CT).
  std::unordered_map<uint64_t, int> teamNum;
  // Connected humans not on CT/T (spectators/unassigned).
  std::unordered_set<uint64_t> spectators;
  // dev_bots_ready / dev_bots_scrim only: bot pseudo-id (see IsDevBotId) -> cs team num.
  // Bots are always READY and only count toward the "both sides populated"
  // check; they are never written into the match context, so they never
  // reach webhooks, the DB or persisted state.
  std::unordered_map<uint64_t, int> devBots;
};

struct ScrimCounts {
  int humansCt = 0;
  int humansT = 0;
  int devBotsCt = 0;
  int devBotsT = 0;
  int ready = 0;  // ready humans on CT/T
  int total = 0;  // humans on CT/T
  bool bothSides = false;
  bool allReady = false;  // total > 0 && ready == total (dev_bots_scrim: or bots only, both sides)
};

// Current teams from the log-derived human table (engine netvars when events
// are available) plus dev_bots_ready bots.
ScrimRoster BuildScrimRoster();
ScrimCounts CountScrimRoster(const ScrimRoster& roster);

// Creates the scrim match context from the current teams and goes live.
// Returns true if a scrim was started.
bool MaybeStartScrimIfAllReady(const ScrimRoster& roster);

// GameFrame thread (after modes Tick()).
void ScrimTick();

// `.ru mode idle` -> false, `.ru mode scrim` / map change -> true.
void ScrimSetAutoEnabled(bool enabled);
// The toggle above and the server setting scrim_when_idle (server_settings.h): both on = players
// joining an idle server start a scrim warmup.
bool ScrimAutoEnabled();
// The toggle alone (reload state).
bool ScrimAutoToggle();

// Seconds left on the all-ready countdown, or -1 when none is running.
int ScrimCountdownSecondsLeft();
// The same countdown in milliseconds (-1 when none is running): the HUD shows tenths at the end.
long long ScrimCountdownMsLeft();

// Router hook after a `.r`/`.ur` change: logs a `state:` line right away.
void ScrimNoteReadyChanged();

// One-line structured state log: `[ReadyUp] state: mode=... reason=<reason>`.
void EmitStateLog(const char* reason);

// Multi-line human-readable report for `.ru match state` / `ru match state`.
std::vector<std::string> BuildStateReport();

// Plugin reload (reload_state.cpp): the `.ru mode idle` flag and the map it was set on (a map
// change re-enables auto scrim warmup; a reload must not look like one).
std::string ScrimLastMap();
void ScrimRestore(bool autoEnabled, const std::string& lastMap);

}  // namespace readyup
