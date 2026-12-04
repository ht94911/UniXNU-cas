/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Empty native firmware slot (same pattern as NezhaGpuFirmwareSlot.S / NezhaCameraProfileSlot.S).
 * Local device-extracted vpu40_2v.mbn is injected locally before strict prelink and NEVER enters CI. */
.section __DATA_CONST,__neziris
.p2align 12
.globl _nezha_iris_vpu_fw_slot
_nezha_iris_vpu_fw_slot:
.space 2621440
.section __DATA_CONST,__const
.p2align 3
.globl _nezha_iris_vpu_fw_slot_size
_nezha_iris_vpu_fw_slot_size:
.quad 2621440
