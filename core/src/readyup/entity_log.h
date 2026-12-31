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

// Marks CS2 set for a player on entities that are not in the snapshot (transmit_guard takes them out).
void Stale(int slot, const uint32_t* sent, const uint32_t* listed);

}  // namespace readyup::entity_log
