// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
// 21H461 selector 6: high bit requests a nonblocking query. Mode 0 waits
// for presentation/refresh, mode 1 for a submitted generation, mode 2 for drain.
// Only a generation actually copied AND retired may use the software refresh
// clock. A tick never completes a future/pending GPU generation.
static inline int nezha_display_refresh_ready(uint32_t target,uint32_t flags,
    uint32_t completed,uint32_t presented,int copied,int ticked) {
    return (flags&0x80000000u) && (flags&0x7fffffffu)==0 &&
        copied && ticked && target==completed && target==presented;
}
