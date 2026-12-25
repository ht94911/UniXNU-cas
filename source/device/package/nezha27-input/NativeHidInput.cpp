// SPDX-License-Identifier: BSD-2-Clause-Patent
// Explicit offline keyboard/consumer input source. Uses the unchanged original
// HID parser and event dispatch; no user-client entitlement is substituted.
#include <IOKit/hid/IOHIDDevice.h>
#include <pexpert/pexpert.h>
static_assert(sizeof(IOHIDDevice)==208,"selected27 IOHIDDevice base layout");
// nezha: umi package/touch/NativeHidInput.cpp with the nezha producer (NezhaInput.c: Synaptics TCM touch frames in
// 1200 x 2608 panel pixels, PMK8850/TLMM key masks) and report 2 = Home, Power, Volume Increment, Volume Decrement (sheng bits).
#include "NezhaInput.h"
#include "NezhaHidPacing.h"
#include "NezhaInputTelemetry.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSIterator.h>
#include "NezhaAA27InputUsb.h"
extern "C" void native_hid_input_observed(unsigned,int);
extern "C" void native_hid_live_checkpoint(IOService *);
extern "C" bool native_hid_input_requested(void);
// Optional touch digitizer fed by the board touch probe (kits/sheng/TouchProbe.cpp): finger set published with a seqlock.
extern "C" {
extern volatile uint32_t native_touch_seq, native_touch_count, native_touch_hid_reports;
extern volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
}
// Keyboard Application collection ensures the original generic keyboard
// personality can match. Report 2 carries Consumer Menu, not a claimed result
// that the system accepted Home. Report 1 is an ordinary boot keyboard report.
static const unsigned char descriptor[]={
    0x05,0x01,0x09,0x06,0xa1,0x01,0x85,0x01,
    0x05,0x07,0x19,0xe0,0x29,0xe7,0x15,0x00,0x25,0x01,
    0x75,0x01,0x95,0x08,0x81,0x02,
    0x75,0x08,0x95,0x01,0x81,0x03,
    0x19,0x00,0x29,0x65,0x15,0x00,0x25,0x65,
    0x75,0x08,0x95,0x06,0x81,0x00,
    0x85,0x02,0x05,0x0c,0x09,0x40,0x09,0x30,0x09,0xe9,0x09,0xea,0x15,0x00,0x25,0x01,
    0x75,0x01,0x95,0x04,0x81,0x02,
    0x75,0x04,0x95,0x01,0x81,0x03,0xc0
};
// Dedicated Consumer Control (0x0c / 0x01) descriptor for built-in physical buttons (no Report ID -> reportID=0).
// Attached directly to in-kernel IOHIDEventDriver; NativeNezhaButtons::matchPropertyTable() returns false so
// DriverKit AppleUserHIDEventDriver never matches its IOHIDInterface or clears _interruptTarget on Close().
static const unsigned char buttonsDescriptor[]={
    0x05,0x0c,0x09,0x01,0xa1,0x01,
    0x09,0x40,0x09,0x30,0x09,0xe9,0x09,0xea,
    0x15,0x00,0x25,0x01,
    0x75,0x01,0x95,0x04,0x81,0x02,
    0x75,0x04,0x95,0x01,0x81,0x03,0xc0
};
// Report 3: ten-finger Touch Screen collection (Tip Switch, TouchValid/confidence, Contact Identifier, X, Y per finger, then Contact Count).
// Coordinates are normalised to 0..32767 on both axes by the producer.
#define FINGER_DESC \
    0x09,0x22,0xa1,0x02, 0x09,0x42,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x01,0x81,0x02, 0x09,0x47,0x81,0x02, 0x75,0x06,0x95,0x01,0x81,0x03, \
    0x09,0x51,0x75,0x08,0x95,0x01,0x15,0x00,0x26,0xff,0x00,0x81,0x02, \
    0x05,0x01,0x09,0x30,0x15,0x00,0x26,0xff,0x7f,0x75,0x10,0x95,0x01,0x81,0x02, 0x09,0x31,0x81,0x02, 0x05,0x0d, 0xc0,
static const unsigned char touchDescriptor[]={
    0x05,0x0d,0x09,0x04,0xa1,0x01,0x85,0x03,
    FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC
    FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC
    0x09,0x54,0x75,0x08,0x95,0x01,0x15,0x00,0x26,0xff,0x00,0x81,0x02,0xc0
};
#define TOUCH_FINGERS 10
//27 uses the original public HID dispatch. The17 unsigned-vptr edge patch is removed.

class NativeHidInput : public IOHIDDevice {
    OSDeclareDefaultStructors(NativeHidInput)
    IOWorkLoop *inputLoop=nullptr;
    IOTimerEventSource *timer=nullptr;
    IOTimerEventSource *touchTimer=nullptr;
    bool down=false;
    bool touchEnabled=false;
    // The digitizer is a separate service from the keyboard: backboardd matches digitizers by primary usage page/usage
    // (Digitizer/Touch Screen) and the Built-In flag, which a combined keyboard-first descriptor would not provide.
    bool touchOnly=false;
    bool keysOnly=false;
    bool buttonsDelegated=false;
    bool hasPendingKey=false;
    uint32_t pendingKeyMask=0;
    IOService *kernelParser=nullptr;
    IOService *kernelInterface=nullptr;
    bool eventDriverFound=false;
    struct nezha_hid_pacer touchState={};
    IOBufferMemoryDescriptor *touchBuffer=nullptr;
    bool touchFailed=false;
    unsigned touchLogged=0;
    uint32_t keyMask=0;            // report 2 bits of the physical keys currently down
    uint32_t sent=0;               // report 2 bits last accepted by handleReport
    unsigned homeHold=0;           // ticks left for a synthetic Home press
    bool aaOwner=false,aaReplay=false,aaRead=false,aaAckPending=false,aaDispatched=false;
    uint32_t aaResult=0;
    struct nezha_touch_frame aaFrame={};
    static bool readTouch(void *,struct nezha_touch_frame *out) {return nezha_touch_next(out);}
    static bool readAA27(void *context,struct nezha_touch_frame *out) {
        NativeHidInput *self=static_cast<NativeHidInput *>(context);
        if(self->aaRead)return false;
        self->aaRead=true;*out=self->aaFrame;return true;
    }
    bool finishAA27Ack() {
        if(!aaAckPending)return true;
        if(!aa27InputOwnerAck(aaFrame.sequence,aaResult,aaDispatched))return false;
        aaAckPending=false;return true;
    }
    void acknowledgeAA27(uint32_t result,bool dispatched) {
        if(!aaReplay)return;
        aaResult=result;aaDispatched=dispatched;aaAckPending=true;
        finishAA27Ack();
    }
    bool pickTouch() {
        aaReplay=false;
        if(!aaOwner)return nezha_hid_pick(&touchState,readTouch,nullptr);
        aa27_input_state replay={};
        if(!aa27InputOwnerState(true,false,&replay))return false;
        if(replay.phase!=AA27_ACTIVE) {
            // Drain the real producer first. A queued gesture starts only at
            // a delivered all-up boundary, without discarding physical frames.
            if(nezha_hid_pick(&touchState,readTouch,nullptr))return true;
            if(!aa27InputOwnerState(true,!touchState.delivered.active &&
                !touchState.ready && !touchState.has_lookahead,&replay))return false;
        }
        if(!aa27_input_frame(&replay,&aaFrame))return false;
        aaReplay=true;aaRead=false;
        return nezha_hid_pick(&touchState,readAA27,this);
    }
    static void touchTick(OSObject *owner,IOTimerEventSource *source) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);if(!self)return;
        volatile struct nzi_frame *d=&nezha_hid_input_diag;uint32_t stamp=nzi_begin(d);
        nzi_put(d,H_VERSION,1);nzi_put(d,H_TICKS,nzi_get(d,H_TICKS)+1);nzi_put(d,H_STOP,self->touchFailed);
        nzi_time(d,H_TICKLO,mach_absolute_time());nzi_end(d,stamp);
        // A busy snapshot may delay only the completion bookkeeping; never
        // dispatch the same report a second time while its result is known.
        if(!self->finishAA27Ack()){source->setTimeoutMS(16);return;}
        if(self->touchFailed)return;
        // cas's existing HID owner uses 8 ms. Arm before dispatch so report
        // processing does not add to that interval; keep ordered contact
        // edges and the original coalescer rather than creating extra input.
        source->setTimeoutMS(8);
        bool ready=self->hasEventDriverCached();stamp=nzi_begin(d);nzi_put(d,H_READY,ready);nzi_end(d,stamp);
        if(!ready || !self->touchBuffer)return;
        if(!self->pickTouch())return;
        // Explicit USB test gestures retain their original 16 ms steps.
        if(self->aaReplay)source->setTimeoutMS(16);
        stamp=nzi_begin(d);nzi_put(d,H_SEEN,self->touchState.pending.sequence);nzi_time(d,H_COALLO,self->touchState.coalesced);nzi_end(d,stamp);
        if(nezha_hid_same_contacts(&self->touchState.delivered,&self->touchState.pending)) {
            self->acknowledgeAA27(0,false);nezha_hid_commit(&self->touchState);return;
        }
        unsigned char report[62];unsigned count=touchReport(&self->touchState.delivered,&self->touchState.pending,report);
        if(!count){self->acknowledgeAA27(0,false);nezha_hid_commit(&self->touchState);return;}
        uint32_t mask=self->touchState.pending.active;
        unsigned id=(unsigned)__builtin_ctz(mask?mask:self->touchState.delivered.active);
        stamp=nzi_begin(d);nzi_put(d,H_ATTEMPT,nzi_get(d,H_ATTEMPT)+1);nzi_put(d,H_IN_CALL,1);
        nzi_put(d,H_FRAME,self->touchState.pending.sequence);nzi_put(d,H_MASK,mask);nzi_put(d,H_ID,id);
        nzi_put(d,H_X,mask?self->touchState.pending.x[id]:self->touchState.delivered.x[id]);
        nzi_put(d,H_Y,mask?self->touchState.pending.y[id]:self->touchState.delivered.y[id]);
        nzi_put(d,H_WIRE_X,(uint32_t)report[3+id*6]|((uint32_t)report[4+id*6]<<8));
        nzi_put(d,H_WIRE_Y,(uint32_t)report[5+id*6]|((uint32_t)report[6+id*6]<<8));
        nzi_put(d,H_CONTACTS,count);nzi_time(d,H_STARTLO,mach_absolute_time());nzi_end(d,stamp);
        IOReturn result=kIOReturnNoMemory;
        bool dispatched=self->touchBuffer->writeBytes(0,report,sizeof(report))==sizeof(report);
        if(dispatched)
            result=self->handleReport(self->touchBuffer,kIOHIDReportTypeInput,0);
        self->acknowledgeAA27((uint32_t)result,dispatched);
        native_hid_input_observed(6,result);native_touch_hid_reports=native_touch_hid_reports+1;
        stamp=nzi_begin(d);nzi_put(d,H_RETURN,nzi_get(d,H_RETURN)+1);nzi_put(d,H_IN_CALL,0);nzi_put(d,H_RESULT,(uint32_t)result);
        if(result==kIOReturnSuccess){uint32_t before=nzi_get(d,H_ACK_MASK);nzi_put(d,H_OK,nzi_get(d,H_OK)+1);
            nzi_put(d,H_DOWN,nzi_get(d,H_DOWN)+(unsigned)__builtin_popcount(mask&~before));nzi_put(d,H_UP,nzi_get(d,H_UP)+(unsigned)__builtin_popcount(before&~mask));nzi_put(d,H_ACK_MASK,mask);}
        else nzi_put(d,H_ERROR,nzi_get(d,H_ERROR)+1);
        nzi_time(d,H_ENDLO,mach_absolute_time());nzi_end(d,stamp);
        if(self->touchLogged<12 || result!=kIOReturnSuccess) {
            ++self->touchLogged;
            printf("NEZHA HID: paced touch seq=%u active=%x records=%u result=%x\n",self->touchState.pending.sequence,
                   self->touchState.pending.active,count,result);
        }
        if(result!=kIOReturnSuccess) {
            self->touchFailed=true;stamp=nzi_begin(d);nzi_put(d,H_STOP,1);nzi_end(d,stamp);source->cancelTimeout();
            if(self->aaAckPending)source->setTimeoutMS(16);
            printf("NEZHA HID: touch report stopped after error;pending preserved,no automatic replay\n");return;
        }
        nezha_hid_commit(&self->touchState);
        // handleReport synchronously reads this board buffer;DriverKit owns a
        // separate copied pool buffer (selected IOHIDInterface source). Do not
        // reuse that pool or infer its completion from this return code.
    }
    // Report 3 from two contact sets: active contacts with tip, lifted ones once with tip clear; 0..32767 on both axes.
    static unsigned touchReport(const nezha_touch_frame *previous,const nezha_touch_frame *next,unsigned char report[62]) {
        memset(report,0,62);report[0]=3;unsigned count=0;
        for(unsigned id=0;id<TOUCH_FINGERS;++id) {
            bool now=next->active>>id&1,before=previous->active>>id&1;
            unsigned char *out=report+1+id*6;out[1]=(unsigned char)id;
            if(!now && !before)continue;
            unsigned px=now?next->x[id]:previous->x[id],py=now?next->y[id]:previous->y[id];
            unsigned x=px*32767u/(NEZHA_PANEL_W-1),y=py*32767u/(NEZHA_PANEL_H-1);
            if(x>32767)x=32767;if(y>32767)y=32767;
            out[0]=now?3:2;out[2]=(unsigned char)x;out[3]=(unsigned char)(x>>8);out[4]=(unsigned char)y;out[5]=(unsigned char)(y>>8);++count;
        }
        report[61]=(unsigned char)count;return count;
    }
    bool hasEventDriverCached() {
        if(!eventDriverFound) {
            IORegistryEntry *driver=eventDriver(this,4);
            eventDriverFound=driver!=nullptr;
            if(driver && (touchEnabled || touchOnly)){native_hid_live_checkpoint(this);}
        }
        return eventDriverFound;
    }
    static bool hasEventDriver(IORegistryEntry *parent,unsigned depth) {return eventDriver(parent,depth)!=nullptr;}
    // The IOHIDEventDriver below this device, if one has attached.
    static IORegistryEntry *eventDriver(IORegistryEntry *parent,unsigned depth) {
        if(!depth)return nullptr;
        OSIterator *it=parent->getChildIterator(gIOServicePlane);if(!it)return nullptr;
        IORegistryEntry *found=nullptr;
        while(OSObject *child=it->getNextObject()) {
            IORegistryEntry *entry=OSDynamicCast(IORegistryEntry,child);
            if(!entry)continue;
            found=entry->metaCast("IOHIDEventDriver")?entry:eventDriver(entry,depth-1);
            if(found)break;
        }
        it->release();return found;
    }
    bool attachKernelButtonsParser() {
        if(kernelParser)return true;
        OSIterator *children=getChildIterator(gIOServicePlane);if(!children)return false;
        IOService *interface=nullptr;
        while(OSObject *child=children->getNextObject()) {
            IOService *entry=OSDynamicCast(IOService,child);
            if(!entry || !entry->metaCast("IOHIDInterface"))continue;
            if(interface){children->release();return false;}
            interface=entry;
        }
        children->release();if(!interface)return false;
        const OSSymbol *name=OSSymbol::withCStringNoCopy("IOHIDEventDriver");if(!name)return false;
        const OSMetaClass *meta=OSMetaClass::getMetaClassWithName(name);name->release();if(!meta)return false;
        OSObject *object=meta->alloc();IOService *parser=OSDynamicCast(IOService,object);
        if(!parser || !parser->metaCast("IOHIDEventDriver") || !parser->init()) {
            if(object)object->release();return false;
        }
        if(!parser->attach(interface)){parser->release();return false;}
        if(!parser->start(interface)) {
            interface->close(parser);parser->detach(interface);parser->release();return false;
        }
        OSNumber *mask=OSDynamicCast(OSNumber,parser->getProperty("SupportedHIDEventMask"));
        uint64_t supported=mask?mask->unsigned64BitValue():0;
        OSNumber *page=OSDynamicCast(OSNumber,parser->getProperty("PrimaryUsagePage"));
        OSNumber *usage=OSDynamicCast(OSNumber,parser->getProperty("PrimaryUsage"));
        if(!(supported&(UINT64_C(1)<<3)) || !parser->getProperty("Keyboard") ||
           !page || !usage || page->unsigned64BitValue()!=0x0c || usage->unsigned64BitValue()!=0x01) {
            printf("NEZHA KEYS HID: unexpected parser props mask=%llu page=%llu usage=%llu\n",
                (unsigned long long)supported,
                page?(unsigned long long)page->unsigned64BitValue():0ULL,
                usage?(unsigned long long)usage->unsigned64BitValue():0ULL);
            interface->close(parser);parser->stop(interface);parser->detach(interface);parser->release();return false;
        }
        interface->retain();
        kernelInterface=interface;
        kernelParser=parser;
        printf("NEZHA KEYS HID: kernel-parser bytes=%u mask=%llu attached=1 started=1 page=%#x usage=%#x\n",
            meta->getClassSize(),(unsigned long long)supported,0x0cu,0x01u);
        return true;
    }
    void detachKernelButtonsParser() {
        if(kernelParser) {
            if(kernelInterface) {
                kernelInterface->close(kernelParser);
                kernelParser->stop(kernelInterface);
                kernelParser->detach(kernelInterface);
            }
            OSSafeReleaseNULL(kernelParser);
        }
        OSSafeReleaseNULL(kernelInterface);
    }
    IOReturn sendKeyReport(uint32_t want) {
        unsigned char report2[]={2,static_cast<unsigned char>(want&0xf)};
        unsigned char report0[]={static_cast<unsigned char>(want&0xf)};
        const void *bytes=keysOnly?static_cast<const void *>(report0):static_cast<const void *>(report2);
        size_t length=keysOnly?sizeof(report0):sizeof(report2);
        IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(bytes,length,kIODirectionNone);
        IOReturn result=buffer?handleReport(buffer,kIOHIDReportTypeInput,0):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        native_hid_input_observed(want?4:5,result);
        if(keysOnly)printf("NEZHA KEYS HID: report mask=%#x rc=%#x\n",want&0xf,result);
        if(result==kIOReturnSuccess)sent=want;
        return result;
    }
    // Keys (NezhaInput.c press/release masks) and the mailbox/auto Home press, as report 2, every 10 ms.
    static void tick(OSObject *owner,IOTimerEventSource *source) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);if(!self)return;
        if(self->touchOnly){native_hid_live_checkpoint(self);source->setTimeoutMS(1000);return;}
        if(self->keysOnly) {
            if(!self->kernelParser){source->setTimeoutMS(500);return;}
            // Drain queued physical key edges in FIFO order so rapid press+release is never swallowed.
            for(unsigned step=0;step<8;++step) {
                uint32_t keys=0;
                if(!self->hasPendingKey) {
                    if(!nezha_keys_next(&keys))break;
                    self->pendingKeyMask=keys&0xf;
                    self->hasPendingKey=true;
                }
                self->keyMask=self->pendingKeyMask;
                uint32_t want=self->keyMask|(self->homeHold?NEZHA_KEY_HOME:0);
                if(want!=self->sent && self->sendKeyReport(want)!=kIOReturnSuccess)break;
                self->hasPendingKey=false;
            }
            if(self->homeHold)--self->homeHold;
            else if(native_hid_input_requested())self->homeHold=10;
            uint32_t want=self->keyMask|(self->homeHold?NEZHA_KEY_HOME:0);
            if(want!=self->sent)(void)self->sendKeyReport(want);
            native_hid_input_observed(3,1);
            source->setTimeoutMS(10);return;
        }
        if(!self->hasEventDriverCached()) {
            native_hid_input_observed(3,0);native_hid_live_checkpoint(self);
            source->setTimeoutMS(500);return;
        }
        static unsigned beat;if((++beat&127)==0)native_hid_live_checkpoint(self);
        if(self->buttonsDelegated){source->setTimeoutMS(100);return;}
        uint32_t keys=0;
        while(nezha_keys_next(&keys))self->keyMask=keys&0xf;     // fallback when dedicated buttons service absent
        if(self->homeHold)--self->homeHold;
        else if(native_hid_input_requested())self->homeHold=10;  // mailbox or offline-hid-auto-home: Home for 100 ms
        uint32_t want=self->keyMask|(self->homeHold?NEZHA_KEY_HOME:0);
        if(want!=self->sent)(void)self->sendKeyReport(want);
        native_hid_input_observed(3,1);
        source->setTimeoutMS(10);
    }
public:
    void setTouchOnly() {touchOnly=true;}
    void setKeysOnly() {keysOnly=true;}
    void setButtonsDelegated(bool delegated) {buttonsDelegated=delegated;}
    IOWorkLoop *getWorkLoop() const override {return inputLoop;}
    OSString *newTransportString() const override {return OSString::withCString(keysOnly?"SPMI":"SPI");}
    OSString *newProductString() const override {return OSString::withCString(keysOnly?"nezha Hardware Buttons":(touchOnly?"nezha Synaptics TCM touchscreen":"nezha Synaptics TCM HID"));}
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if(!out)return kIOReturnBadArgument;
        unsigned char combined[sizeof(descriptor)+sizeof(touchDescriptor)];
        size_t size;
        if(keysOnly){size=sizeof(buttonsDescriptor);memcpy(combined,buttonsDescriptor,size);}
        else if(touchOnly){size=sizeof(touchDescriptor);memcpy(combined,touchDescriptor,size);}
        else {
            // The selected original service derives its primary usage from
            // the first application collection when its deferred start runs.
            size=0;
            if(touchEnabled) {
                memcpy(combined,touchDescriptor,sizeof(touchDescriptor));
                size=sizeof(touchDescriptor);
            }
            memcpy(combined+size,descriptor,sizeof(descriptor));
            size+=sizeof(descriptor);
        }
        *out=IOBufferMemoryDescriptor::withBytes(combined,size,kIODirectionNone);
        return *out?kIOReturnSuccess:kIOReturnNoMemory;
    }
    bool start(IOService *provider) override {
        inputLoop=IOWorkLoop::workLoop();if(!inputLoop)return false;
        if(keysOnly) {
            if(!setProperty("Built-In",kOSBooleanTrue) ||
               !setProperty("RegisterService",kOSBooleanFalse))return false;
            if(!IOHIDDevice::start(provider))return false;
            if(!IOHIDDevice::createInterface(0) || !attachKernelButtonsParser()) {
                detachKernelButtonsParser();IOHIDDevice::stop(provider);return false;
            }
            timer=IOTimerEventSource::timerEventSource(this,tick);
            if(!timer || inputLoop->addEventSource(timer)!=kIOReturnSuccess) {
                OSSafeReleaseNULL(timer);detachKernelButtonsParser();IOHIDDevice::stop(provider);return false;
            }
            setProperty("OfflineButtonsProbe",true);
            timer->setTimeoutMS(50);return true;
        }
        // Request the normal generic HID event personality for this owned
        // keyboard. This is a matching property, not a client entitlement.
        if(!setProperty("HIDDefaultBehavior",true))return false;
        unsigned touch=0;
        touchEnabled=PE_parse_boot_argn("sheng-touch-hid",&touch,sizeof(touch)) && touch==1;
        if(touchOnly||touchEnabled){setProperty("Built-In",true);setProperty("DisplayIntegrated",true);setProperty("DigitizerCollectionDispatch",true);}
        if(!IOHIDDevice::start(provider))return false;
        timer=IOTimerEventSource::timerEventSource(this,tick);
        if(!timer || inputLoop->addEventSource(timer)!=kIOReturnSuccess) {
            OSSafeReleaseNULL(timer);IOHIDDevice::stop(provider);return false;
        }
        if(touchOnly||touchEnabled) {
            unsigned char initial[62]={};touchBuffer=IOBufferMemoryDescriptor::withBytes(initial,sizeof(initial),kIODirectionNone);
            if(!touchBuffer){inputLoop->removeEventSource(timer);OSSafeReleaseNULL(timer);IOHIDDevice::stop(provider);return false;}
            touchTimer=IOTimerEventSource::timerEventSource(this,touchTick);
            if(touchTimer && inputLoop->addEventSource(touchTimer)==kIOReturnSuccess)touchTimer->setTimeoutMS(1000);
            else OSSafeReleaseNULL(touchTimer);
        }
        setProperty("OfflineInputProbe",true);
        if(touchTimer)aaOwner=aa27InputRegister();
        native_hid_input_observed(2,0);
        timer->setTimeoutMS(1000);return true;
    }
    void stop(IOService *provider) override {
        if(touchTimer){touchTimer->cancelTimeout();inputLoop->removeEventSource(touchTimer);OSSafeReleaseNULL(touchTimer);}
        if(timer){timer->cancelTimeout();inputLoop->removeEventSource(timer);OSSafeReleaseNULL(timer);}
        detachKernelButtonsParser();
        OSSafeReleaseNULL(touchBuffer);IOHIDDevice::stop(provider);
    }
    void free() override {detachKernelButtonsParser();OSSafeReleaseNULL(touchBuffer);OSSafeReleaseNULL(inputLoop);IOHIDDevice::free();}
};
OSDefineMetaClassAndStructors(NativeHidInput,IOHIDDevice)
class NativeNezhaButtons : public NativeHidInput {
    OSDeclareDefaultStructors(NativeNezhaButtons)
public:
    bool matchPropertyTable(OSDictionary *table,SInt32 *score) override {
        (void)table;(void)score;
        return false;
    }
};
OSDefineMetaClassAndStructors(NativeNezhaButtons,NativeHidInput)
extern "C" IOService *native_hid_input_allocate(void) {return new NativeHidInput;}
extern "C" IOService *native_hid_touch_allocate(void) {NativeHidInput *device=new NativeHidInput;if(device)device->setTouchOnly();return device;}
extern "C" IOService *native_hid_buttons_allocate(void) {NativeNezhaButtons *device=new NativeNezhaButtons;if(device)device->setKeysOnly();return device;}
extern "C" void native_hid_set_buttons_delegated(IOService *service,bool delegated) {
    NativeHidInput *device=OSDynamicCast(NativeHidInput,service);
    if(device)device->setButtonsDelegated(delegated);
}
