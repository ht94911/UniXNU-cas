// SPDX-License-Identifier: BSD-2-Clause-Patent
// New connector policy on the retained real worker; old fixture main is unused.
#define main prior_control_cases_not_executed
#include "runtime_control.cpp"
#undef main
#include <string>
static unsigned policy_variant,policy_stage,adc_begins,adc_polls,adc_quiet,current_adc;
static unsigned cid_reads,otg_reads;
static uint64_t adc_ready_ms,paused_generation,first_resume_generation;
static bool adc_pending,initial_ready;
static std::string connector_rows;

static int connector_begin(void *,unsigned channel,NpAdcNativeReading *out) {
    assert(!adc_pending&&channel<2);++adc_begins;current_adc=channel;*out=NpAdcNativeReading{};
    if(policy_variant==5&&channel==0){out->error=EACCES;out->quiescent=1;return -1;}
    adc_pending=true;adc_ready_ms=test_ms+250;return 1;
}
static int connector_poll(void *,NpAdcNativeReading *out) {
    assert(adc_pending);++adc_polls;*out=NpAdcNativeReading{};if(test_ms<adc_ready_ms)return 1;
    adc_pending=false;int temperature=40;
    if(policy_stage<2){if(policy_variant==0)temperature=66;else if(policy_variant==1)temperature=60;}
    out->raw=(uint16_t)(30000+current_adc);out->centi_c=temperature*100;out->c1024=temperature*1024;
    out->converted=out->quiescent=1;return 0;
}
static int connector_quiet(void *) {++adc_quiet;adc_pending=false;return 0;}
static int connector_board_quiet(void *) {assert(!adc_pending);++quiet_calls;return 0;}
static int connector_board_resume(void *) {++resume_calls;linked=false;return 0;}
static int connector_identity(void *,NpGaugeIdentity *out) {
    *out=NpGaugeIdentity{};out->valid=3;out->cell_code='F';memcpy(out->device_name,"BM6N",5);return 0;
}
static int connector_wire_send(void *context,const uint8_t *bytes,uint32_t size) {
    assert(np_le32(bytes+8)==NP_MCA_READ);
    const uint32_t p=np_le32(bytes+12);if(p==0x21022)++cid_reads;else if(p==0x21023)++otg_reads;
    return send(context,bytes,size);
}
static int connector_wire_poll(void *context) {
    if(wire_pending&&test_ms>=reply_at&&(np_le32(wire+12)==0x21022||np_le32(wire+12)==0x21023)) {
        uint8_t answer[NP_MCA_RESPONSE]={};memcpy(answer,wire,16);np_put32(answer+20,np_le32(wire+16));
        np_put32(answer+24,np_le32(wire+12)==0x21022&&policy_variant==2?1:0);
        wire_pending=false;++delivered;np_power27_receive(1,answer,sizeof(answer));return 0;
    }
    return poll(context);
}
static void connector_record(const char *data,size_t size) {
    if(memcmp(data,"T3 ",3))return;
    assert(!log_stopped&&size<1024&&data[size-1]=='\n');
    if(policy_variant==3)assert(strstr(data,"thermal_vote=0\n"));
    else assert(strstr(data,"thermal_vote=1 "));
    connector_rows.append(data,size);
}
static void connector_advance(unsigned) {
    assert(test_ms<30000);if(policy_stage==4)return;
    NpConnectorPolicyStatus p={};assert(np_power_connector_policy_copy(&p));
    const auto &v=p.vote;
    if(policy_variant==3||policy_variant==4) {
        assert(!p.enabled&&!cid_reads&&!otg_reads);
        NpConnectorThermal c={};assert(np_power_connector_copy(&c));
        if((policy_variant==3&&c.generation>=2)||(policy_variant==4&&test_ms>3000)) {
            policy_stage=4;system_inshutdown=1;
        }
        return;
    }
    assert(p.enabled&&!p.signals.board_temperature_c.valid);
    if(policy_variant==5) {
        if(v.cohort.generation) {
            assert(v.cohort.attempted==3&&v.cohort.valid_mask==2&&v.cohort.error==EACCES);
            assert(!v.charge_allowed&&!v.decision_complete&&!v.temperature_valid_mask&&!v.rate_valid_mask);
            assert(strstr(connector_rows.c_str(),"cc0=none ")&&strstr(connector_rows.c_str(),"tc1=none "));
            policy_stage=4;system_inshutdown=1;
        }
        return;
    }
    if(!policy_stage) {
        if(v.temperature_valid_mask==3&&p.signals.cid.valid&&p.signals.otg_plugin.valid) {
            assert(p.jeita.valid&&p.jeita.full_valid&&p.jeita.enabled&&p.effective_policy_valid);
            if(policy_variant==0)assert(v.latch&&!v.charge_allowed&&!p.effective_policy_enabled);
            else if(policy_variant==1)assert(!v.latch&&v.cooldown_wait&&!v.charge_allowed&&!v.decision_complete&&!p.effective_policy_enabled);
            else assert(v.charge_allowed&&!v.latch&&!v.cooldown_wait&&p.effective_policy_enabled&&p.signals.cid.value==1);
            initial_ready=true;
        }
        if(initial_ready&&adc_pending) {
            paused_generation=v.cohort.generation;assert(np_power_lifecycle_request(0)==1);policy_stage=1;
        }
        return;
    }
    if(policy_stage==1&&lifecycle==3) {
        assert(!adc_pending&&adc_quiet==1&&quiet_calls==1);
        assert(!v.temperature_valid_mask&&!v.rate_valid_mask&&!v.rate_initialized_mask&&!v.charge_allowed);
        assert(v.latch==(policy_variant==0)&&v.cooldown_wait==(policy_variant==1));
        assert(!p.signals.usb_online.valid&&!p.signals.cid.valid&&!p.signals.otg_plugin.valid);
        assert(!p.cid.valid&&!p.otg_plugin.valid&&v.last_error);
        assert(np_power_lifecycle_request(1)==1);policy_stage=2;return;
    }
    if(policy_stage==2&&lifecycle==1&&v.cohort.generation>paused_generation&&v.temperature_valid_mask==3) {
        assert(v.temperature_c[0]==40&&v.temperature_c[1]==40);
        assert(!v.rate_valid_mask&&!v.rate_initialized_mask&&!v.charge_allowed&&!v.decision_complete);
        assert(v.latch==(policy_variant==0)&&v.cooldown_wait==(policy_variant==1));
        first_resume_generation=v.cohort.generation;policy_stage=3;return;
    }
    if(policy_stage==3&&v.cohort.generation>first_resume_generation&&p.signals.cid.valid&&p.signals.otg_plugin.valid) {
        assert(v.temperature_valid_mask==3&&v.rate_valid_mask==3&&!v.rate_initialized_mask&&v.rate_interval_ms);
        assert(!v.latch&&!v.cooldown_wait&&v.charge_allowed&&v.decision_complete);
        assert(p.effective_policy_enabled&&p.signals.cid.value==(policy_variant==2));
        // A fresh same-cohort copy may already show steady allowed state
        // after the evaluator's single RECOVERED transition.
        policy_stage=4;system_inshutdown=1;
    }
}
int main(int argc,char **argv) {
    assert(argc==3);policy_variant=(unsigned)strtoul(argv[1],nullptr,10);assert(policy_variant<6);test_mode=100;
    NpPowerOps ops={};ops.now_ms=now;ops.poll_link=connector_wire_poll;ops.send_mca=connector_wire_send;
    ops.read_gauge=gauge_read;ops.read_identity=connector_identity;ops.country_cn=1;
    ops.quiesce=connector_board_quiet;ops.resume=connector_board_resume;ops.schema_verified=1;ops.mca_reply_timeout_ms=1000;
    ops.property_online=0x20001;ops.property_status=0x2001;ops.property_input_uv=0x20002;ops.property_input_ua=0x20004;
    ops.status_valid_mask=0x1ff;ops.status_charging_mask=0x11f;ops.status_done=5;
    ops.control_mode=policy_variant==3?2:5;
    if(policy_variant!=4){ops.begin_connector=connector_begin;ops.poll_connector=connector_poll;ops.quiesce_adc=connector_quiet;}
    assert(!np_power27_bind(&ops));started=1;
    NpConnectorPolicyStatus p={};assert(np_power_connector_policy_copy(&p));
    assert(p.enabled==(policy_variant!=3&&policy_variant!=4)&&!p.vote.temperature_valid_mask);
    IOLockLock(controlLock);assert(!np_power_connector_policy_copy(&p));IOLockUnlock(controlLock);
    assert(!np_power_connector_policy_copy(nullptr));
    persistentLog=1;additional_sleep=connector_advance;additional_log=connector_record;worker(nullptr,0);
    assert(policy_stage==4&&workerExited&&lifecycle==5&&log_stopped&&!writes&&!local_writes);
    assert(np_power_connector_policy_copy(&p)&&!p.vote.temperature_valid_mask&&!p.vote.charge_allowed);
    if(policy_variant<3)assert(resume_calls==1&&adc_quiet==2&&quiet_calls==2&&cid_reads>1&&otg_reads>1);
    if(policy_variant==4)assert(!adc_begins&&!adc_polls&&connector_rows.empty());
    FILE *file=fopen(argv[2],"wb");assert(file);assert(fwrite(connector_rows.data(),1,connector_rows.size(),file)==connector_rows.size());assert(!fclose(file));
    printf("PASS new Runtime connector policy%u: PM latch/wait/rate rebuild or disabled/partial, one control-lock status, existing worker and bounded T3\n",policy_variant);
}
