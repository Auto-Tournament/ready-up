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
  {  // Going live at 0:00: the old round stays open until the restart.
    using readyup::RoundTimeUntilRestart;
    CHECK(RoundTimeUntilRestart(110.2, 110, 4) == 115);
    CHECK(RoundTimeUntilRestart(108.0, 110, 4) == 112);   // two seconds left: not enough
    CHECK(!RoundTimeUntilRestart(100.0, 110, 4));         // ten are
    CHECK(!RoundTimeUntilRestart(40.0, 3600, 4));
    CHECK(!RoundTimeUntilRestart(NAN, 110, 4));
  }
  {  // The notice: the last 30 seconds, and until the start arrives.
    using readyup::AutoStartNoticeMs;
    CHECK(AutoStartNoticeMs(0, kNow, false) == -1);
    CHECK(AutoStartNoticeMs(kNow + 30'001, kNow, false) == -1);
    CHECK(AutoStartNoticeMs(kNow + 30'000, kNow, false) == 30'000);
    CHECK(AutoStartNoticeMs(kNow, kNow, false) == 1);
    CHECK(AutoStartNoticeMs(kNow - 2'001, kNow, false) == -1);
    CHECK(AutoStartNoticeMs(kNow + 10'000, kNow, true) == -1);  // a team is short: it waits
  }
  {  // The seconds of a countdown title, with their unit.
    using readyup::SecondsPart;
    CHECK(SecondsPart("Going live in 5s", "5") == "5s");
    CHECK(SecondsPart("Live in 30 s", "30") == "30 s");
    CHECK(SecondsPart("5 sn sonra", "5") == "5 sn");
    CHECK(SecondsPart("5 \xE7\xA7\x92\xE5\x90\x8E", "5") == "5 \xE7\xA7\x92");
    CHECK(SecondsPart("5", "5") == "5");
    CHECK(SecondsPart("Live", "5").empty() && SecondsPart("Live", "").empty());
  }
  {  // Everyone is ready: 5 seconds, stopped by an un-ready, started over by the next ready.
    readyup::ReadyCountdown c;
    CHECK(c.MsLeft(1000) == -1 && !c.Active() && !c.Cancel());
    CHECK(!c.Step(1000, 0) && c.Active() && c.MsLeft(1000) == 5000);
    CHECK(!c.Step(5999, 0) && c.MsLeft(5999) == 1);
    CHECK(c.Cancel() && c.MsLeft(5999) == -1);
    CHECK(!c.Step(8000, 0) && c.MsLeft(9000) == 4000);
    CHECK(c.Step(13'000, 0) && c.Step(13'100, 0) && c.MsLeft(13'100) == 1);  // until the start took
  }
  {  // The auto-start is closer than that: both at the same moment.
    readyup::ReadyCountdown c;
    CHECK(!c.Step(1000, 2000) && c.MsLeft(1000) == 2000 && c.Step(3000, 0));
    c.Cancel();
    CHECK(!c.Step(1000, 60'000) && c.MsLeft(1000) == 5000);
    c.Cancel();
    CHECK(!c.Step(1000, -300) && c.MsLeft(1000) == 5000);
  }
  {  // Started by hand: five seconds, unless the auto-start has just counted down.
    using readyup::StartNoticeMs;
    CHECK(StartNoticeMs(0, kNow) == 5000);
    CHECK(StartNoticeMs(kNow + 60'000, kNow) == 5000);
    CHECK(StartNoticeMs(kNow + 3'000, kNow) == 3000);
    CHECK(StartNoticeMs(kNow, kNow) == 0 && StartNoticeMs(kNow - 5'000, kNow) == 0);
    CHECK(StartNoticeMs(kNow - 5'001, kNow) == 5000);  // a short team's timer decided: no notice yet
    readyup::ReadyCountdown c;
    CHECK(!c.Step(1000, 5000) && !c.Step(5999, 0) && c.Step(6000, 0));
  }
  {  // Game time not known.
    WarmupClock c;
    CHECK(!c.Next(true, kNow + 10'000, kNow, NAN, 3600));
  }
  if (!g_failed) std::printf("ok\n");
  return g_failed ? 1 : 0;
}
