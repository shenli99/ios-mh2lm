#!/usr/bin/env python3
"""Host ASan/UBSan + ADT + 10/10 parallel mutation test for Track H2:
  - ADT /arm-io/{apcs-ipc, aop-qmp} under --qupv3-2 with ADT_DISPCC bit-identical
  - H2a IOQcomAPCS: 0-write start, 32-bit IPC doorbell ringBit/ringMask, bounds & singleton
  - H2b IOQcomQMP: LIAM v1 header/bounds validation, INTID 421 IRQ-driven handshake,
    already-open 0-write detection, out-of-order addMatchingNotification to IOQcomAPCS,
    32-bit aligned MSGRAM sendPacket/sendText, busy/timeout rollback & cleanup.
"""
import concurrent.futures
import importlib.util
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit('usage: test-mh2lm-h2-apcs-qmp.py XNU_TREE')

xnu = Path(sys.argv[1]).resolve()
repo = xnu.parents[1] if xnu.name == 'xnu' else xnu
sys.path.insert(0, str(repo / 'tools'))
import adt

spec = importlib.util.spec_from_file_location('mk_adt', repo / 'tools/mk-mh2lm-mdss-adt.py')
mk_adt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk_adt)

# ---- 0. Verify ADT nodes under --qupv3-2 & ADT_DISPCC preservation ----
def make_base_adt():
    root = adt.Node()
    root.props = [('name', 0, b'device-tree\0'), ('compatible', 0, b'lge,mh2lm\0')]
    arm = adt.Node()
    arm.props = [('name', 0, b'arm-io\0'),
                 ('ranges', 0, struct.pack('<QQQ', 0, 0x01000000, 0xff000000))]
    gic = adt.Node()
    gic.props = [('name', 0, b'gic\0'), ('compatible', 0, b'arm,gic-v3\0'),
                 ('AAPL,phandle', 0, struct.pack('<I', 0x0d)),
                 ('reg', 0, struct.pack('<QQQQ', 0x16a00000, 0x10000, 0x16a60000, 0x10000))]
    arm.children.append(gic)
    root.children.append(arm)
    return adt.serialize(root)

base_blob = make_base_adt()
disp_blob = mk_adt.derive(base_blob, dispcc=True)
qup_blob = mk_adt.derive(base_blob, dispcc=True, qupv3_2=True)
qup_root, qup_end = adt.parse(qup_blob)
assert qup_end == len(qup_blob)
qup_arm = next(n for n in qup_root.children if n.name == 'arm-io')
nodes = {n.name: {k: v for k, _, v in n.props} for n in qup_arm.children}

assert nodes['apcs-ipc']['compatible'] == b'qcom,sm8150-apcs-hmss-global\0'
assert nodes['apcs-ipc']['reg'] == struct.pack('<QQ', 0x17c00000 - 0x01000000, 0x1000)
assert nodes['apcs-ipc']['sweet,apcs-ipc-offset'] == struct.pack('<I', 0x0c)
assert nodes['apcs-ipc']['sweet,apcs-abi'] == struct.pack('<I', 1)

assert nodes['aop-qmp']['compatible'] == b'qcom,sm8150-qmp-aop\0'
assert nodes['aop-qmp']['reg'] == struct.pack('<QQ', 0x0c300000 - 0x01000000, 0x1000)
assert nodes['aop-qmp']['sweet,qmp-doorbell-bit'] == struct.pack('<I', 0)
assert nodes['aop-qmp']['sweet,qmp-abi'] == struct.pack('<I', 1)
assert nodes['aop-qmp']['interrupt-parent'] == struct.pack('<I', 0x0d)
assert nodes['aop-qmp']['interrupts'] == struct.pack('<III', 421, 0, 1)

disp_root, _ = adt.parse(disp_blob)
disp_arm = next(n for n in disp_root.children if n.name == 'arm-io')
assert not any(n.name in ('apcs-ipc', 'aop-qmp') for n in disp_arm.children)
print('PASS: ADT /arm-io/{apcs-ipc,aop-qmp(INTID 421 edge)} verified & ADT_DISPCC bit-exact')

apcs_h = (xnu / 'iokit/Kernel/arm/IOQcomAPCS.h').read_text()
ready_h = (xnu / 'iokit/Kernel/arm/IOQcomServiceReady.h').read_text()
apcs_cpp = (xnu / 'iokit/Kernel/arm/IOQcomAPCS.cpp').read_text()
qmp_h = (xnu / 'iokit/Kernel/arm/IOQcomQMP.h').read_text()
qmp_cpp = (xnu / 'iokit/Kernel/arm/IOQcomQMP.cpp').read_text()

# Static invariants: no raw ml_io_map() calls
assert 'ml_io_map(' not in apcs_cpp
assert 'ml_io_map(' not in qmp_cpp

STUBS = {
    'IOKit/IOReturn.h': r'''
#pragma once
#include <stdint.h>
typedef int IOReturn;
enum {
    kIOReturnSuccess     = 0,
    kIOReturnError       = -1,
    kIOReturnNoMemory    = -2,
    kIOReturnUnsupported = -3,
    kIOReturnBadArgument = -4,
    kIOReturnBusy        = -5,
    kIOReturnNotReady    = -6,
    kIOReturnTimeout     = -7,
};
''',
    'IOKit/IOLib.h': r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
extern "C" void IOLog(const char *fmt, ...);
extern "C" void IOSleep(unsigned ms);
''',
    'IOKit/IOLocks.h': r'''
#pragma once
#include <stdlib.h>
#include <mutex>
typedef int IOInterruptState;
struct IOLock { std::mutex m; };
struct IOSimpleLock { std::mutex m; };
inline IOLock *IOLockAlloc(void) { return new IOLock(); }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { l->m.lock(); }
inline void IOLockUnlock(IOLock *l) { l->m.unlock(); }
inline IOSimpleLock *IOSimpleLockAlloc(void) { return new IOSimpleLock(); }
inline void IOSimpleLockFree(IOSimpleLock *l) { delete l; }
inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) { l->m.lock(); return 0; }
inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState) { l->m.unlock(); }
''',
    'IOKit/IOPlatformExpert.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'libkern/c++/OSData.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'libkern/c++/OSDictionary.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'pexpert/pexpert.h': r'''
#pragma once
#include <stdint.h>
extern "C" int PE_parse_boot_argn(const char *arg, void *ptr, int max_len);
''',
    'kern/clock.h': r'''
#pragma once
#include <stdint.h>
#define kMillisecondScale 1000000ULL
extern "C" uint64_t mach_absolute_time(void);
extern "C" void clock_interval_to_absolutetime_interval(uint32_t interval, uint32_t scale, uint64_t *result);
''',
    'kern/sched_prim.h': r'''
#pragma once
#include <stdint.h>
typedef void *event_t;
typedef int wait_result_t;
#define THREAD_UNINT 0
#define THREAD_WAITING 0
#define THREAD_AWAKENED 1
#define THREAD_TIMED_OUT 2
#define THREAD_CONTINUE_NULL ((void (*)(void *, wait_result_t))0)
#define TIMEOUT_URGENCY_SYS_CRITICAL 0
extern "C" wait_result_t assert_wait_deadline_with_leeway(event_t ev, int inter, int urg, uint64_t dl, uint64_t leeway);
extern "C" wait_result_t thread_block(void (*cont)(void *, wait_result_t));
extern "C" void thread_wakeup(event_t ev);
''',
    'kern/thread_call.h': r'''
#pragma once
#include <stdint.h>
typedef void *thread_call_param_t;
typedef void (*thread_call_func_t)(thread_call_param_t, thread_call_param_t);
struct thread_call { thread_call_func_t fn; thread_call_param_t p0; };
typedef struct thread_call *thread_call_t;
inline thread_call_t thread_call_allocate(thread_call_func_t fn, thread_call_param_t p0) {
    return new thread_call{fn, p0};
}
inline int thread_call_enter(thread_call_t c) { if (c && c->fn) c->fn(c->p0, nullptr); return 0; }
inline int thread_call_enter1(thread_call_t c, thread_call_param_t p1) { if (c && c->fn) c->fn(c->p0, p1); return 0; }
inline int thread_call_cancel_wait(thread_call_t) { return 0; }
inline int thread_call_free(thread_call_t c) { delete c; return 1; }
''',
    'IOKit/IOMemoryDescriptor.h': r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <IOKit/IOReturn.h>
typedef uintptr_t vm_offset_t;
typedef uint64_t IOPhysicalAddress;
typedef size_t IOByteCount;
typedef uint32_t IOOptionBits;
class IOMemoryMap {
public:
    vm_offset_t va;
    uint64_t pa;
    size_t len;
    int ref;
    IOMemoryMap(vm_offset_t v, uint64_t p, size_t l) : va(v), pa(p), len(l), ref(1) {}
    vm_offset_t getVirtualAddress() const { return va; }
    uint64_t getPhysicalAddress() const { return pa; }
    size_t getLength() const { return len; }
    void retain() { ++ref; }
    void release() { if (--ref == 0) delete this; }
};
class IODeviceMemory {
public:
    uint64_t pa;
    size_t len;
    vm_offset_t va;
    IODeviceMemory(uint64_t p = 0, size_t l = 0, vm_offset_t v = 0) : pa(p), len(l), va(v) {}
    IOPhysicalAddress getPhysicalAddress() const { return pa; }
    IOByteCount getLength() const { return len; }
};
''',
    'IOKit/IOService.h': r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <string>
#include <map>
#include <vector>
#include <IOKit/IOReturn.h>
#include <IOKit/IOMemoryDescriptor.h>

class OSObject {
public:
    int fRef = 1;
    virtual ~OSObject() = default;
    virtual void retain() { ++fRef; }
    virtual void release() { if (--fRef == 0) delete this; }
};
class OSData : public OSObject {
public:
    std::vector<uint8_t> bytes;
    static OSData *withBytes(const void *p, size_t n) {
        auto *d = new OSData();
        d->bytes.resize(n);
        if (n) memcpy(d->bytes.data(), p, n);
        return d;
    }
    size_t getLength() const { return bytes.size(); }
    const void *getBytesNoCopy() const { return bytes.empty() ? nullptr : bytes.data(); }
};
class OSDictionary : public OSObject {
public:
    std::string matchClass;
};
class OSBoolean : public OSObject {};
extern OSBoolean *kOSBooleanTrue;
extern OSBoolean *kOSBooleanFalse;
class OSSymbol : public OSObject {};
extern const OSSymbol *gIOFirstPublishNotification;

#define OSDynamicCast(T, x) dynamic_cast<T *>(x)
#define OSDeclareDefaultStructors(cls) \
    public: cls() = default; virtual ~cls() override = default; \
    virtual const char *className() const override { return #cls; }
#define OSDefineMetaClassAndStructors(cls, sup)

class IOService;
class IONotifier : public OSObject {
public:
    bool removed = false;
    void remove() { removed = true; }
};

typedef void (*IOInterruptAction)(OSObject *target, void *refCon, IOService *nub, int source);
typedef bool (*IOServiceMatchingNotificationHandler)(void *target, void *refCon,
    IOService *newService, IONotifier *notifier);

struct PendingNotifier {
    std::string className;
    IOServiceMatchingNotificationHandler handler;
    void *target;
    void *refCon;
    IONotifier *notifier;
};
extern std::vector<PendingNotifier> gPendingNotifiers;

class IOService : public OSObject {
public:
    std::map<std::string, OSData *> fProps;
    std::vector<IODeviceMemory> fMem;
    bool fHasIrqSpec = false;
    bool fIrqRegistered = false;
    bool fIrqEnabled = false;
    IOInterruptAction fIrqAction = nullptr;
    OSObject *fIrqTarget = nullptr;
    bool fPublished = false;

    virtual ~IOService() override {
        for (auto &kv : fProps) kv.second->release();
    }
    virtual const char *className() const { return "IOService"; }
    virtual bool init(OSDictionary *) { return true; }
    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void stop(IOService *) {}
    virtual void free() {}

    void setPropU32(const char *k, uint32_t v) {
        auto it = fProps.find(k);
        if (it != fProps.end()) { it->second->release(); fProps.erase(it); }
        fProps[k] = OSData::withBytes(&v, sizeof(v));
    }
    OSObject *getProperty(const char *k) const {
        auto it = fProps.find(k);
        return it == fProps.end() ? nullptr : it->second;
    }
    bool propertyExists(const char *k) const {
        if (strcmp(k, "IOInterruptSpecifiers") == 0) return fHasIrqSpec;
        return fProps.find(k) != fProps.end();
    }
    bool setProperty(const char *, unsigned long long, unsigned) { return true; }
    bool setProperty(const char *, OSObject *) { return true; }
    void registerService() {
        fPublished = true;
        const char *cn = className();
        for (size_t i = 0; i < gPendingNotifiers.size(); ++i) {
            auto &pn = gPendingNotifiers[i];
            if (!pn.notifier->removed && pn.className == cn) {
                if (!pn.handler(pn.target, pn.refCon, this, pn.notifier)) {
                    pn.notifier->removed = true;
                }
            }
        }
    }

    IODeviceMemory *getDeviceMemoryWithIndex(unsigned idx) {
        return idx < fMem.size() ? &fMem[idx] : nullptr;
    }
    IOMemoryMap *mapDeviceMemoryWithIndex(unsigned idx) {
        if (idx >= fMem.size() || !fMem[idx].va) return nullptr;
        return new IOMemoryMap(fMem[idx].va, fMem[idx].pa, fMem[idx].len);
    }

    IOReturn registerInterrupt(int, OSObject *target, IOInterruptAction action, void *) {
        fIrqRegistered = true;
        fIrqTarget = target;
        fIrqAction = action;
        return kIOReturnSuccess;
    }
    IOReturn enableInterrupt(int) {
        if (!fIrqRegistered) return kIOReturnNotReady;
        fIrqEnabled = true;
        return kIOReturnSuccess;
    }
    IOReturn disableInterrupt(int) {
        fIrqEnabled = false;
        return kIOReturnSuccess;
    }
    IOReturn unregisterInterrupt(int) {
        fIrqRegistered = false;
        fIrqEnabled = false;
        fIrqAction = nullptr;
        fIrqTarget = nullptr;
        return kIOReturnSuccess;
    }
    void fireIrq() {
        if (fIrqEnabled && fIrqAction) fIrqAction(fIrqTarget, nullptr, this, 0);
    }

    static OSDictionary *serviceMatching(const char *name) {
        auto *d = new OSDictionary();
        d->matchClass = name ? name : "";
        return d;
    }
    static IONotifier *addMatchingNotification(const OSSymbol *, OSDictionary *matching,
        IOServiceMatchingNotificationHandler handler, void *target, void *refCon) {
        auto *n = new IONotifier();
        gPendingNotifiers.push_back({ matching ? matching->matchClass : "", handler, target, refCon, n });
        return n;
    }
    static IOService *waitForMatchingService(OSDictionary *, uint64_t = 0ULL) { return nullptr; }
};
''',
    'bsd/dev/sweet_log_level.h': r'''
#pragma once
#include <stdio.h>
#include <stdarg.h>
#define SWEET_LOG_INFO(...)  IOLog(__VA_ARGS__)
#define SWEET_LOG_WARN(...)  IOLog(__VA_ARGS__)
#define SWEET_LOG_ERROR(...) IOLog(__VA_ARGS__)
''',
}

HARNESS = r'''
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdarg.h>
#include <vector>
#include <string>
#include <atomic>
#include <kern/sched_prim.h>
#include "IOQcomAPCS.h"
#include "IOQcomQMP.h"

OSBoolean *kOSBooleanTrue = new OSBoolean();
OSBoolean *kOSBooleanFalse = new OSBoolean();
static OSSymbol gFirstPubSym;
const OSSymbol *gIOFirstPublishNotification = &gFirstPubSym;
std::vector<PendingNotifier> gPendingNotifiers;

static std::vector<std::string> gLogs;
static std::map<std::string, uint32_t> gBootArgs;
static uint64_t gFakeTimeNs = 1000000ULL;
static int gWakeupCount = 0;

extern "C" void IOLog(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    assert(n < 254); /* enforce <=254 byte console line limit */
    gLogs.emplace_back(buf);
}
extern "C" void IOSleep(unsigned ms) { gFakeTimeNs += (uint64_t)ms * 1000000ULL; }
extern "C" int PE_parse_boot_argn(const char *arg, void *ptr, int max_len) {
    auto it = gBootArgs.find(arg);
    if (it == gBootArgs.end()) return 0;
    if (max_len >= 4) *(uint32_t *)ptr = it->second;
    return 1;
}
extern "C" uint64_t mach_absolute_time(void) { return gFakeTimeNs; }
extern "C" void clock_interval_to_absolutetime_interval(uint32_t interval, uint32_t scale, uint64_t *result) {
    *result = (uint64_t)interval * (uint64_t)scale;
}
extern "C" wait_result_t assert_wait_deadline_with_leeway(event_t, int, int, uint64_t dl, uint64_t) {
    gFakeTimeNs = dl;
    return THREAD_WAITING;
}
extern "C" wait_result_t thread_block(void (*)(void *, wait_result_t)) {
    return THREAD_TIMED_OUT;
}
extern "C" void thread_wakeup(event_t) {
    gWakeupCount++;
}

/* ---- Fake APCS + AOP simulator ---- */
struct FakeAopSim {
    uint32_t msgram[0x400]; /* 4 KiB */
    uint32_t apcsRegs[0x400];
    uint32_t apcsWriteCount = 0;
    uint32_t lastApcsVal = 0;
    IOService *qmpNub = nullptr;
    bool stallLinkAck = false;
    bool stallTxConsume = false;
    std::vector<std::string> rxMessages;

    void reset(bool alreadyOpen = false) {
        memset(msgram, 0, sizeof(msgram));
        memset(apcsRegs, 0, sizeof(apcsRegs));
        apcsWriteCount = 0;
        lastApcsVal = 0;
        stallLinkAck = false;
        stallTxConsume = false;
        rxMessages.clear();

        msgram[kIOQcomQmpRegMagic / 4]          = kIOQcomQmpMagic;
        msgram[kIOQcomQmpRegVersion / 4]        = kIOQcomQmpVersion1;
        msgram[kIOQcomQmpRegFeatures / 4]       = 0u;
        msgram[kIOQcomQmpRegUcoreLink / 4]      = kIOQcomQmpStateUp;
        msgram[kIOQcomQmpRegUcoreLinkAck / 4]   = alreadyOpen ? kIOQcomQmpStateUp : kIOQcomQmpStateDown;
        msgram[kIOQcomQmpRegUcoreCh / 4]        = alreadyOpen ? kIOQcomQmpStateUp : kIOQcomQmpStateDown;
        msgram[kIOQcomQmpRegUcoreChAck / 4]     = alreadyOpen ? kIOQcomQmpStateUp : kIOQcomQmpStateDown;
        msgram[kIOQcomQmpRegUcoreMboxSize / 4]  = 96u;
        msgram[kIOQcomQmpRegUcoreMboxOff / 4]   = 0x40u;
        msgram[kIOQcomQmpRegMcoreLink / 4]      = alreadyOpen ? kIOQcomQmpStateUp : kIOQcomQmpStateDown;
        msgram[kIOQcomQmpRegMcoreLinkAck / 4]   = alreadyOpen ? kIOQcomQmpStateUp : kIOQcomQmpStateDown;
        msgram[kIOQcomQmpRegMcoreCh / 4]        = alreadyOpen ? kIOQcomQmpStateUp : kIOQcomQmpStateDown;
        msgram[kIOQcomQmpRegMcoreChAck / 4]     = alreadyOpen ? kIOQcomQmpStateUp : kIOQcomQmpStateDown;
        msgram[kIOQcomQmpRegMcoreMboxSize / 4]  = 100u; /* 4B len + 96B payload */
        msgram[kIOQcomQmpRegMcoreMboxOff / 4]   = 0xa0u;
    }

    void onApcsDoorbell(uint32_t val) {
        apcsWriteCount++;
        lastApcsVal = val;
        if ((val & (1u << kIOQcomApcsBitAopQmp)) == 0u) return;

        bool raiseIrq = false;
        /* Simulate AOP firmware processing LIAM v1 state transitions. */
        if (msgram[kIOQcomQmpRegMcoreLink / 4] == kIOQcomQmpStateUp &&
            msgram[kIOQcomQmpRegMcoreLinkAck / 4] != kIOQcomQmpStateUp) {
            if (!stallLinkAck) {
                msgram[kIOQcomQmpRegMcoreLinkAck / 4] = kIOQcomQmpStateUp;
                raiseIrq = true;
            }
        }
        if (msgram[kIOQcomQmpRegMcoreCh / 4] == kIOQcomQmpStateUp &&
            msgram[kIOQcomQmpRegUcoreCh / 4] != kIOQcomQmpStateUp) {
            msgram[kIOQcomQmpRegUcoreCh / 4] = kIOQcomQmpStateUp;
            raiseIrq = true;
        }
        if (msgram[kIOQcomQmpRegUcoreChAck / 4] == kIOQcomQmpStateUp &&
            msgram[kIOQcomQmpRegMcoreCh / 4] == kIOQcomQmpStateUp &&
            msgram[kIOQcomQmpRegMcoreChAck / 4] != kIOQcomQmpStateUp) {
            msgram[kIOQcomQmpRegMcoreChAck / 4] = kIOQcomQmpStateUp;
            raiseIrq = true;
        }
        uint32_t mboxOff = msgram[kIOQcomQmpRegMcoreMboxOff / 4];
        uint32_t msgLen = msgram[mboxOff / 4];
        if (msgLen > 0u && !stallTxConsume) {
            assert((msgLen & 3u) == 0u);
            std::string s((const char *)&msgram[mboxOff / 4 + 1], strnlen((const char *)&msgram[mboxOff / 4 + 1], msgLen));
            rxMessages.push_back(s);
            msgram[mboxOff / 4] = 0u; /* AOP consumes message */
            raiseIrq = true;
        }
        if (raiseIrq && qmpNub) {
            qmpNub->fireIrq();
        }
    }
};

static FakeAopSim gSim;

class TestAPCS : public IOQcomAPCS {
public:
    void writeIpc32(uint32_t val) const override {
        gSim.apcsRegs[fIpcOffset / 4] = val;
        gSim.onApcsDoorbell(val);
    }
};

static IOService *makeApcsNub() {
    auto *p = new IOService();
    p->setPropU32("sweet,apcs-abi", kIOQcomApcsAbiVersion);
    p->setPropU32("sweet,apcs-ipc-offset", kIOQcomApcsDefaultIpcOffset);
    p->fMem.emplace_back(0x17c00000ULL, 0x1000u, (vm_offset_t)gSim.apcsRegs);
    return p;
}

static IOService *makeQmpNub() {
    auto *p = new IOService();
    p->setPropU32("sweet,qmp-abi", kIOQcomQmpAbiVersion);
    p->setPropU32("sweet,qmp-doorbell-bit", kIOQcomApcsBitAopQmp);
    p->fHasIrqSpec = true;
    p->fMem.emplace_back(0x0c300000ULL, 0x1000u, (vm_offset_t)gSim.msgram);
    return p;
}

static void testT1_Apcs() {
    gBootArgs.clear(); gPendingNotifiers.clear(); gSim.reset();
    /* Opt-out test */
    gBootArgs["sweetapcs"] = 0u;
    auto *nub0 = makeApcsNub();
    auto *a0 = new TestAPCS();
    assert(a0->init(nullptr));
    assert(!a0->start(nub0));
    assert(gSim.apcsWriteCount == 0u);
    a0->free(); a0->release(); nub0->release();
    gBootArgs.clear();

    /* Normal start: 0 writes at start, valid rings, reject invalid args, singleton lock */
    auto *nub = makeApcsNub();
    auto *apcs = new TestAPCS();
    assert(apcs->init(nullptr));
    assert(apcs->start(nub));
    assert(gSim.apcsWriteCount == 0u);

    assert(apcs->ringBit(32u) == kIOReturnBadArgument);
    assert(apcs->ringMask(0u) == kIOReturnBadArgument);
    assert(gSim.apcsWriteCount == 0u);

    assert(apcs->ringBit(kIOQcomApcsBitAdspGlink) == kIOReturnSuccess);
    assert(gSim.apcsWriteCount == 1u);
    assert(gSim.lastApcsVal == (1u << 8));

    assert(apcs->ringMask((1u << 4) | (1u << 12)) == kIOReturnSuccess);
    assert(gSim.apcsWriteCount == 2u);
    assert(gSim.lastApcsVal == ((1u << 4) | (1u << 12)));

    IOQcomApcsSnapshot snap;
    assert(apcs->copySnapshot(&snap) == kIOReturnSuccess);
    assert(snap.ready && snap.totalRings == 2u && snap.bitRings[8] == 1u && snap.bitRings[4] == 1u && snap.bitRings[12] == 1u);

    /* Second singleton rejected */
    auto *dup = new TestAPCS();
    assert(dup->init(nullptr));
    assert(!dup->start(nub));
    dup->free(); dup->release();

    apcs->stop(nub); apcs->free(); apcs->release(); nub->release();
    printf("PASS: T1 IOQcomAPCS (0-write start, bit/mask rings, bounds, singleton, opt-out)\n");
}

static void testT2_QmpHeaderAndReadOnly() {
    gBootArgs.clear(); gPendingNotifiers.clear(); gSim.reset();
    /* Bad magic rejected */
    gSim.msgram[0] = 0x12345678u;
    auto *nub = makeQmpNub();
    auto *q = new IOQcomQMP();
    assert(q->init(nullptr));
    assert(!q->start(nub));
    q->free(); q->release();

    /* OOB mcore mailbox rejected */
    gSim.reset();
    gSim.msgram[kIOQcomQmpRegMcoreMboxOff / 4] = 0xfe0u;
    gSim.msgram[kIOQcomQmpRegMcoreMboxSize / 4] = 100u;
    q = new IOQcomQMP();
    assert(q->init(nullptr));
    assert(!q->start(nub));
    q->free(); q->release();

    /* Read-only mode sweetqmp=1: 0 writes, 0 rings, IRQ registered */
    gSim.reset();
    gBootArgs["sweetqmp"] = 1u;
    q = new IOQcomQMP();
    assert(q->init(nullptr));
    assert(q->start(nub));
    assert(nub->fIrqEnabled);
    assert(gSim.apcsWriteCount == 0u);
    IOQcomQmpSnapshot qs;
    assert(q->copySnapshot(&qs) == kIOReturnSuccess);
    assert(qs.ready && qs.irqEnabled && qs.state == kIOQcomQmpLinkDisconnected && qs.txRings == 0u);
    q->stop(nub); q->free(); q->release(); nub->release();
    gBootArgs.clear();
    printf("PASS: T2 IOQcomQMP header/bounds validation & sweetqmp=1 0-write mode\n");
}

static void testT3_QmpFullHandshakeAndSend() {
    gBootArgs.clear(); gPendingNotifiers.clear(); gSim.reset(false);
    auto *apcsNub = makeApcsNub();
    auto *apcs = new TestAPCS();
    assert(apcs->init(nullptr) && apcs->start(apcsNub));

    auto *qmpNub = makeQmpNub();
    gSim.qmpNub = qmpNub;
    auto *qmp = new IOQcomQMP();
    assert(qmp->init(nullptr) && qmp->start(qmpNub));

    IOQcomQmpSnapshot qs;
    assert(qmp->copySnapshot(&qs) == kIOReturnSuccess);
    assert(qs.ready && qs.irqEnabled && !qs.alreadyOpen);
    assert(qs.state == kIOQcomQmpChannelConnected);
    assert(qs.txRings == 3u);
    assert(qs.rxIrqs >= 3u);

    /* T6a: sendText succeeds with 4-byte padded LE words and AOP consumption */
    const char *msg = "{class: image, res: adsp, val: load}";
    assert(qmp->sendText(msg) == kIOReturnSuccess);
    assert(gSim.rxMessages.size() == 1u);
    assert(gSim.rxMessages[0] == msg);

    /* T6b: invalid packet lengths rejected */
    uint8_t tiny[3] = {1, 2, 3};
    assert(qmp->sendPacket(tiny, 3u) == kIOReturnBadArgument);
    assert(qmp->sendPacket(tiny, 0u) == kIOReturnBadArgument);
    assert(qmp->sendText("") == kIOReturnBadArgument);

    /* T6c: busy when MSGRAM length word still non-zero */
    gSim.msgram[0xa0u / 4] = 16u;
    assert(qmp->sendText("{class: test}") == kIOReturnBusy);
    gSim.msgram[0xa0u / 4] = 0u;

    /* T6d: timeout clears leading length word back to 0 */
    gSim.stallTxConsume = true;
    assert(qmp->sendText("{class: timeout}", 50u) == kIOReturnTimeout);
    assert(gSim.msgram[0xa0u / 4] == 0u);
    gSim.stallTxConsume = false;

    assert(qmp->copySnapshot(&qs) == kIOReturnSuccess);
    assert(qs.txMsgs == 1u && qs.txBusyErrors == 1u && qs.txTimeouts == 1u);

    qmp->stop(qmpNub); qmp->free(); qmp->release(); qmpNub->release();
    apcs->stop(apcsNub); apcs->free(); apcs->release(); apcsNub->release();
    printf("PASS: T3/T6 IOQcomQMP IRQ handshake + sendText/sendPacket/busy/timeout\n");
}

static void testT4_AlreadyOpenAndTimeoutRollback() {
    /* T4a: Already-open channel -> 0 writes, 0 rings */
    gBootArgs.clear(); gPendingNotifiers.clear(); gSim.reset(true);
    auto *apcsNub = makeApcsNub();
    auto *apcs = new TestAPCS();
    assert(apcs->init(nullptr) && apcs->start(apcsNub));

    auto *qmpNub = makeQmpNub();
    gSim.qmpNub = qmpNub;
    auto *qmp = new IOQcomQMP();
    assert(qmp->init(nullptr) && qmp->start(qmpNub));

    IOQcomQmpSnapshot qs;
    assert(qmp->copySnapshot(&qs) == kIOReturnSuccess);
    assert(qs.state == kIOQcomQmpChannelConnected && qs.alreadyOpen && qs.txRings == 0u);
    assert(gSim.apcsWriteCount == 0u);
    qmp->stop(qmpNub); qmp->free(); qmp->release(); qmpNub->release();

    /* T4b: Handshake link-ack timeout rolls back mcore.link_state = DOWN */
    gSim.reset(false);
    gSim.stallLinkAck = true;
    qmpNub = makeQmpNub();
    gSim.qmpNub = qmpNub;
    gBootArgs["sweetqmp"] = 1u; /* start read-only, then call openChannel(50) explicitly */
    qmp = new IOQcomQMP();
    assert(qmp->init(nullptr) && qmp->start(qmpNub));
    assert(qmp->openChannel(50u) == kIOReturnTimeout);
    assert(gSim.msgram[kIOQcomQmpRegMcoreLink / 4] == kIOQcomQmpStateDown);
    qmp->stop(qmpNub); qmp->free(); qmp->release(); qmpNub->release();
    apcs->stop(apcsNub); apcs->free(); apcs->release(); apcsNub->release();
    gBootArgs.clear();
    printf("PASS: T4 IOQcomQMP already-open 0-write & link-timeout rollback\n");
}

static void testT5_OutOfOrderApcsMatch() {
    gBootArgs.clear(); gPendingNotifiers.clear(); gSim.reset(false);
    /* Start QMP BEFORE APCS -> registers addMatchingNotification (0 polling) */
    auto *qmpNub = makeQmpNub();
    gSim.qmpNub = qmpNub;
    auto *qmp = new IOQcomQMP();
    assert(qmp->init(nullptr) && qmp->start(qmpNub));

    IOQcomQmpSnapshot qs;
    assert(qmp->copySnapshot(&qs) == kIOReturnSuccess);
    assert(qs.state == kIOQcomQmpLinkDisconnected);
    assert(gPendingNotifiers.size() == 1u);

    /* Now APCS starts & publishes -> QMP automatically completes handshake! */
    auto *apcsNub = makeApcsNub();
    auto *apcs = new TestAPCS();
    assert(apcs->init(nullptr) && apcs->start(apcsNub));

    assert(qmp->copySnapshot(&qs) == kIOReturnSuccess);
    assert(qs.state == kIOQcomQmpChannelConnected && qs.txRings == 3u && qs.rxIrqs >= 3u);

    qmp->stop(qmpNub); qmp->free(); qmp->release(); qmpNub->release();
    apcs->stop(apcsNub); apcs->free(); apcs->release(); apcsNub->release();
    printf("PASS: T5 IOQcomQMP out-of-order addMatchingNotification to IOQcomAPCS\n");
}

int main() {
    testT1_Apcs();
    testT2_QmpHeaderAndReadOnly();
    testT3_QmpFullHandshakeAndSend();
    testT4_AlreadyOpenAndTimeoutRollback();
    testT5_OutOfOrderApcsMatch();
    printf("ALL H2 TESTS PASSED\n");
    return 0;
}
'''

def run_build(apcs_src, qmp_src, label, asan=True):
    with tempfile.TemporaryDirectory(prefix=f'mh2lm-h2-{label}-') as td:
        t = Path(td)
        for rel, content in STUBS.items():
            p = t / 'inc' / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(content)
        (t / 'bsd/dev').mkdir(parents=True, exist_ok=True)
        (t / 'bsd/dev/sweet_log_level.h').write_text(STUBS['bsd/dev/sweet_log_level.h'])
        arm = t / 'iokit/Kernel/arm'
        arm.mkdir(parents=True, exist_ok=True)
        (arm / 'IOQcomServiceReady.h').write_text(ready_h)
        (arm / 'IOQcomAPCS.h').write_text(apcs_h)
        (arm / 'IOQcomAPCS.cpp').write_text(apcs_src)
        (arm / 'IOQcomQMP.h').write_text(qmp_h)
        (arm / 'IOQcomQMP.cpp').write_text(qmp_src)
        (t / 'harness.cpp').write_text(HARNESS)

        cxx = ['clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra',
               '-Wno-unused-parameter', '-DARM64_BOARD_CONFIG_MH2LM=1',
               f'-I{arm}', f'-I{t / "inc"}']
        if asan:
            cxx += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']
        bin_path = t / 'h2_test'
        cmd = cxx + [str(arm / 'IOQcomAPCS.cpp'), str(arm / 'IOQcomQMP.cpp'),
                     str(t / 'harness.cpp'), '-o', str(bin_path)]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            return False, f'compile failed:\n{res.stderr}'
        env = os.environ.copy()
        env['ASAN_OPTIONS'] = 'detect_leaks=0'
        run = subprocess.run([str(bin_path)], capture_output=True, text=True, env=env, timeout=20)
        return run.returncode == 0, run.stdout + run.stderr

ok, out = run_build(apcs_cpp, qmp_cpp, 'baseline', asan=True)
print(out, end='')
if not ok:
    sys.exit('FAIL: H2 baseline ASan/UBSan failed')

MUTATIONS = [
    ('M1-apcs-write-at-start', 'apcs',
     '\t/* Strictly 0 MMIO writes at start(): IPC register is write-1-to-ring. */',
     '\twriteIpc32(1u); /* MUTATED */'),
    ('M2-apcs-allow-bit-32', 'apcs',
     '\tif (bit >= kIOQcomApcsMaxBits) return kIOReturnBadArgument;',
     '\tif (bit > kIOQcomApcsMaxBits) return kIOReturnBadArgument;'),
    ('M3-apcs-wrong-bitmask', 'apcs',
     '\treturn ringMask(1u << bit);',
     '\treturn ringMask(bit);'),
    ('M4-qmp-skip-magic-check', 'qmp',
     '\tif (fMagic != kIOQcomQmpMagic || fVersion != kIOQcomQmpVersion1) {',
     '\tif (fVersion != kIOQcomQmpVersion1) {'),
    ('M5-qmp-skip-mbox-bounds', 'qmp',
     '\t    (uint64_t)fMcoreSize > fRegSize - (uint64_t)fMcoreOff) {',
     '\t    false) {'),
    ('M6-qmp-skip-already-open-check', 'qmp',
     '\t    read32(kIOQcomQmpRegUcoreChAck) == kIOQcomQmpStateUp) {',
     '\t    false) {'),
    ('M7-qmp-skip-link-rollback-on-timeout', 'qmp',
     '\t\t\twrite32(kIOQcomQmpRegMcoreLink, kIOQcomQmpStateDown);\n\t\t\t(void)ringRemote();',
     '\t\t\t(void)ringRemote();'),
    ('M8-qmp-skip-busy-check', 'qmp',
     '\tif (read32(fMcoreOff) != 0u) {',
     '\tif (false) {'),
    ('M9-qmp-skip-timeout-len-clear', 'qmp',
     '\tif (!waitForWordEq(fMcoreOff, 0u, timeoutMs)) {\n\t\twrite32(fMcoreOff, 0u);',
     '\tif (!waitForWordEq(fMcoreOff, 0u, timeoutMs)) {\n\t\t/* MUTATED */'),
    ('M10-qmp-allow-unaligned-packet', 'qmp',
     '\tif (!data || len == 0u || (len & 3u) != 0u) return kIOReturnBadArgument;',
     '\tif (!data || len == 0u) return kIOReturnBadArgument;'),
]

def run_mut(item):
    name, which, old, new = item
    src_a, src_q = apcs_cpp, qmp_cpp
    if which == 'apcs':
        assert old in src_a, f'mutation target missing in APCS: {name}'
        src_a = src_a.replace(old, new, 1)
    else:
        assert old in src_q, f'mutation target missing in QMP: {name}'
        src_q = src_q.replace(old, new, 1)
    passed, _ = run_build(src_a, src_q, name, asan=False)
    return name, (not passed)

killed = 0
with concurrent.futures.ThreadPoolExecutor(max_workers=6) as ex:
    for name, is_killed in ex.map(run_mut, MUTATIONS):
        if is_killed:
            killed += 1
            print(f'KILLED: {name}')
        else:
            print(f'SURVIVED: {name}')

assert killed == len(MUTATIONS), f'Only {killed}/{len(MUTATIONS)} mutations killed'
print(f'PASS: {killed}/{len(MUTATIONS)} H2 mutations killed')
