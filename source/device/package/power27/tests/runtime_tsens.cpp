// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run only the new TSENS consumer on the retained real worker/wire fixture.
#define main prior_control_cases_not_executed
#include "runtime_control.cpp"
#undef main
#include <string>
static unsigned variant,tsens_reads,stage;
static uint64_t before_suspend,first_end;
static std::string tsens_rows;
static int sensor_read(void *,uint64_t pa,uint32_t *raw) {
    for(unsigned c=0;c<7;++c) {
        const auto &p=np_tsens_controllers[c];
        if(pa>=p.tm_pa+0xa0&&pa<p.tm_pa+0xa0+4*p.sensors) {
            const unsigned s=(unsigned)((pa-p.tm_pa-0xa0)/4);
            *raw=NP_TSENS_VALID_BIT|(tsens_reads==1?(c*100+s):(0x1000-15));
            return 0;
        }
    }
    return EACCES;
}
static int read_tsens(void *,NpTsensSample *out) {
    ++tsens_reads;
    if(variant==1&&tsens_reads==2)return EIO; // Error before output: old validity must disappear.
    const NpTsensReadOps ops={nullptr,sensor_read};
    return np_tsens_sample(&ops,out);
}
static void record(const char *p,size_t n) {
    if(!memcmp(p,"T2 ",3)) {assert(!log_stopped);tsens_rows.append(p,n);}
}
static void advance(unsigned) {
    assert(test_ms<60000);
    NpTsensThermal t={};assert(np_power_tsens_copy(&t)==1);
    if(variant==2) {
        assert(!t.enabled&&!tsens_reads&&tsens_rows.empty());
        if(test_ms>3000)system_inshutdown=1;
        return;
    }
    if(!stage&&t.generation==1) {
        assert(t.sample.valid_mask==((UINT64_C(1)<<55)-1)&&t.sample.read_mask==t.sample.valid_mask);
        first_end=t.end_ms;
        if(!variant) {assert(np_power_lifecycle_request(0)==1);stage=1;before_suspend=tsens_reads;}
        else stage=1;
    } else if(!variant&&stage==1&&lifecycle==3) {
        assert(t.error==-ESTALE&&!t.sample.valid_mask&&!t.sample.read_mask&&tsens_reads==before_suspend);
        for(const auto &r:t.sample.readings)assert(!r.valid&&r.deci_c==INT32_MIN);
        assert(np_power_lifecycle_request(1)==1);stage=2;
    } else if(!variant&&stage==2&&lifecycle==1&&t.generation==2) {
        assert(t.end_ms>first_end&&tsens_reads==2);
        for(const auto &r:t.sample.readings)assert(r.valid&&r.deci_c==-15);
        stage=3;system_inshutdown=1;
    } else if(variant==1&&t.generation==2) {
        assert(t.enabled&&t.error==EIO&&!t.sample.valid_mask&&!t.sample.read_mask&&lifecycle==1);
        for(const auto &r:t.sample.readings)assert(!r.valid&&r.deci_c==INT32_MIN);
        stage=3;system_inshutdown=1;
    }
}
int main(int argc,char **argv) {
    assert(argc==3);variant=(unsigned)strtoul(argv[1],nullptr,10);assert(variant<3);test_mode=100;
    NpPowerOps ops={};ops.now_ms=now;ops.poll_link=poll;ops.send_mca=send;ops.read_gauge=gauge_read;
    ops.quiesce=quiet;ops.resume=reactivate;ops.schema_verified=1;ops.mca_reply_timeout_ms=1000;
    ops.property_online=0x20001;ops.property_status=0x2001;ops.property_input_uv=0x20002;ops.property_input_ua=0x20004;
    ops.status_valid_mask=0x1ff;ops.status_charging_mask=0x11f;ops.status_done=5;ops.control_mode=2;
    if(variant!=2)ops.read_tsens=read_tsens;
    assert(np_power27_bind(&ops)==0);started=1;
    NpTsensThermal unavailable={};assert(np_power_tsens_copy(&unavailable)==1&&!unavailable.sample.valid_mask);
    IOLockLock(snapshotLock);assert(np_power_tsens_copy(&unavailable)==0);IOLockUnlock(snapshotLock);
    persistentLog=1;additional_sleep=advance;additional_log=record;worker(nullptr,0);
    if(!workerExited||lifecycle!=5||!log_stopped||writes)fprintf(stderr,"TSENS worker result: variant=%u exited=%u lifecycle=%d logstop=%u writes=%u stage=%u reads=%u authstate=%u authowned=%u buckstate=%u buckowned=%u pending=%u\n",variant,workerExited,lifecycle,(unsigned)log_stopped,writes,stage,tsens_reads,auth.state,auth.owned,control.buck.state,control.buck.owned,control.buck.pending);
    assert(workerExited&&lifecycle==5&&log_stopped&&!writes);
    assert(np_power_tsens_copy(&unavailable)==1&&!unavailable.sample.valid_mask);
    if(variant!=2)assert(stage==3&&tsens_reads==2);
    FILE *out=fopen(argv[2],"wb");assert(out);assert(fwrite(tsens_rows.data(),1,tsens_rows.size(),out)==tsens_rows.size());assert(!fclose(out));
    printf("PASS new TSENS worker%u: raw cohort, PM/invalid replacement and optional-off; no old charge/auth tests\n",variant);
}
