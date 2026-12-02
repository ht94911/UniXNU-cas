// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <string.h>
#include "../package/nezha27-input/NezhaBrightnessUiTest.h"
static uint32_t xy(unsigned x,unsigned y){return x<<16|y;}
static uint64_t motion(unsigned x,unsigned y,unsigned ms){return (uint64_t)ms<<32|xy(x,y);}
static void action(struct nzui_state *s,unsigned kind,unsigned x0,unsigned y0,unsigned x1,unsigned y1,unsigned ms,uint64_t tick) {
    struct nzui_action a;assert(nzui_decode(kind,xy(x0,y0),motion(x1,y1,ms),s->action.token+1,&a));
    nzui_begin(s,&a,tick,100);
}
int main(void) {
    struct nzui_action a,b;memset(&a,0x5a,sizeof(a));b=a;
    assert(!nzui_decode(0,0,0,1,&a) && !memcmp(&a,&b,sizeof(a)));
    assert(!nzui_decode(NZUI_TAP,xy(1200,1),motion(1200,1,100),1,&a));
    assert(!nzui_decode(NZUI_TAP,xy(10,20),motion(11,20,100),1,&a));
    assert(!nzui_decode(NZUI_TAP,xy(10,20),motion(10,20,79),1,&a));
    assert(!nzui_decode(NZUI_SWIPE,xy(10,20),motion(10,20,100),1,&a));
    assert(!nzui_decode(NZUI_SWIPE,xy(10,20),motion(100,200,1201),1,&a));
    assert(!nzui_decode(NZUI_KEY,NEZHA_KEY_VOLUP,(uint64_t)100<<32,1,&a));
    assert(!nzui_decode(NZUI_KEY,NEZHA_KEY_HOME|NEZHA_KEY_POWER,(uint64_t)100<<32,1,&a));
    assert(!nzui_decode(NZUI_KEY,NEZHA_KEY_POWER,((uint64_t)100<<32)|1,1,&a));
    assert(!nzui_decode(NZUI_KEY,NEZHA_KEY_POWER,(uint64_t)301<<32,1,&a));
    assert(!nzui_decode(NZUI_KEY,NEZHA_KEY_POWER,(uint64_t)100<<32,0,&a));
    assert(nzui_decode(NZUI_SWIPE,xy(1199,2607),motion(0,0,1200),1,&a));
    struct nzui_state s;memset(&s,0,sizeof(s));struct nezha_touch_frame f,unchanged;
    action(&s,NZUI_TAP,100,200,100,200,100,1000);
    memset(&f,0x5a,sizeof(f));unchanged=f;
    assert(nzui_touch(&s,1000,0,0,&f)==NZUI_WAIT && !memcmp(&f,&unchanged,sizeof(f)));
    assert(nzui_touch(&s,1000,0,1,&f)==NZUI_FRAME && f.active==1 && f.x[0]==100 && f.y[0]==200);
    uint32_t down=f.sequence;assert(s.emitted==1 && !s.acked && s.pending==down);
    assert(nzui_touch(&s,1100,0,1,&f)==NZUI_WAIT && s.emitted==1);
    nzui_ack(&s,down+99,1,0);assert(s.pending==down);
    nzui_ack(&s,down,1,0);assert(!s.pending && s.acked==1 && !s.release_confirmed);
    assert(nzui_touch(&s,1099,0,1,&f)==NZUI_WAIT);
    assert(nzui_touch(&s,1100,0,1,&f)==NZUI_FRAME && !f.active && s.phase==NZUI_LIFTING);
    assert(!s.release_confirmed && s.emitted==2);nzui_ack(&s,f.sequence,0,0);
    assert(s.phase==NZUI_DONE && s.release_confirmed && s.acked==2);
    action(&s,NZUI_SWIPE,500,1000,100,200,100,2000);
    assert(nzui_touch(&s,2000,0,1,&f)==NZUI_FRAME);nzui_ack(&s,f.sequence,1,0);
    assert(nzui_touch(&s,2000,0,1,&f)==NZUI_WAIT); // no unchanged MOVE may await a suppressed HID report
    assert(nzui_touch(&s,2050,0,1,&f)==NZUI_FRAME && f.x[0]==300 && f.y[0]==600);
    nzui_ack(&s,f.sequence,1,0);
    assert(nzui_touch(&s,2100,0,1,&f)==NZUI_FRAME && f.active && f.x[0]==100 && f.y[0]==200);
    nzui_ack(&s,f.sequence,1,0);assert(nzui_touch(&s,2101,0,1,&f)==NZUI_FRAME && !f.active);
    nzui_ack(&s,f.sequence,0,0);assert(s.release_confirmed);
    action(&s,NZUI_TAP,100,200,100,200,100,3000);
    assert(nzui_touch(&s,3000,1,1,&f)==NZUI_PASS && s.phase==NZUI_CANCELLED && !s.emitted);
    action(&s,NZUI_SWIPE,0,0,1199,2607,100,4000);
    assert(nzui_touch(&s,4000,0,1,&f)==NZUI_FRAME);down=f.sequence;s.cancelled=true;
    assert(nzui_touch(&s,4010,0,1,&f)==NZUI_WAIT);nzui_ack(&s,down,1,0);
    assert(nzui_touch(&s,4011,0,1,&f)==NZUI_FRAME && !f.active);nzui_ack(&s,f.sequence,0,0);
    assert(s.phase==NZUI_CANCELLED && s.release_confirmed);
    action(&s,NZUI_TAP,100,200,100,200,100,UINT64_MAX-49);
    assert(nzui_touch(&s,UINT64_MAX-49,0,1,&f)==NZUI_FRAME);nzui_ack(&s,f.sequence,1,0);
    assert(nzui_touch(&s,20,0,1,&f)==NZUI_WAIT);
    assert(nzui_touch(&s,51,0,1,&f)==NZUI_FRAME && !f.active);nzui_ack(&s,f.sequence,0,0);
    action(&s,NZUI_TAP,100,200,100,200,100,5000);
    assert(nzui_touch(&s,5000,0,1,&f)==NZUI_FRAME);nzui_ack(&s,f.sequence,1,-123);
    assert(s.phase==NZUI_FAULT && s.acked==1 && !s.succeeded && !s.release_confirmed && nzui_touch(&s,6000,0,1,&f)==NZUI_PASS);
    assert(nzui_decode(NZUI_KEY,NEZHA_KEY_POWER,(uint64_t)100<<32,99,&a));nzui_begin(&s,&a,7000,100);
    uint32_t mask,seq;assert(nzui_key(&s,7000,0,1,&mask,&seq) && mask==NEZHA_KEY_POWER && seq);
    down=seq;assert(nzui_key(&s,7050,0,1,&mask,&seq) && mask==NEZHA_KEY_POWER && !seq);
    nzui_ack(&s,down,NEZHA_KEY_POWER,0);
    assert(nzui_key(&s,7099,0,1,&mask,&seq) && mask==NEZHA_KEY_POWER && !seq);
    assert(nzui_key(&s,7100,0,1,&mask,&seq) && !mask && seq);nzui_ack(&s,seq,0,0);
    assert(s.phase==NZUI_DONE && s.release_confirmed);
    a.token++;nzui_begin(&s,&a,8000,100);assert(nzui_key(&s,8000,0,1,&mask,&seq));nzui_ack(&s,seq,NEZHA_KEY_POWER,0);
    assert(nzui_key(&s,8001,1,1,&mask,&seq) && !mask && seq);nzui_ack(&s,seq,NEZHA_KEY_POWER,0);
    assert(s.phase==NZUI_CANCELLED && !s.release_confirmed && s.last_wire_mask==NEZHA_KEY_POWER);
    return 0;
}
