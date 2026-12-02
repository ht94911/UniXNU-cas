#!/usr/bin/env python3
"""Check the local 24A446 allocation contract and PNG writes to fresh zero pages.

Original Apple code stays in the supplied private directory. The pixel checks
execute the host's libpng, not ImageIO; target latency and ImageIO acceptance
still require the candidate's device run.
"""
import argparse
import ctypes as ct
import ctypes.util
import hashlib
import json
import mmap
from pathlib import Path
import struct
import tomllib
import zlib


FIXUP = ("dyld_shared_cache_arm64e.01,74edb9c,"
         "e00317aae1031baacf292194a0296c1e,"
         "e00317aae1031baa1f2003d5a0296c1e")


def digest(data):
    return hashlib.sha256(data).hexdigest()


def chunk(kind, body):
    return (struct.pack(">I", len(body)) + kind + body +
            struct.pack(">I", zlib.crc32(kind + body)))


def png_fixture(width, height, colour, interlaced):
    channels = {0: 1, 2: 3, 3: 1, 6: 4}[colour]
    pixels = bytearray()
    expected = bytearray()
    palette = bytes([0, 17, 39, 83, 91, 109, 133, 155, 177, 231, 241, 251])
    alpha = bytes([0, 63, 171, 255])
    for y in range(height):
        for x in range(width):
            red, green, blue = (x * 19 + y * 7) & 255, (x * 3 + y * 23) & 255, (x ^ y) & 255
            if colour == 0:
                pixels.append(red)
                expected.extend((red, red, red, 255))
            elif colour == 2:
                pixels.extend((red, green, blue))
                expected.extend((red, green, blue, 255))
            elif colour == 3:
                index = (x + y) & 3
                pixels.append(index)
                expected.extend(palette[index * 3:index * 3 + 3])
                expected.append(alpha[index])
            else:
                opacity = (x * 11 + y * 5) & 255
                pixels.extend((red, green, blue, opacity))
                expected.extend((red, green, blue, opacity))
    passes = ([(0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8),
               (2, 0, 4, 4), (0, 2, 2, 4), (1, 0, 2, 2),
               (0, 1, 1, 2)] if interlaced else [(0, 0, 1, 1)])
    raw = bytearray()
    for x0, y0, dx, dy in passes:
        if x0 >= width or y0 >= height:
            continue
        for y in range(y0, height, dy):
            raw.append(0)  # Independent PNG filter None.
            for x in range(x0, width, dx):
                at = (y * width + x) * channels
                raw.extend(pixels[at:at + channels])
    data = b"\x89PNG\r\n\x1a\n"
    data += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, colour, 0, 0, interlaced))
    if colour == 3:
        data += chunk(b"PLTE", palette) + chunk(b"tRNS", alpha)
    data += chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")
    return data, bytes(expected)


class PNGImage(ct.Structure):
    _fields_ = [("opaque", ct.c_void_p), ("version", ct.c_uint32),
                ("width", ct.c_uint32), ("height", ct.c_uint32),
                ("format", ct.c_uint32), ("flags", ct.c_uint32),
                ("colormap_entries", ct.c_uint32), ("warning_or_error", ct.c_uint32),
                ("message", ct.c_char * 64)]


def pixel_checks():
    library = ctypes.util.find_library("png16")
    assert library, "The existing host libpng16 is required"
    png = ct.CDLL(library)
    png.png_image_begin_read_from_memory.argtypes = [ct.POINTER(PNGImage), ct.c_void_p, ct.c_size_t]
    png.png_image_begin_read_from_memory.restype = ct.c_int
    png.png_image_finish_read.argtypes = [ct.POINTER(PNGImage), ct.c_void_p, ct.c_void_p, ct.c_int32, ct.c_void_p]
    png.png_image_finish_read.restype = ct.c_int
    png.png_image_free.argtypes = [ct.POINTER(PNGImage)]
    rows = []
    for width, height in [(1, 1), (17, 19), (63, 31), (1200, 2608)]:
        for colour in [0, 2, 3, 6]:
            for interlace in [0, 1]:
                encoded, expected = png_fixture(width, height, colour, interlace)
                # Nontrivial padding checks bytes the decoder does not write.
                stride = (width * 4 + 63) & ~63
                size = stride * height
                outputs = []
                for explicit_clear in [True, False]:
                    image = PNGImage(version=1)
                    source = ct.create_string_buffer(encoded)
                    assert png.png_image_begin_read_from_memory(ct.byref(image), source, len(encoded)), image.message
                    assert (image.width, image.height) == (width, height)
                    image.format = 3  # PNG_FORMAT_RGBA: colour | alpha, 8-bit.
                    rounded = (size + mmap.PAGESIZE - 1) & -mmap.PAGESIZE
                    with mmap.mmap(-1, rounded + mmap.PAGESIZE,
                                   flags=mmap.MAP_ANONYMOUS | mmap.MAP_SHARED,
                                   prot=mmap.PROT_READ | mmap.PROT_WRITE) as allocation:
                        assert allocation[:size] == bytes(size), "Fresh anonymous mappings must read as zero"
                        array = (ct.c_ubyte * (rounded + mmap.PAGESIZE)).from_buffer(allocation)
                        address = ct.addressof(array)
                        if explicit_clear:
                            ct.memset(address, 0, size)
                        # A sentinel on the extra page catches writes past the allocation.
                        ct.memset(address + rounded, 0xA5, mmap.PAGESIZE)
                        assert png.png_image_finish_read(ct.byref(image), None, address, stride, None), image.message
                        result = bytes(allocation[:size])
                        assert allocation[rounded:] == bytes([0xA5]) * mmap.PAGESIZE
                        png.png_image_free(ct.byref(image))
                        del array
                    tight = b"".join(result[y * stride:y * stride + width * 4] for y in range(height))
                    assert tight == expected, (width, height, colour, interlace)
                    assert all(result[y * stride + width * 4:(y + 1) * stride] ==
                               bytes(stride - width * 4) for y in range(height))
                    outputs.append(result)
                assert outputs[0] == outputs[1]
                rows.append(dict(width=width, height=height, colour_type=colour,
                                 adam7=bool(interlace), output_sha256=digest(outputs[0]),
                                 equal=True, padding_zero=True))
    return dict(library=library, cases=len(rows), rows=rows,
                executes_Apple_ImageIO=False, measures_device_performance=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--original", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()
    assert not args.out.exists(), "Keep previous qualification results"
    board = Path(__file__).resolve().parents[1] / "board.toml"
    fixups = tomllib.loads(board.read_text())["payload"]["text_fixups"]
    assert FIXUP in fixups, "Keep the original verified PNG fixup enabled"
    assert len(fixups) == len(set(fixups)), "Text fixup entries must be unique"
    required = {
        "0x1878ed810.bin": "8e12469ae5018017f0bff5bc3a59beb46dc176dabf08d84dd8abeccaf8b21f89",
        "0x187906c58.bin": "b76fcaf26cc791859b8ad792280fa650647f63e3d8897c6049d2391126929539",
    }
    for name, expected in required.items():
        assert digest((args.original / name).read_bytes()) == expected, name
    caller = (args.original / "0x1878ed810.bin").read_bytes()
    start = 0x1878ED810
    before, after = [bytes.fromhex(value) for value in FIXUP.split(",")[2:]]
    at = 0x1878EDB9C - start
    assert caller[at:at + 16] == before
    assert before[:8] == after[:8] and before[12:] == after[12:]
    assert after[8:12] == bytes.fromhex("1f2003d5")
    # Exact producer: the return from ImageIO_Malloc is checked, put in x23,
    # and passed with rowBytes*rows to the clear. No reused buffer path joins it.
    words = {start + n: struct.unpack_from("<I", caller, n)[0] for n in range(0, len(caller), 4)}
    assert words[0x1878EDB78] == 0x52800005  # w5=0, no file/line diagnostics.
    assert words[0x1878EDB7C] == 0x94006437  # BL exact allocator.
    assert words[0x1878EDB80] == 0xB4001020  # CBZ allocation failure.
    assert words[0x1878EDB84] == 0xAA0003F7  # x23=x0 fresh allocation.
    alloc = (args.original / "0x187906c58.bin").read_bytes()
    word = lambda va: struct.unpack_from("<I", alloc, va - 0x187906C58)[0]
    assert word(0x187906CC8) == 0xD2800000  # NULL requested address.
    assert word(0x187906CD0) == 0x52800062  # PROT_READ|PROT_WRITE.
    assert word(0x187906CD4) == 0x52820023  # MAP_ANON|MAP_SHARED =0x1001.
    assert word(0x187906CE4) == 0x9420D147  # BL original mmap stub.
    assert word(0x187906CF0) == 0xAA0003F7  # keep fresh result in x23.
    # These follow-up calls label/charge the allocation and protect a trailing
    # page; none initializes or imports image pixel contents. The exact original
    # source audit is stored beside the qualification, not encoded as a mock.
    result = dict(passed=True, fixup=FIXUP, original_functions=required,
                  only_changed_instruction="PNG fresh-mapping clear BL -> NOP",
                  fresh_mapping_zero_fill_is_required=True,
                  decoder_and_allocator_instructions_unchanged=True,
                  pixel_checks=pixel_checks(), phone_operations=False,
                  ImageIO_runtime_qualification=False,
                  hardware_improvement_verified=False)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(dict(passed=True, pixel_cases=result["pixel_checks"]["cases"],
                          ImageIO_runtime_qualification=False,
                          hardware_improvement_verified=False), indent=2))


if __name__ == "__main__":
    main()
