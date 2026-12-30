// Engine-free helpers for the custom_hud_layout's networked vectors (hud_plugin.cpp; ctest `hud_vec`).
//
// The entity keeps its state in CUtlVector<T>s. In memory a CUtlVector is
//   int m_Size; (pad); T* m_pMemory; int m_nAllocationCount; int m_nGrowSize;
// (24 bytes on linux x86-64). Memory the vector owns comes from tier0's allocator, so growing it
// must use that allocator too; m_nGrowSize < 0 marks external memory that must not be reallocated.
// Elements are moved with memcpy when the buffer grows: every element type we store (CUtlString =
// one char*, the dialog-variable struct with its vtable pointer) is trivially relocatable.
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace hud {

struct RawVec {
  int32_t size;
  int32_t pad;
  void* mem;
  int32_t alloc;
  int32_t grow;
};
static_assert(sizeof(RawVec) == 24, "CUtlVector layout");

// tier0's allocator (MemAlloc_*Func). Tests pass malloc / realloc / free.
struct Allocator {
  void* (*alloc)(size_t) = nullptr;
  void* (*realloc)(void*, size_t) = nullptr;
  void (*free)(void*) = nullptr;
  char* (*strdup)(const char*) = nullptr;
  bool ok() const { return alloc && realloc && free && strdup; }
};

// A vector that is sane to read: non-negative size within its allocation, memory when non-empty.
bool VecLooksValid(const RawVec* v, std::string* why);

// Element i (stride bytes each), or nullptr when out of range.
void* VecAt(const RawVec* v, int i, size_t stride);

// Appends one zeroed element and returns it (nullptr: invalid vector, external memory, alloc failed).
void* VecAppend(RawVec* v, size_t stride, const Allocator& a, std::string* why);

// The index of `s` in a CUtlVector<CUtlString> (elements are char*), or -1.
int StringIndex(const RawVec* v, const char* s);

// StringIndex, appending a copy of `s` (tier0 strdup) when it is missing. -1 on failure.
int StringIndexOrAdd(RawVec* v, const char* s, const Allocator& a, std::string* why);

// Replaces the char* at `slot` with a tier0 copy of `s` (frees the old one). False if strdup fails.
bool SetCUtlString(char** slot, const char* s, const Allocator& a);

// Where each string of one CUtlVector<CUtlString> is, so a lookup (a miss too) is no linear scan.
// Follows the vector: strings added since are read, a wrong hit or a shorter vector starts over.
// Reset() when the entity is a new one.
class StringTable {
 public:
  int Find(const RawVec* v, const std::string& s);
  int FindOrAdd(RawVec* v, const std::string& s, const Allocator& a, std::string* why);
  void Reset();

 private:
  void Sync(const RawVec* v);
  std::unordered_map<std::string, int> at_;
  int known_ = 0;
};

// The same for one list of (panel, name) entries, plus which of them are off and since when: an entry
// that has been off for a while is given to the next new key, so the list stops growing at what was
// ever on at the same time. DropTail takes the ones at the end off again. Nothing is ever moved: clients
// only see an entry change, or the list get shorter.
struct EntryLayout {
  size_t stride;
  int offA, offB;  // the two uint16 that make the key
};
class EntryTable {
 public:
  explicit EntryTable(EntryLayout l) : l_(l) {}
  static constexpr double kReuseAfter = 5.0;  // long enough for every client to have seen it off
  // The entry of (a, b), or nullptr.
  uint8_t* Find(const RawVec* v, int a, int b);
  // A new entry for (a, b): one that is off since kReuseAfter (*reused = true; its other fields are
  // still the old ones), else one appended (zeroed) unless `mayGrow` is false. nullptr: none.
  uint8_t* Add(RawVec* v, int a, int b, double now, bool mayGrow, const Allocator& al, bool* reused, std::string* why);
  void SetOff(const RawVec* v, const uint8_t* el, double now);  // may be reused later
  void SetOn(const RawVec* v, const uint8_t* el);
  // Removes the entries at the end of the list that are off since kReuseAfter, `gone` called for each
  // (what it owns must be freed there). How many went.
  int DropTail(RawVec* v, double now, const std::function<void(uint8_t*)>& gone);
  void Reset();

 private:
  void Sync(const RawVec* v);
  int IndexOf(const RawVec* v, const uint8_t* el) const;
  uint32_t KeyAt(const RawVec* v, int i) const;
  EntryLayout l_;
  std::unordered_map<uint32_t, int> at_;
  std::vector<double> offSince_;                // by index; < 0 = on
  std::deque<std::pair<int, double>> off_;      // (index, since), oldest first; stale when offSince_ differs
  int known_ = 0;
};

// Hex dump of n bytes, 16 per line (for `ru hudkit info`).
std::string HexDump(const void* p, size_t n);

}  // namespace hud
