/* SPDX-License-Identifier: MIT
 * Internal to the continuous capture worker. All borrowed state remains
 * in its boot-lifetime storage until both paths positively drain. */
static bool peer_ready(Capture &s,const NezhaCameraNativeCaptureRequest &r)
{
    if (!s.peer.memory || !s.capture.rdi_started || !s.cci_touched ||
        !s.master || s.warm.lease || !warm_permitted(warm_now_ms()) ||
        !r.standby_event(NzStandbyWanted)) return false;
    if (r.prefer_tele && r.tele_profile && s.parked_tele==r.tele_profile)
        s.peer.profile=r.tele_profile;
    else if (r.standby && s.prepared==r.standby)
        s.peer.profile=r.standby;
    else return false;
    return true;
}
static void peer_write_csid(void *ctx,uint32_t off,uint32_t value)
{
    auto &io=static_cast<Peer *>(ctx)->csid;
    io.write(io.context,off,value);
}
static void peer_write_vfe(void *ctx,uint32_t off,uint32_t value)
{
    auto &io=static_cast<Peer *>(ctx)->vfe;
    io.write(io.context,off,value);
}
static bool map_peer(RegisterWindow &w,uint32_t base,uint32_t bytes)
{
    if (!w.address) w={ml_io_map(base,bytes),bytes};
    return w.address && w.bytes==bytes;
}
static bool peer_cci(Capture &s)
{
    auto &p=s.peer;
    const auto &io=s.reg[Cci];
    if (p.cci_owned || !s.cci_touched || s.master!=1 || !cci_idle(io)) return false;
    p.mask=io.read(io.context,0xc04);
    if (p.mask==UINT32_MAX) return false;
    for (unsigned i=0;i<5;i++) {
        p.timing[i]=io.read(io.context,0x100+4*i);
        if (p.timing[i]==UINT32_MAX) return false;
    }
    p.cci_owned=true;
    const uint32_t mask=p.mask|0x18000ee6u|0x111u|(1u<<24)|(1u<<25);
    io.write(io.context,0xc04,mask);
    if (io.read(io.context,0xc04)!=mask) return false;
    return nezha_camera_cci_recover_master(&io,0,37500000,&s.tele.bus.cci)==NezhaCciOk;
}
static bool peer_restore_cci(Capture &s)
{
    auto &p=s.peer;
    if (!p.cci_owned) return true;
    const auto &io=s.reg[Cci];
    if (!cci_idle(io)) return false;
    for (unsigned i=0;i<5;i++) io.write(io.context,0x100+4*i,p.timing[i]);
    for (unsigned i=0;i<5;i++) if (io.read(io.context,0x100+4*i)!=p.timing[i]) return false;
    io.write(io.context,0xc04,p.mask);
    if (io.read(io.context,0xc04)!=p.mask) return false;
    p.cci_owned=false;
    return true;
}
static bool peer_restore_bus(Capture &s)
{
    auto &p=s.peer;
    if (!p.cgc_owned) return true;
    const uint32_t now=p.vfe.read(p.vfe.context,VfeBusCgc);
    if (now==UINT32_MAX) return false;
    const uint32_t value=(now&~VfeBusCgcNoGating)|(p.cgc&VfeBusCgcNoGating);
    p.vfe.write(p.vfe.context,VfeBusCgc,value);
    if (p.vfe.read(p.vfe.context,VfeBusCgc)!=value) return false;
    p.cgc_owned=false;
    return true;
}
static bool peer_start(Capture &s,const NezhaCameraNativeCaptureRequest &r,
    NezhaCameraNativeCaptureResult &result,uint32_t seq,uint64_t ticks)
{
    auto &p=s.peer;
    const auto *aux=p.profile;
    const auto *m=aux?nz_module(aux->lens):nullptr;
    if (!m || !p.memory || !r.paired_preview ||
        (m->lens!=NzUltra && m->lens!=NzTele) || !result.resources.paired) return false;
    const bool tele=m->lens==NzTele;
    auto &sensor=tele?s.tele:s.secondary;
    if (!s.capture.rear || !sensor.bound || sensor.module!=m || sensor.sensor.streaming ||
        p.irq || !r.consumer->continuing(r.consumer->context)) return false;
    auto &phy=s.phys[m->input.index];
    if (!map_peer(peer_csid,0x9263000,0x6000) || !map_peer(peer_vfe,0x9171000,0x20000) ||
        !map_peer(peer_rsc,0x9546000,0x1000) ||
        !map_peer(phy,0x9523000u+0x2000u*m->input.index,0x2000)) return false;
    p.csid={&peer_csid,read,write,wait};
    p.vfe={&peer_vfe,read,write,wait};
    p.rsc={&peer_rsc,read,write,wait};
    p.phy={{&phy,read,write,wait},wait_us};
    p.camss={&p,peer_write_csid,peer_write_vfe};
    p.io.camss=&p.camss;
    if (tele) {
        if (!peer_cci(s) || !nz_secondary_tele_idle(&sensor,aux->variant) ||
            !nz_rear_memory_relayout(p.memory,1,4080,true)) return false;
    } else if (!nz_secondary_warm_check(&sensor)) return false;
    if (!nz_sibling_start(&s.resources_io,&result.resources,&p.resources,&p.rsc,&p.phy,&s.bandwidth,
            tele?&aux->cphy:nullptr,tele?nullptr:&aux->dphy)) return false;
    uint32_t reset=0;
    if (!nezha_camera1080_prepare_csid(&p.csid,&reset) ||
        !nz_receiver_irq_open(1,&p.irq,&p.csid,&p.vfe,&p.setup)) return false;
    p.cgc=p.vfe.read(p.vfe.context,VfeBusCgc);
    if (p.cgc==UINT32_MAX) return false;
    p.cgc_owned=true;
    const uint32_t cgc=p.cgc|VfeBusCgcNoGating;
    p.vfe.write(p.vfe.context,VfeBusCgc,cgc);
    if (p.vfe.read(p.vfe.context,VfeBusCgc)!=cgc || !nz_rear_smmu_path(s.smmu,1,&p.io)) return false;
    NezhaCameraMainMode mode{};
    if (!nz_secondary_mode(&sensor,&mode,&p.io)) return false;
    NezhaCameraOvxControls controls{tele?2440u:2794u,tele?(unsigned)NzHpeFll:(unsigned)NzUltraFll,512};
    if (tele) {
        if (!nz_hpe_set(&sensor.bus,&controls,true) ||
            !nz_sem_start(&s.reg[Cci],&s.tele_af,aux,&sensor.bus.cci)) return false;
    } else if (!nz_dphy_expose(&sensor.bus.ops,m,&controls,true)) return false;
    if (!r.consumer->continuing(r.consumer->context)) return false;
    /* The pending peer is no longer a reusable standby sensor. */
    if (tele) s.parked_tele=nullptr;
    else s.prepared=nullptr;
    p.stop_required=true;
    if (!nezha_camera_main_capture_start(&p.io,&mode,nz_rear_memory_buffers(p.memory,1),
            nezha_camera_native_smmu_context(s.smmu),r.slot,r.bank,100,&p.capture)) return false;
    const NzRearInput inputs[]={{&s.capture_io,&s.capture,&s.reg[Csid],s.irq},
                                {&p.io,&p.capture,&p.csid,p.irq}};
    if (!nz_rear_bind(&p.session,p.memory,s.smmu,r.paired_preview,inputs,seq,ticks)) return false;
    p.bound=true;
    if (p.ready_until) {
        p.ready_until=0;
        (void)r.standby_event(NzStandbyReady);
    }
    if (!nz_pair_control_bind(&p.session,&p.ports,&s.reg[Cci],&sensor.bus)) return false;
    if (tele && !r.paired_preview->focus(1,p.session.paths.paths[1].token,0,
        0,NzSemLogicalMax,s.tele_af.position)) return false;
    printf("NEZHA CAMERA: paired receiver started lens=%u initial-main=%u\n",(unsigned)m->lens,seq);
    return true;
}
static bool peer_controls(Capture &s,const NezhaCameraNativeCaptureRequest &r)
{
    auto &p=s.peer;
    auto &session=p.session;
    const unsigned i=session.paths.live==session.paths.paths[0].token?0u:1u;
    const auto &path=session.paths.paths[i];
    auto *sink=r.controls;
    uint32_t seq=session.delivery.source[i].capture->completed_frames;
    if (!seq || !sink || session.handoff.route.requested) return true;
    uint16_t focus=0;
    if (sink->take_focus && sink->take_focus(sink->context,&focus)) {
        if (i==0 && s.af_ready) {
            NezhaCameraAk7316Result mv{};
            if (focus<s.af_min_dac || focus>s.af_max_dac ||
                nezha_camera_ak7316_set_position(&s.reg[Cci],focus,&mv)!=NezhaCciOk || !mv.position_read) {
                s.capture.sensor_transfer=mv.transfer;return false;
            }
            s.af_current_dac=mv.position_dac;
            if (!session.client->focus(i,path.token,seq,s.af_min_dac,s.af_max_dac,mv.position_dac)) return false;
        } else if (i && path.lens==NzTele && s.tele_af.ready) {
            if (!nz_sem_move(&s.reg[Cci],&s.tele_af,focus,&s.tele.bus.cci) ||
                !session.client->focus(i,path.token,seq,0,NzSemLogicalMax,s.tele_af.position)) return false;
        }
    }
    if (session.pending[i].check_after) return true;
    NezhaCameraOvxControls v{};
    if (!sink->take(sink->context,&v)) return true;
    if (!i) {
        NezhaCameraOvxControlPlan q{};
        if (!nezha_camera_ovx10500u_control_plan(&v,&q)) return false;
        v={q.exposure_lines,q.frame_lines,q.analog_gain_q8};
    }
    if (!nz_pair_apply(&p.ports,i,path.lens,&v) ||
        !session.client->applied(i,path.token,seq,&v)) return false;
    session.pending[i]={session.handoff.route.active,seq+2,0};
    return true;
}
static bool peer_service(Capture &s,const NezhaCameraNativeCaptureRequest &r)
{
    auto &p=s.peer;
    auto &pair=p.session;
    uint64_t updated[2]={warm_now_ms(),warm_now_ms()};
    uint32_t last[2]={s.capture.completed_frames,p.capture.completed_frames};
    uint64_t live=pair.paths.live;
    bool first=true;
    while (!__atomic_load_n(&s.stopped,__ATOMIC_ACQUIRE) && r.consumer->continuing(r.consumer->context)) {
        unsigned published=0;
        if (!nz_rear_poll(&pair,&published)) {
            if (!r.consumer->continuing(r.consumer->context)) return true;
            return false;
        }
        const uint64_t now=warm_now_ms();
        if (!warm_permitted(now)) return false;
        bool advanced=false;
        for (unsigned i=0;i<2;i++) {
            const unsigned seq=pair.delivery.source[i].capture->completed_frames;
            if (last[i]!=seq) {
                updated[i]=now;last[i]=seq;advanced=true;
            } else if (now-updated[i]>1000u) return false;
        }
        if (first && last[1]>=2 && !pair.pending[1].check_after) {
            NezhaCameraOvxControlReadback initial{};
            if (!nz_pair_read(&p.ports,1,p.profile->lens,&initial) ||
                !pair.client->readback(1,pair.paths.paths[1].token,last[1],&initial)) return false;
            first=false;
        }
        if (live!=pair.paths.live) {
            live=pair.paths.live;
            ++p.physical_switches;
            printf("NEZHA CAMERA: paired handoff lens=%u epoch=%llu main=%u peer=%u ticks=%llu\n",
                (unsigned)pair.handoff.route.lens,(unsigned long long)pair.handoff.route.active,
                last[0],last[1],(unsigned long long)pair.handoff.published_time);
        }
        if (advanced && !peer_controls(s,r)) return false;
        if (!advanced) {
            /* Bound the idle interval on each independent IRQ. */
            nezha_camera_native_irq_wait(s.irq,1);
            nezha_camera_native_irq_wait(p.irq,1);
        }
    }
    return true;
}
static bool peer_quiet(Capture &s)
{
    auto &p=s.peer;
    if (p.bound) {
        printf("NEZHA CAMERA: paired stop main=%u peer=%u switches=%u fault=%u/%u controls=%u\n",
            s.capture.completed_frames,p.capture.completed_frames,p.physical_switches,
            (unsigned)p.session.delivery.status[0],(unsigned)p.session.delivery.status[1],
            (unsigned)p.session.control_failure);
        if (!nz_rear_unbind(&p.session)) return false;
        p.bound=false;
    }
    if (p.ports.primary_result.transfer.needs_recovery || p.ports.observation.needs_recovery)
        s.capture.sensor_transfer.needs_recovery=true;
    if (p.cci_owned && s.tele.bus.cci.needs_recovery) {
        NezhaCameraCciObservation recovered{};
        if (nezha_camera_cci_recover_master(&s.reg[Cci],0,37500000,&recovered)!=NezhaCciOk) return false;
        s.tele.bus.cci={};
    }
    const bool armed=p.capture.rdi_started;
    if (p.stop_required && !nezha_camera_main_capture_request_stop(&p.io,&p.capture)) {
        auto &sensor=p.profile->lens==NzTele?s.tele:s.secondary;
        if (!nz_secondary_stop_failed_sensor(&sensor,&p.capture) ||
            !nezha_camera_main_capture_request_stop(&p.io,&p.capture)) return false;
    }
    if (p.irq && !nezha_camera_native_irq_stop(p.irq)) return false;
    uint32_t reset=0;
    if (armed && !nezha_camera1080_reset_stopped_paths(&p.csid,&reset)) return false;
    return true;
}
static bool peer_drop(Capture &s)
{
    auto &p=s.peer;
    if (!p.capture.rear) return true;
    auto *pool=nz_rear_memory_path(p.memory,1);
    if (!pool) return false;
    for (unsigned i=0;i<3;i++) if (p.capture.cpu_frames&(1u<<i)) {
        if (!nezha_camera_native_memory_drop(pool,i) ||
            !nezha_camera_main_capture_release_frame(&p.io,&p.capture,i,false)) return false;
    }
    return nezha_camera_main_capture_finish_stop(&p.io,nezha_camera_native_smmu_context(s.smmu),
        100,&p.capture,true);
}
