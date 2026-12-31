// ctest `match_warmup_clock`: the warmup clock shows the auto-start (readyup/warmup_clock.h).
#include "readyup/warmup_clock.h"

#include <cstdio>

using readyup::WarmupClock;

static int g_failed = 0;
#define CHECK(x) \
  do { if (!(x)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); ++g_failed; } } while (0)

int main() {
  constexpr long long kNow = 1'800'000'000'000;
  {  // No auto-start: the clock is left alone.
    WarmupClock c;
    CHECK(!c.Next(true, 0, kNow, 30, 3600));
  }
  {  // Five minutes left, 40 s into the round: the round lasts 340 s.
    WarmupClock c;
    const auto t = c.Next(true, kNow + 300'000, kNow, 40, 3600);
    CHECK(t && *t == 340);
    CHECK(!c.Next(true, kNow + 300'000, kNow + 10'000, 50, 340));  // ten seconds on: still right
    const auto r = c.Next(true, kNow + 300'000, kNow + 60'000, 0, 3600);  // the round restarted
    CHECK(r && *r == 240);
    const auto m = c.Next(true, kNow + 600'000, kNow + 60'000, 0, 240);  // the time starts over
    CHECK(m && *m == 540);
    const auto off = c.Next(true, 0, kNow + 61'000, 1, 540);  // held, or turned off
    CHECK(off && *off == 3600);
    CHECK(!c.Next(true, 0, kNow + 62'000, 2, 3600));
  }
  {  // At the start, and past it while the platform waits.
    WarmupClock c;
    CHECK(c.Next(true, kNow + 10'000, kNow, 100, 3600) == 110);
    CHECK(!c.Next(true, kNow + 10'000, kNow + 12'000, 112, 110));
    CHECK(c.Next(true, kNow + 10'000, kNow + 26'000, 126, 110) == 3600);
    CHECK(!c.Next(true, kNow + 10'000, kNow + 27'000, 127, 3600));
  }
  {  // The first round after a map load had a normal round's time: back to the warmup's all the same.
    WarmupClock c;
    CHECK(c.Next(true, kNow + 30'000, kNow, 3, 115) == 33);
    CHECK(c.Next(true, kNow + 30'000, kNow + 46'000, 49, 33) == 3600);
  }
  {  // Live: never touched, and nothing put back later.
    WarmupClock c;
    CHECK(c.Next(true, kNow + 10'000, kNow, 100, 3600) == 110);
    CHECK(!c.Next(false, kNow + 10'000, kNow + 5'000, 1, 115));
    CHECK(!c.Next(true, 0, kNow + 6'000, 2, 115));
  }
  {  // Going live at 0:00: the old round cannot end; the new one can.
    using readyup::HoldRoundEndAfterWarmup;
    CHECK(HoldRoundEndAfterWarmup(100.1, 100, 40));
    CHECK(HoldRoundEndAfterWarmup(101.4, 100, 40));
    CHECK(!HoldRoundEndAfterWarmup(101.5, 100, 101.45));  // the restart's round started
    CHECK(!HoldRoundEndAfterWarmup(103.0, 100, 40));      // no restart came
    CHECK(!HoldRoundEndAfterWarmup(5, 0, 0));             // no warmup before it
  }
  {  // Game time not known.
    WarmupClock c;
    CHECK(!c.Next(true, kNow + 10'000, kNow, NAN, 3600));
  }
  if (!g_failed) std::printf("ok\n");
  return g_failed ? 1 : 0;
}
