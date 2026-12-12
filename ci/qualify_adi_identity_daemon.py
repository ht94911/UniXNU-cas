"""Bind the native source test and original signing recipe to this daemon."""
from pathlib import Path
import argparse
import hashlib
import json
import subprocess

ROOT=Path(__file__).resolve().parents[1]
p=argparse.ArgumentParser();p.add_argument('--output',type=Path,required=True);out=p.parse_args().output
tests=json.loads((out.parent/'adi-identity-source-test/result.json').read_text())
assert tests['status']=='passed' and tests['adi_identity_source_tests']==7
daemon=out/'nezha-stored';assert daemon.is_file()
subprocess.run(['codesign','--verify','--strict',str(daemon)],check=True)
record=dict(native_codesign_verified=True,adi_identity_source_tests=tests['adi_identity_source_tests'],
    adi_identity_source_assertions=tests['assertions'],daemon_sha256=hashlib.sha256(daemon.read_bytes()).hexdigest(),
    daemon_source_sha256=hashlib.sha256((ROOT/'userland/nezha-stored.mm').read_bytes()).hexdigest(),
    source_method_sha256=tests['source_method_sha256'],persistent_identity_creation_added=False,
    source_change='Serialize the existing local GSA profile device UUID with the same MID/OTP/LU/routing values',
    original_signing_recipe_retained=True)
(out/'adi-identity-daemon-qualified.json').write_text(json.dumps(record,indent=2)+'\n')
print('LOCAL_ADI_IDENTITY_DAEMON_QUALIFIED',record['daemon_sha256'])
