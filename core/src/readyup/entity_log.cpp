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

void Stale(int slot, const uint32_t* sent, const uint32_t* listed) {
  bool wrote = false;
  for (int i = 0; i < 16384; ++i) {
    if (!(sent[i >> 5] & ~listed[i >> 5])) {
      i |= 31;
      continue;
    }
    if (!((sent[i >> 5] & ~listed[i >> 5]) >> (i & 31) & 1u)) continue;
    void* ent = entity::EntityByIndex(i);
    const char* name = ent ? entity::EntityDesignerName(ent) : nullptr;
    char buf[160];
    std::snprintf(buf, sizeof buf, "stale slot %d %d %s", slot, i, name ? name : "(gone)");
    Line(buf);
    wrote = true;
  }
  if (wrote) Flush();
}

}  // namespace readyup::entity_log
