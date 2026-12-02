// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/nezha27-input/NezhaHidPacing.h"
#include <assert.h>
#include <string.h>
struct queue {struct nezha_touch_frame f[2048];unsigned count,at,calls;};
static bool next(void *arg,struct nezha_touch_frame *out) {
    struct queue *q=arg;++q->calls;
    if(q->at==q->count)return false;
    *out=q->f[q->at++];return true;
}
static void add(struct queue *q,unsigned active,unsigned position) {
    assert(q->count<2048);struct nezha_touch_frame *f=&q->f[q->count++];
    f->sequence=q->count;f->active=active;
    for(unsigned id=0;id<10;++id){f->x[id]=(uint16_t)position;f->y[id]=(uint16_t)(position+1);}
}
int main(void) {
    struct queue q={0};struct nezha_hid_pacer p={0};
    assert(!nezha_hid_pick(&p,next,&q));
    // A fast down/up remains two distinct reports, in producer order.
    add(&q,1,10);add(&q,0,10);
    assert(nezha_hid_pick(&p,next,&q)&&p.pending.active==1&&p.pending.sequence==1);nezha_hid_commit(&p);
    assert(nezha_hid_pick(&p,next,&q)&&p.pending.active==0&&p.pending.sequence==2);nezha_hid_commit(&p);
    // Contact identity changes are never position-coalesced.
    memset(&q,0,sizeof(q));memset(&p,0,sizeof(p));
    for(unsigned i=0;i<1024;++i)add(&q,i,i);
    for(unsigned i=0;i<1024;++i){assert(nezha_hid_pick(&p,next,&q)&&p.pending.active==i);nezha_hid_commit(&p);}
    // A full board queue of position updates drains to its newest position,
    // while retaining the first release as lookahead.
    memset(&q,0,sizeof(q));memset(&p,0,sizeof(p));p.delivered.active=1;
    for(unsigned i=0;i<63;++i){add(&q,1,i+1);}
    add(&q,0,99);
    assert(nezha_hid_pick(&p,next,&q)&&p.pending.active==1&&p.pending.x[0]==63&&p.has_lookahead);
    assert(q.calls<=64&&p.coalesced==62);nezha_hid_commit(&p);
    assert(nezha_hid_pick(&p,next,&q)&&p.pending.active==0);nezha_hid_commit(&p);
    // An uncommitted report remains identical and does not consume another
    // producer frame;error handling can stop without losing the edge.
    memset(&q,0,sizeof(q));memset(&p,0,sizeof(p));add(&q,1,40);add(&q,0,40);
    assert(nezha_hid_pick(&p,next,&q));struct nezha_touch_frame held=p.pending;unsigned calls=q.calls;
    for(unsigned i=0;i<100;++i){assert(nezha_hid_pick(&p,next,&q));assert(!memcmp(&held,&p.pending,sizeof(held))&&q.calls==calls);}
    // Oversized fixture input cannot monopolize one callback.
    memset(&q,0,sizeof(q));memset(&p,0,sizeof(p));p.delivered.active=1;
    for(unsigned i=0;i<2048;++i)add(&q,1,i+1);
    assert(nezha_hid_pick(&p,next,&q)&&q.calls==64&&q.at==64&&p.pending.x[0]==64);
    // Sequence-only changes and inactive coordinates are not a new contact
    // sample;real down,move,ID replacement and lift are distinguishable.
    struct nezha_touch_frame a={0},b={0};a.sequence=1;b.sequence=2;b.x[9]=50;
    assert(nezha_hid_same_contacts(&a,&b));b.active=1;assert(!nezha_hid_same_contacts(&a,&b));
    a=b;b.x[0]++;assert(!nezha_hid_same_contacts(&a,&b));b=a;b.active=2;assert(!nezha_hid_same_contacts(&a,&b));b=a;b.active=0;assert(!nezha_hid_same_contacts(&a,&b));
    return 0;
}
