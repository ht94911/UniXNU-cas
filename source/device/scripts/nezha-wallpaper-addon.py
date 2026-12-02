#!/usr/bin/env python3
"""Phone-identity wallpaper addon for nezha (tools/n3-payload.sh --phone-ui), from the OS window of the pinned root image.

  nezha-wallpaper-addon.py [--root IMG] [--merge BASE.ngpu] OUTPUT.ngpu

Runs on Linux: the OS volume is read with pyfsapfs (libfsapfs-python) and the HEIC layers are decoded with pillow-heif, so it needs
the venv /home/hua/nezha-work/tmp/apfsvenv (pip install libfsapfs-python pillow pillow-heif). The output is Apple-derived: keep it in
private/, never in Git.

Files (all below /private/var/ngpu, mounted by the kernel with sheng-gpu-addon=1):
- wallpaperdefaults/Wallpapers~iphone.plist and wallpapercollection/Collections~iphone.plist: copies of the ~ipad files under the
  phone names (UniXNU-myron myron-next scripts/make-wallpaper-overlay.py; make-gpu-addon.py --wallpaper-defaults/
  --wallpaper-collections layout).
- wallpaperdefaults/DefaultWallpapers~iphone.plist: Bokeh Multicolored (5010, collection D4894D14), not the ~ipad copy. The phone
  idiom does not load the ~ipad collection bundles, and the iPad default 7570 lives only in iPadOS_17~ipad.wallpaperCollection:
  PosterBoard then made the lock poster from descriptor 400 "Solid Black" (n5-metal-018, PosterBoard store read from data.img).
  Bokeh is the collection the OS marks supportedDeviceClasses ["iPhone"]; its wallpapers are procedural (no HEIC layers).
- wallpaper/{index.xml,assetManifest.caml,main.caml,J120.png,J120-Dark.png}: the default wallpaper 7570 animation with PNG layers in
  place of its HEIC ones (upstream UniXNU scripts/make-wallpaper-overlay.py, myron f477f79; sips replaced by pillow-heif, same EDGE).
--merge BASE.ngpu keeps every file of an existing addon (for example the Metal plugin addon of make-gpu-addon.py) and adds these.
Addon format "NGPUADD2" as make-gpu-addon.py (UniXNU-myron)."""
import io
import plistlib
import struct
import sys
import zlib
from pathlib import Path

import pyfsapfs
import pillow_heif
from PIL import Image

ROOT_IMG = '/home/hua/nezha-work/private/root/userdata-root.img'
# SHNGROOT window "OS" at 1 MiB (userdata-root.json); its GPT puts the APFS container at 0x4400 inside it.
OS_CONTAINER = 0x100000 + 0x4400
OS_VOLUME_UUID = '04769d26-2ca0-4825-b443-e2e5f88300f2'
SYS = '/Library/Wallpaper'
PAIRS = {
    'wallpapercollection/Collections~iphone.plist': SYS + '/Collections/Collections~ipad.plist',
    'wallpaperdefaults/Wallpapers~iphone.plist': SYS + '/Wallpapers~ipad.plist',
}
PHONE_DEFAULT = {'wallpaperIdentifier': 5010, 'collectionIdentifier': 'D4894D14-DB0F-4D04-AB02-07C39C5E5466'}
PHONE_DEFAULT_COLLECTION = SYS + '/Collections/Bokeh.wallpaperCollection/WallpaperCollection.plist'
ANIMATION = (SYS + '/Collections/iPadOS_17~ipad.wallpaperCollection/Wallpapers/7570.iPadOS_17_Flat-1024w-1366h@2x~ipad.wallpaper/'
             '7570.iPadOS_17_Flat_Background-1024w-1366h@2x~ipad.ca')
IMAGES = ('J120', 'J120-Dark')
EDGE = 2732


class Window:
    def __init__(self, path, offset):
        self.f, self.offset, self.pos = open(path, 'rb'), offset, 0
        self.f.seek(0, 2)
        self.size = self.f.tell() - offset

    def read(self, n=-1):
        self.f.seek(self.offset + self.pos)
        data = self.f.read(n) if n is not None and n >= 0 else self.f.read()
        self.pos += len(data)
        return data

    def seek(self, offset, whence=0):
        self.pos = offset if whence == 0 else self.pos + offset if whence == 1 else self.size + offset
        return self.pos

    def tell(self):
        return self.pos

    def get_size(self):
        return self.size


def pad(data):
    return data + bytes(-len(data) % 8)


def read_addon(path):
    blob = Path(path).read_bytes()
    if blob[:8] != b'NGPUADD2':
        sys.exit(f'{path}: not an NGPUADD2 addon')
    count, _, total = struct.unpack_from('<IIQ', blob, 8)
    if total != len(blob):
        sys.exit(f'{path}: size mismatch')
    at, files = 24, []
    for _ in range(count):
        name_bytes, mode, size, packed = struct.unpack_from('<IIQQ', blob, at)
        at += 24
        name = blob[at:at + name_bytes - 1].decode()
        at += name_bytes + (-name_bytes % 8)
        data = zlib.decompress(blob[at:at + packed])
        assert len(data) == size
        at += packed + (-packed % 8)
        files.append((name, mode, data))
    return files


def main():
    args = sys.argv[1:]
    root, merge = ROOT_IMG, None
    while args and args[0].startswith('--'):
        if args[0] == '--root':
            root = args[1]
        elif args[0] == '--merge':
            merge = args[1]
        else:
            sys.exit(__doc__)
        del args[:2]
    if len(args) != 1:
        sys.exit(__doc__)
    output = Path(args[0])
    if output.exists():
        sys.exit('Refuse to overwrite ' + str(output))
    container = pyfsapfs.container()
    container.open_file_object(Window(root, OS_CONTAINER))
    volume = container.get_volume(0)
    if str(volume.identifier).lower() != OS_VOLUME_UUID:
        sys.exit(f'Unexpected OS volume {volume.identifier}')

    def read(path):
        entry = volume.get_file_entry_by_path(path)
        if entry is None:
            sys.exit('Missing ' + path)
        return entry.read_buffer(entry.size)

    files = read_addon(merge) if merge else []
    ours = []
    for dest, src in PAIRS.items():
        ours.append((dest, 0o644, read(src)))
    collection = plistlib.loads(read(PHONE_DEFAULT_COLLECTION))
    if (collection.get('identifier') != PHONE_DEFAULT['collectionIdentifier'] or
            PHONE_DEFAULT['wallpaperIdentifier'] not in collection.get('order', ())):
        sys.exit('The Bokeh collection does not hold the phone default wallpaper')
    ours.append(('wallpaperdefaults/DefaultWallpapers~iphone.plist', 0o644,
                 plistlib.dumps({'default': PHONE_DEFAULT}, fmt=plistlib.FMT_BINARY)))
    for name in ('index.xml', 'assetManifest.caml'):
        ours.append(('wallpaper/' + name, 0o644, read(ANIMATION + '/' + name)))
    main_caml = read(ANIMATION + '/main.caml').decode()
    pillow_heif.register_heif_opener()
    for image in IMAGES:
        main_caml = main_caml.replace(f'"/assets/{image}.HEIC"', f'"/{image}.png"').replace(f'"assets/{image}.HEIC"', f'"{image}.png"')
        picture = Image.open(io.BytesIO(read(ANIMATION + f'/assets/{image}.HEIC')))
        picture.thumbnail((EDGE, EDGE), Image.LANCZOS)
        png = io.BytesIO()
        picture.save(png, 'PNG', optimize=True)
        ours.append((f'wallpaper/{image}.png', 0o644, png.getvalue()))
    if '.HEIC"/>' in main_caml:
        sys.exit('main.caml still points at a HEIC image')
    ours.append(('wallpaper/main.caml', 0o644, main_caml.encode()))
    names = {name for name, _, _ in ours}
    files = [f for f in files if f[0] not in names] + ours
    body = b''
    for name, mode, data in files:
        encoded = name.encode() + b'\0'
        if len(encoded) > 160 or '..' in name.split('/') or name.startswith('/'):
            sys.exit('Bad addon path ' + name)
        packed = zlib.compress(data, 9)
        body += struct.pack('<IIQQ', len(encoded), mode, len(data), len(packed)) + pad(encoded) + pad(packed)
    blob = b'NGPUADD2' + struct.pack('<IIQ', len(files), 0, 24 + len(body)) + body
    output.write_bytes(blob)
    for name, mode, data in files:
        print(f'{mode:o} {len(data):>10} {name}')
    print(f'{output}: {len(files)} files, {len(blob)} bytes')


if __name__ == '__main__':
    main()
