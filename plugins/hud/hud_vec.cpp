#include "hud_vec.h"

#include <cstdio>
#include <cstring>

namespace hud {

bool VecLooksValid(const RawVec* v, std::string* why) {
  auto fail = [&](const char* w) {
    if (why) *why = w;
    return false;
  };
  if (!v) return fail("no vector");
  if (v->size < 0 || v->size > 1 << 20) return fail("size out of range");
  if (v->alloc < 0 || v->alloc > 1 << 20) return fail("allocation count out of range");
  if (v->size > v->alloc) return fail("size above allocation count");
  if (v->size > 0 && !v->mem) return fail("elements but no memory");
  return true;
}

void* VecAt(const RawVec* v, int i, size_t stride) {
  if (!v || i < 0 || i >= v->size || !v->mem) return nullptr;
  return static_cast<uint8_t*>(v->mem) + static_cast<size_t>(i) * stride;
}

void* VecAppend(RawVec* v, size_t stride, const Allocator& a, std::string* why) {
  auto fail = [&](const char* w) -> void* {
    if (why) *why = w;
    return nullptr;
  };
  if (!a.ok()) return fail("tier0 allocator not resolved");
  if (!VecLooksValid(v, why)) return nullptr;
  if (v->size == v->alloc) {
    if (v->grow < 0) return fail("vector uses external memory");
    const int32_t cap = v->alloc < 4 ? 4 : v->alloc * 2;
    void* mem = v->mem ? a.realloc(v->mem, static_cast<size_t>(cap) * stride) : a.alloc(static_cast<size_t>(cap) * stride);
    if (!mem) return fail("allocation failed");
    v->mem = mem;
    v->alloc = cap;
  }
  void* e = static_cast<uint8_t*>(v->mem) + static_cast<size_t>(v->size) * stride;
  std::memset(e, 0, stride);
  ++v->size;
  return e;
}

int StringIndex(const RawVec* v, const char* s) {
  if (!v || !s || !VecLooksValid(v, nullptr)) return -1;
  for (int i = 0; i < v->size; ++i) {
    const char* e = *static_cast<char* const*>(VecAt(v, i, sizeof(char*)));
    if (e && std::strcmp(e, s) == 0) return i;
  }
  return -1;
}

int StringIndexOrAdd(RawVec* v, const char* s, const Allocator& a, std::string* why) {
  const int i = StringIndex(v, s);
  if (i >= 0) return i;
  char* copy = a.strdup ? a.strdup(s) : nullptr;
  if (!copy) {
    if (why) *why = "strdup failed";
    return -1;
  }
  void* e = VecAppend(v, sizeof(char*), a, why);
  if (!e) {
    a.free(copy);
    return -1;
  }
  *static_cast<char**>(e) = copy;
  return v->size - 1;
}

bool SetCUtlString(char** slot, const char* s, const Allocator& a) {
  if (!slot || !a.ok()) return false;
  if (*slot && s && std::strcmp(*slot, s) == 0) return true;
  char* copy = a.strdup(s ? s : "");
  if (!copy) return false;
  if (*slot) a.free(*slot);
  *slot = copy;
  return true;
}

void StringTable::Reset() {
  at_.clear();
  known_ = 0;
}

void StringTable::Sync(const RawVec* v) {
  if (v->size < known_) Reset();
  for (; known_ < v->size; ++known_) {
    const char* e = *static_cast<char* const*>(VecAt(v, known_, sizeof(char*)));
    if (e) at_.emplace(e, known_);
  }
}

int StringTable::Find(const RawVec* v, const std::string& s) {
  if (!VecLooksValid(v, nullptr)) return -1;
  for (int attempt = 0; attempt < 2; ++attempt) {
    Sync(v);
    const auto it = at_.find(s);
    if (it == at_.end()) return -1;
    const char* e = *static_cast<char* const*>(VecAt(v, it->second, sizeof(char*)));
    if (e && s == e) return it->second;
    Reset();  // another vector than the one we knew
  }
  return -1;
}

int StringTable::FindOrAdd(RawVec* v, const std::string& s, const Allocator& a, std::string* why) {
  if (!VecLooksValid(v, why)) return -1;
  const int i = Find(v, s);
  return i >= 0 ? i : StringIndexOrAdd(v, s.c_str(), a, why);
}

void EntryTable::Reset() {
  at_.clear();
  offSince_.clear();
  off_.clear();
  known_ = 0;
}

uint32_t EntryTable::KeyAt(const RawVec* v, int i) const {
  const auto* el = static_cast<const uint8_t*>(VecAt(v, i, l_.stride));
  uint16_t a = 0, b = 0;
  std::memcpy(&a, el + l_.offA, sizeof(a));
  std::memcpy(&b, el + l_.offB, sizeof(b));
  return (static_cast<uint32_t>(a) << 16) | b;
}

void EntryTable::Sync(const RawVec* v) {
  if (v->size < known_) Reset();
  for (; known_ < v->size; ++known_) at_.emplace(KeyAt(v, known_), known_);
  offSince_.resize(static_cast<size_t>(known_), -1.0);
}

int EntryTable::IndexOf(const RawVec* v, const uint8_t* el) const {
  return static_cast<int>(static_cast<size_t>(el - static_cast<const uint8_t*>(v->mem)) / l_.stride);
}

uint8_t* EntryTable::Find(const RawVec* v, int a, int b) {
  if (!VecLooksValid(v, nullptr)) return nullptr;
  const uint32_t key = (static_cast<uint32_t>(a) << 16) | static_cast<uint32_t>(b);
  for (int attempt = 0; attempt < 2; ++attempt) {
    Sync(v);
    const auto it = at_.find(key);
    if (it == at_.end()) return nullptr;
    if (KeyAt(v, it->second) == key) return static_cast<uint8_t*>(VecAt(v, it->second, l_.stride));
    Reset();
  }
  return nullptr;
}

uint8_t* EntryTable::Add(RawVec* v, int a, int b, double now, bool mayGrow, const Allocator& al, bool* reused, std::string* why) {
  if (reused) *reused = false;
  if (!VecLooksValid(v, why)) return nullptr;
  Sync(v);
  const uint32_t key = (static_cast<uint32_t>(a) << 16) | static_cast<uint32_t>(b);
  uint8_t* el = nullptr;
  int i = -1;
  while (!mayGrow && !off_.empty()) {
    const auto [at, since] = off_.front();
    if (static_cast<size_t>(at) >= offSince_.size()) {  // dropped since
      off_.pop_front();
      continue;
    }
    if (offSince_[static_cast<size_t>(at)] == since && now - since < kReuseAfter) break;  // the oldest is too young
    off_.pop_front();
    if (offSince_[static_cast<size_t>(at)] != since) continue;  // on again, or off again later
    i = at;
    el = static_cast<uint8_t*>(VecAt(v, i, l_.stride));
    at_.erase(KeyAt(v, i));
    if (reused) *reused = true;
    break;
  }
  if (!el) {
    if (!mayGrow) {
      if (why) *why = "the layout is full";
      return nullptr;
    }
    el = static_cast<uint8_t*>(VecAppend(v, l_.stride, al, why));
    if (!el) return nullptr;
    i = v->size - 1;
    known_ = v->size;
    offSince_.resize(static_cast<size_t>(known_), -1.0);
  }
  const auto ua = static_cast<uint16_t>(a), ub = static_cast<uint16_t>(b);
  std::memcpy(el + l_.offA, &ua, sizeof(ua));
  std::memcpy(el + l_.offB, &ub, sizeof(ub));
  at_[key] = i;
  offSince_[static_cast<size_t>(i)] = -1.0;
  return el;
}

void EntryTable::SetOff(const RawVec* v, const uint8_t* el, double now) {
  const auto i = static_cast<size_t>(IndexOf(v, el));
  if (i >= offSince_.size() || offSince_[i] >= 0) return;
  offSince_[i] = now;
  off_.emplace_back(static_cast<int>(i), now);
}

void EntryTable::SetOn(const RawVec* v, const uint8_t* el) {
  const auto i = static_cast<size_t>(IndexOf(v, el));
  if (i < offSince_.size()) offSince_[i] = -1.0;
}

int EntryTable::DropTail(RawVec* v, double now, const std::function<void(uint8_t*)>& gone) {
  if (!VecLooksValid(v, nullptr)) return 0;
  Sync(v);
  int dropped = 0;
  while (v->size > 0) {
    const double since = offSince_[static_cast<size_t>(v->size - 1)];
    if (since < 0 || now - since < kReuseAfter) break;
    auto* el = static_cast<uint8_t*>(VecAt(v, v->size - 1, l_.stride));
    at_.erase(KeyAt(v, v->size - 1));
    gone(el);
    std::memset(el, 0, l_.stride);
    --v->size;
    ++dropped;
  }
  known_ = v->size;
  offSince_.resize(static_cast<size_t>(known_));
  return dropped;
}

bool MayGo(const std::string& panel, const std::string& name) {
  if (panel == "ui_inv" || panel == "ui_help") return name != "on";
  return panel.compare(0, 7, "ui_inv_") == 0 || panel.compare(0, 8, "ui_help_") == 0;
}

std::string HexDump(const void* p, size_t n) {
  std::string out;
  const auto* b = static_cast<const uint8_t*>(p);
  char buf[8];
  for (size_t i = 0; i < n; ++i) {
    if (i % 16 == 0) {
      std::snprintf(buf, sizeof buf, "%s%04zx:", i ? "\n" : "", i);
      out += buf;
    }
    std::snprintf(buf, sizeof buf, " %02x", b[i]);
    out += buf;
  }
  return out;
}

}  // namespace hud
