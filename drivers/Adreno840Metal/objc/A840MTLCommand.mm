/* SPDX-License-Identifier: MIT */
/* Apple SDK and arm64e linkage are qualified by Mac CI.
 * Wave 12 zero-fallback production command queue/buffer: strictly native Adreno 840
 * submission with SharedEvent signaling, Drawable/Scanout handoff, Heap residency,
 * bounded 15s fence wait, and Phase 3 executed-feature evidence reporting. */
#import <objc/runtime.h>
#import "A840MTLCommand.h"
#import <CoreFoundation/CoreFoundation.h>
#import "A840MTLEncoders.h"
#import "A840MTLDiagnostics.h"
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#import "A840MTLHeapAndEvents.h"
#import "A840MTLScanoutBridge.h"
#include "../core/a840_production_router.h"
#include "Adreno840Regs.h"
#include "../transport/a840_hwtest_hook.h"

#import <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <os/lock.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <utility>
#include <vector>

extern "C" void sys_dcache_flush(void *start, size_t length);
extern "C" int __ulock_wait(uint32_t operation, void *addr, uint64_t value, uint32_t timeout_us);
extern "C" int __ulock_wake(uint32_t operation, void *addr, uint64_t wake_value);

namespace a840_rt_sync {

/* ChangeWord adapted from drivers/TegraGM20BMetal/word_wait.h of brunostjohn/ios-on-switch-lmao
 * (commit 2f29f78ff, MIT) & UniXNU/NativeMetal PR #58 (0dab69d, MIT). */
class ChangeWord {
public:
    void changed() noexcept {
        word_.fetch_add(1u);
        if (waiters_.load() != 0u) {
            (void)__ulock_wake(kCompareAndWait | kWakeAll | kNoErrno, &word_, 0);
        }
    }

    template <typename Done>
    void waitFor(Done &&done) noexcept {
        waiters_.fetch_add(1u);
        for (;;) {
            const uint32_t seen = word_.load();
            if (done()) break;
            (void)__ulock_wait(kCompareAndWait | kNoErrno, &word_, seen, 0);
        }
        waiters_.fetch_sub(1u, std::memory_order_relaxed);
    }

private:
    static constexpr uint32_t kCompareAndWait = 1u;
    static constexpr uint32_t kWakeAll = 0x100u;
    static constexpr uint32_t kNoErrno = 0x1000000u;
    std::atomic<uint32_t> word_{0u};
    std::atomic<uint32_t> waiters_{0u};
};

struct ThreadRtPolicy {
    enum Kind : uint32_t { kNone = 0u, kFixed = 1u, kTimeConstraint = 2u };
    Kind kind = kNone;
    thread_time_constraint_policy_data_t timeConstraint{};
    thread_precedence_policy_data_t precedence{};
};

static ThreadRtPolicy currentThreadRtPolicy() noexcept {
    ThreadRtPolicy p{};
    const thread_t self = pthread_mach_thread_np(pthread_self());
    if (self == MACH_PORT_NULL) return p;
    thread_time_constraint_policy_data_t tc{};
    mach_msg_type_number_t count = THREAD_TIME_CONSTRAINT_POLICY_COUNT;
    boolean_t isDefault = FALSE;
    if (thread_policy_get(self, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&tc, &count, &isDefault) ==
            KERN_SUCCESS &&
        !isDefault && tc.period != 0u && tc.computation != 0u) {
        p.kind = ThreadRtPolicy::kTimeConstraint;
        p.timeConstraint = tc;
        return p;
    }
    thread_extended_policy_data_t ext{};
    count = THREAD_EXTENDED_POLICY_COUNT;
    isDefault = FALSE;
    if (thread_policy_get(self, THREAD_EXTENDED_POLICY, (thread_policy_t)&ext, &count, &isDefault) ==
            KERN_SUCCESS &&
        !ext.timeshare) {
        p.kind = ThreadRtPolicy::kFixed;
        thread_precedence_policy_data_t prec{};
        count = THREAD_PRECEDENCE_POLICY_COUNT;
        isDefault = FALSE;
        if (thread_policy_get(self, THREAD_PRECEDENCE_POLICY, (thread_policy_t)&prec, &count, &isDefault) ==
            KERN_SUCCESS) {
            p.precedence = prec;
        }
    }
    return p;
}

static bool applyToCurrentThread(const ThreadRtPolicy &p) noexcept {
    const thread_t self = pthread_mach_thread_np(pthread_self());
    if (self == MACH_PORT_NULL) return false;
    if (p.kind == ThreadRtPolicy::kTimeConstraint) {
        thread_time_constraint_policy_data_t tc = p.timeConstraint;
        return thread_policy_set(self, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&tc,
                                 THREAD_TIME_CONSTRAINT_POLICY_COUNT) == KERN_SUCCESS;
    }
    if (p.kind == ThreadRtPolicy::kFixed) {
        thread_extended_policy_data_t ext{};
        ext.timeshare = FALSE;
        if (thread_policy_set(self, THREAD_EXTENDED_POLICY, (thread_policy_t)&ext,
                              THREAD_EXTENDED_POLICY_COUNT) != KERN_SUCCESS) {
            return false;
        }
        thread_precedence_policy_data_t prec = p.precedence;
        (void)thread_policy_set(self, THREAD_PRECEDENCE_POLICY, (thread_policy_t)&prec,
                                THREAD_PRECEDENCE_POLICY_COUNT);
        return true;
    }
    return false;
}

/* Dedicated FIFO pthread for backboardd / render-server submit, retire, and callbacks:
 * adopts the compositor caller's strongest Mach real-time policy and sleeps on ChangeWord. */
class RealtimeExecutor : public std::enable_shared_from_this<RealtimeExecutor> {
public:
    static std::shared_ptr<RealtimeExecutor> create(const char *name) {
        std::shared_ptr<RealtimeExecutor> e(new RealtimeExecutor(name));
        if (!e->start()) return nullptr;
        return e;
    }

    void enqueue(dispatch_block_t block) {
        if (!block) return;
        dispatch_block_t copied = [block copy];
        ThreadRtPolicy callerPolicy{};
        if (offeredKind_.load(std::memory_order_acquire) < ThreadRtPolicy::kTimeConstraint) {
            callerPolicy = currentThreadRtPolicy();
        }
        os_unfair_lock_lock(&lock_);
        if (stopping_) {
            os_unfair_lock_unlock(&lock_);
            return;
        }
        if (callerPolicy.kind > offered_.kind) {
            offered_ = callerPolicy;
            offeredKind_.store(callerPolicy.kind, std::memory_order_release);
        }
        tasks_.push_back(copied);
        os_unfair_lock_unlock(&lock_);
        wake_.changed();
    }

    void barrier() {
        if (pthread_equal(pthread_self(), thread_) != 0) return;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        bool enqueued = false;
        os_unfair_lock_lock(&lock_);
        if (!stopping_) {
            tasks_.push_back([^{
                dispatch_semaphore_signal(sem);
            } copy]);
            enqueued = true;
        }
        os_unfair_lock_unlock(&lock_);
        if (enqueued) {
            wake_.changed();
            (void)dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
        }
    }

    void stop() noexcept {
        os_unfair_lock_lock(&lock_);
        stopping_ = true;
        os_unfair_lock_unlock(&lock_);
        wake_.changed();
    }

private:
    explicit RealtimeExecutor(const char *name)
        : name_(name ? name : "a840-rt-exec"), lock_(OS_UNFAIR_LOCK_INIT) {}

    bool start() {
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) != 0) return false;
        (void)pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
        (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        auto *self = new std::shared_ptr<RealtimeExecutor>(shared_from_this());
        const int rc = pthread_create(&thread_, &attr, &RealtimeExecutor::threadMain, self);
        (void)pthread_attr_destroy(&attr);
        if (rc != 0) {
            delete self;
            return false;
        }
        return true;
    }

    static void *threadMain(void *arg) {
        std::shared_ptr<RealtimeExecutor> self =
            std::move(*static_cast<std::shared_ptr<RealtimeExecutor> *>(arg));
        delete static_cast<std::shared_ptr<RealtimeExecutor> *>(arg);
        pthread_setname_np(self->name_.c_str());
        {
            /* sys033 (NativeMetal PR #58 0dab69d + AdrenoMetal PR #84 401a23f):
             * Give backboardd submit/retire/callback threads baseline 120Hz Mach RT policy
             * immediately so they are never preempted by background daemons. */
            mach_timebase_info_data_t tb{};
            if (mach_timebase_info(&tb) == KERN_SUCCESS && tb.numer != 0u) {
                auto nsToAbs = [&](uint64_t ns) -> uint32_t {
                    return static_cast<uint32_t>((ns * tb.denom) / tb.numer);
                };
                thread_time_constraint_policy_data_t tc{};
                tc.period = nsToAbs(8333333u);      /* 120 Hz */
                tc.computation = nsToAbs(2000000u); /* 2.0 ms */
                tc.constraint = nsToAbs(5000000u);  /* 5.0 ms */
                tc.preemptible = TRUE;
                (void)thread_policy_set(pthread_mach_thread_np(pthread_self()),
                                        THREAD_TIME_CONSTRAINT_POLICY,
                                        reinterpret_cast<thread_policy_t>(&tc),
                                        THREAD_TIME_CONSTRAINT_POLICY_COUNT);
            }
        }
        self->run();
        return nullptr;
    }

    void run() {
        uint32_t attemptedKind = ThreadRtPolicy::kNone;
        for (;;) {
            dispatch_block_t task = nil;
            ThreadRtPolicy toApply{};
            bool done = false;
            wake_.waitFor([&]() -> bool {
                os_unfair_lock_lock(&lock_);
                const bool ready = !tasks_.empty() || stopping_;
                os_unfair_lock_unlock(&lock_);
                return ready;
            });
            os_unfair_lock_lock(&lock_);
            if (!tasks_.empty()) {
                task = tasks_.front();
                tasks_.pop_front();
                if (offered_.kind > attemptedKind) toApply = offered_;
            } else {
                done = stopping_;
            }
            os_unfair_lock_unlock(&lock_);
            if (done) break;
            if (!task) continue;
            if (toApply.kind > attemptedKind) {
                attemptedKind = toApply.kind;
                if (applyToCurrentThread(toApply)) {
                    adoptedKind_.store(toApply.kind, std::memory_order_release);
                }
            }
            @autoreleasepool {
                task();
                task = nil;
            }
        }
    }

    std::string name_;
    pthread_t thread_{};
    os_unfair_lock lock_;
    std::deque<dispatch_block_t> tasks_;
    bool stopping_ = false;
    ThreadRtPolicy offered_{};
    std::atomic<uint32_t> offeredKind_{ThreadRtPolicy::kNone};
    std::atomic<uint32_t> adoptedKind_{ThreadRtPolicy::kNone};
    ChangeWord wake_;
};

static inline bool useRealtimeExecutors(uint32_t procRole) noexcept {
    if (const char *env = std::getenv("A840_REALTIME_EXECUTORS")) {
        if (env[0] == '1') return true;
        if (env[0] == '0') return false;
    }
    if (procRole == A840_SYS_ROLE_RENDER_SERVER) return true;
    static bool sIsSpringBoard = false;
    static dispatch_once_t sSbOnce;
    dispatch_once(&sSbOnce, ^{
        const char *pn = getprogname();
        sIsSpringBoard = (pn && std::strcmp(pn, "SpringBoard") == 0);
    });
    return sIsSpringBoard;
}

}  // namespace a840_rt_sync

static constexpr uint64_t fenceWaitNanoseconds = UINT64_C(15) * 1000000000;
static thread_local bool gInCompletionCallback = false;
static NSLock *gInFlightLock = nil;
static NSMutableSet<A840MTLCommandBuffer *> *gInFlightBuffers = nil;

static void a840InitInFlightTracking()
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        gInFlightLock = [NSLock new];
        gInFlightBuffers = [NSMutableSet new];
    });
}

static uint32_t a840ResourceSurfaceId(id<MTLResource> res)
{
    if ([(id)res isKindOfClass:A840MTLTexture.class]) {
        IOSurfaceRef s = ((A840MTLTexture *)res).iosurface;
        if (s) return IOSurfaceGetID(s);
    }
    return 0u;
}

static uint64_t a840ResourceBoHandle(id<MTLResource> res)
{
    if ([(id)res isKindOfClass:A840MTLBuffer.class]) {
        A840RtBuffer *b = ((A840MTLBuffer *)res).native;
        return b ? b->bo_handle : 0u;
    }
    if ([(id)res isKindOfClass:A840MTLTexture.class]) {
        A840RtTexture *t = ((A840MTLTexture *)res).native;
        return t ? t->bo_handle : 0u;
    }
    return 0u;
}

@interface A840MTLCommandQueue ()
- (void)reserve:(A840MTLCommandBuffer *)command;
- (void)ready:(A840MTLCommandBuffer *)command;
- (void)discardReservation:(void *)command;
- (pthread_mutex_t *)submitLockPtr;
@end

@protocol A840ParkableRenderEncoder <NSObject>
- (void)finalizeParkedNativePass;
@end

@interface A840MTLCommandQueue (A840RealtimeExecInternal)
- (void)dispatchCallbackBlock:(dispatch_block_t)block;
- (void)dispatchRetireBlock:(dispatch_block_t)block;
@end

@interface A840MTLCommandBuffer ()
- (BOOL)hasWaitOps;
- (void)executePipelinedOnQueue:(A840MTLCommandQueue *)queue
                     submitLock:(pthread_mutex_t *)submitLock
                     waitEvents:(BOOL)waitEvents;
- (void)finishRetireWithWaitInfo:(A840RtWaitInfo)waitInfo;
@end

@interface A840PendingSignalOp : NSObject
@property(nonatomic, strong) id<MTLEvent> event;
@property(nonatomic, assign) uint64_t value;
@end
@implementation A840PendingSignalOp
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"
@implementation A840MTLCommandQueue {
    os_unfair_lock _queueLock;
    NSMutableArray<NSValue *> *_order;
    NSMutableDictionary<NSValue *, A840MTLCommandBuffer *> *_committed;
    dispatch_queue_t _submitQueue;
    dispatch_queue_t _retireQueue;
    std::shared_ptr<a840_rt_sync::RealtimeExecutor> _submitExec;
    std::shared_ptr<a840_rt_sync::RealtimeExecutor> _retireExec;
    std::shared_ptr<a840_rt_sync::RealtimeExecutor> _callbackExec;
    pthread_mutex_t _submitLock;
    BOOL _submitLockInit;
    BOOL _inlineSubmitActive;
    uint32_t _asyncSubmitPending;
    NSUInteger _maxCommandBufferCount;
    NSUInteger _gpuPriority;
    NSUInteger _backgroundGpuPriority;
    BOOL _profilingEnabled;
    BOOL _skipRender;
    BOOL _executionEnabled;
}
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (BOOL)_setGPUPriority:(NSUInteger)priority backgroundPriority:(NSUInteger)bg {
    _gpuPriority = priority;
    _backgroundGpuPriority = bg;
    return YES;
}
@synthesize label = _label;

- (instancetype)initWithOwner:(A840MTLDevice *)owner
{
    return [self initWithOwner:owner maxCommandBufferCount:64u];
}

- (instancetype)initWithOwner:(A840MTLDevice *)owner maxCommandBufferCount:(NSUInteger)maxCount
{
    if (!(self = [super init])) return nil;
    _owner = owner;
    _maxCommandBufferCount = maxCount ? maxCount : 64u;
    const uint32_t prio = (owner.processRole == A840_SYS_ROLE_RENDER_SERVER)
                              ? A840_QUEUE_PRIORITY_HIGH
                              : A840_QUEUE_PRIORITY_NORMAL;
    _queueLock = OS_UNFAIR_LOCK_INIT;
    if (a840_rt_queue_create(owner.runtime, prio, &_native) != A840_RT_OK)
        return nil;
    dispatch_queue_attr_t uiAttr = dispatch_queue_attr_make_with_qos_class(
        DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
    _submitQueue = dispatch_queue_create("org.unixnu.adreno840.q.submit", uiAttr);
    _retireQueue = dispatch_queue_create("org.unixnu.adreno840.q.retire", uiAttr);
    if (a840_rt_sync::useRealtimeExecutors(owner.processRole)) {
        _submitExec = a840_rt_sync::RealtimeExecutor::create("a840.q.submit");
        _retireExec = a840_rt_sync::RealtimeExecutor::create("a840.q.retire");
        _callbackExec = a840_rt_sync::RealtimeExecutor::create("a840.q.callback");
    }
    if (pthread_mutex_init(&_submitLock, nullptr) == 0) _submitLockInit = YES;
    _gpuPriority = 1u;
    _backgroundGpuPriority = 3u;
    _executionEnabled = YES;
    _order = [NSMutableArray new];
    _committed = [NSMutableDictionary new];
    return self;
}

- (void)dealloc
{
    if (_submitExec) { _submitExec->stop(); _submitExec.reset(); }
    if (_retireExec) { _retireExec->stop(); _retireExec.reset(); }
    if (_callbackExec) { _callbackExec->stop(); _callbackExec.reset(); }
    if (_native) {
        (void)a840_rt_queue_wait_idle(_native, fenceWaitNanoseconds);
        a840_rt_queue_destroy(_native);
        _native = nullptr;
    }
    if (_submitLockInit) {
        (void)pthread_mutex_destroy(&_submitLock);
        _submitLockInit = NO;
    }
}

- (void)dispatchSubmitBlock:(dispatch_block_t)block
{
    if (_submitExec) _submitExec->enqueue(block);
    else dispatch_async(_submitQueue, block);
}

- (void)dispatchRetireBlock:(dispatch_block_t)block
{
    if (_retireExec) _retireExec->enqueue(block);
    else dispatch_async(_retireQueue, block);
}

- (void)dispatchCallbackBlock:(dispatch_block_t)block
{
    if (self.completionQueue) dispatch_async(self.completionQueue, block);
    else if (_callbackExec) _callbackExec->enqueue(block);
    else dispatch_async(_owner.callbackQueue, block);
}

- (pthread_mutex_t *)submitLockPtr { return _submitLockInit ? &_submitLock : nullptr; }

- (id<MTLDevice>)device { return _owner; }
- (NSUInteger)maxCommandBufferCount { return _maxCommandBufferCount; }
- (id<MTLCommandBuffer>)commandBuffer { return [[A840MTLCommandBuffer alloc] initWithQueue:self]; }
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor
{
    (void)descriptor;
    return [self commandBuffer];
}

- (void)drainReadyLoop
{
    for (;;) {
        A840MTLCommandBuffer *nextInline = nil;
        os_unfair_lock_lock(&_queueLock);
        if (_inlineSubmitActive) {
            os_unfair_lock_unlock(&_queueLock);
            return;
        }
        while (_order.count) {
            NSValue *key = _order.firstObject;
            A840MTLCommandBuffer *command = _committed[key];
            if (!command) break;
            [_order removeObjectAtIndex:0];
            [_committed removeObjectForKey:key];
            if (_asyncSubmitPending > 0u || [command hasWaitOps]) {
                _asyncSubmitPending++;
                [self dispatchSubmitBlock:^{
                    @autoreleasepool {
                        [command executePipelinedOnQueue:self
                                              submitLock:self->_submitLockInit ? &self->_submitLock : nullptr
                                              waitEvents:YES];
                    }
                    os_unfair_lock_lock(&self->_queueLock);
                    if (self->_asyncSubmitPending > 0u) self->_asyncSubmitPending--;
                    os_unfair_lock_unlock(&self->_queueLock);
                    [self drainReadyLoop];
                }];
            } else {
                _inlineSubmitActive = YES;
                nextInline = command;
                break;
            }
        }
        os_unfair_lock_unlock(&_queueLock);
        if (!nextInline) return;
        [nextInline executePipelinedOnQueue:self
                                 submitLock:_submitLockInit ? &_submitLock : nullptr
                                 waitEvents:NO];
        os_unfair_lock_lock(&_queueLock);
        _inlineSubmitActive = NO;
        os_unfair_lock_unlock(&_queueLock);
    }
}
- (void)reserve:(A840MTLCommandBuffer *)command
{
    os_unfair_lock_lock(&_queueLock);
    [_order addObject:[NSValue valueWithPointer:(__bridge void *)command]];
    os_unfair_lock_unlock(&_queueLock);
}
- (void)ready:(A840MTLCommandBuffer *)command
{
    os_unfair_lock_lock(&_queueLock);
    NSValue *key = [NSValue valueWithPointer:(__bridge void *)command];
    if (![_order containsObject:key]) [_order addObject:key];
    _committed[key] = command;
    os_unfair_lock_unlock(&_queueLock);
    [self drainReadyLoop];
}
- (NSUInteger)getGPUPriority { return _gpuPriority; }
- (BOOL)setGPUPriority:(NSUInteger)priority
{
    if (priority > 5u || priority == 3u) return NO;
    _gpuPriority = priority;
    return YES;
}
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
    (void)offset;
    return [self setGPUPriority:priority];
}
- (NSUInteger)getBackgroundGPUPriority { return _backgroundGpuPriority; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority
{
    if (priority > 5u) return NO;
    _backgroundGpuPriority = priority;
    return YES;
}
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
    (void)offset;
    return [self setBackgroundGPUPriority:priority];
}
- (void)setSubmissionQueue:(dispatch_queue_t)queue { (void)queue; }
- (BOOL)isProfilingEnabled { return _profilingEnabled; }
- (void)setProfilingEnabled:(BOOL)enabled { _profilingEnabled = enabled; }
- (BOOL)skipRender { return _skipRender; }
- (void)setSkipRender:(BOOL)skip { _skipRender = skip; }
- (BOOL)executionEnabled { return _executionEnabled; }
- (void)setExecutionEnabled:(BOOL)enabled { _executionEnabled = enabled; }
- (void)insertDebugCaptureBoundary {}
- (void)finish
{
    if (_submitExec) _submitExec->barrier();
    else if (_submitQueue) dispatch_sync(_submitQueue, ^{});
    if (_submitLockInit) {
        (void)pthread_mutex_lock(&_submitLock);
        (void)pthread_mutex_unlock(&_submitLock);
    }
    if (_native) (void)a840_rt_queue_wait_idle(_native, fenceWaitNanoseconds);
    if (_retireExec) _retireExec->barrier();
    else if (_retireQueue) dispatch_sync(_retireQueue, ^{});
    if (_callbackExec) _callbackExec->barrier();
}
A840_SAFE_UNRECOGNIZED_FALLBACK
- (void)doesNotRecognizeSelector:(SEL)selector
{
    a840diag::recordMissingSelector("A840MTLCommandQueue", sel_getName(selector));
    [super doesNotRecognizeSelector:selector];
}
- (void)discardReservation:(void *)command
{
    os_unfair_lock_lock(&_queueLock);
    [_order removeObject:[NSValue valueWithPointer:command]];
    os_unfair_lock_unlock(&_queueLock);
    [self drainReadyLoop];
}
@end

@implementation A840MTLCommandBuffer {
    A840MTLCommandQueue *_queue;
    NSCondition *_changed;
    MTLCommandBufferStatus _status;
    NSError *_error;
    NSError *_recordingError;
    BOOL _activeEncoder, _scheduled, _callbacksDone;
    NSMutableOrderedSet<id<MTLResource>> *_resources;
    NSMutableOrderedSet<id<MTLResource>> *_writtenResources;
    NSMutableArray<A840MTLTexture *> *_ycbcrInputs;
    BOOL _isInternalRotate;
    NSMutableOrderedSet<id<MTLHeap>> *_heaps;
    NSMutableArray<A840PendingSignalOp *> *_waitOps;
    NSMutableArray<A840PendingSignalOp *> *_signalOps;
    NSMutableArray<id<MTLDrawable>> *_drawables;
    NSMutableArray<MTLCommandBufferHandler> *_scheduledHandlers, *_completedHandlers;
    id<A840ParkableRenderEncoder> _parkedRenderEncoder;
    /* sys026 (NativeMetal PR #10): 64-slot direct-mapped pointer dedup ring for useResource:. */
    uintptr_t _retainedRecent[64];
    /* wave29-camera (port of 23db491): tie IOSurface use-count to CB completion/dealloc
     * rather than cached textures so CoreVideo CVPixelBufferPool recycles safely. */
    std::vector<IOSurfaceRef> _usedIOSurfaces;
    IOSurfaceRef _wkGlSurface;
    uint32_t _wkGlW, _wkGlH, _wkGlFmt, _wkGlDraws;
    BOOL _wkGlRes, _wkGlGmem;
    char _wkGlPipe[24];
    A840Phase3Evidence _phase3Evidence;
    BOOL _hasPhase3Evidence;
    uint64_t _protectionOptions;
    double _kernelStartTime;
    double _kernelEndTime;
    double _gpuStartTime;
    double _gpuEndTime;
    uint32_t _mkRpCount;
    uint32_t _mkDrawCount;
    uint32_t _mkIdxDrawCount;
    uint32_t _mkBlitCount;
    uint32_t _mkCompCount;
    char _mkLastPipe[24];
    NSMutableDictionary *_userDictionary;
}
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (NSMutableDictionary *)userDictionary {
    @synchronized(self) {
        if (!_userDictionary) _userDictionary = [NSMutableDictionary dictionary];
        return _userDictionary;
    }
}
- (NSDictionary *)profilingResults { return @{}; }
@synthesize label = _label;

- (instancetype)initWithQueue:(A840MTLCommandQueue *)queue
{
    if (!(self = [super init])) return nil;
    _queue = queue;
    _owner = queue.owner;
    _changed = [NSCondition new];
    /* sys025 (Switch 2f29f78f/59017bfa): keep rarely-used CB collections lazy (nil until first use). */
    _resources = [NSMutableOrderedSet new];
    _writtenResources = nil;
    _ycbcrInputs = nil;
    _heaps = nil;
    _waitOps = nil;
    _signalOps = nil;
    _drawables = nil;
    _scheduledHandlers = nil;
    _completedHandlers = nil;
    std::memset(_retainedRecent, 0, sizeof(_retainedRecent));
    std::memset(&_phase3Evidence, 0, sizeof(_phase3Evidence));
    _phase3Evidence.bytes = sizeof(_phase3Evidence);
    _phase3Evidence.version = A840_HWTEST_PHASE3_EVIDENCE_VERSION;
    if (a840_rt_cb_create(queue.native, nullptr, &_native) != A840_RT_OK)
        return nil;
    a840_hwtest_forget_command_buffer((__bridge void *)self);
    return self;
}

- (void)dealloc
{
    [self flushParkedRenderEncoder];
    if (_status == MTLCommandBufferStatusEnqueued) [_queue discardReservation:(__bridge void *)self];
    [self releaseCommandSurfaces];
    a840_hwtest_forget_command_buffer((__bridge void *)self);
    a840_rt_cb_release(_native);
}

- (id<MTLDevice>)device { return _owner; }
- (id<MTLCommandQueue>)commandQueue { return _queue; }
- (BOOL)retainedReferences { return YES; }
- (MTLCommandBufferStatus)status
{
    [_changed lock];
    MTLCommandBufferStatus status = _status;
    [_changed unlock];
    return status;
}
- (NSError *)error
{
    [_changed lock];
    NSError *error = _error;
    [_changed unlock];
    return error;
}

- (BOOL)wantsRaw
{
    [_changed lock];
    const BOOL raw = !_recordingError && _status < MTLCommandBufferStatusCommitted;
    [_changed unlock];
    return raw;
}

- (BOOL)beginEncoder
{
    [_changed lock];
    const BOOL canBegin = !_activeEncoder && !_recordingError && _status < MTLCommandBufferStatusCommitted;
    if (canBegin) _activeEncoder = YES;
    [_changed unlock];
    return canBegin;
}
- (void)finishEncoder
{
    [_changed lock];
    if (_activeEncoder && _status < MTLCommandBufferStatusCommitted) {
        _activeEncoder = NO;
    }
    [_changed unlock];
}
- (void)abandonEncoder
{
    [self flushParkedRenderEncoder];
    [_changed lock];
    if (_status < MTLCommandBufferStatusCommitted && _activeEncoder) {
        _recordingError = a840_metal_error(A840_RT_STATE_ERROR, @"Command encoder was not ended");
        _activeEncoder = NO;
    }
    [_changed unlock];
}

- (void)parkRenderEncoder:(id)encoder
{
    id<A840ParkableRenderEncoder> old = nil;
    [_changed lock];
    if (_status < MTLCommandBufferStatusCommitted && !_recordingError) {
        old = _parkedRenderEncoder;
        _parkedRenderEncoder = encoder;
    } else {
        old = encoder;
    }
    [_changed unlock];
    if (old) [old finalizeParkedNativePass];
}

- (id)takeParkedRenderEncoder
{
    [_changed lock];
    id<A840ParkableRenderEncoder> parked = _parkedRenderEncoder;
    _parkedRenderEncoder = nil;
    [_changed unlock];
    return parked;
}

- (void)flushParkedRenderEncoder
{
    [_changed lock];
    id<A840ParkableRenderEncoder> parked = _parkedRenderEncoder;
    _parkedRenderEncoder = nil;
    [_changed unlock];
    if (parked) {
        [_owner recordFusedRejectFlush];
        [parked finalizeParkedNativePass];
    }
}

- (void)useResource:(id<MTLResource>)resource
{
    if (!resource) return;
    /* sys026 (NativeMetal PR #10): lock-free 64-slot fast hit path. Any pointer stored in
     * _retainedRecent is strongly held in _resources until CB completion, so its address
     * cannot be reused while this CB is recording. */
    const uintptr_t resPtr = reinterpret_cast<uintptr_t>((__bridge void *)resource);
    const uint32_t recentSlot = static_cast<uint32_t>((resPtr >> 6u) ^ (resPtr >> 14u)) & 63u;
    if (__builtin_expect(_retainedRecent[recentSlot] == resPtr, 1)) {
        return;
    }
    static Class sBufCls = nil, sTexCls = nil;
    static dispatch_once_t sClsOnce;
    dispatch_once(&sClsOnce, ^{
        sBufCls = A840MTLBuffer.class;
        sTexCls = A840MTLTexture.class;
    });
    const Class objCls = object_getClass((id)resource);
    const BOOL isTex = (objCls == sTexCls) || [(id)resource isKindOfClass:sTexCls];
    const BOOL isAlloc = isTex || (objCls == sBufCls) || [(id)resource isKindOfClass:A840MTLAllocation.class];
    if (isAlloc && [(A840MTLAllocation *)resource owner] != _owner) {
        [self recordFailure:A840_RT_WRONG_DEVICE reason:@"useRes_dev"];
        return;
    }
    [_changed lock];
    if (_status < MTLCommandBufferStatusCommitted) {
        if (![_resources containsObject:resource]) {
            [_resources addObject:resource];
            if (isAlloc) {
                [(A840MTLAllocation *)resource retainInFlightUse];
            }
            if (isTex) {
                A840MTLTexture *tex = (A840MTLTexture *)resource;
                if (tex.surfaceHandle != A840_SYS_INVALID_HANDLE && _owner.systemFrontend) {
                    (void)a840_sys_surface_increment_use(_owner.systemFrontend, tex.surfaceHandle);
                }
                IOSurfaceRef surf = tex.iosurface;
                if (surf) {
                    BOOL tracked = NO;
                    for (IOSurfaceRef s : _usedIOSurfaces) {
                        if (s == surf) { tracked = YES; break; }
                    }
                    if (!tracked) {
                        CFRetain(surf);
                        IOSurfaceIncrementUseCount(surf);
                        _usedIOSurfaces.push_back(surf);
                    }
                }
            }
        }
        _retainedRecent[recentSlot] = resPtr;
    }
    [_changed unlock];
}

- (void)useWrittenResource:(id<MTLResource>)resource
{
    if (!resource) return;
    if ([(id)resource isKindOfClass:A840MTLTexture.class]) {
        [(A840MTLTexture *)resource markGpuWriteTarget];
    }
    [self useResource:resource];
    [_changed lock];
    if (_status < MTLCommandBufferStatusCommitted) {
        if (!_writtenResources) _writtenResources = [NSMutableOrderedSet new];
        [_writtenResources addObject:resource];
    }
    [_changed unlock];
}

- (void)useHeap:(id<MTLHeap>)heap
{
    if (!heap) return;
    if ([(id)heap isKindOfClass:A840MTLHeap.class] && [(A840MTLHeap *)heap owner] != _owner) {
        [self recordFailure:A840_RT_WRONG_DEVICE reason:@"useHeap_dev"];
        return;
    }
    [_changed lock];
    if (_status < MTLCommandBufferStatusCommitted) {
        if (!_heaps) _heaps = [NSMutableOrderedSet new];
        [_heaps addObject:heap];
    }
    [_changed unlock];
}

- (void)recordWkGlSurface:(IOSurfaceRef)surface width:(uint32_t)w height:(uint32_t)h fmt:(uint32_t)f
                      res:(BOOL)hasRes gmem:(BOOL)gmem draws:(uint32_t)draws pipe:(const char *)pipe
{
    if (!surface || _wkGlSurface) return;
    if (a840diag::wkSnap().pxLogs.load(std::memory_order_relaxed) >= 32u) return;
    CFRetain(surface);
    _wkGlSurface = surface;
    _wkGlW = w; _wkGlH = h; _wkGlFmt = f; _wkGlDraws = draws;
    _wkGlRes = hasRes; _wkGlGmem = gmem;
    if (pipe && pipe[0]) {
        const size_t n = strnlen(pipe, sizeof(_wkGlPipe) - 1u);
        std::memcpy(_wkGlPipe, pipe, n);
        _wkGlPipe[n] = '\0';
    } else {
        _wkGlPipe[0] = '\0';
    }
}

- (void)recordFailure:(A840RtStatus)status reason:(NSString *)reason
{
    [_changed lock];
    if (_status < MTLCommandBufferStatusCommitted && !_recordingError) {
        _recordingError = a840_metal_error(status, reason ?: @"Could not encode the native Metal operation");
        char msg[128] = {};
        snprintf(msg, sizeof(msg), "A840ENC st=%d %.70s", (int)status, reason ? reason.UTF8String : "enc");
        a840diag::reportText(msg);
    }
    [_changed unlock];
}
- (void)recordFailure:(A840RtStatus)status
{
    [self recordFailure:status reason:@"Could not encode the native Metal operation"];
}

- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value
{
    [self flushParkedRenderEncoder];
    const BOOL isNative = event && [(id)event isKindOfClass:A840MTLEvent.class];
    const BOOL isExternalShared = event && !isNative && [(id)event respondsToSelector:@selector(setSignaledValue:)];
    if (!isNative && !isExternalShared) {
        [self recordFailure:A840_RT_WRONG_DEVICE reason:@"sigEvt_dev"];
        return;
    }
    A840PendingSignalOp *op = [A840PendingSignalOp new];
    op.event = event;
    op.value = value;
    [_changed lock];
    if (_status < MTLCommandBufferStatusCommitted) {
        if (!_signalOps) _signalOps = [NSMutableArray new];
        [_signalOps addObject:op];
    }
    [_changed unlock];
    if (self.wantsRaw) {
        (void)a840_rt_cb_encode_barrier(_native,
            A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_UCHE_INV, true, false);
    }
}

- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value
{
    [self flushParkedRenderEncoder];
    const BOOL isNative = event && [(id)event isKindOfClass:A840MTLEvent.class];
    const BOOL isExternalShared = event && !isNative && [(id)event respondsToSelector:@selector(signaledValue)];
    if (!isNative && !isExternalShared) {
        [self recordFailure:A840_RT_WRONG_DEVICE reason:@"waitEvt_dev"];
        return;
    }
    A840PendingSignalOp *op = [A840PendingSignalOp new];
    op.event = event;
    op.value = value;
    [_changed lock];
    if (_status < MTLCommandBufferStatusCommitted) {
        if (!_waitOps) _waitOps = [NSMutableArray new];
        [_waitOps addObject:op];
    }
    [_changed unlock];
    if (self.wantsRaw) {
        (void)a840_rt_cb_encode_barrier(_native, A840_CACHE_UCHE_INV, true, true);
    }
}

- (void)presentDrawable:(id<MTLDrawable>)drawable
{
    if (!drawable) return;
    [_changed lock];
    if (_status < MTLCommandBufferStatusCommitted) {
        if (!_drawables) _drawables = [NSMutableArray new];
        [_drawables addObject:drawable];
    }
    [_changed unlock];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)presentationTime
{
    (void)presentationTime;
    [self presentDrawable:drawable];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration
{
    (void)duration;
    [self presentDrawable:drawable];
}

- (void)notePhase3RenderPass:(BOOL)gmem
             memorylessDepth:(BOOL)memorylessDepth
                fbfetchDraws:(uint32_t)fbfetchDraws
                       tileW:(uint32_t)tileW
                       tileH:(uint32_t)tileH
                      tilesX:(uint32_t)tilesX
                      tilesY:(uint32_t)tilesY
{
    [_changed lock];
    if (gmem) _phase3Evidence.gmem_passes++;
    else _phase3Evidence.sysmem_passes++;
    if (memorylessDepth) _phase3Evidence.memoryless_depth_passes++;
    _phase3Evidence.fbfetch_draws += fbfetchDraws;
    if (tileW) _phase3Evidence.tile_width = tileW;
    if (tileH) _phase3Evidence.tile_height = tileH;
    if (tilesX) _phase3Evidence.tiles_x = tilesX;
    if (tilesY) _phase3Evidence.tiles_y = tilesY;
    _hasPhase3Evidence = YES;
    [_changed unlock];
}

- (void)notePhase3UbwcExecuted:(BOOL)wroteBlocks
{
    [_changed lock];
    _phase3Evidence.ubwc_version = _owner.systemCaps.ubwc_version;
    _phase3Evidence.highest_bank_bit = _owner.systemCaps.highest_bank_bit;
    _phase3Evidence.swizzle_levels = _owner.systemCaps.ubwc_swizzle;
    _phase3Evidence.macrotile_mode = _owner.systemCaps.macrotile_mode;
    if (wroteBlocks) {
        _phase3Evidence.compressed_blocks++;
        _phase3Evidence.escape_blocks++;
    }
    _hasPhase3Evidence = YES;
    [_changed unlock];
}

- (void)notePhase3ScanoutMode:(unsigned)mode
{
    [_changed lock];
    if (mode == 0u) _phase3Evidence.mdss_direct_ubwc++;
    else _phase3Evidence.mdss_native_linear++;
    _hasPhase3Evidence = YES;
    [_changed unlock];
}

- (void)noteMkDrawIndexed:(BOOL)indexed label:(const char *)label
{
    if (indexed) _mkIdxDrawCount++;
    else _mkDrawCount++;
    if (label && label[0]) {
        snprintf(_mkLastPipe, sizeof(_mkLastPipe), "%.23s", label);
    }
}

/* sys033: Silicon-proven (sys028-bisect2 94/94 zero-fault) single-draw commit+wait for
 * MapKit 4x MSAA SYSMEM passes; zero 66-op SMMU polling and zero impact on 1x UI processes. */
- (void)mkFlushSingleDrawSync
{
    if (!_native || !_queue || !_queue.native) return;
    [self flushImportedHostMemoryWrittenOnly:NO];
    A840RtStatus st = A840_RT_OK;
    A840RtWaitInfo waitInfo{};
    pthread_mutex_t *sLock = [_queue submitLockPtr];
    if (sLock) (void)pthread_mutex_lock(sLock);
    st = a840_rt_cb_used_dwords(_native) ? A840_RT_OK
                                         : a840_rt_cb_encode_barrier(_native, 0, false, true);
    if (st == A840_RT_OK) st = a840_rt_cb_commit(_native);
    if (st == A840_RT_OK) st = a840_rt_cb_get_wait_info(_native, &waitInfo);
    if (sLock) (void)pthread_mutex_unlock(sLock);
    if (st != A840_RT_OK) {
        [self recordFailure:st reason:@"mk_single_draw_commit"];
        return;
    }
    if (!waitInfo.already_completed) {
        uint64_t ticks = 0u;
        const A840TransportStatus tst = waitInfo.transport.ops->fence_wait(
            waitInfo.transport.ctx, waitInfo.queue_handle, waitInfo.submit_fence,
            fenceWaitNanoseconds, &ticks);
        if (tst == A840_TRANSPORT_OK) {
            (void)a840_rt_cb_complete_waited(_native);
        } else {
            [self recordFailure:A840_RT_TIMEOUT reason:@"mk_single_draw_wait"];
            return;
        }
    }
    a840_rt_cb_release(_native);
    _native = nullptr;
    const A840RtStatus cst = a840_rt_cb_create(_queue.native, nullptr, &_native);
    if (cst != A840_RT_OK) {
        [self recordFailure:cst reason:@"mk_single_draw_recreate"];
    }
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoder
{
    [self flushParkedRenderEncoder];
    if (__builtin_expect(a840diag::isMapKitProcess(), 0)) _mkBlitCount++;
    return [[A840MTLBlitEncoder alloc] initWithCommand:self];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoder
{
    return [self computeCommandEncoderWithDispatchType:MTLDispatchTypeSerial];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)dispatchType
{
    [self flushParkedRenderEncoder];
    if (__builtin_expect(a840diag::isMapKitProcess(), 0)) _mkCompCount++;
    return [[A840MTLComputeEncoder alloc] initWithCommand:self dispatchType:dispatchType];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)descriptor
{
    return [self computeCommandEncoderWithDispatchType:descriptor ? descriptor.dispatchType : MTLDispatchTypeSerial];
}
typedef struct A840RotateGpuParams {
    uint32_t dst_width;
    uint32_t dst_height;
    uint32_t src_offset_words;
    uint32_t src_pitch_words;
    uint32_t dst_offset_words;
    uint32_t dst_pitch_words;
    uint32_t words_per_pixel;
    int32_t  m00;
    int32_t  m01;
    int32_t  m02;
    int32_t  m10;
    int32_t  m11;
    int32_t  m12;
} A840RotateGpuParams;

static void a840FillRotateAffine(NSUInteger rot, uint32_t logicalW, uint32_t logicalH,
                                 BOOL intoLogical, A840RotateGpuParams *p)
{
    const int32_t w = (int32_t)logicalW;
    const int32_t h = (int32_t)logicalH;
    /* Exact Apple Metal rotation map verified on nezha iOS 27 in sensors016 (rotate_texels.rs):
     *   rot 1 (90 CW):  logical(x,y) -> stored(H-1-y, x)
     *   rot 2 (180):    logical(x,y) -> stored(W-1-x, H-1-y)
     *   rot 3 (270 CW): logical(x,y) -> stored(y, W-1-x)
     *   rot 4 (90 alt): store as rot 1; load from stored(y, x). */
    if (rot == 1u) {
        if (intoLogical) { p->m00 = 0; p->m01 = -1; p->m02 = h - 1; p->m10 = 1; p->m11 = 0; p->m12 = 0; }
        else             { p->m00 = 0; p->m01 = 1;  p->m02 = 0;     p->m10 = -1; p->m11 = 0; p->m12 = h - 1; }
    } else if (rot == 4u) {
        if (intoLogical) { p->m00 = 0; p->m01 = 1;  p->m02 = 0;     p->m10 = 1; p->m11 = 0; p->m12 = 0; }
        else             { p->m00 = 0; p->m01 = 1;  p->m02 = 0;     p->m10 = -1; p->m11 = 0; p->m12 = h - 1; }
    } else if (rot == 2u) {
        p->m00 = -1; p->m01 = 0; p->m02 = w - 1; p->m10 = 0; p->m11 = -1; p->m12 = h - 1;
    } else if (rot == 3u) {
        if (intoLogical) { p->m00 = 0; p->m01 = 1;  p->m02 = 0;     p->m10 = -1; p->m11 = 0; p->m12 = w - 1; }
        else             { p->m00 = 0; p->m01 = -1; p->m02 = w - 1; p->m10 = 1;  p->m11 = 0; p->m12 = 0; }
    } else {
        p->m00 = 1; p->m01 = 0; p->m02 = 0; p->m10 = 0; p->m11 = 1; p->m12 = 0;
    }
}

- (void)encodeRotatedSurfaceList:(NSArray<A840MTLTexture *> *)list intoLogical:(BOOL)intoLogical
{
    if (_isInternalRotate || _isInternalYcbcrConvert || !list || list.count == 0u || !_owner || !_native) return;
    id rotPlan = nil;
    A840RtComputePipelineDesc rotDesc{};
    if (![_owner ensureRotateComputePlan:&rotPlan descriptor:&rotDesc]) return;
    A840MTLComputePipelineState *pso = [[A840MTLComputePipelineState alloc]
        initWithOwner:_owner function:nil descriptor:&rotDesc plan:rotPlan];
    if (!pso) return;

    _isInternalRotate = YES;
    @try {
        if (!intoLogical) {
            (void)a840_rt_cb_encode_barrier(
                _native, A840_RT_CACHE_CCU_RESOLVE_CLEAN | A840_CACHE_CCU_FLUSH_COLOR | A840_CACHE_UCHE_INV,
                true, true);
        }
        id<MTLComputeCommandEncoder> enc = [self computeCommandEncoder];
        if (enc) {
            [enc setComputePipelineState:pso];
            for (A840MTLTexture *tex in list) {
                A840RtTexture *rt = tex.native;
                A840RtBuffer *surfBo = tex.surfaceBoBox ? tex.surfaceBoBox.native : nullptr;
                A840RtBuffer *texBo = (rt && rt->backing_buffer) ? rt->backing_buffer : nullptr;
                if (!rt || !rt->format_caps || !surfBo || !texBo) continue;
                const uint32_t bpp = rt->format_caps->block_bits / 8u;
                if (bpp != 4u && bpp != 8u && bpp != 16u) continue;
                if ((rt->pitch_bytes & 3u) != 0u || (tex.rotatedRowBytes & 3u) != 0u ||
                    (tex.rotatedPlaneOffset & 3u) != 0u) continue;

                a840_rt_buffer_retain(surfBo);
                A840MTLBuffer *surfBuf = [[A840MTLBuffer alloc] initWithOwner:_owner
                                                                       native:surfBo
                                                                      options:MTLResourceStorageModeShared];
                if (!surfBuf) { a840_rt_buffer_release(surfBo); continue; }
                a840_rt_buffer_retain(texBo);
                A840MTLBuffer *texBuf = [[A840MTLBuffer alloc] initWithOwner:_owner
                                                                      native:texBo
                                                                     options:MTLResourceStorageModePrivate];
                if (!texBuf) { a840_rt_buffer_release(texBo); continue; }

                A840RotateGpuParams params{};
                params.words_per_pixel = bpp / 4u;
                a840FillRotateAffine(tex.iosurfaceRotation, rt->width, rt->height, intoLogical, &params);
                if (intoLogical) {
                    params.dst_width = rt->width;
                    params.dst_height = rt->height;
                    params.src_offset_words = (uint32_t)(tex.rotatedPlaneOffset / 4u);
                    params.src_pitch_words = (uint32_t)(tex.rotatedRowBytes / 4u);
                    params.dst_offset_words = (uint32_t)(rt->backing_offset / 4u);
                    params.dst_pitch_words = rt->pitch_bytes / 4u;
                    [enc setBuffer:surfBuf offset:0u atIndex:0u];
                    [enc setBuffer:texBuf offset:0u atIndex:1u];
                } else {
                    params.dst_width = tex.rotatedStoredWidth;
                    params.dst_height = tex.rotatedStoredHeight;
                    params.src_offset_words = (uint32_t)(rt->backing_offset / 4u);
                    params.src_pitch_words = rt->pitch_bytes / 4u;
                    params.dst_offset_words = (uint32_t)(tex.rotatedPlaneOffset / 4u);
                    params.dst_pitch_words = (uint32_t)(tex.rotatedRowBytes / 4u);
                    [enc setBuffer:texBuf offset:0u atIndex:0u];
                    [enc setBuffer:surfBuf offset:0u atIndex:1u];
                }
                [enc setBytes:&params length:sizeof(params) atIndex:2u];
                const NSUInteger gx = ((NSUInteger)params.dst_width + 15u) / 16u;
                const NSUInteger gy = ((NSUInteger)params.dst_height + 15u) / 16u;
                [enc dispatchThreadgroups:MTLSizeMake(gx, gy, 1u)
                    threadsPerThreadgroup:MTLSizeMake(16u, 16u, 1u)];
            }
            [enc endEncoding];
        }
        if (intoLogical) {
            (void)a840_rt_cb_encode_barrier(
                _native, A840_RT_CACHE_UCHE_CLEAN | A840_CACHE_CCU_INV_COLOR | A840_CACHE_UCHE_INV,
                true, true);
        } else {
            (void)a840_rt_cb_encode_barrier(
                _native, A840_RT_CACHE_UCHE_CLEAN | A840_CACHE_UCHE_INV,
                true, true);
        }
    } @finally {
        _isInternalRotate = NO;
    }
}

- (void)encodePendingRotatedSurfaceLoadsForPass:(MTLRenderPassDescriptor *)descriptor
{
    if (_isInternalRotate || _isInternalYcbcrConvert || !descriptor) return;
    NSMutableArray<A840MTLTexture *> *loads = nil;
    for (NSUInteger i = 0u; i < 8u; ++i) {
        MTLRenderPassColorAttachmentDescriptor *att = descriptor.colorAttachments[i];
        if (!att || !att.texture || ![(id)att.texture isKindOfClass:A840MTLTexture.class]) continue;
        A840MTLTexture *t = (A840MTLTexture *)att.texture;
        while (t.parentTexture && [(id)t.parentTexture isKindOfClass:A840MTLTexture.class]) {
            t = (A840MTLTexture *)t.parentTexture;
        }
        if (!t.isRotatedSurface) continue;
        if (att.loadAction == MTLLoadActionLoad && t.rotatedGpuDirtyFromSurface) {
            if (!loads) loads = [NSMutableArray arrayWithCapacity:2u];
            if ([loads indexOfObjectIdenticalTo:t] == NSNotFound) [loads addObject:t];
            t.rotatedGpuDirtyFromSurface = NO;
        } else {
            t.rotatedGpuDirtyFromSurface = NO;
        }
    }
    if (loads && loads.count > 0u) {
        [self flushParkedRenderEncoder];
        [self encodeRotatedSurfaceList:loads intoLogical:YES];
    }
}

- (void)encodePendingRotatedSurfaceFlushes
{
    if (_isInternalRotate || _isInternalYcbcrConvert || !_writtenResources || _writtenResources.count == 0u) return;
    NSMutableArray<A840MTLTexture *> *flushes = nil;
    for (id<MTLResource> res in _writtenResources) {
        if (![(id)res isKindOfClass:A840MTLTexture.class]) continue;
        A840MTLTexture *t = (A840MTLTexture *)res;
        while (t.parentTexture && [(id)t.parentTexture isKindOfClass:A840MTLTexture.class]) {
            t = (A840MTLTexture *)t.parentTexture;
        }
        if (!t.isRotatedSurface) continue;
        t.rotatedGpuDirtyFromSurface = NO;
        if (!flushes) flushes = [NSMutableArray arrayWithCapacity:2u];
        if ([flushes indexOfObjectIdenticalTo:t] == NSNotFound) [flushes addObject:t];
    }
    if (flushes && flushes.count > 0u) {
        [self encodeRotatedSurfaceList:flushes intoLogical:NO];
    }
}

- (void)dispatchPendingRotatedSurfaceReads
{
    if (_isInternalRotate || _isInternalYcbcrConvert || !_resources || _resources.count == 0u || !_owner || !_queue) return;
    NSMutableArray<A840MTLTexture *> *loads = nil;
    [_changed lock];
    for (id<MTLResource> res in _resources) {
        if (![(id)res isKindOfClass:A840MTLTexture.class]) continue;
        A840MTLTexture *t = (A840MTLTexture *)res;
        while (t.parentTexture && [(id)t.parentTexture isKindOfClass:A840MTLTexture.class]) {
            t = (A840MTLTexture *)t.parentTexture;
        }
        if (!t.isRotatedSurface || !t.rotatedGpuDirtyFromSurface) continue;
        if (!loads) loads = [NSMutableArray arrayWithCapacity:2u];
        if ([loads indexOfObjectIdenticalTo:t] == NSNotFound) [loads addObject:t];
        t.rotatedGpuDirtyFromSurface = NO;
    }
    [_changed unlock];
    if (!loads || loads.count == 0u) return;
    [self flushImportedHostMemoryWrittenOnly:NO];
    A840MTLCommandBuffer *rcb = [[A840MTLCommandBuffer alloc] initWithQueue:_queue];
    if (!rcb) return;
    [rcb encodeRotatedSurfaceList:loads intoLogical:YES];
    rcb.isInternalYcbcrConvert = YES;
    [rcb commitSyncSubmitOnly];
}

- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)descriptor
{
    if (!descriptor) { [self flushParkedRenderEncoder]; return nil; }
    [self encodePendingRotatedSurfaceLoadsForPass:descriptor];
    if (__builtin_expect(a840diag::isMapKitProcess(), 0)) _mkRpCount++;
    return [[A840MTLRenderEncoder alloc] initWithCommand:self pass:descriptor];
}

- (void)enqueue
{
    BOOL reserved = NO;
    [_changed lock];
    if (_status == MTLCommandBufferStatusNotEnqueued) {
        _status = MTLCommandBufferStatusEnqueued;
        reserved = YES;
    }
    [_changed unlock];
    if (reserved) [_queue reserve:self];
}
- (void)commit
{
    [self flushParkedRenderEncoder];
    [self encodePendingRotatedSurfaceFlushes];
    BOOL shouldSubmit = NO;
    [_changed lock];
    if (_status < MTLCommandBufferStatusCommitted) {
        if (_activeEncoder && !_recordingError)
            _recordingError = a840_metal_error(A840_RT_STATE_ERROR, @"Active command encoder at commit");
        _status = MTLCommandBufferStatusCommitted;
        shouldSubmit = YES;
    }
    [_changed unlock];
    if (shouldSubmit) {
        a840InitInFlightTracking();
        [gInFlightLock lock];
        [gInFlightBuffers addObject:self];
        [gInFlightLock unlock];
        [_queue ready:self];
    }
}

- (BOOL)referencesResource:(id<MTLResource>)target surfaceId:(uint32_t)targetSurfId boHandle:(uint64_t)targetBo
{
    BOOL found = NO;
    [_changed lock];
    if ([_resources containsObject:target]) {
        found = YES;
    } else if (targetSurfId != 0u || targetBo != 0u) {
        for (id<MTLResource> res in _resources) {
            if (targetSurfId != 0u && a840ResourceSurfaceId(res) == targetSurfId) {
                found = YES;
                break;
            }
            if (targetBo != 0u && a840ResourceBoHandle(res) == targetBo) {
                found = YES;
                break;
            }
        }
    }
    [_changed unlock];
    return found;
}

+ (void)waitForInFlightResource:(id<MTLResource>)resource
{
    if (!resource || gInCompletionCallback) return;
    a840InitInFlightTracking();
    const uint32_t surfId = a840ResourceSurfaceId(resource);
    const uint64_t boHandle = a840ResourceBoHandle(resource);
    NSMutableArray<A840MTLCommandBuffer *> *snapshot = nil;
    [gInFlightLock lock];
    if (gInFlightBuffers.count > 0u) {
        snapshot = [NSMutableArray arrayWithCapacity:gInFlightBuffers.count];
        for (A840MTLCommandBuffer *cb in gInFlightBuffers) {
            [snapshot addObject:cb];
        }
    }
    [gInFlightLock unlock];
    for (A840MTLCommandBuffer *cb in snapshot) {
        if ([cb referencesResource:resource surfaceId:surfId boHandle:boHandle]) {
            [cb waitUntilCompleted];
        }
    }
}

- (void)publishScheduled
{
    NSArray<MTLCommandBufferHandler> *handlers = nil;
    [_changed lock];
    if (!_scheduled) {
        _scheduled = YES;
        if (_status < MTLCommandBufferStatusScheduled) _status = MTLCommandBufferStatusScheduled;
        struct timespec ts{};
        if (clock_gettime(CLOCK_UPTIME_RAW, &ts) == 0) {
            const double now = (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
            if (_kernelStartTime == 0.0) _kernelStartTime = now;
            if (_gpuStartTime == 0.0) _gpuStartTime = now;
        }
        handlers = [_scheduledHandlers copy];
        [_scheduledHandlers removeAllObjects];
        [_changed broadcast];
    }
    [_changed unlock];
    if (handlers.count) {
        [_queue dispatchCallbackBlock:^{
            const bool prev = gInCompletionCallback;
            gInCompletionCallback = true;
            @try {
                for (MTLCommandBufferHandler handler in handlers) handler(self);
            } @finally {
                gInCompletionCallback = prev;
            }
        }];
    }
}
- (void)publishCompletion:(NSError *)error
{
    [_changed lock];
    _error = error;
    _status = error ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted;
    struct timespec ts{};
    if (clock_gettime(CLOCK_UPTIME_RAW, &ts) == 0) {
        const double now = (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
        if (_kernelStartTime == 0.0) _kernelStartTime = now;
        if (_gpuStartTime == 0.0) _gpuStartTime = now;
        _kernelEndTime = now;
        _gpuEndTime = now;
    }
    NSArray<MTLCommandBufferHandler> *scheduled = (_scheduled || !_scheduledHandlers.count) ? nil : [_scheduledHandlers copy];
    NSArray<MTLCommandBufferHandler> *completed = _completedHandlers.count ? [_completedHandlers copy] : nil;
    [_scheduledHandlers removeAllObjects];
    [_completedHandlers removeAllObjects];
    _scheduled = YES;
    if (scheduled.count == 0u && completed.count == 0u) {
        /* Zero-hop fast path: avoid waking _callbackQueue when there are no handlers. */
        _callbacksDone = YES;
        [_changed broadcast];
        [_changed unlock];
    } else {
        [_queue dispatchCallbackBlock:^{
            const bool prev = gInCompletionCallback;
            gInCompletionCallback = true;
            @try {
                for (MTLCommandBufferHandler handler in scheduled) handler(self);
                for (MTLCommandBufferHandler handler in completed) handler(self);
            } @finally {
                gInCompletionCallback = prev;
                [self->_changed lock];
                self->_callbacksDone = YES;
                [self->_changed broadcast];
                [self->_changed unlock];
            }
        }];
        [_changed broadcast];
        [_changed unlock];
    }
    a840InitInFlightTracking();
    [gInFlightLock lock];
    [gInFlightBuffers removeObject:self];
    [gInFlightLock unlock];
}
- (void)addScheduledHandler:(MTLCommandBufferHandler)handler
{
    if (!handler) return;
    [_changed lock];
    if (_scheduled) { [_queue dispatchCallbackBlock:^{ const bool p = gInCompletionCallback; gInCompletionCallback = true; @try { handler(self); } @finally { gInCompletionCallback = p; } }]; }
    else if (_status < MTLCommandBufferStatusCompleted) {
        if (!_scheduledHandlers) _scheduledHandlers = [NSMutableArray new];
        [_scheduledHandlers addObject:[handler copy]];
    }
    [_changed unlock];
}
- (void)addCompletedHandler:(MTLCommandBufferHandler)handler
{
    if (!handler) return;
    [_changed lock];
    if (_status >= MTLCommandBufferStatusCompleted) {
        [_queue dispatchCallbackBlock:^{ const bool p = gInCompletionCallback; gInCompletionCallback = true; @try { handler(self); } @finally { gInCompletionCallback = p; } }];
    }
    else {
        if (!_completedHandlers) _completedHandlers = [NSMutableArray new];
        [_completedHandlers addObject:[handler copy]];
    }
    [_changed unlock];
}
- (void)waitUntilScheduled
{
    [_changed lock];
    while (_status < MTLCommandBufferStatusScheduled) [_changed wait];
    [_changed unlock];
}
- (CFTimeInterval)kernelStartTime { return _kernelStartTime; }
- (CFTimeInterval)kernelEndTime { return _kernelEndTime; }
- (CFTimeInterval)GPUStartTime { return _gpuStartTime; }
- (CFTimeInterval)GPUEndTime { return _gpuEndTime; }
- (uint64_t)protectionOptions { return _protectionOptions; }
- (void)setProtectionOptions:(uint64_t)options { _protectionOptions = options; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)encodeCacheHintTag:(uint64_t)tag resourceGroups:(const id __unsafe_unretained [])groups count:(NSUInteger)count
{
    (void)tag; (void)groups; (void)count;
}
- (void)encodeCacheHintFinalize:(uint64_t)tag resourceGroups:(const id __unsafe_unretained [])groups count:(NSUInteger)count
{
    (void)tag; (void)groups; (void)count;
}
- (void)setResponsibleTaskIDs:(const uint32_t *)ids count:(unsigned int)count
{
    (void)ids; (void)count;
}
- (void)commitAndWaitUntilSubmitted
{
    [self commit];
    [self waitUntilScheduled];
}
A840_SAFE_UNRECOGNIZED_FALLBACK
- (void)doesNotRecognizeSelector:(SEL)selector
{
    a840diag::recordMissingSelector("A840MTLCommandBuffer", sel_getName(selector));
    [super doesNotRecognizeSelector:selector];
}
- (void)waitUntilCompleted
{
    const BOOL insideHandler = [_owner isCallbackThread] || (gInCompletionCallback ? YES : NO);
    [_changed lock];
    while (_status < MTLCommandBufferStatusCompleted || (!_callbacksDone && !insideHandler)) [_changed wait];
    [_changed unlock];
}

- (void)waitForPendingEvents
{
    NSArray<A840PendingSignalOp *> *waits = nil;
    [_changed lock];
    if (_waitOps.count > 0u) waits = [_waitOps copy];
    [_changed unlock];
    if (!waits.count) return;

    struct timespec startTs{};
    (void)clock_gettime(CLOCK_MONOTONIC, &startTs);
    const uint64_t startNs = static_cast<uint64_t>(startTs.tv_sec) * UINT64_C(1000000000) +
                             static_cast<uint64_t>(startTs.tv_nsec);
    static constexpr uint64_t kMaxWaitNs = UINT64_C(2000000000); /* 2s safety bound */

    for (A840PendingSignalOp *op in waits) {
        useconds_t sleepUs = 50u;
        for (;;) {
            uint64_t cur = 0u;
            bool satisfied = true;
            if ([(id)op.event isKindOfClass:A840MTLEvent.class]) {
                if (_owner.systemFrontend &&
                    a840_sys_event_query(_owner.systemFrontend, ((A840MTLEvent *)op.event).eventHandle, &cur, nullptr, nullptr) == A840_SYS_OK) {
                    satisfied = (cur >= op.value);
                }
            } else if ([(id)op.event respondsToSelector:@selector(signaledValue)]) {
                cur = [(id<MTLSharedEvent>)op.event signaledValue];
                satisfied = (cur >= op.value);
            }
            if (satisfied) break;
            struct timespec nowTs{};
            (void)clock_gettime(CLOCK_MONOTONIC, &nowTs);
            const uint64_t nowNs = static_cast<uint64_t>(nowTs.tv_sec) * UINT64_C(1000000000) +
                                   static_cast<uint64_t>(nowTs.tv_nsec);
            if (nowNs >= startNs && (nowNs - startNs) >= kMaxWaitNs) break;
            usleep(sleepUs);
            if (sleepUs < 500u) sleepUs *= 2u;
        }
    }
}

- (void)flushImportedHostMemoryWrittenOnly:(BOOL)writtenOnly
{
    /* NativeAdreno ABI maps RW-imported IOSurfaces and host no-copy buffers non-cacheable
     * on the GPU while keeping the caller's cacheable CPU mapping. Clean CPU D-cache lines
     * for all bound resources before submission (so GPU sees CPU/CoreGraphics pixels), and
     * clean+invalidate ONLY GPU-written resources after completion (skipping read-only
     * imported icons/glyphs and the 12.6 MB scanout source buffer). */
    std::vector<std::pair<uintptr_t, size_t>> ranges;
    [_changed lock];
    NSMutableOrderedSet<id<MTLResource>> *set = writtenOnly ? _writtenResources : _resources;
    ranges.reserve(set.count);
    for (id<MTLResource> res in set) {
        if ([(id)res isKindOfClass:A840MTLTexture.class]) {
            for (A840MTLTexture *t = (A840MTLTexture *)res; t; t = [(id)t.parentTexture isKindOfClass:A840MTLTexture.class] ? (A840MTLTexture *)t.parentTexture : nil) {
                if (t.iosurface) {
                    const uintptr_t base = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddress(t.iosurface));
                    const size_t bytes = IOSurfaceGetAllocSize(t.iosurface);
                    if (base && bytes) ranges.emplace_back(base, bytes);
                }
                id<MTLBuffer> backing = t.buffer;
                if ([(id)backing isKindOfClass:A840MTLBuffer.class]) {
                    A840MTLBuffer *bb = (A840MTLBuffer *)backing;
                    if (bb.noCopyPointer && bb.length && bb.cpuCacheMode == MTLCPUCacheModeDefaultCache) {
                        ranges.emplace_back(reinterpret_cast<uintptr_t>(bb.noCopyPointer), (size_t)bb.length);
                    }
                }
            }
        } else if ([(id)res isKindOfClass:A840MTLBuffer.class]) {
            A840MTLBuffer *buf = (A840MTLBuffer *)res;
            if (buf.noCopyPointer && buf.length && buf.cpuCacheMode == MTLCPUCacheModeDefaultCache) {
                ranges.emplace_back(reinterpret_cast<uintptr_t>(buf.noCopyPointer), (size_t)buf.length);
            }
        }
    }
    [_changed unlock];
    if (ranges.empty()) return;
    std::sort(ranges.begin(), ranges.end());
    const auto last = std::unique(ranges.begin(), ranges.end());
    for (auto it = ranges.begin(); it != last; ++it) {
        sys_dcache_flush(reinterpret_cast<void *>(it->first), it->second);
    }
}

- (BOOL)hasWaitOps
{
    [_changed lock];
    const BOOL has = (_waitOps.count > 0u);
    [_changed unlock];
    return has;
}

- (void)releaseCommandSurfaces
{
    for (id<MTLResource> res in _resources) {
        if ([(id)res isKindOfClass:A840MTLAllocation.class]) {
            [(A840MTLAllocation *)res releaseInFlightUse];
        }
        if ([(id)res isKindOfClass:A840MTLTexture.class]) {
            A840MTLTexture *tex = (A840MTLTexture *)res;
            if (tex.surfaceHandle != A840_SYS_INVALID_HANDLE && _owner.systemFrontend) {
                (void)a840_sys_surface_decrement_use(_owner.systemFrontend, tex.surfaceHandle);
            }
        }
    }
    std::vector<IOSurfaceRef> surfacesToRelease;
    [_changed lock];
    surfacesToRelease.swap(_usedIOSurfaces);
    if (_wkGlSurface) {
        CFRelease(_wkGlSurface);
        _wkGlSurface = nullptr;
    }
    [_changed unlock];
    for (IOSurfaceRef surf : surfacesToRelease) {
        IOSurfaceDecrementUseCount(surf);
        CFRelease(surf);
    }
    [_resources removeAllObjects];
    [_writtenResources removeAllObjects];
    [_heaps removeAllObjects];
    [_waitOps removeAllObjects];
    [_signalOps removeAllObjects];
    [_drawables removeAllObjects];
}

- (void)signalPendingEvents
{
    /* NativeMetal PR #8: ALWAYS signal encoded MTLEvent / MTLSharedEvent even on CB failure
     * so waiters (WebKit GPU process, SpringBoard, CoreAnimation) never deadlock until watchdog kill. */
    for (A840PendingSignalOp *op in _signalOps) {
        if ([(id)op.event isKindOfClass:A840MTLEvent.class]) {
            if (_owner.systemFrontend) {
                (void)a840_sys_event_signal(_owner.systemFrontend, ((A840MTLEvent *)op.event).eventHandle, op.value);
            }
        } else if ([(id)op.event respondsToSelector:@selector(setSignaledValue:)]) {
            [(id<MTLSharedEvent>)op.event setSignaledValue:op.value];
        }
    }
}

- (void)recordYcbcrInputTexture:(id<MTLTexture>)texture
{
    if (_isInternalYcbcrConvert || !texture) return;
    if (![(id)texture isKindOfClass:A840MTLTexture.class]) return;
    A840MTLTexture *t = (A840MTLTexture *)texture;
    while (t.parentTexture && [(id)t.parentTexture isKindOfClass:A840MTLTexture.class]) {
        t = (A840MTLTexture *)t.parentTexture;
    }
    if (!t.isYcbcr2Plane || !t.isYcbcrGpuBacked) return;
    if (!_ycbcrInputs) _ycbcrInputs = [NSMutableArray arrayWithCapacity:2u];
    if ([_ycbcrInputs indexOfObjectIdenticalTo:t] == NSNotFound) {
        [_ycbcrInputs addObject:t];
    }
}

- (void)commitSyncSubmitOnly
{
    [self flushParkedRenderEncoder];
    BOOL shouldSubmit = NO;
    [_changed lock];
    if (_status < MTLCommandBufferStatusCommitted) {
        if (_activeEncoder && !_recordingError)
            _recordingError = a840_metal_error(A840_RT_STATE_ERROR, @"Active command encoder at commit");
        _status = MTLCommandBufferStatusCommitted;
        shouldSubmit = YES;
    }
    [_changed unlock];
    if (!shouldSubmit) return;
    if (_recordingError) {
        [self signalPendingEvents];
        [self releaseCommandSurfaces];
        [self publishCompletion:_recordingError];
        return;
    }
    A840RtStatus status = A840_RT_OK;
    A840RtWaitInfo waitInfo{};
    pthread_mutex_t *sLock = [_queue submitLockPtr];
    if (sLock) (void)pthread_mutex_lock(sLock);
    status = a840_rt_cb_used_dwords(_native) ? A840_RT_OK :
        a840_rt_cb_encode_barrier(_native, 0, false, true);
    if (status == A840_RT_OK) status = a840_rt_cb_commit(_native);
    if (status == A840_RT_OK) status = a840_rt_cb_get_wait_info(_native, &waitInfo);
    if (status == A840_RT_OK && _queue) {
        [self publishScheduled];
        [_queue dispatchRetireBlock:^{
            @autoreleasepool {
                [self finishRetireWithWaitInfo:waitInfo];
            }
        }];
    }
    if (sLock) (void)pthread_mutex_unlock(sLock);
    if (status != A840_RT_OK) {
        a840diag::reportWkFault("sync", static_cast<int>(status),
                                static_cast<uint32_t>(a840_rt_cb_used_dwords(_native)));
        [self signalPendingEvents];
        [self releaseCommandSurfaces];
        [self publishCompletion:a840_metal_error(status, @"YCbCr compute submission failed")];
    }
}

- (void)dispatchPendingYcbcrConversions
{
    if (_isInternalYcbcrConvert || !_ycbcrInputs || _ycbcrInputs.count == 0u || !_owner || !_queue) return;
    id ycbcrPlan = nil;
    A840RtComputePipelineDesc ycbcrDesc{};
    if (![_owner ensureYcbcrComputePlan:&ycbcrPlan descriptor:&ycbcrDesc]) return;
    A840MTLComputePipelineState *pso = [[A840MTLComputePipelineState alloc]
        initWithOwner:_owner function:nil descriptor:&ycbcrDesc plan:ycbcrPlan];
    if (!pso) return;

    A840MTLCommandBuffer *ycb = nil;
    id<MTLComputeCommandEncoder> enc = nil;
    for (A840MTLTexture *tex in _ycbcrInputs) {
        A840YcbcrGpuParams params{};
        if (![tex claimYcbcrGpuConvertParams:&params]) continue;
        A840RtBuffer *srcRt = tex.surfaceBoBox ? tex.surfaceBoBox.native : nullptr;
        if (!srcRt) continue;
        a840_rt_buffer_retain(srcRt);
        A840MTLBuffer *srcBuf = [[A840MTLBuffer alloc] initWithOwner:_owner
                                                              native:srcRt
                                                             options:MTLResourceStorageModeShared];
        if (!srcBuf) {
            a840_rt_buffer_release(srcRt);
            continue;
        }
        if (!ycb) {
            ycb = [[A840MTLCommandBuffer alloc] initWithQueue:_queue];
            if (!ycb) break;
            ycb.isInternalYcbcrConvert = YES;
            enc = [ycb computeCommandEncoder];
            if (!enc) { ycb = nil; break; }
            [enc setComputePipelineState:pso];
        }
        [enc setBuffer:srcBuf offset:0u atIndex:0u];
        [enc setBytes:&params length:sizeof(params) atIndex:1u];
        [enc setTexture:tex atIndex:0u];
        const NSUInteger gx = ((NSUInteger)params.width + 15u) / 16u;
        const NSUInteger gy = ((NSUInteger)params.height + 15u) / 16u;
        [enc dispatchThreadgroups:MTLSizeMake(gx, gy, 1u)
            threadsPerThreadgroup:MTLSizeMake(16u, 16u, 1u)];
    }
    if (enc) [enc endEncoding];
    if (ycb) [ycb commitSyncSubmitOnly];
}

- (void)flushWrittenRowShadows
{
    for (id<MTLResource> res in _writtenResources) {
        if ([(id)res isKindOfClass:A840MTLTexture.class]) {
            [(A840MTLTexture *)res flushRowShadowToSurfaceIfNeeded];
        }
    }
}

- (void)finishRetireWithWaitInfo:(A840RtWaitInfo)waitInfo
{
    NSError *error = nil;
    @try {
        A840RtStatus status = A840_RT_OK;
        /* Wait on GPU fence completely OUTSIDE device/submit locks so
         * subsequent CBs on this queue AND other queues submit with zero bubble. */
        if (!waitInfo.already_completed) {
            uint64_t ticks = 0u;
            const A840TransportStatus tst = waitInfo.transport.ops->fence_wait(
                waitInfo.transport.ctx, waitInfo.queue_handle, waitInfo.submit_fence,
                fenceWaitNanoseconds, &ticks);
            if (tst == A840_TRANSPORT_TIMEOUT) status = A840_RT_TIMEOUT;
            else if (tst != A840_TRANSPORT_OK) status = A840_RT_TRANSPORT_ERROR;
            else status = a840_rt_cb_complete_waited(_native);
        }
        [self flushImportedHostMemoryWrittenOnly:YES];
        if (status == A840_RT_OK) {
            [self flushWrittenRowShadows];
        }
        [A840MTLTexture bumpYcbcrCommitEpoch];
        [self signalPendingEvents];
        if (status != A840_RT_OK) {
            a840diag::reportWkFault("wait", static_cast<int>(status),
                                    static_cast<uint32_t>(a840_rt_cb_used_dwords(_native)));
            error = a840_metal_error(status, @"Raw command buffer wait failed");
        } else {
            a840diag::noteWkCbDone(static_cast<uint32_t>(a840_rt_cb_used_dwords(_native)));
            if (_wkGlSurface) {
                IOSurfaceRef s = _wkGlSurface;
                _wkGlSurface = nullptr;
                if (IOSurfaceLock(s, kIOSurfaceLockReadOnly, nullptr) == 0) {
                    const uint8_t *base = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(s));
                    const size_t bpr = IOSurfaceGetBytesPerRow(s);
                    const size_t allocSz = IOSurfaceGetAllocSize(s);
                    const size_t bpe = IOSurfaceGetBytesPerElement(s);
                    if (base && bpe == 4u && _wkGlW > 0u && _wkGlH > 0u &&
                        bpr >= (size_t)_wkGlW * 4u && allocSz >= bpr * (size_t)_wkGlH) {
                        uint32_t p0 = 0u, p1 = 0u, p2 = 0u;
                        std::memcpy(&p0, base, 4u);
                        std::memcpy(&p1, base + ((size_t)(_wkGlH / 4u) * bpr) + ((size_t)(_wkGlW / 4u) * 4u), 4u);
                        std::memcpy(&p2, base + ((size_t)(_wkGlH / 2u) * bpr) + ((size_t)(_wkGlW / 2u) * 4u), 4u);
                        a840diag::noteWkGlPixel(_wkGlW, _wkGlH, _wkGlFmt, _wkGlRes ? true : false,
                                                _wkGlGmem ? true : false, _wkGlDraws, p0, p1, p2, _wkGlPipe);
                    }
                    (void)IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, nullptr);
                }
                CFRelease(s);
            }
            for (id<MTLDrawable> drawable in _drawables) {
                [drawable present];
            }
        }
    } @catch (NSException *failure) {
        [self signalPendingEvents];
        error = a840_metal_error(A840_RT_STATE_ERROR, failure.reason ?: @"Metal adapter exception");
    }
    [self releaseCommandSurfaces];
    [self publishCompletion:error];
}

- (void)executePipelinedOnQueue:(A840MTLCommandQueue *)queue
                     submitLock:(pthread_mutex_t *)submitLock
                     waitEvents:(BOOL)waitEvents
{
    NSError *error = _recordingError;
    if (error) {
        [self signalPendingEvents];
        [self releaseCommandSurfaces];
        [self publishCompletion:error];
        return;
    }
    @try {
        if (waitEvents) [self waitForPendingEvents];
        [self dispatchPendingYcbcrConversions];
        [self dispatchPendingRotatedSurfaceReads];
        [self flushImportedHostMemoryWrittenOnly:NO];
        A840RtStatus status = A840_RT_OK;
        uint64_t fence = 0u;
        A840RtWaitInfo waitInfo{};
        const bool isMk = __builtin_expect(a840diag::isMapKitProcess(), 0);
        const uint32_t mkUsedDw = isMk ? static_cast<uint32_t>(a840_rt_cb_used_dwords(_native)) : 0u;
        if (submitLock) (void)pthread_mutex_lock(submitLock);
        status = a840_rt_cb_used_dwords(_native) ? A840_RT_OK :
            a840_rt_cb_encode_barrier(_native, 0, false, true);
        if (status == A840_RT_OK && __builtin_expect(a840diag::isWebKitGpuProcess(), 0)) {
            const uint32_t *ib = a840_rt_cb_words(_native);
            const size_t nDw = a840_rt_cb_used_dwords(_native);
            if (ib && nDw > 0u) {
                static std::atomic<uint32_t> sWkIb0Logs{0u};
                auto reportBadVa = [&](uint32_t kind, uint32_t regOrOp, uint64_t va, size_t pos) {
                    if (va >= UINT64_C(0x100000000)) return;
                    if (sWkIb0Logs.fetch_add(1u, std::memory_order_relaxed) < 16u) {
                        char msg[128] = {};
                        std::snprintf(msg, sizeof(msg), "A840WK_IB0 k=%u r=%x va=%llx dw=%zu/%zu",
                                      kind, regOrOp, (unsigned long long)va, pos, nDw);
                        a840diag::reportText(msg);
                    }
                };
                uint32_t vsPvtP = 0u, psPvtP = 0u, csPvtP = 0u, depthInfo = 0u, mrt0Info = 0u;
                size_t p = 0u;
                while (p < nDw) {
                    const uint32_t hdr = ib[p];
                    const uint32_t ptype = hdr >> 28u;
                    if (ptype == 4u) {
                        const uint32_t cnt = hdr & 0x7fu;
                        const uint32_t reg = (hdr >> 8u) & 0x3ffffu;
                        if (p + 1u + cnt > nDw) break;
                        const uint32_t *w = ib + p + 1u;
                        for (uint32_t k = 0u; k < cnt; ++k) {
                            const uint32_t r = reg + k;
                            if (r == A840_REG_SP_VS_PVT_MEM_PARAM) vsPvtP = w[k];
                            else if (r == A840_REG_SP_PS_PVT_MEM_PARAM) psPvtP = w[k];
                            else if (r == A840_REG_SP_CS_PVT_MEM_PARAM) csPvtP = w[k];
                            else if (r == A840_REG_RB_DEPTH_BUFFER_INFO) depthInfo = w[k];
                            else if (r == A840_REG_RB_MRT_0_BUF_INFO) mrt0Info = w[k];
                            if (k + 1u < cnt) {
                                const uint64_t va = (static_cast<uint64_t>(w[k + 1u] & 0x1ffffu) << 32u) | w[k];
                                if (r == A840_REG_SP_VS_BASE || r == A840_REG_SP_PS_BASE || r == A840_REG_SP_CS_BASE ||
                                    r == A840_REG_RB_A2D_DEST_BUFFER_BASE || r == A840_REG_TPL1_A2D_SRC_TEXTURE_BASE ||
                                    r == A840_REG_TPL1_GFX_BORDER_COLOR_BASE || r == A840_REG_RB_RESOLVE_SYSTEM_BUFFER_BASE) {
                                    reportBadVa(4u, r, va, p + 1u + k);
                                } else if (r >= A840_REG_SP_GFX_BINDLESS_BASE_0_DESCRIPTOR &&
                                           r < A840_REG_SP_GFX_BINDLESS_BASE_0_DESCRIPTOR + 16u &&
                                           ((r - A840_REG_SP_GFX_BINDLESS_BASE_0_DESCRIPTOR) & 1u) == 0u) {
                                    reportBadVa(4u, r, va & ~UINT64_C(3), p + 1u + k);
                                } else if (r >= A840_REG_VFD_VERTEX_BUFFER_0_BASE &&
                                           r < A840_REG_VFD_VERTEX_BUFFER_0_BASE + 128u &&
                                           ((r - A840_REG_VFD_VERTEX_BUFFER_0_BASE) & 3u) == 0u) {
                                    reportBadVa(4u, r, va, p + 1u + k);
                                } else if ((r == A840_REG_SP_VS_PVT_MEM_BASE && vsPvtP != 0u) ||
                                           (r == A840_REG_SP_PS_PVT_MEM_BASE && psPvtP != 0u) ||
                                           (r == A840_REG_SP_CS_PVT_MEM_BASE && csPvtP != 0u)) {
                                    reportBadVa(4u, r, va, p + 1u + k);
                                } else if (r == A840_REG_RB_DEPTH_BUFFER_BASE && (depthInfo & 0x7u) != 0u) {
                                    reportBadVa(4u, r, va, p + 1u + k);
                                } else if (r == A840_REG_RB_MRT_0_BASE && (mrt0Info & 0xffu) != 0u) {
                                    reportBadVa(4u, r, va, p + 1u + k);
                                }
                            }
                        }
                        p += 1u + cnt;
                    } else if (ptype == 7u) {
                        const uint32_t cnt = hdr & 0x7fffu;
                        const uint32_t op = (hdr >> 16u) & 0x7fu;
                        if (p + 1u + cnt > nDw) break;
                        const uint32_t *w = ib + p + 1u;
                        if ((op == A840_CP_LOAD_STATE6_GEOM || op == A840_CP_LOAD_STATE6_FRAG) && cnt == 5u) {
                            const uint32_t stType = (w[0] >> 16u) & 3u;
                            if (stType == 2u) {
                                const uint64_t va = (static_cast<uint64_t>(w[4] & 0x1ffffu) << 32u) | w[3];
                                reportBadVa(7u, op, va, p);
                            }
                        } else if (op == A840_CP_DRAW_INDX_OFFSET && cnt == 7u) {
                            const uint64_t va = (static_cast<uint64_t>(w[5] & 0x1ffffu) << 32u) | w[4];
                            reportBadVa(7u, op, va, p);
                        }
                        p += 1u + cnt;
                    } else {
                        break;
                    }
                }
            }
        }
        if (status == A840_RT_OK) status = a840_rt_cb_commit(_native);
        if (status == A840_RT_OK) {
            fence = a840_rt_cb_submit_fence(_native);
            status = a840_rt_cb_get_wait_info(_native, &waitInfo);
        }
        if (status == A840_RT_OK) {
            a840_hwtest_record_command_buffer((__bridge void *)self, A840_PRED_NONE);
            if (_hasPhase3Evidence) {
                (void)a840_hwtest_phase3_record_evidence((__bridge void *)self, &_phase3Evidence);
            }
            [self publishScheduled];
            if (_owner.processRole == A840_SYS_ROLE_RENDER_SERVER && _owner.scanoutBridge && _drawables.count > 0u) {
                [_owner.scanoutBridge notifyDisplayHandoffForSurface:1u
                                                             queueId:a840_rt_queue_handle(_queue.native)
                                                               fence:fence
                                                        earlyPromise:YES];
            }
            if (queue) {
                /* Enqueue retire BEFORE releasing submitLock so retire order strictly matches KMD FIFO,
                 * and AFTER publishScheduled/hwtest so Scheduled strictly precedes Completed. */
                [queue dispatchRetireBlock:^{
                    @autoreleasepool {
                        [self finishRetireWithWaitInfo:waitInfo];
                        if (isMk) {
                            static std::atomic<uint32_t> sMkCbDone{0u};
                            const uint32_t idx = sMkCbDone.fetch_add(1u, std::memory_order_relaxed);
                            if (idx < 6u) {
                                char msg[96] = {};
                                snprintf(msg, sizeof(msg), "A840MK_OK cb#%u dw=%u r%u d%u/%u %.12s",
                                         idx, mkUsedDw, self->_mkRpCount, self->_mkDrawCount,
                                         self->_mkIdxDrawCount, self->_mkLastPipe[0] ? self->_mkLastPipe : "-");
                                a840diag::reportText(msg);
                            }
                        }
                    }
                }];
            }
        }
        if (submitLock) (void)pthread_mutex_unlock(submitLock);
        if (status != A840_RT_OK) {
            a840diag::reportWkFault("sub", static_cast<int>(status),
                                    static_cast<uint32_t>(a840_rt_cb_used_dwords(_native)));
            [self signalPendingEvents];
            [self releaseCommandSurfaces];
            [self publishCompletion:a840_metal_error(status, @"Raw command buffer submission failed")];
            return;
        }
        if (!queue) {
            [self finishRetireWithWaitInfo:waitInfo];
        }
    } @catch (NSException *failure) {
        [self signalPendingEvents];
        [self releaseCommandSurfaces];
        [self publishCompletion:a840_metal_error(A840_RT_STATE_ERROR, failure.reason ?: @"Metal adapter exception")];
    }
}

- (void)commitAndWaitSync
{
    [self flushParkedRenderEncoder];
    [self encodePendingRotatedSurfaceFlushes];
    BOOL shouldSubmit = NO;
    [_changed lock];
    if (_status < MTLCommandBufferStatusCommitted) {
        if (_activeEncoder && !_recordingError)
            _recordingError = a840_metal_error(A840_RT_STATE_ERROR, @"Active command encoder at commit");
        _status = MTLCommandBufferStatusCommitted;
        shouldSubmit = YES;
    }
    [_changed unlock];
    if (!shouldSubmit) {
        [self waitUntilCompleted];
        return;
    }
    if (_recordingError) {
        [self signalPendingEvents];
        [self releaseCommandSurfaces];
        [self publishCompletion:_recordingError];
        return;
    }
    [self dispatchPendingYcbcrConversions];
    [self dispatchPendingRotatedSurfaceReads];
    [self flushImportedHostMemoryWrittenOnly:NO];
    A840RtStatus status = A840_RT_OK;
    A840RtWaitInfo waitInfo{};
    pthread_mutex_t *sLock = [_queue submitLockPtr];
    if (sLock) (void)pthread_mutex_lock(sLock);
    status = a840_rt_cb_used_dwords(_native) ? A840_RT_OK :
        a840_rt_cb_encode_barrier(_native, 0, false, true);
    if (status == A840_RT_OK) status = a840_rt_cb_commit(_native);
    if (status == A840_RT_OK) status = a840_rt_cb_get_wait_info(_native, &waitInfo);
    if (sLock) (void)pthread_mutex_unlock(sLock);
    if (status != A840_RT_OK) {
        a840diag::reportWkFault("sync", static_cast<int>(status),
                                static_cast<uint32_t>(a840_rt_cb_used_dwords(_native)));
        [self signalPendingEvents];
        [self releaseCommandSurfaces];
        [self publishCompletion:a840_metal_error(status, @"Raw command buffer submission failed")];
        return;
    }
    [self finishRetireWithWaitInfo:waitInfo];
}
@end
#pragma clang diagnostic pop
