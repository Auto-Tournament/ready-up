// client_frames.h: a longer per-player snapshot history (sv_maxclientframes).
#include "client_frames.h"

#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace essentials::client_frames {

bool LooksLikeInt32Cvar(const uint8_t* b, uint64_t nameAddr, int32_t defaultValue, std::string* why) {
  auto fail = [&](const char* w) {
    if (why) *why = w;
    return false;
  };
  uint64_t name = 0, def = 0, flags = 0;
  int16_t type = 0;
  int32_t value = 0;
  std::memcpy(&name, b + kOffName, sizeof(name));
  std::memcpy(&def, b + kOffDefault, sizeof(def));
  std::memcpy(&type, b + kOffType, sizeof(type));
  std::memcpy(&flags, b + kOffFlags, sizeof(flags));
  std::memcpy(&value, b + kOffValue, sizeof(value));
  if (name != nameAddr) return fail("the name pointer differs");
  if (def == 0) return fail("no default value pointer");
  if (type != kTypeInt32) return fail("not an int32 cvar");
  if (defaultValue < 1 || defaultValue > 100000) return fail("an implausible default value");
  if (value < 1 || value > 100000) return fail("an implausible current value");
  if (flags >> 40) return fail("flags with unknown high bits");  // CS2's FCVAR_* fit in 40 bits
  return true;
}

int WantedFrames(const std::string& v) {
  constexpr int kDefault = 512;
  if (v.empty()) return kDefault;
  char* end = nullptr;
  const long n = std::strtol(v.c_str(), &end, 10);
  if (end == v.c_str()) return kDefault;
  if (n <= 0) return 0;
  return static_cast<int>(std::clamp<long>(n, 64, 2048));
}

namespace {

constexpr char kName[] = "sv_maxclientframes";

enum Phase { kIdle, kSearching, kFound, kNotFound, kApplying, kDone };

const ru_api* g_api = nullptr;
std::thread g_worker;
std::atomic<bool> g_stop{false};
std::atomic<int> g_phase{kIdle};
std::mutex g_mu;  // g_status
std::string g_status = "not started";
uint64_t g_block = 0;      // the cvar's data, once found (written by the worker before kFound)
uint64_t g_nameAddr = 0;   // its name copy
uint64_t g_origFlags = 0;  // flags before unhiding (game thread)
int g_want = 512;

void SetStatus(const std::string& s) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_status = s;
}

// Reads / writes this process's memory without faulting: an unmapped page fails the call instead.
size_t ReadSelf(uint64_t addr, void* out, size_t n) {
  iovec local{out, n};
  iovec remote{reinterpret_cast<void*>(addr), n};
  const ssize_t r = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
  return r > 0 ? static_cast<size_t>(r) : 0;
}
bool WriteSelf(uint64_t addr, const void* in, size_t n) {
  iovec local{const_cast<void*>(in), n};
  iovec remote{reinterpret_cast<void*>(addr), n};
  return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}

struct Region {
  uint64_t lo, hi;
};

// Writable anonymous memory (tier0's heap is among it), largest regions skipped.
std::vector<Region> AnonRegions() {
  std::vector<Region> out;
  std::ifstream f("/proc/self/maps");
  std::string line;
  while (std::getline(f, line)) {
    std::istringstream is(line);
    std::string range, perms, off, dev, inode, path;
    is >> range >> perms >> off >> dev >> inode;
    std::getline(is, path);
    path.erase(0, path.find_first_not_of(' '));
    if (perms.size() < 2 || perms[0] != 'r' || perms[1] != 'w') continue;
    if (!path.empty() && path != "[heap]") continue;
    const size_t dash = range.find('-');
    if (dash == std::string::npos) continue;
    Region r{std::strtoull(range.substr(0, dash).c_str(), nullptr, 16),
             std::strtoull(range.substr(dash + 1).c_str(), nullptr, 16)};
    if (r.hi > r.lo && r.hi - r.lo <= (512ull << 20)) out.push_back(r);
  }
  return out;
}

// fn(address, bytes, length) over `r` in chunks that overlap by `overlap` bytes; stops when fn
// returns true.
template <class F>
bool ScanRegion(const Region& r, size_t overlap, F fn) {
  constexpr size_t kChunk = 4u << 20;
  std::vector<uint8_t> buf(kChunk + overlap);
  for (uint64_t a = r.lo; a < r.hi && !g_stop; a += kChunk) {
    const size_t want = static_cast<size_t>(std::min<uint64_t>(kChunk + overlap, r.hi - a));
    const size_t got = ReadSelf(a, buf.data(), want);
    if (got >= 8 && fn(a, buf.data(), got)) return true;
  }
  return false;
}

// The cvar data among `r` whose name pointer is one of `names`.
bool FindBlock(const Region& r, const std::vector<uint64_t>& names, std::string* lastWhy) {
  return ScanRegion(r, 0, [&](uint64_t a, const uint8_t* d, size_t n) {
    for (size_t off = 0; off + 8 <= n; off += 8) {
      uint64_t q;
      std::memcpy(&q, d + off, sizeof(q));
      if (std::find(names.begin(), names.end(), q) == names.end()) continue;
      const uint64_t b = a + off;
      uint8_t blk[kBlockSize];
      uint64_t defPtr = 0;
      int32_t def = 0;
      if (ReadSelf(b, blk, sizeof(blk)) != sizeof(blk)) continue;
      std::memcpy(&defPtr, blk + kOffDefault, sizeof(defPtr));
      if (!defPtr || ReadSelf(defPtr, &def, sizeof(def)) != sizeof(def)) continue;
      if (LooksLikeInt32Cvar(blk, q, def, lastWhy)) {
        g_block = b;
        g_nameAddr = q;
        return true;
      }
    }
    return false;
  });
}

void Search() {
  const std::string needle = std::string(1, '\0') + kName + std::string(1, '\0');
  std::vector<uint64_t> names;
  std::string why = "no candidate";
  for (const Region& r : AnonRegions()) {
    if (g_stop) return;
    std::vector<uint64_t> here;
    ScanRegion(r, needle.size(), [&](uint64_t a, const uint8_t* d, size_t n) {
      const uint8_t* p = d;
      while (p < d + n) {
        const void* hit = memmem(p, static_cast<size_t>(d + n - p), needle.data(), needle.size());
        if (!hit) break;
        const auto* h = static_cast<const uint8_t*>(hit);
        const uint64_t at = a + static_cast<uint64_t>(h - d) + 1;
        if (std::find(names.begin(), names.end(), at) == names.end()) {
          names.push_back(at);
          here.push_back(at);
        }
        p = h + 1;
      }
      return false;
    });
    // The data sits next to its name copy (both in tier0's cvar storage): look there first.
    if (!here.empty() && FindBlock(r, names, &why)) {
      g_phase = kFound;
      return;
    }
  }
  if (names.empty()) {
    SetStatus("left alone: no copy of the name sv_maxclientframes in memory");
    g_phase = kNotFound;
    return;
  }
  for (const Region& r : AnonRegions()) {
    if (g_stop) return;
    if (FindBlock(r, names, &why)) {
      g_phase = kFound;
      return;
    }
  }
  SetStatus("left alone: its data did not match the expected layout (" + why + ")");
  g_phase = kNotFound;
}

int32_t CurrentValue() {
  int32_t v = 0;
  return ReadSelf(g_block + kOffValue, &v, sizeof(v)) == sizeof(v) ? v : -1;
}

// The console's answer decides; the value in memory (two slots, 8 bytes apart) is only logged.
void OnAnswer(void*, const char*, const char* value) {
  const int32_t now = CurrentValue();
  int32_t next = -1;
  ReadSelf(g_block + kOffValue + 8, &next, sizeof(next));
  if (g_origFlags != 0) WriteSelf(g_block + kOffFlags, &g_origFlags, sizeof(g_origFlags));  // hidden again
  g_phase = kDone;
  if (!g_api) return;
  ru_logf(g_api, RU_LOG_DEBUG, "client frames: memory now %d / %d", now, next);
  if (value && std::atoi(value) == g_want) {
    SetStatus("sv_maxclientframes " + std::to_string(g_want) + " (snapshot history per player)");
    ru_logf(g_api, RU_LOG_INFO, "client frames: sv_maxclientframes = %d (was 128): a client that stalls up to %.1f s "
            "keeps getting deltas instead of a full update", g_want, g_want / 64.0);
  } else {
    SetStatus("sv_maxclientframes not changed (console answered \"" + std::string(value ? value : "nothing") +
              "\", memory " + std::to_string(now) + ")");
    ru_logf(g_api, RU_LOG_WARN, "client frames: setting sv_maxclientframes %d did not take (answer %s, memory %d)",
            g_want, value ? value : "none", now);
  }
}

void Apply() {
  g_phase = kApplying;
  uint8_t blk[kBlockSize];
  uint64_t defPtr = 0;
  int32_t def = 0;
  std::string why;
  if (ReadSelf(g_block, blk, sizeof(blk)) != sizeof(blk)) why = "unreadable";
  if (why.empty()) {
    std::memcpy(&defPtr, blk + kOffDefault, sizeof(defPtr));
    if (!defPtr || ReadSelf(defPtr, &def, sizeof(def)) != sizeof(def)) why = "default unreadable";
  }
  if (why.empty() && !LooksLikeInt32Cvar(blk, g_nameAddr, def, &why)) why = "changed: " + why;
  if (!why.empty()) {
    SetStatus("left alone: its data " + why);
    g_phase = kDone;
    return;
  }
  const int32_t cur = CurrentValue();
  if (cur == g_want) {
    SetStatus("sv_maxclientframes " + std::to_string(g_want) + " (already)");
    g_phase = kDone;
    return;
  }
  uint64_t flags = 0;
  std::memcpy(&flags, blk + kOffFlags, sizeof(flags));
  const uint64_t open = flags & ~(kFlagDevOnly | kFlagHidden);
  g_origFlags = open != flags ? flags : 0;
  if (g_origFlags && !WriteSelf(g_block + kOffFlags, &open, sizeof(open))) {
    SetStatus("left alone: its flags could not be written");
    g_phase = kDone;
    return;
  }
  const std::string cmd = std::string(kName) + " " + std::to_string(g_want);
  g_api->server_command(g_api->self, cmd.c_str());
  if (!g_api->cvar_query(g_api->self, kName, &OnAnswer, nullptr)) OnAnswer(nullptr, kName, nullptr);
}

}  // namespace

void Start(const ru_api* api) {
  g_api = api;
  g_stop = false;
  g_phase = kIdle;
  g_block = g_nameAddr = g_origFlags = 0;
  char buf[32] = {};
  const int n = api->config_get(api->self, "client_frames", buf, sizeof(buf));
  g_want = WantedFrames(n > 0 ? std::string(buf) : std::string());
  if (g_want == 0) {
    SetStatus("left at CS2's default (client_frames = 0)");
    return;
  }
  if (!RU_API_HAS(api, cvar_query)) {
    SetStatus("left alone: the core is older than API 1.11 (cvar_query)");
    return;
  }
  SetStatus("searching");
  g_phase = kSearching;
  g_worker = std::thread(Search);
}

void Tick() {
  if (g_phase == kFound) Apply();
}

void Stop() {
  g_stop = true;
  if (g_worker.joinable()) g_worker.join();
  if (g_phase == kApplying && g_origFlags) WriteSelf(g_block + kOffFlags, &g_origFlags, sizeof(g_origFlags));
  g_api = nullptr;
}

std::string Status() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_status;
}

}  // namespace essentials::client_frames
