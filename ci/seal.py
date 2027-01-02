#!/usr/bin/env python3
"""Tar.gz a directory and CMS-encrypt it with recipient public certificate."""
import argparse, hashlib, json, subprocess, tarfile
from pathlib import Path

p = argparse.ArgumentParser()
p.add_argument("--src", type=Path, required=True)
p.add_argument("--cert", type=Path, required=True)
p.add_argument("--out-dir", type=Path, required=True)
a = p.parse_args()

a.out_dir.mkdir(parents=True, exist_ok=True)
tgz = a.out_dir / "payload.tar.gz"
files = {}
with tarfile.open(tgz, "w:gz") as tf:
    for f in sorted(a.src.rglob("*")):
        if f.is_file():
            rel = f.relative_to(a.src).as_posix()
            tf.add(f, arcname=rel)
            files[rel] = {"bytes": f.stat().st_size, "sha256": hashlib.sha256(f.read_bytes()).hexdigest()}

cms = a.out_dir / "bundle.cms"
subprocess.run([
    "openssl", "cms", "-encrypt", "-binary", "-aes-256-cbc",
    "-in", str(tgz), "-out", str(cms), "-outform", "DER", str(a.cert),
], check=True)
tgz.unlink()
env = {
    "cms_bytes": cms.stat().st_size,
    "cms_sha256": hashlib.sha256(cms.read_bytes()).hexdigest(),
    "file_count": len(files),
    "files": files,
}
(a.out_dir / "envelope.json").write_text(json.dumps(env, indent=2) + "\n")
print(f"Sealed {len(files)} files -> {cms} ({cms.stat().st_size:,} B)")
