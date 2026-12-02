#!/usr/bin/env python3
# Make b/ = a/ + the N5 log-file changes (pinned-file-log.patch). Run in the scratch dir holding a/ and b/.
from pathlib import Path


def sub(path, old, new, count=1):
    p = Path('b') / path
    s = p.read_text()
    n = s.count(old)
    if n != count:
        raise SystemExit(f'{path}: expected {count} of {old[:70]!r}, found {n}')
    p.write_text(s.replace(old, new))


# ---- NativeUfs.cpp: declarations ---------------------------------------------------------------
sub('NativeUfs.cpp', 'extern "C" { const char *volatile native_ufs_data_why = "no data extents"; }\n',
'''extern "C" { const char *volatile native_ufs_data_why = "no data extents"; }
// N5 log: the diagnostic log file (/chosen/unixnu-log-extents, nezha-log=N). gLogWritable is set once,
// by native_ufs_log_open; a log write must lie inside one extent of the log file, clear of the root
// file and (when bound) of the Data store file. gPanicIo: the panic path, no mutex (native_ufs_log_panic).
static UfsExtentMap gLogMap = { nullptr, nullptr, 0, 0, 0, 0, false, false };
static bool gLogWritable = false;
static volatile bool gPanicIo = false;
static volatile uint32_t gHostOwned = 0;
static const char *gLogWhy = "no log extents";
extern "C" { const char *volatile native_ufs_log_why = "no log extents"; }
static inline bool ufsLogWritable (uint64_t lba, uint64_t blocks)
{
  return gLogWritable && ufsExtentContains (gLogMap, lba, blocks) && !ufsExtentIntersects (gExtentMap, lba, blocks) &&
         !(gDataMap.bound && ufsExtentIntersects (gDataMap, lba, blocks));
}
''')

# ---- RootCommands.h: lock helpers, write permission, sync ---------------------------------------
sub('RootCommands.h', '// Read `blocks` (<= kDataMax / 4096) 4096-byte blocks of LUN `lun` starting at `lba` into dst.\n',
'''// N5 log: host ownership. Normally the mutex. In the panic path (gPanicIo) the other CPUs are stopped:
// no mutex is taken; a command another CPU left in flight gets 200 ms to finish, else nothing is sent.
// Returns 0 (refused), 1 (mutex held) or 2 (panic path).
static int hostLock (void)
{
  if (!gPanicIo) { IOLockLock (gHost.lock); gHostOwned = 1; return 1; }
  for (unsigned i = 0; i < 20000 && gHostOwned; ++i) IODelay (10);
  if (gHostOwned) return 0;
  gHostOwned = 1;
  return 2;
}
static void hostUnlock (int how)
{
  gHostOwned = 0;
  if (how == 1) IOLockUnlock (gHost.lock);
}

// Read `blocks` (<= kDataMax / 4096) 4096-byte blocks of LUN `lun` starting at `lba` into dst.
''')
sub('RootCommands.h', '''      (gExtentMap.armed ? !(gDataWritable && ufsExtentWritable (gDataMap, gExtentMap, lba, blocks))
                        : !hostInWindow (lba, blocks))) {
    return kIOReturnBadArgument;
  }
  IOLockLock (gHost.lock);
  gRootDiagnostic.lba = lba;
  memcpy (gHost.virt + kDataOffset, src, blocks * 4096U);''',
'''      (gExtentMap.armed ? !((gDataWritable && ufsExtentWritable (gDataMap, gExtentMap, lba, blocks)) ||
                            ufsLogWritable (lba, blocks))
                        : !hostInWindow (lba, blocks))) {
    return kIOReturnBadArgument;
  }
  int how = hostLock ();
  if (!how) return kIOReturnBusy;
  gRootDiagnostic.lba = lba;
  memcpy (gHost.virt + kDataOffset, src, blocks * 4096U);''')
sub('RootCommands.h', '''  IOReturn status = hostScsiDir (0, cdb, 10, 1, blocks * 4096U, 2000000, &scsi);
  IOLockUnlock (gHost.lock);''', '''  IOReturn status = hostScsiDir (0, cdb, 10, 1, blocks * 4096U, 2000000, &scsi);
  hostUnlock (how);''')
sub('RootCommands.h', '''  if (!gHost.ready || (!gStoreOpen && !gLogOpen && !gDataWritable)) return kIOReturnNotReady;
  IOLockLock (gHost.lock);
  uint8_t cdb[10] = { 0x35 };
  uint32_t scsi = 0;
  IOReturn status = hostScsiDir (0, cdb, 10, 0, 0, 10000000, &scsi);
  IOLockUnlock (gHost.lock);''', '''  if (!gHost.ready || (!gStoreOpen && !gLogOpen && !gDataWritable && !gLogWritable)) return kIOReturnNotReady;
  int how = hostLock ();
  if (!how) return kIOReturnBusy;
  uint8_t cdb[10] = { 0x35 };
  uint32_t scsi = 0;
  IOReturn status = hostScsiDir (0, cdb, 10, 0, 0, 10000000, &scsi);
  hostUnlock (how);''')
sub('RootCommands.h', '''  IOLockLock (gHost.lock);
  gRootDiagnostic.lba = lba;
  uint8_t cdb[10] = { 0x28,''', '''  int how = hostLock ();
  if (!how) return kIOReturnBusy;
  gRootDiagnostic.lba = lba;
  uint8_t cdb[10] = { 0x28,''')
sub('RootCommands.h', '''    memcpy (dst, gHost.virt + kDataOffset, blocks * 4096U);
  }
  IOLockUnlock (gHost.lock);''', '''    memcpy (dst, gHost.virt + kDataOffset, blocks * 4096U);
  }
  hostUnlock (how);''')

# ---- NativeUfs.cpp: log window in the pinned-file log ------------------------------------------
sub('NativeUfs.cpp', '''  const char *reason = "";
  int ok = 0;
  if (!logMode ()) reason = "off";''', '''  const char *reason = "";
  int ok = 0;
  if (gExtentMap.armed) {
    // Pinned-file root (N5): the window is the whole log file; window block N is file block N.
    uint32_t arg = 0;
    if (!PE_parse_boot_argn ("nezha-log", &arg, sizeof (arg)) || !arg) reason = "off (nezha-log)";
    else if (!gHost.ready) reason = "no host";
    else if (gLogRegionBlocks) reason = "already open";
    else if (!gLogMap.bound) reason = gLogWhy[0] ? gLogWhy : "log map not bound";
    else {
      gLogWritable = true;
      gLogRegionFirst = 0;
      gLogRegionBlocks = gLogMap.fileBlocks;
      if (firstLba) *firstLba = gLogMap.partFirst + gLogMap.ext[0].part;
      if (blocks) *blocks = gLogMap.fileBlocks;
      ok = 1;
    }
    if (why) *why = reason;
    return ok;
  }
  if (!logMode ()) reason = "off";''')
sub('NativeUfs.cpp', '''extern "C" int native_ufs_log_write (uint64_t rel, uint32_t blocks, const void *src)
{
  if (!gLogRegionBlocks || !src || !blocks || rel >= gLogRegionBlocks || blocks > gLogRegionBlocks - rel) return 0;
''', '''// Pinned-file log: window blocks are log-file blocks, translated run by run; each run is checked again
// (ufsLogWritable, then hostWrite4k) before its command.
static int logFileWrite (uint64_t rel, uint32_t blocks, const uint8_t *src)
{
  while (blocks) {
    uint64_t lba, run;
    if (!ufsExtentMapBlock (gLogMap, rel, &lba, &run)) return 0;
    uint32_t n = run < blocks ? static_cast<uint32_t> (run) : blocks;
    if (n > kDataMax / 4096) n = static_cast<uint32_t> (kDataMax / 4096);
    if (!ufsLogWritable (lba, n)) return 0;
    if (hostWrite4k (0, lba, n, src) != kIOReturnSuccess) return 0;
    src += n * 4096ULL;
    rel += n;
    blocks -= n;
  }
  return 1;
}

extern "C" int native_ufs_log_write (uint64_t rel, uint32_t blocks, const void *src)
{
  if (!gLogRegionBlocks || !src || !blocks || rel >= gLogRegionBlocks || blocks > gLogRegionBlocks - rel) return 0;
  if (gExtentMap.armed) return gLogWritable && logFileWrite (rel, blocks, static_cast<const uint8_t *> (src));
''')
sub('NativeUfs.cpp', 'extern "C" uint64_t native_ufs_export_blocks (void) { return gLogRegionBlocks ? kExportBlocks : 0; }',
    '''extern "C" uint64_t native_ufs_export_blocks (void) { return gLogRegionBlocks && !gExtentMap.armed ? kExportBlocks : 0; }

// N5 log: from now on host commands take no mutex (the panic path; other CPUs are stopped).
extern "C" void native_ufs_log_panic (void) { gPanicIo = true; }''')
sub('NativeUfs.cpp', '''  if (!gLogRegionBlocks || !src || !blocks || rel >= kExportBlocks || blocks > kExportBlocks - rel) return 0;''',
    '''  if (gExtentMap.armed || !gLogRegionBlocks || !src || !blocks || rel >= kExportBlocks || blocks > kExportBlocks - rel) return 0;''')

sub('NativeUfs.cpp', '''bool NativeUfs::start (IOService *provider)
{''', '''// N5 log: /chosen/unixnu-log-extents + unixnu-log-blocks (tools/root-extents.py --log). Only with a
// pinned-file root. Absent or invalid: no log (reason in native_ufs_log_why).
static void loadLogExtents (void)
{
  IORegistryEntry *chosen = IORegistryEntry::fromPath ("IODeviceTree:/chosen");
  if (!chosen) return;
  OSData *table = OSDynamicCast (OSData, chosen->getProperty ("unixnu-log-extents"));
  OSData *count = OSDynamicCast (OSData, chosen->getProperty ("unixnu-log-blocks"));
  if (table || count) {
    uint64_t blocks = 0;
    uint32_t n = table ? table->getLength () / 24 : 0;
    if (!table || !count || count->getLength () != 8 || !n || table->getLength () % 24 || n > 4096) {
      gLogWhy = "log extent properties";
    } else {
      memcpy (&blocks, count->getBytesNoCopy (), 8);
      gLogMap.ext = static_cast<UfsExtent *> (IOMalloc (sizeof (UfsExtent) * n));
      gLogMap.byPart = static_cast<uint16_t *> (IOMalloc (sizeof (uint16_t) * n));
      if (!gLogMap.ext || !gLogMap.byPart) gLogWhy = "log extent allocation";
      else {
        const char *refused = ufsExtentLoad (gLogMap, static_cast<const uint64_t *> (table->getBytesNoCopy ()),
                                             table->getLength () / 8, blocks);
        gLogWhy = refused ? refused : "log map not bound";
      }
    }
  }
  native_ufs_log_why = gLogWhy;
  chosen->release ();
}

bool NativeUfs::start (IOService *provider)
{''')
sub('NativeUfs.cpp', '  if (extents > 0) loadDataExtents ();\n', '  if (extents > 0) loadDataExtents ();\n  if (extents > 0) loadLogExtents ();\n')

# ---- RootLayout.h: bind the log map --------------------------------------------------------------
sub('RootLayout.h', '''      if (data) { gDataMap.bound = false; gDataWhy = data; } else gDataWhy = "";
      native_ufs_data_why = gDataWhy;
    }''', '''      if (data) { gDataMap.bound = false; gDataWhy = data; } else gDataWhy = "";
      native_ufs_data_why = gDataWhy;
    }
    // N5 log: the log file. A bad map only turns the log off.
    if (gLogMap.armed) {
      const char *log = ufsExtentBind (gLogMap, layout->userdataFirst, layout->userdataLast);
      if (!log && !ufsExtentDisjoint (gExtentMap, gLogMap)) log = "log file overlaps the root file";
      if (!log && gDataMap.bound && !ufsExtentDisjoint (gDataMap, gLogMap)) log = "log file overlaps the data file";
      if (log) { gLogMap.bound = false; gLogWhy = log; } else gLogWhy = "";
      native_ufs_log_why = gLogWhy;
    }''')
print('edited')
