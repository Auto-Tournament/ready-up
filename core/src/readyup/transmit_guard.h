#pragma once
// A player is only sent entities that are in the tick's snapshot.
//
// Plugins run after CS2's frame, right before it builds the updates for the players. A weapon removed
// there (a skin swap: "Kill") is already out of the snapshot's entity list, but still in the player's
// m_hMyWeapons, and CS2 marks it as sent anyway. That update tells the player to delete it, and so
// does the next one built on it, because of the mark. The player's game no longer has it by then and
// drops the entity after it instead: one weapon killed, the next one lost; two killed, two lost. A
// second or so later it quit ("OnPreserveEntity: missing client entity N", 2026-12-31, read from the
// client's own packets and frames). A mark on an entity the last update did not have ends the server
// ("WriteEnterPVS: GetEntServerClass failed").
//
// Patches ISource2GameEntities::CheckTransmit, verified like the other slots (engine-surface
// vtable_indices), and takes those marks out after CS2's own check. Unverified: not patched, CS2
// behaves as without Ready Up.

#include <string>

namespace readyup {

void InstallTransmitGuard();        // resolves Source2GameEntities001; safe to call again
std::string TransmitGuardStatus();  // one line for `ru selftest`

}  // namespace readyup
