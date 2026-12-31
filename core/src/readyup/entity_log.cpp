#include "readyup/entity_log.h"

#include "readyup/entity.h"
#include "readyup/game_time.h"
#include "readyup/logging.h"
#include "readyup/path.h"
#include "readyup/schema.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

namespace readyup::entity_log {
namespace {

constexpr int kSlots = 4096;                    // networked entities stay far below this in a match
constexpr long kMaxBytes = 64L * 1024 * 1024;   // then the file moves to entity-log.1.txt
constexpr uint32_t kNone = 0xFFFFFFFFu;

struct Slot {
  void* ent = nullptr;
  uint32_t handle = kNone;
  uint32_t owner = kNone;
  std::string name;
};

FILE* g_file = nullptr;
bool g_failed = false;
long g_bytes = 0;
int g_offOwner = -1;

std::string PathOf(const char* name) { return GetCsgoDirFromModuleDir() + "/readyup/" + name; }

bool Open() {
  if (g_file) return true;
  if (g_failed) return false;
  const std::string path = PathOf("entity-log.txt");
  g_file = std::fopen(path.c_str(), "a");
  if (!g_file) {
    g_failed = true;
    Print("entity-log: cannot write %s\n", path.c_str());
    return false;
  }
  std::fseek(g_file, 0, SEEK_END);
  g_bytes = std::ftell(g_file);
  Print("entity-log: recording to %s\n", path.c_str());
  return true;
}

void Line(const char* text) {
  if (!Open()) return;
  timespec ts{};
  clock_gettime(CLOCK_REALTIME, &ts);
  tm t{};
  localtime_r(&ts.tv_sec, &t);
  const double now = game_time::Now();
  const long tick = std::isfinite(now) ? std::lround(now * 64.0) : -1;
  const int n = std::fprintf(g_file, "%ld %02d:%02d:%02d.%03ld %s\n", tick, t.tm_hour, t.tm_min, t.tm_sec,
                             ts.tv_nsec / 1000000, text);
  if (n > 0) g_bytes += n;
}

void Flush() {
  if (!g_file) return;
  std::fflush(g_file);
  if (g_bytes < kMaxBytes) return;
  std::fclose(g_file);
  g_file = nullptr;
  std::rename(PathOf("entity-log.txt").c_str(), PathOf("entity-log.1.txt").c_str());
}

int Index(uint32_t handle) { return handle == kNone ? -1 : static_cast<int>(handle & 0x7FFF); }
unsigned Serial(uint32_t handle) { return handle >> 15; }

uint32_t OwnerOf(void* ent) {
  if (g_offOwner < 0) return kNone;
  uint32_t h = kNone;
  std::memcpy(&h, static_cast<const unsigned char*>(ent) + g_offOwner, sizeof h);
  return h;
}

}  // namespace

void Scan(const char* phase) {
  if (!entity::EntitySystemReady()) return;
  if (g_offOwner == -1) {
    const auto off = SchemaFindOffset("server", "CBaseEntity", "m_hOwnerEntity");
    g_offOwner = off ? *off : -2;
  }
  static std::vector<Slot> slots(kSlots);
  char buf[256];
  bool wrote = false;
  for (int i = 0; i < kSlots; ++i) {
    Slot& s = slots[static_cast<size_t>(i)];
    void* ent = entity::EntityByIndex(i);
    const uint32_t handle = ent ? entity::EntityHandleOf(ent) : kNone;
    if (ent != s.ent || handle != s.handle) {
      if (s.ent) {
        std::snprintf(buf, sizeof buf, "%s - %d:%u %s", phase, i, Serial(s.handle), s.name.c_str());
        Line(buf);
      }
      s = Slot{};
      if (ent) {
        const char* name = entity::EntityDesignerName(ent);
        s.ent = ent;
        s.handle = handle;
        s.owner = OwnerOf(ent);
        s.name = name ? name : "?";
        std::snprintf(buf, sizeof buf, "%s + %d:%u %s owner %d", phase, i, Serial(handle), s.name.c_str(),
                      Index(s.owner));
        Line(buf);
      }
      wrote = true;
    } else if (ent) {
      const uint32_t owner = OwnerOf(ent);
      if (owner != s.owner) {
        std::snprintf(buf, sizeof buf, "%s o %d:%u %s owner %d -> %d", phase, i, Serial(handle), s.name.c_str(),
                      Index(s.owner), Index(owner));
        Line(buf);
        s.owner = owner;
        wrote = true;
      }
    }
  }
  if (wrote) Flush();
}

void Call(const char* what, void* entity, const char* value) {
  if (!entity::EntitySystemReady()) return;
  const uint32_t h = entity::EntityHandleOf(entity);
  const char* name = entity::EntityDesignerName(entity);
  char buf[320];
  std::snprintf(buf, sizeof buf, "call %s %d:%u %s owner %d%s%s", what, Index(h), h == kNone ? 0u : Serial(h),
                name ? name : "?", Index(OwnerOf(entity)), value ? " " : "", value ? value : "");
  Line(buf);
  Flush();
}

void Sent(int slot, const uint32_t* sent, const uint32_t* listed, const uint32_t* weapons, int count) {
  if (slot < 0 || slot >= 64) return;
  struct Seen {
    uint32_t handle = kNone;
    long last = -1;  // the last check it was sent in
  };
  static std::vector<Seen> seen(64 * kSlots);
  static long checks[64] = {};
  const long now = ++checks[slot];
  char buf[320];
  bool wrote = false;
  for (int i = 0; i < kSlots; ++i) {
    if (!(sent[i >> 5] >> (i & 31) & 1u)) continue;
    Seen& s = seen[static_cast<size_t>(slot) * kSlots + static_cast<size_t>(i)];
    void* ent = entity::EntityByIndex(i);
    const uint32_t h = ent ? entity::EntityHandleOf(ent) : kNone;
    if (h != kNone && s.handle == h && s.last > 0 && now - s.last > 1 && now - s.last <= 32) {
      const char* name = entity::EntityDesignerName(ent);
      std::snprintf(buf, sizeof buf, "blink slot %d %d:%u %s owner %d gone %ld tick(s)", slot, i, Serial(h),
                    name ? name : "?", Index(OwnerOf(ent)), now - s.last - 1);
      Line(buf);
      wrote = true;
    }
    s.handle = h;
    s.last = now;
  }
  // Own weapons: sent or not, with what CS2 decides it on.
  static const auto effects = SchemaFindOffset("server", "CBaseEntity", "m_fEffects");
  static const auto body = SchemaFindOffset("server", "CBaseEntity", "m_CBodyComponent");
  static const auto node = SchemaFindOffset("server", "CBodyComponent", "m_pSceneNode");
  static const auto parent = SchemaFindOffset("server", "CGameSceneNode", "m_pParent");
  static const auto state = SchemaFindOffset("server", "CCSWeaponBase", "m_iState");
  static std::string last[64];
  std::string line;
  auto rd = [](const void* p, int off, auto v) {
    std::memcpy(&v, static_cast<const unsigned char*>(p) + off, sizeof v);
    return v;
  };
  for (int k = 0; k < count; ++k) {
    void* w = entity::EntityFromHandle(weapons[k]);
    if (!w) continue;
    const int i = Index(weapons[k]);
    void* bc = body ? rd(w, *body, static_cast<void*>(nullptr)) : nullptr;
    void* sn = bc && node ? rd(bc, *node, static_cast<void*>(nullptr)) : nullptr;
    void* pp = sn && parent ? rd(sn, *parent, static_cast<void*>(nullptr)) : nullptr;
    const char* name = entity::EntityDesignerName(w);
    std::snprintf(buf, sizeof buf, " [%d %s sent=%d listed=%d flags=%x fx=%x state=%d parent=%d]", i, name ? name : "?",
                  static_cast<int>(sent[i >> 5] >> (i & 31) & 1u), static_cast<int>(listed[i >> 5] >> (i & 31) & 1u),
                  rd(w, 0x310, 0u) & 0x1Cu, effects ? rd(w, *effects, 0u) : 0u, state ? rd(w, *state, 0) : -1,
                  pp ? 1 : 0);
    line += buf;
  }
  if (line != last[slot]) {
    last[slot] = line;
    Line(("own slot " + std::to_string(slot) + line).c_str());
    wrote = true;
  }
  if (wrote) Flush();
}

}  // namespace readyup::entity_log
