// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the added eight-input consumer on the real existing worker only.
#define main prior_control_cases_not_executed
#include "runtime_control.cpp"
#undef main
#include <string>
static unsigned variant,begins,polls,battery_reads,adc_quiet,stage,current_channel;
static uint64_t ready_at,first_end,paused_generation;
static bool adc_pending,epoch_changed;
static unsigned gauge_at_fence,delivered_at_fence,begin_at_fence;
static std::string board_rows;
static int begin_adc(void *,unsigned channel,NpAdcNativeReading *out) {
    assert(!adc_pending&&channel<8);++begins;current_channel=channel;
    *out=NpAdcNativeReading{};
    if(variant==2&&channel==4){out->error=EACCES;out->quiescent=1;return -1;}
    adc_pending=true;ready_at=test_ms+(variant==6?450:100);return 1;
}
static int poll_adc(void *,NpAdcNativeReading *out) {
    assert(adc_pending);++polls;*out=NpAdcNativeReading{};
    if(test_ms<ready_at)return 1;
    if((variant==3&&current_channel==3)||(variant==9&&current_channel==0)){
        out->error=EIO;return -1;
    }
    adc_pending=false;out->raw=(uint16_t)(30000+current_channel);
    out->c1024=32000+(int)current_channel*1000;
    out->centi_c=(int32_t)((int64_t)out->c1024*100/1024);
    out->converted=out->quiescent=1;return 0;
}
static int battery_temperature(void *,NpBoardTemperatureReading *out) {
    ++battery_reads;*out=NpBoardTemperatureReading{};
    out->begin_ms=test_ms;test_ms+=4;out->end_ms=test_ms;
    out->raw=variant==1?4011:3067;
    out->error=np_bq_original_temperature_milli_c(out->raw,&out->milli_c);
    out->valid=!out->error;return out->error;
}
static int quiet_adc(void *) {
    ++adc_quiet;adc_pending=false;return variant==3||variant==9?EIO:0;
}
static void record(const char *p,size_t n) {
    if(n>16&&!memcmp(p,"T3 board_diag=1 ",16)){
        assert(!log_stopped&&strstr(p,"board_valid=0"));board_rows.append(p,n);
    }
}
static void advance(unsigned) {
    assert(test_ms<30000);
    if(stage==3)return;
    NpBoardThermal t={};assert(np_power_board_thermal_copy(&t)==1);
    if(variant==7) {
        assert(!t.enabled&&!battery_reads&&board_rows.empty());
        if(connectorThermal.generation){assert(begins==2);stage=3;system_inshutdown=1;}
        return;
    }
    if(variant==3||variant==9){
        if(!control.adc_error)return;
        if(!stage){
            assert(lifecycle==1&&!workerExited&&!log_stopped&&t.retained&&!t.valid_mask);
            assert(control.adc_error==EIO&&!control.allow_control&&control.buck.stop);
            assert(connectorThermal.valid_mask==0&&!connectorActive&&!boardActive);
            gauge_at_fence=(unsigned)gauge.generation;delivered_at_fence=delivered;
            begin_at_fence=begins;first_end=test_ms;stage=1;return;
        }
        assert(begins==begin_at_fence&&adc_pending);
        if(test_ms<first_end+5000)return;
        assert(gauge.generation>gauge_at_fence&&delivered>delivered_at_fence);
        assert(lifecycle==1&&!workerExited&&!log_stopped);
        stage=3;system_inshutdown=1;return;
    }
    if(variant==4&&!stage&&boardPending){
        assert(np_power_lifecycle_request(0)==1);paused_generation=stagingBoard.generation;stage=1;return;
    }
    if(variant==4&&stage==1&&lifecycle==3) {
        assert(!t.valid_mask&&!t.derived_valid&&!adc_pending&&adc_quiet==1);
        assert(np_power_lifecycle_request(1)==1);stage=2;return;
    }
    if(variant==5&&!epoch_changed&&boardPending&&boardChannel==3) {
        np_power27_link(0,1);np_power27_link(1,2);epoch_changed=true;
    }
    if(variant==8&&!epoch_changed&&connectorPending&&connectorChannel==0) {
        np_power27_link(0,1);np_power27_link(1,2);epoch_changed=true;
    }
    if(!t.generation)return;
    assert(t.enabled&&t.attempted_mask==0xff&&!t.retained);
    assert(t.raw[0]==(variant==1?4011:3067)&&t.raw[2]==30000&&t.raw[1]==30002);
    if(variant==1)assert(t.valid_mask==0xfe&&t.errors[0]==ERANGE&&!t.derived_valid);
    else if(variant==2)assert(t.valid_mask==0xef&&t.errors[4]==EACCES&&!t.derived_valid);
    else if(variant==5||variant==8)assert(epoch_changed&&!t.valid_mask&&!t.derived_valid);
    else if(variant==6)assert(t.valid_mask!=0xff&&!t.derived_valid&&t.errors[2]==ESTALE);
    else {
        assert(t.valid_mask==0xff&&t.derived_valid&&t.input_milli_c[0]==33700);
        // Preserve the original sysfs TC1024 value in the board formula.
        assert(t.input_milli_c[2]==32000&&t.input_milli_c[1]==34000);
        assert(t.sampled_ms[2]<t.sampled_ms[0]&&t.sampled_ms[0]<t.sampled_ms[1]);
        int32_t maximum=t.direction_milli_c[0];
        for(unsigned i=1;i<5;++i)if(t.direction_milli_c[i]>maximum)maximum=t.direction_milli_c[i];
        assert(t.formula_milli_c==maximum&&t.global_comp_milli_c==0);
    }
    if(variant==4){assert(stage==2&&battery_reads==2&&t.generation>paused_generation);}
    if(!variant&&!stage){first_end=t.end_ms;stage=1;return;}
    if(!variant&&t.generation<2)return;
    if(!variant)assert(t.begin_ms>=first_end+1000&&begins==16&&battery_reads==2&&polls>begins);
    if(!variant) {
        const uint64_t original_ms=test_ms;test_ms=t.end_ms+NP_CONNECTOR_TTL_MS+1;
        NpBoardThermal stale={};assert(np_power_board_thermal_copy(&stale)==1);
        assert(!stale.valid_mask&&!stale.derived_valid&&stale.raw[0]==3067&&stale.errors[0]==-ESTALE);
        test_ms=original_ms;
    }
    stage=3;system_inshutdown=1;
}
#ifndef NP_RUNTIME_BOARD_MAIN
#define NP_RUNTIME_BOARD_MAIN main
#endif
int NP_RUNTIME_BOARD_MAIN(int argc,char **argv) {
    assert(argc==3);variant=(unsigned)strtoul(argv[1],nullptr,10);assert(variant<10);test_mode=100;
    NpPowerOps ops={};ops.now_ms=now;ops.poll_link=poll;ops.send_mca=send;ops.read_gauge=gauge_read;
    ops.quiesce=quiet;ops.resume=reactivate;ops.schema_verified=1;ops.mca_reply_timeout_ms=1000;
    ops.property_online=0x20001;ops.property_status=0x2001;ops.property_input_uv=0x20002;ops.property_input_ua=0x20004;
    ops.status_valid_mask=0x1ff;ops.status_charging_mask=0x11f;ops.status_done=5;ops.control_mode=2;
    if(variant!=7){ops.read_original_temperature=battery_temperature;assert(np_power27_bind(&ops)==-1);}
    ops.begin_connector=begin_adc;ops.poll_connector=poll_adc;ops.quiesce_adc=quiet_adc;
    assert(np_power27_bind(&ops)==0);started=1;persistentLog=1;
    additional_sleep=advance;additional_log=record;worker(nullptr,0);
    NpBoardThermal t={};assert(np_power_board_thermal_copy(&t)==1&&!t.valid_mask&&!t.derived_valid);
    if(variant==1)assert(t.errors[0]==ERANGE);
    if(variant==2)assert(t.errors[4]==EACCES);
    if(variant==3)assert(t.errors[3]==EIO);
    if(variant==9)assert(t.errors[2]==EIO);
    assert(workerExited&&log_stopped&&!writes&&!local_writes&&!auth.enabled);
    if(variant==3)assert(lifecycle==-1&&adc_quiet==1&&begins==4&&battery_reads==1&&t.retained&&stage==3);
    else if(variant==9)assert(lifecycle==-1&&adc_quiet==1&&begins==1&&!battery_reads&&t.retained&&stage==3);
    else assert(lifecycle==5&&stage==3);
    FILE *out=fopen(argv[2],"wb");assert(out);assert(fwrite(board_rows.data(),1,board_rows.size(),out)==board_rows.size());assert(!fclose(out));
    printf("PASS board worker043 case%u: actual continuation/cohort/source/PM/partial/TTL; no charge test repeats\n",variant);
    return 0;
}
