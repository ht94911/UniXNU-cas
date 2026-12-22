/* SPDX-License-Identifier: MIT */
#include "NezhaCameraNativeDevice.h"
#include "NezhaCameraRearPreview.h"
#include "NezhaCameraAuxProfile.h"
#ifndef NZ_TEST_SLOTS
const uint8_t nz_aux_slots[3*NzAuxSlotBytes]={0};
#else
#include "NezhaRouteProtocol.h"
static unsigned route_case;
#endif
#include "NezhaCameraNativeCapture.h"
#include "NezhaCameraControl.h"
#include "userland/upstream/hakios/hakios.camera.h"
#include <kern/thread.h>
#include <sys/conf.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>

#include "NezhaCameraLightControl.h"
int nz_capture_light(struct proc *proc,const struct hakios_camera_command *c)
{ (void)proc;assert(nz_stream_light_valid(c));return 0; }
void nz_capture_light_close(struct proc *proc){(void)proc;}
static const struct cdevsw *methods;
static void (*queued_worker)(void *,wait_result_t);
static unsigned runs,stops;
static uint64_t ticks;
static bool stream_failure,copy_failure,restart_allowed=true;
static unsigned controls_taken;
static bool control_requested;
static bool expected_AF_readonly;
static unsigned copy_read_probes;
static bool frame_during_read;
static uint8_t *capture_raw;
static const struct NezhaCameraFrameConsumer *capture_consumer;
static const uint8_t *copy_source;
static unsigned copy_chunks,copy_service_calls;
static bool copy_service_failure;
bool nezha_camera_native_capture_service_copy(const uint8_t *source)
{
 assert(source==copy_source && copy_chunks%240);
 ++copy_service_calls;
 return !(copy_service_failure && copy_chunks==3);
}
void *nezha_camera_test_memcpy(void *destination,const void *source,size_t bytes)
{
 if(bytes==65536) {
  if(!copy_source)copy_source=source;
  assert(source==copy_source+(copy_chunks%240)*65536u);
  /* A reader entering while the production worker copies staging must
   * see no completed frame and must acquire the mutex without waiting
   * for the 15 MiB copy. Never expose the partially copied frame. */
  struct uio probe={NULL,sizeof(struct hakios_camera_frame)+15728640,0};
  assert(methods && methods->d_read(0,&probe,IO_NDELAY)==EAGAIN);
  if(copy_chunks%240==0)++copy_read_probes;
  ++copy_chunks;
 }
 return memcpy(destination,source,bytes);
}
extern bool nezha_camera_native_node(vnode_t);
int vnode_ischr(vnode_t n) {return n->character;}
int vnode_tag(vnode_t n) {return n->tag;}
dev_t vnode_specrdev(vnode_t n) {return n->device;}
volatile uint32_t native_source_storage_boot_state=4;
volatile unsigned nezha27_usb_reset_owner_ready=1;
volatile int nezha_touch_stage=7;
void IOSleep(unsigned ms) { assert(ms==50); }
void *IOMallocData(size_t bytes) { return calloc(1,bytes); }
void IOFreeData(void *p,size_t bytes) { (void)bytes;free(p); }
uint64_t mach_absolute_time(void) { return ticks+=1000000; }
void absolutetime_to_nanoseconds(uint64_t t,uint64_t *out) { *out=t; }
thread_t current_thread(void) { return NULL; }
void thread_set_thread_name(thread_t t,const char *name) { (void)t;assert(name); }
int kernel_thread_start(void (*fn)(void *,wait_result_t),void *p,thread_t *out)
{ assert(!p && !queued_worker);queued_worker=fn;*out=(void *)1;return 0; }
int kernel_thread_start_priority(void (*fn)(void *,wait_result_t),void *p,int priority,thread_t *out)
{ assert(priority==92);return kernel_thread_start(fn,p,out); }
void thread_deallocate(thread_t t) { assert(t==(void *)1); }
void thread_terminate_self(void) { }
int cdevsw_add(int wanted,const struct cdevsw *table) { assert(wanted==-1);methods=table;return 1; }
void *devfs_make_node(dev_t d,int type,uid_t uid,gid_t gid,int mode,const char *path,...)
{ (void)d;assert(type==1 && uid==501 && gid==501 && mode==0600 && (!strcmp(path,"nezha-camera") || !strcmp(path,"nezha-camera-front")));return (void *)1; }
void wakeup(void *p) { assert(p); }
int msleep(void *channel,lck_mtx_t *lock,int flags,const char *name,const struct timespec *wait)
{
 (void)channel;(void)flags;(void)name;(void)wait;
 pthread_mutex_unlock(lock);
 if (queued_worker) {void (*fn)(void *,wait_result_t)=queued_worker;queued_worker=NULL;fn(NULL,0);}
 pthread_mutex_lock(lock);return EWOULDBLOCK;
}
user_ssize_t uio_resid(struct uio *uio) { return (user_ssize_t)(uio->capacity-uio->offset); }
int uiomove(caddr_t source,int bytes,struct uio *uio)
{
 if (copy_failure) return EFAULT;
 assert(bytes>0 && (size_t)bytes<=uio->capacity-uio->offset);
 if (bytes==15728640 && frame_during_read) {
  frame_during_read=false;
  struct NezhaCameraRaw10Layout layout={4096,3072,5120,5120,15728640};
  const unsigned copies=copy_read_probes;
  assert(capture_consumer->deliver(NULL,&layout,capture_raw,layout.frame_bytes,79,6));
  assert(copy_read_probes==copies); /* active uiomove owns staging */
 }
 memcpy(uio->bytes+uio->offset,source,(size_t)bytes);uio->offset+=(size_t)bytes;return 0;
}
bool nezha_camera_profile_open(const uint8_t *bytes,size_t capacity,struct NezhaCameraProfile *p)
{ assert(bytes && capacity==NezhaCameraProfileCapacity);p->vendor=3;p->width=4096;p->height=3072;return true; }
bool nz_native_retire_standby(void) {return true;}
void nezha_camera_native_capture_request_stop(void) { ++stops; }
bool nezha_camera_native_capture_can_reopen(void) { return restart_allowed; }
#ifdef NZ_TEST_SLOTS
#include "paired-device.h"
static void preview_test(const struct NezhaCameraNativeCaptureRequest *request,enum NzLens lens)
{
    const struct NzRearPreview *api=request->paired_preview;
    assert(api && !request->aux);
    dev_t dev=makedev(1,0);
    const size_t cap=sizeof(struct hakios_camera_frame)+15728640;
    uint8_t *buf=malloc(cap);assert(buf);
    capture_raw=malloc(15728640);assert(capture_raw);
    copy_source=capture_raw;copy_chunks=0;
    memset(capture_raw,NzWide,15728640);
    struct NzRoutes paths={0};
    struct NzHandoff hand={0};
    struct NzRearDelivery pair={.paths=&paths,.selection=&hand};
    const struct NezhaCameraFrameMapping maps[]={{0x1000000,15728640},{0x2000000,15728640},
        {0x3000000,15728640},{0x4000000,15728640},{0x5000000,15728640},{0x6000000,15728640}};
    uint64_t wide=nz_reserve(&paths,0,NzWide,1,maps,3),aux=nz_reserve(&paths,1,lens,2,maps+3,3);
    assert(wide && aux && !api->begin(&pair));
    uint64_t stamp=mach_absolute_time(),retire=0;
    assert(request->consumer->deliver(NULL,&paths.paths[0].rdi.layout,capture_raw,15728640,stamp,1));
    assert(nz_first_frame(&paths,wide,1,stamp,15728640) && nz_publish(&paths,wide,&retire));
    assert(api->begin(&pair) && api->sync(&pair) && pair.out);
    struct uio q={buf,cap,0};
    assert(!methods->d_read(dev,&q,IO_NDELAY));
    assert(!pair.out->wanted(NULL));
    struct NezhaCameraOvxControlReadback main={.bytes_read=11,.exposure_lines=123,.frame_lines=2246,
        .analog_gain_q8=512,.digital_gain_q10=1024};
    struct NezhaCameraOvxControlReadback extra={.bytes_read=8,.exposure_lines=500,
        .frame_lines=lens==NzTele?9760:5588,.analog_gain_q8=768,.digital_gain_q10=1024};
    assert(!api->readback(1,wide,1,&main) && api->readback(0,wide,1,&main));
    assert(api->readback(1,aux,2,&extra) && !api->readback(1,aux,1,&extra));
    struct NezhaCameraOvxControls seed={0};
    assert(api->seed(0,wide,4,lens,&seed));
    assert(!api->seed(1,aux,6,NzWide,&seed));
    assert(seed.frame_lines==extra.frame_lines);
    /* Programmed exposure may differ from the projected seed after
     * statistics. Only the acknowledged hardware plan is authoritative. */
    const struct NezhaCameraOvxControls applied={500,extra.frame_lines,768};
    assert(api->applied(1,aux,3,&applied));
    assert(!api->readback(1,aux,4,&extra));
    assert(!pair.out->exposure(NULL,lens,aux,99));
    assert(api->readback(1,aux,5,&extra));
    assert(api->focus(0,wide,1,10,700,300));
    assert(api->focus(1,aux,2,0,2048,455)==(lens==NzTele));
    for(unsigned i=0;i<7;i++) {
        const unsigned slot=(i==0 || i%2)?1:0;
        const enum NzLens target=slot?lens:NzWide;
        const struct NzPath *p=paths.paths+slot;
        const struct NezhaCameraRaw10Layout *layout=&p->rdi.layout;
        struct hakios_camera_command sel=nz_sensor_command(target,2+i);
        assert(!methods->d_ioctl(dev,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&sel,0,NULL));
        assert(api->sync(&pair) && pair.out->wanted(NULL) && request->consumer->continuing(NULL));
        assert(!pair.out->exposure(NULL,target,p->token,2));
        struct NzReadyFrame frame={p->token,i+8,mach_absolute_time(),2+i,layout->frame_bytes,true};
        assert(pair.out->exposure(NULL,target,p->token,(unsigned)frame.sequence));
        memset(capture_raw,target,layout->frame_bytes);copy_chunks=0;
        assert(pair.out->stage(NULL,target,&frame,layout,capture_raw));
        if (!i) {
            struct hakios_camera_command back=nz_sensor_command(NzWide,1);
            assert(!methods->d_ioctl(dev,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&back,0,NULL));
        }
        bool sent=pair.out->publish(NULL,&hand,&paths,slot,&frame);
        pair.out->finish(NULL,sent);
        if (!i) {
            assert(!sent && paths.live==wide && pair.out->wanted(NULL));continue;
        }
        assert(sent && paths.live==p->token && hand.route.active==2+i);
        if (i==6) break;
        q=(struct uio){buf,cap,0};
        assert(!methods->d_read(dev,&q,IO_NDELAY));
        const struct hakios_camera_frame *h=(const void *)buf;
        assert(h->reserved[1]==(unsigned)target && h->reserved[2]==2+i && h->time==frame.completed);
        assert(h->stride==layout->stride && h->width==layout->width && q.offset==sizeof(*h)+frame.bytes);
        assert(h->line_ns==(slot?(lens==NzTele?3410u:5955u):14841u));
        assert(h->focus==(!slot?300u:lens==NzTele?455u:HAKIOS_CAMERA_NO_FOCUS));
        assert(buf[q.offset-1]==target && h->gain==(slot?768u:512u));
    }
    assert(api->end(&pair) && !pair.out && !api->sync(&pair));
    free(buf);
}
#endif
bool nezha_camera_native_capture(const struct NezhaCameraNativeCaptureRequest *request,struct NezhaCameraNativeCaptureResult *result)
{
 ++runs;assert(request->consumer && request->consumer->continuing(NULL));
 capture_consumer=request->consumer;
#ifdef NZ_TEST_SLOTS
 if (route_case) {
  unsigned lens=request->aux?request->aux->lens:NzWide;
  if (route_case==26 || route_case==27) {
   assert(lens==NzWide && runs<=2);
   if (runs==1) {
    assert(request->paired_preview);
    result->retry_single=true;
    result->cleaned=route_case==26;
    result->status=NezhaFramesIo;
    return false;
   }
   assert(!request->paired_preview && route_case==26);
   const struct NezhaCameraRaw10Layout geom={4096,3072,5120,5120,15728640};
   capture_raw=malloc(geom.frame_bytes);assert(capture_raw);
   memset(capture_raw,NzWide,geom.frame_bytes);copy_source=capture_raw;copy_chunks=0;
   assert(request->consumer->deliver(NULL,&geom,capture_raw,geom.frame_bytes,100,1));
   result->cleaned=true;
   return true;
  }
  if (route_case>=22 && route_case<=25) {
    assert(runs==1);
    session_test(request,route_case%2==0?NzUltra:NzTele);
    result->cleaned=true;
    return true;
  }
  if (route_case==20 || route_case==21) {
   assert(runs==1);
   preview_test(request,route_case==20?NzUltra:NzTele);
   result->cleaned=true;return true;
  }
  if (route_case==19) {
   static const unsigned order[]={NzWide,NzUltra,NzWide,NzTele,NzWide,NzUltra,NzTele,
       NzUltra,NzWide,NzTele,NzUltra,NzTele,NzWide};
   const unsigned count=sizeof(order)/sizeof(order[0]);
   assert(runs<=count && lens==order[runs-1] && request->standby_event);
   assert(request->standby && request->standby->lens==NzUltra && request->tele_profile &&
       request->tele_profile->lens==NzTele && request->tele_profile->variant==2);
   if (lens!=NzWide) assert(request->aux==(lens==NzTele?request->tele_profile:request->standby));
   if (lens==NzWide && runs>1) assert(request->standby_event(NzStandbyParked));
   const unsigned pitch=lens==NzTele?5104:5120, size=pitch*3072;
   const struct NezhaCameraRaw10Layout layout={lens==NzTele?4080:4096,3072,
       lens==NzTele?5100:5120,pitch,size};
   const dev_t dev=makedev(1,0);
   capture_raw=malloc(size);assert(capture_raw);
   memset(capture_raw,lens,size);copy_source=capture_raw;copy_chunks=0;
   assert(request->consumer->deliver(NULL,&layout,capture_raw,size,100+runs,1));
   assert(!request->standby_event(NzRearSwitch));
   if (runs<count) {
     size_t capacity=sizeof(struct hakios_camera_frame)+15728640;
     uint8_t *buf=malloc(capacity);assert(buf);
     struct uio q={buf,capacity,0};
     assert(!methods->d_read(dev,&q,IO_NDELAY));
     const struct hakios_camera_frame *h=(void *)buf;
     assert(h->reserved[1]==lens && h->reserved[2]==runs && h->sequence==1 &&
         h->stride==pitch && q.offset==sizeof(*h)+size && buf[q.offset-1]==lens);
     free(buf);free(capture_raw);capture_raw=NULL;copy_source=NULL;
     struct hakios_camera_command next=nz_sensor_command(order[runs],runs+1);
     assert(!methods->d_ioctl(dev,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&next,0,NULL));
     assert(!request->consumer->continuing(NULL) && request->standby_event(NzRearSwitch));
   }
   result->cleaned=true;
   return true;
  }
  if (runs==1 && route_case!=3) {
   assert(lens==NzWide && request->controls);
   const bool warm=route_case>=6;
   dev_t main_dev=makedev(1,0);
   struct hakios_camera_command select=nz_sensor_command(warm?NzUltra:route_case>=4?NzTele:NzUltra,2);
   if(warm){
    struct hakios_camera_command prime=nz_sensor_command(NzUltra,1);
    prime.b=NzSensorStandby;
    assert(request->standby && request->standby_event && !request->standby_event(NzStandbyWanted));
    assert(methods->d_ioctl(main_dev,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&prime,0,NULL)==ENODEV);
    const struct NezhaCameraRaw10Layout geom={4096,3072,5120,5120,15728640};
    capture_raw=malloc(geom.frame_bytes);assert(capture_raw);
    memset(capture_raw,NzWide,geom.frame_bytes);copy_source=capture_raw;copy_chunks=0;
    uint8_t *buf=malloc(sizeof(struct hakios_camera_frame)+geom.frame_bytes);assert(buf);
    for(unsigned i=1;i<=5;i++){
     struct uio q={buf,sizeof(struct hakios_camera_frame)+geom.frame_bytes,0};
     assert(methods->d_read(main_dev,&q,IO_NDELAY)==EAGAIN);
     assert(request->consumer->deliver(NULL,&geom,capture_raw,geom.frame_bytes,i,i));
     assert(!methods->d_read(main_dev,&q,IO_NDELAY));
     const struct hakios_camera_frame *h=(void *)buf;
     assert(h->reserved[1]==NzWide && h->reserved[2]==1 && h->sequence==i);
     if (i==2){
      assert(!methods->d_ioctl(main_dev,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&prime,0,NULL));
      assert(request->standby_event(NzStandbyWanted));
      assert(!methods->d_ioctl(main_dev,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&select,0,NULL));
      assert(request->consumer->continuing(NULL) && !request->standby_event(NzStandbyTransfer));
     }
    }
    free(capture_raw);capture_raw=NULL;copy_source=NULL;free(buf);
    if (route_case==7) {
      struct hakios_camera_command cancel=nz_sensor_command(NzWide,1);
      assert(!methods->d_ioctl(main_dev,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&cancel,0,NULL));
      assert(request->standby_event(NzStandbyReady) && !request->standby_event(NzStandbyTransfer));
      assert(request->consumer->continuing(NULL));
      select.c=3;
      assert(!methods->d_ioctl(main_dev,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&select,0,NULL));
    } else if(route_case==8) {
      assert(!request->standby_event(NzStandbyFailed));
    } else assert(request->standby_event(NzStandbyReady));
    assert(request->standby_event(NzStandbyTransfer)==(route_case!=8));
    assert(!request->consumer->continuing(NULL));
    if (route_case==9) {
     struct hakios_camera_command back=nz_sensor_command(NzWide,1);
     assert(!methods->d_ioctl(main_dev,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&back,0,NULL));
     assert(!request->standby_event(NzStandbyTransfer));
    }
    result->cleaned=true;
    return true;
   }
   assert(!methods->d_ioctl(makedev(1,0),NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&select,0,NULL));
   assert(!request->consumer->continuing(NULL));
   result->cleaned=true;
   return true;
  }
  if (route_case>=11 && route_case<=18) {
   assert(lens==NzUltra && (runs==2 || runs==3));
   struct NezhaCameraRaw10Layout layout={4096,3072,5120,5120,15728640};
   capture_raw=malloc(layout.frame_bytes);assert(capture_raw);
   memset(capture_raw,NzUltra,layout.frame_bytes);
   copy_source=capture_raw;copy_chunks=0;
   if (runs==2) assert(!request->standby_event(NzStandbyRetry));
   assert(request->consumer->deliver(NULL,&layout,capture_raw,layout.frame_bytes,100+runs,1));
   result->cleaned=true;
   if (runs==3) {
    assert(route_case==11);
    assert(!request->standby_event(NzStandbyRetry));
    return true;
   }
   assert(request->standby_event(NzStandbyRetry));
   result->retry_standby=result->irq_stopped=result->csid_stop_acknowledged=true;
   result->status=NezhaFramesSequence;
   result->frames.frames=7;
   switch(route_case) {
    case 12: result->cleaned=false;break;
    case 13: result->irq_stopped=false;break;
    case 14: result->csid_stop_acknowledged=false;break;
    case 15: result->irq_fault=2;break;
    case 16: result->smmu_fault.status=1;break;
    case 17: result->retry_standby=false;break;
    case 18: result->status=NezhaFramesCache;break;
    default: break;
   }
   free(capture_raw);capture_raw=NULL;copy_source=NULL;
   return false;
  }
  if (route_case==10) {
   /* The physical JN5 remains in standby on the reverse leg. New
    * frames must keep the independent, monotone logical route token. */
   dev_t dev=makedev(1,0);
   const bool wide=(runs%2)==1;
   assert(lens==(wide?NzWide:NzUltra) && request->standby && request->standby_event);
   assert(request->standby_event(NzStandbyParked)==wide);
   assert(!request->standby_event(NzStandbyParked));
   assert(!request->standby_event(NzStandbyPark));
   struct NezhaCameraRaw10Layout layout={4096,3072,5120,5120,15728640};
   capture_raw=malloc(layout.frame_bytes);assert(capture_raw);
   memset(capture_raw,lens,layout.frame_bytes);
   copy_source=capture_raw;copy_chunks=0;
   assert(request->consumer->deliver(NULL,&layout,capture_raw,layout.frame_bytes,100+runs,1));
   assert(request->standby_event(NzStandbyWanted)==wide);
   if (runs<13) {
     size_t capacity=sizeof(struct hakios_camera_frame)+layout.frame_bytes;
     uint8_t *buf=malloc(capacity);assert(buf);
     struct uio q={buf,capacity,0};
     assert(!methods->d_read(dev,&q,IO_NDELAY));
     const struct hakios_camera_frame *h=(void *)buf;
     assert(h->reserved[1]==lens && h->reserved[2]==runs && h->sequence==1);
     free(buf);free(capture_raw);capture_raw=NULL;copy_source=NULL;
     struct hakios_camera_command next=nz_sensor_command(wide?NzUltra:NzWide,runs+1);
     assert(!methods->d_ioctl(dev,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&next,0,NULL));
     assert(!request->consumer->continuing(NULL));
     assert(request->standby_event(NzStandbyPark)==!wide);
     assert(request->standby_event(NzStandbyTransfer)==wide);
   }
   result->cleaned=true;
   return true;
  }
  if (runs==2 && (route_case==2 || route_case==5)) {
   assert(lens==(route_case==5?NzTele:NzUltra) && request->controls!=NULL);
   result->cleaned=true;
   return false;
  }
  assert(lens==((route_case==1 || (route_case>=6 && route_case<9) || route_case==11)?NzUltra:route_case==3?NzFront:route_case==4?NzTele:NzWide));
  assert(request->controls!=NULL);
  struct NezhaCameraRaw10Layout layout={4096,3072,5120,5120,15728640};
  if (lens==NzTele) {
   assert(request->aux && request->aux->variant==2);
   layout=(struct NezhaCameraRaw10Layout){4080,3072,5100,5104,5104*3072};
  }
  capture_raw=malloc(layout.frame_bytes); assert(capture_raw);
  memset(capture_raw,(int)lens,layout.frame_bytes);
  copy_source=capture_raw;copy_chunks=0;
  assert(request->consumer->deliver(NULL,&layout,capture_raw,layout.frame_bytes,100,1));
  result->cleaned=true;
  return true;
 }
#endif
 assert(request->AF_readonly_probe==expected_AF_readonly);
 assert(request->controls && request->controls->take && request->controls->complete && request->controls->readback);
 struct NezhaCameraOvxControls control;
 uint32_t sampled_after=1;
 if(request->controls->take(NULL,&control)) {
  assert(control_requested && control.exposure_lines==320 && control.frame_lines==4000 && control.gain_q8==544);
  ++controls_taken;
  struct NezhaCameraOvxControlResult applied={.applied_writes=14};
  request->controls->complete(NULL,NezhaCciOk,&applied,1);
  struct NezhaCameraOvxControlReadback readback={.exposure_lines=320,.frame_lines=4000,.analog_gain_q8=544,.digital_gain_q10=1024,.bytes_read=11};
  request->controls->readback(NULL,&readback,1);
 } else {
  struct NezhaCameraOvxControlReadback readback={.exposure_lines=160,.frame_lines=2246,
   .analog_gain_q8=256,.digital_gain_q10=1024,.bytes_read=11};
  request->controls->readback(NULL,&readback,sampled_after);
 }
 assert(!request->controls->take(NULL,&control));
 struct NezhaCameraRaw10Layout layout={4096,3072,5120,5120,15728640};
 uint8_t *raw=malloc(layout.frame_bytes);assert(raw);memset(raw,0x5a,layout.frame_bytes);
 copy_source=raw;copy_chunks=0;
 const unsigned copies=copy_read_probes;
 const bool first_delivered=request->consumer->deliver(NULL,&layout,raw,layout.frame_bytes,75,2);
 if(copy_service_failure) {
  assert(!first_delivered && copy_chunks==3 && copy_service_calls==3);
  capture_raw=raw;result->cleaned=restart_allowed;return false;
 }
 assert(first_delivered);
 memset(raw,0x6b,layout.frame_bytes);
 assert(request->consumer->deliver(NULL,&layout,raw,layout.frame_bytes,76,3));
 assert(request->consumer->deliver(NULL,&layout,raw,layout.frame_bytes,77,4));
 /* No new read: preserve the first completed result and recycle these
  * newer DMA frames without any second staging copy. */
 assert(copy_read_probes==copies+1);
 capture_raw=raw;
 if (runs==1) {
  uint8_t *bytes=malloc(sizeof(struct hakios_camera_frame)+layout.frame_bytes);assert(bytes);
  struct uio probe={bytes,sizeof(struct hakios_camera_frame)+layout.frame_bytes,0};
  assert(methods->d_read(0,&probe,IO_NDELAY)==0);
  const struct hakios_camera_frame *first=(const void *)bytes;
  assert(first->sequence==2 && first->time==75 && !first->exposure_lines &&
         first->reserved[0]==0x4f565852u && first->reserved[1]==320 && first->reserved[4]==1);
  for (unsigned i=0;i<layout.frame_bytes;++i)assert(bytes[sizeof(*first)+i]==0x5a);
  assert(request->consumer->deliver(NULL,&layout,raw,layout.frame_bytes,78,5));
  assert(copy_read_probes==copies+1); /* no next read yet */
  probe.offset=0;
  assert(methods->d_read(0,&probe,IO_NDELAY)==EAGAIN);
  assert(request->consumer->deliver(NULL,&layout,raw,layout.frame_bytes,78,5));
  assert(copy_read_probes==copies+2);
  frame_during_read=true;
  assert(methods->d_read(0,&probe,IO_NDELAY)==0 && !frame_during_read);
  assert(first->sequence==5 && first->time==78 && first->exposure_lines==320 &&
         first->gain==544 && first->line_ns==14841 && first->frame_lines==4000);
  for (unsigned i=0;i<layout.frame_bytes;++i)assert(bytes[sizeof(*first)+i]==0x6b);
  assert(copy_read_probes==copies+2);
  probe.offset=0;
  assert(methods->d_read(0,&probe,IO_NDELAY)==EAGAIN);
  assert(request->consumer->deliver(NULL,&layout,raw,layout.frame_bytes,80,7));
  assert(copy_read_probes==copies+3);
  free(bytes);
 }
 result->cleaned=restart_allowed;return !stream_failure;
}
int main(int argc,char **argv)
{
 uint8_t profile=0,database=0;
 expected_AF_readonly=argc==2 && !strcmp(argv[1],"AF-readonly");
 copy_service_failure=argc==2 && (!strcmp(argv[1],"copy-service-failure") || !strcmp(argv[1],"copy-service-reopen"));
 if(copy_service_failure)restart_allowed=!strcmp(argv[1],"copy-service-reopen");
 assert(nezha_camera_native_device_init(&profile,NezhaCameraProfileCapacity,&database,0x20000,expected_AF_readonly));
 assert(methods && !runs);
 /* Reproduce the real Control Center client sequence before any capture.
  * The light reservation is not authorized to pulse a photo flash. */
 dev_t idle=makedev(1,0);
 assert(!methods->d_open(idle,0,0,NULL));
 struct hakios_camera_command torch={.command=NZ_CAMERA_LIGHT,.a=NzViewfinderLight,.b=100};
 assert(!methods->d_ioctl(idle,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&torch,0,NULL));
 for(unsigned level=100;level<=1000;level+=100){
  torch.b=level;
  assert(!methods->d_ioctl(idle,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&torch,0,NULL));
  torch.b=level+1;
  assert(methods->d_ioctl(idle,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&torch,0,NULL)==EINVAL);
 }
 torch.a=NzShutterLight;torch.b=400;torch.c=100;
 assert(methods->d_ioctl(idle,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&torch,0,NULL)==ENODEV);
 torch.a=NzViewfinderLight;torch.b=torch.c=0;
 assert(!methods->d_ioctl(idle,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&torch,0,NULL));
 assert(!methods->d_close(idle,0,0,NULL) && !queued_worker && !runs && !stops);
 puts("PASS idle camera torch, pulse denied, no capture worker or DMA");
#ifdef NZ_TEST_SLOTS
 if (argc==2 && !strncmp(argv[1],"route",5)) {
  route_case=(unsigned)atoi(argv[1]+5);
  dev_t dev=makedev(1,route_case==3?1:0);
  assert(!methods->d_open(dev,0,0,NULL));
  assert(methods->d_open(makedev(1,route_case==3?0:1),0,0,NULL)==EBUSY);
  unsigned primary=route_case==3?NzFront:NzWide;
  struct hakios_camera_command q=nz_sensor_command(primary,0);
  assert(methods->d_ioctl(dev,NZ_ROUTE_IOCTL,(caddr_t)&q,0,NULL)==ENOTTY);
  ++q.d;
  assert(methods->d_ioctl(dev,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&q,0,NULL)==EINVAL);
  --q.d;
  assert(!methods->d_ioctl(dev,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&q,0,NULL));
  unsigned mask=0;
  for (unsigned i=1;i<=4;++i) {
      q=nz_sensor_command(i,0);
      int rc=methods->d_ioctl(dev,NEZHA_CAMERA_CONTROL_IOCTL,(caddr_t)&q,0,NULL);
      if (!rc) mask|=1u<<i;
      else assert(rc==ENODEV);
  }
  assert(mask==(route_case==3?2u:28u));
  uint8_t *raw=malloc(sizeof(struct hakios_camera_frame)+15728640);assert(raw);
  struct uio out={raw,sizeof(struct hakios_camera_frame)+15728640,0};
  if (route_case==27) {
   assert(methods->d_read(dev,&out,0)==EIO && runs==1);
   assert(!methods->d_close(dev,0,0,NULL));free(raw);
   puts("PASS refused paired retry without clean shutdown");return 0;
  }
  assert(!methods->d_read(dev,&out,0));
  if (route_case==26) {
   assert(runs==2 && raw[sizeof(struct hakios_camera_frame)]==NzWide);
   assert(!methods->d_close(dev,0,0,NULL));free(raw);free(capture_raw);
   puts("PASS clean paired resource refusal reopens once on primary");return 0;
  }
  if (route_case>=12 && route_case<=18) {
   /* The last already-completed frame is readable, but an unsafe or
    * different failure must reach the old reader, not start a new RX. */
   struct uio again={raw,sizeof(struct hakios_camera_frame)+15728640,0};
   assert(runs==2 && methods->d_read(dev,&again,IO_NDELAY)==EIO);
   assert(!methods->d_close(dev,0,0,NULL));
   free(raw);
   printf("PASS retry refused at recovery boundary %u\n",route_case);
   return 0;
  }
  const struct hakios_camera_frame *h=(void *)raw;
  unsigned expected=(route_case==1 || (route_case>=6 && route_case<9) || route_case==11)?NzUltra:route_case==3?NzFront:route_case==4?NzTele:NzWide;
  assert(h->reserved[0]==NZ_ROUTE_TAG && h->reserved[1]==expected);
  const bool switched=route_case==1 || route_case==4 || (route_case>=6 && route_case<9) || route_case==11;
  if (route_case==2) mask&=~(1u<<NzUltra);
  if (route_case==5) mask&=~(1u<<NzTele);
  assert(h->reserved[4]==mask);
  assert(h->reserved[2]==(route_case>=24?4u:route_case>=22?9u:route_case>=20?8u:(route_case==10 || route_case==19)?13u:route_case==7?3u:switched?2u:1u) && h->reserved[3]==0);
  assert(h->width==(expected==NzTele?4080u:4096u) && h->height==3072);
  assert(h->stride==(expected==NzTele?5104u:5120u));
  assert(out.offset==sizeof(*h)+(size_t)h->height*h->stride);
  assert(h->bayer==((route_case==1 || (route_case>=6 && route_case<9) || route_case==11)?1u:route_case==3?0u:3u));
  assert(raw[sizeof(*h)]==expected && raw[out.offset-1]==expected);
  assert(runs==(route_case>=20?1u:(route_case==10 || route_case==19)?13u:route_case==11?3u:(switched || route_case==9)?2u:route_case==3?1u:3u));
  assert(!methods->d_close(dev,0,0,NULL));
  free(capture_raw);free(raw);
  printf("PASS physical lens %u token/geometry/ownership case %u\n",expected,route_case);
  return 0;
 }
#endif
 if(copy_service_failure) {
  assert(methods->d_open(makedev(1,0),0,0,NULL)==0);
  uint8_t *bytes=malloc(sizeof(struct hakios_camera_frame)+15728640);assert(bytes);
  struct uio probe={bytes,sizeof(struct hakios_camera_frame)+15728640,0};
  assert(methods->d_read(0,&probe,IO_NDELAY)==EAGAIN);
  assert(methods->d_read(0,&probe,0)==EIO && !probe.offset && copy_read_probes==1);
  assert(methods->d_open(makedev(1,0),0,0,NULL)==EBUSY);
  assert(methods->d_close(0,0,0,NULL)==0);
  assert(methods->d_open(makedev(1,0),0,0,NULL)==(restart_allowed ? 0:EIO));
  free(capture_raw);capture_raw=NULL;
  if(restart_allowed) {
   copy_service_failure=false;probe.offset=0;
   assert(methods->d_read(0,&probe,IO_NDELAY)==EAGAIN);
   assert(methods->d_read(0,&probe,0)==0 && ((struct hakios_camera_frame *)bytes)->sequence==2);
   free(capture_raw);capture_raw=NULL;
   assert(methods->d_close(0,0,0,NULL)==0);
  }
  free(bytes);
  puts("Native camera copy fault: partial staging stays unpublished; full teardown permits new read, uncertain cleanup refuses restart");
  return 0;
 }
 struct vnode own={1,VT_DEVFS,makedev(1,0)},other={1,VT_DEVFS,makedev(2,0)};
 assert(nezha_camera_native_node(&own) && !nezha_camera_native_node(&other) && !nezha_camera_native_node(NULL));
 own.character=0;assert(!nezha_camera_native_node(&own));own.character=1;
 own.tag=0;assert(!nezha_camera_native_node(&own));own.tag=VT_DEVFS;
 struct hakios_camera_command control={.command=HAKIOS_CAMERA_EXPOSURE,.a=320,.b=544,.c=4000};
 assert(methods->d_ioctl(0,NEZHA_CAMERA_EXPOSURE_IOCTL,(caddr_t)&control,0,NULL)==ENXIO);
 assert(methods->d_open(makedev(1,0),0,0,NULL)==0);
 assert(methods->d_open(makedev(1,0),0,0,NULL)==EBUSY);
 assert(methods->d_ioctl(0,NEZHA_CAMERA_EXPOSURE_IOCTL+1,(caddr_t)&control,0,NULL)==ENOTTY);
 control.bytes=1;assert(methods->d_ioctl(0,NEZHA_CAMERA_EXPOSURE_IOCTL,(caddr_t)&control,0,NULL)==EINVAL);
 control.bytes=0;control.a=0;assert(methods->d_ioctl(0,NEZHA_CAMERA_EXPOSURE_IOCTL,(caddr_t)&control,0,NULL)==EINVAL);
 control.a=320;
 assert(methods->d_ioctl(0,NEZHA_CAMERA_EXPOSURE_IOCTL,(caddr_t)&control,0,NULL)==0);
 control_requested=true;
 assert(controls_taken==0); // ioctl queues; no CCI or worker execution
 assert(methods->d_ioctl(0,NEZHA_CAMERA_EXPOSURE_IOCTL,(caddr_t)&control,0,NULL)==EBUSY);
 uint8_t *buffer=malloc(sizeof(struct hakios_camera_frame)+15728640);assert(buffer);
 struct uio uio={buffer,sizeof(struct hakios_camera_frame)+15728640,0};
 assert(methods->d_read(0,&uio,IO_NDELAY)==EAGAIN && runs==0);
 assert(methods->d_read(0,&uio,0)==0 && !uio_resid(&uio) && runs==1);
 struct hakios_camera_frame *h=(void *)buffer;
 assert(!memcmp(h->magic,"RWFRAME1",8) && h->sequence==7 && h->time==80 && h->width==4096 && h->stride==5120);
 assert(h->exposure_lines==320 && h->gain==544 && h->line_ns==14841 && h->frame_lines==4000 &&
  h->gain_unity==256 && h->frame_lines_min==2246 && h->margin==10 && h->reserved[4]==1);
 for (unsigned i=0;i<15728640;++i) assert(buffer[sizeof(*h)+i]==0x6b);
 free(capture_raw);capture_raw=NULL;
 assert(methods->d_close(0,0,0,NULL)==0 && stops==1 && controls_taken==1);
 assert(methods->d_open(makedev(1,0),0,0,NULL)==0);
 copy_failure=true;uio.offset=0;
 assert(methods->d_read(0,&uio,0)==EFAULT);copy_failure=false;
 free(capture_raw);capture_raw=NULL;
 assert(methods->d_close(0,0,0,NULL)==0);
 assert(methods->d_open(makedev(1,0),0,0,NULL)==0);
 const unsigned prior_runs=runs;
 assert(methods->d_close(0,0,0,NULL)==0 && runs==prior_runs); /* close before worker acquired hardware */
 stream_failure=true;
 assert(methods->d_open(makedev(1,0),0,0,NULL)==0);uio.offset=0;
 assert(methods->d_read(0,&uio,0)==0); /* queued completed frame remains valid before terminal fault */
 free(capture_raw);capture_raw=NULL;
 assert(methods->d_close(0,0,0,NULL)==0);
 assert(methods->d_open(makedev(1,0),0,0,NULL)==0);
 stream_failure=false;uio.offset=0;
 assert(methods->d_read(0,&uio,IO_NDELAY)==EAGAIN);
 assert(methods->d_read(0,&uio,0)==0 && h->sequence==2);
 free(capture_raw);capture_raw=NULL;
 assert(methods->d_close(0,0,0,NULL)==0);
 restart_allowed=false;stream_failure=true;
 assert(methods->d_open(makedev(1,0),0,0,NULL)==0);uio.offset=0;
 assert(methods->d_read(0,&uio,0)==0);
 free(capture_raw);capture_raw=NULL;
 assert(methods->d_close(0,0,0,NULL)==0);
 assert(methods->d_open(makedev(1,0),0,0,NULL)==EIO);
 assert(copy_read_probes==7);
 assert(copy_service_calls==7*239);
 free(buffer);
 puts("Native camera device: requested-only staging, preserved unread pixels, copy/read exclusion, exposure delay, bounded close and fault restart gate passed");
}
