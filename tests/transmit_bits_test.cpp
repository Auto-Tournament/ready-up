// ctest `transmit_bits`: putting an entity back into a player's sent set (core/src/readyup/transmit_bits.h).
#include "readyup/transmit_bits.h"

#include <cstdio>
#include <vector>

using namespace readyup::transmit;

static int g_failed = 0;
#define CHECK(x) \
  do { if (!(x)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); ++g_failed; } } while (0)

int main() {
  using Bits = std::vector<uint32_t>;
  const Bits none(kMaxEntities / 32, 0);
  Bits listed = none, sent = none, held = none, out = none, all = none;
  for (int i : {31, 32, 160, 161}) Set(listed.data(), i);

  // A weapon the engine left out this tick: sent, and in none of the "not sent" sets.
  Set(held.data(), 160);
  Set(out.data(), 160);
  Set(held.data(), 161);
  CHECK(Send(160, listed.data(), sent.data(), held.data(), out.data(), all.data()));
  CHECK(Has(sent.data(), 160) && Has(all.data(), 160));
  CHECK(!Has(held.data(), 160) && !Has(out.data(), 160));
  CHECK(Has(held.data(), 161) && !Has(sent.data(), 161));  // its neighbour is untouched

  // Already sent: nothing to do.
  CHECK(!Send(160, listed.data(), sent.data(), held.data(), out.data(), all.data()));
  // Not among the entities of this check, or no entity index at all: left alone.
  CHECK(!Send(200, listed.data(), sent.data(), held.data(), out.data(), all.data()));
  CHECK(!Has(sent.data(), 200));
  CHECK(!Send(-1, listed.data(), sent.data(), held.data(), out.data(), all.data()));
  CHECK(!Send(kMaxEntities, listed.data(), sent.data(), held.data(), out.data(), all.data()));
  // The bits on both sides of a word, and missing sets.
  CHECK(Send(31, listed.data(), sent.data(), nullptr, nullptr, nullptr));
  CHECK(Send(32, listed.data(), sent.data(), nullptr, nullptr, nullptr));
  CHECK(sent[0] == 0x80000000u && sent[1] == 1u);

  if (!g_failed) std::printf("ok\n");
  return g_failed ? 1 : 0;
}
