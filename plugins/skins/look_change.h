#pragma once
// A changed look on a player who is alive, one step at a time (apply.cpp ProcessPlayer), engine-free:
// ctest `skins_look_change`.
//
// Weapons are swapped (killed, given again some ticks later, then painted twice more), gloves and
// the agent rebuild the pawn's model. Both at once, on top of a death, preceded a client crash
// (OnPreserveEntity: missing client entity, 2026-12-31: three equips within a second in warmup). So:
// the weapons first, the gloves once that swap has settled, nothing during a round restart, and a
// death drops what is left (the next life brings the new look anyway).

namespace skins {

// After the give: the two repaints of a swapped knife (16 and 48 ticks later) and a little more.
constexpr long long kSwapSettleTicks = 72;

enum class LookStep { None, ChangedWeapons, AllWeapons, Gloves };

struct LookNow {
  long long tick = 0;
  bool alive = false;
  bool restart = false;        // a round restart is pending, or just happened
  bool swapInFlight = false;   // weapons killed, not given yet
  bool cosmeticsPasses = false;  // the spawn's glove / agent passes have started and are not done
};

class LookChange {
 public:
  void WantChangedWeapons() { if (weapons_ == LookStep::None) weapons_ = LookStep::ChangedWeapons; }
  void WantAllWeapons() { weapons_ = LookStep::AllWeapons; }
  void WantGloves() { gloves_ = true; }
  // The weapons of a swap were given at this tick.
  void Given(long long tick) { settledAt_ = tick + kSwapSettleTicks; }
  void Reset() { *this = LookChange{}; }

  // A weapon swap is on its way or not settled: gloves and the agent wait.
  bool Swapping(const LookNow& now) const { return now.swapInFlight || now.tick < settledAt_; }
  bool Pending() const { return weapons_ != LookStep::None || gloves_; }

  // The step to do now; it counts as done.
  LookStep Next(const LookNow& now) {
    if (!now.alive) {
      Reset();
      return LookStep::None;
    }
    if (!Pending() || now.restart || now.cosmeticsPasses || Swapping(now)) return LookStep::None;
    if (weapons_ != LookStep::None) {
      const LookStep step = weapons_;
      weapons_ = LookStep::None;
      return step;
    }
    gloves_ = false;
    return LookStep::Gloves;
  }

 private:
  LookStep weapons_ = LookStep::None;
  bool gloves_ = false;
  long long settledAt_ = 0;
};

// Weapons taken for a swap are only given back to the same living player on the same pawn. Killed in
// between: nothing, a new life brings new weapons.
inline bool GiveStillWanted(bool alive, unsigned takenFromPawn, unsigned pawnNow) {
  return alive && takenFromPawn == pawnNow;
}

}  // namespace skins
