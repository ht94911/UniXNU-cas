// Model of the two XNU lock protocols, using the exact new helper bodies.
#include <atomic>
#include <barrier>
#include <cassert>
#include <cstring>
#include <future>
#include <mutex>
#include <thread>
using IORecursiveLock=std::recursive_mutex;
static IORecursiveLock *sKextLock;
static constexpr const char *kOSKextKernelIdentifier="__kernel__";
static std::atomic<unsigned> acquired{0},released{0};
static void IORecursiveLockLock(IORecursiveLock *l){l->lock();++acquired;}
static void IORecursiveLockUnlock(IORecursiveLock *l){++released;l->unlock();}
// INSERT_REAL_HELPERS
static std::mutex stalled;
struct Handle{void *token;};
static Handle *begin(const char *name,bool fail=false){
 void *token=unixnu_kernel_class_load_lock(name);
 stalled.lock();
 if(fail){stalled.unlock();unixnu_kernel_class_load_unlock(token);return nullptr;}
 return new Handle{token};
}
static void finish(Handle *h,bool error=false){
 if(!error && sKextLock){IORecursiveLockLock(sKextLock);IORecursiveLockUnlock(sKextLock);}
 void *token=h->token;delete h;stalled.unlock();unixnu_kernel_class_load_unlock(token);
}
int main(){
 IORecursiveLock lock;
 sKextLock=nullptr;
 auto early=begin(kOSKextKernelIdentifier);assert(early && !early->token);finish(early);assert(acquired==0 && released==0);
 auto transition=begin(kOSKextKernelIdentifier);sKextLock=&lock;finish(transition);assert(acquired==released);
 auto unknown=unixnu_kernel_class_load_lock("other.kext");assert(!unknown);
 assert(!unixnu_kernel_class_load_lock(nullptr));
 unsigned before=acquired;lock.lock();
 auto recursive=begin(kOSKextKernelIdentifier);assert(recursive->token==&lock);finish(recursive);
 std::atomic<bool> foreignGot{true};
 std::thread check([&]{bool ok=lock.try_lock();foreignGot=ok;if(ok)lock.unlock();});check.join();
 assert(!foreignGot && acquired==before+2 && acquired==released);lock.unlock();
 assert(!begin(kOSKextKernelIdentifier,true));assert(acquired==released);
 auto error=begin(kOSKextKernelIdentifier);finish(error,true);assert(acquired==released);
 auto other=begin("other.kext");assert(!other->token);finish(other);assert(acquired==released);
 // Original order: the manual caller owns stalled; loader owns kext.
 std::barrier held(2),attempted(2);std::atomic<bool> aBlocked{false},bBlocked{false};
 std::thread a([&]{stalled.lock();held.arrive_and_wait();bool ok=lock.try_lock();aBlocked=!ok;if(ok)lock.unlock();attempted.arrive_and_wait();stalled.unlock();});
 std::thread b([&]{lock.lock();held.arrive_and_wait();bool ok=stalled.try_lock();bBlocked=!ok;if(ok)stalled.unlock();attempted.arrive_and_wait();lock.unlock();});
 a.join();b.join();assert(aBlocked && bBlocked);
 // Corrected order: an existing loader can finish, then manual registration.
 std::promise<void> owns;auto owned=owns.get_future();std::atomic<bool> trying{false},finished{false};
 std::thread loader([&]{lock.lock();owns.set_value();while(!trying)std::this_thread::yield();stalled.lock();stalled.unlock();lock.unlock();});
 owned.wait();
 std::thread caller([&]{trying=true;auto h=begin(kOSKextKernelIdentifier);finish(h);finished=true;});
 loader.join();caller.join();assert(finished && acquired==released);
}
