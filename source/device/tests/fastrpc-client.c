/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "QcomFastRpc.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static _Alignas(4096) uint8_t memory[QCOM_RPC_SLOTS*QCOM_RPC_SLOT_BYTES];
static QcomGlinkChannel channel;static uint8_t sent[40];static unsigned sends,cleans,invalidates;static int blocked;
static uint64_t g64(const uint8_t *p) {uint64_t x=0;for (unsigned i=0;i<8;++i) x|=(uint64_t)p[i]<<(8*i);return x;}
static void p32(uint8_t *p,uint32_t x) {for (unsigned i=0;i<4;++i) p[i]=(uint8_t)(x>>(8*i));}
static void p64(uint8_t *p,uint64_t x) {p32(p,(uint32_t)x);p32(p+4,(uint32_t)(x>>32));}
QcomGlinkChannel *qcom_glink_channel(QcomGlink *g,const char *name,uint32_t size,uint32_t count,
                                     uint8_t *storage,const QcomGlinkClient *client,void *ctx,int open) {
    assert(g && !strcmp(name,"fastrpcglink-apps-dsp") && size==385 && count==8 && storage && !open);
    channel.client=*client;channel.context=ctx;return &channel;
}
int qcom_glink_send(QcomGlink *g,QcomGlinkChannel *c,const void *data,uint32_t bytes) {
    assert(g && c==&channel && bytes==40);if (blocked) return QcomGlinkAgain;
    memcpy(sent,data,40);++sends;return 0;
}
static int sync_mem(void *ctx,uint32_t off,uint32_t bytes,int device) {
    assert(!ctx && off%QCOM_RPC_SLOT_BYTES==0 && bytes<=QCOM_RPC_SLOT_BYTES);if (device) ++cleans;else ++invalidates;return 0;
}
static void response(uint64_t ctx,int32_t result,unsigned flags,unsigned bytes) {
    uint8_t b[24]={0};p64(b,ctx);p32(b+8,(uint32_t)result);p32(b+12,flags);p32(b+20,2);
    channel.client.receive(channel.context,&channel,b,bytes);
}
int main(void) {
    QcomFastRpc r={0};QcomGlink g={0};QcomRpcOps ops={0,sync_mem};uint32_t token=0,input=0x3344;int32_t value=-1;
    assert(!qcom_rpc_prepare(&r,&g,memory,sizeof memory,UINT64_C(0x0500000070000000),44,45,&ops));
    QcomRpcArg attach={&input,4};assert(qcom_rpc_begin(&r,1,0x10000,&attach,1,1,0,5000000,&token)==QcomRpcAgain);
    channel.client.state(channel.context,&channel,1);assert(!qcom_rpc_begin(&r,1,0x10000,&attach,1,1,0,5000000,&token));
    assert(token==1 && cleans==1 && g64(memory+8)==4 && g64(memory+16+8)==UINT64_C(0x0500000070000000));
    assert(r.call[0].metadata_bytes==524 && r.call[0].offset[0]==640 && !memcmp(memory+640,&input,4));
    blocked=1;assert(!qcom_rpc_poll(&r,1) && !sends && r.call[0].state==QcomRpcQueued);
    blocked=0;assert(!qcom_rpc_poll(&r,2) && sends==1 && sent[0]==0 && sent[4]==45 && g64(sent+24)==UINT64_C(0x0500000070000000));
    response(r.call[0].context+0x10000,0,0,16);assert(r.stale==1 && !r.received);
    response(r.call[0].context,0,1,24);assert(r.early==1 && !r.received && !invalidates);
    response(r.call[0].context,0,3,24);assert(r.received==1 && invalidates==1 && !qcom_rpc_take(&r,token,&value) && value==0);
    uint8_t out[7]={0};QcomRpcArg args[2]={{&input,4},{out,sizeof out}};
    assert(!qcom_rpc_begin(&r,8,0x2010100,args,2,0,10,5000000,&token));assert(!qcom_rpc_poll(&r,11));
    assert(sent[0]==44 && (r.call[0].context&15)==2);memcpy(memory+r.call[0].offset[1],"actual!",7);
    response(r.call[0].context,0,0,16);assert(!memcmp(out,"actual!",7) && !qcom_rpc_take(&r,token,&value));
    /* EARLY_RESPONSE completes only after the DSP publishes the poll word.
     * The actual output buffer must remain unchanged while that word is0. */
    memset(out,0,sizeof out);unsigned before=r.received;
    assert(!qcom_rpc_begin(&r,8,0x2010100,args,2,0,12,5000000,&token));assert(!qcom_rpc_poll(&r,13));
    uint32_t poll=2*40+16*8+64*4;
    memcpy(memory+r.call[0].offset[1],"polled!",7);response(r.call[0].context,0,1,24);
    assert(!qcom_rpc_poll(&r,14) && r.received==before && !out[0]);
    assert(qcom_rpc_take(&r,token,&value)==QcomRpcAgain);
    p32(memory+poll,0xabbccdde);assert(!qcom_rpc_poll(&r,15) && r.received==before+1);
    assert(!memcmp(out,"polled!",7) && !qcom_rpc_take(&r,token,&value) && !value);
    /* The early response's real error is retained by EARLY_WAKEUP_POLL. */
    assert(!qcom_rpc_begin(&r,8,0x2010100,args,2,0,16,5000000,&token));assert(!qcom_rpc_poll(&r,17));
    response(r.call[0].context,-7,1,24);p32(memory+poll,0xabbccdde);
    memset(out,0,sizeof out);assert(!qcom_rpc_poll(&r,18) && !out[0]);
    assert(!qcom_rpc_take(&r,token,&value) && value==-7);
    /* POLL_RESPONSE means successful completion in the downstream driver. */
    assert(!qcom_rpc_begin(&r,8,0x2010100,args,2,0,19,5000000,&token));assert(!qcom_rpc_poll(&r,20));
    memcpy(memory+r.call[0].offset[1],"word-ok",7);response(r.call[0].context,-7,1,24);p32(memory+poll,0xdecaf);
    assert(!qcom_rpc_poll(&r,21) && !qcom_rpc_take(&r,token,&value) && !value && !memcmp(out,"word-ok",7));
    /* A user scheduling hint alone cannot turn a poll word into completion. */
    assert(!qcom_rpc_begin(&r,8,0x2010100,args,2,0,22,5000000,&token));assert(!qcom_rpc_poll(&r,23));
    response(r.call[0].context,0,2,24);p32(memory+poll,0xdecaf);before=r.received;
    assert(!qcom_rpc_poll(&r,24) && r.received==before && qcom_rpc_take(&r,token,&value)==QcomRpcAgain);
    response(r.call[0].context,0,3,24);assert(!qcom_rpc_take(&r,token,&value));
    assert(qcom_rpc_begin(&r,1,0x10001,args,2,0,12,5,&token)==QcomRpcArgument);
    assert(!qcom_rpc_begin(&r,7,0x05000000,0,0,0,25,5,&token));assert(!qcom_rpc_poll(&r,26));
    assert(qcom_rpc_poll(&r,30)==QcomRpcTimeout && r.call[0].state==QcomRpcRetained);
    assert(qcom_rpc_take(&r,token,&value)==QcomRpcTimeout);
    puts("FastRPC: downstream metadata, SID56 address, PD2 context, PID0 attach, backpressure, early/final response, published poll words, real errors, output and retained timeout passed");
}
