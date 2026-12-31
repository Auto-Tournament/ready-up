#pragma once
// The "which entities are sent" bits of ISource2GameEntities::CheckTransmit, engine-free
// (ctest `transmit_bits`). Used by transmit_guard.cpp.

#include <cstdint>

namespace readyup::transmit {

constexpr int kMaxEntities = 16384;  // CBitVec<16384>
constexpr int kWords = kMaxEntities / 32;

inline bool Has(const uint32_t* bits, int index) {
  return index >= 0 && index < kMaxEntities && (bits[index >> 5] >> (index & 31) & 1u) != 0;
}
inline void Set(uint32_t* bits, int index) {
  if (index >= 0 && index < kMaxEntities) bits[index >> 5] |= 1u << (index & 31);
}

// Takes every entity out of `sent` that is not in `listed`; returns how many.
inline int KeepListed(uint32_t* sent, const uint32_t* listed) {
  int dropped = 0;
  for (int w = 0; w < kWords; ++w) {
    const uint32_t extra = sent[w] & ~listed[w];
    if (!extra) continue;
    dropped += __builtin_popcount(extra);
    sent[w] &= listed[w];
  }
  return dropped;
}

}  // namespace readyup::transmit
