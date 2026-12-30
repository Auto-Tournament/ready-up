#pragma once
// Players who join during match warmup (modes.cpp ModesOnHumanJoinedTeam). mp_join_grace_time lets
// them spawn on their own; this decides when one did not and the warmup round has to restart for
// them. Engine-free, ctest `match_warmup_spawn`.
//
// Warmup is one long round. The restart used to run for every join, and each one respawned
// everybody and threw away the weapons they had bought.
#include <cstdint>
#include <unordered_map>

namespace readyup {

class WarmupSpawns {
 public:
  enum class Player {
    Gone,     // left the server, or a spectator now
    Waiting,  // on a team and not alive, or nothing known about them yet
    Alive,
  };

  // The engine's alive flag may still be the one from before a team change this long after it.
  static constexpr double kSettleSeconds = 1.0;
  // Not alive this long after joining: the grace time did not spawn them.
  static constexpr double kWaitSeconds = 4.0;
  // The same when no human is alive: the restart takes nothing from anyone.
  static constexpr double kWaitNobodyAliveSeconds = 1.5;
  // Between two restarts, so a few joins land in the same one.
  static constexpr double kRestartGapSeconds = 4.0;

  // Joined CT or T. A move by the team lock is a join of its own: the clock starts again.
  void Joined(uint64_t steamid64, double now) { joined_[steamid64] = now; }
  void Clear() { joined_.clear(); }
  bool Empty() const { return joined_.empty(); }

  // Every tick while someone is on the list. `playerOf(steamid64)` -> Player. True = restart the
  // warmup round now; that spawns everyone, so the list is empty after it.
  template <typename PlayerOf>
  bool RestartDue(double now, bool anyHumanAlive, PlayerOf playerOf) {
    bool due = false;
    for (auto it = joined_.begin(); it != joined_.end();) {
      const Player p = playerOf(it->first);
      const double waited = now - it->second;
      if (p == Player::Gone || (p == Player::Alive && waited >= kSettleSeconds)) {
        it = joined_.erase(it);
        continue;
      }
      if (p == Player::Waiting && waited >= (anyHumanAlive ? kWaitSeconds : kWaitNobodyAliveSeconds)) due = true;
      ++it;
    }
    if (!due || now - lastRestart_ < kRestartGapSeconds) return false;
    lastRestart_ = now;
    joined_.clear();
    return true;
  }

 private:
  std::unordered_map<uint64_t, double> joined_;  // steamid64 -> when they joined their team
  double lastRestart_ = -1e9;
};

}  // namespace readyup
