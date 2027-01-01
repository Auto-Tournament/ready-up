// The halftime "All chat" note (readyup/half_talk.h).
#include "readyup/half_talk.h"

#include <cstdio>

using readyup::HalfTalk;
using Say = readyup::HalfTalk::Say;

static int g_failed = 0;
#define CHECK(x) \
  do { \
    if (!(x)) { \
      std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); \
      ++g_failed; \
    } \
  } while (0)

int main() {
  {  // open for all of halftime, then closed for five seconds
    HalfTalk t;
    CHECK(t.Tick(true, false, true, 10) == Say::Nothing);
    CHECK(t.Tick(true, true, true, 20) == Say::Open);
    CHECK(t.Tick(true, true, true, 34) == Say::Open);
    CHECK(t.Tick(true, false, true, 35) == Say::Closed);
    CHECK(t.Tick(true, false, true, 39.9) == Say::Closed);
    CHECK(t.Tick(true, false, true, 40) == Say::Nothing);
    CHECK(t.Tick(true, true, true, 90) == Say::Open);  // overtime has its own halftime
  }
  {  // CS2 keeps voice team only (the cvar is off): never a word
    HalfTalk t;
    CHECK(t.Tick(true, true, false, 20) == Say::Nothing);
    CHECK(t.Tick(true, false, false, 35) == Say::Nothing);
  }
  {  // the match ends during halftime: no "off" in the next one
    HalfTalk t;
    CHECK(t.Tick(true, true, true, 20) == Say::Open);
    CHECK(t.Tick(false, false, true, 21) == Say::Nothing);
    CHECK(t.Tick(true, false, true, 22) == Say::Nothing);
  }
  if (!g_failed) std::printf("half_talk: ok\n");
  return g_failed ? 1 : 0;
}
