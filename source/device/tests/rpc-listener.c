/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "QcomRpcListener.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static _Alignas(4096) uint8_t memory[QCOM_RPC_SLOTS*QCOM_RPC_SLOT_BYTES];
static QcomGlinkChannel channel;static QcomRpcListener listener;static unsigned provider_calls;
static void p32(uint8_t *p,uint32_t x) {for (unsigned i=0;i<4;++i) p[i]=(uint8_t)(x>>(8*i));}
static void p64(uint8_t *p,uint64_t x) {p32(p,(uint32_t)x);p32(p+4,(uint32_t)(x>>32));}
QcomGlinkChannel *qcom_glink_channel(QcomGlink *g,const char *n,uint32_t s,uint32_t c,uint8_t *b,const QcomGlinkClient *cl,void *v,int o) {
    assert(g && n && s && c && b && !o);channel.client=*cl;channel.context=v;return &channel;
}
int qcom_glink_send(QcomGlink *g,QcomGlinkChannel *c,const void *p,uint32_t n) {assert(g && c && p && n==40);return 0;}
static int sync_mem(void *v,uint32_t at,uint32_t n,int to) {(void)v;(void)at;(void)n;(void)to;return 0;}
static int32_t provider(void *v,uint32_t h,uint32_t sc,QcomRpcArg *a,uint32_t n) {
    (void)v;assert(h==0x100 && sc==0x10100 && n==2 && a[0].bytes==3 && a[1].bytes==4);
    assert(!memcmp(a[0].data,"abc",3));memcpy(a[1].data,"real",4);++provider_calls;return 0;
}
static void finish(QcomFastRpc *r,uint32_t token,const uint8_t *primitive,uint32_t primitive_bytes,const uint8_t *payload,uint32_t payload_bytes) {
    unsigned i=token-1;QcomRpcCall *c=&r->call[i];assert(c->state==QcomRpcAwaiting);
    if (primitive) memcpy(memory+i*QCOM_RPC_SLOT_BYTES+c->offset[c->inbufs],primitive,primitive_bytes);
    if (payload) memcpy(memory+i*QCOM_RPC_SLOT_BYTES+c->offset[c->inbufs+1],payload,payload_bytes);
    uint8_t response[16]={0};p64(response,c->context);channel.client.receive(channel.context,&channel,response,sizeof response);
}
int main(void) {
    QcomFastRpc r={0};QcomGlink g={0};QcomRpcOps ops={0,sync_mem};QcomRpcProvider p={0,provider};
    assert(!qcom_rpc_prepare(&r,&g,memory,sizeof memory,UINT64_C(0x0500000070000000),1,1,&ops));
    assert(!qcom_listener_prepare(&listener,&r,&p));channel.client.state(channel.context,&channel,1);
    assert(qcom_listener_poll(&listener,0,0)==QcomRpcAgain && !listener.control_token);
    assert(!qcom_listener_poll(&listener,1,1));assert(r.call[listener.control_token-1].handle==1);
    finish(&r,listener.control_token,0,0,0,0);assert(!qcom_listener_poll(&listener,2,1));assert(listener.phase==QcomListenerInit);
    finish(&r,listener.control_token,0,0,0,0);assert(!qcom_listener_poll(&listener,3,1));
    assert(listener.phase==QcomListenerOpen && listener.listener_token && listener.control_token);
    assert(r.call[listener.listener_token-1].scalar==0x06020200 && r.call[listener.control_token-1].scalar==0x02020200);
    assert(r.call[listener.listener_token-1].message[4]==2 && r.call[listener.control_token-1].message[4]==1);
    uint8_t primitive[16]={0},payload[24]={0};p32(primitive,77);p32(primitive+4,0x100);p32(primitive+8,0x10100);p32(primitive+12,15);
    p32(payload,3);memcpy(payload+8,"abc",3);p32(payload+11,4);
    finish(&r,listener.listener_token,primitive,16,payload,15);
    assert(!qcom_listener_poll(&listener,4,1));assert(provider_calls==1 && listener.previous_context==77 && listener.output_bytes==12 && !memcmp(listener.output+8,"real",4));
    uint8_t opened[8]={0};p32(opened,0x9847);finish(&r,listener.control_token,opened,8,0,0);
    assert(!qcom_listener_poll(&listener,5,1) && listener.phase==QcomListenerRegister);
    assert(r.call[listener.control_token-1].handle==0x9847 && r.call[listener.control_token-1].scalar==0x02000000);
    finish(&r,listener.control_token,0,0,0,0);assert(!qcom_listener_poll(&listener,6,1) && listener.phase==QcomListenerRunning);
    assert(!qcom_listener_poll(&listener,UINT64_C(60000000),1)); /* empty next2 is a remote idle wait */
    assert(qcom_listener_poll(&listener,UINT64_C(60000001),0)==QcomRpcLost);
    assert(r.call[listener.listener_token-1].state==QcomRpcRetained);
    puts("Listener: actual attach/init2, concurrent next2/open, dynamic register handle, reverse input/output and PDR loss passed");
}
