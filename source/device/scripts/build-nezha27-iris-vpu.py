#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build libNezha27IrisVpu.a (SM8850 Qualcomm Iris VPU 4.0 hardware video decoder)."""

import argparse
import json
import os
from pathlib import Path
import runpy
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def tool(env_name, mac_name, local_name):
    override = os.environ.get(env_name)
    if override:
        return [override]
    return ["xcrun", mac_name] if sys.platform == "darwin" else [local_name]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=ROOT / "build/nezha27-iris-vpu")
    parser.add_argument("--shared-soc", type=Path, default=os.environ.get("NEZHA_IRIS_SHARED_SOC"))
    args = parser.parse_args()
    if args.shared_soc is None and os.environ.get("UNIXNU_DEVICE"):
        import tomllib
        device = Path(os.environ["UNIXNU_DEVICE"]).resolve()
        selected_soc = next(x for x in tomllib.loads((device / "local.toml").read_text())["source"]
            if x["name"] == "sm8850" and x["kind"] == "soc")
        args.shared_soc = (device / selected_soc["local"]).resolve()

    kit = ROOT / "kits/nezha/iris_vpu4"
    smmu = ROOT / "kits/ArmSmmu4K"
    staged = kit.is_dir()
    if not staged:
        kit = ROOT / "package/iris_vpu4"
        smmu = ROOT / "package/gpu/adreno"

    cc = tool("IRIS_TARGET_CC", "clang", "clang")
    ar = tool("IRIS_ARCHIVE_TOOL", "ar", "llvm-ar")
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)

    if staged:
        from kernel_target import check_object
        helper = runpy.run_path(str(ROOT / "scripts/build-sheng-source-drivers.py"))
        objects_dir = ROOT / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
        records = {}
        for suffix, relative in ((".c", "bsd/DEVELOPMENT/bsd_init.o.json"),
                                 (".cpp", "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")):
            records[suffix] = json.loads((objects_dir / relative).read_text().strip().rstrip(","))

    sources = [
        kit / "NezhaIrisVpu4Clock.c",
        kit / "NezhaIrisVpu4Hfi.c",
        kit / "NezhaIrisVpu4EncHfi.c",
    ]
    if staged:
        sources.extend([
            kit / "NezhaIrisVpu4NativeSmmu.cpp",
            kit / "NezhaIrisVpu4NativeCore.cpp",
            kit / "NezhaVideoToolboxPV.cpp",
            kit / "NezhaIrisVpu4Device.c",
        ])

    objects = []
    for source in sources:
        name = source.stem
        obj = out / (name + ".arm64e.o")
        if staged:
            includes = [
                "-I", str(kit),
                "-I", str(ROOT / "kits/nezha"),
                "-I", str(smmu),
            ]
            if source.suffix == ".cpp" or name == "NezhaIrisVpu4Device":
                includes += ["-I", str(ROOT / ".cache/xnu-work/osfmk")]
            if args.shared_soc is not None and source.suffix == ".cpp":
                includes += ["-I", str(args.shared_soc.resolve() / "include")]
            compile_record = records[source.suffix]
            command = helper["compile_command"](
                compile_record, source, obj, includes,
                ["-Oz", "-fno-sanitize=signed-integer-overflow"]
            )
            subprocess.run(command, cwd=compile_record["directory"], check=True)
            check_object(obj.read_bytes(), name)
        else:
            subprocess.run(cc + [
                "-target", "arm64e-apple-ios27.0", "-std=c11", "-O2",
                "-ffreestanding", "-mgeneral-regs-only", "-fno-stack-protector",
                "-Wall", "-Wextra", "-Werror", "-I", str(kit), "-I", str(smmu),
                "-c", str(source), "-o", str(obj)
            ], check=True)
        objects.append(str(obj))

    slot = kit / "NezhaIrisVpuFirmwareSlot.S"
    slot_obj = out / "NezhaIrisVpuFirmwareSlot.arm64e.o"
    subprocess.run(cc + ["-target", "arm64e-apple-ios27.0", "-c", str(slot), "-o", str(slot_obj)], check=True)
    if staged:
        check_object(slot_obj.read_bytes(), slot.name)
    objects.append(str(slot_obj))

    archive = out / "libNezha27IrisVpu.a"
    temporary = out / ".libNezha27IrisVpu.a"
    temporary.unlink(missing_ok=True)
    subprocess.run(ar + ["rcs", str(temporary), *objects], check=True)
    temporary.replace(archive)
    subprocess.run(ar + ["t", str(archive)], check=True)


if __name__ == "__main__":
    main()
