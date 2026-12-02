// SPDX-License-Identifier: BSD-2-Clause-Patent
// Unsent host wire fixtures; synthetic node/SUID/times are not board evidence.
#define NEZHA_ALS_HOST_MODEL 1
#include "../package/als/NezhaAlsFrontend.cpp"
#include "NezhaAlsQrtrBackend.h"
#include "als-integration-fixtures.h"
#include <condition_variable>
#include <cstring>
#include <thread>

kmod_info_t g_kernel_kmod_info{"kernel"};
extern "C" void nezha_als_static_init(void) { hostStaticInitializers++; }
static thread_local bool queueHeld;
static void put32(uint8_t *p, uint32_t n) { for (unsigned i = 0; i < 4; ++i) p[i] = n >> (8*i); }
static uint32_t word(const uint8_t *p) { uint32_t n = 0; for (unsigned i = 0; i < 4; ++i) n |= uint32_t(p[i]) << (8*i); return n; }
static uint32_t bits(float value) { uint32_t n; std::memcpy(&n, &value, sizeof n); return n; }
struct Owner {
    QcomQrtr router{};
    nezha_als_qrtr_backend backend{};
    nezha_als_ssc_client client{};
    IOService provider;
    std::mutex queueLock;
    std::vector<std::vector<uint8_t>> tx;
    std::atomic<unsigned> wakes{0};
    std::atomic<bool> online{true};
    uint64_t now = 100, receipt = 4000;
    int room = 0, refusal = 0;
    unsigned roomCalls = 0, locatorCalls = 0;
    bool simulateFlow = false;
    unsigned remotePending = 0, remoteResumes = 0;
    std::function<void()> clockHook;
    static void lock(void *v) { assert(!queueHeld); static_cast<Owner *>(v)->queueLock.lock(); queueHeld = true; }
    static void unlock(void *v) { assert(queueHeld); queueHeld = false; static_cast<Owner *>(v)->queueLock.unlock(); }
    static void wake(void *v) { assert(!queueHeld); static_cast<Owner *>(v)->wakes++; }
    static bool is_online(void *v) { assert(!queueHeld); return static_cast<Owner *>(v)->online.load(); }
    static uint64_t clock(void *v) { auto self = static_cast<Owner *>(v); assert(!queueHeld); if (self->clockHook) self->clockHook(); return self->now; }
    static uint64_t ticks(void *v) { assert(!queueHeld); return static_cast<Owner *>(v)->receipt; }
    static int tx_room(void *v, uint32_t bytes) {
        auto self = static_cast<Owner *>(v); assert(!queueHeld && bytes <= 112);
        self->roomCalls++; return self->room;
    }
    static int send(void *v, const uint8_t *p, uint32_t n) {
        auto self = static_cast<Owner *>(v); assert(!queueHeld);
        if (self->refusal) return self->refusal;
        self->tx.emplace_back(p, p+n); return 0;
    }
    static void locator(void *v, QcomQrtr *, uint32_t port, uint32_t, uint32_t,
                         const uint8_t *, uint32_t) {
        auto self = static_cast<Owner *>(v); assert(port == 1); self->locatorCalls++;
    }
    void input(uint32_t type, uint32_t node, uint32_t from, uint32_t to,
                const uint8_t *payload, size_t bytes, uint32_t confirm=0) {
        std::vector<uint8_t> packet(QCOM_QRTR_HEADER + ((bytes+3)&~size_t(3)), 0);
        put32(packet.data(), 1); put32(packet.data()+4, type);
        put32(packet.data()+8, node); put32(packet.data()+12, from);
        put32(packet.data()+16, confirm);
        put32(packet.data()+20, bytes); put32(packet.data()+24, 1); put32(packet.data()+28, to);
        std::memcpy(packet.data()+32, payload, bytes);
        assert(qcom_qrtr_receive(&router, packet.data(), packet.size()) == 0);
        if (simulateFlow && confirm) {
            // The remote uses the Linux QRTR destination key, low watermark5
            // and high watermark10. Only the reply to its original sending
            // endpoint, naming this receiver, releases the stream's credit.
            const auto &reply = tx.back();
            assert(reply.size() == 52 && word(reply.data()+4) == QCOM_QRTR_RESUME_TX);
            assert(word(reply.data()+8) == 1 && word(reply.data()+12) == to);
            assert(word(reply.data()+24) == node && word(reply.data()+28) == from);
            assert(word(reply.data()+16) == 0 && word(reply.data()+20) == 20);
            assert(word(reply.data()+32) == QCOM_QRTR_RESUME_TX);
            assert(word(reply.data()+36) == 1 && word(reply.data()+40) == to);
            assert(word(reply.data()+44) == 0 && word(reply.data()+48) == 0);
            remotePending = 0; remoteResumes++;
        }
        // Destroy the borrowed buffer immediately. Only decoded fields may survive.
        std::fill(packet.begin(), packet.end(), 0xdd);
    }
    void control(uint32_t type, uint32_t service=0, uint32_t instance=0,
                  uint32_t node=9, uint32_t port=42) {
        uint8_t p[20]{}; put32(p,type); put32(p+4,service); put32(p+8,instance);
        put32(p+12,node); put32(p+16,port);
        input(type,9,QCOM_QRTR_PORT_CTRL,QCOM_QRTR_PORT_CTRL,p,sizeof p);
    }
    void receive(const uint8_t *p, size_t n, uint32_t node=9, uint32_t from=42) {
        input(QCOM_QRTR_DATA,node,from,7,p,n); now++; receipt++;
    }
    void prepare() {
        qcom_qrtr_init(&router,1,send,this);
        assert(qcom_qrtr_add_service(&router,64,0x101,1,locator,this) == 0);
        const nezha_als_qrtr_ops ops{this,lock,unlock,wake,is_online,clock,ticks,tx_room,
                                    kIOReturnNotReady,kIOReturnNoMemory};
        assert(nezha_als_qrtr_prepare(&backend,&provider,&router,7,&ops,1,100000) == 0);
        assert(router.local_count == 2 && router.local[0].advertised && !router.local[1].advertised);
        assert(backend.router == &router && hostRegistrations == 0);
        assert(nezha_als_qrtr_prepare(&backend,&provider,&router,7,&ops,1,100000) == NezhaAlsClientArgument);
        control(QCOM_QRTR_HELLO);
        control(QCOM_QRTR_NEW_SERVER,400,0x101);
        assert(nezha_als_qrtr_select(&backend,&client,{9,42,0x101},1) == 0);
    }
    int poll() { return nezha_als_qrtr_poll(&backend); }
    void establish() {
        assert(poll() == 0); uint8_t p[256];
        auto n = als_integration_lookup(p,true); receive(p,n);
        n = als_integration_ack(p,1); receive(p,n); assert(poll() == 0);
        assert(client.phase == NezhaAlsEnable);
        n = als_integration_light(p,20,bits(59.95f),3); receive(p,n);
        assert(poll() == 0 && hostRegistrations == 0);
        n = als_integration_ack(p,2); receive(p,n); assert(poll() == 0);
        hostTimer->fire(); assert(hostRegistrations == 1 && hostDispatches.size() == 1);
        assert(hostDispatches[0].lux == 60 && hostDispatches[0].timestamp != client.last_ssc_ticks);
    }
};
static IOReturn request(uint32_t interval) {
    auto d = new OSDictionary; auto n = new OSNumber(interval);
    d->setObject(kIOHIDReportIntervalKey,n); n->release();
    auto result = frontend->setProperties(d); d->release(); return result;
}
static IOReturn mode(bool continuous) {
    auto d = new OSDictionary; auto n = new OSNumber(continuous?1:0);
    d->setObject("IOHIDALSContinuousMode",n);n->release();
    auto result=frontend->setProperties(d);d->release();return result;
}
static void copied(uint32_t lux, uint64_t ticks) {
    auto e = frontend->copyEvent(12,nullptr,0); assert(e && e->level == lux && e->timestamp == ticks); e->release();
}
static void no_copy() { assert(!frontend->copyEvent(12,nullptr,0)); }
int main(int argc, char **argv) {
    assert(argc == 2); const std::string scenario = argv[1];
    hostGateEntryHook = [] { assert(!queueHeld); };
    Owner owner; owner.prepare(); nezha_als_ssc_client fresh{};
    if (scenario == "routing") {
        unsigned announcements = 0;
        for (auto &p : owner.tx) if (word(p.data()+4) == QCOM_QRTR_NEW_SERVER) {
            announcements++; assert(word(p.data()+36) == 64 && word(p.data()+48) == 1);
        }
        assert(announcements == 1);
        owner.control(QCOM_QRTR_HELLO);
        assert(word(owner.tx.back().data()+36) == 64);
        uint8_t dummy[7]{}; owner.input(QCOM_QRTR_DATA,9,42,1,dummy,sizeof dummy);
        assert(owner.locatorCalls == 1);
        owner.establish();
        uint8_t p[256]; auto n = als_integration_light(p,30,bits(100.f),3);
        auto sequence = owner.client.sequence;
        owner.receive(p,n,10,42); owner.receive(p,n,9,43); assert(owner.client.sequence == sequence);
        n = als_integration_no_error(p); owner.receive(p,n); assert(owner.poll() == 0 && !owner.backend.error);
        copied(60,4002);
    } else if (scenario == "receive_flow") {
        owner.establish(); owner.simulateFlow = true;
        for (uint64_t i=0;i<30;i++) {
            assert(owner.remotePending < 10);
            owner.remotePending++;
            uint8_t p[256];auto n=als_integration_light(p,30+i,bits(i%2 ? 400.f : 0.f),3);
            owner.now += 100000; owner.receipt++;
            owner.input(QCOM_QRTR_DATA,9,42,7,p,n,owner.remotePending == 5);
            assert(owner.poll() == 0);hostTimer->fire();
        }
        assert(owner.remoteResumes == 6 && owner.router.resumes_sent == 6 && owner.remotePending == 0);
        assert(owner.client.delivered == 31 && hostDispatches.size() == 31);
        assert(owner.router.tx_refused == 0 && !owner.backend.error);
    } else if (scenario == "receive_flow_refusal") {
        owner.establish();owner.refusal=1;
        uint8_t p[256];auto n=als_integration_light(p,30,bits(100.f),3);
        owner.input(QCOM_QRTR_DATA,9,42,7,p,n,1);
        assert(owner.router.tx_refused == 1 && owner.router.resumes_sent == 0);
    } else if (scenario == "rejected_wire") {
        owner.establish(); uint8_t p[256];
        auto n = als_integration_light(p,30,bits(100.f),3);
        // One broken QMI length after a valid sensor/ACK: retain the rejected
        // real-layout frame while preserving the existing terminal behavior.
        p[5]--; owner.receive(p,n);
        assert(owner.backend.error == NezhaAlsClientWire);
        assert(owner.client.phase == NezhaAlsFailed && !owner.backend.accepting);
        assert(owner.client.delivered == 1); no_copy();
        auto sent = owner.tx.size(); owner.receive(p,n);
        assert(owner.tx.size() == sent && owner.poll() == NezhaAlsClientWire);
    } else if (scenario == "backpressure") {
        owner.room = NezhaAlsClientAgain; auto sent = owner.tx.size();
        assert(owner.poll() == NezhaAlsClientAgain && owner.tx.size() == sent);
        auto bytes = owner.client.tx_bytes; std::vector<uint8_t> saved(owner.client.tx,owner.client.tx+bytes);
        assert(owner.poll() == NezhaAlsClientAgain && owner.tx.size() == sent);
        assert(owner.router.tx_refused == 0 && owner.client.tx_state == NezhaAlsTxQueued);
        owner.room = 0; assert(owner.poll() == 0 && owner.tx.size() == sent+1);
        assert(std::equal(saved.begin(),saved.end(),owner.tx.back().begin()+32));
        assert(owner.client.tx_state == NezhaAlsTxAwaiting && owner.roomCalls == 3);
    } else if (scenario == "send_refusal") {
        owner.refusal = -1; assert(owner.poll() == NezhaAlsClientTransport);
        assert(owner.backend.error && owner.client.phase == NezhaAlsFailed && !owner.backend.accepting);
        auto refused = owner.router.tx_refused; assert(owner.poll() < 0 && owner.router.tx_refused == refused);
        assert(request(200000) == kIOReturnNotReady); no_copy();
    } else if (scenario == "continuous_queue") {
        owner.establish();assert(request(400000)==0);assert(mode(true)==0);
        assert(owner.backend.count==2 && !owner.client.continuous);
        assert(owner.poll()==0 && owner.client.continuous && owner.client.phase==NezhaAlsDisable);
        assert(owner.backend.accepted_continuous && owner.backend.worker_continuous);
        no_copy();assert(mode(false)==0 && !owner.backend.accepted_continuous);
        assert(owner.poll()==0 && !owner.client.continuous);
        assert(mode(true)==0);assert(request(49999)==kIOReturnNotReady); // Current board's20Hz boundary rejects unsupported cadence.
        assert(owner.backend.accepted_interval_us==400000);
    } else if (scenario == "interval_queue") {
        owner.establish();
        for (unsigned i=0;i<NEZHA_ALS_INTERVAL_SLOTS;i++) assert(request(100001+i) == 0);
        assert(owner.backend.count == NEZHA_ALS_INTERVAL_SLOTS && owner.client.interval_us == 100000);
        auto wakes = owner.wakes.load(); assert(request(0) == kIOReturnNoMemory);
        assert(owner.wakes == wakes); copied(60,4002);
        assert(owner.poll() == 0 && owner.client.interval_us == 100008 && owner.backend.count == 0);
        assert(request(0) == 0); no_copy();
        uint8_t p[256]; auto n = als_integration_light(p,30,bits(200.f),3);
        auto sequence = owner.client.sequence; owner.receive(p,n);
        assert(owner.client.interval_us == 0 && owner.client.sequence == sequence && !owner.client.pending);
        assert(owner.poll() == 0 && owner.client.phase == NezhaAlsDisable);
        n = als_integration_ack(p,3); owner.receive(p,n); assert(owner.poll() == 0);
        assert(request(200000) == 0); assert(owner.poll() == 0 && owner.client.phase == NezhaAlsEnable);
        n = als_integration_ack(p,4); owner.receive(p,n); owner.now=400000; assert(owner.poll() == 0); no_copy();
        n = als_integration_light(p,40,bits(5.85f),3); auto receipt = owner.receipt; owner.receive(p,n);
        assert(owner.poll() == 0); hostTimer->fire(); copied(6,receipt); assert(!owner.backend.error);
    } else if (scenario == "interval_race") {
        owner.establish(); uint8_t p[256]; auto n = als_integration_light(p,30,bits(200.f),3);
        auto receipt = owner.receipt; owner.receive(p,n); owner.now=200000;
        std::mutex mutex; std::condition_variable cv; bool entered=false, proceed=false;
        std::atomic<bool> hid_at_gate{false}, hid_returned{false};
        owner.clockHook = [&] {
            std::unique_lock<std::mutex> held(mutex); entered=true; cv.notify_all();
            cv.wait(held,[&] {return proceed;});
        };
        std::thread worker([&] {assert(owner.poll() == 0);});
        {std::unique_lock<std::mutex> held(mutex); cv.wait(held,[&] {return entered;});}
        std::thread::id hid_id;
        hostGateEntryHook = [&] {assert(!queueHeld); if (std::this_thread::get_id() == hid_id) {hid_at_gate=true; cv.notify_all();}};
        std::thread hid([&] {hid_id=std::this_thread::get_id(); assert(request(0) == 0); hid_returned=true;});
        {std::unique_lock<std::mutex> held(mutex); cv.wait(held,[&] {return hid_at_gate.load();});
         assert(!hid_returned.load()); proceed=true; cv.notify_all();}
        worker.join(); hid.join(); owner.clockHook={}; hostGateEntryHook=[] {assert(!queueHeld);};
        assert(!owner.client.error && owner.client.latest.timestamp == receipt && owner.backend.count == 1);
        no_copy(); assert(owner.poll() == 0 && owner.client.phase == NezhaAlsDisable);
        assert(!owner.backend.error && !owner.client.pending); hostTimer->fire();
        assert(hostDispatches.size() == 1); // Accepted stop cancels the queued event.
    } else if (scenario == "endpoint_loss" || scenario == "endpoint_alias" ||
                scenario == "endpoint_ambiguous" || scenario == "channel_loss" || scenario == "bye") {
        owner.establish();
        if (scenario == "endpoint_loss") owner.control(QCOM_QRTR_DEL_SERVER,400,0x101);
        if (scenario == "endpoint_alias") owner.control(QCOM_QRTR_NEW_SERVER,401,0x101);
        if (scenario == "endpoint_ambiguous") owner.control(QCOM_QRTR_NEW_SERVER,400,0x101,9,43);
        if (scenario == "channel_loss") owner.online=false;
        if (scenario == "bye") owner.control(QCOM_QRTR_BYE);
        assert(owner.poll() == NezhaAlsClientIdentity && owner.client.phase == NezhaAlsFailed);
        assert(!owner.backend.accepting); no_copy();
    } else if (scenario == "selection_epoch") {
        owner.control(QCOM_QRTR_NEW_SERVER,400,0x201,9,99); // Other actual instance cannot replace selected instance.
        owner.establish(); assert(owner.poll() == 0);
        auto retained=owner.client;
        nezha_als_qrtr_lost(&owner.backend,NezhaAlsClientTransport); no_copy();
        assert(nezha_als_qrtr_select(&owner.backend,&fresh,{9,42,0x101},1) == NezhaAlsClientArgument);
        assert(nezha_als_qrtr_select(&owner.backend,&owner.client,{9,42,0x101},2) == NezhaAlsClientArgument);
        assert(nezha_als_qrtr_select(&owner.backend,&fresh,{9,43,0x101},2) == NezhaAlsClientIdentity);
        assert(nezha_als_qrtr_select(&owner.backend,&fresh,{9,42,0x101},2) == 0);
        assert(owner.backend.client == &fresh && fresh.epoch == 2 && fresh.sequence == 0);
        assert(owner.client.epoch == retained.epoch && owner.client.sequence == retained.sequence && owner.client.phase == NezhaAlsFailed);
        assert(owner.poll() == 0); uint8_t p[256]; auto n=als_integration_lookup(p,true); owner.receive(p,n);
        n=als_integration_ack(p,1); owner.receive(p,n); assert(owner.poll()==0);
        n=als_integration_ack(p,2); owner.receive(p,n); owner.now=400000; assert(owner.poll()==0); no_copy();
        n=als_integration_light(p,1,bits(8.5f),3); auto receipt=owner.receipt; owner.receive(p,n);
        assert(owner.poll()==0); hostTimer->fire(); copied(9,receipt); assert(hostRegistrations==1);
    } else if (scenario == "accepted_stop_loss") {
        owner.establish(); assert(request(0)==0 && owner.backend.count==1); no_copy();
        assert(owner.client.interval_us==100000); // HID acceptance preceded worker drain.
        nezha_als_qrtr_lost(&owner.backend,NezhaAlsClientTransport);
        assert(owner.backend.count==0 && owner.backend.worker_interval_us==0);
        assert(nezha_als_qrtr_select(&owner.backend,&fresh,{9,42,0x101},2)==0);
        assert(owner.poll()==0 && fresh.interval_us==0);
        uint8_t p[256]; auto n=als_integration_lookup(p,true); owner.receive(p,n);
        n=als_integration_ack(p,1); owner.receive(p,n); assert(owner.poll()==0);
        assert(fresh.phase==NezhaAlsDisabled && !fresh.sensor_enabled); no_copy();
        assert(request(200000)==0 && owner.poll()==0 && fresh.phase==NezhaAlsEnable);
        n=als_integration_ack(p,2); owner.receive(p,n); owner.now=400000;
        assert(owner.poll()==0); no_copy();
        n=als_integration_light(p,1,bits(8.5f),3); auto receipt=owner.receipt; owner.receive(p,n);
        assert(owner.poll()==0); hostTimer->fire(); copied(9,receipt);
        assert(!owner.backend.error && owner.client.phase==NezhaAlsFailed && fresh.sequence==1);
    } else if (scenario == "frontend_rejection") {
        owner.establish(); nezha_als_frontend_stop();
        assert(owner.poll() == NezhaAlsClientFrontend && owner.client.phase == NezhaAlsFailed);
        assert(!owner.backend.accepting); no_copy();
    } else if (scenario == "final_stop") {
        owner.establish(); nezha_als_qrtr_stop(&owner.backend); no_copy();
        assert(owner.backend.stopped && owner.client.phase == NezhaAlsFailed && request(1)==kIOReturnNotReady);
        assert(owner.router.local_count == 2 && owner.router.hello_received && owner.router.remote_count == 1);
        auto stops=hostStops; nezha_als_qrtr_stop(&owner.backend); assert(hostStops==stops);
        int result=123; auto never=[](void *) {assert(false);return 0;};
        assert(!nezha_als_frontend_worker(never,nullptr,&result) && result==123);
    } else {assert(false);}
    nezha_als_qrtr_stop(&owner.backend);
    std::printf("passed %s\n",scenario.c_str());
}
