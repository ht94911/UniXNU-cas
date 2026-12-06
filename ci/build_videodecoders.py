#!/usr/bin/env python3
"""Build iOS 27 arm64e VideoToolbox plugins (AVD.videodecoder_ps, HEVCH8.videodecoder) & nezha-iris-test."""
import hashlib
import json
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src"
OUT = ROOT / "out"
OUT.mkdir(parents=True, exist_ok=True)


def run(cmd):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    return subprocess.check_output([str(c) for c in cmd], text=True).strip()


def sha256(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def main():
    sdk = run(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"])
    common = [
        "xcrun", "clang",
        "-target", "arm64e-apple-ios17.0",
        "-isysroot", sdk,
        "-O2", "-Wall", "-Wextra", "-Werror",
        "-fvisibility=hidden",
        "-Wl,-pagealign_4096" if False else "-Wl,-segalign,0x4000",
    ]
    # Note: arm64e iOS uses standard 16K segment alignment (default); 4K pagezero only if needed.
    base_cc = [
        "xcrun", "clang",
        "-target", "arm64e-apple-ios17.0",
        "-isysroot", sdk,
        "-O2", "-Wall", "-Wextra", "-Werror",
        "-fvisibility=hidden",
        "-I", str(SRC),
    ]

    # 1. AVD.videodecoder_ps (unique install_name so dyld never collides with Apple's cache AVD.videodecoder!)
    avd_out = OUT / "AVD.videodecoder_ps"
    run(base_cc + [
        "-dynamiclib",
        "-install_name", "/System/Library/VideoDecoders/NezhaAVD.videodecoder",
        str(SRC / "NezhaAVD.c"),
        str(SRC / "NezhaAnnexB.c"),
        "-framework", "CoreFoundation",
        "-framework", "CoreMedia",
        "-framework", "CoreVideo",
        "-framework", "IOSurface",
        "-framework", "VideoToolbox",
        "-o", str(avd_out),
    ])
    run(["codesign", "-f", "-s", "-", "-i", "com.nezha.iris.avd", str(avd_out)])
    syms = run(["xcrun", "nm", "-gU", str(avd_out)])
    assert "_AVDRegister" in syms, f"Missing _AVDRegister in {syms}"

    # 2. HEVCH8.videodecoder
    hevc_out = OUT / "HEVCH8.videodecoder"
    run(base_cc + [
        "-dynamiclib",
        "-install_name", "/System/Library/VideoDecoders/HEVCH8.videodecoder",
        str(SRC / "HEVCH8.c"),
        "-framework", "CoreFoundation",
        "-o", str(hevc_out),
    ])
    run(["codesign", "-f", "-s", "-", "-i", "com.nezha.iris.hevch8", str(hevc_out)])
    syms2 = run(["xcrun", "nm", "-gU", str(hevc_out)])
    assert "_HEVCH8Register" in syms2, f"Missing _HEVCH8Register in {syms2}"

    # 3. nezha-iris-test CLI
    cli_out = OUT / "nezha-iris-test"
    run(base_cc + [
        str(SRC / "nezha-iris-test.c"),
        "-o", str(cli_out),
    ])
    run(["codesign", "-f", "-s", "-", "-i", "com.nezha.iris.test", str(cli_out)])

    manifest = {
        "sdk": sdk,
        "outputs": {
            p.name: {"bytes": p.stat().st_size, "sha256": sha256(p)}
            for p in (avd_out, hevc_out, cli_out)
        },
    }
    (OUT / "build-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    print(json.dumps(manifest, indent=2))


if __name__ == "__main__":
    main()
