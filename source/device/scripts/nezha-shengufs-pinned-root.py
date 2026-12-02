#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage ShengUfs with the nezha pinned-file root in the generated tree (N3).

Adds package/ShengUfs/RootExtents.h and applies pinned-file-root.patch (extent map from
/chosen/unixnu-root-extents, read-only, SM8850 hibernate exit and MCQ refusal) to a copy;
the module checkout stays untouched. Run before component:ShengUfs in [kernel] archives.
"""
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
KIT = ROOT / 'kits/nezha/ShengUfs'
LINK = ROOT / 'drivers/ShengUfs'
OUTPUT = ROOT / 'build/nezha-shengufs'

if not LINK.is_symlink():
    raise SystemExit('drivers/ShengUfs must be the generated-tree module symlink')
if LINK.resolve() == OUTPUT.resolve():
    raise SystemExit(0)
source = LINK.resolve()
if OUTPUT.exists():
    shutil.rmtree(OUTPUT)
shutil.copytree(source, OUTPUT, ignore=shutil.ignore_patterns('.git', 'build', '__pycache__'))
shutil.copyfile(KIT / 'RootExtents.h', OUTPUT / 'RootExtents.h')
# N3 root map, then the N5 Data store file and log file (the only writable blocks: pinned-file-data.patch,
# pinned-file-log.patch).
for name in ("pinned-file-root.patch", "pinned-file-data.patch", "pinned-file-log.patch", "pinned-file-data-stats.patch"):
    for flags in (["--dry-run"], []):
        subprocess.run(["patch", "-p1", "--forward", "--batch", *flags, "-i", str(KIT / name)], cwd=OUTPUT, check=True)
LINK.unlink()
LINK.symlink_to(OUTPUT, target_is_directory=True)
print('nezha ShengUfs: pinned-file root staged from', source)
