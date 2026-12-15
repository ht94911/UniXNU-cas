/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8850 Apps SMMU Bank 11 dynamic 4K LPAE owner for Qualcomm Iris VPU 4.0. */
#ifndef NEZHA_IRIS_VPU4_NATIVE_SMMU_H
#define NEZHA_IRIS_VPU4_NATIVE_SMMU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
class IOMemoryDescriptor;
extern "C" {
#endif

struct nezha_iris_smmu_dyn_info {
    void     *uc_va;
    uint32_t  uc_iova;
    uint32_t  uc_bytes;
    uint32_t  num_out_slots;
    uint32_t  fault_status;
    uint64_t  fault_addr;
};

int nezha_iris_smmu_setup_dyn(struct nezha_iris_smmu_dyn_info *out);
void nezha_iris_smmu_sync_tlb(void);
void nezha_iris_smmu_unmap_pages(uint64_t iova, uint32_t num_pages);
void nezha_iris_smmu_clean_ptes(uint64_t iova, uint32_t num_pages);
uint32_t nezha_iris_smmu_fault_status(uint64_t *out_far);
void nezha_iris_smmu_quiesce(void);

#ifdef __cplusplus
}
/* C++ IOMemoryDescriptor zero-copy mapping helpers (caller serializes IOVA slot ownership;
 * SMMU page-table + TLBI operations are internally serialized by Bank 11 lock). */
bool nezha_iris_smmu_prepare_ptes(IOMemoryDescriptor *desc, uint64_t bytes, uint64_t *ptes);
bool nezha_iris_smmu_map_pages(uint64_t iova, IOMemoryDescriptor *desc,
                               uint32_t num_pages, const uint64_t *prepared_ptes = nullptr);
bool nezha_iris_smmu_fill_ptes(uint64_t iova, IOMemoryDescriptor *desc, uint32_t num_pages);
#endif
#endif /* NEZHA_IRIS_VPU4_NATIVE_SMMU_H */
