// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "NezhaAudioPlayback.h"
#ifdef NEZHA_ALS_NATIVE_OWNER
#include "../NezhaAlsNativeCaller.h"
#include "NezhaSensorNativeCaller.h"
#endif
#include "NezhaAudioService.h"
#include <Sm8850ResourcesNative.h>
#include <IOKit/IOLib.h>
#include <string.h>
extern "C" volatile int nezha_touch_stage;
namespace {
int failed(NaNativePlayback *s,int r) {s->error=r;return r;}
NaOwnedBuffer owned(const NaNativeMemory &m) {return {m.va,{m.physical,m.bytes}};}
int smem_lock(void *v) {return na_resource_owner_smem_lock(&static_cast<NaNativePlayback *>(v)->inputs.resources);}
void smem_unlock(void *v) {na_resource_owner_smem_unlock(&static_cast<NaNativePlayback *>(v)->inputs.resources);}
void doorbell(void *v,uint32_t signal) {na_resource_owner_doorbell(&static_cast<NaNativePlayback *>(v)->inputs.resources,signal);}
int dispatch(void *v) {
    auto *s=static_cast<NaNativePlayback *>(v);int r=na_native_smmu_faulted(&s->domain);
    if (!r && s->assembly.adsp.stage==NaAdspDma) {
        r=na_native_adsp_watchdog_prepare(&s->watchdog,&s->inputs.resources,&s->assembly.adsp,s->plan.adsp_lease);
#ifdef NEZHA_ALS_NATIVE_OWNER
        if (!r && !s->sensor_buffers_done && s->assembly.adsp.initial_stop_mask==3 && s->assembly.adsp.masters_stopped) {
            s->sensor_buffers_done=1;
            int sr=nezha_sensor_native_buffers(&s->sensor,&s->inputs.resources,&s->assembly.adsp);
            if (sr) printf("NEZHA SENSOR (unified ADSP): buffers rc=%d (audio continues)\n",sr);
        }
#endif
    }
    return r ? r:na_resource_owner_dispatch(&s->inputs.resources);
}
int sync(void *v,const NaOwnedBuffer *buffer,uint32_t offset,uint32_t bytes,int device) {
    auto *s=static_cast<NaNativePlayback *>(v);
    for (auto &m:s->dma) if (buffer->cpu==m.va && buffer->physical.base==m.physical && buffer->physical.bytes==m.bytes)
        return na_native_sync(&m,offset,bytes,device);
    return NA_OWNERSHIP;
}
}
#ifdef NEZHA_ALS_NATIVE_OWNER
void sensor_poll_unified(void *v,uint64_t now_us) {
    auto *s=static_cast<NaNativePlayback *>(v);
    if (!s || s->sensor.error) return;
    if (!s->sensor_linked && s->sensor.mapped && s->assembly.adsp.glink_initialized) {
        s->sensor_linked=1;
        int sr=nezha_sensor_native_link(&s->sensor,&s->assembly.adsp);
        if (sr) printf("NEZHA SENSOR (unified ADSP): link rc=%d\n",sr);
    }
    if (s->sensor.linked) nezha_sensor_native_poll(&s->sensor,&s->assembly.adsp,now_us);
}
#endif
extern "C" int na_native_speaker_config(NaNativePlaybackConfig *c,const uint8_t revisions[2],uint32_t numer,uint32_t denom) {
    if (!c || !revisions || !numer || !denom) return NA_ARGUMENT;
    NaNativePlaybackConfig plan={};
    plan.speaker.revision[0]=revisions[0];plan.speaker.revision[1]=revisions[1];
    plan.speaker.revision_mask[0]=plan.speaker.revision_mask[1]=0xff;
    // Stock mixer speaker path + actual saved Android hw_params/format logs.
    // TI intentionally labels 32-bit slots as24; this exact IV12/VBAT1 entry
    // was selected for BOTH amps, so do not use its near-match fallback.
    plan.speaker.profile="music_18dB_stereo";
    plan.speaker.rx_format="32BIT";plan.speaker.tx_format="24_I2S_02_12_1";
    // Restore the factory default index55/0x40000000 on both actual tuning
    // tables. The endpoint rejects gain above either table's default; HAL
    // software volume, factory calibration and running VI remain required.
    plan.speaker.dvc_index[0]=plan.speaker.dvc_index[1]=55;
    // Software-owned GPR ports and IOVAs; these are not borrowed physical RAM.
    plan.port[0]=0x7000;plan.port[1]=0x7002;
    plan.iova[0]=0x40000000;plan.iova[1]=0x40010000;
    // Stock primary TDM,48k*2slots*32bits; DT attribute4. Downstream
    // msm_common_snd_hw_params uses no extra core vote for this48k PRI route.
    plan.resources[0]={NaPrmClock,0x200,48000*2*32,4};
    plan.resource_count=1;plan.output_votes=1;
    plan.timebase_numer=numer;plan.timebase_denom=denom;*c=plan;return NA_OK;
}
extern "C" int na_native_capture_config(NaNativePlaybackConfig *c) {
    if (!c || c->capture_probe || c->input_votes || c->port[2] || c->iova[2] ||
        c->resource_count!=1 || c->output_votes!=1 || !c->timebase_numer || !c->timebase_denom ||
        c->resources[0].kind!=NaPrmClock || c->resources[0].id!=0x200 ||
        c->resources[0].hz!=3072000 || c->resources[0].attribute!=4) return NA_ARGUMENT;
    // Exact stock audio-ext-clk-up/DTS core and root requests. The codec's
    // 4.8MHz division does not change these19.2MHz PRM requests.
    c->resources[1]={NaPrmCore,1,0,0};c->resources[2]={NaPrmCore,2,0,0};
    c->resources[3]={NaPrmClock,0x30c,19200000,1};
    c->resources[4]={NaPrmClock,0x307,19200000,1};
    c->resource_count=5;c->input_votes=0x1e;
    c->iova[2]=0x40020000;c->port[2]=0x7001;c->capture_probe=1;return NA_OK;
}
extern "C" int na_native_playback_prepare(NaNativePlayback *s,const NaNativePlaybackConfig *c) {
    if (!s || !c || s->attempted || s->ready || s->error ||
        c->capture_probe>1 || c->input_ready>1 || (c->input_ready && !c->capture_probe) || (c->capture_probe ? !c->input_votes:
            (c->input_votes || c->iova[2] || c->port[2])) ||
        !c->resource_count || c->resource_count>NA_PRM_RESOURCES || !c->output_votes ||
        ((c->output_votes|c->input_votes)>>c->resource_count) || !c->timebase_numer || !c->timebase_denom ||
        c->speaker.revision_mask[0]!=0xff || c->speaker.revision_mask[1]!=0xff) return NA_ARGUMENT;
    const unsigned streams=c->capture_probe ? 3:2;
    for (unsigned i=0;i<streams;++i) {
        if (!c->port[i] || !c->iova[i] || (c->iova[i]&4095) ||
            (uint64_t)c->iova[i]+65536>UINT64_C(0x100000000)) return NA_ARGUMENT;
        for (unsigned j=0;j<i;++j) if (c->port[i]==c->port[j] ||
            na_ranges_overlap({c->iova[i],65536},{c->iova[j],65536})) return NA_ARGUMENT;
    }
    for (unsigned i=0;i<c->resource_count;++i) {
        const auto &r=c->resources[i];
        if (r.kind>NaPrmClock || !r.id || (r.kind==NaPrmClock && !r.hz)) return NA_ARGUMENT;
        for (unsigned j=0;j<i;++j) if (r.kind==c->resources[j].kind && r.id==c->resources[j].id) return NA_ARGUMENT;
    }
    // Validate immutable private graph/tuning/calibration before claiming any
    // shared hardware resource. This never treats a zero-filled CI slot as input.
    NaInputPack pack;int r=na_native_audio_inputs(&pack);if (r) return r;
    r=na_playback_inputs(&s->playback,&pack,&c->speaker);if (r) return r;
    if (c->capture_probe) {r=na_capture_inputs(&s->capture,&pack);if (r) return r;}
    r=na_native_prepare_adsp_inputs(&s->inputs,&s->plan);
    if (r==NA_BUSY && !s->inputs.attempted) {
        // Dependency wait has acquired no resources. The retained input view
        // is safe to discard, allowing the same caller to wait for touch/USB.
        s->playback={};s->capture={};return r;
    }
    s->attempted=1;if (r) return failed(s,r);
    auto &p=s->plan;uint64_t lease=p.adsp_lease;
    r=na_playback_plan(&p,&s->playback);if (r) return failed(s,r);
    if (c->capture_probe) {r=na_capture_plan(&p,&s->capture);if (r) return failed(s,r);}
    r=na_native_map(&s->smem,{0x81d00000,0x200000},lease);if (r) return failed(s,r);
    r=na_native_map(&s->qmp,{0x0c300000,0x1000},lease);if (r) return failed(s,r);
    r=na_native_map(&s->cmd_db,{0x81c60000,0x20000},lease);if (r) return failed(s,r);
    p.smem=s->smem.va;p.qmp=reinterpret_cast<volatile uint32_t *>(s->qmp.va);
    p.cmd_db=const_cast<const uint8_t *>(s->cmd_db.va);p.tcs=1;
    p.proxy=na_resource_owner_proxy(&s->inputs.resources);
    for (unsigned i=0;i<streams;++i) {
        r=na_native_allocate(&s->dma[i],65536);if (r) return failed(s,r);
        auto &stream=p.stream[i==2 ? 1:i ? 2:0];stream.dma=owned(s->dma[i]);stream.iova=c->iova[i];stream.port=c->port[i];
    }
    r=na_native_allocate(&s->tables,64*4096);if (r) return failed(s,r);p.tables=owned(s->tables);
    r=na_native_smmu_bind(&s->domain,&s->inputs.resources,&p.smmu);if (r) return failed(s,r);
    r=na_native_tas_board(&s->board,s->inputs.resources.common,&p.board);if (r) return failed(s,r);
    if (c->capture_probe) {
        r=na_native_mic_board(&s->microphone,s->inputs.resources.common,&p.capture_board);if (r) return failed(s,r);
    }
    r=nezha_audio_allocate_maps(&p.status,&p.output_ring,&p.input_ring,c->capture_probe);if (r) return failed(s,r);
    memcpy(p.resources,c->resources,c->resource_count*sizeof *c->resources);
    p.resource_count=c->resource_count;p.output_votes=c->output_votes;p.input_votes=c->input_votes;
    p.timebase_numer=c->timebase_numer;p.timebase_denom=c->timebase_denom;
    p.capture_proven=c->input_ready;
    if (c->input_ready) p.capture_probe_allowed=0;
    p.ops={s,smem_lock,smem_unlock,doorbell,sync,na_native_host_time,dispatch};
    r=na_assembly_init(&s->assembly,&p,na_native_now_us(nullptr)/1000);if (r) return failed(s,r);
    /* Pandora0301 and102 keep output/VI running silently between requests.
     * The combined system may wait in its UI before the first audio request;
     * start that same idle hold before publishing the production input HAL.
     * Runtime output_idle is already set, and input/request remain clear. */
    if (c->input_ready) s->assembly.driver.runtime.output_held=1;
    // Carry the actual037 channel-opening path and diagnostic timing into
    // this first playback candidate; do not silently change DSP bring-up.
    s->assembly.adsp.gpr_initiator=1;
    s->assembly.adsp.glink_delay_ms=8000;
    s->assembly.adsp.glink_observe_ms=100;
    r=na_resource_owner_ipcc(&s->inputs.resources,&s->assembly.adsp);if (r) return failed(s,r);
    s->ready=1;return NA_OK;
}
extern "C" int na_native_playback_start_step(NaNativePlaybackStart *s,uint64_t now,uint32_t numer,uint32_t denom) {
    if (!s || !numer || !denom || now>UINT64_MAX-120000 || s->capture_frames>2*NA_AUDIO_RATE ||
        s->input_ready>1 || (s->input_ready && s->capture_frames)) return NA_ARGUMENT;
    if (s->error) return s->error;
    if (s->phase==4) return NA_OK;
    if (!s->deadline) s->deadline=now+120000;
    int r=now>=s->deadline ? NA_TIMEOUT:NA_OK;
    if (!r && !s->phase) {
        if (__atomic_load_n(&nezha_touch_stage,__ATOMIC_ACQUIRE)!=7 || !sm8850_usb_domain_ready()) return NA_PENDING;
        NaInputPack pack;
        r=na_native_audio_inputs(&pack);
        if (!r) {
            Sm8850Resources *common=sm8850_native_resources();NaBoardIo board;NaTasPowerOps ops;
            r=common ? na_native_tas_board(&s->identity_native,common,&board):NA_IO;
            if (!r) r=na_geni_board_init_identity(&s->identity_board,&board,&ops);
            if (!r) r=na_tas_identity_init(&s->identity,&ops);
            if (!r) s->phase=1;
        }
    } else if (!r && s->phase==1) {
        r=na_tas_identity_poll(&s->identity,now);
        if (r==NA_PENDING) return r;
        if (!r) {
            /* Identity completion proved the bus quiet and released its
             * GPIO/clock lease; drop those CPU aliases before playback maps. */
            r=na_native_unmap(&s->identity_native.geni,1);
            if (!r) r=na_native_unmap(&s->identity_native.tlmm,1);
            if (!r) r=na_native_speaker_config(&s->config,s->identity.revision,numer,denom);
            if (!r && (s->capture_frames || s->input_ready)) r=na_native_capture_config(&s->config);
            if (!r) s->config.input_ready=s->input_ready;
            if (!r) s->phase=2;
        }
    } else if (!r && s->phase==2) {
        r=na_native_playback_prepare(&s->playback,&s->config);
        if (r==NA_BUSY && !s->playback.attempted && !s->playback.inputs.attempted) return NA_PENDING;
        if (!r) s->phase=3;
    } else if (!r && s->phase==3) {
#ifdef NEZHA_ALS_NATIVE_OWNER
        (void)nezha_als_native_install(&s->playback.assembly.adsp,&s->playback.assembly.driver,1,100000);
        (void)nezha_sensors_native_install(&s->playback.assembly.adsp,&s->playback.assembly.driver,1);
        nezha_audio_set_sensor_poll(sensor_poll_unified,&s->playback);
#endif
        r=nezha_audio_worker_start(&s->playback.assembly.driver);
        if (!r) {s->phase=4;return NA_OK;}
    } else if (!r) r=NA_OWNERSHIP;
    if (r) {
        s->error=r<0 ? r:NA_IO;s->phase=5;
        (void)na_tas_identity_stop(&s->identity);
        /* Keep partial Assembly/PAS/DMA ownership for diagnosis. Never
         * restart a failed initialization or request automatic playback. */
        return s->error;
    }
    return NA_PENDING;
}
