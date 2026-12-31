#pragma once
// The round clock in match warmup counts down to the auto-start (fleet rules.auto_start.at_ms: the
// platform starts the match then, ready or not). Without one it stays CS2's own long warmup round.
// Pure, ctest `match_warmup_clock`; match_status.cpp reads and writes the game rules.

#include <cmath>
#include <optional>

namespace readyup {

// Warmup is over (seconds, one clock): no round may end until the go-live restart has started the new
// one. With the clock at 0:00 CS2 would otherwise end the old round first, as won by the CTs on time.
inline bool HoldRoundEndAfterWarmup(double now, double lastWarmupAt, double lastRoundStartAt) {
  constexpr double kRestartSeconds = 3.0;  // mp_restartgame 1 takes 1 to 2; never hold for longer
  return lastWarmupAt > 0 && now - lastWarmupAt < kRestartSeconds && lastRoundStartAt <= lastWarmupAt;
}

class WarmupClock {
 public:
  // Past the start by this much: the platform waits for something (a short team's own timer), so
  // the clock goes back to the warmup round's instead of standing at 0:00.
  static constexpr double kOverdueSeconds = 15.0;
  // The warmup round's own time (mp_roundtime 60). Not read from the game: the first round after a
  // map load can start before that setting, with a normal round's time.
  static constexpr int kWarmupRoundSeconds = 3600;

  // The round time (CCSGameRules::m_iRoundTime, seconds) to write now, or nothing when it is right.
  // elapsed: seconds since the round started; roundTime: what the game has now.
  std::optional<int> Next(bool warmup, long long startAtMs, long long nowMs, double elapsed, int roundTime) {
    if (!warmup) {  // going live restarts the round, with its own time
      showing_ = false;
      return std::nullopt;
    }
    if (!std::isfinite(elapsed) || elapsed < 0) return std::nullopt;
    const double left = static_cast<double>(startAtMs - nowMs) / 1000.0;
    if (startAtMs <= 0 || left < -kOverdueSeconds) {
      if (!showing_) return std::nullopt;
      showing_ = false;
      return kWarmupRoundSeconds;
    }
    if (left <= 0) return std::nullopt;  // at 0:00, about to start
    const double want = elapsed + left;
    // Whole seconds: only when it is off by more than one, not back and forth on every tick.
    if (std::fabs(want - roundTime) <= 1.0) return std::nullopt;
    showing_ = true;
    return static_cast<int>(std::lround(want));
  }

 private:
  bool showing_ = false;  // the clock shows the start
};

}  // namespace readyup
