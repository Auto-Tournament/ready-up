#pragma once
// The per-player "which entities are sent" bits of ISource2GameEntities::CheckTransmit, engine-free
// (ctest `transmit_bits`). Used by transmit_guard.cpp.

#include <cstdint>

namespace readyup::transmit {

constexpr int kMaxEntities = 16384;  // CBitVec<16384>

inline bool Has(const uint32_t* bits, int index) {
  return index >= 0 && index < kMaxEntities && (bits[index >> 5] >> (index & 31) & 1u) != 0;
}
inline void Set(uint32_t* bits, int index) { bits[index >> 5] |= 1u << (index & 31); }
inline void Clear(uint32_t* bits, int index) { bits[index >> 5] &= ~(1u << (index & 31)); }

// Sends `index` to this player after all. `listed`: the entities this check ran for; one that is not
// among them is left alone. `held` (networked, but not sent to this player) and `outOfView` never hold
// an entity that is sent, and `all` is what is sent to anyone. True if it was missing.
inline bool Send(int index, const uint32_t* listed, uint32_t* sent, uint32_t* held, uint32_t* outOfView,
                 uint32_t* all) {
  if (!Has(listed, index) || Has(sent, index)) return false;
  Set(sent, index);
  if (held) Clear(held, index);
  if (outOfView) Clear(outOfView, index);
  if (all) Set(all, index);
  return true;
}

}  // namespace readyup::transmit
