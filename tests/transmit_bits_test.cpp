// ctest `transmit_bits`: entities that left the snapshot are not sent (core/src/readyup/transmit_bits.h).
#include "readyup/transmit_bits.h"

#include <cstdio>
#include <vector>

using namespace readyup::transmit;

static int g_failed = 0;
#define CHECK(x) \
  do { if (!(x)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); ++g_failed; } } while (0)

int main() {
  std::vector<uint32_t> listed(kWords, 0), sent(kWords, 0);

  // Two weapons killed after the frame (299, 300): marked as sent, no longer in the list.
  for (int i : {0, 4, 193, 301, 302, 304, 411}) Set(listed.data(), i);
  for (int i : {0, 4, 193, 299, 300, 301, 302, 304}) Set(sent.data(), i);
  CHECK(KeepListed(sent.data(), listed.data()) == 2);
  CHECK(!Has(sent.data(), 299) && !Has(sent.data(), 300));
  for (int i : {0, 4, 193, 301, 302, 304}) CHECK(Has(sent.data(), i));
  CHECK(!Has(sent.data(), 411));  // listed, but not for this player: stays that way

  // Nothing removed: nothing changes.
  const std::vector<uint32_t> before = sent;
  CHECK(KeepListed(sent.data(), listed.data()) == 0);
  CHECK(sent == before);

  // The ends of the range, and indices outside it.
  Set(sent.data(), kMaxEntities - 1);
  Set(sent.data(), kMaxEntities);
  Set(sent.data(), -1);
  CHECK(Has(sent.data(), kMaxEntities - 1));
  CHECK(!Has(sent.data(), kMaxEntities) && !Has(sent.data(), -1));
  CHECK(KeepListed(sent.data(), listed.data()) == 1);
  CHECK(!Has(sent.data(), kMaxEntities - 1));

  if (!g_failed) std::printf("ok\n");
  return g_failed ? 1 : 0;
}
