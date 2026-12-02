// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host schema/model qualification; these frames are generated, never captures.
#include "Tcs3760Sns.h"
#include "QcomQrtr.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
typedef struct { uint8_t data[1200]; size_t n; } Buffer;
static const Tcs3760SnsUid actual={UINT64_C(0x1122334455667788),UINT64_C(0x99aabbccddeeff00)};
static const Tcs3760SnsUid lookup={TCS3760_SNS_LOOKUP_WORD,TCS3760_SNS_LOOKUP_WORD};
static const uint64_t client=UINT64_C(0x8877665544332211);
static const uint64_t timestamp=UINT64_C(0x1020304050607080);
static Tcs3760SnsMatch match={true,true,UINT64_C(0x8877665544332211),
    {UINT64_C(0x1122334455667788),UINT64_C(0x99aabbccddeeff00)},false};
static void append(Buffer *b,const void *p,size_t n) {
    CHECK(n<=sizeof b->data-b->n);
    if (n) memcpy(b->data+b->n,p,n);
    b->n+=n;
}
static void byte(Buffer *b,uint8_t v) { append(b,&v,1); }
static void little(Buffer *b,uint64_t v,unsigned n) {
    for (unsigned i=0;i<n;++i) byte(b,(uint8_t)(v>>(8*i)));
}
static void put16(uint8_t *p,uint16_t v) { p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8); }
static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
}
static void put32(uint8_t *p,uint32_t v) {
    for (unsigned i=0;i<4;++i) p[i]=(uint8_t)(v>>(8*i));
}
static void vint(Buffer *b,uint64_t v) {
    do { uint8_t x=(uint8_t)(v&127);v>>=7;byte(b,(uint8_t)(x|(v?128:0))); } while (v);
}
static void scalar(Buffer *b,unsigned field,uint64_t v) { vint(b,field*8);vint(b,v); }
static void fixed(Buffer *b,unsigned field,uint64_t v,unsigned width) {
    vint(b,field*8+(width==8?1:5));little(b,v,width);
}
static void bytes_field(Buffer *b,unsigned field,const void *p,size_t n) {
    vint(b,field*8+2);vint(b,n);append(b,p,n);
}
static Buffer uid(Tcs3760SnsUid u) {
    Buffer b={0};fixed(&b,1,u.low,8);fixed(&b,2,u.high,8);return b;
}
static Buffer event(uint32_t id,uint64_t time,const Buffer *payload) {
    Buffer b={0};fixed(&b,1,id,4);fixed(&b,2,time,8);
    bytes_field(&b,3,payload->data,payload->n);return b;
}
static Buffer envelope(Tcs3760SnsUid source) {
    Buffer u=uid(source),b={0};bytes_field(&b,1,u.data,u.n);return b;
}
static void add_event(Buffer *b,uint32_t id,uint64_t time,const Buffer *payload) {
    Buffer e=event(id,time,payload);bytes_field(b,2,e.data,e.n);
}
static void tlv(Buffer *b,uint8_t id,const void *p,size_t n) {
    CHECK(n<=UINT16_MAX);byte(b,id);little(b,n,2);append(b,p,n);
}
static Buffer qmi(uint8_t type,uint16_t tx,uint16_t id,const Buffer *body) {
    Buffer b={0};byte(&b,type);little(&b,tx,2);little(&b,id,2);
    little(&b,body->n,2);append(&b,body->data,body->n);return b;
}
static Buffer report(const Buffer *pb) {
    Buffer b={0},id={0},array={0};little(&id,client,8);tlv(&b,1,id.data,id.n);
    little(&array,pb->n,2);append(&array,pb->data,pb->n);tlv(&b,2,array.data,array.n);
    return qmi(4,0,0x21,&b);
}
static Buffer sample(uint32_t bits,uint32_t status,bool packed) {
    Buffer b={0};
    if (packed) { Buffer f={0};little(&f,bits,4);bytes_field(&b,1,f.data,f.n); }
    else fixed(&b,1,bits,4);
    scalar(&b,2,status);return b;
}
static Buffer lookup_payload(bool with_uid) {
    Buffer b={0};bytes_field(&b,1,"ambient_light",13);
    if (with_uid) {Buffer u=uid(actual);bytes_field(&b,2,u.data,u.n);}
    return b;
}
static Buffer response(uint16_t tx,uint16_t result,uint16_t error,
                       bool with_id,bool with_result,uint32_t sns_result) {
    Buffer b={0},v={0};little(&v,result,2);little(&v,error,2);tlv(&b,2,v.data,v.n);
    if (with_id) {v=(Buffer){0};little(&v,client,8);tlv(&b,16,v.data,v.n);}
    if (with_result) {v=(Buffer){0};little(&v,sns_result,4);tlv(&b,17,v.data,v.n);}
    return qmi(2,tx,0x20,&b);
}
static void add_qmi_tail(Buffer *b,const void *tail,size_t n) {
    append(b,tail,n);put16(b->data+5,(uint16_t)(b->n-7));
}
static void report_result(const Buffer *b,const Tcs3760SnsMatch *m,int expected,
                          Tcs3760SnsReport *out) {
    Tcs3760SnsReport before;memset(&before,0xa5,sizeof before);*out=before;
    int r=tcs3760_sns_decode_report(b->data,b->n,m,out);
    if (r!=expected) {
        fprintf(stderr,"report decode expected%d actual%d hex=",expected,r);
        for (size_t i=0;i<b->n;++i) fprintf(stderr,"%02x",b->data[i]);
        fputc('\n',stderr);
    }
    CHECK(r==expected);
    if (r<0 && r!=Tcs3760SnsRemote) CHECK(!memcmp(out,&before,sizeof before));
}
static Buffer hex(const char *text) {
    Buffer b={0};size_t n=strlen(text);CHECK(n%2==0);
    for (size_t i=0;i<n;i+=2) {unsigned v=0;CHECK(sscanf(text+i,"%2x",&v)==1);byte(&b,(uint8_t)v);}
    return b;
}
static void encode_tests(void) {
    // Explicit wire bytes are independent of the module's writer.
    const char *lookup_hex="00341220003b0001380036000a1209abababababababab"
        "11abababababababab15000200001a0408011000221512130a0d"
        "616d6269656e745f6c6967687410011801";
    const char *change_hex="0078562000260001230021000a12098877665544332211"
        "1100ffeeddccbbaa9915020200001a04080110012200";
    const char *disable_hex="0078562000260001230021000a12098877665544332211"
        "1100ffeeddccbbaa99150a0000001a04080110012200";
    Buffer vectors[3]={hex(lookup_hex),hex(change_hex),hex(disable_hex)};
    for (unsigned which=0;which<3;++which) {
        uint8_t out[80];memset(out,0xa5,sizeof out);size_t n=987;
        int r=which==0?tcs3760_sns_encode_lookup(0x1234,out,sizeof out,&n):
            which==1?tcs3760_sns_encode_on_change(actual,0x5678,out,sizeof out,&n):
                     tcs3760_sns_encode_disable(actual,0x5678,out,sizeof out,&n);
        CHECK(r==0);CHECK(n==vectors[which].n);CHECK(!memcmp(out,vectors[which].data,n));
        for (size_t i=n;i<sizeof out;++i) CHECK(out[i]==0xa5);
        for (size_t cap=0;cap<n;++cap) {
            uint8_t before[80];memset(before,0x5a,sizeof before);memcpy(out,before,sizeof out);
            size_t unchanged=987;
            r=which==0?tcs3760_sns_encode_lookup(0x1234,out,cap,&unchanged):
                which==1?tcs3760_sns_encode_on_change(actual,0x5678,out,cap,&unchanged):
                         tcs3760_sns_encode_disable(actual,0x5678,out,cap,&unchanged);
            CHECK(r==Tcs3760SnsCapacity);CHECK(unchanged==987);CHECK(!memcmp(before,out,sizeof out));
        }
    }
    uint8_t out[80]={0};size_t n=0;
    CHECK(tcs3760_sns_encode_lookup(0,out,sizeof out,&n)==0);CHECK(out[1]==0&&out[2]==0);
    CHECK(tcs3760_sns_encode_lookup(0,NULL,sizeof out,&n)==Tcs3760SnsArgument);
    CHECK(tcs3760_sns_encode_lookup(0,out,sizeof out,NULL)==Tcs3760SnsArgument);
    CHECK(tcs3760_sns_encode_on_change(actual,0,NULL,0,&n)==Tcs3760SnsArgument);
    CHECK(tcs3760_sns_encode_disable(actual,0,out,0,NULL)==Tcs3760SnsArgument);
}
static void response_tests(void) {
    Tcs3760SnsResponse out,before;memset(&before,0x5a,sizeof before);
    for (unsigned flags=0;flags<4;++flags) {
        Buffer b=response(0x1234,0,0,flags&1,flags&2,0);out=before;
        CHECK(tcs3760_sns_decode_response(b.data,b.n,0x1234,&out)==0);
        CHECK(out.transaction==0x1234);CHECK(out.client_id_valid==(bool)(flags&1));
        CHECK(out.result_valid==(bool)(flags&2));CHECK(out.qmi_result==0&&out.qmi_error==0);
        if (flags&1) CHECK(out.client_id==client);
        if (flags&2) CHECK(out.result==0);
        out=before;CHECK(tcs3760_sns_decode_response(b.data,b.n,99,&out)==Tcs3760SnsCorrelation);
        CHECK(!memcmp(&before,&out,sizeof out));
        for (size_t n=0;n<b.n;++n) {
            out=before;CHECK(tcs3760_sns_decode_response(b.data,n,0x1234,&out)==Tcs3760SnsMalformed);
            CHECK(!memcmp(&before,&out,sizeof out));
        }
    }
    for (unsigned mode=0;mode<3;++mode) {
        Buffer b=response(0x1234,mode==0,mode==1?42:0,true,true,mode==2?7:0);
        CHECK(tcs3760_sns_decode_response(b.data,b.n,0x1234,&out)==Tcs3760SnsRemote);
        CHECK(out.client_id_valid&&out.client_id==client);
    }
    Buffer b=response(0x1234,0,0,false,false,0);
    const uint8_t unknown[]={0x7f,1,0,0xaa};add_qmi_tail(&b,unknown,sizeof unknown);
    CHECK(tcs3760_sns_decode_response(b.data,b.n,0x1234,&out)==0);
    const uint8_t corrupt[]={0x7e,4,0,0xbb};add_qmi_tail(&b,corrupt,sizeof corrupt);
    out=before;CHECK(tcs3760_sns_decode_response(b.data,b.n,0x1234,&out)==Tcs3760SnsMalformed);
    CHECK(!memcmp(&before,&out,sizeof out));
    b=response(0x1234,0,0,false,false,0);
    const uint8_t duplicate[]={2,4,0,0,0,0,0};add_qmi_tail(&b,duplicate,sizeof duplicate);
    CHECK(tcs3760_sns_decode_response(b.data,b.n,0x1234,&out)==Tcs3760SnsMalformed);
    const uint8_t duplicate_id[]={16,8,0,0,0,0,0,0,0,0,0};
    b=response(0x1234,0,0,true,false,0);add_qmi_tail(&b,duplicate_id,sizeof duplicate_id);
    CHECK(tcs3760_sns_decode_response(b.data,b.n,0x1234,&out)==Tcs3760SnsMalformed);
    const uint8_t duplicate_result[]={17,4,0,0,0,0,0};
    b=response(0x1234,0,0,false,true,0);add_qmi_tail(&b,duplicate_result,sizeof duplicate_result);
    CHECK(tcs3760_sns_decode_response(b.data,b.n,0x1234,&out)==Tcs3760SnsMalformed);
    b=response(0x1234,0,0,true,true,0);b.data[3]=0x23;
    CHECK(tcs3760_sns_decode_response(b.data,b.n,0x1234,&out)==Tcs3760SnsUnsupported);
    b.data[3]=0x20;b.data[0]=4;
    CHECK(tcs3760_sns_decode_response(b.data,b.n,0x1234,&out)==Tcs3760SnsUnsupported);
    b=response(0x1234,0,0,false,false,0);byte(&b,0);
    CHECK(tcs3760_sns_decode_response(b.data,b.n,0x1234,&out)==Tcs3760SnsMalformed);
    for (unsigned id=2;id<=17;id+=(id==2?14:1)) {
        Buffer body={0};uint8_t zero[9]={0};tlv(&body,2,zero,id==2?3:4);
        if (id!=2) tlv(&body,(uint8_t)id,zero,id==16?7:3);
        b=qmi(2,0x1234,0x20,&body);
        CHECK(tcs3760_sns_decode_response(b.data,b.n,0x1234,&out)==Tcs3760SnsMalformed);
    }
    Buffer empty={0};b=qmi(2,0x1234,0x20,&empty);
    CHECK(tcs3760_sns_decode_response(b.data,b.n,0x1234,&out)==Tcs3760SnsMalformed);
    b=response(0,0,0,false,false,0);
    CHECK(tcs3760_sns_decode_response(b.data,b.n,0,&out)==Tcs3760SnsOkay);
    CHECK(out.transaction==0);
    CHECK(tcs3760_sns_decode_response(NULL,0,0x1234,&out)==Tcs3760SnsArgument);
    CHECK(tcs3760_sns_decode_response(b.data,b.n,0x1234,NULL)==Tcs3760SnsArgument);
}
typedef struct { unsigned uids,samples,errors;Tcs3760SnsUid uid;
                 Tcs3760SnsSample sample;uint32_t error; } Calls;
static void on_uid(void *p,const Tcs3760SnsUid *u) {Calls *c=p;c->uids++;c->uid=*u;}
static void on_sample(void *p,const Tcs3760SnsSample *s) {Calls *c=p;c->samples++;c->sample=*s;}
static void on_error(void *p,uint32_t e) {Calls *c=p;c->errors++;c->error=e;}
static int receive(const Buffer *b,Calls *c) {
    Tcs3760SnsCallbacks cb={c,on_uid,on_sample,on_error};
    return tcs3760_sns_receive_report(b->data,b->n,&match,&cb);
}
static void lookup_and_routing_tests(void) {
    Tcs3760SnsReport out;Buffer pb=envelope(lookup),p=lookup_payload(true);
    add_event(&pb,768,timestamp,&p);Buffer b=report(&pb);
    report_result(&b,&match,0,&out);CHECK(out.uid_event&&out.uid_valid&&!out.sample_valid);
    CHECK(out.uid.low==actual.low&&out.uid.high==actual.high);
    CHECK(out.source.low==lookup.low&&out.client_id==client);
    Calls c={0};CHECK(receive(&b,&c)==0);CHECK(c.uids==1&&c.samples==0&&c.errors==0);
    pb=envelope(lookup);p=lookup_payload(false);add_event(&pb,768,timestamp,&p);b=report(&pb);
    report_result(&b,&match,Tcs3760SnsNoData,&out);
    CHECK(out.uid_event&&!out.uid_valid&&!out.sample_valid&&out.client_id==client);
    c=(Calls){0};CHECK(receive(&b,&c)==Tcs3760SnsNoData);CHECK(c.uids+c.samples+c.errors==0);
    pb=envelope(lookup);b=report(&pb);report_result(&b,&match,Tcs3760SnsNoData,&out);
    CHECK(!out.uid_event&&!out.uid_valid&&!out.sample_valid&&out.client_id==client);
    pb=envelope(actual);p=lookup_payload(true);add_event(&pb,768,timestamp,&p);b=report(&pb);
    report_result(&b,&match,Tcs3760SnsNoData,&out);
    CHECK(!out.uid_event&&!out.uid_valid&&!out.sample_valid&&out.non_sample_events==1);
    for (unsigned id=513;id<=514;++id) {
        pb=envelope(actual);p=(Buffer){0};add_event(&pb,id,timestamp,&p);b=report(&pb);
        report_result(&b,&match,Tcs3760SnsNoData,&out);CHECK(out.non_sample_events==1&&!out.sample_valid);
    }
    Tcs3760SnsMatch wrong=match;wrong.client_id++;
    report_result(&b,&wrong,Tcs3760SnsCorrelation,&out);
    wrong=match;wrong.sensor_uid.low++;report_result(&b,&wrong,Tcs3760SnsCorrelation,&out);
    wrong=match;wrong.sensor_uid_valid=false;report_result(&b,&wrong,Tcs3760SnsCorrelation,&out);
    report_result(&b,NULL,Tcs3760SnsCorrelation,&out);
    pb=envelope(lookup);p=lookup_payload(true);add_event(&pb,768,timestamp,&p);b=report(&pb);
    report_result(&b,NULL,0,&out);
    wrong=match;wrong.client_id_valid=false;report_result(&b,&wrong,0,&out);
    Buffer u=uid(actual);bytes_field(&p,2,u.data,u.n);
    pb=envelope(lookup);add_event(&pb,768,timestamp,&p);b=report(&pb);report_result(&b,&match,0,&out);
    u=uid((Tcs3760SnsUid){1,2});bytes_field(&p,2,u.data,u.n);
    pb=envelope(lookup);add_event(&pb,768,timestamp,&p);b=report(&pb);
    report_result(&b,&match,Tcs3760SnsUnsupported,&out);
    p=(Buffer){0};bytes_field(&p,1,"pressure",8);
    pb=envelope(lookup);add_event(&pb,768,timestamp,&p);b=report(&pb);
    report_result(&b,&match,Tcs3760SnsCorrelation,&out);
    p=(Buffer){0};pb=envelope(lookup);add_event(&pb,768,timestamp,&p);b=report(&pb);
    report_result(&b,&match,Tcs3760SnsMalformed,&out);
    p=lookup_payload(false);u=(Buffer){0};fixed(&u,1,1,8);bytes_field(&p,2,u.data,u.n);
    pb=envelope(lookup);add_event(&pb,768,timestamp,&p);b=report(&pb);
    report_result(&b,&match,Tcs3760SnsMalformed,&out);
    // Last lookup event can report default removal in the same validated batch.
    pb=envelope(lookup);p=lookup_payload(true);add_event(&pb,768,1,&p);
    p=lookup_payload(false);add_event(&pb,768,2,&p);b=report(&pb);
    report_result(&b,&match,Tcs3760SnsNoData,&out);CHECK(out.uid_event&&!out.uid_valid);
}
static void sample_tests(void) {
    Tcs3760SnsReport out;Calls c;
    for (unsigned packed=0;packed<2;++packed) for (unsigned accuracy=0;accuracy<4;++accuracy) {
        Buffer pb=envelope(actual),p=sample(0x41280000,accuracy,packed);
        add_event(&pb,1025,timestamp,&p);Buffer b=report(&pb);
        report_result(&b,&match,0,&out);
        CHECK(out.sample_valid&&!out.uid_event&&out.samples==1);
        CHECK(out.sample.source.low==actual.low&&out.sample.source.high==actual.high);
        CHECK(out.sample.client_id==client&&out.sample.timestamp==timestamp);
        CHECK(out.sample.lux_bits==0x41280000&&out.sample.status==accuracy);
        c=(Calls){0};CHECK(receive(&b,&c)==0);CHECK(c.samples==1&&c.uids==0&&c.errors==0);
        CHECK(c.sample.timestamp==timestamp&&c.sample.lux_bits==0x41280000);
    }
    const uint32_t good[]={0,0x80000000,1,0x426fcccd,0x47811f00};
    for (unsigned i=0;i<sizeof good/sizeof good[0];++i) {
        Buffer pb=envelope(actual),p=sample(good[i],3,false);add_event(&pb,1025,timestamp,&p);
        Buffer b=report(&pb);report_result(&b,&match,0,&out);CHECK(out.sample.lux_bits==good[i]);
    }
    const uint32_t bad[]={0x7f800000,0xff800000,0x7fc00000,0xbf800000,0x80000001};
    for (unsigned i=0;i<sizeof bad/sizeof bad[0];++i) {
        Buffer pb=envelope(actual),p=sample(bad[i],3,false);add_event(&pb,1025,timestamp,&p);
        Buffer b=report(&pb);report_result(&b,&match,Tcs3760SnsMalformed,&out);
    }
    Buffer pb=envelope(actual),p=sample(0x41280000,3,false);
    add_event(&pb,1025,100,&p);p=sample(0x41a00000,2,true);add_event(&pb,1025,200,&p);
    p=sample(0x41f00000,1,false);add_event(&pb,1025,150,&p);Buffer b=report(&pb);
    report_result(&b,&match,0,&out);CHECK(out.samples==3&&out.sample.lux_bits==0x41a00000);
    p=sample(0x42200000,0,false);add_event(&pb,1025,200,&p);b=report(&pb);
    report_result(&b,&match,0,&out);CHECK(out.samples==4&&out.sample.lux_bits==0x42200000);
    c=(Calls){0};CHECK(receive(&b,&c)==0);CHECK(c.samples==1&&c.sample.status==0);
    // Repeated data preserves the first float; singular status uses its last value.
    p=sample(0x41280000,0,true);fixed(&p,1,0x41a00000,4);scalar(&p,2,3);
    pb=envelope(actual);add_event(&pb,1025,timestamp,&p);b=report(&pb);report_result(&b,&match,0,&out);
    CHECK(out.sample.lux_bits==0x41280000&&out.sample.status==3);
    for (unsigned mode=0;mode<2;++mode) {
        p=(Buffer){0};if (mode) bytes_field(&p,1,NULL,0);scalar(&p,2,3);
        pb=envelope(actual);add_event(&pb,1025,timestamp,&p);b=report(&pb);
        report_result(&b,&match,Tcs3760SnsNoData,&out);CHECK(!out.sample_valid&&out.samples==0);
        c=(Calls){0};CHECK(receive(&b,&c)==Tcs3760SnsNoData);CHECK(c.samples==0);
    }
    p=(Buffer){0};fixed(&p,1,0x41280000,4);pb=envelope(actual);add_event(&pb,1025,timestamp,&p);
    b=report(&pb);report_result(&b,&match,Tcs3760SnsMalformed,&out);
    p=sample(0x41280000,4,false);pb=envelope(actual);add_event(&pb,1025,timestamp,&p);
    b=report(&pb);report_result(&b,&match,Tcs3760SnsUnsupported,&out);
    p=(Buffer){0};uint8_t packed_bad[3]={0,0,0};bytes_field(&p,1,packed_bad,sizeof packed_bad);scalar(&p,2,3);
    pb=envelope(actual);add_event(&pb,1025,timestamp,&p);b=report(&pb);
    report_result(&b,&match,Tcs3760SnsMalformed,&out);
    // Unknown protobuf fields of every bounded non-group wire type.
    p=sample(0x41280000,3,false);scalar(&p,9,UINT64_MAX);fixed(&p,10,UINT64_MAX,8);
    bytes_field(&p,11,"future",6);fixed(&p,12,UINT32_MAX,4);
    pb=envelope(actual);add_event(&pb,1025,timestamp,&p);
    scalar(&pb,9,1);fixed(&pb,10,1,8);bytes_field(&pb,11,NULL,0);fixed(&pb,12,1,4);
    b=report(&pb);report_result(&b,&match,0,&out);CHECK(out.sample_valid);
    p=(Buffer){0};pb=envelope(actual);add_event(&pb,9999,timestamp,&p);b=report(&pb);
    report_result(&b,&match,Tcs3760SnsUnsupported,&out);
    add_event(&pb,768,timestamp,&p);b=report(&pb);report_result(&b,&match,Tcs3760SnsNoData,&out);
    CHECK(out.non_sample_events==2&&!out.uid_event&&!out.sample_valid);
}
static void calibration_tests(void) {
    Tcs3760SnsReport out; Calls c;
    // ALS012's payload: packed scale_factor=1.0, accuracy3. Portable source
    // SUID/client below are fixtures; actual captured IDs stay in local evidence.
    Buffer p=hex("12040000803f2003"),pb=envelope(actual);
    add_event(&pb,1022,timestamp,&p);Buffer b=report(&pb);
    report_result(&b,&match,Tcs3760SnsNoData,&out);
    CHECK(out.non_sample_events==1&&!out.sample_valid&&!out.uid_event);
    c=(Calls){0};CHECK(receive(&b,&c)==Tcs3760SnsNoData);
    CHECK(c.samples+c.uids+c.errors==0);
    for (unsigned packed=0;packed<2;++packed) {
        p=(Buffer){0};
        for (unsigned field=1;field<=3;++field) {
            if (packed) {Buffer values={0};little(&values,0x40000000,4);bytes_field(&p,field,values.data,values.n);}
            else fixed(&p,field,0x40000000,4);
        }
        scalar(&p,4,3);fixed(&p,5,7,4);
        pb=envelope(actual);add_event(&pb,1022,timestamp,&p);
        Buffer light=sample(0x41200000,3,false);add_event(&pb,1025,timestamp+1,&light);
        b=report(&pb);report_result(&b,&match,Tcs3760SnsOkay,&out);
        CHECK(out.non_sample_events==1&&out.samples==1&&out.sample.lux_bits==0x41200000);
        c=(Calls){0};CHECK(receive(&b,&c)==0);CHECK(c.samples==1&&c.sample.lux_bits==0x41200000);
    }
    p=(Buffer){0};scalar(&p,4,0);pb=envelope(actual);add_event(&pb,1022,timestamp,&p);
    b=report(&pb);report_result(&b,&match,Tcs3760SnsNoData,&out);
    const char *malformed[]={"12040000803f", "12030000802003", "10012003",
                             "12040000803f2503000000", "20032a0178"};
    for (unsigned i=0;i<sizeof malformed/sizeof malformed[0];++i) {
        p=hex(malformed[i]);pb=envelope(actual);add_event(&pb,1022,timestamp,&p);
        b=report(&pb);report_result(&b,&match,Tcs3760SnsMalformed,&out);
        c=(Calls){0};CHECK(receive(&b,&c)==Tcs3760SnsMalformed);CHECK(c.samples+c.uids+c.errors==0);
    }
    p=hex("12040000803f2004");pb=envelope(actual);add_event(&pb,1022,timestamp,&p);
    b=report(&pb);report_result(&b,&match,Tcs3760SnsUnsupported,&out);
    p=hex("12040000803f2003");pb=envelope(lookup);add_event(&pb,1022,timestamp,&p);
    b=report(&pb);report_result(&b,&match,Tcs3760SnsUnsupported,&out);
}
static void malformed_and_callback_tests(void) {
    Tcs3760SnsReport out;Buffer pb=envelope(actual),p=sample(0x41280000,3,false);
    add_event(&pb,1025,timestamp,&p);Buffer valid=report(&pb);Calls c={0};
    for (size_t n=0;n<valid.n;++n) {
        Buffer cut=valid;cut.n=n;report_result(&cut,&match,Tcs3760SnsMalformed,&out);
        c=(Calls){0};CHECK(receive(&cut,&c)==Tcs3760SnsMalformed);CHECK(c.uids+c.samples+c.errors==0);
    }
    // Full QMI length with a corrupt trailing TLV, and a corrupt event after a real sample.
    Buffer b=valid;const uint8_t short_tlv[]={0x7f,3,0,1};add_qmi_tail(&b,short_tlv,sizeof short_tlv);
    report_result(&b,&match,Tcs3760SnsMalformed,&out);
    c=(Calls){0};CHECK(receive(&b,&c)==Tcs3760SnsMalformed);CHECK(c.samples==0);
    byte(&pb,0x12);byte(&pb,5);byte(&pb,0x0d);b=report(&pb);
    report_result(&b,&match,Tcs3760SnsMalformed,&out);
    c=(Calls){0};CHECK(receive(&b,&c)==Tcs3760SnsMalformed);CHECK(c.samples==0);
    b=valid;const uint8_t extra[]={0x7f,2,0,1,2};add_qmi_tail(&b,extra,sizeof extra);
    report_result(&b,&match,0,&out);
    b=valid;Buffer id={0};little(&id,client,8);Buffer duplicate={0};tlv(&duplicate,1,id.data,id.n);
    add_qmi_tail(&b,duplicate.data,duplicate.n);report_result(&b,&match,Tcs3760SnsMalformed,&out);
    b=valid;Buffer array={0};little(&array,0,2);duplicate=(Buffer){0};tlv(&duplicate,2,array.data,array.n);
    add_qmi_tail(&b,duplicate.data,duplicate.n);report_result(&b,&match,Tcs3760SnsMalformed,&out);
    b=valid;b.data[3]=0x22;report_result(&b,&match,Tcs3760SnsUnsupported,&out);
    b=valid;b.data[0]=0;report_result(&b,&match,Tcs3760SnsUnsupported,&out);
    b=valid;byte(&b,0);report_result(&b,&match,Tcs3760SnsMalformed,&out);
    b=valid;b.data[21]--;report_result(&b,&match,Tcs3760SnsMalformed,&out); // inner uint16 length
    // Required normal report TLVs and their proved wire widths.
    for (unsigned missing=1;missing<=2;++missing) {
        Buffer body={0},v={0};if (missing!=1) {little(&v,client,8);tlv(&body,1,v.data,v.n);}
        if (missing!=2) {v=(Buffer){0};little(&v,pb.n,2);append(&v,pb.data,pb.n);tlv(&body,2,v.data,v.n);}
        b=qmi(4,0,0x21,&body);report_result(&b,&match,Tcs3760SnsMalformed,&out);
    }
    for (unsigned wrong=1;wrong<=2;++wrong) {
        Buffer body={0},v={0};little(&v,client,8);tlv(&body,1,v.data,wrong==1?7:8);
        v=(Buffer){0};little(&v,pb.n,2);append(&v,pb.data,pb.n);
        tlv(&body,2,v.data,wrong==2?1:v.n);b=qmi(4,0,0x21,&body);
        report_result(&b,&match,Tcs3760SnsMalformed,&out);
    }
    // Missing each required inner event field.
    for (unsigned missing=1;missing<=3;++missing) {
        Buffer e={0};if (missing!=1) fixed(&e,1,1025,4);
        if (missing!=2) fixed(&e,2,timestamp,8);
        if (missing!=3) bytes_field(&e,3,p.data,p.n);
        pb=envelope(actual);bytes_field(&pb,2,e.data,e.n);b=report(&pb);
        report_result(&b,&match,Tcs3760SnsMalformed,&out);
    }
    pb=(Buffer){0};add_event(&pb,1025,timestamp,&p);b=report(&pb);
    report_result(&b,&match,Tcs3760SnsMalformed,&out);
    // Invalid keys, overflowing/truncated varints, groups, truncated fixed widths.
    const char *bad_fields[]={"00","488080808080808080808002","4880",
        "4901020304050607","4d010203","4a050102","08ff","12010d"};
    for (unsigned i=0;i<sizeof bad_fields/sizeof bad_fields[0];++i) {
        pb=envelope(actual);Buffer tail=hex(bad_fields[i]);append(&pb,tail.data,tail.n);b=report(&pb);
        report_result(&b,&match,Tcs3760SnsMalformed,&out);
        c=(Calls){0};CHECK(receive(&b,&c)==Tcs3760SnsMalformed);CHECK(c.samples+c.uids+c.errors==0);
    }
    pb=envelope(actual);byte(&pb,0x4b);b=report(&pb);report_result(&b,&match,Tcs3760SnsUnsupported,&out);
    // Known field with wrong wire type must never be interpreted as fixed32/fixed64.
    Buffer e={0};scalar(&e,1,1025);fixed(&e,2,timestamp,8);bytes_field(&e,3,p.data,p.n);
    pb=envelope(actual);bytes_field(&pb,2,e.data,e.n);b=report(&pb);
    report_result(&b,&match,Tcs3760SnsMalformed,&out);
    e=(Buffer){0};fixed(&e,1,1025,4);scalar(&e,2,timestamp);bytes_field(&e,3,p.data,p.n);
    pb=envelope(actual);bytes_field(&pb,2,e.data,e.n);b=report(&pb);
    report_result(&b,&match,Tcs3760SnsMalformed,&out);
    p=(Buffer){0};scalar(&p,1,10);scalar(&p,2,3);pb=envelope(actual);add_event(&pb,1025,timestamp,&p);
    b=report(&pb);report_result(&b,&match,Tcs3760SnsMalformed,&out);
    p=(Buffer){0};fixed(&p,1,0x41280000,4);fixed(&p,2,3,4);
    pb=envelope(actual);add_event(&pb,1025,timestamp,&p);b=report(&pb);
    report_result(&b,&match,Tcs3760SnsMalformed,&out);
    CHECK(tcs3760_sns_decode_report(NULL,0,&match,&out)==Tcs3760SnsArgument);
    CHECK(tcs3760_sns_decode_report(valid.data,valid.n,&match,NULL)==Tcs3760SnsArgument);
    CHECK(tcs3760_sns_receive_report(valid.data,valid.n,&match,NULL)==Tcs3760SnsArgument);
}
static void error_tests(void) {
    for (unsigned code=0;code<8;++code) {
        Buffer pb=envelope(actual),p=sample(0x41280000,3,false);
        add_event(&pb,1025,timestamp,&p);p=(Buffer){0};scalar(&p,1,code);
        add_event(&pb,130,timestamp+1,&p);Buffer b=report(&pb);Tcs3760SnsReport out;
        report_result(&b,&match,code?Tcs3760SnsRemote:Tcs3760SnsOkay,&out);
        CHECK(out.error_valid&&out.error==code&&out.sample_valid);
        Calls c={0};CHECK(receive(&b,&c)==(code?Tcs3760SnsRemote:Tcs3760SnsOkay));
        CHECK(c.errors==(code?1u:0u)&&c.samples==(code?0u:1u));
        if (code) CHECK(c.error==code);
    }
    Buffer pb=envelope(actual),p={0};scalar(&p,1,3);add_event(&pb,130,1,&p);
    p=(Buffer){0};scalar(&p,1,0);add_event(&pb,130,2,&p);Buffer b=report(&pb);
    Tcs3760SnsReport out;report_result(&b,&match,Tcs3760SnsRemote,&out);CHECK(out.error==3);
    p=(Buffer){0};pb=envelope(actual);add_event(&pb,130,1,&p);b=report(&pb);
    report_result(&b,&match,Tcs3760SnsMalformed,&out);
    p=(Buffer){0};scalar(&p,1,UINT64_MAX);pb=envelope(actual);add_event(&pb,130,1,&p);b=report(&pb);
    report_result(&b,&match,Tcs3760SnsMalformed,&out);
    p=(Buffer){0};scalar(&p,1,0);pb=envelope(actual);add_event(&pb,130,1,&p);b=report(&pb);
    report_result(&b,&match,Tcs3760SnsNoData,&out);CHECK(out.error_valid&&!out.sample_valid);
    Calls c={0};CHECK(receive(&b,&c)==Tcs3760SnsNoData);CHECK(c.errors+c.samples+c.uids==0);
}
typedef struct { uint8_t sent[1200];uint32_t sent_bytes,sends,receives,rx_bytes,node,from,port;
                 Calls calls; } Link;
static int send_packet(void *p,const uint8_t *data,uint32_t n) {
    Link *l=p;CHECK(n<=sizeof l->sent);memcpy(l->sent,data,n);l->sent_bytes=n;l->sends++;return 0;
}
static void route_packet(void *p,QcomQrtr *q,uint32_t port,uint32_t node,uint32_t from,
                         const uint8_t *data,uint32_t n) {
    (void)q;Link *l=p;l->receives++;l->rx_bytes=n;l->node=node;l->from=from;l->port=port;
    Tcs3760SnsCallbacks cb={&l->calls,on_uid,on_sample,on_error};
    CHECK(tcs3760_sns_receive_report(data,n,&match,&cb)==0);
}
static Buffer qrtr(const Buffer *b,uint32_t to,uint32_t confirm) {
    Buffer pkt={0};little(&pkt,1,4);little(&pkt,1,4);little(&pkt,9,4);
    little(&pkt,100,4);little(&pkt,confirm,4);little(&pkt,b->n,4);
    little(&pkt,1,4);little(&pkt,to,4);append(&pkt,b->data,b->n);
    while (pkt.n%4) byte(&pkt,0xee);
    return pkt;
}
static void qrtr_tests(void) {
    Link l={0};QcomQrtr q;qcom_qrtr_init(&q,1,send_packet,&l);
    // A test-only receive table entry checks the existing route/padding API.
    // add_service() is intentionally absent: it advertises NEW_SERVER and
    // cannot be used as an SNS client registration operation.
    q.local_count=1;q.local[0].port=42;q.local[0].receive=route_packet;q.local[0].context=&l;
    Buffer pb=envelope(actual),p=sample(0x41280000,3,false);add_event(&pb,1025,timestamp,&p);
    Buffer b=report(&pb),pkt=qrtr(&b,42,0);
    CHECK(qcom_qrtr_receive(&q,pkt.data,(uint32_t)pkt.n)==0);
    CHECK(l.receives==1&&l.rx_bytes==b.n&&l.node==9&&l.from==100&&l.port==42);
    CHECK(l.calls.samples==1&&l.sends==0);
    pkt=qrtr(&b,43,0);CHECK(qcom_qrtr_receive(&q,pkt.data,(uint32_t)pkt.n)==0);
    CHECK(q.rx_unrouted==1&&l.receives==1&&l.calls.samples==1);
    pkt=qrtr(&b,42,1);CHECK(qcom_qrtr_receive(&q,pkt.data,(uint32_t)pkt.n)==0);
    CHECK(l.sends==1&&get32(l.sent+4)==QCOM_QRTR_RESUME_TX&&q.resumes_sent==1);
    pkt=qrtr(&b,42,0);put32(pkt.data+20,(uint32_t)b.n+4);
    CHECK(qcom_qrtr_receive(&q,pkt.data,(uint32_t)pkt.n)==-1);CHECK(l.receives==2);
    CHECK(qcom_qrtr_receive(&q,pkt.data,31)==-1);
    uint8_t request[80];size_t n=0;CHECK(tcs3760_sns_encode_lookup(1,request,sizeof request,&n)==0);
    CHECK(qcom_qrtr_send_data(&q,42,9,100,request,(uint32_t)n)==0);
    CHECK(get32(l.sent+4)==QCOM_QRTR_DATA&&get32(l.sent+12)==42&&get32(l.sent+28)==100);
    CHECK(get32(l.sent+20)==n&&l.sent_bytes==32+((n+3)&~3u));
    CHECK(!memcmp(l.sent+32,request,n));CHECK(l.sent[l.sent_bytes-1]==0);
    // Maximum normal QMI body fits the proved 1056-byte incoming QRTR size.
    pb=envelope(actual);p=sample(0x41280000,3,false);add_event(&pb,1025,timestamp,&p);
    uint8_t zero[1000]={0};size_t fill=1000-pb.n-3;bytes_field(&pb,9,zero,fill);
    CHECK(pb.n==1000);b=report(&pb);CHECK(b.n==TCS3760_SNS_QMI_REPORT_MAX);
    pkt=qrtr(&b,42,0);CHECK(pkt.n==TCS3760_SNS_QRTR_REPORT_MAX);
    CHECK(qcom_qrtr_receive(&q,pkt.data,(uint32_t)pkt.n)==0);
    CHECK(l.rx_bytes==1023&&l.calls.samples==3);
    // MAX_PACKET=512 is the existing sender capacity; requests fit it.
    // Production RX intent enlargement remains the established owner's task.
}
static Buffer load_fixture(const char *dir,const char *name) {
    char path[4096];CHECK(snprintf(path,sizeof path,"%s/%s.bin",dir,name)>0);
    FILE *f=fopen(path,"rb");CHECK(f!=NULL);Buffer b={0};b.n=fread(b.data,1,sizeof b.data,f);
    CHECK(!ferror(f));CHECK(feof(f));CHECK(fclose(f)==0);return b;
}
static void replay_tests(const char *dir) {
    const char *requests[]={"lookup-request","on-change-request","disable-request"};
    for (unsigned i=0;i<3;++i) {
        Buffer fixture=load_fixture(dir,requests[i]);uint8_t out[80];size_t n=0;
        int r=i==0?tcs3760_sns_encode_lookup(0x1234,out,sizeof out,&n):
            i==1?tcs3760_sns_encode_on_change(actual,0x5678,out,sizeof out,&n):
                 tcs3760_sns_encode_disable(actual,0x5678,out,sizeof out,&n);
        CHECK(r==0&&n==fixture.n&&!memcmp(out,fixture.data,n));
    }
    const char *names[]={"lookup-report","lookup-empty-report","envelope-empty-report",
        "physical-config-report","sample-unpacked-report","sample-packed-report","sample-zero-report",
        "sample-unreliable-report","error-report"};
    const int returns[]={0,1,1,1,0,0,0,0,-5};
    for (unsigned i=0;i<sizeof names/sizeof names[0];++i) {
        Buffer fixture=load_fixture(dir,names[i]);Tcs3760SnsReport out;
        report_result(&fixture,&match,returns[i],&out);
        CHECK(out.client_id==client);
        if (i==0) CHECK(out.uid_event&&out.uid_valid&&out.uid.low==actual.low);
        if (i==1) CHECK(out.uid_event&&!out.uid_valid&&!out.sample_valid);
        if (i==2) CHECK(!out.uid_event&&!out.sample_valid);
        if (i==3) CHECK(out.non_sample_events==1&&!out.uid_event&&!out.sample_valid);
        if (i==4||i==5) CHECK(out.sample_valid&&out.sample.lux_bits==0x426fcccd&&out.sample.timestamp==timestamp);
        if (i==6) CHECK(out.sample_valid&&out.sample.lux_bits==0&&out.sample.status==3);
        if (i==7) CHECK(out.sample_valid&&out.sample.status==0);
        if (i==8) CHECK(out.error_valid&&out.error==3);
    }
    Buffer fixture=load_fixture(dir,"response-success");Tcs3760SnsResponse ack;
    CHECK(tcs3760_sns_decode_response(fixture.data,fixture.n,0x1234,&ack)==0);
    CHECK(ack.client_id_valid&&ack.client_id==client&&ack.result_valid&&!ack.result);
}
int main(int argc,char **argv) {
    CHECK(argc==2);encode_tests();response_tests();lookup_and_routing_tests();
    sample_tests();calibration_tests();malformed_and_callback_tests();error_tests();qrtr_tests();replay_tests(argv[1]);
    printf("PASS: %u checks; schema vectors, bounds, routing, callbacks and maximum normal report\n",checks);
    return 0;
}
