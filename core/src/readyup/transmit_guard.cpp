#include "readyup/transmit_guard.h"

#include "readyup/engine_surface.h"
#include "readyup/entity.h"
#include "readyup/entity_log.h"
#include "readyup/logging.h"
#include "readyup/real_server.h"
#include "readyup/schema.h"
#include "readyup/transmit_bits.h"

#include <sys/mman.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>

namespace readyup {
namespace {

constexpr const char* kSlotName = "ISource2GameEntities::CheckTransmit";
constexpr int kMaxPlayers = 64;
constexpr int kMaxWeapons = 64;  // m_hMyWeapons is far smaller; a sanity bound

// CCheckTransmitInfo, as far as CheckTransmit itself reads it: three bit vectors, and the player's slot
// at +0x240 (the slot's anchor in engine-surface.json pins that offset).
struct Info {
  uint32_t* sent;
  uint32_t* held;
  uint32_t* outOfView;
};
constexpr size_t kInfoSlot = 0x240;

// CheckTransmit(infos, count, all sent, all out of view, networkables, entity indices, entities)
using CheckTransmitFn = void (*)(void*, Info**, int, uint32_t*, uint32_t*, const void* const*, const uint16_t*, int);
CheckTransmitFn g_orig = nullptr;
std::string g_status = "not installed";
unsigned long long g_kept = 0;

template <class T>
T Read(const void* base, int off) {
  T v{};
  std::memcpy(&v, static_cast<const unsigned char*>(base) + off, sizeof v);
  return v;
}

struct Offsets {
  int pawn = -1, services = -1, weapons = -1;
  bool ok = false;
};

const Offsets& Off() {
  static Offsets o;
  static bool tried = false;
  if (tried || SchemaStatus(nullptr) != 1) return o;
  tried = true;
  const auto pawn = SchemaFindOffset("server", "CCSPlayerController", "m_hPlayerPawn");
  const auto services = SchemaFindOffset("server", "CBasePlayerPawn", "m_pWeaponServices");
  const auto weapons = SchemaFindOffset("server", "CPlayer_WeaponServices", "m_hMyWeapons");
  if (pawn && services && weapons) o = {*pawn, *services, *weapons, true};
  return o;
}

void KeepOwnWeapons(Info* info, const uint32_t* listed, uint32_t* all) {
  const int slot = Read<int>(info, static_cast<int>(kInfoSlot));
  if (slot < 0 || slot >= kMaxPlayers || !info->sent) return;
  const Offsets& o = Off();
  void* controller = entity::EntityByIndex(slot + 1);
  if (!o.ok || !controller) return;
  void* pawn = entity::EntityFromHandle(Read<uint32_t>(controller, o.pawn));
  void* services = pawn ? Read<void*>(pawn, o.services) : nullptr;
  if (!services) return;
  const int n = Read<int>(services, o.weapons);  // CNetworkUtlVector<CHandle>: count, then the elements
  const auto* handles = Read<const uint32_t*>(services, o.weapons + 8);
  if (!handles || n <= 0 || n > kMaxWeapons) return;
  entity_log::Sent(slot, info->sent, listed, handles, n);
  for (int i = 0; i < n; ++i) {
    if (!entity::EntityFromHandle(handles[i])) continue;
    if (transmit::Send(static_cast<int>(handles[i] & 0x7FFF), listed, info->sent, info->held, info->outOfView, all)) {
      ++g_kept;
    }
  }
}

void Hook_CheckTransmit(void* self, Info** infos, int count, uint32_t* all, uint32_t* allOutOfView,
                        const void* const* networkables, const uint16_t* indices, int entities) {
  g_orig(self, infos, count, all, allOutOfView, networkables, indices, entities);
  if (!infos || count <= 0 || !indices || entities <= 0 || !entity::EntitySystemReady()) return;
  static uint32_t listed[transmit::kMaxEntities / 32];
  std::memset(listed, 0, sizeof listed);
  for (int i = 0; i < entities; ++i) {
    if (indices[i] < transmit::kMaxEntities) transmit::Set(listed, indices[i]);
  }
  for (int i = 0; i < count; ++i) {
    if (infos[i]) KeepOwnWeapons(infos[i], listed, all);
  }
}

bool PatchSlot(void** slot, void* fn) {
  const uintptr_t size = static_cast<uintptr_t>(getpagesize());
  void* page = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(slot) & ~(size - 1));
  if (mprotect(page, size, PROT_READ | PROT_WRITE) != 0) return false;
  *slot = fn;
  mprotect(page, size, PROT_READ);
  return true;
}

}  // namespace

void InstallTransmitGuard() {
  if (g_orig) return;
  int rc = 0;
  void* iface = RealCreateInterface("Source2GameEntities001", &rc);
  int index = -1;
  std::string why = "no Source2GameEntities001";
  if (!iface || !VerifyEngineVtableSlot(kSlotName, iface, &index, &why)) {
    g_status = "off: " + why;
    Print("transmit: CheckTransmit hook NOT installed (%s)\n", why.c_str());
    return;
  }
  void** slot = &(*reinterpret_cast<void***>(iface))[index];
  void* old = *slot;
  g_orig = reinterpret_cast<CheckTransmitFn>(old);  // before the slot points at the hook
  if (!PatchSlot(slot, reinterpret_cast<void*>(&Hook_CheckTransmit))) {
    g_orig = nullptr;
    g_status = "off: the vtable slot could not be written";
    PrintLine("transmit: CheckTransmit hook NOT installed (mprotect failed)");
    return;
  }
  MarkEngineVtablePatched(kSlotName, old);
  g_status = "on";
  Print("transmit: hooked CheckTransmit vtbl[%d] (verified): a player's own weapons are always sent to them\n", index);
}

std::string TransmitGuardStatus() {
  return g_status == "on" ? "on, kept a weapon " + std::to_string(g_kept) + " time(s)" : g_status;
}

}  // namespace readyup
