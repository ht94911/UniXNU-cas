/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef NEZHA_IRIS_VPU4_NATIVE_SMMU_H
#define NEZHA_IRIS_VPU4_NATIVE_SMMU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct nezha_iris_smmu_pool {
    void     *uc_va;
    uint32_t  uc_iova;
    uint32_t  uc_bytes;

    void     *bitstream_va;
    uint32_t  bitstream_iova;
    uint32_t  bitstream_bytes;

    void     *internal_va;
    uint32_t  internal_iova;
    uint32_t  internal_bytes;

    void     *output_va;
    uint32_t  output_iova;
    uint32_t  output_bytes;

    uint32_t  fault_status;
    uint64_t  fault_addr;
};

int nezha_iris_smmu_setup(struct nezha_iris_smmu_pool *out);
void *nezha_iris_smmu_va(uint32_t iova, uint32_t bytes);
int nezha_iris_smmu_copy_from_user(uint32_t iova, uint64_t user_addr, uint32_t bytes);
int nezha_iris_smmu_copy_to_user(uint32_t iova, uint64_t user_addr, uint32_t bytes);
int nezha_iris_smmu_zero(uint32_t iova, uint32_t bytes);
void nezha_iris_smmu_sync_for_device(uint32_t iova, uint32_t bytes);
void nezha_iris_smmu_sync_for_cpu(uint32_t iova, uint32_t bytes);
uint32_t nezha_iris_smmu_fault_status(uint64_t *out_far);
void nezha_iris_smmu_quiesce(void);

#ifdef __cplusplus
}
#endif
#endif
