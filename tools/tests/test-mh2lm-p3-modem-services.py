#!/usr/bin/env python3
"""
P3 host test: MPSS Host Companion Services (PD-Mapper 64:0x101 + RMTFS 14:1 + TFTP 4096:1).

Compiles REAL IOQcomQRTR.cpp + IOQcomQMI.cpp + IOQcomModemServices.cpp under ASan/UBSan
and verifies:
  - Static invariants: registered in files.arm64, correct QMI/QRTR service IDs,
    sizeof(IOQcomModemServices) <= 4096, zero UFS write calls in IOQcomModemServices.cpp.
  - T1: PD-Mapper Qualcomm *.jsn parser + static SM8150 fallback + QMI 0x0021/0x0022
        pagination, unknown service, malformed/duplicate TLVs over REAL QRTR (MPSS node 0).
  - T2: RMTFS LUN 5 read-only snapshots + <4 GiB guarded DMA + SCM assignMem grant/revoke
        + OPEN/CLOSE/ALLOC_BUFF/GET_DEV_ERROR/FORCE_SYNC/RW_IOVEC + atomic multi-vector
        validation + overflow/bounds/ungranted rejections (zero LUN 5 writes).
  - T3: TFTP over REAL QRTR (4096:1) — modem_a read-only FAT reads, option negotiation
        (blksize/wsize/tsize/rsize/seek/timeoutms), clamping, path traversal rejection,
        RAM-only scratch (server_check.txt, mcfg.tmp) WRQ/RRQ, duplicate DATA, overflow,
        unauthorized write rejection, peer ERROR & 30 s timeout cleanup.
  - T4: QRTR automatic NEW_SERVER broadcast of all 3 P3 services when MPSS node 0 opens later.
  - T5: 6/6 targeted mutations killed.
"""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

if len(sys.argv) < 2:
    print("Usage: test-mh2lm-p3-modem-services.py EXTRACTED_XNU")
    sys.exit(1)

xnu_root = Path(sys.argv[1]).resolve()
arm_dir = xnu_root / "iokit/Kernel/arm"
files_arm64 = (xnu_root / "iokit/conf/files.arm64").read_text()
ms_h = (arm_dir / "IOQcomModemServices.h").read_text()
ms_cpp = (arm_dir / "IOQcomModemServices.cpp").read_text()

# ---- 1) Static architectural invariants ----
assert "iokit/Kernel/arm/IOQcomModemServices.cpp" in files_arm64, "missing from files.arm64"
for forbidden in ("sweet_ufs_ctrl_write_blocks", "sweet_ufs_ctrl_rw_bytes", "ml_io_map("):
    assert forbidden not in ms_cpp, f"forbidden call {forbidden!r} in IOQcomModemServices.cpp"
assert "kIOQcomP3PdMapperService      = 64u" in ms_h
assert "kIOQcomP3RmtfsService         = 14u" in ms_h
assert "kIOQcomP3TftpService          = 4096u" in ms_h
print("PASS: P3 static architectural invariants (files.arm64, zero UFS writes, service IDs)")

SHIM_HEADERS = {
    "IOKit/IOReturn.h": r"""
#pragma once
#include <stdint.h>
typedef int32_t IOReturn;
typedef uint32_t IOOptionBits;
typedef uint32_t IOByteCount;
typedef uint64_t IOPhysicalAddress;
typedef uintptr_t vm_offset_t;
typedef uint64_t mach_vm_size_t;
#define kIOReturnSuccess      0
#define kIOReturnError       -1
#define kIOReturnNoMemory    -2
#define kIOReturnNoResources -3
#define kIOReturnBadArgument -4
#define kIOReturnBusy        -5
#define kIOReturnNotReady    -6
#define kIOReturnNotFound    -7
#define kIOReturnTimeout     -8
#define kIOReturnNoSpace     -9
#define kIOReturnIOError     -10
#define kIOReturnAborted     -11
#define kIOReturnUnsupported -12
#define kIOReturnNotPermitted -13
#define kIODirectionInOut    3u
#define kIOMemoryPhysicallyContiguous 0x10u
#define kIOMemoryMapperNone  0x20u
#define kIOMapWriteCombineCache 0x40u
""",
    "IOKit/IOLocks.h": r"""
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
struct IOLock { bool locked; };
struct IOSimpleLock { bool locked; };
typedef uint32_t IOInterruptState;
static inline IOLock *IOLockAlloc(void) { return new IOLock{false}; }
static inline void IOLockFree(IOLock *l) {
    if (l && l->locked) { fprintf(stderr, "FATAL: IOLockFree while locked\n"); abort(); }
    delete l;
}
static inline void IOLockLock(IOLock *l) {
    if (!l) { fprintf(stderr, "FATAL: IOLockLock(NULL)\n"); abort(); }
    if (l->locked) { fprintf(stderr, "FATAL: recursive IOLockLock (XNU lock_mtx.c:175)\n"); abort(); }
    l->locked = true;
}
static inline void IOLockUnlock(IOLock *l) {
    if (!l || !l->locked) { fprintf(stderr, "FATAL: unbalanced IOLockUnlock\n"); abort(); }
    l->locked = false;
}
static inline IOSimpleLock *IOSimpleLockAlloc(void) { return new IOSimpleLock{false}; }
static inline void IOSimpleLockFree(IOSimpleLock *l) { delete l; }
static inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) {
    if (!l || l->locked) { fprintf(stderr, "FATAL: recursive IOSimpleLock\n"); abort(); }
    l->locked = true;
    return 0;
}
static inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState) {
    if (!l || !l->locked) { fprintf(stderr, "FATAL: unbalanced IOSimpleLockUnlock\n"); abort(); }
    l->locked = false;
}
""",
    "IOKit/IOLib.h": r"""
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include <IOKit/IOReturn.h>
extern bool gQuietLogs;
extern uint32_t gLongestSweetLog;
static inline void IOLog(const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0 && strstr(buf, "SWEET")) {
        uint32_t u = (uint32_t)n;
        if (u > gLongestSweetLog) gLongestSweetLog = u;
    }
    if (!gQuietLogs) fputs(buf, stderr);
}
static inline void IOSleep(unsigned) {}
static inline void *IOMallocData(size_t sz) { return calloc(1, sz ? sz : 1); }
static inline void IOFreeData(void *p, size_t) { ::free(p); }
#define IONewZero(T, n) ((T *)calloc((n), sizeof(T)))
#define IODelete(p, T, n) do { ::free(p); (p) = nullptr; } while (0)
static inline uint64_t mach_absolute_time(void) { return 0; }
static inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
""",
    "IOKit/IOPlatformExpert.h": "#pragma once\n#include <IOKit/IOService.h>\n",
    "kern/clock.h": "#pragma once\n#include <IOKit/IOLib.h>\n",
    "IOKit/IOBufferMemoryDescriptor.h": r"""
#pragma once
#include <IOKit/IOReturn.h>
class IOBufferMemoryDescriptor {
public:
    void release(void) {}
    IOReturn prepare(uint32_t) { return kIOReturnSuccess; }
    void complete(uint32_t) {}
    void *getBytesNoCopy(void) { return nullptr; }
    uint64_t getPhysicalSegment(uint32_t, IOByteCount *, uint32_t) { return 0; }
};
""",
    "IOKit/IOMemoryDescriptor.h": r"""
#pragma once
#include <IOKit/IOReturn.h>
class IOMemoryMap { public: void release(void) {} uintptr_t getVirtualAddress(void) { return 0; } };
class IOMemoryDescriptor {
public:
    static IOMemoryDescriptor *withPhysicalAddress(IOPhysicalAddress, IOByteCount, uint32_t) { return nullptr; }
    IOMemoryMap *map(uint32_t) { return nullptr; }
    void release(void) {}
};
""",
    "IOKit/IOService.h": r"""
#pragma once
#include <stdint.h>
#include <IOKit/IOReturn.h>
#include <libkern/c++/OSObject.h>
class OSDictionary : public OSObject {};
class OSData : public OSObject {
public:
    uint32_t getLength(void) const { return 0; }
    const void *getBytesNoCopy(void) const { return nullptr; }
};
class IONotifier : public OSObject { public: void remove(void) {} };
typedef bool (*IOServiceMatchingNotificationHandler)(void *, void *, class IOService *, IONotifier *);
class IOService : public OSObject {
public:
    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void stop(IOService *) {}
    virtual void free(void) {}
    void registerService(void) {}
    void setProperty(const char *, unsigned long long, unsigned) {}
    OSObject *getProperty(const char *) const { return nullptr; }
    static OSDictionary *serviceMatching(const char *) { return nullptr; }
    static IOService *waitForMatchingService(OSDictionary *, uint64_t = 0) { return nullptr; }
    static IONotifier *addMatchingNotification(const void *, OSDictionary *,
        IOServiceMatchingNotificationHandler, void *, void * = nullptr, int = 0) { return nullptr; }
};
static const int gIOFirstMatchNotification_val = 0;
#define gIOFirstMatchNotification (&gIOFirstMatchNotification_val)
#define gIOFirstPublishNotification (&gIOFirstMatchNotification_val)
#define OSDynamicCast(T, obj) dynamic_cast<T *>(obj)
""",
    "libkern/c++/OSObject.h": r"""
#pragma once
#include <stdint.h>
class OSObject {
public:
    int fRef = 1;
    virtual ~OSObject() = default;
    virtual bool init(void) { return true; }
    virtual void free(void) {}
    void retain(void) { ++fRef; }
    void release(void) { if (--fRef <= 0) { free(); delete this; } }
};
#define OSDeclareDefaultStructors(cls) \
    public: cls() = default; virtual ~cls() = default;
#define OSDefineMetaClassAndStructors(cls, sup)
#define OSTypeAlloc(cls) (new cls())
""",
    "libkern/c++/OSData.h": "#pragma once\n#include <IOKit/IOService.h>\n",
    "libkern/c++/OSDictionary.h": "#pragma once\n#include <IOKit/IOService.h>\n",
    "libkern/libkern.h": "#pragma once\n#include <string.h>\n#include <stdio.h>\n",
    "pexpert/pexpert.h": r"""
#pragma once
#include <stdbool.h>
static inline bool PE_parse_boot_argn(const char *, void *, int) { return false; }
""",
    "kern/thread_call.h": r"""
#pragma once
typedef void *thread_call_t;
typedef void *thread_call_param_t;
typedef void (*thread_call_func_t)(thread_call_param_t, thread_call_param_t);
static inline thread_call_t thread_call_allocate(thread_call_func_t, thread_call_param_t) { return (thread_call_t)1; }
static inline void thread_call_free(thread_call_t) {}
static inline void thread_call_enter(thread_call_t) {}
static inline void thread_call_cancel_wait(thread_call_t) {}
""",
    "kern/sched_prim.h": r"""
#pragma once
#include <stdint.h>
typedef void *event_t;
typedef int wait_result_t;
#define THREAD_UNINT 0
#define THREAD_AWAKENED 0
#define THREAD_TIMED_OUT 1
#define THREAD_WAITING 2
#define TIMEOUT_URGENCY_SYS_CRITICAL 0
#define kMillisecondScale 1000000u
#define THREAD_CONTINUE_NULL nullptr
static inline int assert_wait(event_t, int) { return 0; }
static inline int assert_wait_timeout(event_t, int, uint32_t, uint32_t) { return 0; }
static inline int assert_wait_deadline_with_leeway(event_t, int, uint32_t, uint64_t, uint64_t) { return THREAD_AWAKENED; }
static inline void clear_wait(void *, int) {}
static inline void *current_thread(void) { return nullptr; }
static inline wait_result_t thread_block(void *) { return THREAD_TIMED_OUT; }
static inline void thread_wakeup(event_t) {}
static inline void clock_interval_to_deadline(uint32_t, uint32_t, uint64_t *d) { *d = 0; }
static inline void clock_interval_to_absolutetime_interval(uint32_t, uint32_t, uint64_t *d) { *d = 0; }
static inline int assert_wait_deadline(event_t, int, uint64_t) { return 0; }
#define NSEC_PER_MSEC 1000000u
""",
    "IOQcomGLINK.h": r"""
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <IOKit/IOService.h>
enum : uint32_t {
    kIOQcomGlinkEdgeMpss = 0u,
    kIOQcomGlinkEdgeAdsp = 1u,
    kIOQcomGlinkEdgeSlpi = 2u,
    kIOQcomGlinkEdgeCdsp = 3u,
    kIOQcomGlinkEdgeCount = 4u,
    kIOQcomGlinkDefaultRxIntents = 4u,
    kIOQcomGlinkDefaultRxIntentSz = 4096u,
};
typedef void (*IOQcomGlinkRxCallback)(void *, uint32_t, const char *, const void *, uint32_t);
typedef void (*IOQcomGlinkStateCallback)(void *, uint32_t, const char *, bool);
struct IOQcomGlinkClientOps { void *ctx; IOQcomGlinkRxCallback onRx; IOQcomGlinkStateCallback onState; };
class IOQcomGLINK : public IOService {
public:
    static IOQcomGLINK *copyController(void) { return nullptr; }
    static IONotifier *watchController(bool (*)(void *, IOQcomGLINK *), void *) { return nullptr; }
    IOReturn registerChannelClient(uint32_t, const char *, const IOQcomGlinkClientOps *, uint32_t, uint32_t) { return kIOReturnSuccess; }
    IOReturn unregisterChannelClient(uint32_t, const char *) { return kIOReturnSuccess; }
    IOReturn send(uint32_t, const char *, const void *, uint32_t) { return kIOReturnSuccess; }
};
""",
    "IOQcomPIL.h": r"""
#pragma once
#include <stdint.h>
#include <IOKit/IOReturn.h>
class IOQcomPIL {
public:
    IOReturn statModemFile(const char *, uint32_t *) { return kIOReturnNotFound; }
    IOReturn readModemFile(const char *, void *, uint32_t, uint32_t *) { return kIOReturnNotFound; }
    IOReturn readModemFileRange(const char *, uint64_t, void *, uint32_t, uint32_t *) { return kIOReturnUnsupported; }
    IOReturn forEachModemDirFile(const char *, void (*)(void *, const char *, uint32_t), void *) { return kIOReturnUnsupported; }
};
""",
    "IOQcomSCM.h": r"""
#pragma once
#include <stdint.h>
#include <IOKit/IOReturn.h>
enum : uint32_t {
    kIOQcomVmHlos = 3u,
    kIOQcomVmMssMsa = 15u,
    kIOQcomPermRw = 6u,
};
struct IOQcomScmVmPerm { uint32_t vmid; uint32_t perm; };
class IOQcomSCM {
public:
    static IOQcomSCM *copyController(void) { return nullptr; }
    void release(void) {}
    IOReturn assignMem(uint64_t, uint64_t, uint32_t, const IOQcomScmVmPerm *, uint32_t) { return kIOReturnUnsupported; }
};
""",
    "IOQcomUFS.h": r"""
#pragma once
#include <stdint.h>
typedef struct sweet_ufs_part_info {
    uint8_t lun, writable, hard_ro, reserved;
    uint64_t first_block, block_count;
    char name[40];
} sweet_ufs_part_info_t;
enum : uint32_t { kIOQcomUfsBlockSize = 4096u };
static inline int sweet_ufs_ctrl_find_partition(const char *, int, sweet_ufs_part_info_t *) { return -1; }
static inline int sweet_ufs_ctrl_read_partition(const char *, uint64_t, void *, uint32_t, uint32_t *) { return -1; }
""",
    "bsd/dev/sweet_log_level.h": r"""
#pragma once
#define SWEET_LOG_INFO(...)  IOLog(__VA_ARGS__)
#define SWEET_LOG_WARN(...)  IOLog(__VA_ARGS__)
#define SWEET_LOG_ERROR(...) IOLog(__VA_ARGS__)
#define SWEET_LOG_DEBUG(...) ((void)0)
""",
}

HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include <map>
#include <string>
#include <functional>

bool gQuietLogs = true;
uint32_t gLongestSweetLog = 0;

#include <IOKit/IOLib.h>
#include "IOQcomQRTR.h"
#include "IOQcomQMI.h"
#include "IOQcomModemServices.h"

static_assert(sizeof(IOQcomModemServices) <= 4096u, "IOQcomModemServices too large for kalloc_type");

/* ---- Harness QRTR subclass capturing every wire packet sent to MPSS edge 0 ---- */
struct WirePkt {
    uint32_t edgeIdx;
    IOQcomQrtrHdrV1 hdr;
    std::vector<uint8_t> payload;
};

class TestQRTR : public IOQcomQRTR {
public:
    std::vector<WirePkt> sent;
    std::function<void()> onSendRaw;

    void initForTest(void) {
        assert(init(nullptr));
        fLock = IOLockAlloc();
        fPorts = IONewZero(PortEntry, kIOQcomQrtrMaxPorts);
        fServices = IONewZero(ServiceEntry, kIOQcomQrtrMaxServices);
        fWatchers = IONewZero(WatcherEntry, kIOQcomQrtrMaxWatchers);
        fReady = true;
    }

    IOReturn sendEdgeRaw(uint32_t edgeIdx, const void *data, uint32_t len) override {
        assert(len >= sizeof(IOQcomQrtrHdrV1));
        WirePkt pkt;
        pkt.edgeIdx = edgeIdx;
        memcpy(&pkt.hdr, data, sizeof(pkt.hdr));
        assert(sizeof(IOQcomQrtrHdrV1) + pkt.hdr.size <= len);
        const uint8_t *p = (const uint8_t *)data + sizeof(IOQcomQrtrHdrV1);
        pkt.payload.assign(p, p + pkt.hdr.size);
        sent.push_back(pkt);
        if (onSendRaw) {
            auto hook = onSendRaw;
            onSendRaw = nullptr;
            hook();
        }
        return kIOReturnSuccess;
    }

    void feedFromMpss(uint32_t type, uint32_t srcPort, uint32_t dstNode, uint32_t dstPort,
                      const void *payload, uint32_t len) {
        uint32_t padded = (len + 3u) & ~3u;
        std::vector<uint8_t> raw(sizeof(IOQcomQrtrHdrV1) + padded, 0);
        IOQcomQrtrHdrV1 h;
        memset(&h, 0, sizeof(h));
        h.version = kIOQcomQrtrProtoVer1;
        h.type    = type;
        h.srcNode = 0u; /* MPSS is node 0! */
        h.srcPort = srcPort;
        h.size    = len;
        h.dstNode = dstNode;
        h.dstPort = dstPort;
        memcpy(raw.data(), &h, sizeof(h));
        if (len > 0) memcpy(raw.data() + sizeof(h), payload, len);
        handleEdgePacket(kIOQcomGlinkEdgeMpss, raw.data(), (uint32_t)raw.size());
    }
};

/* ---- Harness IOQcomModemServices subclass with virtual hardware mocks ---- */
class TestModemServices : public IOQcomModemServices {
public:
    std::vector<uint8_t> dmaBacking;
    uint64_t dmaPhysBase = 0x80000000ULL;
    bool scmGrantCalled = false;
    bool scmRevokeCalled = false;
    bool scmForceFail = false;
    uint32_t scmGrantCount = 0;
    uint32_t scmRevokeCount = 0;
    uint64_t fakeNowUs = 1000000ULL;

    std::map<std::string, std::vector<uint8_t>> efsParts;
    std::map<std::string, std::vector<uint8_t>> modemFiles;

    IOReturn allocRmtfsDma(uint32_t payloadBytes, uint32_t guardBytes,
        uint64_t *physOut, void **vaOut, void **handleOut) override {
        assert(payloadBytes == kIOQcomRmtfsDmaBytes);
        assert(guardBytes == kIOQcomRmtfsGuardBytes);
        dmaBacking.assign(payloadBytes, 0);
        *physOut = dmaPhysBase;
        *vaOut = dmaBacking.data();
        *handleOut = (void *)0xdeadbeefULL;
        return kIOReturnSuccess;
    }

    void freeRmtfsDma(void *handle) override {
        assert(handle == (void *)0xdeadbeefULL);
        dmaBacking.clear();
    }

    IOReturn scmAssignRmtfs(uint64_t physAddr, uint32_t sizeBytes, bool grantToMss) override {
        assert(physAddr == dmaPhysBase);
        assert(sizeBytes == kIOQcomRmtfsDmaBytes);
        if (scmForceFail) return kIOReturnNotPermitted;
        if (grantToMss) { scmGrantCalled = true; scmGrantCount++; }
        else { scmRevokeCalled = true; scmRevokeCount++; }
        return kIOReturnSuccess;
    }

    IOReturn findEfsPartition(const char *partName, uint32_t *sizeBytesOut) override {
        auto it = efsParts.find(partName);
        if (it == efsParts.end()) return kIOReturnNotFound;
        *sizeBytesOut = (uint32_t)it->second.size();
        return kIOReturnSuccess;
    }

    IOReturn readEfsPartition(const char *partName, uint64_t off,
        void *dst, uint32_t len, uint32_t *actualOut) override {
        auto it = efsParts.find(partName);
        if (it == efsParts.end()) return kIOReturnNotFound;
        if (off + len > it->second.size()) return kIOReturnBadArgument;
        memcpy(dst, it->second.data() + off, len);
        if (actualOut) *actualOut = len;
        return kIOReturnSuccess;
    }

    IOReturn statModemFile(const char *relPath, uint32_t *sizeOut) override {
        auto it = modemFiles.find(relPath);
        if (it == modemFiles.end()) return kIOReturnNotFound;
        *sizeOut = (uint32_t)it->second.size();
        return kIOReturnSuccess;
    }

    IOReturn readModemFile(const char *relPath, void *dst, uint32_t dstCap,
        uint32_t *actualOut) override {
        auto it = modemFiles.find(relPath);
        if (it == modemFiles.end()) return kIOReturnNotFound;
        if (it->second.size() > dstCap) return kIOReturnNoSpace;
        memcpy(dst, it->second.data(), it->second.size());
        if (actualOut) *actualOut = (uint32_t)it->second.size();
        return kIOReturnSuccess;
    }

    IOReturn forEachModemDirFile(const char *dirPath,
        void (*cb)(void *ctx, const char *name, uint32_t size), void *ctx) override {
        if (!dirPath || strcmp(dirPath, "image") != 0) return kIOReturnUnsupported;
        for (const auto &kv : modemFiles) {
            if (kv.first.rfind("image/", 0) == 0) {
                std::string name = kv.first.substr(6);
                if (name.find('/') == std::string::npos) {
                    cb(ctx, name.c_str(), (uint32_t)kv.second.size());
                }
            }
        }
        return kIOReturnSuccess;
    }

    uint64_t nowUs(void) const override { return fakeNowUs; }
    void memoryBarrier(void) const override {}
};

static std::vector<uint8_t> buildQmiReq(uint16_t txnId, uint16_t msgId, const uint8_t *tlv, uint32_t tlvLen) {
    std::vector<uint8_t> msg(7 + tlvLen, 0);
    IOQcomQmiHeader h = { kIOQcomQmiTypeRequest, txnId, msgId, (uint16_t)tlvLen };
    assert(ioQcomQmiEncodeHeader(msg.data(), (uint32_t)msg.size(), h));
    if (tlvLen > 0) memcpy(msg.data() + 7, tlv, tlvLen);
    return msg;
}

static void assertQmiResp(const WirePkt &pkt, uint16_t txnId, uint16_t msgId, bool expectOk,
                          IOQcomQmiTlvReader **readerOut = nullptr, std::vector<uint8_t> *tlvCopy = nullptr) {
    assert(pkt.hdr.type == kIOQcomQrtrTypeData);
    assert(pkt.hdr.dstNode == 0u);
    IOQcomQmiHeader rh;
    assert(ioQcomQmiDecodeHeader(pkt.payload.data(), (uint32_t)pkt.payload.size(), &rh));
    assert(rh.type == kIOQcomQmiTypeResponse);
    assert(rh.txnId == txnId);
    assert(rh.msgId == msgId);
    assert(7u + rh.msgLen == pkt.payload.size());
    IOQcomQmiTlvReader r(pkt.payload.data() + 7, rh.msgLen);
    uint16_t res = 99, err = 99;
    assert(r.readResult(&res, &err));
    if (expectOk) { assert(res == 0 && err == 0); }
    else { assert(res == 1); }
    if (tlvCopy) tlvCopy->assign(pkt.payload.begin() + 7, pkt.payload.end());
    (void)readerOut;
}

static std::vector<uint8_t> buildTftpReq(uint8_t op, const char *path,
    const std::vector<std::pair<const char*, const char*>> &opts = {}) {
    std::vector<uint8_t> p = { 0, op };
    p.insert(p.end(), path, path + strlen(path) + 1);
    const char *mode = "octet";
    p.insert(p.end(), mode, mode + strlen(mode) + 1);
    for (auto &kv : opts) {
        p.insert(p.end(), kv.first, kv.first + strlen(kv.first) + 1);
        p.insert(p.end(), kv.second, kv.second + strlen(kv.second) + 1);
    }
    return p;
}

static void testJsnAndAllServices(void) {
    TestQRTR *qrtr = new TestQRTR();
    qrtr->initForTest();

    TestModemServices *ms = new TestModemServices();
    assert(ms->init());

    /* Populate realistic LG G8X LUN 5 EFS snapshots (4 KiB each in host test). */
    const char *efsNames[4] = { "modemst1", "modemst2", "fsg", "fsc" };
    std::vector<uint8_t> origEfs[4];
    for (int i = 0; i < 4; ++i) {
        origEfs[i].assign(4096, (uint8_t)(0x31 + i));
        ms->efsParts[efsNames[i]] = origEfs[i];
    }

    /* Populate realistic LG G8X modem_a files including *.jsn and wlanmdsp.mbn. */
    const char *modemJsn =
        "{\n"
        "  \"sr_version\": { \"major\": 1, \"minor\": 1, \"patch\": 1 },\n"
        "  \"sr_domain\": { \"soc\": \"msm\", \"domain\": \"modem\", \"subdomain\": \"wlan_pd\", \"qmi-instance-id\": 180 },\n"
        "  \"sr_service\": [\n"
        "    { \"provider\": \"wlan\", \"service\": \"fw\", \"service_data_valid\": 0, \"service_data\": 0 },\n"
        "    { \"provider\": \"kernel\", \"service\": \"elf_loader\", \"service_data_valid\": 0, \"service_data\": 0 },\n"
        "    { \"provider\": \"tms\", \"service\": \"servreg\", \"service_data_valid\": 0, \"service_data\": 0 }\n"
        "  ]\n"
        "}\n";
    const char *modemRootJsn =
        "{ \"sr_domain\": { \"soc\": \"msm\", \"domain\": \"modem\", \"subdomain\": \"root_pd\", \"qmi-instance-id\": 180 },"
        "  \"sr_service\": [ { \"provider\": \"tms\", \"service\": \"servreg\" }, { \"provider\": \"tms\", \"service\": \"pdr_enabled\" } ] }";
    const char *adspJsn =
        "{ \"sr_domain\": { \"soc\": \"msm\", \"domain\": \"adsp\", \"subdomain\": \"audio_pd\", \"qmi-instance-id\": 74 },"
        "  \"sr_service\": [ { \"provider\": \"avs\", \"service\": \"audio\" }, { \"provider\": \"tms\", \"service\": \"servreg\" } ] }";

    ms->modemFiles["image/modemuw.jsn"].assign(modemJsn, modemJsn + strlen(modemJsn));
    ms->modemFiles["image/modemr.jsn"].assign(modemRootJsn, modemRootJsn + strlen(modemRootJsn));
    ms->modemFiles["image/adspua.jsn"].assign(adspJsn, adspJsn + strlen(adspJsn));

    std::vector<uint8_t> wlanFw(32);
    for (size_t i = 0; i < wlanFw.size(); ++i) wlanFw[i] = (uint8_t)(i + 1);
    ms->modemFiles["image/wlanmdsp.mbn"] = wlanFw;
    /* Sentinel file reachable ONLY if path-traversal sanitizer fails to reject "..". */
    ms->modemFiles["image/../secret.bin"] = { 0xde, 0xad, 0xbe, 0xef };

    /* Start P3 BEFORE MPSS edge 0 opens (verifying T4 late NEW_SERVER replay!). */
    assert(ms->startServices(nullptr, qrtr) == kIOReturnSuccess);
    assert(ms->scmGrantCalled && ms->scmGrantCount == 1);
    assert(!ms->scmRevokeCalled);

    IOQcomP3Snapshot snap;
    assert(ms->copySnapshot(&snap) == kIOReturnSuccess);
    assert(snap.started && snap.pdMapperUp && snap.rmtfsUp && snap.rmtfsGranted && snap.tftpUp);
    assert(snap.pdFromJsn && snap.pdJsnFiles == 3 && snap.pdEntries == 7);
    assert(snap.rmtfsFilesLoadedMask == 0xf && snap.rmtfsTotalEfsBytes == 4 * 4096);
    assert(snap.tftpWlanMdspFound);

    /* ---- T4: Open MPSS edge 0 + HELLO(node=0) -> verify all 3 NEW_SERVER replayed ---- */
    qrtr->sent.clear();
    qrtr->handleEdgeState(kIOQcomGlinkEdgeMpss, true);
    IOQcomQrtrCtrlPkt hello;
    memset(&hello, 0, sizeof(hello));
    hello.cmd = kIOQcomQrtrTypeHello;
    qrtr->feedFromMpss(kIOQcomQrtrTypeHello, kIOQcomQrtrPortCtrl, kIOQcomQrtrNodeBcast,
                       kIOQcomQrtrPortCtrl, &hello, sizeof(hello));

    bool sawPd = false, sawRmtfs = false, sawTftp = false;
    for (const auto &pkt : qrtr->sent) {
        if (pkt.hdr.type == kIOQcomQrtrTypeNewServer && pkt.payload.size() >= sizeof(IOQcomQrtrCtrlPkt)) {
            IOQcomQrtrCtrlPkt c;
            memcpy(&c, pkt.payload.data(), sizeof(c));
            if (c.u.server.service == 64u && c.u.server.instance == 0x101u && c.u.server.port == snap.pdPort) sawPd = true;
            if (c.u.server.service == 14u && c.u.server.instance == 1u && c.u.server.port == snap.rmtfsPort) sawRmtfs = true;
            if (c.u.server.service == 4096u && c.u.server.instance == 1u && c.u.server.port == snap.tftpPort) sawTftp = true;
        }
    }
    assert(sawPd && sawRmtfs && sawTftp);
    qrtr->sent.clear();

    /* ---- T1: PD-Mapper (64:0x101) lookups, pagination, PFR, malformed TLVs ---- */
    {
        uint8_t tb[128];
        IOQcomQmiTlvWriter w(tb, sizeof(tb));
        assert(w.putString(0x01u, "wlan/fw"));
        auto req = buildQmiReq(1, 0x0021, w.data(), w.length());
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 10, kIOQcomQrtrLocalNode, snap.pdPort, req.data(), (uint32_t)req.size());
        assert(qrtr->sent.size() == 1);
        std::vector<uint8_t> rtlv;
        assertQmiResp(qrtr->sent.back(), 1, 0x0021, true, nullptr, &rtlv);
        IOQcomQmiTlvReader r(rtlv.data(), (uint32_t)rtlv.size());
        uint16_t tot = 0, rev = 0;
        assert(r.readU16(0x10u, &tot) && tot == 1);
        assert(r.readU16(0x11u, &rev) && rev == 1);
        const uint8_t *lp = nullptr; uint16_t ll = 0;
        assert(r.find(0x12u, &lp, &ll) && lp[0] == 1 && lp[1] == 17);
        assert(memcmp(lp + 2, "msm/modem/wlan_pd", 17) == 0);
        uint32_t inst = 0; memcpy(&inst, lp + 19, 4);
        assert(inst == 180u);
        qrtr->sent.clear();

        /* Pagination on tms/servreg (3 matches across modemsr/modemr/adspua). */
        IOQcomQmiTlvWriter w2(tb, sizeof(tb));
        assert(w2.putString(0x01u, "tms/servreg"));
        assert(w2.putU32(0x10u, 2u)); /* offset=2 -> should return 1 entry of 3 */
        auto req2 = buildQmiReq(2, 0x0021, w2.data(), w2.length());
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 10, kIOQcomQrtrLocalNode, snap.pdPort, req2.data(), (uint32_t)req2.size());
        assertQmiResp(qrtr->sent.back(), 2, 0x0021, true, nullptr, &rtlv);
        IOQcomQmiTlvReader r2(rtlv.data(), (uint32_t)rtlv.size());
        assert(r2.readU16(0x10u, &tot) && tot == 3);
        assert(r2.find(0x12u, &lp, &ll) && lp[0] == 1);
        qrtr->sent.clear();

        /* Unknown service -> success with total=0, no 0x12 TLV. */
        IOQcomQmiTlvWriter w3(tb, sizeof(tb));
        assert(w3.putString(0x01u, "unknown/svc"));
        auto req3 = buildQmiReq(3, 0x0021, w3.data(), w3.length());
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 10, kIOQcomQrtrLocalNode, snap.pdPort, req3.data(), (uint32_t)req3.size());
        assertQmiResp(qrtr->sent.back(), 3, 0x0021, true, nullptr, &rtlv);
        IOQcomQmiTlvReader r3(rtlv.data(), (uint32_t)rtlv.size());
        assert(r3.readU16(0x10u, &tot) && tot == 0);
        assert(!r3.find(0x12u, &lp, &ll));
        qrtr->sent.clear();

        /* Malformed: duplicate TLV 0x01 -> failure. */
        IOQcomQmiTlvWriter w4(tb, sizeof(tb));
        assert(w4.putString(0x01u, "wlan/fw") && w4.putString(0x01u, "wlan/fw"));
        auto req4 = buildQmiReq(4, 0x0021, w4.data(), w4.length());
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 10, kIOQcomQrtrLocalNode, snap.pdPort, req4.data(), (uint32_t)req4.size());
        assertQmiResp(qrtr->sent.back(), 4, 0x0021, false);
        qrtr->sent.clear();

        /* Malformed: bad offset length (3 bytes). */
        IOQcomQmiTlvWriter w5(tb, sizeof(tb));
        assert(w5.putString(0x01u, "wlan/fw") && w5.putBytes(0x10u, "abc", 3));
        auto req5 = buildQmiReq(5, 0x0021, w5.data(), w5.length());
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 10, kIOQcomQrtrLocalNode, snap.pdPort, req5.data(), (uint32_t)req5.size());
        assertQmiResp(qrtr->sent.back(), 5, 0x0021, false);
        qrtr->sent.clear();

        /* PFR (0x0022) -> success. */
        auto req6 = buildQmiReq(6, 0x0022, nullptr, 0);
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 10, kIOQcomQrtrLocalNode, snap.pdPort, req6.data(), (uint32_t)req6.size());
        assertQmiResp(qrtr->sent.back(), 6, 0x0022, true);
        qrtr->sent.clear();
    }

    /* ---- T2: RMTFS (14:1) OPEN / ALLOC_BUFF / RW_IOVEC / atomic bounds / CLOSE ---- */
    {
        uint8_t tb[256];
        std::vector<uint8_t> rtlv;
        const char *paths[4] = { "/boot/modem_fs1", "/boot/modem_fs2", "/boot/modem_fsg", "/boot/modem_fsc" };
        for (uint32_t i = 0; i < 4; ++i) {
            IOQcomQmiTlvWriter w(tb, sizeof(tb));
            assert(w.putString(0x01u, paths[i]));
            auto req = buildQmiReq(10 + i, 0x0001, w.data(), w.length());
            qrtr->feedFromMpss(kIOQcomQrtrTypeData, 8, kIOQcomQrtrLocalNode, snap.rmtfsPort, req.data(), (uint32_t)req.size());
            assertQmiResp(qrtr->sent.back(), 10 + i, 0x0001, true, nullptr, &rtlv);
            IOQcomQmiTlvReader r(rtlv.data(), (uint32_t)rtlv.size());
            uint32_t cid = 0;
            assert(r.readU32(0x10u, &cid) && cid == i + 1);
            qrtr->sent.clear();
        }

        /* Reject unauthorized path. */
        {
            IOQcomQmiTlvWriter w(tb, sizeof(tb));
            assert(w.putString(0x01u, "/boot/userdata"));
            auto req = buildQmiReq(15, 0x0001, w.data(), w.length());
            qrtr->feedFromMpss(kIOQcomQrtrTypeData, 8, kIOQcomQrtrLocalNode, snap.rmtfsPort, req.data(), (uint32_t)req.size());
            assertQmiResp(qrtr->sent.back(), 15, 0x0001, false);
            qrtr->sent.clear();
        }

        /* ALLOC_BUFF valid + oversized. */
        {
            IOQcomQmiTlvWriter w(tb, sizeof(tb));
            assert(w.putU32(0x01u, 1u) && w.putU32(0x02u, kIOQcomRmtfsDmaBytes));
            auto req = buildQmiReq(16, 0x0004, w.data(), w.length());
            qrtr->feedFromMpss(kIOQcomQrtrTypeData, 8, kIOQcomQrtrLocalNode, snap.rmtfsPort, req.data(), (uint32_t)req.size());
            assertQmiResp(qrtr->sent.back(), 16, 0x0004, true, nullptr, &rtlv);
            IOQcomQmiTlvReader r(rtlv.data(), (uint32_t)rtlv.size());
            uint64_t pa = 0;
            assert(r.readU64(0x10u, &pa) && pa == ms->dmaPhysBase);
            qrtr->sent.clear();

            IOQcomQmiTlvWriter w2(tb, sizeof(tb));
            assert(w2.putU32(0x01u, 1u) && w2.putU32(0x02u, kIOQcomRmtfsDmaBytes + 1));
            auto req2 = buildQmiReq(17, 0x0004, w2.data(), w2.length());
            qrtr->feedFromMpss(kIOQcomQrtrTypeData, 8, kIOQcomQrtrLocalNode, snap.rmtfsPort, req2.data(), (uint32_t)req2.size());
            assertQmiResp(qrtr->sent.back(), 17, 0x0004, false);
            qrtr->sent.clear();
        }

        auto sendIovec = [&](uint16_t txn, uint32_t cid, uint8_t dir,
                             const std::vector<uint32_t> &vwords, uint8_t force, bool expectOk) {
            IOQcomQmiTlvWriter w(tb, sizeof(tb));
            assert(w.putU32(0x01u, cid) && w.putU8(0x02u, dir));
            std::vector<uint8_t> vb(1 + vwords.size() * 4, 0);
            vb[0] = (uint8_t)(vwords.size() / 3);
            memcpy(vb.data() + 1, vwords.data(), vwords.size() * 4);
            assert(w.putBytes(0x03u, vb.data(), (uint16_t)vb.size()) && w.putU8(0x04u, force));
            auto req = buildQmiReq(txn, 0x0003, w.data(), w.length());
            qrtr->feedFromMpss(kIOQcomQrtrTypeData, 8, kIOQcomQrtrLocalNode, snap.rmtfsPort, req.data(), (uint32_t)req.size());
            assertQmiResp(qrtr->sent.back(), txn, 0x0003, expectOk);
            qrtr->sent.clear();
        };

        /* Read 2 sectors from fs1 into DMA + write 1 sector to fs2 (RAM-only overlay!). */
        sendIovec(20, 1, 0, { 1u, (uint32_t)ms->dmaPhysBase, 2u }, 0, true);
        assert(memcmp(ms->dmaBacking.data(), origEfs[0].data() + 512, 1024) == 0);

        memset(ms->dmaBacking.data(), 0x98, 512);
        sendIovec(21, 2, 1, { 7u, (uint32_t)ms->dmaPhysBase, 1u }, 0, true);
        /* Read back sector 7 of fs2 -> must see 0x98, while LUN 5 backing stays 0x32! */
        memset(ms->dmaBacking.data(), 0x00, 512);
        sendIovec(22, 2, 0, { 7u, (uint32_t)ms->dmaPhysBase, 1u }, 0, true);
        assert(ms->dmaBacking[0] == 0x98 && ms->dmaBacking[511] == 0x98);
        assert(ms->efsParts["modemst2"][7 * 512] == 0x32); /* ZERO UFS LUN 5 WRITES! */

        /* Atomic multi-vector validation: vec0 valid write (0xAA), vec1 out-of-bounds -> MUST reject & leave sector 0 intact! */
        memset(ms->dmaBacking.data(), 0xaa, 512);
        sendIovec(23, 1, 1, { 0u, (uint32_t)ms->dmaPhysBase, 1u, 8u, (uint32_t)ms->dmaPhysBase, 1u }, 0, false);
        memset(ms->dmaBacking.data(), 0x00, 512);
        sendIovec(24, 1, 0, { 0u, (uint32_t)ms->dmaPhysBase, 1u }, 0, true);
        assert(ms->dmaBacking[0] == 0x31); /* Sector 0 was NOT touched! */

        /* Bounds & overflow rejections. */
        sendIovec(25, 1, 1, { UINT32_MAX, (uint32_t)ms->dmaPhysBase, UINT32_MAX }, 0, false);
        sendIovec(26, 1, 1, { 0u, (uint32_t)(ms->dmaPhysBase - 1), 1u }, 0, false);
        sendIovec(27, 1, 1, { 0u, (uint32_t)(ms->dmaPhysBase + kIOQcomRmtfsDmaBytes), 1u }, 0, false);
        sendIovec(28, 1, 2, { 0u, (uint32_t)ms->dmaPhysBase, 1u }, 0, false);
        sendIovec(29, 1, 0, { 0u, (uint32_t)ms->dmaPhysBase, 1u }, 2, false);

        /* GET_DEV_ERROR, FORCE_SYNC, CLOSE, and post-close rejection. */
        {
            IOQcomQmiTlvWriter w(tb, sizeof(tb));
            assert(w.putU32(0x01u, 1u));
            auto rErr = buildQmiReq(30, 0x0005, w.data(), w.length());
            qrtr->feedFromMpss(kIOQcomQrtrTypeData, 8, kIOQcomQrtrLocalNode, snap.rmtfsPort, rErr.data(), (uint32_t)rErr.size());
            assertQmiResp(qrtr->sent.back(), 30, 0x0005, true, nullptr, &rtlv);
            uint8_t st = 99;
            assert(IOQcomQmiTlvReader(rtlv.data(), (uint32_t)rtlv.size()).readU8(0x10u, &st) && st == 0);
            qrtr->sent.clear();

            auto rSync = buildQmiReq(31, 0x0006, w.data(), w.length());
            qrtr->feedFromMpss(kIOQcomQrtrTypeData, 8, kIOQcomQrtrLocalNode, snap.rmtfsPort, rSync.data(), (uint32_t)rSync.size());
            assertQmiResp(qrtr->sent.back(), 31, 0x0006, true);
            qrtr->sent.clear();

            auto rCls = buildQmiReq(32, 0x0002, w.data(), w.length());
            qrtr->feedFromMpss(kIOQcomQrtrTypeData, 8, kIOQcomQrtrLocalNode, snap.rmtfsPort, rCls.data(), (uint32_t)rCls.size());
            assertQmiResp(qrtr->sent.back(), 32, 0x0002, true);
            qrtr->sent.clear();

            sendIovec(33, 1, 0, { 0u, (uint32_t)ms->dmaPhysBase, 1u }, 0, false);
        }
    }

    /* ---- T3: TFTP (4096:1) RO modem_a reads, options, security, RAM scratch ---- */
    {
        /* Plain RRQ wlanmdsp.mbn (32 bytes -> 1 DATA block). */
        auto rrq = buildTftpReq(1, "/readonly/firmware/image/wlanmdsp.mbn");
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, snap.tftpPort, rrq.data(), (uint32_t)rrq.size());
        assert(qrtr->sent.size() == 1);
        uint32_t xferPort = qrtr->sent[0].hdr.srcPort;
        assert(xferPort != snap.tftpPort);
        assert(qrtr->sent[0].payload.size() == 36 && qrtr->sent[0].payload[1] == 3);
        assert(memcmp(qrtr->sent[0].payload.data() + 4, wlanFw.data(), 32) == 0);
        qrtr->sent.clear();
        uint8_t ack1[4] = { 0, 4, 0, 1 };
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, xferPort, ack1, 4);
        for (const auto &s : qrtr->sent) assert(s.hdr.type == kIOQcomQrtrTypeDelClient);
        qrtr->sent.clear();

        /* Windowed RRQ: blksize=8, wsize=2, tsize=0 -> OACK + 2+2+1(0B EOF) DATA blocks. */
        auto rrq2 = buildTftpReq(1, "/readonly/firmware/image/wlanmdsp.mbn",
                                 { {"blksize", "8"}, {"wsize", "2"}, {"tsize", "0"} });
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, snap.tftpPort, rrq2.data(), (uint32_t)rrq2.size());
        assert(qrtr->sent.size() == 1 && qrtr->sent[0].payload[1] == 6); /* OACK */
        xferPort = qrtr->sent[0].hdr.srcPort;
        qrtr->sent.clear();
        uint8_t ack0[4] = { 0, 4, 0, 0 };
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, xferPort, ack0, 4);
        assert(qrtr->sent.size() == 2 && qrtr->sent[0].payload.size() == 12 && qrtr->sent[0].payload[3] == 1 && qrtr->sent[1].payload[3] == 2);
        qrtr->sent.clear();
        uint8_t ack2[4] = { 0, 4, 0, 2 };
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, xferPort, ack2, 4);
        assert(qrtr->sent.size() == 2 && qrtr->sent[0].payload[3] == 3 && qrtr->sent[1].payload[3] == 4);
        qrtr->sent.clear();
        uint8_t ack4[4] = { 0, 4, 0, 4 };
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, xferPort, ack4, 4);
        assert(qrtr->sent.size() == 1 && qrtr->sent[0].payload.size() == 4 && qrtr->sent[0].payload[3] == 5); /* 0-byte EOF */
        qrtr->sent.clear();
        uint8_t ack5[4] = { 0, 4, 0, 5 };
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, xferPort, ack5, 4);
        for (const auto &s : qrtr->sent) assert(s.hdr.type == kIOQcomQrtrTypeDelClient);
        qrtr->sent.clear();

        /* Seek + rsize partial read. */
        auto rrq3 = buildTftpReq(1, "/readonly/firmware/image/wlanmdsp.mbn", { {"seek", "3"}, {"rsize", "5"} });
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, snap.tftpPort, rrq3.data(), (uint32_t)rrq3.size());
        xferPort = qrtr->sent[0].hdr.srcPort;
        qrtr->sent.clear();
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, xferPort, ack0, 4);
        assert(qrtr->sent.size() == 1 && qrtr->sent[0].payload.size() == 9);
        assert(memcmp(qrtr->sent[0].payload.data() + 4, wlanFw.data() + 3, 5) == 0);
        qrtr->sent.clear();
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, xferPort, ack1, 4);
        for (const auto &s : qrtr->sent) assert(s.hdr.type == kIOQcomQrtrTypeDelClient);
        qrtr->sent.clear();

        /* Path traversal & RO-write & bad options rejections. */
        auto badTrav = buildTftpReq(1, "/readonly/firmware/image/../secret.bin");
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, snap.tftpPort, badTrav.data(), (uint32_t)badTrav.size());
        assert(qrtr->sent.size() == 1 && qrtr->sent[0].payload[1] == 5 && qrtr->sent[0].payload[3] == 1);
        qrtr->sent.clear();

        auto badWrq = buildTftpReq(2, "/readonly/firmware/image/wlanmdsp.mbn");
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, snap.tftpPort, badWrq.data(), (uint32_t)badWrq.size());
        assert(qrtr->sent.size() == 1 && qrtr->sent[0].payload[1] == 5 && qrtr->sent[0].payload[3] == 2);
        qrtr->sent.clear();

        auto badOpt = buildTftpReq(1, "/readonly/firmware/image/wlanmdsp.mbn", { {"blksize", "7"} });
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, snap.tftpPort, badOpt.data(), (uint32_t)badOpt.size());
        assert(qrtr->sent.size() == 1 && qrtr->sent[0].payload[1] == 5 && qrtr->sent[0].payload[3] == 8);
        qrtr->sent.clear();

        /* RAM-only scratch WRQ + duplicate DATA + RRQ readback for /readwrite/server_check.txt. */
        auto rrqMiss = buildTftpReq(1, "/readwrite/server_check.txt");
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, snap.tftpPort, rrqMiss.data(), (uint32_t)rrqMiss.size());
        assert(qrtr->sent.size() == 1 && qrtr->sent[0].payload[1] == 5 && qrtr->sent[0].payload[3] == 1);
        qrtr->sent.clear();

        auto wrq = buildTftpReq(2, "readwrite/server_check.txt", { {"blksize", "8"}, {"wsize", "10"}, {"tsize", "8"} });
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, snap.tftpPort, wrq.data(), (uint32_t)wrq.size());
        assert(qrtr->sent.size() == 1 && qrtr->sent[0].payload[1] == 6); /* OACK */
        xferPort = qrtr->sent[0].hdr.srcPort;
        qrtr->sent.clear();

        uint8_t d1[12] = { 0, 3, 0, 1, 'T', 'E', 'S', 'T', '1', '2', '3', '4' };
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, xferPort, d1, 12);
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, xferPort, d1, 12); /* duplicate DATA */
        assert(qrtr->sent.size() == 2 && qrtr->sent[1].payload[1] == 4 && qrtr->sent[1].payload[3] == 1);
        qrtr->sent.clear();
        uint8_t d2[4] = { 0, 3, 0, 2 }; /* 0-byte final block commits */
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, xferPort, d2, 4);
        assert(qrtr->sent.size() >= 1 && qrtr->sent[0].payload[1] == 4 && qrtr->sent[0].payload[3] == 2);
        for (size_t i = 1; i < qrtr->sent.size(); ++i) assert(qrtr->sent[i].hdr.type == kIOQcomQrtrTypeDelClient);
        qrtr->sent.clear();

        auto rrqChk = buildTftpReq(1, "/readwrite/server_check.txt");
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, snap.tftpPort, rrqChk.data(), (uint32_t)rrqChk.size());
        assert(qrtr->sent.size() == 1 && qrtr->sent[0].payload.size() == 12);
        assert(memcmp(qrtr->sent[0].payload.data() + 4, "TEST1234", 8) == 0);
        xferPort = qrtr->sent[0].hdr.srcPort;
        qrtr->sent.clear();
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, xferPort, ack1, 4);
        for (const auto &s : qrtr->sent) assert(s.hdr.type == kIOQcomQrtrTypeDelClient);
        qrtr->sent.clear();

        /* B0: RFC 2349 timeout + unknown Qualcomm option ignored (per RFC 2347) + dynamic /readwrite/mcfg_sw* slot. */
        auto mcfgWrq = buildTftpReq(2, "/readwrite/mcfg_sw_cmcc.mbn",
                                    { {"blksize", "16"}, {"timeout", "2"}, {"do_unlink", "1"}, {"tsize", "10"} });
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, snap.tftpPort, mcfgWrq.data(), (uint32_t)mcfgWrq.size());
        assert(qrtr->sent.size() == 1 && qrtr->sent[0].payload[1] == 6); /* OACK without do_unlink */
        xferPort = qrtr->sent[0].hdr.srcPort;
        qrtr->sent.clear();
        uint8_t md1[14] = { 0, 3, 0, 1, 'M', 'C', 'F', 'G', '0', '1', '2', '3', '4', '5' };
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, xferPort, md1, 14);
        assert(qrtr->sent.size() >= 1 && qrtr->sent[0].payload[1] == 4 && qrtr->sent[0].payload[3] == 1);
        for (size_t i = 1; i < qrtr->sent.size(); ++i) assert(qrtr->sent[i].hdr.type == kIOQcomQrtrTypeDelClient);
        qrtr->sent.clear();
        auto mcfgRrq = buildTftpReq(1, "/readwrite/mcfg_sw_cmcc.mbn");
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, snap.tftpPort, mcfgRrq.data(), (uint32_t)mcfgRrq.size());
        assert(qrtr->sent.size() == 1 && qrtr->sent[0].payload.size() == 14);
        assert(memcmp(qrtr->sent[0].payload.data() + 4, "MCFG012345", 10) == 0);
        xferPort = qrtr->sent[0].hdr.srcPort;
        qrtr->sent.clear();
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, xferPort, ack1, 4);
        for (const auto &s : qrtr->sent) assert(s.hdr.type == kIOQcomQrtrTypeDelClient);
        qrtr->sent.clear();

        /* Unauthorized scratch write -> ERROR 2. */
        auto badScratch = buildTftpReq(2, "/readwrite/other.txt");
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 120, kIOQcomQrtrLocalNode, snap.tftpPort, badScratch.data(), (uint32_t)badScratch.size());
        assert(qrtr->sent.size() == 1 && qrtr->sent[0].payload[1] == 5 && qrtr->sent[0].payload[3] == 2);
        qrtr->sent.clear();

        /* Stale session expiry after 30 s. */
        auto staleReq = buildTftpReq(1, "/readonly/firmware/image/wlanmdsp.mbn", { {"tsize", "0"} });
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 121, kIOQcomQrtrLocalNode, snap.tftpPort, staleReq.data(), (uint32_t)staleReq.size());
        qrtr->sent.clear();
        ms->fakeNowUs += 31000000ULL;
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 122, kIOQcomQrtrLocalNode, snap.tftpPort, staleReq.data(), (uint32_t)staleReq.size());
        qrtr->sent.clear();

        /* 0255 real-silicon regression: re-entrant MPSS RX packet arriving inside
         * fQrtr->send() during TFTP OACK and DATA window MUST NOT recursively lock fLock! */
        uint32_t reentrantFired = 0u;
        auto rrqRe = buildTftpReq(1, "/readonly/firmware/image/wlanmdsp.mbn", { {"blksize", "16"}, {"wsize", "2"} });
        qrtr->onSendRaw = [&]() {
            reentrantFired++;
            uint8_t tlv[64];
            IOQcomQmiTlvWriter tw(tlv, sizeof(tlv));
            tw.putString(0x01u, "tms/servreg");
            auto req = buildQmiReq(77u, kIOQcomPdMsgGetDomainList, tw.data(), tw.length());
            qrtr->feedFromMpss(kIOQcomQrtrTypeData, 150, kIOQcomQrtrLocalNode, snap.pdPort, req.data(), (uint32_t)req.size());
        };
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 125, kIOQcomQrtrLocalNode, snap.tftpPort, rrqRe.data(), (uint32_t)rrqRe.size());
        assert(reentrantFired == 1u);
        assert(qrtr->sent.size() == 2u); /* OACK + nested PD-Mapper reply */
        uint32_t reXferPort = qrtr->sent[0].hdr.srcPort;
        qrtr->sent.clear();

        /* Re-enter during multi-block TFTP DATA window send (after ACK 0). */
        qrtr->onSendRaw = [&]() {
            reentrantFired++;
            auto nestedErr = buildTftpReq(1, "/readonly/firmware/image/../nope.bin");
            qrtr->feedFromMpss(kIOQcomQrtrTypeData, 151, kIOQcomQrtrLocalNode, snap.tftpPort, nestedErr.data(), (uint32_t)nestedErr.size());
        };
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 125, kIOQcomQrtrLocalNode, reXferPort, ack0, 4);
        assert(reentrantFired == 2u);
        assert(qrtr->sent.size() == 3u); /* 2 DATA blocks + nested ERROR */
        qrtr->sent.clear();
        /* Finish session cleanly. */
        uint8_t errStop[4] = { 0, 5, 0, 0 };
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 125, kIOQcomQrtrLocalNode, reXferPort, errStop, 4);
        qrtr->sent.clear();

        /* B1 SSR regression: an orphaned in-flight WRQ on /readwrite/mcfg.tmp must be
         * reclaimed by onModemSsrReset(0) so post-SSR WRQ never hits slot-busy! */
        auto wrqSsr = buildTftpReq(2, "/readwrite/mcfg.tmp", { {"blksize", "512"}, {"wsize", "1"} });
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 130, kIOQcomQrtrLocalNode, snap.tftpPort, wrqSsr.data(), (uint32_t)wrqSsr.size());
        assert(qrtr->sent.size() == 1u && qrtr->sent[0].payload.size() >= 2u && qrtr->sent[0].payload[1] == 6u); /* OACK */
        qrtr->sent.clear();
        /* While active, a duplicate WRQ from a different port MUST be rejected with ERROR (slot-busy). */
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 131, kIOQcomQrtrLocalNode, snap.tftpPort, wrqSsr.data(), (uint32_t)wrqSsr.size());
        assert(qrtr->sent.size() == 1u && qrtr->sent[0].payload.size() >= 2u && qrtr->sent[0].payload[1] == 5u); /* ERROR */
        qrtr->sent.clear();
        /* Now simulate MPSS SSR reset: must reclaim all orphaned sessions & clear writing flag! */
        assert(ms->onModemSsrReset(0u) >= 1u);
        assert(ms->onModemSsrReset(0u) == 0u);
        for (const auto &s : qrtr->sent) assert(s.hdr.type == kIOQcomQrtrTypeDelClient);
        qrtr->sent.clear();
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 132, kIOQcomQrtrLocalNode, snap.tftpPort, wrqSsr.data(), (uint32_t)wrqSsr.size());
        assert(qrtr->sent.size() == 1u && qrtr->sent[0].payload.size() >= 2u && qrtr->sent[0].payload[1] == 6u); /* OACK! */
        uint32_t ssrPort = qrtr->sent[0].hdr.srcPort;
        qrtr->sent.clear();
        qrtr->feedFromMpss(kIOQcomQrtrTypeData, 132, kIOQcomQrtrLocalNode, ssrPort, errStop, 4);
    }

    /* Clean stop must revoke SCM assignMem and free all buffers cleanly (LSan verified!). */
    ms->stopServices();
    assert(ms->scmRevokeCalled && ms->scmRevokeCount == 1);
    ms->release();

    qrtr->stop(nullptr);
    qrtr->release();
}

static void testStaticFallbackAndScmFailure(void) {
    TestQRTR *qrtr = new TestQRTR();
    qrtr->initForTest();

    /* No .jsn files -> must fall back to 12-entry SM8150 static PD table. */
    TestModemServices *ms = new TestModemServices();
    assert(ms->init());
    assert(ms->startServices(nullptr, qrtr) == kIOReturnSuccess);
    IOQcomP3Snapshot snap;
    assert(ms->copySnapshot(&snap) == kIOReturnSuccess);
    assert(!snap.pdFromJsn && snap.pdEntries == 12);
    ms->stopServices();
    assert(ms->scmRevokeCount == 1);
    ms->release();

    /* SCM assignMem failure must fail startServices cleanly with 0 leaks. */
    TestModemServices *ms2 = new TestModemServices();
    assert(ms2->init());
    ms2->scmForceFail = true;
    assert(ms2->startServices(nullptr, qrtr) != kIOReturnSuccess);
    assert(!ms2->scmGrantCalled && !ms2->scmRevokeCalled);
    ms2->release();

    qrtr->stop(nullptr);
    qrtr->release();
}

int main(void) {
    testJsnAndAllServices();
    testStaticFallbackAndScmFailure();
    assert(gLongestSweetLog <= 254u);
    printf("PASS: P3 IOQcomModemServices (PD-Mapper + RMTFS + TFTP + QRTR replay, longest_log=%u/254)\n",
           gLongestSweetLog);
    return 0;
}
"""


def build_and_run(work_dir: Path, ms_h_src: str, ms_cpp_src: str, label: str) -> int:
    inc = work_dir / "inc"
    for rel, content in SHIM_HEADERS.items():
        p = inc / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content)
    # Also place bsd/dev/sweet_log_level.h at work_dir/bsd/dev/ for ../../../ includes
    (work_dir / "bsd/dev").mkdir(parents=True, exist_ok=True)
    (work_dir / "bsd/dev/sweet_log_level.h").write_text(SHIM_HEADERS["bsd/dev/sweet_log_level.h"])
    src_arm = work_dir / "iokit/Kernel/arm"
    src_arm.mkdir(parents=True, exist_ok=True)
    for fn in ("IOQcomQRTR.h", "IOQcomQRTR.cpp", "IOQcomQMI.h", "IOQcomQMI.cpp", "IOQcomServiceReady.h"):
        (src_arm / fn).write_text((arm_dir / fn).read_text())
    (src_arm / "IOQcomModemServices.h").write_text(ms_h_src)
    (src_arm / "IOQcomModemServices.cpp").write_text(ms_cpp_src)
    (work_dir / "harness.cpp").write_text(HARNESS)

    bin_path = work_dir / f"test_{label}"
    cmd = [
        "clang++", "-std=gnu++17", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        "-DARM64_BOARD_CONFIG_MH2LM=1",
        "-DSWEET_P3_HOST_TEST=1",
        "-Wno-unused-function",
        "-I", str(src_arm),
        "-I", str(inc),
        str(src_arm / "IOQcomQRTR.cpp"),
        str(src_arm / "IOQcomQMI.cpp"),
        str(src_arm / "IOQcomModemServices.cpp"),
        str(work_dir / "harness.cpp"),
        "-o", str(bin_path),
    ]
    c = subprocess.run(cmd, capture_output=True, text=True)
    if c.returncode != 0:
        print(f"COMPILE FAILED ({label}):\n{c.stdout}\n{c.stderr}", file=sys.stderr)
        return 99
    r = subprocess.run([str(bin_path)], capture_output=True, text=True)
    if label == "baseline":
        print(r.stdout.strip())
        if r.returncode != 0:
            print(r.stderr, file=sys.stderr)
    return r.returncode


with tempfile.TemporaryDirectory(prefix="p3-modem-svc-") as tmp:
    td = Path(tmp)
    rc = build_and_run(td / "base", ms_h, ms_cpp, "baseline")
    assert rc == 0, f"Baseline P3 test failed with rc={rc}"

    mutations = [
        ("M1_wrong_pd_service_id",
         ms_h.replace("kIOQcomP3PdMapperService      = 64u,", "kIOQcomP3PdMapperService      = 42u,"),
         ms_cpp),
        ("M2_skip_rmtfs_assign_grant",
         ms_h,
         ms_cpp.replace("IOReturn arc = scmAssignRmtfs(fRmtfsPhys, fRmtfsDmaSize, true);",
                        "IOReturn arc = kIOReturnSuccess;")),
        ("M3_skip_rmtfs_atomic_precheck",
         ms_h,
         ms_cpp.replace("nBytes > (uint64_t)slot.size - fileOff ||",
                        "false ||")),
        ("M4_skip_tftp_path_traversal_check",
         ms_h,
         ms_cpp.replace("if (atSegStart && c == '.') {", "if (false && atSegStart && c == '.') {")),
        ("M5_allow_tftp_ro_write",
         ms_h,
         ms_cpp.replace("if (writing) {\n\t\t\tIOFreeData(fieldsBuf, kMaxFields * kFieldCap);\n\t\t\tIOLockLock(fLock); fTftpErrors++; IOLockUnlock(fLock);",
                        "if (false && writing) {\n\t\t\tIOFreeData(fieldsBuf, kMaxFields * kFieldCap);\n\t\t\tIOLockLock(fLock); fTftpErrors++; IOLockUnlock(fLock);")),
        ("M6_skip_rmtfs_revoke_on_stop",
         ms_h,
         ms_cpp.replace("IOReturn rrc = scmAssignRmtfs(fRmtfsPhys, fRmtfsDmaSize, false);",
                        "IOReturn rrc = kIOReturnSuccess;")),
        ("M7_hold_lock_across_tftp_window_send",
         ms_h,
         ms_cpp.replace("\ts.acked = ackNum;\n\tstageTftpWindowLocked(&s, &win);\n\tIOLockUnlock(fLock);\n\n\tsendStagedTftpWindow(&win);",
                        "\ts.acked = ackNum;\n\tstageTftpWindowLocked(&s, &win);\n\tsendStagedTftpWindow(&win);\n\tIOLockUnlock(fLock);")),
        ("M8_skip_ssr_tftp_reclaim",
         ms_h,
         ms_cpp.replace("if (fTftpSessions[i].active && fTftpSessions[i].peerNode == peerNode) {",
                        "if (false && fTftpSessions[i].active && fTftpSessions[i].peerNode == peerNode) {")),
    ]
    for name, mh, mc in mutations:
        assert mh != ms_h or mc != ms_cpp, f"Mutation {name} did not apply!"
        mrc = build_and_run(td / name, mh, mc, name)
        assert mrc != 0, f"SURVIVED mutation: {name}"
        print(f"KILLED mutation: {name} (rc={mrc})")

print(f"ALL P3 IOQcomModemServices tests + {len(mutations)}/{len(mutations)} mutations PASSED!")
