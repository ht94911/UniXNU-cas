#!/usr/bin/env python3
"""Pack the nezha boot image for `fastboot boot`.

Android boot image header v4, kernel only (no ramdisk, empty cmdline). ABL keeps using
the phone's own vendor_boot, dtbo and init_boot. The kernel is an uncompressed arm64
Image:

    [NezhaBootShim][pad 4 KiB][UEFI FD][pad 4 KiB][FAT payload]

NezhaBootShim (uefi-nezha Platforms/Xiaomi/nezhaPkg/BootShim) reads its parameter
block at offset 0x40 ("NZSHIM01", FD offset, payload offset, payload size).
Without --payload a minimal FAT with EFI/UniXNU/unixnu.toml (reset/shutdown) is built.
The image is unpacked again and compared with its inputs.
"""
import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

PAGE = 4096
FD_SIZE = 0x800000
KERNEL_WINDOW = 0x10000000  # NEZHA_KERNEL_SIZE: Image must fit the reserved window
HDR_V4 = 1584

MINIMAL_TOML = """version = 1

[boot]
timeout = 30
default = "android"

[ui]
title = "nezha N1"

[[entry]]
id = "android"
title = "Reboot to Android"
type = "action"
action = "reset"

[[entry]]
id = "off"
title = "Power off"
type = "action"
action = "shutdown"
"""


def tool(name, toolchain):
    for base in (toolchain, '/opt/unixnu-linux/bin', '/usr/bin', '/usr/lib/llvm-18/bin'):
        if base and Path(base, name).exists():
            return str(Path(base, name))
    found = shutil.which(name)
    if not found:
        raise SystemExit(f'{name} not found')
    return found


def build_shim(source, include, scratch, toolchain):
    obj, binary = scratch / 'shim.o', scratch / 'shim.bin'
    subprocess.run([tool('clang', toolchain), '--target=aarch64-none-elf', '-c', f'-I{include}', str(source),
                    '-o', str(obj)], check=True)
    relocs = subprocess.run([tool('llvm-readelf', toolchain), '-r', str(obj)], check=True,
                            capture_output=True, text=True).stdout
    if 'R_AARCH64' in relocs:
        raise SystemExit('BootShim has relocations; it must be position independent')
    subprocess.run([tool('llvm-objcopy', toolchain), '-O', 'binary', '-j', '.text', str(obj), str(binary)], check=True)
    shim = binary.read_bytes()
    if shim[56:60] != b'ARM\x64' or shim[0x40:0x48] != b'NZSHIM01':
        raise SystemExit('BootShim header or parameter block missing')
    return shim


def build_payload(scratch, toml_text):
    img = scratch / 'payload.img'
    cfg = scratch / 'unixnu.toml'
    cfg.write_text(toml_text)
    with open(img, 'wb') as f:
        f.truncate(4 * 1024 * 1024)
    subprocess.run(['mformat', '-i', str(img), '-v', 'NEZHA_N1', '::'], check=True)
    subprocess.run(['mmd', '-i', str(img), '::/EFI', '::/EFI/UniXNU'], check=True)
    subprocess.run(['mcopy', '-i', str(img), str(cfg), '::/EFI/UniXNU/unixnu.toml'], check=True)
    return img.read_bytes()


def pad(data, align=PAGE):
    return data + b'\0' * (-len(data) % align)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--uefi', required=True, type=Path, help='uefi-nezha checkout')
    ap.add_argument('--fd', required=True, type=Path)
    ap.add_argument('--payload', type=Path, help='FAT payload (default: minimal N1 menu)')
    ap.add_argument('--toolchain', default=os.environ.get('UNIXNU_CLANG_BIN'))
    ap.add_argument('--out', required=True, type=Path)
    a = ap.parse_args()

    pkg = a.uefi / 'Platforms/Xiaomi/nezhaPkg'
    fd = a.fd.read_bytes()
    if len(fd) != FD_SIZE:
        raise SystemExit(f'FD is {len(fd):#x} bytes, expected {FD_SIZE:#x}')
    with tempfile.TemporaryDirectory(prefix='nezha-bootimg-') as name:
        scratch = Path(name)
        shim = build_shim(pkg / 'BootShim/NezhaBootShim.S', pkg / 'Include', scratch, a.toolchain)
        payload = a.payload.read_bytes() if a.payload else build_payload(scratch, MINIMAL_TOML)
    if len(payload) % 512 or payload[510:512] != b'\x55\xaa':
        raise SystemExit('payload is not a FAT image of whole sectors')

    head = pad(shim)
    fd_off = len(head)
    payload_off = fd_off + FD_SIZE
    image = bytearray(head + fd + payload)
    if len(image) > KERNEL_WINDOW:
        raise SystemExit(f'Image {len(image):#x} bytes exceeds the {KERNEL_WINDOW:#x} kernel window')
    struct.pack_into('<Q', image, 16, len(image))
    struct.pack_into('<QQQ', image, 0x48, fd_off, payload_off, len(payload))

    hdr = struct.pack('<8sIIII4II1536sI', b'ANDROID!', len(image), 0, 0, HDR_V4, 0, 0, 0, 0, 4, b'', 0)
    assert len(hdr) == HDR_V4
    out = pad(hdr) + pad(bytes(image))
    a.out.parent.mkdir(parents=True, exist_ok=True)
    a.out.write_bytes(out)

    # Round trip.
    data = a.out.read_bytes()
    ksize, rsize, osv, hsize = struct.unpack_from('<IIII', data, 8)
    version = struct.unpack_from('<I', data, 40)[0]
    k = data[PAGE:PAGE + ksize]
    assert data[:8] == b'ANDROID!' and version == 4 and hsize == HDR_V4 and rsize == 0
    assert k == bytes(image) and k[fd_off:fd_off + FD_SIZE] == fd and k[payload_off:] == payload
    print(f'image   {a.out} {len(data)} bytes sha256 {hashlib.sha256(data).hexdigest()}')
    print(f'kernel  {ksize:#x} bytes: shim {len(shim)} B, FD at {fd_off:#x}, payload at {payload_off:#x} ({len(payload)} B)')


if __name__ == '__main__':
    main()
