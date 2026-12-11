#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build pure-native zero-Vulkan zero-m2v NativeAdrenoMetal.bundle for arm64e-apple-ios27.0 (Adreno 840)."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import plistlib
import re
import shlex
import shutil
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

sys.dont_write_bytecode = True

MESA_COMMIT = "85fda3b36405bcaea8bffc64aa4f2651dc90770d"
MESA_TREE = "b72ff1eb2138026ed6aba524770899faabf7d7c8"
RUST_TOOLCHAIN = os.environ.get("RUST_TOOLCHAIN", "1.98.0")

MESA_NON_VULKAN_OPTIONS: tuple[str, ...] = (
    "--backend=ninja", "--wrap-mode=nodownload",
    "-Dplatforms=[]", "-Dvulkan-drivers=[]", "-Dgallium-drivers=[]",
    "-Dtools=freedreno", "-Dopengl=false", "-Dglx=disabled", "-Degl=disabled",
    "-Dgbm=disabled", "-Dgles1=disabled", "-Dgles2=disabled", "-Dllvm=disabled",
    "-Dshared-glapi=disabled", "-Dxmlconfig=disabled", "-Dshader-cache=disabled",
    "-Dspirv-tools=disabled", "-Dbuild-tests=false", "-Dvideo-codecs=",
    "-Dlibunwind=disabled", "-Dlmsensors=disabled", "-Dvalgrind=disabled",
    "-Dexpat=disabled", "-Dzstd=disabled", "-Dbuildtype=release", "-Db_ndebug=true",
)

MESA_CORE_ARCHIVES: tuple[str, ...] = (
    "src/freedreno/ir3/libfreedreno_ir3.a",
    "src/freedreno/isa/libir3encode.a",
    "src/freedreno/isa/libir3decode.a",
    "src/freedreno/common/libfreedreno_common.a",
    "src/freedreno/fdl/libfreedreno_layout.a",
    "src/compiler/nir/libnir.a",
    "src/compiler/isaspec/libisaspec.a",
    "src/compiler/libcompiler.a",
    "src/util/libmesa_util.a",
)

MESA_OPTIONAL_SUBLIBS: tuple[str, ...] = (
    "src/util/libmesa_util_clflush.a",
    "src/util/libmesa_util_clflushopt.a",
    "src/util/libmesa_util_simd.a",
    "src/util/blake3/libblake3.a",
    "src/c11/impl/libmesa_util_c11.a",
)

AIR_TO_NIR_SOURCES: tuple[str, ...] = (
    "cpp/air-to-nir/src/mtlb_parser.cpp",
    "cpp/air-to-nir/src/bitcode_reader.cpp",
    "cpp/air-to-nir/src/air_metadata.cpp",
    "cpp/air-to-nir/src/air_to_nir.cpp",
    "cpp/air-to-nir/src/ir3_pipeline.cpp",
    "cpp/air-to-nir/src/air_to_nir_cabi.cpp",
    "cpp/air-to-nir/src/air_cache.cpp",
)

PM4_A740_SOURCES: tuple[str, ...] = (
    "cpp/pm4-a740/src/descriptors_a740.cpp",
    "cpp/pm4-a740/src/emitter.cpp",
    "cpp/pm4-a740/src/gmem_a740.cpp",
    "cpp/pm4-a740/src/ib_writer.cpp",
    "cpp/pm4-a740/src/sysmem_3d.cpp",
    "cpp/pm4-a740/src/ubwc_a740.cpp",
)

IOKIT_TBD_SYMBOLS: tuple[str, ...] = (
    "_IOConnectCallMethod",
    "_IOConnectCallScalarMethod",
    "_IOConnectCallStructMethod",
    "_IOConnectMapMemory64",
    "_IOConnectUnmapMemory64",
    "_IOObjectRelease",
    "_IOObjectRetain",
    "_IORegistryEntryCreateCFProperty",
    "_IORegistryEntryGetRegistryEntryID",
    "_IOServiceClose",
    "_IOServiceGetMatchingService",
    "_IOServiceMatching",
    "_IOServiceOpen",
    "_kIOMainPortDefault",
    "_kIOMasterPortDefault",
)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def read_tool(cmd: list[str]) -> str:
    return subprocess.check_output(cmd, text=True).strip()


def run(cmd: list[str | Path], *, cwd: Path | None = None,
        env: dict[str, str] | None = None, log: Path | None = None, timeout: int = 600) -> None:
    str_cmd = [str(c) for c in cmd]
    t0 = time.monotonic()
    print(f"+ {' '.join(shlex.quote(c) for c in str_cmd)}", flush=True)
    if log is not None:
        log.parent.mkdir(parents=True, exist_ok=True)
        with log.open("w", encoding="utf-8") as fh:
            proc = subprocess.run(str_cmd, cwd=cwd, env=env, stdout=fh, stderr=subprocess.STDOUT, timeout=timeout)
        print(f"  done in {time.monotonic() - t0:.1f}s (rc={proc.returncode})", flush=True)
        if proc.returncode != 0:
            tail = log.read_text(encoding="utf-8", errors="replace")[-12000:]
            raise RuntimeError(f"Command failed (rc={proc.returncode}): {' '.join(str_cmd)}\n--- LOG TAIL ---\n{tail}")
    else:
        subprocess.run(str_cmd, cwd=cwd, env=env, check=True, timeout=timeout)
        print(f"  done in {time.monotonic() - t0:.1f}s", flush=True)


def find_llvm_tool(tool_name: str) -> str:
    candidates = [
        f"/opt/homebrew/opt/llvm@22/bin/{tool_name}",
        f"/usr/local/opt/llvm@22/bin/{tool_name}",
        f"/opt/homebrew/opt/llvm/bin/{tool_name}",
        f"/usr/local/opt/llvm/bin/{tool_name}",
        shutil.which(tool_name) or "",
    ]
    for p in candidates:
        if p and Path(p).is_file():
            return p
    raise RuntimeError(f"Required LLVM tool not found: {tool_name}")


def build_or_restore_mesa_ios27(
    mesa_src: Path, work: Path, meson_bin: Path, ios_sdk: str, jobs: int,
    mesa_cache: Path | None,
) -> tuple[list[Path], Path]:
    build_dir = work / "mesa-ios27"
    cache_slot = (mesa_cache / "ios27") if mesa_cache is not None else None
    stamp = hashlib.sha256(
        f"nm-a840-mesa-v1|{MESA_COMMIT}|{MESA_TREE}|{'|'.join(MESA_CORE_ARCHIVES)}".encode()
    ).hexdigest()

    if cache_slot is not None and (cache_slot / "stamp.txt").is_file():
        if (cache_slot / "stamp.txt").read_text(encoding="utf-8").strip() == stamp:
            manifest = json.loads((cache_slot / "manifest.json").read_text(encoding="utf-8"))
            cached_libs = [cache_slot / "libs" / rel for rel in manifest["libs"]]
            cached_hdrs = cache_slot / "headers"
            if cached_hdrs.is_dir() and all(p.is_file() for p in cached_libs):
                if build_dir.exists():
                    shutil.rmtree(build_dir)
                shutil.copytree(cached_hdrs, build_dir)
                restored: list[Path] = []
                for rel, src_lib in zip(manifest["libs"], cached_libs):
                    dst = build_dir / rel
                    dst.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copyfile(src_lib, dst)
                    restored.append(dst)
                print(f"CACHE HIT mesa-ios27 ({stamp[:12]}, {len(restored)} archives)", flush=True)
                return restored, build_dir

    if build_dir.exists():
        shutil.rmtree(build_dir)

    macos_sdk = read_tool(["xcrun", "--sdk", "macosx", "--show-sdk-path"])
    cc = read_tool(["xcrun", "--sdk", "iphoneos", "--find", "clang"])
    cxx = read_tool(["xcrun", "--sdk", "iphoneos", "--find", "clang++"])
    ar = read_tool(["xcrun", "--sdk", "iphoneos", "--find", "ar"])
    strip = read_tool(["xcrun", "--sdk", "iphoneos", "--find", "strip"])
    flags = ["-target", "arm64e-apple-ios27.0", "-isysroot", ios_sdk, "-fstack-protector-strong"]
    cross = work / "mesa-ir3-ios27.cross"
    cross.write_text(
        f"[binaries]\nc = {cc!r}\ncpp = {cxx!r}\nobjc = {cc!r}\nar = {ar!r}\nstrip = {strip!r}\n"
        f"pkg-config = '/usr/bin/false'\n"
        f"[host_machine]\nsystem = 'darwin'\ncpu_family = 'aarch64'\ncpu = 'arm64'\nendian = 'little'\n"
        f"[properties]\nneeds_exe_wrapper = true\n[built-in options]\n"
        + "".join(f"{k} = {flags!r}\n" for k in (
            "c_args", "cpp_args", "objc_args", "c_link_args", "cpp_link_args", "objc_link_args"
        )),
        encoding="utf-8",
    )
    env = os.environ.copy()
    env.update(
        CC="/usr/bin/clang", CXX="/usr/bin/clang++", SDKROOT=macos_sdk,
        CFLAGS="", CXXFLAGS="", CPPFLAGS="", LDFLAGS="",
    )
    run(
        [meson_bin, "setup", build_dir, mesa_src, *MESA_NON_VULKAN_OPTIONS, "--cross-file", cross],
        env=env, log=work / "logs/meson-setup-ios27.log",
    )

    ninja_text = (build_dir / "build.ninja").read_text(encoding="utf-8", errors="replace")
    if "src/freedreno/vulkan/" in ninja_text or "libvulkan_freedreno" in ninja_text:
        raise RuntimeError("FORBIDDEN Turnip/Vulkan target detected in Meson build.ninja")

    targets = list(MESA_CORE_ARCHIVES) + [s for s in MESA_OPTIONAL_SUBLIBS if s in ninja_text]
    run(["ninja", "-C", build_dir, f"-j{jobs}", *targets], env=env, log=work / "logs/ninja-mesa-ios27.log")
    libs = [build_dir / t for t in targets]

    if cache_slot is not None:
        if cache_slot.exists():
            shutil.rmtree(cache_slot)
        (cache_slot / "libs").mkdir(parents=True, exist_ok=True)
        (cache_slot / "headers").mkdir(parents=True, exist_ok=True)
        for rel, src_lib in zip(targets, libs):
            dst = cache_slot / "libs" / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(src_lib, dst)
        for hdr in (build_dir / "src").rglob("*.h"):
            rel_h = hdr.relative_to(build_dir)
            dst_h = cache_slot / "headers" / rel_h
            dst_h.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(hdr, dst_h)
        (cache_slot / "manifest.json").write_text(json.dumps({"libs": targets}, indent=2) + "\n", encoding="utf-8")
        (cache_slot / "stamp.txt").write_text(stamp + "\n", encoding="utf-8")
        print(f"CACHE POPULATED mesa-ios27 ({stamp[:12]}, {len(libs)} archives)", flush=True)

    return libs, build_dir


def prepare_ios_shims(ios_sdk: str, work: Path) -> tuple[list[str], list[str]]:
    macos_sdk = Path(read_tool(["xcrun", "--sdk", "macosx", "--show-sdk-path"]))
    ios_root = Path(ios_sdk)
    shim_inc = work / "ios-shims/include"
    shim_fw = work / "ios-shims/Frameworks"
    if (work / "ios-shims").exists():
        shutil.rmtree(work / "ios-shims")
    shim_inc.mkdir(parents=True, exist_ok=True)
    shim_fw.mkdir(parents=True, exist_ok=True)

    extra_inc: list[str] = []
    # Check whether iPhoneOS SDK IOKitLib.h exists AND declares IOConnectCallScalarMethod
    ios_iokit_hdr = next(
        (p for p in (
            ios_root / "System/Library/Frameworks/IOKit.framework/Headers/IOKitLib.h",
            ios_root / "usr/include/IOKit/IOKitLib.h",
        ) if p.is_file()),
        None,
    )
    need_iokit_hdr = True
    if ios_iokit_hdr is not None:
        txt = ios_iokit_hdr.read_text(encoding="utf-8", errors="ignore")
        if "IOConnectCallScalarMethod" in txt and "IOServiceOpen" in txt:
            need_iokit_hdr = False
    if need_iokit_hdr:
        src_iokit_hdrs = macos_sdk / "System/Library/Frameworks/IOKit.framework/Headers"
        shutil.copytree(src_iokit_hdrs, shim_inc / "IOKit")
        extra_inc = [f"-I{shim_inc}"]
        print(f"SHIM: staged IOKit headers from MacOSX.sdk (ios_iokit_hdr={ios_iokit_hdr})", flush=True)

    # Check whether iPhoneOS SDK mach/mach_vm.h exists AND declares mach_vm_region_recurse
    ios_mach_vm = ios_root / "usr/include/mach/mach_vm.h"
    need_mach_vm = True
    if ios_mach_vm.is_file():
        if "mach_vm_region_recurse" in ios_mach_vm.read_text(encoding="utf-8", errors="ignore"):
            need_mach_vm = False
    if need_mach_vm:
        dst_mach = shim_inc / "mach"
        dst_mach.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(macos_sdk / "usr/include/mach/mach_vm.h", dst_mach / "mach_vm.h")
        if not extra_inc:
            extra_inc = [f"-I{shim_inc}"]
        print(f"SHIM: staged mach/mach_vm.h from MacOSX.sdk (ios_mach_vm={ios_mach_vm.is_file()})", flush=True)

    # Check whether iPhoneOS SDK IOKit.tbd exists AND exports _IOConnectCallScalarMethod
    ios_iokit_tbd = ios_root / "System/Library/Frameworks/IOKit.framework/IOKit.tbd"
    need_iokit_tbd = True
    if ios_iokit_tbd.is_file():
        tbd_txt = ios_iokit_tbd.read_text(encoding="utf-8", errors="ignore")
        if "_IOConnectCallScalarMethod" in tbd_txt and "_IOConnectMapMemory64" in tbd_txt:
            need_iokit_tbd = False
    extra_link: list[str] = []
    if need_iokit_tbd:
        iokit_fw = shim_fw / "IOKit.framework"
        iokit_fw.mkdir(parents=True, exist_ok=True)
        sym_list = ", ".join(IOKIT_TBD_SYMBOLS)
        tbd = (
            "--- !tapi-tbd\n"
            "tbd-version:     4\n"
            "targets:         [ arm64-ios, arm64e-ios ]\n"
            "install-name:    '/System/Library/Frameworks/IOKit.framework/IOKit'\n"
            "exports:\n"
            "  - targets:         [ arm64-ios, arm64e-ios ]\n"
            f"    symbols:         [ {sym_list} ]\n"
            "...\n"
        )
        (iokit_fw / "IOKit.tbd").write_text(tbd, encoding="utf-8")
        extra_link = [f"-F{shim_fw}"]
        print(f"SHIM: synthesized IOKit.framework/IOKit.tbd (ios_iokit_tbd={ios_iokit_tbd.is_file()})", flush=True)

    return extra_inc, extra_link


def build_rust_arm64e_pac_object(
    repo: Path, work: Path, ios_sdk: str,
) -> Path:
    llvm_config = find_llvm_tool("llvm-config")
    cxx_flags = shlex.split(read_tool([llvm_config, "--cxxflags"]))
    ld_flags = shlex.split(read_tool([llvm_config, "--ldflags", "--libs", "core", "bitwriter", "irreader", "support", "--system-libs"]))
    pac_tool = work / "xigua_rust_arm64e"
    run(
        ["xcrun", "clang++", "-std=c++17", "-O2", *cxx_flags,
         repo / "tools/xigua_rust_arm64e.cpp", *ld_flags, f"-Wl,-rpath,{read_tool([llvm_config, '--libdir'])}", "-o", pac_tool],
        log=work / "logs/build-xigua-rust-arm64e.log",
    )

    cargo_target = work / "cargo-target"
    env = os.environ.copy()
    env.update(
        RUSTC_BOOTSTRAP="1",
        CARGO_TARGET_DIR=str(cargo_target),
        IPHONEOS_DEPLOYMENT_TARGET="27.0",
        MACOSX_DEPLOYMENT_TARGET="14.0",
        RUSTFLAGS="-C embed-bitcode=yes",
    )
    run(
        [
            "cargo", f"+{RUST_TOOLCHAIN}",
            "-Z", "build-std=std,panic_unwind",
            "rustc",
            "--manifest-path", repo / "Cargo.toml",
            "-p", "native-metal-v2-ffi",
            "--lib",
            "--crate-type", "staticlib",
            "--release",
            "--target", "arm64e-apple-ios",
            "--",
            "-C", "lto=fat",
            "-C", "codegen-units=1",
            "--emit=llvm-bc",
        ],
        cwd=repo,
        env=env,
        log=work / "logs/cargo-rust-arm64e-bc.log",
    )

    deps_dir = cargo_target / "arm64e-apple-ios/release/deps"
    bc_candidates = sorted(deps_dir.glob("native_metal_v2_ffi-*.bc"), key=lambda p: p.stat().st_size, reverse=True)
    if not bc_candidates:
        bc_candidates = sorted(
            (cargo_target / "arm64e-apple-ios/release").glob("*.bc"),
            key=lambda p: p.stat().st_size, reverse=True,
        )
    if not bc_candidates:
        raise RuntimeError(f"No LLVM bitcode (.bc) produced for native_metal_v2_ffi under {deps_dir}")
    in_bc = bc_candidates[0]
    pac_bc = work / "native_metal_v2_ffi.pac.bc"
    run([pac_tool, in_bc, pac_bc], log=work / "logs/xigua-rust-arm64e-pass.log")
    print((work / "logs/xigua-rust-arm64e-pass.log").read_text(encoding="utf-8").strip(), flush=True)

    rust_obj = work / "native_metal_v2_ffi.pac.o"
    llvm_llc = find_llvm_tool("llc")
    run(
        [
            llvm_llc,
            "-filetype=obj", "-O2",
            "-mtriple=arm64e-apple-ios27.0",
            "-relocation-model=pic",
            "-o", rust_obj,
            pac_bc,
        ],
        log=work / "logs/llc-rust-pac-bc.log",
        timeout=300,
    )
    verify_pac_hygiene(rust_obj, "native_metal_v2_ffi.pac.o")
    return rust_obj


def verify_pac_hygiene(binary: Path, label: str) -> dict[str, int]:
    objdump = find_llvm_tool("llvm-objdump")
    disasm = subprocess.check_output([objdump, "-d", "--no-show-raw-insn", str(binary)], text=True, errors="replace", timeout=180)
    unsigned_blr = re.findall(r"\tblr\tx\d+", disasm)
    xpaci_hits = re.findall(r"\bxpaci\b", disasm)
    blraa_hits = re.findall(r"\bblraa[z]?\b", disasm)
    print(
        f"PAC audit [{label}]: blraa/blraaz={len(blraa_hits)}, unsigned_blr={len(unsigned_blr)}, xpaci={len(xpaci_hits)}",
        flush=True,
    )
    if unsigned_blr:
        raise RuntimeError(f"PAC audit FAILED on {label}: {len(unsigned_blr)} unsigned `blr` instructions found")
    if xpaci_hits:
        raise RuntimeError(f"PAC audit FAILED on {label}: {len(xpaci_hits)} `xpaci` instructions found")
    return {"blraa": len(blraa_hits), "unsigned_blr": len(unsigned_blr), "xpaci": len(xpaci_hits)}


def sign_4k(target: Path, identifier: str) -> str:
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096", "--identifier", identifier, target])
    run(["codesign", "--verify", "--strict", target])
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(target)],
        capture_output=True, text=True, check=True,
    ).stderr
    if not re.search(r"^Page size=4096$", detail, re.M):
        raise RuntimeError(f"4 KiB page signature missing on {target}:\n{detail}")
    m = re.search(r"^CDHash=([a-f0-9]{40})$", detail, re.M)
    if not m:
        raise RuntimeError(f"CDHash missing on {target}:\n{detail}")
    return m.group(1)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--repo", type=Path, required=True)
    ap.add_argument("--mesa", type=Path, required=True)
    ap.add_argument("--meson", type=Path, required=True)
    ap.add_argument("--work", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--mesa-cache", type=Path, default=None)
    ap.add_argument("--jobs", type=int, default=3)
    args = ap.parse_args()

    if platform.system() != "Darwin":
        raise SystemExit("build_ios27_bundle_macos.py requires macOS with Xcode")

    repo = args.repo.resolve()
    mesa = args.mesa.resolve()
    work = args.work.resolve()
    out = args.out.resolve()
    (work / "logs").mkdir(parents=True, exist_ok=True)
    out.mkdir(parents=True, exist_ok=True)

    if read_tool(["git", "-C", str(mesa), "rev-parse", "HEAD"]) != MESA_COMMIT:
        raise RuntimeError("Mesa commit mismatch")

    ios_sdk = read_tool(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"])
    ar_ios = read_tool(["xcrun", "--sdk", "iphoneos", "--find", "ar"])
    ios_base = ["-target", "arm64e-apple-ios27.0", "-isysroot", ios_sdk, "-O2", "-g", "-fstack-protector-strong"]

    # 1) Mesa non-Vulkan compiler archives
    mesa_libs, mesa_bld = build_or_restore_mesa_ios27(
        mesa, work, args.meson.resolve(), ios_sdk, args.jobs,
        args.mesa_cache.resolve() if args.mesa_cache else None,
    )

    # 2) Compile libair_to_nir.a (7 C++20 files against Mesa non-Vulkan compiler headers)
    air_obj_dir = work / "obj-air-to-nir"
    air_obj_dir.mkdir(parents=True, exist_ok=True)
    air_flags = [
        *ios_base, "-std=c++20", "-Wall", "-Wextra", "-Wno-unused-parameter",
        "-DHAVE_FUNC_ATTRIBUTE_PACKED=1", "-DNM_AIR_HAS_MESA=1", "-DNDEBUG",
        "-DUTIL_ARCH_LITTLE_ENDIAN=1", "-DUTIL_ARCH_BIG_ENDIAN=0",
        "-DHAVE_PTHREAD=1", "-DHAVE_TIMESPEC_GET=1", "-DHAVE_STRUCT_TIMESPEC=1",
        f"-I{repo / 'cpp/air-to-nir/include'}",
        f"-I{repo / 'cpp/air-to-nir/src'}",
        "-isystem", str(mesa / "include"),
        "-isystem", str(mesa / "src"),
        "-isystem", str(mesa / "src/compiler"),
        "-isystem", str(mesa / "src/compiler/nir"),
        "-isystem", str(mesa / "src/freedreno"),
        "-isystem", str(mesa / "src/freedreno/common"),
        "-isystem", str(mesa / "src/freedreno/ir3"),
        "-isystem", str(mesa_bld / "src"),
        "-isystem", str(mesa_bld / "src/compiler"),
        "-isystem", str(mesa_bld / "src/compiler/nir"),
        "-isystem", str(mesa_bld / "src/freedreno/ir3"),
        "-isystem", str(mesa_bld / "src/freedreno/isa"),
    ]
    air_objs: list[Path] = []
    for rel in AIR_TO_NIR_SOURCES:
        obj = air_obj_dir / (Path(rel).stem + ".o")
        run(["xcrun", "--sdk", "iphoneos", "clang++", *air_flags, "-c", repo / rel, "-o", obj])
        air_objs.append(obj)
    lib_air = work / "libair_to_nir.a"
    lib_air.unlink(missing_ok=True)
    run([ar_ios, "rcs", lib_air, *air_objs])

    # 3) Compile libcompiler_shim.a & libpm4_a740.a (with A840 Gen8 emitter)
    shim_obj = work / "compiler_shim.o"
    run([
        "xcrun", "--sdk", "iphoneos", "clang++", *ios_base, "-std=c++20",
        f"-I{repo / 'schema/include'}", f"-I{repo / 'cpp/compiler-shim/include'}",
        "-c", repo / "cpp/compiler-shim/src/compiler_shim.cpp", "-o", shim_obj,
    ])
    lib_shim = work / "libcompiler_shim.a"
    lib_shim.unlink(missing_ok=True)
    run([ar_ios, "rcs", lib_shim, shim_obj])

    pm4_obj_dir = work / "obj-pm4-a740"
    pm4_obj_dir.mkdir(parents=True, exist_ok=True)
    pm4_flags = [
        *ios_base, "-std=c++20", "-Wall", "-Wextra",
        f"-I{repo / 'schema/include'}",
        f"-I{repo / 'cpp/pm4-a740/include'}",
        f"-I{repo / 'cpp/pm4-a740/third_party/mesa-registers/generated'}",
    ]
    pm4_objs: list[Path] = []
    for rel in PM4_A740_SOURCES:
        obj = pm4_obj_dir / (Path(rel).stem + ".o")
        run(["xcrun", "--sdk", "iphoneos", "clang++", *pm4_flags, "-c", repo / rel, "-o", obj])
        pm4_objs.append(obj)
    lib_pm4 = work / "libpm4_a740.a"
    lib_pm4.unlink(missing_ok=True)
    run([ar_ios, "rcs", lib_pm4, *pm4_objs])

    # 4) Build Rust native-metal-v2-ffi with true arm64e LLVM IR PAC (zero xpaci!)
    rust_obj = build_rust_arm64e_pac_object(repo, work, ios_sdk)

    # 5) Compile NativeAdrenoMetalV2.mm for arm64e-apple-ios27.0
    extra_inc, extra_link = prepare_ios_shims(ios_sdk, work)
    mm_obj = work / "NativeAdrenoMetalV2.o"
    run(
        [
            "xcrun", "--sdk", "iphoneos", "clang++", *ios_base,
            "-std=c++20", "-fobjc-arc", "-D_DARWIN_C_SOURCE=1",
            "-Wno-deprecated-declarations", "-Wno-unguarded-availability-new",
            f"-I{repo / 'schema/include'}",
            f"-I{repo / 'cpp/pm4-a740/include'}",
            f"-I{repo / 'cpp/pm4-a740/third_party/mesa-registers/generated'}",
            f"-I{repo / 'cpp/air-to-nir/include'}",
            f"-I{repo / 'objc/NativeAdrenoMetalV2'}",
            *extra_inc,
            "-x", "objective-c++", "-c", repo / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm",
            "-o", mm_obj,
        ],
        log=work / "logs/compile-NativeAdrenoMetalV2.log",
    )

    # 6) Link flat iOS bundle: NativeAdrenoMetal.bundle/NativeAdrenoMetal
    bundle = out / "NativeAdrenoMetal.bundle"
    if bundle.exists():
        shutil.rmtree(bundle)
    bundle.mkdir(parents=True)
    exe = bundle / "NativeAdrenoMetal"
    run(
        [
            "xcrun", "--sdk", "iphoneos", "clang++", *ios_base, "-std=c++20",
            "-bundle", "-Wl,-dead_strip",
            mm_obj, rust_obj, lib_pm4, lib_shim, lib_air, *mesa_libs,
            *extra_link,
            "-lobjc", "-lz",
            "-framework", "Foundation",
            "-framework", "CoreFoundation",
            "-framework", "Metal",
            "-framework", "IOSurface",
            "-framework", "IOKit",
            "-o", exe,
        ],
        log=work / "logs/link-NativeAdrenoMetal.log",
    )

    # Move dSYM out of bundle if generated
    dsym = Path(f"{exe}.dSYM")
    if dsym.exists():
        shutil.rmtree(work / "NativeAdrenoMetal.dSYM", ignore_errors=True)
        shutil.move(dsym, work / "NativeAdrenoMetal.dSYM")
    run(["xcrun", "strip", "-x", exe])

    # 7) Zero-Vulkan / Zero-m2v / Zero-LLVM / PAC / Mach-O arm64e gates
    otool_out = read_tool(["otool", "-L", str(exe)])
    print("=== otool -L ===\n" + otool_out, flush=True)
    if re.search(r"vulkan|turnip|metal2vulkan|m2v|libLLVM|IOGPU", otool_out, re.IGNORECASE):
        raise RuntimeError(f"FORBIDDEN dylib linkage detected in otool -L:\n{otool_out}")
    nm_u = read_tool(["nm", "-u", str(exe)])
    if re.search(r"vkCreate|vk_icd|metal2vulkan|LLVMCreate|nmb_pac_call", nm_u, re.IGNORECASE):
        raise RuntimeError("FORBIDDEN undefined symbol detected in nm -u")

    header = exe.read_bytes()[:16]
    magic = int.from_bytes(header[0:4], "little")
    cputype = int.from_bytes(header[4:8], "little")
    subtype = int.from_bytes(header[8:12], "little")
    if (magic, cputype, subtype & 0xFFFFFF) != (0xFEEDFACF, 0x100000C, 2):
        raise RuntimeError(f"Expected arm64e Mach-O, got magic={magic:#x} cputype={cputype:#x} subtype={subtype:#x}")
    pac_stats = verify_pac_hygiene(exe, "NativeAdrenoMetal")

    (bundle / "Info.plist").write_bytes(plistlib.dumps({
        "CFBundleIdentifier": "org.nezha.NativeAdrenoMetal",
        "CFBundleExecutable": "NativeAdrenoMetal",
        "CFBundlePackageType": "BNDL",
        "CFBundleVersion": "1",
        "CFBundleShortVersionString": "2.0.0",
        "NSPrincipalClass": "NativeAdrenoMetalDevice",
        "MinimumOSVersion": "27.0",
    }, fmt=plistlib.FMT_XML))

    cdhash = sign_4k(bundle, "org.nezha.NativeAdrenoMetal")
    (out / "NativeAdrenoMetal.publish").write_text("NativeAdrenoMetal.bundle\n", encoding="utf-8")

    summary: dict[str, Any] = {
        "schema_version": 2,
        "status": "PASS",
        "device_verified": False,
        "hardware_acceptance": False,
        "target_triple": "arm64e-apple-ios27.0",
        "chip_target": "Adreno840 (0x44050a31, a8xx_gen2)",
        "mesa_commit": MESA_COMMIT,
        "zero_vulkan_verified": True,
        "zero_m2v_verified": True,
        "zero_llvm_runtime_verified": True,
        "pac_audit": pac_stats,
        "outputs": {
            "NativeAdrenoMetal.bundle": {
                "cdhash": cdhash,
                "page_size": 4096,
                "exe_bytes": exe.stat().st_size,
                "exe_sha256": sha256_file(exe),
                "info_plist_sha256": sha256_file(bundle / "Info.plist"),
                "code_resources_sha256": sha256_file(bundle / "_CodeSignature/CodeResources"),
            },
        },
    }
    (out / "release_mac_build_summary.json").write_text(json.dumps(summary, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(json.dumps(summary, indent=2, sort_keys=True), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
