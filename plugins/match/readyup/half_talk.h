#pragma once

// The HUD's "All chat on / off" note at halftime. CS2 opens voice to both teams at halftime when
// sv_auto_full_alltalk_during_warmup_half_end is on (phase_cvars.h kLive) and closes it when the
// next half begins. This only tells the players; it opens nothing itself.

namespace readyup {

// CCSGameRules.m_gamePhase while the halftime scoreboard is up.
inline constexpr int kGamePhaseHalftime = 4;
// And from the last round of a match until the next map.
inline constexpr int kGamePhaseMatchEnded = 5;
// How long "All chat off" stays once the next half begins.
inline constexpr double kTalkClosedSeconds = 5.0;

class HalfTalk {
 public:
  enum class Say { Nothing, Open, Closed };

  // live: a match map is being played. halftime: CS2's own halftime. opens: CS2 opens voice then.
  Say Tick(bool live, bool halftime, bool opens, double now) {
    if (!live) {  // ended, reset or unloaded: nothing closed, so nothing to say
      open_ = false;
      closedUntil_ = 0;
      return Say::Nothing;
    }
    if (halftime) {
      closedUntil_ = 0;
      open_ = opens;
      return open_ ? Say::Open : Say::Nothing;
    }
    if (open_) {
      open_ = false;
      closedUntil_ = now + kTalkClosedSeconds;
    }
    return now < closedUntil_ ? Say::Closed : Say::Nothing;
  }

 private:
  bool open_ = false;
  double closedUntil_ = 0;
};

}  // namespace readyup
