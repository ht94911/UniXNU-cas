#!/usr/bin/env python3
"""Replace only NezhaPinnedBootDxe using existing Mu GenFv/GenSec/GenFfs/LZMA tools.

Computer only. Extract baseline modules from the actual accepted FD, never from
potentially newer build-cache binaries. Require a byte-identical FV roundtrip
before replacing the module. Preserve all other modules and the SEC exactly.
"""
# Reused from the project tools/ios27-darwinboot-fd.py; only the fixed
# 057 baseline identity and the replaced module are GPU-specific.
import argparse
import hashlib
import json
import lzma
import re
import struct
import subprocess
import uuid
from pathlib import Path

READER = 'e2e8192d-e617-4e5a-90d0-c10f003386bb'
COMPACT = '51ae0a65-2338-47b5-9e10-c72e278e8c09'
SEC = 'dc337caf-861b-45b7-aab6-8b7f019043ec'
BASE_SHA = '61b86bcebf1f913a2e13c5a68030ce5f43f3b7444c47ef66c256fb200018a901'


def sha(data):
    return hashlib.sha256(data).hexdigest()


def ffs(data, guid):
    hits = []
    for match in re.finditer(re.escape(uuid.UUID(guid).bytes_le), data):
        at = match.start()
        header = data[at:at + 24]
        if len(header) != 24:
            continue
        size = int.from_bytes(header[20:23], 'little')
        if (at % 8 == 0 and 24 <= size <= len(data) - at
                and (sum(header) - header[17] - header[23]) & 255 == 0):
            hits.append(data[at:at + size])
    assert len(hits) == 1, (guid, len(hits))
    return hits[0]


def sections(data, at=0):
    while at + 4 <= len(data):
        size = int.from_bytes(data[at:at + 3], 'little')
        assert 4 <= size <= len(data) - at
        yield data[at + 3], data[at:at + size]
        at = (at + size + 3) & ~3


def inner_fv(fd):
    guided = next(s for kind, s in sections(ffs(fd, COMPACT), 24) if kind == 2)
    offset = struct.unpack_from('<H', guided, 20)[0]
    raw = lzma.decompress(guided[offset:])
    fv = next(s[4:] for kind, s in sections(raw) if kind == 0x17)
    assert fv[40:44] == b'_FVH'
    return fv


def pe(module):
    return next(s[4:] for kind, s in sections(module, 24) if kind == 0x10)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--fd', type=Path, required=True)
    ap.add_argument('--uefi', type=Path, required=True)
    ap.add_argument('--new-ffs', type=Path, required=True)
    ap.add_argument('--out', type=Path, required=True)
    args = ap.parse_args()
    original = args.fd.read_bytes()
    assert sha(original) == BASE_SHA and len(original) == 0x800000
    assert not args.out.exists(), 'Use a fresh output directory'
    args.out.mkdir(parents=True)
    oldfv = inner_fv(original)
    baseline = args.uefi / 'Build/nezhaPkg/DEBUG_CLANGPDB/FV'
    tools = args.uefi / 'Mu_Basecore/BaseTools/Source/C/bin'
    commands = []

    def run(tool, *params):
        cmd = [str(tools / tool), *map(str, params)]
        commands.append(cmd)
        subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)

    def state7(path):
        # GenFv applies FV erase polarity and mutates input FFS state in place.
        data = bytearray(path.read_bytes())
        data[23] = 7  # HEADER_CONSTRUCTION | HEADER_VALID | DATA_VALID
        path.write_bytes(data)

    main_inf = (baseline / 'FVMAIN.inf').read_text()
    modules = {}
    inputs = []
    for source in re.findall(r'(?m)^(?:EFI_FILE_NAME|EFI_FV_EXT_HEADER_FILE_NAME)\s*=\s*(.+)$', main_inf):
        p = Path(source.strip())
        dest = args.out / 'inputs' / p.relative_to(baseline)
        dest.parent.mkdir(parents=True, exist_ok=True)
        if p.suffix.lower() == '.ffs' and not p.parent.name.endswith('FVMAIN'):
            guid = p.name[:36].lower()
            data = ffs(oldfv, guid)
            modules[guid] = (data, dest)
        else:
            data = p.read_bytes()  # FV extension header/its metadata pad file.
        dest.write_bytes(data)
        if p.suffix.lower() == '.ffs':
            inputs.append(dest)
        main_inf = main_inf.replace(str(p), str(dest))
    inf = args.out / 'main.inf'
    inf.write_text(main_inf)
    for p in inputs:
        state7(p)
    run('GenFv', '-i', inf, '-o', args.out / 'baseline.fv')
    assert (args.out / 'baseline.fv').read_bytes() == oldfv, 'Baseline roundtrip mismatch'

    newmodule = args.new_ffs.read_bytes()
    assert newmodule[:16] == uuid.UUID(READER).bytes_le
    assert pe(newmodule)[:2] == b'MZ'
    modules[READER][1].write_bytes(newmodule)
    for p in inputs:
        state7(p)
    fixedfv = args.out / 'fixed.fv'
    run('GenFv', '-i', inf, '-o', fixedfv)
    fixed = fixedfv.read_bytes()
    for guid, (data, _) in modules.items():
        if guid != READER:
            assert ffs(fixed, guid) == data, ('Unexpected module change', guid)
    assert pe(ffs(fixed, READER)) == pe(newmodule)

    fvsec, aligned, compressed, guided, compact = [args.out / name for name in
        ('main.fv.sec', 'main.aligned.sec', 'main.lzma', 'main.guided', 'main.ffs')]
    run('GenSec', '-s', 'EFI_SECTION_FIRMWARE_VOLUME_IMAGE', '-o', fvsec, fixedfv)
    run('GenSec', '--sectionalign', '8', '-o', aligned, fvsec)
    run('LzmaCompress', '-e', '-o', compressed, aligned)
    run('GenSec', '-s', 'EFI_SECTION_GUID_DEFINED', '-g',
        'EE4E5898-3914-4259-9D6E-DC7BD79403CF', '-r', 'PROCESSING_REQUIRED', '-o', guided, compressed)
    run('GenFfs', '-t', 'EFI_FV_FILETYPE_FIRMWARE_VOLUME_IMAGE', '-g', COMPACT,
        '-o', compact, '-i', guided)
    outer = (baseline / 'FVMAIN_COMPACT.inf').read_text()
    oldsec = ffs(original, SEC)
    sec = args.out / 'original-sec.ffs'
    sec.write_bytes(oldsec)
    state7(sec)
    state7(compact)
    for source in re.findall(r'(?m)^EFI_FILE_NAME\s*=\s*(.+)$', outer):
        dest = sec if Path(source).name[:36].lower() == SEC else compact
        outer = outer.replace(source, str(dest))
    outer_inf = args.out / 'outer.inf'
    outer_inf.write_text(outer)
    result = args.out / 'SILICIUM_UEFI.fd'
    run('GenFv', '-i', outer_inf, '-o', result)
    fd = result.read_bytes()
    assert len(fd) == len(original) and inner_fv(fd) == fixed
    assert ffs(fd, SEC) == oldsec
    extracted = pe(ffs(inner_fv(fd), READER))
    (args.out / 'actual-new-FD-NezhaPinnedBootDxe.efi').write_bytes(extracted)
    report = dict(baseline_fd_sha256=sha(original), new_fd_sha256=sha(fd),
        baseline_fv_roundtrip_byte_identical=True, SEC_byte_identical=True,
        unchanged_other_main_modules=len(modules) - 1,
        old_NezhaPinnedBootDxe_sha256=sha(pe(ffs(oldfv, READER))),
        new_NezhaPinnedBootDxe_sha256=sha(extracted), new_module_matches_compiled=True,
        new_ffs_input=str(args.new_ffs), commands=commands, phone_operations=False)
    (args.out / 'replacement-audit.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps({k: v for k, v in report.items() if k != 'commands'}, indent=2))


if __name__ == '__main__':
    main()
