/* SPDX-License-Identifier: MIT
 * Dual rear paths, single logical stream. Caller serializes all mutations
 * under the route lock. No hardware is started or released by this file.
 * Physical leases, logical selection epochs and frame times are independent.
 */
#ifndef NEZHA_CAMERA_HANDOFF_H
#define NEZHA_CAMERA_HANDOFF_H
#include "NezhaCameraRoute.h"

struct NzHandoff {
    struct NzRouteState route;
    uint64_t selected_after;
    uint64_t published_time;
    uint64_t expected_path;
};
struct NzReadyFrame {
    uint64_t lease,sequence,completed,epoch;
    uint32_t bytes;
    bool exposure_confirmed;
};
static inline bool nz_handoff_open(struct NzHandoff *h,const struct NzRoutes *paths,
    uint32_t mask,uint64_t initial)
{
    if (!h || !paths || !initial || initial>UINT32_MAX || !(mask&(1u<<NzWide)) ||
        (mask&~0x1cu) || !paths->live || paths->live!=paths->paths[0].token ||
        !paths->paths[0].ready || paths->paths[0].lens!=NzWide || h->route.active) return false;
    h->route.available=mask;h->route.negotiated=true;
    h->route.active=h->route.issued=initial;h->route.lens=NzWide;
    h->published_time=paths->paths[0].last_time;
    return true;
}
static inline bool nz_handoff_request(struct NzHandoff *h,const struct NzRoutes *paths,
    struct NzRouteCommand *cmd,uint64_t after)
{
    if (!h || !paths || !cmd || after<h->published_time || after<h->selected_after ||
        cmd->op!=NzRouteSelect || cmd->lens==NzFront) return false;
    unsigned slot=cmd->lens==NzWide?0u:1u;
    const struct NzPath *path=&paths->paths[slot];
    if (!path->token || path->lens!=(enum NzLens)cmd->lens) return false;
    if (!nz_route_command(&h->route,cmd)) return false;
    h->expected_path=h->route.requested?path->token:0;
    h->selected_after=after;
    return true;
}
static inline bool nz_handoff_cancel(struct NzHandoff *h,uint64_t request)
{
    /* A late failure from a retired lens must not cancel a new switch.
     * A warmup timeout ends only the request, never removes a lens. */
    if (!h || !request || h->route.requested!=request) return false;
    h->route.requested=0;h->route.target=(enum NzLens)0;h->expected_path=0;
    return true;
}
static inline bool nz_handoff_publish(struct NzHandoff *h,struct NzRoutes *paths,
    unsigned slot,const struct NzReadyFrame *frame,uint64_t *previous)
{
    if (!h || !paths || !frame || !previous || slot>1 || !frame->lease ||
        !frame->epoch || !h->route.active || !paths->live) return false;
    struct NzPath *path=&paths->paths[slot];
    if (!path->token || path->token!=frame->lease || frame->completed<=h->published_time ||
        ((slot==0)!=(path->lens==NzWide)) || path->lens==NzFront) return false;
    bool same=paths->live==frame->lease;
    if (same) {
        if (h->route.lens!=path->lens || h->route.active!=frame->epoch) return false;
    } else if (!frame->exposure_confirmed || frame->completed<=h->selected_after ||
               frame->lease!=h->expected_path || frame->epoch!=h->route.requested ||
               h->route.target!=path->lens) return false;
    if (!nz_first_frame(paths,frame->lease,frame->sequence,frame->completed,frame->bytes)) return false;
    *previous=0;
    if (!same) {
        if (!nz_route_complete(&h->route,path->lens,frame->epoch)) return false;
        *previous=paths->live;
        paths->live=frame->lease;
        h->expected_path=0;
    }
    h->published_time=frame->completed;
    return true;
}
#endif
