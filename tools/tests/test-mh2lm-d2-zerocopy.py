#!/usr/bin/env python3
"""D2 zero-copy IOSurface direct scanout host + ASan/UBSan + mutation test.
Usage: test-mh2lm-d2-zerocopy.py EXTRACTED_XNU
"""
from pathlib import Path
import os, re, subprocess, sys, tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)
root = Path(sys.argv[1]).resolve()
arm = root / 'iokit/Kernel/arm'

fb_src = (arm / 'SweetFramebuffer.cpp').read_text()
scan_inc = (arm / 'SweetFBScanout.inc').read_text()
perf_inc = (arm / 'SweetFBPerf.inc').read_text()
surf_h = (arm / 'SweetSurface.h').read_text()
surf_cpp = (arm / 'SweetSurface.cpp').read_text()

# --- Static invariants ---
for sym in ('scanoutPhysAddr', 'scanoutPrepared', 'scanoutPhys()'):
    assert sym in surf_h, f'missing {sym} in SweetSurface.h'
for sym in ('sweet_surface_alloc_zc', 'SWEET_SURFACE_ZC_MAX', 'SWEET_SURFACE_ABL_BASE',
            'SWEET SURF ZC: planID=D2', 'memory->complete(kIODirectionInOut)'):
    assert sym in surf_cpp, f'missing {sym} in SweetSurface.cpp'
for sym in ('CleanPoC_DcacheRegion', 'fZeroCopyActive', 'fZcFrontSurface', 'fZcPendingSurface', 'sweetfbzc'):
    assert sym in fb_src, f'missing {sym} in SweetFramebuffer.cpp'
for sym in ('SWEET FB ZC: planID=D2 phase=enable', 'OSSafeReleaseNULL(fZcFrontSurface)', 'OSSafeReleaseNULL(fZcPendingSurface)'):
    assert sym in scan_inc, f'missing {sym} in SweetFBScanout.inc'
assert 'SWEET FB ZC: planID=D2 phase=stats' in perf_inc
print('Static invariants: OK')

# Build standalone FB harness reusing test-mh2lm-framebuffer-service.py prelude
here = Path(__file__).resolve().parent
fb_fixture = (here / 'test-mh2lm-framebuffer-service.py').read_text()
# Extract source prep + prelude from fb_fixture up to `harness =`
ns = {'__file__': str(here / 'test-mh2lm-framebuffer-service.py'), '__name__': 'd2_fixture'}
# Instead, construct clean self-contained C++ from real SweetFramebuffer.cpp + includes
def build_cpp(fb_override=None, scan_override=None):
    source = fb_override if fb_override is not None else fb_src
    start = source.index('#if defined(ARM64_BOARD_CONFIG_MH2LM)\n/*\n * Panel brightness')
    end = source.index('\nbool\nAppleCLCD::start', start)
    source = source[:start] + 'class AppleARMBacklight : public IOService {};\n' + source[end:]
    source = source.replace('class AppleCLCD :', 'struct AppleCLCD :')
    source = source.replace('class SweetFBContract;', 'struct SweetFBContract;')
    source = source.replace('class SweetDisplayClient;', 'struct SweetDisplayClient;')
    source = source.replace('#include "SweetFBContract.inc"', '''
struct SweetFBContract : OSObject {
 bool setup(AppleCLCD *,IOWorkLoop *){return false;}
 void shutdown(){} void close(IOMobileFramebufferUserClient *){}
 IOReturn invoke(IOMobileFramebufferUserClient *,uint32_t,IOExternalMethodArguments *){return kIOReturnUnsupported;}
};''')
    source = source.replace('#include "SweetFBService.inc"', (arm / 'SweetFBService.inc').read_text())
    source = source.replace('#include "SweetFBVsync.inc"', (arm / 'SweetFBVsync.inc').read_text())
    source = source.replace('#include "SweetFBScanout.inc"', scan_override if scan_override is not None else scan_inc)
    for name in ('SweetScanoutPool.h', 'SweetScanoutPool.inc', 'SweetFBPerf.h', 'SweetFBPerf.inc'):
        source = source.replace('#include "' + name + '"', (arm / name).read_text())
    source = source.replace('class SweetDisplayBackend;', 'struct SweetDisplayBackend;')
    source = source.replace('class SweetVsyncChannel;', 'struct SweetVsyncChannel;')
    source = source.replace('__asm__ volatile("dsb oshst" ::: "memory");', '++barriers;')
    source = re.sub(r'^#include.*\n', '', source, flags=re.M)

    header = (arm / 'SweetDisplayBackend.h').read_text()
    channel = header[header.index('class SweetMDSS;'):header.index('class SweetDisplayBackend :')]
    if '/* Warm transactions' in header:
        channel = header[header.index('/* Warm transactions'):header.index('class SweetMDSS;')] + channel
    channel = channel.replace('class SweetVsyncChannel :', 'struct SweetVsyncChannel :')
    channel = channel.replace('public:', '').replace('private:', '')
    channel += (arm / 'SweetMDSSIRQ.inc').read_text().split('static IOSimpleLock *mdssIRQDispatch;')[0]

    sys.path.insert(0, str(here))
    from mh2lm_scanout_fixtures import BUFFER_FIXTURE

    prelude = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>
#include "sweet_fb_trace.h"
#define SWEET 1
#define ARM64_BOARD_CONFIG_MH2LM 1
#define APPLE_KEXT_OVERRIDE override
#define OSDeclareDefaultStructors(x)
#define OSDefineMetaClassAndStructors(x,y)
#define OSTypeAlloc(t) new t()
#define OSDynamicCast(t,p) dynamic_cast<t *>(p)
#define OSSafeReleaseNULL(p) do {if(p){(p)->release();(p)=nullptr;}}while(0)
#define __unused __attribute__((unused))
using IOReturn=uint32_t;using UInt32=uint32_t;using SInt32=int32_t;
using task_t=uintptr_t;using mach_port_t=uint32_t;using mach_vm_address_t=uint64_t;
using io_user_reference_t=uint64_t;using OSAsyncReference64=uint64_t[8];
using AbsoluteTime=uint64_t;using vm_offset_t=uintptr_t;
constexpr IOReturn kIOReturnSuccess=0,kIOReturnBadArgument=0xe00002c2,kIOReturnOffline=0xe00002d7,
 kIOReturnTimeout=0xe00002d6,kIOReturnIOError=0xe00002e9,kIOReturnUnsupported=0xe00002c7,
 kIOReturnNoMemory=0xe00002bd,kIOReturnNotReady=0xe00002d8,kIOReturnBusy=0xe00002d5,kIOReturnAborted=0xe00002eb;
constexpr uint32_t kIOUCVariableStructureSize=0xffffffffU,MACH_PORT_NULL=0;
constexpr uint32_t kMillisecondScale=1000000u,THREAD_ABORTSAFE=2u,THREAD_AWAKENED=0u;
constexpr unsigned kIOExternalMethodScalarInputCountMax=16,kIOExternalMethodScalarOutputCountMax=16;
constexpr unsigned kIOUserNotifyOptionCanDrop=1;
static constexpr const char *kIOUserClientClassKey="class",*kIOUserClientDefaultLockingKey="lock",
 *kIOUserClientDefaultLockingSetPropertiesKey="set",*kIOUserClientDefaultLockingSingleThreadExternalMethodKey="single";
static constexpr bool kOSBooleanTrue=true,kOSBooleanFalse=false;
static std::atomic<unsigned> live{0},rawBlocks{0},barriers{0};
static unsigned cleanCalls=0; static uintptr_t lastCleanVA=0; static size_t lastCleanLen=0;
extern "C" {
int sweet_console_muted=0;
int sweet_rsc_enter_display_sleep(void){return 0;}
int sweet_rsc_exit_display_sleep(void){return 0;}
void sweet_icnss_on_display_sleep(bool){}
void CleanPoC_DcacheRegion(vm_offset_t va,size_t len){++cleanCalls;lastCleanVA=va;lastCleanLen=len;}
}
struct OSObject {
 std::atomic<unsigned> refs{1};
 static void *operator new(size_t n){void*p=calloc(1,n);return p;}
 static void operator delete(void*p){::free(p);}
 OSObject(){++live;} virtual ~OSObject(){--live;}
 virtual bool init(){return true;} virtual void free(){}
 void retain(){assert(refs.fetch_add(1)>0);}
 void release(){if(refs.fetch_sub(1)==1){free();delete this;}}
};
using IOLock=std::mutex;using IOSimpleLock=std::mutex;using IOInterruptState=unsigned;
static IOSimpleLock*IOSimpleLockAlloc(){return new IOSimpleLock;}
static void IOSimpleLockFree(IOSimpleLock*p){delete p;}
static IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock*p){p->lock();return 0;}
static void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock*p,IOInterruptState){p->unlock();}
static IOLock*IOLockAlloc(){return new IOLock;}
static void IOLockFree(IOLock*p){delete p;}
static void IOLockLock(IOLock*p){p->lock();}
static void IOLockUnlock(IOLock*p){p->unlock();}
static void*IOMallocData(size_t n){void*p=malloc(n);if(p)++rawBlocks;return p;}
static void IOFreeData(void*p,size_t){assert(rawBlocks);--rawBlocks;free(p);}
struct OSArray : OSObject {
 std::vector<OSObject*> a;
 static OSArray*withCapacity(unsigned){return new OSArray;}
 bool setObject(OSObject*p){p->retain();a.push_back(p);return true;}
 unsigned getCount(){return a.size();} OSObject*getObject(unsigned i){return a.at(i);}
 unsigned getNextIndexOfObject(OSObject*p,unsigned s){for(unsigned i=s;i<a.size();++i)if(a[i]==p)return i;return unsigned(-1);}
 void removeObject(unsigned i){auto*p=a.at(i);a.erase(a.begin()+i);p->release();}
 void free()override{while(!a.empty())removeObject(0);}
};
struct IOService : OSObject {
 bool inactive=false;
 virtual bool start(IOService*){return true;} virtual void stop(IOService*){}
 bool isInactive(){return inactive;} void terminate(){inactive=true;}
 template<class T>void setProperty(const char*,T){}
 void setProperty(const char*,unsigned long long,unsigned){}
 void registerService(){} bool attach(IOService*){return true;} void detach(IOService*){}
};
struct IOWorkLoop;
struct Event : OSObject {IOWorkLoop*loop=nullptr;OSObject*owner=nullptr;};
struct IOWorkLoop : OSObject {
 std::recursive_mutex gate;
 static IOWorkLoop*workLoop(){return new IOWorkLoop;}
 int addEventSource(Event*e){e->loop=this;e->retain();return 0;}
 void removeEventSource(Event*e){e->loop=nullptr;e->release();}
};
struct IOCommandGate : Event {
 using Action=IOReturn(*)(OSObject*,void*,void*,void*,void*);
 unsigned wakeups=0;
 static IOCommandGate*commandGate(OSObject*o){auto*p=new IOCommandGate;p->owner=o;return p;}
 IOReturn runAction(Action a,void*x=nullptr){return a(owner,x,nullptr,nullptr,nullptr);}
 IOReturn commandSleep(void*,AbsoluteTime,UInt32){return THREAD_AWAKENED;}
 void commandWakeup(void*,bool=false){++wakeups;}
};
struct IOTimerEventSource : Event {
 using Action=void(*)(OSObject*,IOTimerEventSource*); Action action; unsigned timeout=0;
 static IOTimerEventSource*timerEventSource(OSObject*o,Action a){auto*p=new IOTimerEventSource;p->owner=o;p->action=a;return p;}
 void setTimeoutUS(unsigned n){timeout=n;} void setTimeoutMS(unsigned n){timeout=n*1000;} void cancelTimeout(){timeout=0;}
};
struct IOInterruptEventSource : Event {
 using Action=void(*)(OSObject*,IOInterruptEventSource*,int);
 Action action; bool enabled=true,pending=false;
 static IOInterruptEventSource*interruptEventSource(OSObject*o,Action a){auto*p=new IOInterruptEventSource;p->owner=o;p->action=a;return p;}
 void interruptOccurred(void*,void*,int){if(enabled)pending=true;}
 void disable(){enabled=false;pending=false;}
 void pump(){if(enabled&&pending){pending=false;action(owner,this,1);}}
};
CHANNEL_IMPLEMENTATION
struct IOMemoryDescriptor : OSObject {size_t length=0; size_t getLength(){return length;}};
BUFFER_IMPLEMENTATION
struct IOMemoryMap : OSObject {};
struct IOExternalMethodArguments {
 const uint64_t*scalarInput=nullptr;uint32_t scalarInputCount=0;uint64_t*scalarOutput=nullptr;uint32_t scalarOutputCount=0;
 const void*structureInput=nullptr;uint32_t structureInputSize=0;void*structureOutput=nullptr;uint32_t structureOutputSize=0;
 IOMemoryDescriptor*structureInputDescriptor=nullptr,*structureOutputDescriptor=nullptr;
};
using IOExternalMethodAction=IOReturn(*)(OSObject*,void*,IOExternalMethodArguments*);
struct IOExternalMethodDispatch {IOExternalMethodAction function;uint32_t checkScalarInputCount,checkStructureInputSize,checkScalarOutputCount,checkStructureOutputSize;};
struct IOUserClient : IOService {
 virtual bool initWithTask(task_t,void*,UInt32){return true;}
 virtual IOReturn clientClose(){return 0;}
 virtual IOReturn registerNotificationPort(mach_port_t,UInt32,io_user_reference_t){return 0;}
 virtual IOReturn externalMethod(uint32_t,IOExternalMethodArguments*a,IOExternalMethodDispatch*d,OSObject*t,void*r){return d->function(t,r,a);}
 static void releaseNotificationPort(mach_port_t){}
 static void setAsyncReference64(uint64_t*,mach_port_t,mach_vm_address_t,io_user_reference_t,task_t){}
 static void sendAsyncResult64WithOptions(uint64_t*,IOReturn,io_user_reference_t*,uint32_t,unsigned){}
};
struct SweetSurface : OSObject {
 uint32_t id=1,width=1125,height=2436,bytesPerRow=4608,pixelFormat=0x42475241,bytesPerElement=4,elementWidth=1,elementHeight=1,planeCount=0;
 uint32_t drawn=0;
 uint64_t offset=0,allocSize=4608u*2436u,scanoutPhysAddr=0;
 IOMemoryDescriptor*memory=nullptr;
 std::vector<uint8_t> pixels;
 bool waitDrawn(uint32_t){return true;}
 SweetSurface(uint32_t sid=1,uint64_t pa=0){
  id=sid; scanoutPhysAddr=pa; memory=new IOMemoryDescriptor; memory->length=allocSize; pixels.resize(allocSize,0x42);
 }
 uintptr_t kernelAddress(){return (uintptr_t)pixels.data();}
 uint64_t scanoutPhys() const {return scanoutPhysAddr;}
 void free()override{OSSafeReleaseNULL(memory);}
};
static std::map<uint32_t,SweetSurface*> surfTable;
static SweetSurface*sweet_surface_create_physical(uint64_t,uint32_t w,uint32_t h,uint32_t stride,uint32_t){
 auto*p=new SweetSurface(1,0); p->width=w; p->height=h; p->bytesPerRow=stride; p->allocSize=uint64_t(stride)*h;
 p->memory->length=p->allocSize; p->pixels.resize(p->allocSize,0x11); return p;
}
static SweetSurface*sweet_surface_copy(uint32_t id){auto it=surfTable.find(id);if(it==surfTable.end()||!it->second)return nullptr;it->second->retain();return it->second;}
static unsigned sweet_surface_port_in_task(SweetSurface*,task_t){return 77;}
struct SweetDisplayBackend : IOService {
 unsigned panelLifecycleCapabilities(){return 0;}
 IOReturn beginPanelLifecycle(unsigned,uint64_t*){return kIOReturnUnsupported;}
 IOReturn panelLifecycleStatus(uint64_t,SweetPanelLifecycleStatus*){return kIOReturnUnsupported;}
 void cancelPanelLifecycle(uint64_t){}
 SweetVsyncChannel*channel=nullptr;
 uint64_t frame=0,nextSeq=0,completedSeq=0,activePA=0x10000000,lastFlipPA=0;
 unsigned flipSubmits=0; bool flipEnabled=true,flipFallback=false;
 unsigned handoffState=SweetScanoutActive;
 IOReturn beginScanout(SweetScanoutPool*,SweetVsyncChannel*){return 0;}
 IOReturn scanoutStatus(SweetScanoutPool*,SweetScanoutStatus*v){*v={};v->state=handoffState;v->address=activePA;v->frame=frame;v->done=0x100;return 0;}
 void abandonScanout(SweetScanoutPool*){}
 IOReturn inspectScanout(SweetScanoutSnapshot*v){*v={};v->frame=frame;v->address=(uint32_t)activePA;v->size=v->out=0x9240438;
  v->stride=4608;v->xy=0x300016;v->format=0x237ff;v->unpack=0x03020001;v->op=0x80000000;
  v->knownSmmu=true;v->matches=1;v->cb2Observed=true;v->sctlr=0xe0;v->cbar=0x1f000;v->cba2r=1;return 0;}
 IOReturn submitFlip(uint64_t pa,uint32_t stride,uint32_t cx,uint32_t cy,uint64_t*seq){
  if(!flipEnabled)return kIOReturnUnsupported;
  if(flipFallback)return kIOReturnAborted;
  if(!pa||(pa&4095u)||pa>=0x100000000ULL||stride!=4608u||cx!=22u||cy!=48u)return kIOReturnBadArgument;
  lastFlipPA=pa; ++flipSubmits; *seq=++nextSeq; return kIOReturnSuccess;
 }
 IOReturn queryFlipStatus(SweetFlipStatus*v){*v={};v->enabled=flipEnabled;v->fallback=flipFallback;v->activeAddress=activePA;v->completedSeq=completedSeq;v->submittedSeq=nextSeq;return 0;}
 void completeInHw(){activePA=lastFlipPA;completedSeq=nextSeq;assert(channel);channel->publish(frame,1000,SweetVsyncFrame,completedSeq,activePA,true);}
 IOReturn setPanelPower(bool on){if(channel)channel->publish(frame,0,on?SweetVsyncWaiting:SweetVsyncOff);return 0;}
 IOReturn attachVsync(SweetVsyncChannel*c){channel=c;c->retain();c->publish(frame,0,SweetVsyncWaiting);return 0;}
 void detachVsync(SweetVsyncChannel*c){if(channel==c)OSSafeReleaseNULL(channel);}
 void requestVsyncFallback(){}
 void free()override{OSSafeReleaseNULL(channel);}
};
static SweetDisplayBackend*published=nullptr;
struct SweetDisplayClient : OSObject {
 OSObject*owner=nullptr;IOWorkLoop*loop=nullptr;void(*cb)(OSObject*)=nullptr;
 static SweetDisplayClient*withOwner(OSObject*o,IOWorkLoop*w,void(*c)(OSObject*)){auto*p=new SweetDisplayClient;p->owner=o;p->loop=w;w->retain();p->cb=c;return p;}
 bool watch(){return true;} void stop(){}
 SweetDisplayBackend*copyBackend(){if(!published)return nullptr;published->retain();return published;}
 void fire(){cb(owner);}
 void free()override{loop->release();}
};
struct PE_Video {uint64_t v_baseAddr;uint32_t v_width,v_height,v_rowBytes;};
static void PE_current_console(PE_Video*v){*v={0x9d200000,1080,2340,4320};}
static int zcArg=1,flipArg=1;
static bool PE_parse_boot_argn(const char*k,void*p,size_t){
 int v=0;
 if(!strcmp(k,"sweetfbservice"))v=1;
 else if(!strcmp(k,"sweetmdss"))v=1;
 else if(!strcmp(k,"sweetfbpower"))v=1;
 else if(!strcmp(k,"sweetfbvsync"))v=1;
 else if(!strcmp(k,"sweetmdssirq"))v=2;
 else if(!strcmp(k,"sweetfbown"))v=2;
 else if(!strcmp(k,"sweetfbperf"))v=1;
 else if(!strcmp(k,"sweetfbflip"))v=flipArg;
 else if(!strcmp(k,"sweetfbzc"))v=zcArg;
 else if(!strcmp(k,"sweetfb_hz"))v=30;
 else return false;
 memcpy(p,&v,sizeof(v)); return true;
}
static uint64_t fakeTicks=1000000000ULL;
static uint64_t mach_absolute_time(){fakeTicks+=100000ULL;return fakeTicks;}
static void absolutetime_to_nanoseconds(uint64_t a,uint64_t*b){*b=a;}
static void clock_interval_to_deadline(uint32_t i,uint32_t s,AbsoluteTime*d){*d=mach_absolute_time()+uint64_t(i)*s;}
static SInt32 OSIncrementAtomic(volatile SInt32*p){return __atomic_fetch_add(p,1,__ATOMIC_RELAXED);}
static void proc_selfname(char*p,size_t n){snprintf(p,n,"backboardd");}
static int sweet_display_brightness_ready(){return 0;}
static bool sweet_log_level_enabled(unsigned){return false;}
static void quiet(const char*,...){}
#define IOLog quiet
#define SWEET_LOG_INFO quiet
#define SWEET_LOG_WARN quiet
#define SWEET_LOG_ERROR quiet
'''.replace('CHANNEL_IMPLEMENTATION', channel).replace('BUFFER_IMPLEMENTATION', BUFFER_FIXTURE)

    tests = r'''
static void testPut32(uint8_t *p, uint32_t off, uint32_t v){ memcpy(p + off, &v, 4); }
static void makeSwapRec(uint8_t *rec, uint32_t swapID, uint32_t surfID,
    uint32_t mask=1u, int32_t sx=0, int32_t sy=0, uint32_t sw=1125, uint32_t sh=2436,
    int32_t dx=0, int32_t dy=0, int32_t dw=1125, int32_t dh=2436, uint32_t surfID2=0){
 memset(rec, 0, SWEET_FB_SWAP_REC_SIZE);
 testPut32(rec, 0x50, swapID);
 testPut32(rec, 0x54, surfID);
 testPut32(rec, 0x58, surfID2);
 testPut32(rec, 0x104, mask);
 testPut32(rec, 0x64, (uint32_t)sx); testPut32(rec, 0x68, (uint32_t)sy);
 testPut32(rec, 0x6c, sw); testPut32(rec, 0x70, sh);
 testPut32(rec, 0xc4, (uint32_t)dx); testPut32(rec, 0xc8, (uint32_t)dy);
 testPut32(rec, 0xcc, (uint32_t)dw); testPut32(rec, 0xd0, (uint32_t)dh);
 if(surfID2){
  testPut32(rec, 0x64+16, 0); testPut32(rec, 0x68+16, 0); testPut32(rec, 0x6c+16, 1125); testPut32(rec, 0x70+16, 2436);
  testPut32(rec, 0xc4+16, 0); testPut32(rec, 0xc8+16, 0); testPut32(rec, 0xcc+16, 1125); testPut32(rec, 0xd0+16, 2436);
 }
}

static AppleCLCD *bootReady(SweetDisplayBackend *be){
 published = be;
 auto *fb = new AppleCLCD();
 IOService prov;
 assert(fb->start(&prov));
 fb->fDisplayClient->fire();
 // Pump 3 preflight audits + handoff activation
 be->activePA = fb->fScanoutPool->physical(0);
 fb->fScanoutAuditCount = 3;
 fb->fHardwareVsyncActive = true;
 fb->scanoutStep();
 assert(fb->fOwnScanoutActive && fb->fFlipActive);
 return fb;
}

int main(){
 // --- T1: Zero-copy direct scanout + exact crop CleanPoC_DcacheRegion + 0 copy-bytes ---
 {
  zcArg = 1; cleanCalls = 0;
  auto *be = new SweetDisplayBackend();
  auto *fb = bootReady(be);
  assert(fb->fZeroCopyActive);

  auto *s2 = new SweetSurface(2, 0xc6000000ULL);
  auto *s3 = new SweetSurface(3, 0xc7000000ULL);
  surfTable[2] = s2; surfTable[3] = s3;
  uint8_t rec[SWEET_FB_SWAP_REC_SIZE];

  // Swap 1 -> surface 2
  makeSwapRec(rec, 1, 2);
  fb->present(rec);
  assert(cleanCalls == 1);
  assert(lastCleanVA == s2->kernelAddress() + 48u * 4608u);
  assert(lastCleanLen == 2340u * 4608u);
  assert(be->flipSubmits == 1 && be->lastFlipPA == 0xc6000000ULL);
  assert(fb->fZcFlips == 1 && fb->fPerf.bytes == 0 && fb->fPerf.presents == 1);
  assert(fb->fZcPendingSurface == s2 && fb->fZcFrontSurface == nullptr);
  assert(s2->refs == 2); // surfTable + fZcPendingSurface

  // Complete flip 1 via PP0_TX_DONE
  be->completeInHw();
  fb->fHardwareEvent->pump();
  assert(!fb->fFlipInFlight);
  assert(fb->fZcPendingSurface == nullptr && fb->fZcFrontSurface == s2);
  assert(s2->refs == 2); // surfTable + fZcFrontSurface

  // T2a: Swap 2 -> surface 3 (alternating)
  makeSwapRec(rec, 2, 3);
  fb->present(rec);
  assert(cleanCalls == 2 && be->lastFlipPA == 0xc7000000ULL);
  assert(s2->refs == 2 && s3->refs == 2);
  be->completeInHw();
  fb->fHardwareEvent->pump();
  assert(fb->fZcFrontSurface == s3 && fb->fZcPendingSurface == nullptr);
  assert(s2->refs == 1); // old front released cleanly after PP0_TX_DONE!
  assert(s3->refs == 2);

  // T2b: Consecutive same-surface swap (surface 3 -> surface 3)
  makeSwapRec(rec, 3, 3);
  fb->present(rec);
  assert(s3->refs == 3); // surfTable + front + pending
  be->completeInHw();
  fb->fHardwareEvent->pump();
  assert(fb->fZcFrontSurface == s3 && s3->refs == 2);

  // T4: Display OFF while flip in-flight -> releases pending, KEEPS front pinned, audit verifies front PA!
  makeSwapRec(rec, 4, 2);
  fb->present(rec);
  assert(fb->fFlipInFlight && fb->fZcPendingSurface == s2 && s2->refs == 2);
  fb->resetFlipInFlight();
  assert(!fb->fFlipInFlight && fb->fZcPendingSurface == nullptr && s2->refs == 1);
  assert(fb->fZcFrontSurface == s3 && s3->refs == 2);
  // auditScanout expects s3->scanoutPhys() (be->activePA is still s3 = 0xc7000000)
  be->activePA = 0xc7000000ULL;
  fb->auditScanout();
  assert(!fb->fOwnScanoutFailed);

  // T3a: Fallback on non-contiguous surface (scanoutPhys == 0)
  auto *s4 = new SweetSurface(4, 0ULL);
  surfTable[4] = s4;
  makeSwapRec(rec, 5, 4);
  fb->present(rec);
  assert(fb->fZcCopyFallbacks == 1 && fb->fPerf.bytes == 1080u * 2340u * 4u);
  assert(!fb->fFlipPendingIsZc && be->lastFlipPA == fb->fScanoutPool->physical(1));
  be->completeInHw();
  fb->fHardwareEvent->pump();
  // Copy fallback completed -> old ZC front surface s3 must now be released!
  assert(fb->fZcFrontSurface == nullptr && s3->refs == 1);
  assert(fb->fFlipFrontIdx == 1);

  // T3b: Fallback on multi-layer swap (even if both surfaces are contiguous!)
  makeSwapRec(rec, 6, 2, 3u, 0, 0, 1125, 2436, 0, 0, 1125, 2436, 3);
  fb->present(rec);
  assert(fb->fZcCopyFallbacks == 2 && !fb->fFlipPendingIsZc);
  assert(be->lastFlipPA == fb->fScanoutPool->physical(0));
  be->completeInHw();
  fb->fHardwareEvent->pump();

  // T3c: Fallback on cropped source rect (sx != 0)
  makeSwapRec(rec, 7, 2, 1u, 10, 0, 1115, 2436, 0, 0, 1115, 2436);
  fb->present(rec);
  assert(fb->fZcCopyFallbacks == 3 && !fb->fFlipPendingIsZc);
  be->completeInHw();
  fb->fHardwareEvent->pump();

  // Cleanup: shutdownScanout releases everything cleanly
  makeSwapRec(rec, 8, 2);
  fb->present(rec);
  be->completeInHw();
  fb->fHardwareEvent->pump();
  assert(fb->fZcFrontSurface == s2 && s2->refs == 2);
  fb->shutdownScanout();
  assert(fb->fZcFrontSurface == nullptr && fb->fZcPendingSurface == nullptr);
  assert(s2->refs == 1 && s3->refs == 1 && s4->refs == 1);

  fb->stop(nullptr);
  fb->release();
  be->release();
  surfTable.clear();
  s2->release(); s3->release(); s4->release();
 }

 // --- T3d: sweetfbzc=0 kill-switch disables zero-copy completely ---
 {
  zcArg = 0; cleanCalls = 0;
  auto *be = new SweetDisplayBackend();
  auto *fb = bootReady(be);
  assert(!fb->fZeroCopyActive);
  auto *s2 = new SweetSurface(2, 0xc6000000ULL);
  surfTable[2] = s2;
  uint8_t rec[SWEET_FB_SWAP_REC_SIZE];
  makeSwapRec(rec, 1, 2);
  fb->present(rec);
  assert(cleanCalls == 0 && fb->fZcFlips == 0);
  assert(be->lastFlipPA == fb->fScanoutPool->physical(1));
  assert(fb->fPerf.bytes == 1080u * 2340u * 4u);
  be->completeInHw();
  fb->fHardwareEvent->pump();
  fb->stop(nullptr);
  fb->release();
  be->release();
  surfTable.clear();
  s2->release();
 }

 printf("ALL D2 ZERO-COPY TESTS PASSED! (live=%u raw=%u)\n", live.load(), rawBlocks.load());
 return 0;
}
'''
    return prelude + source + tests

def run_test(cpp_code, expect_pass=True, label='baseline'):
    with tempfile.TemporaryDirectory(prefix='mh2lm-d2-zc-') as td:
        td = Path(td)
        cpp = td / 'test.cpp'
        binp = td / 'test'
        cpp.write_text(cpp_code)
        flags = ['-std=c++17', '-g', '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                 f'-I{root}/bsd/dev']
        c = subprocess.run([os.environ.get('CXX', 'clang++-19'), *flags, str(cpp), '-o', str(binp)],
                           capture_output=True, text=True)
        if c.returncode != 0:
            if expect_pass:
                print(f'COMPILE FAIL [{label}]:\n{c.stderr[:3000]}')
                sys.exit(1)
            return False
        r = subprocess.run([str(binp)],
                           env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0', UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1'),
                           capture_output=True, text=True, timeout=60)
        if expect_pass:
            if r.returncode != 0:
                print(f'FAIL [{label}]: rc={r.returncode}\n{r.stdout}\n{r.stderr}')
                sys.exit(1)
            print(r.stdout.strip())
            return True
        else:
            return r.returncode != 0

run_test(build_cpp(), expect_pass=True, label='baseline')

# --- Targeted Mutation Suite ---
mutations = [
    ('MUT_SKIP_DCACHE_CLEAN', fb_src.replace('CleanPoC_DcacheRegion((vm_offset_t)(zva + 48u * 4608u), 2340u * 4608u);', '/* mutated */'), scan_inc),
    ('MUT_SKIP_SURFACE_RETAIN', fb_src.replace('zs->retain();\n\t\t\t\t\tOSSafeReleaseNULL(fZcPendingSurface);', '/* mutated */\n\t\t\t\t\tOSSafeReleaseNULL(fZcPendingSurface);'), scan_inc),
    ('MUT_ALLOW_MULTILAYER_ZC', fb_src.replace('if (activeLayers == 1u) {', 'if (activeLayers >= 1u) {'), scan_inc),
    ('MUT_IGNORE_ZC_BOOTARG', fb_src.replace('fZeroCopyRequested=fFlipRequested && zc!=0;', 'fZeroCopyRequested=fFlipRequested;'), scan_inc),
    ('MUT_DROP_FRONT_ON_SLEEP', fb_src, scan_inc.replace('OSSafeReleaseNULL(fZcPendingSurface);', 'OSSafeReleaseNULL(fZcPendingSurface); OSSafeReleaseNULL(fZcFrontSurface);')),
    ('MUT_AUDIT_IGNORES_ZC_FRONT', fb_src, scan_inc.replace('(fZcFrontSurface ? fZcFrontSurface->scanoutPhys() : fScanoutPool->physical(fFlipFrontIdx))', 'fScanoutPool->physical(fFlipFrontIdx)')),
    ('MUT_KEEP_OLD_ZC_FRONT_ON_COPY', fb_src, scan_inc.replace('fFlipFrontIdx=fFlipPendingIdx;\n   OSSafeReleaseNULL(fZcFrontSurface);', 'fFlipFrontIdx=fFlipPendingIdx;')),
]
killed = 0
for name, m_fb, m_scan in mutations:
    assert m_fb != fb_src or m_scan != scan_inc, f'mutation {name} had no effect'
    if run_test(build_cpp(m_fb, m_scan), expect_pass=False, label=name):
        killed += 1
    else:
        print(f'SURVIVED: {name}')
        sys.exit(1)
print(f'Mutation suite: {killed}/{len(mutations)} killed')
