// ctest `hud_sound_msg`: the start and stop messages are laid out where the engine reads them.
#include "sound_msg.h"

#include <cstdio>
#include <cstring>

using namespace hud;

static int g_failed = 0;
static void Check(bool ok, const char* what) {
  if (ok) return;
  ++g_failed;
  std::printf("FAIL: %s\n", what);
}
template <typename T>
static T At(const uint8_t* p, size_t off) {
  T v{};
  std::memcpy(&v, p + off, sizeof(v));
  return v;
}

int main() {
  // Seen in a demo CS2 recorded, and the one the hold uses.
  Check(SoundEventHash("UI.XP.Star.Filling") == 0x8066a26eu, "hash of UI.XP.Star.Filling");
  Check(SoundEventHash("ui.xp.star.filling") == 0x8066a26eu, "case does not matter");

  alignas(16) static uint8_t vtable[0x100] = {};
  const uintptr_t vt = reinterpret_cast<uintptr_t>(vtable);
  SosStartMessage start;
  Check(BuildSosStart(start, vtable, 77, 0x8066a26eu), "start builds");
  Check(At<uintptr_t>(start.bytes, 0) == vt, "start: CNetMessagePB vptr");
  const uint8_t* p = start.bytes + 0x30;
  Check(At<uintptr_t>(p, 0) == vt + 0x50, "start: protobuf vptr");
  Check(At<uint64_t>(p, 8) == 0, "start: no arena, no unknown fields");
  Check(At<uint32_t>(p, 0x10) == 6, "start: has guid and hash");
  Check(At<int32_t>(p, 0x20) == 77 && At<uint32_t>(p, 0x24) == 0x8066a26eu, "start: guid and hash");
  Check(At<int32_t>(p, 0x30) == -1, "start: no source entity");
  const char* params = *reinterpret_cast<const char* const*>(At<uintptr_t>(p, 0x18));
  Check(At<uint64_t>(reinterpret_cast<const uint8_t*>(params) - 0x18, 0) == 0, "start: packed_params is an empty string");

  SosStopMessage stop;
  Check(BuildSosStop(stop, vtable, 77), "stop builds");
  const uint8_t* q = stop.bytes + 0x30;
  Check(At<uintptr_t>(stop.bytes, 0) == vt && At<uintptr_t>(q, 0) == vt + 0x50, "stop: both vptrs");
  Check(At<uint32_t>(q, 0x10) == 1 && At<int32_t>(q, 0x18) == 77, "stop: the same guid");

  Check(!BuildSosStart(start, nullptr, 1, 1) && !BuildSosStop(stop, nullptr, 1), "no vtable, no message");
  Check(!BuildSosStart(start, vtable, 0, 1) && !BuildSosStop(stop, vtable, 0), "no guid, no message");
  if (!g_failed) std::puts("hud_sound_msg: ok");
  return g_failed ? 1 : 0;
}
