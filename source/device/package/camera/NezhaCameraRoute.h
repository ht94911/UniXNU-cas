/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_ROUTE_H
#define NEZHA_CAMERA_ROUTE_H
#include "NezhaCameraLens.h"
#include "NezhaRouteProtocol.h"
struct NzRouteState {
    uint32_t available;
    uint64_t active, requested, issued;
    enum NzLens lens, target;
    bool negotiated;
};
/* Call under camera_mutex. Only the validated live path set may be exposed.
 * The request never grants permissions or issues sensor writes by itself. */
static inline bool nz_route_command(struct NzRouteState *s,struct NzRouteCommand *q)
{
    if (!s || !q || !s->active || q->version!=1) return false;
    if (q->op==NzRouteQuery) {
        if (q->lens || q->token || !s->available) return false;
        q->lens=s->lens;q->token=s->active;s->negotiated=true;
    } else if (q->op==NzRouteSelect) {
        if (!s->negotiated || q->lens<1 || q->lens>4 || !(s->available&(1u<<q->lens)) ||
            !q->token || q->token>UINT32_MAX) return false;
        if (s->lens==q->lens) {
            if (q->token!=s->active) return false;
            s->requested=0;s->target=(enum NzLens)0;
        } else {
            if (q->token<=s->issued || (q->lens==NzFront)!=(s->lens==NzFront)) return false;
            s->target=(enum NzLens)q->lens;s->issued=s->requested=q->token;
        }
    } else return false;
    q->available=s->available;
    return true;
}
static inline bool nz_route_complete(struct NzRouteState *s,enum NzLens lens,uint64_t token)
{
    if (s->target!=lens || !token || token!=s->requested) return false;
    s->active=token;s->lens=lens;s->target=(enum NzLens)0;s->requested=0;
    return true;
}
#endif
