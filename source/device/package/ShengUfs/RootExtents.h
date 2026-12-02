// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Pinned-file root: the iOS root image is a pinned file in Android's /data, not the whole
// userdata partition. The loader passes its extent map in /chosen/unixnu-root-extents as
// u64 LE triples {file block, partition block, blocks} (4 KiB units, partition-relative,
// file order) and /chosen/unixnu-root-blocks (blocks of the file that may be read).
// Logic from pandora (data-a-live patches 0121/0122): sorted table, binary search both ways,
// overlap and bounds checks. Read-only: once a map is armed, every LUN 0 access is either
// a GPT read below the partition or a translated read inside the file; nothing else.
// Freestanding: no allocation, no libc; the caller owns the storage and the lock.

enum : uint32_t { kExtentMax = 16384, kExtentGptLimit = 70 };

struct UfsExtent { uint64_t file, part, count; };

struct UfsExtentMap {
  UfsExtent *ext;          // file order, contiguous from block 0
  uint16_t *byPart;        // indices into ext, partition order
  uint32_t count;
  uint64_t fileBlocks;     // readable blocks of the file
  uint64_t partFirst;      // absolute LUN 0 LBA of userdata, once bound
  uint64_t partBlocks;
  bool armed, bound;
};

// Validate and adopt `words` (3 * n u64). Returns nullptr, or the reason it refused.
static const char *ufsExtentLoad (UfsExtentMap &m, const uint64_t *words, uint64_t wordCount, uint64_t fileBlocks)
{
  m.armed = m.bound = false;
  m.count = 0;
  if (!words || !wordCount || wordCount % 3 || wordCount / 3 > kExtentMax) return "extent count";
  if (!fileBlocks) return "root blocks";
  uint32_t n = static_cast<uint32_t> (wordCount / 3);
  uint64_t next = 0;
  for (uint32_t i = 0; i < n; ++i) {
    uint64_t f = words[3 * i], p = words[3 * i + 1], c = words[3 * i + 2];
    if (f != next || !c || c > (1ULL << 40) || p > (1ULL << 40)) return "extents not contiguous in file order";
    m.ext[i] = { f, p, c };
    next = f + c;
  }
  if (next < fileBlocks) return "extents do not cover the root";
  m.count = n;
  // Partition-order index (Shell sort, as pandora 0122), then neighbours must not overlap.
  for (uint32_t i = 0; i < n; ++i) m.byPart[i] = static_cast<uint16_t> (i);
  for (uint32_t gap = n / 2; gap > 0; gap /= 2) {
    for (uint32_t i = gap; i < n; ++i) {
      uint16_t v = m.byPart[i];
      uint32_t j = i;
      while (j >= gap && m.ext[m.byPart[j - gap]].part > m.ext[v].part) { m.byPart[j] = m.byPart[j - gap]; j -= gap; }
      m.byPart[j] = v;
    }
  }
  for (uint32_t i = 1; i < n; ++i) {
    const UfsExtent &a = m.ext[m.byPart[i - 1]], &b = m.ext[m.byPart[i]];
    if (a.part + a.count > b.part) { m.count = 0; return "extents overlap on the partition"; }
  }
  m.fileBlocks = fileBlocks;
  m.armed = true;
  return nullptr;
}

// The userdata partition from the GPT: every extent must lie inside it.
static const char *ufsExtentBind (UfsExtentMap &m, uint64_t first, uint64_t last)
{
  if (!m.armed) return "no extent map";
  if (last < first || first <= kExtentGptLimit) return "userdata bounds";
  uint64_t blocks = last - first + 1;
  const UfsExtent &top = m.ext[m.byPart[m.count - 1]];
  if (top.part > blocks || top.count > blocks - top.part) return "extent outside userdata";
  if (first > 0xffffffffULL || blocks > 0xffffffffULL - first) return "userdata beyond READ(10)";
  m.partFirst = first;
  m.partBlocks = blocks;
  m.bound = true;
  return nullptr;
}

// File block -> absolute LUN 0 LBA and the blocks left in that run. Binary search, file order.
static bool ufsExtentMapBlock (const UfsExtentMap &m, uint64_t fileBlock, uint64_t *lba, uint64_t *run)
{
  if (!m.bound || fileBlock >= m.fileBlocks) return false;
  uint32_t lo = 0, hi = m.count;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    const UfsExtent &e = m.ext[mid];
    if (fileBlock < e.file) hi = mid;
    else if (fileBlock - e.file >= e.count) lo = mid + 1;
    else {
      uint64_t off = fileBlock - e.file, left = e.count - off, limit = m.fileBlocks - fileBlock;
      *lba = m.partFirst + e.part + off;
      *run = left < limit ? left : limit;
      return true;
    }
  }
  return false;
}

// Is [lba, lba + blocks) on LUN 0 entirely inside one extent and the readable root?
// Partition-order binary search; the second, independent check before any command.
static bool ufsExtentContains (const UfsExtentMap &m, uint64_t lba, uint64_t blocks)
{
  if (!m.bound || !blocks || lba < m.partFirst) return false;
  uint64_t rel = lba - m.partFirst;
  uint32_t lo = 0, hi = m.count;          // first entry whose part is > rel
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (m.ext[m.byPart[mid]].part <= rel) lo = mid + 1; else hi = mid;
  }
  if (!lo) return false;
  const UfsExtent &e = m.ext[m.byPart[lo - 1]];
  if (rel - e.part >= e.count || blocks > e.count - (rel - e.part)) return false;
  return e.file + (rel - e.part) + blocks <= m.fileBlocks;
}

// Translate a "virtual userdata" read: LBAs from partFirst on are file blocks. Calls
// read(lba, blocks, dst) for each physical run. GPT blocks below kExtentGptLimit pass
// through; everything else outside the file is refused. Unarmed: plain pass-through.
template <class Read>
static IOReturn ufsExtentRead (const UfsExtentMap &m, uint8_t lun, uint64_t lba, uint32_t blocks, uint8_t *dst, Read read)
{
  if (!m.armed) return read (lba, blocks, dst);
  if (lun != 0 || !blocks) return kIOReturnNotPermitted;
  if (lba < kExtentGptLimit && blocks <= kExtentGptLimit - lba) return read (lba, blocks, dst);
  if (!m.bound || lba < m.partFirst) return kIOReturnNotPermitted;
  uint64_t fileBlock = lba - m.partFirst;
  while (blocks) {
    uint64_t physical, run;
    if (!ufsExtentMapBlock (m, fileBlock, &physical, &run)) return kIOReturnNotPermitted;
    uint32_t n = run < blocks ? static_cast<uint32_t> (run) : blocks;
    if (!ufsExtentContains (m, physical, n)) return kIOReturnNotPermitted;
    IOReturn status = read (physical, n, dst);
    if (status != kIOReturnSuccess) return status;
    fileBlock += n;
    blocks -= n;
    dst += uint64_t (n) * 4096;
  }
  return kIOReturnSuccess;
}

// ---- N5: the Data store file (/chosen/unixnu-data-extents, same layout) ----------------------------
// A second map over the same partition. The only blocks the driver may ever write are inside it.

// Does [lba, lba + blocks) on LUN 0 touch any extent of m? Conservative: an unbound map, an empty
// range or a range below the partition counts as touching (callers refuse on true).
static inline bool ufsExtentIntersects (const UfsExtentMap &m, uint64_t lba, uint64_t blocks)
{
  if (!m.bound || !blocks || lba < m.partFirst || blocks > (1ULL << 40)) return true;
  uint64_t rel = lba - m.partFirst, end = rel + blocks;
  uint32_t lo = 0, hi = m.count;          // first entry whose part is >= end
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (m.ext[m.byPart[mid]].part < end) lo = mid + 1; else hi = mid;
  }
  if (!lo) return false;
  const UfsExtent &e = m.ext[m.byPart[lo - 1]];
  return e.part + e.count > rel;
}

// No extent of b may overlap one of a (both bound to the same partition).
static inline bool ufsExtentDisjoint (const UfsExtentMap &a, const UfsExtentMap &b)
{
  if (!a.bound || !b.bound || a.partFirst != b.partFirst) return false;
  for (uint32_t i = 0; i < b.count; ++i)
    if (ufsExtentIntersects (a, b.partFirst + b.ext[i].part, b.ext[i].count)) return false;
  return true;
}

// Write permission for one command: inside one extent of the data file, clear of the root file.
static inline bool ufsExtentWritable (const UfsExtentMap &data, const UfsExtentMap &root, uint64_t lba, uint64_t blocks)
{
  return ufsExtentContains (data, lba, blocks) && !ufsExtentIntersects (root, lba, blocks);
}
