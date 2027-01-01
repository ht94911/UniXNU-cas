#!/usr/bin/env python3
"""YouNiXNU macOS CI driver for Xiaomi 17 Ultra (nezha, SM8850, iOS 27.0.1 / 24A446)."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(argv, *, cwd=None, env=None, log=None):
    cmd = [str(a) for a in argv]
    print("+", " ".join(cmd), flush=True)
    if log:
        Path(log).parent.mkdir(parents=True, exist_ok=True)
        with Path(log).open("wb") as stream:
            rc = subprocess.run(cmd, cwd=cwd, env=env, stdout=stream, stderr=subprocess.STDOUT).returncode
        if rc:
            data = Path(log).read_bytes()
            tail = data[-98304:].decode("utf-8", errors="replace")
            print(f"Command failed (exit {rc}); log: {log}", flush=True)
            print("\n".join(tail.splitlines()[-160:]), flush=True)
        return rc
    return subprocess.check_output(cmd, cwd=cwd, env=env, text=True).strip()


def unbundle_repo(bundle: Path, dest: Path, expected_rev: str, *, expected_tree: str | None = None, shallow: bool = False, origin_url: str | None = None):
    if dest.exists():
        shutil.rmtree(dest)
    dest.parent.mkdir(parents=True, exist_ok=True)
    run(["git", "init", "-q", dest])
    run(["git", "-C", dest, "bundle", "unbundle", bundle])
    if shallow:
        (dest / ".git/shallow").write_text(expected_rev + "\n")
    run(["git", "-C", dest, "checkout", "--quiet", "--detach", expected_rev])
    actual_rev = run(["git", "-C", dest, "rev-parse", "HEAD"])
    if actual_rev != expected_rev:
        raise ValueError(f"{dest.name}: HEAD {actual_rev} != {expected_rev}")
    if expected_tree:
        actual_tree = run(["git", "-C", dest, "rev-parse", "HEAD^{tree}"])
        if actual_tree != expected_tree:
            raise ValueError(f"{dest.name}: tree {actual_tree} != {expected_tree}")
    if run(["git", "-C", dest, "status", "--porcelain"]):
        raise ValueError(f"{dest.name}: working tree not clean")
    if origin_url:
        run(["git", "-C", dest, "remote", "add", "origin", origin_url])
        run(["git", "-C", dest, "remote", "set-url", "--push", "origin", "DISABLED-no-push"])


def clone_pinned(url: str, dest: Path, commit: str, *, branch_or_tag: str | None = None):
    if dest.exists():
        shutil.rmtree(dest)
    dest.parent.mkdir(parents=True, exist_ok=True)
    if branch_or_tag:
        run(["git", "clone", "--depth", "1", "--branch", branch_or_tag, url, dest])
        if run(["git", "-C", dest, "rev-parse", "HEAD"]) != commit:
            run(["git", "-C", dest, "fetch", "--depth", "1", "origin", commit])
            run(["git", "-C", dest, "checkout", "--quiet", "--detach", commit])
    else:
        run(["git", "init", "-q", dest])
        run(["git", "-C", dest, "remote", "add", "origin", url])
        run(["git", "-C", dest, "fetch", "--depth", "1", "origin", commit])
        run(["git", "-C", dest, "checkout", "--quiet", "--detach", commit])
    actual = run(["git", "-C", dest, "rev-parse", "HEAD"])
    if actual != commit:
        raise ValueError(f"{dest.name}: expected {commit}, got {actual}")


def prepare(ws: Path):
    pins = json.loads((HERE / "pins.json").read_text())
    # Verify official YouNiXNU platform checkouts already placed by workflow
    for rel, key in [
        ("build", "build_rev"),
        ("kernel/common", "kernel_common_rev"),
        ("external/unixnu", "unixnu_rev"),
    ]:
        actual = run(["git", "-C", ws / rel, "rev-parse", "HEAD"])
        if actual != pins[key]:
            raise ValueError(f"{rel}: expected {pins[key]}, got {actual}")

    # Unbundle our 3 YouNiXNU repos (profiles/os, hardware/qcom/sm8850, device/xiaomi/nezha)
    unbundle_repo(ROOT / "bundles/profiles_os.bundle", ws / "profiles/os", pins["profiles_os_rev"])
    unbundle_repo(ROOT / "bundles/hardware_qcom_sm8850.bundle", ws / "hardware/qcom/sm8850", pins["hardware_qcom_sm8850_rev"])
    unbundle_repo(ROOT / "bundles/device_xiaomi_nezha.bundle", ws / "device/xiaomi/nezha", pins["device_xiaomi_nezha_rev"])

    # Install .repo/local_manifests/nezha.xml with exact 40-char SHAs
    lm = ws / ".repo/local_manifests"
    lm.mkdir(parents=True, exist_ok=True)
    (lm / "nezha.xml").write_text(
        '<?xml version="1.0" encoding="UTF-8"?>\n'
        '<manifest>\n'
        f'  <project path="profiles/os" name="nezha-local/profiles_os" revision="{pins["profiles_os_rev"]}" />\n'
        f'  <project path="hardware/qcom/sm8850" name="nezha-local/hardware_qcom_sm8850" revision="{pins["hardware_qcom_sm8850_rev"]}" />\n'
        f'  <project path="device/xiaomi/nezha" name="nezha-local/device_xiaomi_nezha" revision="{pins["device_xiaomi_nezha_rev"]}" />\n'
        '</manifest>\n'
    )

    # Unbundle our 4 audited driver bundles
    unbundle_repo(ROOT / "bundles/usb.bundle", ws / "external/drivers/QcomXnuUsbDebug",
                  pins["usb_rev"], expected_tree=pins["usb_tree"], shallow=True,
                  origin_url="https://github.com/xiaoleGun/QcomXnuUsbDebug.git")
    unbundle_repo(ROOT / "bundles/ufs.bundle", ws / "external/drivers/ShengUfs",
                  pins["ufs_rev"], expected_tree=pins["ufs_tree"], shallow=True,
                  origin_url="https://github.com/UniXNU/ShengUfs.git")
    unbundle_repo(ROOT / "bundles/ramblock.bundle", ws / "external/drivers/RamBlock",
                  pins["ramblock_rev"], expected_tree=pins["ramblock_tree"], shallow=True,
                  origin_url="https://github.com/UniXNU/RamBlock.git")
    unbundle_repo(ROOT / "bundles/gop.bundle", ws / "external/drivers/GopFramebuffer",
                  pins["gop_rev"], expected_tree=pins["gop_tree"], shallow=True,
                  origin_url="https://github.com/UniXNU/GopFramebuffer.git")

    # Copy audited source-only dirs as clean git repos for YouNiXNU provenance
    extra_manifest_projects = []
    for dst_rel, src_name in [
        ("external/drivers/AppleKeyStoreState", "AppleKeyStoreState"),
        ("external/drivers/SoftwareAES", "SoftwareAES"),
        ("external/refer/Adreno740", "Adreno740"),
        ("external/refer/AdrenoMetal", "AdrenoMetal"),
    ]:
        dst = ws / dst_rel
        if dst.exists():
            shutil.rmtree(dst)
        shutil.copytree(ROOT / "sources" / src_name, dst)
        run(["git", "-C", dst, "init", "-q"])
        run(["git", "-C", dst, "config", "user.name", "YouNiXNU CI"])
        run(["git", "-C", dst, "config", "user.email", "ci@younixnu.local"])
        run(["git", "-C", dst, "add", "-A"])
        run(["git", "-C", dst, "commit", "-q", "-m", f"Import {src_name}"])
        rev = run(["git", "-C", dst, "rev-parse", "HEAD"])
        extra_manifest_projects.append((dst_rel, f"nezha-local/{src_name}", rev))

    # Verify AppleKeyStoreState source SHAs
    ks_dir = ws / "external/drivers/AppleKeyStoreState"
    for fname, exp in pins["keystore_source_files"].items():
        act = sha(ks_dir / fname)
        if act != exp:
            raise ValueError(f"AppleKeyStoreState/{fname}: {act} != {exp}")

    # Clone pinned public UniXNU drivers/kits and Apple OSS refer repos
    public_repos = [
        ("external/drivers/ArmCpu", "https://github.com/UniXNU/ArmCpu.git", "9066b53bbc82e92a98ec44a11dd50fd13eaf1a1b", None),
        ("external/drivers/ArmDTPlatform", "https://github.com/UniXNU/ArmDTPlatform.git", "417ff95d6a6e8607ddea9309ec45c3bfd4a67c60", None),
        ("external/drivers/VirtioMmioBlock", "https://github.com/UniXNU/VirtioMmioBlock.git", "8ee3a5ab5a3726b0641990228346aec338246eaf", None),
        ("external/kits/VerifiedRoot", "https://github.com/UniXNU/VerifiedRoot.git", "def026642c6c6e71be0dea267d989df1d29ddc64", None),
        ("external/kits/ArmSmmu4K", "https://github.com/UniXNU/ArmSmmu4K.git", "8bb168ad058c28d5c04f179ba407875eacba7ef3", None),
        ("external/kits/AdrenoPM4", "https://github.com/UniXNU/AdrenoPM4.git", "282606b528b2595bc4274ea7490b62b323f35a5f", None),
        ("external/kits/AdrenoFirmware", "https://github.com/UniXNU/AdrenoFirmware.git", "20ad3d7aca14bd46aecab6335c780f5413fa054b", None),
        ("external/kits/XnuPrelink", "https://github.com/UniXNU/XnuPrelink.git", "2b39ff73dc4d49ad64e349c711ca4aa8d1dd64ea", None),
        ("external/refer/AvailabilityVersions", "https://github.com/apple-oss-distributions/AvailabilityVersions.git", "149b1777f3e8c2133042d8e188f72e3adf6a7110", "AvailabilityVersions-157.2"),
        ("external/refer/libplatform", "https://github.com/apple-oss-distributions/libplatform.git", "b7ed7cf5cf7dd12b98672435db2225a860f199d8", "libplatform-375.120.2"),
        ("external/refer/libdispatch", "https://github.com/apple-oss-distributions/libdispatch.git", "701f4d1a24ae9c6863901bbbb22624b7d1b87321", "libdispatch-1542.100.32"),
        ("external/refer/libpthread", "https://github.com/apple-oss-distributions/libpthread.git", "1f4f5265b319111142f1bf3a27d4484ef5a98314", "libpthread-539.100.4"),
        ("external/refer/IOStorageFamily", "https://github.com/apple-oss-distributions/IOStorageFamily.git", "7edb88fbae296fb7c8ce2f64e115e116e566d51c", "IOStorageFamily-337.100.1"),
        ("external/refer/IOHIDFamily", "https://github.com/apple-oss-distributions/IOHIDFamily.git", "e31e90a24c27ad6cbe981650d12a1a4124065b03", "IOHIDFamily-2238.120.5"),
        ("external/refer/corecrypto-2023", "https://github.com/ONLYA/corecrypto-2023.git", "11fba65b12d8830630e248dfa8344caf8b065f26", None),
    ]
    for rel, url, commit, tag in public_repos:
        clone_pinned(url, ws / rel, commit, branch_or_tag=tag)

    # Record all external/* repos in local_manifests/nezha.xml so provenance pins_matched & workspace_clean pass
    xml_lines = [
        '<?xml version="1.0" encoding="UTF-8"?>',
        '<manifest>',
        f'  <project path="profiles/os" name="nezha-local/profiles_os" revision="{pins["profiles_os_rev"]}" />',
        f'  <project path="hardware/qcom/sm8850" name="nezha-local/hardware_qcom_sm8850" revision="{pins["hardware_qcom_sm8850_rev"]}" />',
        f'  <project path="device/xiaomi/nezha" name="nezha-local/device_xiaomi_nezha" revision="{pins["device_xiaomi_nezha_rev"]}" />',
        f'  <project path="external/drivers/QcomXnuUsbDebug" name="xiaoleGun/QcomXnuUsbDebug" revision="{pins["usb_rev"]}" />',
        f'  <project path="external/drivers/ShengUfs" name="UniXNU/ShengUfs" revision="{pins["ufs_rev"]}" />',
        f'  <project path="external/drivers/RamBlock" name="UniXNU/RamBlock" revision="{pins["ramblock_rev"]}" />',
        f'  <project path="external/drivers/GopFramebuffer" name="UniXNU/GopFramebuffer" revision="{pins["gop_rev"]}" />',
    ]
    for dst_rel, pname, rev in extra_manifest_projects:
        xml_lines.append(f'  <project path="{dst_rel}" name="{pname}" revision="{rev}" />')
    for rel, _url, commit, _tag in public_repos:
        xml_lines.append(f'  <project path="{rel}" name="pinned/{Path(rel).name}" revision="{commit}" />')
    xml_lines.append('</manifest>')
    (lm / "nezha.xml").write_text("\n".join(xml_lines) + "\n")
    print("YouNiXNU workspace prepared and verified!", flush=True)


def build(ws: Path, logs: Path):
    logs.mkdir(parents=True, exist_ok=True)
    jobs = max(1, min(os.cpu_count() or 3, 4))
    build_sh = (
        f"set -euo pipefail\n"
        f"cd {ws}\n"
        f"source build/envsetup.sh\n"
        f"lunch uni_nezha-ios27-reference\n"
        f"m nothing\n"
        f"m dtb\n"
        f"m kernel-prep\n"
        f"m kernel --usb-debug -j{jobs}\n"
    )
    rc = run(["bash", "-c", build_sh], cwd=ws, log=logs / "younixnu-build.log")
    if rc != 0:
        return rc

    out_dir = ws / "out/uni_nezha-ios27/global__reference"
    kernel = out_dir / "kernel/obj/mach.development.bcm2837.unstripped"
    legacy_tree = out_dir / "kernel/legacy-tree"
    if not kernel.is_file():
        raise FileNotFoundError(f"Missing kernel output: {kernel}")

    # Post-link qualification gates (same checks as heic-enc-003)
    mem_src = legacy_tree / ".cache/xnu-work/bsd/kern/kern_memorystatus.c"
    rc = run([sys.executable, ws / "device/xiaomi/nezha/scripts/check-iconservice-memory.py",
              "--source", mem_src, "--out", logs / "icon-memory-host"],
             log=logs / "icon-memory-host.log")
    if rc:
        return rc

    llvm = Path(run(["brew", "--prefix", "llvm"])) / "bin"
    rc = run([sys.executable, legacy_tree / "scripts/check-keystore-source.py",
              "--source", legacy_tree / "drivers/AppleKeyStoreState",
              "--probe", legacy_tree / "kits/nezha/KeyStoreProbe.cpp",
              "--lock", legacy_tree / "kits/nezha/keystore013-source-lock.json",
              "--tree", legacy_tree, "--llvm", llvm, "--kernel", kernel,
              "--out", logs / "keystore-target-qualification.json"],
             log=logs / "keystore-target-qualification.log")
    if rc:
        return rc

    nm_fp = run([llvm / "llvm-nm", "-n", kernel])
    for req_sym in ("_hakios_fairplay_init", "_hakios_fp_page_decrypt", "_hakios_fp_text_crypter_create"):
        if req_sym not in nm_fp:
            raise ValueError(f"Missing FairPlay pager symbol in kernel: {req_sym}")
    print("FP-PAGER SYMBOL GATE OK", flush=True)

    rc = run([sys.executable, HERE / "check-native-userlog.py",
              "--tree", legacy_tree, "--component", ws / "external/drivers/QcomXnuUsbDebug",
              "--llvm", llvm, "--kernel", kernel,
              "--out", logs / "userlog-target-qualification.json"],
             log=logs / "userlog-target-qualification.log")
    return rc


def collect(ws: Path, logs: Path, sealed: Path):
    collected = logs.parent / "collected"
    if collected.exists():
        shutil.rmtree(collected)
    collected.mkdir(parents=True)
    names = []

    def add(src: Path, rel_name: str):
        if not src.is_file() or src.is_symlink():
            return
        dst = collected / rel_name
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)
        names.append(rel_name)

    add(HERE / "pins.json", "pins.json")
    for p in sorted(logs.rglob("*")):
        if p.is_file():
            add(p, "ci-logs/" + p.relative_to(logs).as_posix())
    setup_logs = logs.parent / "setup-logs"
    if setup_logs.is_dir():
        for p in sorted(setup_logs.glob("*.log")):
            add(p, "setup/" + p.name)

    out_dir = ws / "out/uni_nezha-ios27/global__reference"
    add(out_dir / "kernel/obj/mach.development.bcm2837.unstripped", "kernel/kernel.macho")
    add(out_dir / "kernel/obj/mach.development.bcm2837.unstripped.crypto-hmac.json", "kernel/kernel.macho.crypto-hmac.json")
    for sub in ("manifests", "dtb", "kernel/logs"):
        d = out_dir / sub
        if d.is_dir():
            for p in sorted(d.rglob("*")):
                if p.is_file():
                    add(p, f"younixnu/{sub}/" + p.relative_to(d).as_posix())
    for extra_rel in [
        "kernel/kernel-prep-manifest.json",
        "kernel/kernel-build-manifest.json",
        "kernel/legacy-tree/build/qcom-usb-debug/build-report.json",
        "kernel/legacy-tree/build/xnu/owner-data-volume.h",
        "kernel/legacy-tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.crypto-hmac.json",
    ]:
        add(out_dir / extra_rel, f"younixnu/{extra_rel}")

    spec = importlib.util.spec_from_file_location("existing_artifacts", HERE / "artifacts.py")
    artifacts = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(artifacts)
    artifacts.seal(collected, names, HERE / "artifact-recipient.pem", sealed)
    print(f"Sealed {len(names)} files into {sealed}", flush=True)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("action", choices=("prepare", "build", "collect"))
    p.add_argument("--ws", type=Path, required=True)
    p.add_argument("--logs", type=Path, default=None)
    p.add_argument("--sealed", type=Path, default=None)
    args = p.parse_args()
    ws = args.ws.resolve()
    logs = (args.logs or ws.parent / "ci-logs").resolve()
    if args.action == "prepare":
        prepare(ws)
        return 0
    if args.action == "build":
        return build(ws, logs)
    if args.action == "collect":
        collect(ws, logs, args.sealed.resolve())
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
