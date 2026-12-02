// Host test for the N5 data-file write gate in package/ShengUfs/RootExtents.h:
//   g++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -Ipackage/ShengUfs tests/test_data_extents.cpp
#include <cstdint>
#include <cstdio>
#include <cstring>
typedef int IOReturn;
enum { kIOReturnSuccess = 0, kIOReturnNotPermitted = 0x2e2 };
#include "RootExtents.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf ("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)
static UfsExtent RE[kExtentMax], DE[kExtentMax];
static uint16_t RP[kExtentMax], DP[kExtentMax];

int main ()
{
  const uint64_t first = 0x100, last = 0x100 + 0x200000 - 1;
  UfsExtentMap root = { RE, RP, 0, 0, 0, 0, false, false }, data = { DE, DP, 0, 0, 0, 0, false, false };
  // root: part 0x1000..0x2000 and 0x8000..0x9000
  uint64_t r[] = { 0, 0x1000, 0x1000, 0x1000, 0x8000, 0x1000 };
  CHECK (!ufsExtentLoad (root, r, 6, 0x2000) && !ufsExtentBind (root, first, last));
  // data: part 0x3000..0x4000, 0x2000..0x3000 (adjacent to root, not overlapping), 0x9000..0x9800
  uint64_t d[] = { 0, 0x3000, 0x1000, 0x1000, 0x2000, 0x1000, 0x2000, 0x9000, 0x800 };
  CHECK (!ufsExtentLoad (data, d, 9, 0x2800) && !ufsExtentBind (data, first, last));
  CHECK (ufsExtentDisjoint (root, data) && ufsExtentDisjoint (data, root));
  // Writes: inside one data extent only.
  CHECK (ufsExtentWritable (data, root, first + 0x2000, 0x1000));
  CHECK (ufsExtentWritable (data, root, first + 0x97ff, 1));
  CHECK (!ufsExtentWritable (data, root, first + 0x9800, 1));        // past the data file
  CHECK (!ufsExtentWritable (data, root, first + 0x1fff, 2));        // last root block + first data block
  CHECK (!ufsExtentWritable (data, root, first + 0x8fff, 1));        // root
  CHECK (!ufsExtentWritable (data, root, first + 0x2fff, 2));        // spans two data extents
  CHECK (!ufsExtentWritable (data, root, 1, 1));                     // GPT
  CHECK (!ufsExtentWritable (data, root, first + 0x2000, 0));
  UfsExtentMap unbound = { RE, RP, 0, 0, 0, 0, false, false };
  CHECK (!ufsExtentWritable (data, unbound, first + 0x2000, 1));     // unbound root: refuse everything
  CHECK (ufsExtentIntersects (root, first + 0x1fff, 1) && !ufsExtentIntersects (root, first + 0x2000, 0x1000));
  CHECK (ufsExtentIntersects (root, first + 0x7000, 0x2000) && !ufsExtentIntersects (root, first + 0x9000, 0x10));
  CHECK (!ufsExtentIntersects (root, first, 0x1000) && ufsExtentIntersects (root, first, 0x1001));
  // Overlapping data file is refused by the disjoint check.
  UfsExtentMap bad = { DE, DP, 0, 0, 0, 0, false, false };
  uint64_t o[] = { 0, 0x1800, 0x10 };
  CHECK (!ufsExtentLoad (bad, o, 3, 0x10) && !ufsExtentBind (bad, first, last) && !ufsExtentDisjoint (root, bad));
  printf (failures ? "%d failures\n" : "data extents: all passed\n", failures);
  return failures != 0;
}
