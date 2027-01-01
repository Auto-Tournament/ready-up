#pragma once

// readyup.match.v1 (core/include/readyup/match_iface.h): the match part of the core's local
// status endpoint. Moved from the core's status_feed.cpp: the summary fields, MatchState
// (docs/FLEET.md §9.1) and update_safe, plus the series / demo bookkeeping they need (fed by the
// match-flow and demo listeners).

#include "readyup/match_iface.h"
#include "readyup/status_snapshot.h"
#include "readyup/webhook.h"

#include <string>
#include <vector>

namespace readyup {

// Load: registers the match-flow / demo listeners.
void MatchStatusInstall();
// CS2's own pause state (the game rules' m_bMatchWaitingForResume / m_bGamePaused): 1 paused or
// waiting to pause, 0 not, -1 unknown (off the game thread, no game rules yet, schema missing).
// Game thread; a cached handle and two byte reads.
int EngineMatchPaused();
// CS2 shows its halftime scoreboard (the game rules' m_gamePhase): false when unknown. Game thread.
bool EngineHalftime();
// The match is over and CS2 shows its end of match (m_gamePhase), until the next map: false when
// unknown. Game thread.
bool EngineMatchOver();
// Match warmup: the round clock counts down to the auto-start, if the match has one
// (warmup_clock.h). gameTime: ru_tick_info::game_time. Game thread, on_tick.
void WarmupClockTick(double gameTime);
// Before the live / knife rules and their mp_restartgame <restartSeconds>: the round that is replaced
// does not run out first, which gave the CTs a round (warmup_clock.h). Players keep seeing 0:00.
void KeepRoundOpenUntilRestart(int restartSeconds);

// readyup.match.v1 get_status (game thread).
int MatchStatusGet(ru_match_status* out);

// The players the loaded match waits for and how many of them are ready, as the go-live check
// counts them: a full team per side (no substitutes), or with bot fill the connected humans
// only. The status endpoint and the console `state:` line both show it. Game thread.
void MatchReadyCount(const WebhookMatchContext& ctx, int* ready, int* total);

// The MatchState of the loaded match / scrim as the status endpoint builds it from the match
// flow (null when none is loaded). fleet_bridge overlays it on the platform's config. Game thread.
status::Json MatchStatusStateJson();

// A fleet failover resuming map N (FLEET.md §11.3): the series score and the results of the maps
// played before it, for the match `matchid` (the one just loaded). Game thread.
struct SeededMapResult {
  int map_number = 0;
  int team1 = 0, team2 = 0;
  std::string winner;  // team1 | team2 | none
};
void MatchStatusSeedSeries(unsigned long long matchid, int team1, int team2, const std::vector<SeededMapResult>& maps);

// Plugin reload (reload_state.cpp): series score / map results / demo states.
status::Json MatchStatusSnapshotJson();
void MatchStatusRestoreJson(const status::Json& j);

}  // namespace readyup
