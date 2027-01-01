#pragma once
// The round clock in match warmup counts down to the auto-start (fleet rules.auto_start.at_ms: the
// platform starts the match then, ready or not). Without one it stays CS2's own long warmup round.
// Pure, ctest `match_warmup_clock`; match_status.cpp reads and writes the game rules.

#include <cmath>
#include <optional>
#include <string>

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

// Somebody starts the match by hand, or the platform does: milliseconds the players get to see it
// coming. 0 when the auto-start's own notice has just run out; never later than that auto-start.
inline long long StartNoticeMs(long long autoStartAtMs, long long nowMs) {
  constexpr long long kMs = 5'000;
  constexpr long long kLateMs = 5'000;  // the platform's start can arrive a moment after 0:00
  if (autoStartAtMs <= 0) return kMs;
  const long long left = autoStartAtMs - nowMs;
  if (left < -kLateMs || left > kMs) return kMs;
  return left > 0 ? left : 0;
}

// The seconds in a countdown title with their unit ("Going live in 5s" -> "5s", "Live in 5 s" -> "5 s",
// "5 秒后开始" -> "5 秒"): the part the HUD colours and flashes. Empty when `seconds` is not in it.
inline std::string SecondsPart(const std::string& title, const std::string& seconds) {
  const size_t at = seconds.empty() ? std::string::npos : title.find(seconds);
  if (at == std::string::npos) return {};
  const size_t digits = at + seconds.size();
  const size_t unit = digits < title.size() && title[digits] == ' ' ? digits + 1 : digits;
  static const std::string kCjk = "\xE7\xA7\x92";  // 秒: no space after it
  if (title.compare(unit, kCjk.size(), kCjk) == 0) return title.substr(at, unit + kCjk.size() - at);
  const size_t end = title.find(' ', unit);
  return title.substr(at, end == std::string::npos ? std::string::npos : end - at);
}

// Everyone is ready: the match starts a few seconds later, and not if somebody takes it back.
// Times are milliseconds on one steady clock.
class ReadyCountdown {
 public:
  static constexpr long long kMs = 5'000;

  // Call while everyone is ready. autoStartMs: milliseconds to the platform's own start (<= 0: none):
  // it is never later than that. True once the time is up, until Cancel().
  bool Step(long long nowMs, long long autoStartMs) {
    if (!active_) {
      active_ = true;
      endMs_ = nowMs + (autoStartMs > 0 && autoStartMs < kMs ? autoStartMs : kMs);
    }
    return nowMs >= endMs_;
  }
  // True when a countdown was running.
  bool Cancel() {
    const bool was = active_;
    active_ = false;
    return was;
  }
  bool Active() const { return active_; }
  // -1 when none is running; 1 or more while it is (the card never reads 0s).
  long long MsLeft(long long nowMs) const { return !active_ ? -1 : endMs_ > nowMs ? endMs_ - nowMs : 1; }

 private:
  bool active_ = false;
  long long endMs_ = 0;
};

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
