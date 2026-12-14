// Client frame history: CS2 keeps 128 ticks (2 s) of snapshots per player (sv_maxclientframes, a
// development-only cvar that the console cannot see or set). A client that goes 2 s without acking
// (a hitch while it loads a model, alt-tab) gets "can't find client frame for world snapshot" and a
// full update, and CS2's client often dies applying it ("CopyExistingEntity: missing client entity
// N"): 8 of 8 times on server 2, 2026-10 to 2026-12-03. A longer history lets the server keep sending
// deltas until the client catches up.
//
// The cvar's data (tier0's ConVarData) is found by its name copy, checked field by field against
// the layout below, unhidden for one console command (`sv_maxclientframes <n>`, the engine's own
// setter), read back with cvar_query and hidden again. Any check that fails leaves CS2 alone.
#ifndef READYUP_ESSENTIALS_CLIENT_FRAMES_H
#define READYUP_ESSENTIALS_CLIENT_FRAMES_H

#include <cstddef>
#include <cstdint>
#include <string>

#include "readyup/plugin_api.h"

namespace essentials::client_frames {

// ConVarData as CS2 lays it out (seen on 2026-12-03, build 10955): name, default value pointer,
// type (int16, 3 = int32), flags (uint64), current value (int32).
constexpr size_t kOffName = 0x00;
constexpr size_t kOffDefault = 0x08;
constexpr size_t kOffType = 0x28;
constexpr size_t kOffFlags = 0x30;
constexpr size_t kOffValue = 0x58;
constexpr size_t kBlockSize = 0x60;
constexpr int16_t kTypeInt32 = 3;
constexpr uint64_t kFlagDevOnly = 1ull << 1;  // FCVAR_DEVELOPMENTONLY
constexpr uint64_t kFlagHidden = 1ull << 4;   // FCVAR_HIDDEN

// Does `block` (kBlockSize bytes read at the candidate address) look like an int32 cvar's data whose
// name copy is at `nameAddr`, with `defaultValue` read through its default pointer? `why` says what
// did not match.
bool LooksLikeInt32Cvar(const uint8_t* block, uint64_t nameAddr, int32_t defaultValue, std::string* why);

// The history in ticks wanted from essentials.client_frames in config.json (0 = leave CS2's), clamped
// to 64..2048. Empty / unparsable = the default, 512 (8 s at 64 tick).
int WantedFrames(const std::string& configValue);

void Start(const ru_api* api);  // at load: start the search (a worker thread, reads only)
void Tick();                    // game thread: apply once the search is done
void Stop();                    // at unload: join the worker
std::string Status();           // one line for `ru selftest`

}  // namespace essentials::client_frames

#endif
