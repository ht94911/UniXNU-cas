/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "QcomPdr.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static uint8_t sent[512];static uint32_t sent_bytes,sends;static int blocked;
static void p16(uint8_t *p,uint32_t x) {p[0]=(uint8_t)x;p[1]=(uint8_t)(x>>8);}
static void p32(uint8_t *p,uint32_t x) {p16(p,x);p16(p+2,x>>16);}
static int send(void *v,const uint8_t *p,uint32_t n) {(void)v;assert(n<=sizeof sent);memcpy(sent,p,n);sent_bytes=n;++sends;return 0;}
static int room(void *v,uint32_t n) {(void)v;assert(n<=512);return blocked ? QcomPdrAgain:0;}
static void packet(QcomQrtr *q,const uint8_t *m,uint32_t n,uint32_t node) {
    uint8_t b[160]={0};p32(b,1);p32(b+4,1);p32(b+8,node);p32(b+12,2);p32(b+20,n);p32(b+24,1);p32(b+28,0x4001);
    memcpy(b+32,m,n);assert(!qcom_qrtr_receive(q,b,n+32));
}
static void reply(QcomQrtr *q,uint16_t tx,uint32_t id,uint32_t state,int error) {
    uint8_t b[24]={2};p16(b+1,tx);p16(b+3,id);p16(b+5,id==0x20 ? 14:7);
    b[7]=2;p16(b+8,4);p16(b+10,error ? 1:0);p16(b+12,error);
    if (id==0x20) {b[14]=0x10;p16(b+15,4);p32(b+17,state);}
    packet(q,b,id==0x20 ? 21:14,5);
}
static void indication(QcomQrtr *q,uint32_t state,uint16_t tx) {
    uint8_t b[80]={4};uint32_t at=7;const char *path="msm/adsp/sensor_pd";uint32_t n=(uint32_t)strlen(path);
    p16(b+3,0x22);b[at++]=1;p16(b+at,4);at+=2;p32(b+at,state);at+=4;
    b[at++]=2;p16(b+at,n);at+=2;memcpy(b+at,path,n);at+=n;
    b[at++]=3;p16(b+at,2);at+=2;p16(b+at,tx);at+=2;p16(b+5,at-7);packet(q,b,at,5);
}
static void prepare(QcomPdr *p,QcomQrtr *q) {
    qcom_qrtr_init(q,1,send,0);QcomPdrOps ops={0,room};
    assert(!qcom_pdr_prepare(p,q,0x4001,"msm/adsp/sensor_pd",74,&ops));
    assert(q->local_count==1 && !q->local[0].advertised);
    q->hello_received=1;q->remote_count=1;q->remote[0].service=0x42;q->remote[0].instance=0x4a01;q->remote[0].node=5;q->remote[0].port=2;
}
int main(void) {
    QcomPdr p={0};QcomQrtr q;prepare(&p,&q);
    blocked=1;assert(qcom_pdr_poll(&p,100)==QcomPdrAgain && !sends && !p.pending_kind);
    blocked=0;assert(!qcom_pdr_poll(&p,200) && sends==1 && sent_bytes>32);
    assert(sent[32]==0 && sent[35]==0x20 && sent[39]==1 && sent[42]==1 && sent[43]==2);
    assert(!qcom_pdr_is_up(&p));
    indication(&q,QCOM_PDR_UP,71);reply(&q,1,0x20,QCOM_PDR_DOWN,0);
    assert(qcom_pdr_is_up(&p)); /* indication beats the older REGISTER state */
    assert(!qcom_pdr_poll(&p,300) && p.pending_kind==2 && sends==2);
    indication(&q,QCOM_PDR_UP,71);assert(p.head==1);
    reply(&q,2,0x23,0,0);assert(p.acks==1 && p.head==p.tail);
    indication(&q,QCOM_PDR_DOWN,72);assert(!qcom_pdr_is_up(&p) && p.registered);
    assert(!qcom_pdr_poll(&p,400));reply(&q,3,0x23,0,0);assert(!p.error);
    q.remote_count=0;assert(qcom_pdr_poll(&p,500)==QcomPdrLost && !qcom_pdr_is_up(&p));
    QcomPdr timeout={0};QcomQrtr q2;prepare(&timeout,&q2);assert(!qcom_pdr_poll(&timeout,0));
    assert(qcom_pdr_poll(&timeout,5000000)==QcomPdrTimeout);
    QcomPdr reject={0};QcomQrtr q3;prepare(&reject,&q3);assert(!qcom_pdr_poll(&reject,0));
    reply(&q3,1,0x20,QCOM_PDR_UP,5);assert(reject.error==QcomPdrRemote && !qcom_pdr_is_up(&reject));
    QcomPdr missing={0};QcomQrtr q4;prepare(&missing,&q4);q4.remote_count=0;
    assert(qcom_pdr_poll(&missing,0)==QcomPdrAgain && !missing.selected);
    puts("PDR: backpressure, real endpoint, registration, indication order, ACK, loss, timeout and remote error passed");
}
