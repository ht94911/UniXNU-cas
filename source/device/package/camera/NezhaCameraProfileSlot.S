/* SPDX-License-Identifier: MIT */
/* Same empty native-slot pattern as NezhaGpuFirmwareSlot.S. Local stock
 * inputs (N27CAM04 wide or N27CAM05 multi-sensor pack) are inserted before
 * strict prelink and never enter source-only CI. */
.section __DATA_CONST,__nezcam
.p2align 12
.globl _nezha_camera_profile_slot
_nezha_camera_profile_slot:
.space 524288
.section __DATA_CONST,__const
.p2align 3
.globl _nezha_camera_profile_slot_size
_nezha_camera_profile_slot_size:
.quad 524288
