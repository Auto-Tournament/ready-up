// ctest hud_vec: the raw CUtlVector helpers (hud_vec.h) with libc's allocator standing in for tier0.
#include "hud_vec.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

int g_fail = 0;
#define CHECK(c)                                              \
  do {                                                        \
    if (!(c)) {                                               \
      std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); \
      ++g_fail;                                               \
    }                                                         \
  } while (0)

char* Dup(const char* s) { return ::strdup(s); }

hud::Allocator Libc() {
  hud::Allocator a;
  a.alloc = &std::malloc;
  a.realloc = &std::realloc;
  a.free = &std::free;
  a.strdup = &Dup;
  return a;
}

void FreeStrings(hud::RawVec* v) {
  for (int i = 0; i < v->size; ++i) std::free(*static_cast<char**>(hud::VecAt(v, i, sizeof(char*))));
  std::free(v->mem);
}

void TestValid() {
  hud::RawVec v{};
  CHECK(hud::VecLooksValid(&v, nullptr));
  v.size = 2;
  CHECK(!hud::VecLooksValid(&v, nullptr));  // elements but no memory, size > alloc
  v = hud::RawVec{};
  v.size = -1;
  CHECK(!hud::VecLooksValid(&v, nullptr));
  CHECK(hud::VecAt(nullptr, 0, 8) == nullptr);
}

void TestStrings() {
  const hud::Allocator a = Libc();
  hud::RawVec v{};
  CHECK(hud::StringIndex(&v, "at_card") == -1);
  CHECK(hud::StringIndexOrAdd(&v, "at_card", a, nullptr) == 0);
  CHECK(hud::StringIndexOrAdd(&v, "at_kind_a", a, nullptr) == 1);
  CHECK(hud::StringIndexOrAdd(&v, "at_card", a, nullptr) == 0);
  for (int i = 0; i < 40; ++i) {  // grows past several reallocations
    char name[16];
    std::snprintf(name, sizeof name, "p%d", i);
    CHECK(hud::StringIndexOrAdd(&v, name, a, nullptr) == i + 2);
  }
  CHECK(v.size == 42 && v.alloc >= 42);
  CHECK(hud::StringIndex(&v, "p39") == 41);
  CHECK(hud::StringIndex(&v, "at_kind_a") == 1);
  FreeStrings(&v);
}

void TestExternalMemory() {
  const hud::Allocator a = Libc();
  char* fixed[1] = {nullptr};
  hud::RawVec v{};
  v.mem = fixed;
  v.alloc = 1;
  v.grow = -1;  // external buffer: may fill it, never reallocate it
  std::string why;
  CHECK(hud::VecAppend(&v, sizeof(char*), a, &why) != nullptr);
  CHECK(hud::VecAppend(&v, sizeof(char*), a, &why) == nullptr);
  CHECK(why == "vector uses external memory");
}

void TestElements() {
  struct Elem {
    const void* vtable;
    uint16_t panel, var;
    char* value;
    bool set;
  };
  static_assert(sizeof(Elem) == 32, "dialog variable element");
  const hud::Allocator a = Libc();
  hud::RawVec v{};
  for (int i = 0; i < 9; ++i) {
    auto* e = static_cast<Elem*>(hud::VecAppend(&v, sizeof(Elem), a, nullptr));
    CHECK(e && e->vtable == nullptr && e->value == nullptr && !e->set);
    e->panel = static_cast<uint16_t>(i);
    CHECK(hud::SetCUtlString(&e->value, "x", a));
  }
  auto* e5 = static_cast<Elem*>(hud::VecAt(&v, 5, sizeof(Elem)));
  CHECK(e5 && e5->panel == 5 && std::strcmp(e5->value, "x") == 0);
  CHECK(hud::SetCUtlString(&e5->value, "7 / 10 ready", a) && std::strcmp(e5->value, "7 / 10 ready") == 0);
  for (int i = 0; i < v.size; ++i) std::free(static_cast<Elem*>(hud::VecAt(&v, i, sizeof(Elem)))->value);
  std::free(v.mem);
}

// A lookup that misses costs no scan, and a table notices when the vector is another one.
void TestStringTable() {
  const hud::Allocator a = Libc();
  hud::RawVec v{};
  hud::StringTable t;
  CHECK(t.Find(&v, "ui_card") == -1);
  CHECK(t.FindOrAdd(&v, "ui_card", a, nullptr) == 0);
  CHECK(t.FindOrAdd(&v, "ui_mid", a, nullptr) == 1);
  CHECK(t.FindOrAdd(&v, "ui_card", a, nullptr) == 0);
  CHECK(hud::StringIndexOrAdd(&v, "ui_left", a, nullptr) == 2);  // added behind its back
  CHECK(t.Find(&v, "ui_left") == 2);
  hud::RawVec other{};
  CHECK(hud::StringIndexOrAdd(&other, "ui_mid", a, nullptr) == 0);
  CHECK(hud::StringIndexOrAdd(&other, "ui_inv", a, nullptr) == 1);
  CHECK(hud::StringIndexOrAdd(&other, "ui_card", a, nullptr) == 2);
  CHECK(t.Find(&other, "ui_card") == 2);
  CHECK(t.Find(&other, "ui_mid") == 0);
  FreeStrings(&v);
  FreeStrings(&other);
}

struct ClassEntry {
  uint16_t panel, cls;
  int32_t status;
};

// Entries that are off for a while are reused, so opening one menu after another does not grow the
// list (ready-up #491: every viewer of an inventory added ~2000 for good).
void TestEntryTable() {
  const hud::Allocator a = Libc();
  hud::RawVec v{};
  hud::EntryTable t({sizeof(ClassEntry), 0, 2});
  auto add = [&](int panel, int cls, double now, bool grow, bool* reused) {
    auto* e = reinterpret_cast<ClassEntry*>(t.Add(&v, panel, cls, now, grow, a, reused, nullptr));
    if (e) e->status = 1;
    return e;
  };
  auto at = [&](int panel, int cls) { return reinterpret_cast<ClassEntry*>(t.Find(&v, panel, cls)); };
  auto off = [&](int panel, int cls, double now) {
    at(panel, cls)->status = 0;
    t.SetOff(&v, t.Find(&v, panel, cls), now);
  };
  bool reused = true;
  CHECK(at(1, 1) == nullptr);
  for (int i = 0; i < 100; ++i) CHECK(add(i, 7, 0, true, &reused) && !reused);
  CHECK(v.size == 100 && at(42, 7) && at(42, 7)->panel == 42);

  // Off, but not for long enough: a new entry.
  off(3, 7, 10);
  CHECK(add(200, 8, 12, true, &reused) && !reused && v.size == 101);
  // Long enough: its place is taken, and the old key is gone.
  CHECK(add(201, 8, 15, true, &reused) && reused && v.size == 101);
  CHECK(at(3, 7) == nullptr && at(201, 8) && at(201, 8)->status == 1);

  // Off and on again: still in use, never handed out.
  off(4, 7, 20);
  at(4, 7)->status = 1;
  t.SetOn(&v, t.Find(&v, 4, 7));
  CHECK(add(202, 8, 100, true, &reused) && !reused && at(4, 7));
  // Off, on, off: the time counts from the last off.
  off(5, 7, 100);
  t.SetOn(&v, t.Find(&v, 5, 7));
  off(5, 7, 104);
  CHECK(add(203, 8, 106, true, &reused) && !reused && at(5, 7));
  CHECK(add(204, 8, 109, true, &reused) && reused && !at(5, 7));

  // Full: only an entry that is free, else nothing.
  CHECK(add(300, 9, 200, false, &reused) == nullptr);
  off(6, 7, 200);
  CHECK(add(300, 9, 205, false, &reused) && reused);

  // Many menus in a row stay at the size of one.
  const int before = v.size;
  for (int menu = 0; menu < 50; ++menu) {
    const double now = 1000 + menu * 10;
    for (int i = 0; i < 120; ++i) CHECK(add(1000 + i, 1000 + menu, now, true, &reused));
    for (int i = 0; i < 120; ++i) off(1000 + i, 1000 + menu, now + 1);
  }
  CHECK(v.size == before + 120);

  // The last menu closed: its entries go once they have been off for long enough, the rest stays.
  int gone = 0;
  auto drop = [&](double now) { return t.DropTail(&v, now, [&](uint8_t*) { ++gone; }); };
  CHECK(drop(1000 + 49 * 10 + 3) == 0 && v.size == before + 120);
  CHECK(drop(3000) == 120 && gone == 120 && v.size == before);
  CHECK(drop(3000) == 0 && at(42, 7) && at(300, 9) && !at(1000, 1049));
  // The places they left in the queue are not handed out, and the list grows again as before.
  CHECK(add(400, 1, 3001, true, &reused) && !reused && v.size == before + 1);
  off(400, 1, 3002);
  CHECK(add(401, 1, 3008, true, &reused) && reused && v.size == before + 1 && !at(400, 1));
  // One that is on at the end keeps what is before it.
  CHECK(add(402, 1, 3009, true, &reused));
  off(401, 1, 3010);
  CHECK(drop(3020) == 0 && v.size == before + 2);

  // A new entity: nothing of the old one is remembered.
  std::free(v.mem);
  v = hud::RawVec{};
  t.Reset();
  CHECK(at(42, 7) == nullptr);
  CHECK(add(42, 7, 2000, true, &reused) && !reused && v.size == 1);
  std::free(v.mem);
}

}  // namespace

int main() {
  TestValid();
  TestStrings();
  TestExternalMemory();
  TestElements();
  TestStringTable();
  TestEntryTable();
  if (g_fail) {
    std::fprintf(stderr, "hud_vec: %d failure(s)\n", g_fail);
    return 1;
  }
  std::printf("hud_vec: ok\n");
  return 0;
}
