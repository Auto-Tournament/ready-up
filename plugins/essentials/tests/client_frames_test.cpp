// Offline tests for plugins/essentials/client_frames.h. ctest `essentials_client_frames`.
#include "client_frames.h"

#include <cstdio>
#include <cstring>

using namespace essentials::client_frames;

static int g_failures = 0;

#define CHECK(cond)                                                                 \
  do {                                                                              \
    if (!(cond)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
      ++g_failures;                                                                 \
    }                                                                               \
  } while (0)

// sv_maxclientframes' data as read from server 2 on 2026-12-03 (CS2 build 10955).
static void Block(uint8_t* b, uint64_t name, int16_t type, uint64_t flags, int32_t value) {
  std::memset(b, 0, kBlockSize);
  const uint64_t def = 0x55b34129dc0ull, help = 0x7f810e377b47ull;
  std::memcpy(b + kOffName, &name, 8);
  std::memcpy(b + kOffDefault, &def, 8);
  std::memcpy(b + 0x20, &help, 8);
  std::memcpy(b + kOffType, &type, 2);
  std::memcpy(b + kOffFlags, &flags, 8);
  std::memcpy(b + kOffValue, &value, 4);
}

int main() {
  constexpr uint64_t kNameAt = 0x55b341191c6ull;
  uint8_t b[kBlockSize];
  std::string why;
  Block(b, kNameAt, 3, 0x100000002ull, 128);
  CHECK(LooksLikeInt32Cvar(b, kNameAt, 128, &why));
  CHECK(!LooksLikeInt32Cvar(b, kNameAt + 1, 128, &why) && why == "the name pointer differs");
  Block(b, kNameAt, 7, 0x100000002ull, 128);  // a float cvar
  CHECK(!LooksLikeInt32Cvar(b, kNameAt, 128, &why));
  Block(b, kNameAt, 3, 0x100000002ull, 0);  // a value slot that is not there
  CHECK(!LooksLikeInt32Cvar(b, kNameAt, 128, &why));
  Block(b, kNameAt, 3, 0xffff000000000002ull, 128);  // garbage flags
  CHECK(!LooksLikeInt32Cvar(b, kNameAt, 128, &why));
  Block(b, kNameAt, 3, 0x100000002ull, 128);
  CHECK(!LooksLikeInt32Cvar(b, kNameAt, -5, &why));

  CHECK(WantedFrames("") == 512);
  CHECK(WantedFrames("abc") == 512);
  CHECK(WantedFrames("0") == 0);
  CHECK(WantedFrames("-1") == 0);
  CHECK(WantedFrames("10") == 64);
  CHECK(WantedFrames("1024") == 1024);
  CHECK(WantedFrames("99999") == 2048);

  if (g_failures) std::fprintf(stderr, "%d check(s) failed\n", g_failures);
  return g_failures ? 1 : 0;
}
