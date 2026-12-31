#pragma once
// The round clock in match warmup counts down to the auto-start (fleet rules.auto_start.at_ms: the
// platform starts the match then, ready or not). Without one it stays CS2's own long warmup round.
// Pure, ctest `match_warmup_clock`; match_status.cpp reads and writes the game rules.

#include <cmath>
#include <optional>

namespace readyup {

class WarmupClock {
 public:
  // Past the start by this much: the platform waits for something (a short team's own timer), so
  // the clock goes back to the warmup round's instead of standing at 0:00.
  static constexpr double kOverdueSeconds = 15.0;

  // The round time (CCSGameRules::m_iRoundTime, seconds) to write now, or nothing when it is right.
  // elapsed: seconds since the round started; roundTime: what the game has now.
  std::optional<int> Next(bool warmup, long long startAtMs, long long nowMs, double elapsed, int roundTime) {
    if (!warmup) {  // going live restarts the round, with its own time
      original_ = 0;
      return std::nullopt;
    }
    if (!std::isfinite(elapsed) || elapsed < 0) return std::nullopt;
    const double left = static_cast<double>(startAtMs - nowMs) / 1000.0;
    if (startAtMs <= 0 || left < -kOverdueSeconds) {
      if (original_ <= 0) return std::nullopt;
      const int back = original_;
      original_ = 0;
      return back == roundTime ? std::nullopt : std::optional<int>(back);
    }
    if (left <= 0) return std::nullopt;  // at 0:00, about to start
    const double want = elapsed + left;
    // Whole seconds: only when it is off by more than one, not back and forth on every tick.
    if (std::fabs(want - roundTime) <= 1.0) return std::nullopt;
    if (original_ <= 0) original_ = roundTime;
    return static_cast<int>(std::lround(want));
  }

 private:
  int original_ = 0;  // the warmup round's own time while the clock shows the start, else 0
};

}  // namespace readyup
