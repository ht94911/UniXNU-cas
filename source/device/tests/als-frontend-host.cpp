// SPDX-License-Identifier: BSD-2-Clause-Patent
#define NEZHA_ALS_HOST_MODEL 1
#include "../package/als/NezhaAlsFrontend.cpp"
#include <thread>
#include <cstring>
#include <chrono>

kmod_info_t g_kernel_kmod_info{"kernel"};
extern "C" void nezha_als_static_init(void) { hostStaticInitializers++; }
struct Backend { IOReturn result = 0; unsigned calls = 0; uint32_t requested = 0; bool continuous = false; };
static IOReturn interval(void *context, uint32_t value, bool continuous) {
    auto b = static_cast<Backend *>(context); b->calls++; b->requested = value; b->continuous = continuous; return b->result;
}
static IOService provider;
static Backend backend;
static void prepare(bool callback = true) {
    nezha_als_backend_ops ops{&backend, callback ? &interval : nullptr, 100000};
    assert(nezha_als_frontend_prepare(&provider, &ops, 1));
    assert(hostRegistrations == 0);
    assert(nezha_als_base_bytes == 200 && nezha_als_conforms == 1);
}
static nezha_als_sample sample(uint64_t seq, uint32_t lux, uint64_t epoch = 1, bool valid = true) {
    return {epoch, seq, 1000 + seq, lux, valid};
}
static bool submit(uint64_t seq, uint32_t lux, uint64_t epoch = 1, bool valid = true) {
    auto s = sample(seq, lux, epoch, valid); return nezha_als_frontend_sample(&s);
}
static IOHIDEvent *copy() { return frontend->copyEvent(12, nullptr, 0); }
static IOReturn request(uint64_t value) {
    auto d = new OSDictionary; auto n = new OSNumber(value); d->setObject(kIOHIDReportIntervalKey, n);
    n->release(); auto result = frontend->setProperties(d); d->release(); return result;
}
static IOReturn mode(uint64_t value, bool withInterval = false, uint32_t intervalUs = 0) {
    auto d = new OSDictionary; auto n = new OSNumber(value);
    d->setObject("IOHIDALSContinuousMode", n); n->release();
    if (withInterval) {n = new OSNumber(intervalUs); d->setObject(kIOHIDReportIntervalKey, n); n->release();}
    auto result = frontend->setProperties(d); d->release(); return result;
}
static nezha_als_status status() { nezha_als_status s{}; assert(nezha_als_frontend_status(&s)); return s; }
static void publish(uint64_t seq = 1, uint32_t lux = 69) {
    assert(nezha_als_frontend_ready(1, true)); assert(submit(seq, lux)); hostTimer->fire();
    assert(hostRegistrations == 1 && hostDispatches.back().lux == lux);
}
int main(int argc, char **argv) {
    assert(argc == 2); const char *scenario = argv[1];
    if (!strcmp(scenario, "gating")) {
        assert(!nezha_als_frontend_sample(nullptr)); prepare(); assert(!copy());
        assert(!submit(1, 69)); assert(nezha_als_frontend_ready(1, true)); assert(!copy());
        assert(submit(1, 0)); assert(hostRegistrations == 0 && !copy()); hostTimer->fire();
        assert(hostRegistrations == 1 && hostDispatches.size() == 1 && hostDispatches[0].lux == 0);
        assert(hostRegisteredUsagePage == 0xff00 && hostRegisteredUsage == 4);
        assert(frontend->getProperty(kIOHIDBuiltInKey) == kOSBooleanTrue);
        auto e = copy(); assert(e && e->level == 0 && e->timestamp == 1001); e->release();
        assert(frontend->copyEvent(13, nullptr, 0) == nullptr);
    } else if (!strcmp(scenario, "coalescing")) {
        prepare(); assert(nezha_als_frontend_ready(1, true));
        assert(submit(1, 10)); assert(submit(2, 100)); assert(submit(3, 66110)); hostTimer->fire();
        assert(hostDispatches.size() == 1 && hostDispatches[0].lux == 66110);
        hostTimer->fire(); assert(hostDispatches.size() == 1);
        auto e = copy(); assert(e && e->timestamp == 1003 && e->level == 66110); e->release();
    } else if (!strcmp(scenario, "invalid")) {
        prepare(); publish(); assert(!submit(2, 66111)); assert(!copy());
        assert(!submit(3, 7, 1, false)); assert(!copy()); hostTimer->fire(); assert(hostDispatches.size() == 1);
        assert(submit(4, 8)); hostTimer->fire(); assert(hostRegistrations == 1);
        auto e = copy(); assert(e && e->level == 8); e->release();
    } else if (!strcmp(scenario, "stale")) {
        prepare(); publish(5, 5); assert(!submit(4, 6)); assert(!submit(5, 6));
        assert(!submit(6, 7, 2)); auto bad = sample(6, 9); bad.timestamp = 0;
        assert(!nezha_als_frontend_sample(&bad)); bad.timestamp = 1004; assert(!nezha_als_frontend_sample(&bad));
        auto e = copy(); assert(e && e->level == 5); e->release(); assert(hostDispatches.size() == 1);
    } else if (!strcmp(scenario, "loss_epoch")) {
        prepare(); publish(); assert(nezha_als_frontend_ready(1, false)); assert(!copy());
        assert(!submit(2, 20)); assert(nezha_als_frontend_ready(1, true)); assert(!copy());
        assert(submit(2, 20)); hostTimer->fire(); assert(nezha_als_frontend_begin(2)); assert(!copy());
        assert(!nezha_als_frontend_ready(1, true)); assert(!submit(3, 99));
        assert(nezha_als_frontend_ready(2, true)); assert(!copy()); assert(submit(1, 30, 2));
        hostTimer->fire(); assert(hostRegistrations == 1 && hostDispatches.back().lux == 30);
    } else if (!strcmp(scenario, "interval_resume")) {
        prepare(); publish(); assert(request(0) == 0); assert(!copy() && status().sampling_paused);
        assert(!submit(2, 42)); assert(nezha_als_frontend_ready(1, false));
        assert(request(250000) == 0); assert(backend.requested == 250000 && !status().sampling_paused);
        assert(!copy() && !submit(2, 42)); assert(nezha_als_frontend_ready(1, true));
        assert(!copy()); assert(submit(2, 42)); hostTimer->fire(); auto e = copy(); assert(e && e->level == 42); e->release();
    } else if (!strcmp(scenario, "interval_failure")) {
        prepare(); publish(); backend.result = kIOReturnNotReady;
        assert(request(500000) == kIOReturnNotReady); assert(status().interval_us == 100000);
        auto e = copy(); assert(e); e->release();
        backend.result = 0; hostIntervalPropertyFailure = true;
        assert(request(0) == kIOReturnNoMemory); auto s = status();
        assert(s.interval_us == 0 && s.sampling_paused && !s.latest.valid && !copy());
        auto oldProperty = OSDynamicCast(OSNumber, frontend->getProperty(kIOHIDReportIntervalKey));
        assert(oldProperty && oldProperty->unsigned32BitValue() == 100000);
        assert(request(200000) == kIOReturnNoMemory); assert(status().interval_us == 200000 && !copy());
        assert(oldProperty == frontend->getProperty(kIOHIDReportIntervalKey));
        hostIntervalPropertyFailure = false; assert(submit(2, 50)); hostTimer->fire();
        e = copy(); assert(e && e->level == 50); e->release();
    } else if (!strcmp(scenario, "interval_control")) {
        prepare(); backend.result = kIOReturnNotReady;
        assert(request(100000) == kIOReturnNotReady && backend.calls == 1 && hostRegistrations == 0);
        backend.result = 0; assert(request(300000) == 0); assert(!copy() && hostRegistrations == 0);
        unsigned calls = backend.calls; assert(request(UINT64_C(1) << 32) == kIOReturnBadArgument && calls == backend.calls);
        auto d = new OSDictionary; d->setObject(kIOHIDReportIntervalKey, kOSBooleanTrue);
        assert(frontend->setProperties(d) == kIOReturnBadArgument); d->release();
    } else if (!strcmp(scenario, "no_control")) {
        prepare(false); publish(); assert(request(100000) == kIOReturnUnsupported);
        assert(status().interval_us == 100000);
    } else if (!strcmp(scenario, "continuous_control")) {
        prepare(); publish();
        assert(mode(1)==0 && backend.continuous && status().continuous && backend.requested==100000);
        assert(request(400000)==0 && backend.continuous && status().continuous);
        assert(mode(0)==0 && !backend.continuous && !status().continuous && backend.requested==400000);
        assert(mode(1, true, 200000)==0 && backend.continuous && backend.requested==200000);
        unsigned calls=backend.calls; assert(mode(2)==kIOReturnBadArgument && backend.calls==calls);
        backend.result=kIOReturnNotReady; assert(mode(0)==kIOReturnNotReady && status().continuous);
        backend.result=0; assert(request(0)==0 && status().continuous && status().sampling_paused && !copy());
        assert(mode(0)==0 && !status().continuous && status().sampling_paused);
        assert(request(200000)==0 && !status().continuous && !copy());
        assert(submit(2,50)); hostTimer->fire();
        assert(mode(1)==0 && status().continuous); nezha_als_run_status run{};nezha_als_diagnostic_status(&run);assert(run.state_flags&64);
        nezha_als_frontend_stop(); assert(mode(0)==kIOReturnNotReady);
    } else if (!strcmp(scenario, "allocation")) {
        prepare(); assert(nezha_als_frontend_ready(1, true)); hostEventFailure = true;
        assert(submit(1, 50)); hostTimer->fire(); assert(hostRegistrations == 0 && hostDispatches.empty());
        assert(!copy()); hostEventFailure = false; hostTimer->fire(); assert(hostRegistrations == 0);
        assert(submit(2, 51)); hostTimer->fire(); assert(hostRegistrations == 1);
    } else if (!strcmp(scenario, "copy_invalidation")) {
        prepare(); publish(); hostConstructorHook = [] { assert(nezha_als_frontend_ready(1, false)); };
        assert(!copy()); hostConstructorHook = {}; assert(!copy());
    } else if (!strcmp(scenario, "stop")) {
        prepare(); publish(); assert(submit(2, 22)); nezha_als_frontend_stop();
        assert(!copy() && !submit(3, 23) && !nezha_als_frontend_ready(1, true));
        assert(request(10000) == kIOReturnNotReady); assert(!nezha_als_frontend_begin(2));
        hostTimer->fire(); assert(hostDispatches.size() == 1); nezha_als_frontend_stop(); assert(hostStops == 1);
    } else if (!strcmp(scenario, "prepare_abi")) {
        hostBaseSize = 201; nezha_als_backend_ops ops{&backend, interval, 100000};
        assert(!nezha_als_frontend_prepare(&provider, &ops, 1)); assert(hostStaticInitializers == 0);
        hostBaseSize = 200; prepare(); assert(hostStaticInitializers == 1);
        assert(!nezha_als_frontend_prepare(&provider, &ops, 2)); assert(hostStaticInitializers == 1);
    } else if (!strcmp(scenario, "prepare_failure")) {
        hostStartFailure = true; nezha_als_backend_ops ops{&backend, interval, 100000};
        assert(!nezha_als_frontend_prepare(&provider, &ops, 1)); assert(hostDetached == 1 && hostRegistrations == 0);
        assert(!nezha_als_frontend_prepare(&provider, &ops, 1)); assert(hostStaticInitializers == 1);
    } else if (!strcmp(scenario, "diagnostic_blocked_callback")) {
        prepare(); assert(nezha_als_frontend_ready(1, true)); assert(submit(1, 26));
        std::atomic<bool> entered{false}, release{false}, workerDone{false};
        hostDispatchHook = [&] {
            entered = true;
            while (!release.load()) std::this_thread::yield();
        };
        std::thread timer([] { hostTimer->fire(); });
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!entered.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
        assert(entered.load());
        std::thread worker([&] {
            int result = -1;
            assert(nezha_als_frontend_worker([](void *) { return 17; }, nullptr, &result));
            assert(result == 17); workerDone = true;
        });
        nezha_als_run_status run{};
        do { nezha_als_diagnostic_status(&run); std::this_thread::yield(); }
        while (run.gate_calls == run.gate_returns && std::chrono::steady_clock::now() < deadline);
        assert(run.gate_calls == run.gate_returns + 1 && run.gate_point == 1);
        assert(run.delivery_point == 5 && run.delivery_sequence == 1 && run.deliveries == 0);
        assert(run.sample_sequence == 1 && run.sample_lux == 26 && !workerDone.load());
        auto event = copy(); assert(event && event->level == 26); event->release();
        nezha_als_diagnostic_status(&run); assert(run.copy_calls == run.copy_returns && run.copy_calls == 1);
        release = true; timer.join(); worker.join(); hostDispatchHook = {};
        nezha_als_diagnostic_status(&run);
        assert(run.gate_calls == run.gate_returns && run.delivery_point == 8 && run.deliveries == 1);
        assert(request(0) == 0); nezha_als_diagnostic_status(&run);
        assert(run.interval_calls == run.interval_returns && run.interval_accepted == 0 && (run.state_flags & 4));
    } else if (!strcmp(scenario, "concurrency")) {
        prepare(); publish(1, 1); std::atomic<bool> done{false};
        std::thread producer([&] { for (uint64_t i = 2; i != 502; i++) assert(submit(i, i % 1000)); done = true; });
        std::thread timer([&] { while (!done.load()) hostTimer->fire(); hostTimer->fire(); });
        for (unsigned i = 0; i < 1000; i++) { auto e = copy(); if (e) { assert(e->level == (e->timestamp - 1000) % 1000); e->release(); } }
        producer.join(); timer.join(); hostTimer->fire();
        auto e = copy(); assert(e && e->level == 501 && e->timestamp == 1501); e->release();
        assert(hostRegistrations == 1 && status().dispatched > 0);
    } else { assert(false); }
    std::printf("passed %s\n", scenario);
}
