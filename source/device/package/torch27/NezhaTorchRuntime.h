/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef NEZHA_TORCH_RUNTIME_H
#define NEZHA_TORCH_RUNTIME_H

#include <sys/types.h>
#include <sys/vnode.h>
#include <sys/namei.h>

#ifdef __cplusplus
extern "C" {
#endif

void nezha_torch_start(void);
int nezha_torch_prepare_shutdown(void);
boolean_t nezha_torch_vnode(vfs_context_t ctx, vnode_t vp, struct componentname *cnp);

#ifdef __cplusplus
}
#endif
#endif
