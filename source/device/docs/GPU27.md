# GPU integration on the accepted078 desktop

The base is c2ea8ea2de281fd806d520621b5ac5c4881d08b5, payload08c40caf44a6.
That original package and its source stay unchanged. This is an independent copy,
not a claim of identical tested bytes.

Selective GPU input: f6234cc67d78f7880d1a5d16f9588063b809db72.
Reuse its A840 board power/GMU/HFI, maintained single-ring core, firmware slot,
real fence/readback and exact iPhone27 accelerator ABI. Do not import its old
064b Data, input, backlight, USB or whole board configuration.

Retain078's exact DTS, input implementation/ABI, backlight, USB, RAM-only seed,
root policy and four-entry menu. Only the kernel and necessary GPU integration
change. Fixed CPU/console tokens move to PE_builtin_boot_args without changing
their effective values; explicit arguments still override them.

First validation keeps CPU presentation and does not publish Metal until the
minimal real GPU task is qualified. CP_MEM_WRITE is not shader execution.
Keep complete logs, no fixed timer reset, one COM owner and complete protections.
The human granted the local phone window and takeover of the existing078
collector/controlled USB restart on2026-11-04. No partition flashing is needed.

Native/source checks, CP hardware, shader/Metal, desktop/touch regression and
main-package promotion have separate acceptance gates. None is passed here.

Native007 correctly refused the old USB consumer hash after adding the A840
IOBSD hook. Reuse the already-qualified a173ded consumer manifest: its only
diff from078's19030348 is consumer.json, with exactly the bsd_init.c hashes
and the existing GPU hook evidence changed. USB runtime, all OS patch bytes,
and the other eight consumer units remain unchanged. Keep the strict checker.

GPU004 booted with qualified078 inputs but did not reach userland. GMU/HFI/GX
and the real48-bit GPU context passed; the ring rejected its equivalent A8xx
constant because Apple kernel objects retained two addresses. A same-kernel
GPU-disabled control also remained before root/userland, so that startup
regression is separate from hardware initialization. Both controlled returns
passed Android/root/GPT/six-map/full-root checks; neither promotes the main.

The next source uses the existing bounded kernel-thread report for named
BSD/root initialization threads and adds entry/return diagnostics to existing
storage and late-display calls. Removing marked diagnostic blocks reproduces
078's complete original implementation. No load, policy, assertion or wait is
skipped. Logging-induced timing changes are not a stable startup fix.

GPU005 verified the ring correction on hardware: the real CP wrote64 words,
guards remained intact and fence3 completed/retired. It still did not reach
userland. Repeated actual stacks place BSD's keystore postModLoad and root's
IOStorageFamily load on the same OSKext recursive lock. Stock preModLoad keeps
the stalled-class lock until postModLoad, whose lookup takes the kext lock;
the normal loader takes the opposite order. The owner of the kext lock was not
captured, so the complete live cycle is not claimed.

The next patch orders only kernel-owned late registrations through the existing
recursive kext lock before the stalled lock. Early bootstrap with no kext lock
and ordinary nonkernel kext registrations retain their paths. The opaque handle
keeps the exact acquired token and failure cleanup releases in reverse order.
Ten host protocol checks pass, including a forced old-order cycle and corrected
progress; actual native/boot validation is still required. No wait is skipped
and no additional global mutex or reset is introduced.

GPU006 (Native010/source505063c) passed actual CP64/guards/fence3 again and
returned from the previously blocked keystore/storage registrations. Root,
4GiB RAM Data and userland started; the human confirmed the desktop. Opening
Settings hung as on original078; the human explicitly deferred Settings.
Controlled USB return and complete Android/17/root protection passed. Retain
006 as the next diagnostic base, not a complete GPU/Metal or main promotion.

The next candidate selects `nezha-gpu-metal=2`: publish the accelerator for
the maintained plugin's diagnostic discovery, while keeping CPU display
presentation and not enabling the plugin's publish marker. The existing
plugin starts its real GPU/Turnip/Metal checks on a separate worker and returns
nil to discovery. Mode1 remains actual UI rendering; mode0 remains off; other
values are rejected. No shader or Metal pass is inferred from publication.
The GPU enable default moves to the existing builtin table to keep the explicit
line below1000 bytes while adding `sheng-gpu-addon=1`. Addon files go only into
the independent RAM Data using the existing loader/installer; no new phone
file allocation or17 change is authorized by this work.

The prelink tool's source-POST-safe file-prefix preservation saves22.7MiB in
the006 image's late zero-fill mappings (77 host tests and memory equivalence
passed). The POST code/check and virtual addresses stay unchanged. Actual
compact-kernel/QEMU/device qualification and plugin/owner trust closure remain
mandatory before the new GPU007 candidate may be started.

2026-11-05: the human explicitly selects the current GPU011/012 implementation for the iPhone27 main package and requests enabled independent persistent Data. GPU012 later stopped making GPU progress; Settings also has an independent network-interface wait. Those issues are retained, not declared fixed by main selection. This source changes only the persistent Data integration, normal XNU shutdown requirement and boot policy: overlay/automatic diagnostic takeover/Settings auto tap stay off. GPU, Metal, touch and the 4GiB seed retain their fixed inputs. Source host checks pass; native and persistent hardware checks are pending.
