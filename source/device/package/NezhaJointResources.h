/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef NEZHA_JOINT_RESOURCES_H
#define NEZHA_JOINT_RESOURCES_H

/* Unified board SMMU reservations across all native SM8850 owners:
 *  - Audio (ADSP):        bank 7,  ASID 0xfe00, slots 9..12,  SIDs 0x1001/0x1081/0x1041/0x1061 (ledger 4)
 *  - Baseband/GNSS (MSS): bank 8,  ASID 0xfe01, slots 13..14, SIDs 0x04a0/0x04a2               (ledger 11)
 *  - Sensor/ALS (ADSP):   bank 9,  ASID 0xfe02, slots 15..18, SIDs 0x1005/0x1085/0x1045/0x1065 (ledger 13)
 *  - Camera (IFE):        bank 10, ASID 0xfc00, slot 80,      SID  NezhaCameraIfeSid           (ledger 12)
 * Radio allocators must not claim any of these banks or slots before their owners start. */
enum {
    NezhaAudioSmmuBank = 7,
    NezhaBasebandSmmuBank = 8,
    NezhaSensorSmmuBank = 9,
    NezhaSensorSmmuAsid = 0xfe02,
    NezhaSensorFirstSlot = 15,
    NezhaSensorLastSlot = 18,
    NezhaCameraSmmuBank = 10,
    NezhaCameraSmmuSlot = 80,
    /* Same logical lease as Audio/ALS NaResourceAdspTcs. Serializes complete
     * asynchronous ADSP/ALS votes with radio votes without holding a mutex. */
    NezhaJointRscTransaction = 6,
    NezhaWcnResourceOwner = 0x5743
};
static inline int nezha_sensor_smmu_slot(unsigned slot)
{
    return (slot >= 9u && slot <= 18u) || slot == NezhaCameraSmmuSlot;
}
static inline int nezha_reserved_smmu_bank(unsigned bank)
{
    return bank >= NezhaAudioSmmuBank && bank <= NezhaCameraSmmuBank;
}

#ifdef __cplusplus
extern "C" {
#endif
/* Published only after the real WCN ARC transaction succeeds. Wi-Fi retains
 * this vote through radio toggles; ADSP/ALS must not erase it on proxy handover. */
unsigned nezha_wcn_lmx_level(void);
#ifdef __cplusplus
}
#endif

#endif
