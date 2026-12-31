#pragma once
// A player's own weapons are always sent to them.
//
// CS2 decides per tick which entities each player is sent. A holstered weapon could drop out for one
// tick and be back the next; the player's game then got a delta against a tick where it still had the
// weapon, no longer found it and quit ("OnPreserveEntity: missing client entity N", 2026-12-31, read
// from the client's own snapshot history). After the engine's check, this puts the weapons in the
// player's m_hMyWeapons back in. Nobody else's weapons are touched, so nothing is revealed.
//
// Patches ISource2GameEntities::CheckTransmit, verified like the other slots (engine-surface
// vtable_indices). Unverified: not patched, CS2 behaves as without Ready Up.

#include <string>

namespace readyup {

void InstallTransmitGuard();  // resolves Source2GameEntities001; safe to call again
std::string TransmitGuardStatus();  // one line for `ru selftest`

}  // namespace readyup
