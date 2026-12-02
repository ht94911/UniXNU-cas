// Host test for package/ShengUfs/RootExtents.h:
//   g++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -Ipackage/ShengUfs tests/test_root_extents.cpp
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>
typedef int IOReturn;
enum { kIOReturnSuccess = 0, kIOReturnNotPermitted = 0x2e2 };
#include "RootExtents.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf ("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)
static UfsExtent E[kExtentMax];
static uint16_t P[kExtentMax];

int main ()
{
  UfsExtentMap m = { E, P, 0, 0, 0, 0, false, false };
  // file 0..0x800 at part 0x40000, 0x800..0x1800 at part 0x100000, 0x1800..0x1810 at part 0x10
  uint64_t w[] = { 0, 0x40000, 0x800, 0x800, 0x100000, 0x1000, 0x1800, 0x10, 0x10 };
  CHECK (!ufsExtentLoad (m, w, 9, 0x1810));
  CHECK (!ufsExtentBind (m, 0x100, 0x100 + 0x200000 - 1));
  uint64_t lba, run;
  CHECK (ufsExtentMapBlock (m, 0, &lba, &run) && lba == 0x100 + 0x40000 && run == 0x800);
  CHECK (ufsExtentMapBlock (m, 0x7ff, &lba, &run) && lba == 0x100 + 0x407ff && run == 1);
  CHECK (ufsExtentMapBlock (m, 0x800, &lba, &run) && lba == 0x100 + 0x100000 && run == 0x1000);
  CHECK (ufsExtentMapBlock (m, 0x180f, &lba, &run) && lba == 0x100 + 0x1f && run == 1);
  CHECK (!ufsExtentMapBlock (m, 0x1810, &lba, &run));
  CHECK (ufsExtentContains (m, 0x100 + 0x40000, 0x800));
  CHECK (!ufsExtentContains (m, 0x100 + 0x40000, 0x801));
  CHECK (!ufsExtentContains (m, 0x100 + 0x3ffff, 1));
  CHECK (!ufsExtentContains (m, 0x50, 1));
  // A read spanning two runs is split; GPT passes; anything else is refused.
  std::vector<std::pair<uint64_t, uint32_t>> calls;
  auto rd = [&] (uint64_t l, uint32_t n, uint8_t *) { calls.push_back ({ l, n }); return (IOReturn) kIOReturnSuccess; };
  static uint8_t buf[32 * 4096];
  CHECK (ufsExtentRead (m, 0, 0x100 + 0x7fe, 4, buf, rd) == kIOReturnSuccess);
  CHECK (calls.size () == 2 && calls[0].first == 0x100 + 0x407fe && calls[0].second == 2 &&
         calls[1].first == 0x100 + 0x100000 && calls[1].second == 2);
  calls.clear ();
  CHECK (ufsExtentRead (m, 0, 1, 1, buf, rd) == kIOReturnSuccess && calls.size () == 1 && calls[0].first == 1);
  CHECK (ufsExtentRead (m, 0, 0x90, 1, buf, rd) == kIOReturnNotPermitted);          // between GPT and userdata
  CHECK (ufsExtentRead (m, 0, 0x100 + 0x180f, 2, buf, rd) == kIOReturnNotPermitted);  // past the root
  CHECK (ufsExtentRead (m, 1, 0x100, 1, buf, rd) == kIOReturnNotPermitted);           // other LUN
  // Refusals at load and bind.
  uint64_t gap[] = { 0, 1, 2, 3, 2, 2 };
  CHECK (ufsExtentLoad (m, gap, 6, 4) != nullptr);
  uint64_t overlap[] = { 0, 10, 4, 4, 12, 4 };
  CHECK (ufsExtentLoad (m, overlap, 6, 8) != nullptr);
  uint64_t shortmap[] = { 0, 10, 4 };
  CHECK (ufsExtentLoad (m, shortmap, 3, 5) != nullptr);
  uint64_t big[] = { 0, 0x1ff000, 0x2000 };
  CHECK (!ufsExtentLoad (m, big, 3, 0x2000) && ufsExtentBind (m, 0x100, 0x100 + 0x200000 - 1) != nullptr);
  // Unarmed: pass-through.
  UfsExtentMap off = { E, P, 0, 0, 0, 0, false, false };
  calls.clear ();
  CHECK (ufsExtentRead (off, 0, 0x5000, 1, buf, rd) == kIOReturnSuccess && calls[0].first == 0x5000);
  // The maximum table, scattered on the partition in reverse order.
  static uint64_t many[3 * kExtentMax];
  for (uint32_t i = 0; i < kExtentMax; ++i) {
    many[3 * i] = 512ULL * i;
    many[3 * i + 1] = 1024ULL * (kExtentMax - 1 - i);
    many[3 * i + 2] = 512;
  }
  CHECK (!ufsExtentLoad (m, many, 3 * kExtentMax, 512ULL * kExtentMax) && !ufsExtentBind (m, 0x100, 0x100 + 0x4000000));
  CHECK (ufsExtentMapBlock (m, 512ULL * 7 + 3, &lba, &run) && lba == 0x100 + 1024ULL * (kExtentMax - 8) + 3 && run == 509);
  CHECK (ufsExtentContains (m, 0x100 + 1024ULL * 3, 512) && !ufsExtentContains (m, 0x100 + 1024ULL * 3 + 512, 1));
  printf ("%s (%d failures)\n", failures ? "FAILED" : "ok", failures);
  return failures != 0;
}
