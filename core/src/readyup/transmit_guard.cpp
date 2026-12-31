#include "readyup/transmit_guard.h"

#include "readyup/engine_surface.h"
#include "readyup/entity_log.h"
#include "readyup/logging.h"
#include "readyup/real_server.h"
#include "readyup/transmit_bits.h"

#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>

namespace readyup {
namespace {

constexpr const char* kSlotName = "ISource2GameEntities::CheckTransmit";

// CCheckTransmitInfo starts with the player's "sent" bits, a CBitVec<16384>*.
struct Info {
  uint32_t* sent;
};

// CheckTransmit(infos, count, sent to anyone, out of view, networkables, entity indices, entities).
// The last two are the snapshot's own entity list.
using CheckTransmitFn = void (*)(void*, Info**, int, uint32_t*, uint32_t*, const void* const*, const uint16_t*, int);
CheckTransmitFn g_orig = nullptr;
std::string g_status = "not installed";
std::atomic<unsigned long long> g_dropped{0};

void Hook_CheckTransmit(void* self, Info** infos, int count, uint32_t* all, uint32_t* outOfView,
                        const void* const* networkables, const uint16_t* indices, int entities) {
  g_orig(self, infos, count, all, outOfView, networkables, indices, entities);
  if (!infos || count <= 0 || !indices || entities <= 0) return;
  uint32_t listed[transmit::kWords] = {};
  for (int i = 0; i < entities; ++i) transmit::Set(listed, indices[i]);
  int dropped = 0;
  for (int i = 0; i < count; ++i) {
    if (infos[i] && infos[i]->sent) entity_log::Stale(*reinterpret_cast<int*>(reinterpret_cast<char*>(infos[i]) + 0x240), infos[i]->sent, listed);
    if (infos[i] && infos[i]->sent) dropped += transmit::KeepListed(infos[i]->sent, listed);
  }
  if (all) transmit::KeepListed(all, listed);
  if (dropped) g_dropped += static_cast<unsigned long long>(dropped);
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
  Print("transmit: hooked CheckTransmit vtbl[%d] (verified): players are only sent what is in the snapshot\n", index);
}

std::string TransmitGuardStatus() {
  return g_status == "on" ? "on, took out " + std::to_string(g_dropped.load()) + " removed entity mark(s)" : g_status;
}

}  // namespace readyup
