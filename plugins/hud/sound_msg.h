// The two CS2 net messages that start and stop one sound for a player, built as raw memory (no
// protobuf in Ready Up), like plugins/playersettings/cvar_msg.h. Engine-free: ctest `hud_sound_msg`.
//
// A panel's CSS can start a sound but never stop it. GE_SosStartSoundEvent (208) carries a guid the
// server picks, and GE_SosStopSoundEvent (209) with the same guid stops that sound. Both are
// CNetMessagePB<id, ...>: a 0x30 byte header, then the protobuf message. The offsets are pinned by
// anchors in gamedata/engine-surface.hud.json on the engine's own ByteSizeLong code.
#pragma once

#include <cstddef>
#include <cstdint>

namespace hud {

constexpr size_t kSosProtoAt = 0x30;        // the protobuf message inside the CNetMessagePB
constexpr size_t kSosProtoVtableAt = 0x48;  // its vptr: the CNetMessagePB vtable + 0x48
constexpr size_t kSosHasBits = 0x10;
constexpr size_t kStartParams = 0x18, kStartGuid = 0x20, kStartHash = 0x24, kStartSource = 0x30;  // bits 1, 2, 4, 0x20
constexpr size_t kStopGuid = 0x18;                                                                 // bit 1

struct SosStartMessage {
  alignas(16) uint8_t bytes[0x68] = {};
};
struct SosStopMessage {
  alignas(16) uint8_t bytes[0x50] = {};
};

// The id of a sound event: MurmurHash2 of its lower-case name with the seed CS2 uses for them.
uint32_t SoundEventHash(const char* name);

// netVtable: the class's primary vtable. False without one, or for guid 0.
bool BuildSosStart(SosStartMessage& m, const void* netVtable, int32_t guid, uint32_t hash);
bool BuildSosStop(SosStopMessage& m, const void* netVtable, int32_t guid);

}  // namespace hud
