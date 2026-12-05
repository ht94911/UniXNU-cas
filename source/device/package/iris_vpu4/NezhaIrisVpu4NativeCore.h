/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef NEZHA_IRIS_VPU4_NATIVE_CORE_H
#define NEZHA_IRIS_VPU4_NATIVE_CORE_H

#include "NezhaIrisVpu4Ioctl.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int nezha_iris_core_boot(void);
void nezha_iris_core_get_info(struct nezha_iris_info *out);
int nezha_iris_core_session_open(struct nezha_iris_session_open *req);
int nezha_iris_core_session_decode(struct nezha_iris_decode_req *req);
int nezha_iris_core_session_flush(struct nezha_iris_session_ctl *req);
int nezha_iris_core_session_close(struct nezha_iris_session_ctl *req);
void nezha_iris_core_close_all_for_owner(void);
void nezha_iris_core_on_proc_close(int pid);

#ifdef __cplusplus
}
#endif
#endif
