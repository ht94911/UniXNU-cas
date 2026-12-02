// SPDX-License-Identifier: BSD-2-Clause-Patent
// Actual production client+codec driven by unsent portable wire fixtures.
#include "NezhaAlsSscClient.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

struct capture {
    unsigned sends, samples, readiness;
    int send_result, ready_result, sample_result;
    bool ready;
    uint8_t sent[16][TCS3760_SNS_REQUEST_CAPACITY];
    size_t lengths[16];
    struct nezha_als_sample last;
};
static const struct nezha_als_endpoint endpoint = {9, 42, 0x101};
static const Tcs3760SnsUid sensor = {0x0123456789abcdefULL, 0xfedcba9876543210ULL};
static int send_qmi(void *context, const struct nezha_als_endpoint *to, uint32_t port,
                     const uint8_t *qmi, size_t bytes) {
    struct capture *h = context;
    assert(to->node == endpoint.node && to->port == endpoint.port && port == 7);
    assert(h->sends < 16 && bytes <= sizeof h->sent[0]);
    memcpy(h->sent[h->sends], qmi, bytes); h->lengths[h->sends++] = bytes;
    return h->send_result;
}
static int ready(void *context, uint64_t epoch, bool value) {
    struct capture *h = context; assert(epoch == 6);
    if (h->ready_result) return h->ready_result;
    h->ready = value; h->readiness++;
    return 0;
}
static int sample(void *context, const struct nezha_als_sample *value) {
    struct capture *h = context;
    assert(h->ready && value->epoch == 6 && value->valid);
    if (h->sample_result) return h->sample_result;
    assert(!h->samples || value->sequence > h->last.sequence);
    h->last = *value; h->samples++;
    return 0;
}
static void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { for (unsigned i=0;i<4;i++) p[i]=v>>(i*8); }
static void put64(uint8_t *p, uint64_t v) { for (unsigned i=0;i<8;i++) p[i]=v>>(i*8); }
static size_t uid(uint8_t *p, Tcs3760SnsUid u) {
    p[0]=9; put64(p+1,u.low); p[9]=17; put64(p+10,u.high); return 18;
}
static size_t ack(uint8_t *p, uint16_t tx, uint64_t client, bool error) {
    p[0]=2;put16(p+1,tx);put16(p+3,0x20);put16(p+5,18);
    p[7]=2;put16(p+8,4);put16(p+10,error ? 1:0);put16(p+12,error ? 3:0);
    p[14]=0x10;put16(p+15,8);put64(p+17,client);return 25;
}
static size_t report(uint8_t *p, Tcs3760SnsUid source, uint64_t client, uint32_t id,
                      uint64_t ticks, const uint8_t *payload, size_t n) {
    uint8_t pb[200];size_t at=0;
    assert(n < 100);
    pb[at++]=0x0a;pb[at++]=18;at+=uid(pb+at,source);
    pb[at++]=0x12;pb[at++]=(uint8_t)(16+n);
    pb[at++]=0x0d;put32(pb+at,id);at+=4;
    pb[at++]=0x11;put64(pb+at,ticks);at+=8;
    pb[at++]=0x1a;pb[at++]=(uint8_t)n;memcpy(pb+at,payload,n);at+=n;
    p[0]=4;put16(p+1,0);put16(p+3,0x21);put16(p+5,(uint16_t)(16+at));
    p[7]=1;put16(p+8,8);put64(p+10,client);
    p[18]=2;put16(p+19,(uint16_t)(2+at));put16(p+21,(uint16_t)at);
    memcpy(p+23,pb,at);return 23+at;
}
static size_t lookup(uint8_t *p, bool present) {
    uint8_t payload[40]={0x0a,13};memcpy(payload+2,"ambient_light",13);
    size_t n=15;
    if (present) {payload[n++]=0x12;payload[n++]=18;n+=uid(payload+n,sensor);}
    Tcs3760SnsUid source={TCS3760_SNS_LOOKUP_WORD,TCS3760_SNS_LOOKUP_WORD};
    return report(p,source,77,768,10,payload,n);
}
static size_t calibrated_lookup(uint8_t *p) {
    uint8_t payload[56]={0x0a,22};memcpy(payload+2,"ambient_light_cal_strm",22);
    payload[24]=0x12;payload[25]=18;size_t n=26+uid(payload+26,sensor);
    Tcs3760SnsUid source={TCS3760_SNS_LOOKUP_WORD,TCS3760_SNS_LOOKUP_WORD};
    return report(p,source,77,768,10,payload,n);
}
static uint32_t bits(float value) { uint32_t b;memcpy(&b,&value,4);return b; }
static size_t light(uint8_t *p,uint64_t tick,uint32_t b,uint8_t status) {
    uint8_t payload[7]={0x0d,0,0,0,0,0x10,status};put32(payload+1,b);
    return report(p,sensor,77,1025,tick,payload,sizeof payload);
}
static void begin(struct nezha_als_ssc_client *c,struct capture *h) {
    *c=(struct nezha_als_ssc_client){0};*h=(struct capture){0};
    const struct nezha_als_ssc_ops ops={h,send_qmi,ready,sample};
    assert(!nezha_als_ssc_begin(c,&ops,endpoint,7,6,8000,100));
    assert(!h->sends && !h->samples && !h->ready);
}
static void running(struct nezha_als_ssc_client *c,struct capture *h) {
    uint8_t p[256];begin(c,h);assert(!nezha_als_ssc_poll(c,101));
    size_t n=lookup(p,true);assert(!nezha_als_ssc_receive(c,9,42,p,n,102,800));
    n=ack(p,1,77,false);assert(!nezha_als_ssc_receive(c,9,42,p,n,103,801));
    assert(!nezha_als_ssc_poll(c,104) && h->sends==2);
    n=ack(p,2,77,false);assert(!nezha_als_ssc_receive(c,9,42,p,n,105,802));
    assert(c->phase==NezhaAlsRunning && !h->samples && !h->ready);
}
static void lifecycle(void) {
    struct nezha_als_ssc_client c;struct capture h;uint8_t p[256];
    begin(&c,&h);assert(!nezha_als_ssc_poll(&c,101));
    size_t n=lookup(p,true);assert(!nezha_als_ssc_receive(&c,9,42,p,n,102,800));
    assert(!nezha_als_ssc_poll(&c,103) && h.sends==1);
    n=ack(p,9,77,false);assert(!nezha_als_ssc_receive(&c,9,42,p,n,104,801));
    assert(c.tx_state==NezhaAlsTxAwaiting);
    n=ack(p,1,77,false);assert(!nezha_als_ssc_receive(&c,9,42,p,n,105,802));
    assert(!nezha_als_ssc_poll(&c,106) && h.sends==2);
    n=light(p,20,bits(59.95f),3);assert(!nezha_als_ssc_receive(&c,9,42,p,n,107,900));
    assert(!nezha_als_ssc_poll(&c,108) && !h.samples);
    n=ack(p,2,77,false);assert(!nezha_als_ssc_receive(&c,9,42,p,n,109,901));
    assert(!nezha_als_ssc_poll(&c,110) && h.samples==1 && h.ready);
    assert(h.last.integer_lux==60 && h.last.timestamp==900 && c.last_ssc_ticks==20);
    n=light(p,30,bits(40),0);assert(!nezha_als_ssc_receive(&c,9,42,p,n,120,910));
    assert(!h.ready && !c.latest.valid && !nezha_als_ssc_poll(&c,121) && h.samples==1);
    n=light(p,40,bits(69.3f),3);assert(!nezha_als_ssc_receive(&c,9,42,p,n,130,920));
    assert(!nezha_als_ssc_poll(&c,131) && h.samples==1);
    assert(!nezha_als_ssc_receive(&c,9,42,p,n,140,930)); // Duplicate SSC sample.
    assert(!nezha_als_ssc_poll(&c,8110) && h.samples==2 && h.ready);
    assert(h.last.integer_lux==69 && h.last.timestamp==920);
    n=report(p,sensor,77,768,50,(const uint8_t *)"",0);
    assert(!nezha_als_ssc_receive(&c,9,42,p,n,8120,940) && h.samples==2);
    const uint8_t no_error[]={8,0}; // SNS_STD_ERROR_NO_ERROR is a status, not a fault.
    n=report(p,sensor,77,130,51,no_error,sizeof no_error);
    assert(!nezha_als_ssc_receive(&c,9,42,p,n,8121,941) && h.ready && h.samples==2);
    assert(!nezha_als_ssc_interval(&c,0) && !h.ready && !c.latest.valid);
    assert(!nezha_als_ssc_poll(&c,8130) && h.sends==3);
    n=light(p,60,bits(100),3);assert(!nezha_als_ssc_receive(&c,9,42,p,n,8140,950));
    n=ack(p,3,77,false);assert(!nezha_als_ssc_receive(&c,9,42,p,n,8150,960));
    assert(c.phase==NezhaAlsDisabled && !h.ready && h.samples==2);
    assert(!nezha_als_ssc_interval(&c,8000));assert(!nezha_als_ssc_poll(&c,8160));
    n=ack(p,4,77,false);assert(!nezha_als_ssc_receive(&c,9,42,p,n,8170,970));
    assert(!nezha_als_ssc_poll(&c,17000) && h.samples==2); // Never replay old lux.
    n=light(p,70,bits(23.4f),2);assert(!nezha_als_ssc_receive(&c,9,42,p,n,17001,980));
    assert(!nezha_als_ssc_poll(&c,17002) && h.samples==3 && h.last.integer_lux==23);
    // Quiet on-change input has no fabricated periodic sample or stale timeout.
    assert(!nezha_als_ssc_poll(&c,UINT64_C(1000000000)) && h.samples==3);
    n=lookup(p,false);assert(nezha_als_ssc_receive(&c,9,42,p,n,1000000001,990)==NezhaAlsClientIdentity);
    assert(!h.ready && !c.latest.valid);unsigned sent=h.sends;
    assert(nezha_als_ssc_poll(&c,1000000002)<0 && h.sends==sent);
}
static void calibration_notifications(void) {
    struct nezha_als_ssc_client c;struct capture h;uint8_t p[256];
    running(&c,&h);
    const uint8_t cal[]={0x12,4,0,0,0,0x40,0x20,3}; // scale2.0 is not2lux.
    size_t n=report(p,sensor,77,1022,20,cal,sizeof cal);
    assert(!nezha_als_ssc_receive(&c,9,42,p,n,106,803));
    assert(!nezha_als_ssc_poll(&c,107));
    assert(c.phase==NezhaAlsRunning&&!c.error&&!c.latest.valid&&!h.ready&&!h.samples);
    assert(c.sequence==0&&c.reports==2);
    n=light(p,21,bits(23.4f),3);assert(!nezha_als_ssc_receive(&c,9,42,p,n,108,804));
    assert(!nezha_als_ssc_poll(&c,109)&&h.samples==1&&h.last.integer_lux==23);
    uint64_t sequence=c.sequence;
    n=report(p,sensor,77,1022,22,cal,sizeof cal);
    assert(!nezha_als_ssc_receive(&c,9,42,p,n,110,805));
    assert(!nezha_als_ssc_poll(&c,111)&&h.samples==1&&h.ready);
    assert(c.sequence==sequence&&c.last_ssc_ticks==21&&c.latest.integer_lux==23);
    const uint8_t broken[]={0x12,4,0,0,0,0x40}; // Missing required accuracy.
    n=report(p,sensor,77,1022,23,broken,sizeof broken);
    assert(nezha_als_ssc_receive(&c,9,42,p,n,112,806)==NezhaAlsClientWire);
    assert(c.phase==NezhaAlsFailed&&!h.ready&&!c.latest.valid&&h.samples==1);
}
static void delayed_suid_updates(void) {
    struct nezha_als_ssc_client c;struct capture h;uint8_t p[256];
    begin(&c,&h);assert(!nezha_als_ssc_poll(&c,101));
    size_t n=ack(p,1,77,false);
    assert(!nezha_als_ssc_receive(&c,9,42,p,n,102,800));
    n=lookup(p,false);
    assert(!nezha_als_ssc_receive(&c,9,42,p,n,103,801));
    assert(c.tx_state==NezhaAlsTxNone && c.responses==1 && c.reports==1);
    assert(!c.match.sensor_uid_valid && !h.ready && !h.samples);
    // The real006 query had this acknowledged state at its old2s deadline.
    assert(!nezha_als_ssc_poll(&c,2000100) && h.sends==1);
    assert(!nezha_als_ssc_receive(&c,9,42,p,n,2000101,802));
    assert(!c.error && !c.match.sensor_uid_valid && h.sends==1);
    n=lookup(p,true);
    assert(!nezha_als_ssc_receive(&c,9,42,p,n,3000000,803));
    assert(!nezha_als_ssc_poll(&c,3000001) && h.sends==2);
    assert(c.phase==NezhaAlsEnable && c.tx_state==NezhaAlsTxAwaiting);
    assert(c.transaction==2 && c.deadline_us==5000001);
    n=light(p,20,bits(59.95f),3);
    assert(!nezha_als_ssc_receive(&c,9,42,p,n,3000002,900));
    assert(!nezha_als_ssc_poll(&c,3000003) && !h.samples && !h.ready);
    n=ack(p,2,77,false);
    assert(!nezha_als_ssc_receive(&c,9,42,p,n,3000004,901));
    assert(!nezha_als_ssc_poll(&c,3000005) && h.samples==1 && h.ready);
    assert(h.last.integer_lux==60 && h.last.timestamp==900);

    // Pausing before discovery still sends no enable or stale sample.
    begin(&c,&h);assert(!nezha_als_ssc_poll(&c,101));
    n=ack(p,1,77,false);assert(!nezha_als_ssc_receive(&c,9,42,p,n,102,800));
    assert(!nezha_als_ssc_interval(&c,0));
    n=lookup(p,true);assert(!nezha_als_ssc_receive(&c,9,42,p,n,3000000,801));
    assert(!nezha_als_ssc_poll(&c,3000001) && c.phase==NezhaAlsDisabled);
    assert(h.sends==1 && !h.samples && !h.ready);
    assert(!nezha_als_ssc_interval(&c,8000));
    assert(!nezha_als_ssc_poll(&c,4000000) && h.sends==2);
    assert(c.deadline_us==6000000);
    // Missing the new enable receipt still times out without replay.
    assert(nezha_als_ssc_poll(&c,c.deadline_us)==NezhaAlsClientTimeout);
    assert(h.sends==2 && !h.samples && !h.ready);
}
static void failures(void) {
    struct nezha_als_ssc_client c;struct capture h;uint8_t p[256];
    begin(&c,&h);h.send_result=NezhaAlsClientAgain;
    assert(nezha_als_ssc_poll(&c,101)==NezhaAlsClientAgain && c.tx_state==NezhaAlsTxQueued);
    h.send_result=0;assert(!nezha_als_ssc_poll(&c,102));
    assert(h.lengths[0]==h.lengths[1] && !memcmp(h.sent[0],h.sent[1],h.lengths[0]));
    assert(!nezha_als_ssc_poll(&c,103) && h.sends==2);
    assert(nezha_als_ssc_poll(&c,c.deadline_us)==NezhaAlsClientTimeout && h.sends==2);
    begin(&c,&h);h.send_result=-1;
    assert(nezha_als_ssc_poll(&c,101)==NezhaAlsClientTransport);
    assert(nezha_als_ssc_poll(&c,102)<0 && h.sends==1);
    begin(&c,&h);assert(!nezha_als_ssc_poll(&c,101));size_t n=ack(p,1,77,true);
    assert(nezha_als_ssc_receive(&c,9,42,p,n,102,800)==NezhaAlsClientRemote);
    begin(&c,&h);assert(!nezha_als_ssc_poll(&c,101));n=ack(p,1,77,false);
    assert(nezha_als_ssc_receive(&c,9,42,p,n,c.deadline_us,800)==NezhaAlsClientTimeout);
    running(&c,&h);n=ack(p,1,78,false);
    assert(!nezha_als_ssc_receive(&c,9,42,p,n,106,803)); // Old ACK cannot rebind.
    n=light(p,20,bits(40),3);p[10]^=1; // Wrong connection client ID.
    assert(!nezha_als_ssc_receive(&c,9,42,p,n,107,804) && !h.samples);
    n=light(p,20,bits(40),3);assert(!nezha_als_ssc_receive(&c,99,42,p,n,108,805));
    p[n++]=1; // A complete valid sample followed by malformed trailing bytes.
    assert(nezha_als_ssc_receive(&c,9,42,p,n,109,806)==NezhaAlsClientWire && !h.samples);
    running(&c,&h);nezha_als_ssc_lost(&c,NezhaAlsClientTransport);
    assert(nezha_als_ssc_poll(&c,110)<0 && !h.ready && !h.samples);
    const struct nezha_als_ssc_ops ops={&h,send_qmi,ready,sample};
    assert(nezha_als_ssc_begin(&c,&ops,endpoint,7,7,8000,120)==NezhaAlsClientArgument);
    running(&c,&h);h.ready_result=-1;
    n=light(p,20,bits(40),3);assert(!nezha_als_ssc_receive(&c,9,42,p,n,110,810));
    assert(nezha_als_ssc_poll(&c,111)==NezhaAlsClientFrontend && !c.delivered && !h.samples);
    running(&c,&h);h.sample_result=-1;
    n=light(p,20,bits(40),3);assert(!nezha_als_ssc_receive(&c,9,42,p,n,110,810));
    assert(nezha_als_ssc_poll(&c,111)==NezhaAlsClientFrontend && !h.ready && !c.delivered && !h.samples);
}
static void streaming_mode(void) {
    struct nezha_als_ssc_client c;struct capture h;uint8_t p[256],expected[80];size_t n,bytes;
    running(&c,&h);n=light(p,20,bits(70),3);assert(!nezha_als_ssc_receive(&c,9,42,p,n,110,810));
    assert(!nezha_als_ssc_poll(&c,111)&&h.samples==1);
    assert(!nezha_als_ssc_sampling(&c,400000,true));assert(!nezha_als_ssc_poll(&c,120));
    assert(c.phase==NezhaAlsDisable && !c.ready && !c.pending && h.sends==3);
    n=ack(p,3,77,false);assert(!nezha_als_ssc_receive(&c,9,42,p,n,121,811));
    assert(!nezha_als_ssc_poll(&c,122) && c.phase==NezhaAlsLookup && h.sends==4);
    assert(!tcs3760_sns_encode_calibrated_lookup(4,expected,sizeof expected,&bytes));
    assert(h.lengths[3]==bytes && !memcmp(h.sent[3],expected,bytes));
    n=lookup(p,true);assert(!nezha_als_ssc_receive(&c,9,42,p,n,123,812)&&!c.match.sensor_uid_valid);
    n=calibrated_lookup(p);assert(!nezha_als_ssc_receive(&c,9,42,p,n,124,813));
    n=ack(p,4,77,false);assert(!nezha_als_ssc_receive(&c,9,42,p,n,125,814));
    assert(!nezha_als_ssc_poll(&c,126)&&c.phase==NezhaAlsEnable&&h.sends==5);
    assert(!tcs3760_sns_encode_streaming(sensor,400000,5,expected,sizeof expected,&bytes));
    assert(h.lengths[4]==bytes&&!memcmp(h.sent[4],expected,bytes));
    n=light(p,1,bits(20),3);assert(!nezha_als_ssc_receive(&c,9,42,p,n,127,820));
    assert(!nezha_als_ssc_poll(&c,128)&&h.samples==1);
    n=ack(p,5,77,false);assert(!nezha_als_ssc_receive(&c,9,42,p,n,129,821));
    assert(c.stream_active && !nezha_als_ssc_poll(&c,400111) && h.samples==2 && h.last.integer_lux==20);
    assert(!nezha_als_ssc_poll(&c,800111)&&h.samples==2); // No new measurement, no cached replay.
    n=light(p,2,bits(20),3);assert(!nezha_als_ssc_receive(&c,9,42,p,n,800112,830));
    assert(!nezha_als_ssc_poll(&c,800113)&&h.samples==3&&h.last.timestamp==830);
    assert(!nezha_als_ssc_sampling(&c,200000,true));assert(!nezha_als_ssc_poll(&c,800114)&&c.phase==NezhaAlsConfigure);
    n=ack(p,6,77,false);assert(!nezha_als_ssc_receive(&c,9,42,p,n,800115,831));
    assert(c.stream_active&&c.configured_interval_us==200000);
    assert(!nezha_als_ssc_sampling(&c,0,true));assert(!nezha_als_ssc_poll(&c,800116)&&!h.ready);
    n=ack(p,7,77,false);assert(!nezha_als_ssc_receive(&c,9,42,p,n,800117,832));
    assert(!nezha_als_ssc_sampling(&c,200000,true));assert(!nezha_als_ssc_poll(&c,800118)&&c.phase==NezhaAlsEnable);
    n=ack(p,8,77,false);assert(!nezha_als_ssc_receive(&c,9,42,p,n,800119,833));assert(!c.ready&&!c.pending);
    n=light(p,3,bits(21),3);assert(!nezha_als_ssc_receive(&c,9,42,p,n,1000113,834));
    assert(!nezha_als_ssc_poll(&c,1000114)&&h.samples==4);
    assert(!nezha_als_ssc_sampling(&c,200000,false));assert(!nezha_als_ssc_poll(&c,1000115)&&c.phase==NezhaAlsDisable);
    n=ack(p,9,77,false);assert(!nezha_als_ssc_receive(&c,9,42,p,n,1000116,835));
    assert(!nezha_als_ssc_poll(&c,1000117)&&c.phase==NezhaAlsLookup&&!c.match.calibrated_stream_lookup);
    n=lookup(p,true);assert(!nezha_als_ssc_receive(&c,9,42,p,n,1000118,836));
    n=ack(p,10,77,false);assert(!nezha_als_ssc_receive(&c,9,42,p,n,1000119,837));
    assert(!nezha_als_ssc_poll(&c,1000120)&&c.phase==NezhaAlsEnable);
    n=ack(p,11,77,false);assert(!nezha_als_ssc_receive(&c,9,42,p,n,1000121,838));assert(!c.stream_active);
}
static void conversion(void) {
    const float examples[]={0,0.1f,0.49999997f,0.5f,1.5f,5.85f,59.95f,69.3f,66110};
    for (unsigned i=0;i<sizeof examples/sizeof examples[0];i++) {
        uint32_t value=UINT32_MAX;assert(nezha_als_integer_lux(bits(examples[i]),&value));
        assert(value==(uint32_t)floor((double)examples[i]+0.5));
    }
    uint32_t value=99;assert(nezha_als_integer_lux(0x80000000,&value)&&value==0);
    assert(nezha_als_integer_lux(1,&value)&&value==0);
    const uint32_t bad[]={0xbf800000,0x7f800000,0xff800000,0x7fc00000,0x47811f01};
    for(unsigned i=0;i<sizeof bad/sizeof bad[0];i++) {value=99;assert(!nezha_als_integer_lux(bad[i],&value)&&value==99);}
    uint32_t seed=37;
    for (unsigned i=0;i<10000;i++) {
        seed=1664525u*seed+1013904223u;uint32_t b=seed%0x47811f01u;
        float real;memcpy(&real,&b,4);assert(nezha_als_integer_lux(b,&value));
        assert(value==(uint32_t)floor((double)real+0.5));
    }
}
int main(void) {conversion();streaming_mode();lifecycle();calibration_notifications();delayed_suid_updates();failures();puts("ALS SSC actual client/codec lifecycle, calibration metadata, delayed SUID discovery and10000 binary32 oracle checks passed; unsent host fixtures only");return 0;}
