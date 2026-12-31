// Diagnostic build only (branch dev/entity-log): writes every entity that appears, goes or changes
// owner, and every call Ready Up makes on one, to readyup/entity-log.txt with the server tick. For
// client crashes of the kind "CopyExistingEntity: missing client entity N": the log names N.
#pragma once

#include <cstdint>

namespace readyup::entity_log {

// Compares the entity list with the last call and writes the differences. `phase`: "engine" right
// after the engine's own frame, "readyup" after the plugins ran. Server GameFrame thread only.
void Scan(const char* phase);

// One call Ready Up makes on `entity` ("subclass", "mark", ...), with an optional value.
void Call(const char* what, void* entity, const char* value = nullptr);

// What CS2 chose to send one player this tick, before transmit_guard: entities that blinked (gone for up
// to half a second, then back) and every change on the player's own weapons.
void Sent(int slot, const uint32_t* sent, const uint32_t* listed, const uint32_t* weapons, int count);

}  // namespace readyup::entity_log
