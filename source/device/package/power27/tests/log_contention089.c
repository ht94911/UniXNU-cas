/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Real producer/logger thread serialization with the production queue. */
#define NP_HOST_LOG_THREADS 1
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>
#include "../platform/NezhaPowerLog.c"
static pthread_mutex_t event_lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t event=PTHREAD_COND_INITIALIZER;
static _Thread_local int producer;
static unsigned waiting,completed;
static char file_bytes[NP_POWER_LOG_LIMIT_BYTES];
struct test_node {unsigned valid;};
static struct test_node file_node={1};
static unsigned file_size,created;
void np_host_log_lock_wait(IOLock *lock){
 assert(lock==log_state.lock);
 if(!producer)return;
 assert(!pthread_mutex_lock(&event_lock));++waiting;
 assert(!pthread_cond_signal(&event));assert(!pthread_mutex_unlock(&event_lock));
}
static void *push_record(void *unused){
 (void)unused;producer=1;
 const char line[]="P1 id=1 first=1\n";
 assert(!np_power_log_push(line,sizeof(line)-1));
 assert(!pthread_mutex_lock(&event_lock));++completed;
 assert(!pthread_cond_signal(&event));assert(!pthread_mutex_unlock(&event_lock));return 0;
}
int vnode_open(const char *path,int flags,int mode,int unused,vnode_t *out,vfs_context_t context){
 (void)unused;(void)context;assert(mode==0600&&(flags&O_NOFOLLOW));assert(!strcmp(path,"/private/var/log/nezha-power-123456.log"));
 if(flags&O_EXCL){assert(!created);created=1;}else assert(created);
 *out=&file_node;return 0;
}
int vnode_getattr(vnode_t node,struct vnode_attr *out,vfs_context_t context){
 (void)context;assert(node==&file_node);out->va_data_size=file_size;out->va_uid=0;out->va_nlink=1;return 0;
}
int vnode_vtype(vnode_t node){assert(node==&file_node);return VREG;}
int vnode_close(vnode_t node,int flags,vfs_context_t context){(void)flags;(void)context;assert(node==&file_node);return 0;}
int vn_rdwr(int direction,vnode_t node,caddr_t bytes,int count,off_t offset,int space,int flags,void *cred,int *residual,void *proc){
 (void)offset;(void)space;(void)cred;(void)proc;assert(direction==UIO_WRITE&&node==&file_node&&(flags&IO_APPEND)&&(flags&IO_SYNC));
 /* Even exclusive file IO must leave the queue available to the producer. */
 assert(IOLockTryLock(log_state.lock));IOLockUnlock(log_state.lock);
 assert(count>0&&file_size+(unsigned)count<=sizeof(file_bytes));memcpy(file_bytes+file_size,bytes,(unsigned)count);file_size+=(unsigned)count;*residual=0;return 0;
}
void IOSleep(unsigned ms){(void)ms;assert(0&&"Stopped test drains its queued records without sleeping");}
int main(int argc,char **argv){
 assert(argc==2);assert(!np_power_log_start());
 /* The logger's memory-copy lock is held before the producer begins. Wait
  * for the producer to enter that exact lock, then release it. */
 IOLockLock(log_state.lock);pthread_t thread;
 assert(!pthread_create(&thread,0,push_record,0));assert(!pthread_mutex_lock(&event_lock));
 struct timespec until;assert(!clock_gettime(CLOCK_REALTIME,&until));until.tv_sec+=2;
 while(!waiting&&!completed){int error=pthread_cond_timedwait(&event,&event_lock,&until);assert(!error);}
 assert(waiting==1&&!completed);assert(!pthread_mutex_unlock(&event_lock));
 IOLockUnlock(log_state.lock);assert(!pthread_join(thread,0));
 assert(completed==1&&log_state.count==1&&!log_state.status.dropped);
 const char shutdown[]="S1 state=12 owned=0 pending_effect=0\n";
 assert(!np_power_log_push(shutdown,sizeof(shutdown)-1));np_power_log_stop();log_worker(0,0);
 NpPowerLogStatus status;assert(np_power_log_status(&status));
 assert(status.phase==4&&!status.error&&!status.dropped&&status.written==2);
 assert(strstr(file_bytes,"P1 id=1 first=1\nS1 state=12 owned=0 pending_effect=0\nEND_NEZHA_POWER_LOG_V1 records=2 dropped=0"));
 FILE *out=fopen(argv[1],"wb");assert(out);assert(fwrite(file_bytes,1,file_size,out)==file_size);assert(!fclose(out));
 puts("PASS089 real lock contention preserves producer record/order, unlocked VFS and shutdown footer");return 0;
}
