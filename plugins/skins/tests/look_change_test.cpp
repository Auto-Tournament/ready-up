// Offline tests for plugins/skins/look_change.h: a changed look on a living player goes one step at
// a time, and a death drops the rest. ctest `skins_look_change`.
#include "look_change.h"

#include <cstdio>

using namespace skins;

static int g_failures = 0;

#define CHECK(cond)                                                                 \
  do {                                                                              \
    if (!(cond)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
      ++g_failures;                                                                 \
    }                                                                               \
  } while (0)

static LookNow At(long long tick) {
  LookNow n;
  n.tick = tick;
  n.alive = true;
  return n;
}

int main() {
  {  // a knife and gloves: the knife, then the gloves once the swap has settled
    LookChange c;
    c.WantChangedWeapons();
    c.WantGloves();
    CHECK(c.Next(At(100)) == LookStep::ChangedWeapons);
    LookNow n = At(101);
    n.swapInFlight = true;
    CHECK(c.Next(n) == LookStep::None);
    c.Given(115);
    CHECK(c.Swapping(At(116)));
    CHECK(c.Next(At(115 + kSwapSettleTicks - 1)) == LookStep::None);
    CHECK(c.Next(At(115 + kSwapSettleTicks)) == LookStep::Gloves);
    CHECK(c.Next(At(500)) == LookStep::None);
    CHECK(!c.Pending());
  }
  {  // a second change waits for the first swap
    LookChange c;
    c.Given(100);
    c.WantChangedWeapons();
    CHECK(c.Next(At(120)) == LookStep::None);
    CHECK(c.Next(At(100 + kSwapSettleTicks)) == LookStep::ChangedWeapons);
  }
  {  // only gloves changed: at once
    LookChange c;
    c.WantGloves();
    CHECK(c.Next(At(10)) == LookStep::Gloves);
  }
  {  // killed before the gloves: nothing is left for the next life
    LookChange c;
    c.WantChangedWeapons();
    c.WantGloves();
    CHECK(c.Next(At(100)) == LookStep::ChangedWeapons);
    LookNow dead = At(105);
    dead.alive = false;
    CHECK(c.Next(dead) == LookStep::None);
    CHECK(!c.Pending());
    CHECK(c.Next(At(1000)) == LookStep::None);
  }
  {  // a round restart and the spawn's own glove passes come first
    LookChange c;
    c.WantAllWeapons();
    c.WantChangedWeapons();  // does not narrow it
    LookNow n = At(100);
    n.restart = true;
    CHECK(c.Next(n) == LookStep::None);
    n.restart = false;
    n.cosmeticsPasses = true;
    CHECK(c.Next(n) == LookStep::None);
    CHECK(c.Next(At(140)) == LookStep::AllWeapons);
  }
  CHECK(GiveStillWanted(true, 7, 7));
  CHECK(!GiveStillWanted(false, 7, 7));  // died after the kill
  CHECK(!GiveStillWanted(true, 7, 8));   // died and came back

  if (g_failures == 0) std::printf("skins_look_change: ok\n");
  return g_failures == 0 ? 0 : 1;
}
