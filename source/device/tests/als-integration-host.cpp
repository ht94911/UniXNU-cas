// SPDX-License-Identifier: BSD-2-Clause-Patent
#define NEZHA_ALS_HOST_MODEL 1
#include "../package/als/NezhaAlsFrontend.cpp"
#include "NezhaAlsSscClient.h"
#include "als-integration-fixtures.h"
#include <deque>
#include <cstring>

kmod_info_t g_kernel_kmod_info{"kernel"};
extern "C" void nezha_als_static_init(void) { hostStaticInitializers++; }
struct Owner {
    nezha_als_ssc_client *client;
    std::deque<uint32_t> commands;
    std::vector<std::vector<uint8_t>> sent;
    unsigned ready_callbacks = 0, sample_callbacks = 0;
    static int send(void *ctx, const nezha_als_endpoint *endpoint, uint32_t local,
                    const uint8_t *packet, size_t bytes) {
        auto self = static_cast<Owner *>(ctx);
        assert(endpoint->node == 9 && endpoint->port == 42 && local == 7);
        self->sent.emplace_back(packet, packet + bytes);
        return NezhaAlsClientOkay;
    }
    static int ready(void *ctx, uint64_t epoch, bool ready) {
        auto self = static_cast<Owner *>(ctx); self->ready_callbacks++;
        return nezha_als_frontend_ready(epoch, ready) ? 0 : -1;
    }
    static int sample(void *ctx, const nezha_als_sample *sample) {
        auto self = static_cast<Owner *>(ctx); self->sample_callbacks++;
        return sample->valid && nezha_als_frontend_sample(sample) ? 0 : -1;
    }
    static IOReturn interval(void *ctx, uint32_t interval, bool) {
        auto self = static_cast<Owner *>(ctx);
        if (!self->client || self->client->error) return kIOReturnNotReady;
        self->commands.push_back(interval); // No client mutation on the HID gate.
        return kIOReturnSuccess;
    }
    void worker(uint64_t now) {
        while (!commands.empty()) {
            uint32_t command = commands.front(); commands.pop_front();
            assert(nezha_als_ssc_interval(client, command) == NezhaAlsClientOkay);
        }
        assert(nezha_als_ssc_poll(client, now) == NezhaAlsClientOkay);
    }
    void receive(const uint8_t *packet, size_t bytes, uint64_t now, uint64_t reception_ticks) {
        assert(nezha_als_ssc_receive(client, 9, 42, packet, bytes, now,
                                    reception_ticks) == NezhaAlsClientOkay);
    }
};
static uint32_t float_bits(float value) { uint32_t bits; std::memcpy(&bits, &value, sizeof bits); return bits; }
static IOReturn request(uint32_t interval) {
    auto d = new OSDictionary; auto n = new OSNumber(interval);
    d->setObject(kIOHIDReportIntervalKey, n); n->release();
    auto result = frontend->setProperties(d); d->release(); return result;
}
static IOHIDEvent *copy() { return frontend->copyEvent(12, nullptr, 0); }
static void copied(uint32_t lux, uint64_t ticks) {
    auto e = copy(); assert(e && e->type == 12 && e->level == lux && e->timestamp == ticks); e->release();
}
static void establish(Owner &owner, uint64_t epoch, uint64_t now, uint32_t interval = 100000) {
    const nezha_als_ssc_ops ops{&owner, &Owner::send, &Owner::ready, &Owner::sample};
    assert(nezha_als_ssc_begin(owner.client, &ops, {9, 42, 0x101}, 7,
                              epoch, interval, now) == NezhaAlsClientOkay);
    owner.worker(now + 1);
    uint8_t packet[256]; size_t bytes = als_integration_lookup(packet, true);
    owner.receive(packet, bytes, now + 2, 4000 + epoch);
    bytes = als_integration_ack(packet, 1);
    owner.receive(packet, bytes, now + 3, 4100 + epoch);
    owner.worker(now + 4);
    assert(owner.client->phase == NezhaAlsEnable);
}
int main() {
    nezha_als_ssc_client first{}; Owner owner{&first}; IOService provider;
    nezha_als_backend_ops front_ops{&owner, &Owner::interval, 0};
    assert(!nezha_als_frontend_prepare(&provider, &front_ops, 1));
    assert(hostStaticInitializers == 0 && hostRegistrations == 0);
    front_ops.initial_interval_us = 100000;
    assert(nezha_als_frontend_prepare(&provider, &front_ops, 1));
    assert(!copy() && hostRegistrations == 0);
    establish(owner, 1, 100);
    uint8_t packet[256]; size_t bytes = als_integration_light(packet, 20, float_bits(59.95f), 3);
    owner.receive(packet, bytes, 105, 5001);
    owner.worker(106); assert(owner.sample_callbacks == 0 && !copy() && hostRegistrations == 0);
    bytes = als_integration_ack(packet, 2); owner.receive(packet, bytes, 107, 5002);
    owner.worker(108); assert(owner.sample_callbacks == 1 && hostRegistrations == 0);
    hostTimer->fire(); copied(60, 5001);
    assert(hostRegistrations == 1 && hostDispatches.size() == 1 && first.last_ssc_ticks == 20);

    bytes = als_integration_light(packet, 30, float_bits(69.3f), 3);
    owner.receive(packet, bytes, 110, 5010); owner.worker(111);
    assert(owner.sample_callbacks == 1); copied(60, 5001);
    owner.worker(100108); hostTimer->fire(); copied(69, 5010);
    assert(owner.sample_callbacks == 2 && hostDispatches.size() == 2);
    bytes = als_integration_no_error(packet);
    owner.receive(packet, bytes, 100108, 5011); owner.worker(100108);
    assert(first.ready && owner.sample_callbacks == 2); copied(69, 5010);

    assert(request(0) == 0 && !copy());
    assert(first.interval_us == 100000 && owner.commands.size() == 1);
    owner.worker(100109); assert(first.phase == NezhaAlsDisable && !first.ready);
    bytes = als_integration_light(packet, 40, float_bits(100), 3);
    owner.receive(packet, bytes, 100110, 5020);
    bytes = als_integration_ack(packet, 3); owner.receive(packet, bytes, 100111, 5030);
    owner.worker(100112); assert(first.phase == NezhaAlsDisabled && !copy());

    assert(request(200000) == 0 && !copy());
    assert(first.interval_us == 0 && owner.commands.size() == 1);
    owner.worker(100113); assert(first.phase == NezhaAlsEnable);
    bytes = als_integration_ack(packet, 4); owner.receive(packet, bytes, 100114, 6000);
    owner.worker(400000); assert(owner.sample_callbacks == 2 && !copy());
    bytes = als_integration_light(packet, 30, float_bits(69.3f), 3);
    owner.receive(packet, bytes, 400001, 6001); owner.worker(400002);
    assert(owner.sample_callbacks == 2 && !copy());
    bytes = als_integration_light(packet, 50, float_bits(5.85f), 3);
    owner.receive(packet, bytes, 400003, 7001); owner.worker(400004); hostTimer->fire();
    copied(6, 7001); assert(owner.sample_callbacks == 3 && hostDispatches.size() == 3);
    assert(hostDispatches[2].timestamp != hostDispatches[1].timestamp && first.sequence == 3);

    // A corrupt/invalid measurement invalidates the front-end cache without
    // dispatching a zero or replaying a previous reading.
    bytes = als_integration_light(packet, 60, float_bits(0), 0);
    owner.receive(packet, bytes, 700000, 7002); owner.worker(700001);
    assert(!copy() && hostDispatches.size() == 3);
    bytes = als_integration_light(packet, 70, float_bits(69.3f), 3);
    owner.receive(packet, bytes, 700002, 7003); owner.worker(700003); hostTimer->fire();
    copied(69, 7003); assert(first.sequence == 5 && hostDispatches.size() == 4);

    nezha_als_ssc_lost(&first, NezhaAlsClientTransport); assert(!copy());
    nezha_als_status previous{}; assert(nezha_als_frontend_status(&previous));
    nezha_als_ssc_client second{}; owner.client = &second;
    assert(nezha_als_frontend_begin(2)); establish(owner, 2, 800000, previous.interval_us);
    bytes = als_integration_light(packet, 1, float_bits(59.95f), 3);
    owner.receive(packet, bytes, 800005, 8001); assert(!copy());
    bytes = als_integration_ack(packet, 2); owner.receive(packet, bytes, 800006, 8002);
    owner.worker(800007); hostTimer->fire(); copied(60, 8001);
    nezha_als_status status{}; assert(nezha_als_frontend_status(&status));
    assert(status.latest.epoch == 2 && status.latest.sequence == 1 && hostRegistrations == 1);
    assert(second.interval_us == status.interval_us && status.interval_us == 200000);
    assert(hostDispatches.size() == 5 && second.last_ssc_ticks == 1);
    nezha_als_frontend_stop(); assert(!copy());
    std::puts("production SSC+codec -> original-event front end integration passed; owner queue stop/re-enable uses new real-input fixtures only");
}
