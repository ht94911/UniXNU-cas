#!/usr/bin/env python3
"""Host lock-protocol checks; not a target XNU/hardware pass."""
import hashlib,json,os,subprocess
from pathlib import Path
D=Path(__file__).resolve().parents[1]
R=D.parent
O=R/'private/class-lock-model'
O.mkdir(exist_ok=False)
patch=(D/'patches/xnu-12377/zzzzzz-nezha-kernel-class-lock-order.patch').read_text()
part=patch.split('diff --git a/libkern/c++/OSMetaClass.cpp',1)[0]
helpers='\n'.join(line[1:] for line in part.splitlines() if line.startswith('+') and not line.startswith('+++'))
assert 'unixnu_kernel_class_load_lock' in helpers and 'strcmp(identifier, kOSKextKernelIdentifier)' in helpers
assert patch.index('+\tvoid *kernelClassLoadLock = unixnu_kernel_class_load_lock(kextIdentifier);')<patch.index(' \tIOLockLock(sStalledClassesLock);')
assert '+\t\tIOLockUnlock(sStalledClassesLock);\n+\t\tunixnu_kernel_class_load_unlock(kernelClassLoadLock);' in patch
assert ' \tIOLockUnlock(sStalledClassesLock);\n+\tunixnu_kernel_class_load_unlock(kernelClassLoadLock);' in patch
source=(D/'tests/class-lock-model.cpp').read_text().replace('// INSERT_REAL_HELPERS',helpers)
(O/'model.cpp').write_text(source)
resource=R/'private/host-runtime/extracted/usr/lib/llvm-18/lib/clang/18'
builtin=subprocess.check_output(['clang','-print-resource-dir'],text=True).strip()
command=['clang++','-std=c++20','-pthread','-O1','-g','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-resource-dir',str(resource),'-isystem',builtin+'/include',str(O/'model.cpp'),'-o',str(O/'model')]
subprocess.run(command,check=True,timeout=60)
subprocess.run([str(O/'model')],check=True,timeout=10)
report=dict(passed=True,ASan_UBSan=True,real_helpers_extracted_from_patch=True,source_sha256=hashlib.sha256(source.encode()).hexdigest(),
 patch_sha256=hashlib.sha256(patch.encode()).hexdigest(),checks=['early-no-kext-lock','readiness-transition-token','unknown-module','null-identifier',
 'existing-recursive-owner','allocation-failure-balanced','post-error-balanced','nonkernel-preserved','original-order-cycle','corrected-order-progress'],
 hardware=False,actual_XNU_runtime=False,scope='exact helper bodies with host mutexes and source-order assertions;native/QEMU/device still required')
(O/'qualified.json').write_text(json.dumps(report,indent=2)+'\n')
print(json.dumps(report,indent=2))
