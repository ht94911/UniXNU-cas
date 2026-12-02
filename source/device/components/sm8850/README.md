# SM8850 support for UniXNU

Shared CPU affinities, GICv3 resources and the 19.2 MHz architectural timer for
Qualcomm SM8850 (Kaanapali). Device repositories supply RAM, reserved regions,
enabled CPUs, peripheral wiring and board policy.

- CPUs: MPIDR 0x0-0x500 (six cores) and 0x10000, 0x10100 (prime cluster in
  Affinity2), PSCI over SMC. All disabled here; the board enables what it uses.
- GICv3: GICD 0x17000000/0x10000, GICR 0x17080000/0x200000, redistributor
  stride 0x40000. Upstream ArmCpu 9066b53 accepts stride 0x40000 from the
  `redistributor-stride` property and matches redistributors on GICR_TYPER
  affinity including Aff2.
- Timer: 19.2 MHz, virtual timer PPI 11 (INTID 27).
- `patches/xnu/native-smp-wide-affinity.patch` (from UniXNU-myron c156a57):
  XNU's reset handler and `ml_get_cpu_number` match on Aff0-Aff2, so the
  0x10000/0x10100 cores can start.

Values come from the Xiaomi 17 Ultra (nezha) live device tree. Integrate by
setting `board.soc_source = "sm8850"`, including `dts/sm8850.dtsi`, and adding
`configs/sm8850.config` and `patches/xnu/series` to the ordered lists.

Note: upstream ArmCpu 9066b53 still needs the Darwin assembler separator fix
(see the cas/umi `darwin-asm-separators.patch`); the device applies it.


## DSI embedded FIFO preparation

`include/Sm8850DsiFifo.h` implements a bounded, callback-based command FIFO
transaction for a separately qualified controller route. It is currently
unselected in `soc.toml`; no live controller is accessed by this source change.
Register protocol references are [OnePlusOSS SM8850 display drivers](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/tree/5ab2a689ff87d7d28c511f1762cf41c1b90d965a/vendor/qcom/opensource/display-drivers/msm/dsi)
at `5ab2a689ff87d7d28c511f1762cf41c1b90d965a` (`dsi_ctrl_hw_cmn.c`,
`dsi_ctrl_reg.h` and `dsi_ctrl.c`). Board DCS payload and wait policy stay in the device.

The adapter must first prove inherited clocks, controller identity/control words
and exclusive command ownership. The transport refuses a busy controller, stale
completion/error, existing FIFO use, preexisting broadcast configuration.
The paired path preflights both controllers before its first write, stages both
FIFOs with the original broadcast/master bits and triggers the slave before the
master. Both completions are required before either configuration is restored. It sends
two FIFO words, observes DMA_DONE, then resets
only its completed command FIFO and restores inherited command/IRQ-mask state.
Unrelated write-one-to-clear status bits are preserved. Failure, timeout or lost
ownership blocks subsequent requests; no automatic reset or retry occurs.

The original `sm_dsi_observe(t, lease_epoch, now_us)` and
`sm_dsi_poll(t, lease_epoch, now_us)` APIs retain a5000us default budget.
`sm_dsi_pair_poll` still calls that default observe API for both controllers.
The new `sm_dsi_observe_budget(t, lease_epoch, now_us, budget_us)` and
`sm_dsi_poll_budget(t, lease_epoch, now_us, budget_us)` APIs let a single-controller
board caller select its own bounded wait, such as1200000us for a normal write.
The budget is an argument; no transfer, callback or proof layout member is added.

OEM [normal single-controller and broadcast-master writes](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/5ab2a689ff87d7d28c511f1762cf41c1b90d965a/vendor/qcom/opensource/display-drivers/msm/dsi/dsi_ctrl.c#L405)
use the1200ms completion wait defined at `dsi_ctrl.c:41` and called at417-419.
Its [IRQ handler](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/5ab2a689ff87d7d28c511f1762cf41c1b90d965a/vendor/qcom/opensource/display-drivers/msm/dsi/dsi_ctrl.c#L3151)
completes on DMA_DONE alone. The [broadcast nonmaster atomic polling path](https://github.com/OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8850/blob/5ab2a689ff87d7d28c511f1762cf41c1b90d965a/vendor/qcom/opensource/display-drivers/msm/dsi/dsi_ctrl_hw_cmn.c#L1172)
uses5000us and the same DONE-only predicate. Accordingly, observe continues reading
INT and STATUS and checking their error bits, but DMA_BUSY does not add a completion
condition. Preflight still refuses a busy controller before any write.

The caller supplies monotonic `now_us` and owns the existing `began_us` origin.
`sm_dsi_begin` initially stores its preflight timestamp; a board choosing a
post-trigger origin must set `began_us` from its own timestamp after a successful
trigger. The shared helper samples no clock, does not rebase the origin, and
times out when `now_us - began_us >= budget_us` without extending the deadline.
The normal OEM wait and atomic helper start at their post-transfer invocation,
so budget selection and start-time selection are separate board decisions.

`tests/dsi-fifo.c` retains98 W1C/read/program/cleanup, lease and paired cases;
its original DONE-plus-BUSY expectation now follows the OEM completion predicate.
`tests/dsi-fifo-budget.c` adds18 cases for default5000us and explicit1200000us,
DONE/BUSY coexistence, caller origins, boundary completion, errors and read failures.
It records actual IO operations and compares default wrappers with explicit5000us.
Run `python3 tests/dsi-fifo-budget.py`; GCC ASan/UBSan results are written to
`build/dsi-fifo005-host/qualified.json` and its logs. These models verify software
protocol/ownership behavior; clocks, MMIO mapping, native ABI and physical panel
brightness still require their own qualification.
Restored command registers and IRQ masks are read back before completion.
A hardware adapter and the actual single-versus-split panel route remain required.

The board selects HS or LP transfer explicitly. The inherited LP bit is saved
and restored;it is not mistaken for proof of the desired brightness transfer
mode. Actual stock Android DSI0 sampled DMA control0x14000000,and the selected
brightness policy requests HS according to its DT dsi_hs_mode property.

Host result: [005 source qualification](docs/dsi-fifo005-qualification.json).

## Shared resources for ALS006

Four shared resource files are reused unchanged from SM8850 revision
`703d7b4bb00904b4a6e5d96f9e9bf72eec170f6b`. They provide a common APPS
configuration lock, scoped resource leases, the SMEM mutex gate and the sole
IPCC receive dispatcher. Participating GPU, USB, touch and sensor callers must
use the same owner and lock.

This source-only preparation leaves the005 DSI helper intact. No existing
consumer is connected and no archive is selected. The actual SSC edge and
endpoint still require evidence before backend integration and native/hardware
qualification. Exact source blobs, hashes and preserved005 inputs are recorded
in [ALS006 resource reuse](docs/als006-resources-reuse.json).
