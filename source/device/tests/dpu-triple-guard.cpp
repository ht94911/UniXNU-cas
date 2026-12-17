/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>

/* Host concurrency model mirroring NezhaDpuDirect.h T5-K2 shownFirstPa + flipInFlight guard */
struct DpuTripleGuardModel {
    std::mutex mtx;
    std::condition_variable cv;
    std::atomic<uint64_t> shownFirstPa{0};
    std::atomic<uint32_t> flipInFlight{0};
    std::atomic<uint32_t> shownWaits{0};
    std::atomic<uint32_t> shownTimeouts{0};

    void beginFlip() { flipInFlight.fetch_add(1u, std::memory_order_acq_rel); }
    void publishShown(uint64_t pa) {
        std::lock_guard<std::mutex> lk(mtx);
        shownFirstPa.store(pa & ~0xFFFULL, std::memory_order_release);
        cv.notify_all();
    }
    void endFlip() {
        std::lock_guard<std::mutex> lk(mtx);
        uint32_t c = flipInFlight.load(std::memory_order_acquire);
        if (c > 0u) flipInFlight.store(c - 1u, std::memory_order_release);
        cv.notify_all();
    }
    bool waitNotShown(uint64_t pa, uint32_t max_ms) {
        pa &= ~0xFFFULL;
        if (!pa ||
            shownFirstPa.load(std::memory_order_acquire) != pa ||
            flipInFlight.load(std::memory_order_acquire) == 0u) {
            return false;
        }
        shownWaits.fetch_add(1u, std::memory_order_relaxed);
        std::unique_lock<std::mutex> lk(mtx);
        const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_ms ? max_ms : 25u);
        while (shownFirstPa.load(std::memory_order_acquire) == pa &&
               flipInFlight.load(std::memory_order_acquire) > 0u) {
            if (cv.wait_until(lk, dl) == std::cv_status::timeout) {
                if (shownFirstPa.load(std::memory_order_acquire) == pa &&
                    flipInFlight.load(std::memory_order_acquire) > 0u) {
                    shownTimeouts.fetch_add(1u, std::memory_order_relaxed);
                }
                break;
            }
        }
        return true;
    }
};

int main() {
    DpuTripleGuardModel g;
    const uint64_t B0 = 0x90000000ULL, B1 = 0x91000000ULL, B2 = 0x92000000ULL;
    g.publishShown(B0);

    /* 1. Normal triple-buffered frame: B1 flip in flight, backboardd renders B2 != B0 -> instant false (0 waits) */
    g.beginFlip();
    assert(g.waitNotShown(B2, 25u) == false);
    assert(g.shownWaits.load() == 0u);

    /* 2. Rare overwrite hazard: backboardd picks B0 while B1 flip is in flight -> blocks until B1 latches! */
    std::atomic<bool> switched{false};
    std::thread dpuWorker([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(6));
        switched.store(true, std::memory_order_release);
        g.publishShown(B1);
        g.endFlip();
    });
    assert(g.waitNotShown(B0, 50u) == true);
    assert(switched.load(std::memory_order_acquire) == true);
    assert(g.shownFirstPa.load() == B1);
    assert(g.shownWaits.load() == 1u);
    assert(g.shownTimeouts.load() == 0u);
    dpuWorker.join();

    /* 3. Fallback safety: flip ends without switching shownFirstPa -> wakes immediately, zero timeout! */
    g.beginFlip();
    std::thread fallbackWorker([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
        g.endFlip();
    });
    assert(g.waitNotShown(B1, 50u) == true);
    assert(g.shownTimeouts.load() == 0u);
    fallbackWorker.join();

    /* 4. Idle safety: no flip in flight -> never blocks */
    assert(g.waitNotShown(B1, 50u) == false);

    std::puts("[PASS] T5-K2 triple-buffered DPU Direct shownFirstPa guard (0-wait B2, blocking B0->B1, fallback wake)");
    return 0;
}
