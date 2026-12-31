#pragma once
// The round clock in match warmup counts down to the auto-start (fleet rules.auto_start.at_ms: the
// platform starts the match then, ready or not). Without one it stays CS2's own long warmup round.
// Pure, ctest `match_warmup_clock`; match_status.cpp reads and writes the game rules.

#include <cmath>
#include <optional>

namespace readyup {

// The round that is about to be replaced by the go-live restart, with the clock at (or near) 0:00: CS2
// would give it to the CTs on time first. The round time (seconds) that keeps it open for
// `keepSeconds` more, or nothing when it has that long already.
inline std::optional<int> RoundTimeUntilRestart(double elapsed, int roundTime, int keepSeconds) {
  if (!std::isfinite(elapsed) || elapsed < 0 || roundTime - elapsed >= keepSeconds) return std::nullopt;
  return static_cast<int>(std::ceil(elapsed)) + keepSeconds;
}

// The notice before the auto-start ("Going live in 30s"): milliseconds left, or -1 for none.
// waitsForTeam: a team is short and its timer runs, so the platform will not start the match yet.
inline long long AutoStartNoticeMs(long long startAtMs, long long nowMs, bool waitsForTeam) {
  constexpr long long kNoticeMs = 30'000;
  constexpr long long kLateMs = 2'000;  // the start is on its way: the notice stays until it is here
  if (startAtMs <= 0 || waitsForTeam) return -1;
  const long long left = startAtMs - nowMs;
  if (left > kNoticeMs || left < -kLateMs) return -1;
  return left > 0 ? left : 1;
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
