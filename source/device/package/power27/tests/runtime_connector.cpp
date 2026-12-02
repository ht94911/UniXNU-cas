// SPDX-License-Identifier: BSD-2-Clause-Patent
// Execute only the new connector consumer on the retained real worker.
#define main prior_control_cases_not_executed
#include "runtime_control.cpp"
#undef main
#include <string>
static unsigned variant,begins,polls,adc_quiet,stage,current_channel;
static uint64_t ready_at,first_end,paused_gen;
static bool adc_pending;
static std::string connector_rows;
static int begin_adc(void *,unsigned channel,NpAdcNativeReading *out) {
    assert(!adc_pending&&channel<2);++begins;current_channel=channel;
    *out=NpAdcNativeReading{};
    if(variant==3&&channel==0){out->error=EACCES;out->quiescent=1;return -1;}
    adc_pending=true;ready_at=test_ms+250;return 1;
}
static int poll_adc(void *,NpAdcNativeReading *out) {
    assert(adc_pending);++polls;*out=NpAdcNativeReading{};
    if(test_ms<ready_at)return 1;
    if(variant==2){out->error=EIO;return -1;}
    adc_pending=false;out->raw=(uint16_t)(30000+current_channel);
    out->centi_c=current_channel?-250:3154;out->c1024=current_channel?-2560:32307;
    out->converted=out->quiescent=1;return 0;
}
static int quiet_adc(void *) {
    ++adc_quiet;adc_pending=false;return variant==2?EIO:0;
}
static void record(const char *p,size_t n) {
    if(!memcmp(p,"T3 ",3)){assert(!log_stopped);connector_rows.append(p,n);}
}
static void advance(unsigned) {
    assert(test_ms<30000);
    if(variant==1&&stage==3)return; // The shutdown drain also calls IOSleep.
    NpConnectorThermal t={};assert(np_power_connector_copy(&t)==1);
    if(variant==4) {
        assert(!t.enabled&&!begins&&!polls&&connector_rows.empty());
        if(test_ms>3000)system_inshutdown=1;
        return;
    }
    if(variant==2)return; // Worker itself exits on the retained ADC owner.
    if(variant==1&&!stage&&adc_pending) {
        assert(np_power_lifecycle_request(0)==1);stage=1;return;
    }
    if(variant==1&&stage==1&&lifecycle==3) {
        assert(!t.valid_mask&&!adc_pending&&adc_quiet==1);
        paused_gen=t.generation;assert(np_power_lifecycle_request(1)==1);stage=2;return;
    }
    if(!t.generation||(!t.valid_mask&&variant!=3))return;
    if(variant==3){assert(t.attempted==3&&t.valid_mask==2&&t.error==EACCES&&!t.retained);system_inshutdown=1;stage=3;return;}
    assert(t.attempted==3&&t.valid_mask==3&&!t.error&&!t.retained);
    assert(t.sampled_ms[0]<t.sampled_ms[1]&&t.reading[1].centi_c==-250);
    if(variant==1){assert(stage==2&&t.generation>paused_gen);stage=3;system_inshutdown=1;return;}
    if(!stage){first_end=t.end_ms;stage=1;return;}
    if(t.generation==2) {
        assert(t.begin_ms>=first_end+1000&&begins==4&&delivered>0&&polls>begins);
        // Consumer TTL invalidates a copy without erasing the raw evidence.
        const uint64_t original_ms=test_ms;test_ms=t.end_ms+NP_CONNECTOR_TTL_MS+1;
        NpConnectorThermal stale={};assert(np_power_connector_copy(&stale)==1&&!stale.valid_mask&&stale.error==-ESTALE);
        assert(stale.reading[0].raw==t.reading[0].raw&&!stale.reading[0].converted&&stale.reading[0].centi_c==INT32_MIN);
        test_ms=original_ms;stage=3;system_inshutdown=1;
    }
}
int main(int argc,char **argv) {
    assert(argc==3);variant=(unsigned)strtoul(argv[1],nullptr,10);assert(variant<5);test_mode=100;
    NpPowerOps ops={};ops.now_ms=now;ops.poll_link=poll;ops.send_mca=send;ops.read_gauge=gauge_read;
    ops.quiesce=quiet;ops.resume=reactivate;ops.schema_verified=1;ops.mca_reply_timeout_ms=1000;
    ops.property_online=0x20001;ops.property_status=0x2001;ops.property_input_uv=0x20002;ops.property_input_ua=0x20004;
    ops.status_valid_mask=0x1ff;ops.status_charging_mask=0x11f;ops.status_done=5;ops.control_mode=2;
    if(variant!=4){
        ops.begin_connector=begin_adc;assert(np_power27_bind(&ops)==-1);
        ops.poll_connector=poll_adc;assert(np_power27_bind(&ops)==-1);ops.quiesce_adc=quiet_adc;
    }
    assert(np_power27_bind(&ops)==0);started=1;
    NpConnectorThermal t={};assert(np_power_connector_copy(&t)==1&&!t.valid_mask);
    IOLockLock(snapshotLock);assert(np_power_connector_copy(&t)==0);IOLockUnlock(snapshotLock);
    persistentLog=1;additional_sleep=advance;additional_log=record;worker(nullptr,0);
    assert(workerExited&&log_stopped&&!writes&&!local_writes&&!auth.enabled);
    assert(np_power_connector_copy(&t)==1&&!t.valid_mask);
    if(variant==2){assert(lifecycle==-1&&adc_quiet==1&&begins==1&&t.retained&&t.reading[0].error==EIO);}
    else {assert(lifecycle==5);if(variant!=4)assert(stage==3);}
    FILE *out=fopen(argv[2],"wb");assert(out);assert(fwrite(connector_rows.data(),1,connector_rows.size(),out)==connector_rows.size());assert(!fclose(out));
    printf("PASS new connector worker%u: continuation/cohort/PM/partial/retained/TTL; no old charge tests\n",variant);
}
