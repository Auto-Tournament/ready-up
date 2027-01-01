#include "sound_msg.h"

#include <cstring>

namespace hud {
namespace {

// An empty copy-on-write std::string (length, capacity, refcount, then the characters), for the
// packed_params field: never sent, but a valid string if the engine looks at it.
struct EmptyCow {
  uint64_t length = 0, capacity = 0;
  int32_t refcount = -1, pad = 0;
  char chars[8] = {};
};
EmptyCow g_empty;
const char* g_emptyObject = g_empty.chars;

template <typename T>
void Put(uint8_t* p, size_t at, const T& v) {
  std::memcpy(p + at, &v, sizeof(v));
}

uint8_t* Header(uint8_t* bytes, size_t size, const void* netVtable) {
  std::memset(bytes, 0, size);
  const uintptr_t vt = reinterpret_cast<uintptr_t>(netVtable);
  Put(bytes, 0, vt);
  Put(bytes + kSosProtoAt, 0, vt + kSosProtoVtableAt);
  return bytes + kSosProtoAt;
}

}  // namespace

uint32_t SoundEventHash(const char* name) {
  constexpr uint32_t kM = 0x5bd1e995u;
  size_t len = std::strlen(name);
  uint32_t h = 0x53524332u ^ static_cast<uint32_t>(len);
  auto at = [&name](size_t i) {
    const unsigned char c = static_cast<unsigned char>(name[i]);
    return static_cast<uint32_t>(c >= 'A' && c <= 'Z' ? c + 32 : c);
  };
  for (; len >= 4; len -= 4, name += 4) {
    uint32_t k = at(0) | at(1) << 8 | at(2) << 16 | at(3) << 24;
    k *= kM;
    k ^= k >> 24;
    k *= kM;
    h = (h * kM) ^ k;
  }
  if (len == 3) h ^= at(2) << 16;
  if (len >= 2) h ^= at(1) << 8;
  if (len >= 1) h = (h ^ at(0)) * kM;
  h ^= h >> 13;
  h *= kM;
  return h ^ (h >> 15);
}

bool BuildSosStart(SosStartMessage& m, const void* netVtable, int32_t guid, uint32_t hash) {
  if (!netVtable || !guid) return false;
  uint8_t* p = Header(m.bytes, sizeof(m.bytes), netVtable);
  Put(p, kSosHasBits, uint32_t{2u | 4u});  // soundevent_guid, soundevent_hash
  Put(p, kStartParams, reinterpret_cast<uintptr_t>(&g_emptyObject));
  Put(p, kStartGuid, guid);
  Put(p, kStartHash, hash);
  Put(p, kStartSource, int32_t{-1});  // the field's default: no entity, so it plays in the player's ears
  return true;
}

bool BuildSosStop(SosStopMessage& m, const void* netVtable, int32_t guid) {
  if (!netVtable || !guid) return false;
  uint8_t* p = Header(m.bytes, sizeof(m.bytes), netVtable);
  Put(p, kSosHasBits, uint32_t{1u});
  Put(p, kStopGuid, guid);
  return true;
}

}  // namespace hud
