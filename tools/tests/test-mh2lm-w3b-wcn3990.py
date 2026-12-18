#!/usr/bin/env python3
"""
W3b host test: Qualcomm SM8150 WCN3990 Native CE64 + HTC + WMI-TLV Wi-Fi Scan (0265).

Verifies:
  - Static invariants: IOQcomWcn3990.cpp registered in files.arm64, wired into
    IOQcomICNSS.cpp (runWlfwProbeWork + shutdown), zero IOSleep/delay polling,
    zero ldoc10 references.
  - Real C++ ASan/UBSan test compiling IOQcomQRTR.cpp + IOQcomQMI.cpp +
    IOQcomICNSS.cpp + IOQcomWcn3990.cpp:
      * T1: Pure codec unit tests (freq->channel, 802.11 Beacon/ProbeResp parser
            covering OPEN/WEP/WPA/WPA2/WPA3-SAE/WPA2-3/hidden/non-beacon/truncated,
            WMI-TLV {len, tag} wire format, 176B resource_config, WMI_SCAN_FILTER_PROBE_REQ
            inversion, WMI SVC_READY / READY / SCAN / MGMT_RX decode & negative cases).
      * T2: Full end-to-end WCN3990 CE64 -> HTC (2-credit flow control + trailer credits
            including bodyLen=0 credit-only packet) -> WMI-TLV (SERVICE_READY -> 32-bit
            Stage-1 IOVA host_memory_chunks -> INIT -> READY -> VDEV_CREATE ->
            SCAN_CHAN_LIST -> START_SCAN -> 4x MGMT_RX Beacons/ProbeResps with BSSID
            dedup -> SCAN_COMPLETED -> VDEV_DELETE -> clean teardown with dmaLiveCount=0,
            all CE0..CE3 IRQs masked-in-ISR & detached on stop, longest_log <= 254).
      * T3: Timeout & clean rollback when target never sends HTC_MSG_READY
            (dmaLiveCount=0, IRQs detached).
      * T4: 12/12 targeted W3b mutations killed.
"""
import re
import subprocess
import sys
import tempfile
from pathlib import Path

if len(sys.argv) < 2:
    print("Usage: test-mh2lm-w3b-wcn3990.py EXTRACTED_XNU")
    sys.exit(1)

xnu_root = Path(sys.argv[1]).resolve()
arm_dir = xnu_root / "iokit/Kernel/arm"
files_arm64 = (xnu_root / "iokit/conf/files.arm64").read_text()
icnss_cpp = (arm_dir / "IOQcomICNSS.cpp").read_text()
wcn_h = (arm_dir / "IOQcomWcn3990.h").read_text()
WCN_UNIT_NAMES = (
    "IOQcomWcn3990.cpp",
    "IOQcomWcn3990Codec.cpp",
    "IOQcomWcn3990Transport.cpp",
    "IOQcomWcn3990Eapol.cpp",
    "IOQcomWcn3990Bridge.cpp",
)
wcn_units = {name: (arm_dir / name).read_text() for name in WCN_UNIT_NAMES}
wcn_internal_h = (arm_dir / "IOQcomWcn3990Internal.h").read_text()
wcn_all_src = wcn_internal_h + "\n" + "\n".join(wcn_units.values())

# ---- 1. Static architectural invariants ----
for _uname in WCN_UNIT_NAMES:
    assert f"iokit/Kernel/arm/{_uname}" in files_arm64, f"Missing {_uname} in files.arm64"
assert "iokit/Kernel/arm/IOQcomWpaCrypto.cpp" in files_arm64
assert "iokit/Kernel/arm/IOQcomSaeCrypto.cpp" in files_arm64
assert "sweet_wcn3990_start_runtime(this, isRecovery)" in icnss_cpp
assert "sweet_wcn3990_stop_for_recovery();" in icnss_cpp
assert "sweet_wcn3990_on_pdr_down();" in icnss_cpp
assert "sweet_wcn3990_run_scan(this)" in icnss_cpp
assert "sweet_wcn3990_stop();" in icnss_cpp
assert "IOSleep(" not in wcn_all_src, "IOQcomWcn3990 units must not poll with IOSleep()"
assert "ldoc10" not in wcn_all_src and "ldoc10" not in wcn_h
# W5.5a: Split control/data CE thread_calls, scatter TX, zero-copy Eth2 RX, zero >=256B stack arrays.
assert "fCeCtrlWorkCall" in wcn_all_src and "fCeDataWorkCall" in wcn_all_src
assert "ceSendScatter(" in wcn_all_src and "htcSend2(" in wcn_all_src
assert "fDataRxZeroCopy" in wcn_all_src and "WcnHeapBuf" in wcn_all_src
# W5.5b+W5.5c: Fine-grained 3-lock hierarchy, 4 independent wait domains, unified WcnActiveRegistry, 5-unit split.
assert "fStateLock" in wcn_all_src and "fBssLock" in wcn_all_src and "fTxLock" in wcn_all_src
assert not re.search(r"\bfLock\b", wcn_all_src) and not re.search(r"\bfLock\b", wcn_h)
assert "kWcnWaitCtrl" in wcn_all_src and "kWcnWaitScan" in wcn_all_src and "kWcnWaitJoin" in wcn_all_src and "kWcnWaitTx" in wcn_all_src
assert "class WcnActiveRegistry" in wcn_units["IOQcomWcn3990Bridge.cpp"] and "struct WcnActiveRef" in wcn_units["IOQcomWcn3990Bridge.cpp"]
assert "gActiveWcn3990" not in wcn_all_src
for _uname, _utxt in wcn_units.items():
    _ulines = _utxt.splitlines()
    for idx_l, ln in enumerate(_ulines, 1):
        st = ln.strip()
        if st.startswith(("static ", "const ", "//", "*")):
            continue
        ctx_window = "\n".join(_ulines[max(0, idx_l - 10):idx_l])
        if "WcnJoinScratch" in ctx_window:
            continue
        m_arr = re.search(r"\b(?:uint8_t|char)\s+(\w+)\s*\[\s*([0-9A-Za-z_\-\s]+)\s*\]", st)
        if m_arr:
            sz_tok = m_arr.group(2).strip()
            assert not ((sz_tok.isdigit() and int(sz_tok) >= 256) or "kWcnCeBufSize" in sz_tok), (
                f"W5.5a stack violation at {_uname}:{idx_l}: {st}"
            )
        assert not re.match(r"^WcnScanBss\s+[A-Za-z_]\w*\s*;", st), (
            f"W5.5a stack WcnScanBss violation at {_uname}:{idx_l}: {st}"
        )
print("PASS: W3b static invariants (5 W5.5c units in files.arm64, ICNSS wiring, zero IOSleep, zero ldoc10, W5.5a zero >=256B stack)")

# ---- 2. Minimal XNU mock headers for ASan/UBSan compilation ----
MOCK_HEADERS = {
    "IOKit/IOLib.h": """
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef int IOReturn;
typedef uint32_t IOOptionBits;
typedef int IOInterruptState;
typedef uintptr_t vm_offset_t;
#define kIOReturnSuccess      0
#define kIOReturnError        (-1)
#define kIOReturnNoMemory     (-2)
#define kIOReturnBadArgument  (-3)
#define kIOReturnNotReady     (-4)
#define kIOReturnTimeout      (-5)
#define kIOReturnBusy         (-6)
#define kIOReturnUnsupported  (-7)
#define kIOReturnNoSpace      (-8)
#define kIOReturnNotFound     (-9)
#define kIOReturnNoResources  (-10)
#define kIOReturnAborted      (-11)
#define kIOReturnIOError      (-12)
#define kIOReturnNotPermitted (-13)
struct MockLock { int locked; };
typedef MockLock IOLock;
typedef MockLock IOSimpleLock;
extern int gMockRecursiveLockFaults;
static inline IOLock *IOLockAlloc(void) { return (IOLock *)calloc(1, sizeof(IOLock)); }
static inline void IOLockFree(IOLock *l) { free(l); }
static inline void IOLockLock(IOLock *l) { if (l->locked) gMockRecursiveLockFaults++; l->locked = 1; }
static inline void IOLockUnlock(IOLock *l) { l->locked = 0; }
static inline IOSimpleLock *IOSimpleLockAlloc(void) { return (IOSimpleLock *)calloc(1, sizeof(IOSimpleLock)); }
static inline void IOSimpleLockFree(IOSimpleLock *l) { free(l); }
static inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) { l->locked = 1; return 0; }
static inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState s) { (void)s; l->locked = 0; }
static inline void *IOMallocData(size_t sz) { return malloc(sz ? sz : 1u); }
static inline void IOFreeData(void *p, size_t) { free(p); }
#define IONewZero(type, count) ((type *)calloc((count), sizeof(type)))
#define IODelete(ptr, type, count) do { ::free(ptr); (ptr) = nullptr; } while (0)
static inline void IOSleep(unsigned) {}
void IOLog(const char *fmt, ...);
""",
    "IOKit/IOService.h": """
#pragma once
#include <IOKit/IOLib.h>
class OSObject {
public:
    int refs = 1;
    virtual ~OSObject() = default;
    void retain() { refs++; }
    void release() { if (--refs <= 0) delete this; }
};
class OSData : public OSObject {
public:
    uint8_t *buf; unsigned int len;
    OSData(const void *p, unsigned int n) : len(n) {
        buf = (uint8_t *)malloc(n ? n : 1);
        if (n) memcpy(buf, p, n);
    }
    ~OSData() override { free(buf); }
    const void *getBytesNoCopy() const { return buf; }
    unsigned int getLength() const { return len; }
    static OSData *withBytes(const void *p, unsigned int n) { return new OSData(p, n); }
};
class OSString : public OSObject {
public:
    char s[64];
    explicit OSString(const char *str) { snprintf(s, sizeof(s), "%s", str); }
    const char *getCStringNoCopy() const { return s; }
};
class OSArray : public OSObject {
public:
    OSObject *items[16]; unsigned int cnt = 0;
    void setObject(OSObject *o) { if (cnt < 16) { o->retain(); items[cnt++] = o; } }
    unsigned int getCount() const { return cnt; }
    OSObject *getObject(unsigned int i) const { return i < cnt ? items[i] : nullptr; }
    ~OSArray() override { for (unsigned int i = 0; i < cnt; ++i) items[i]->release(); }
};
class OSDictionary : public OSObject {
public:
    const char *keys[32]; OSObject *vals[32]; unsigned int cnt = 0;
    void setObject(const char *k, OSObject *v) {
        for (unsigned int i = 0; i < cnt; ++i) {
            if (strcmp(keys[i], k) == 0) { v->retain(); vals[i]->release(); vals[i] = v; return; }
        }
        if (cnt < 32) { keys[cnt] = k; v->retain(); vals[cnt] = v; cnt++; }
    }
    OSObject *getObject(const char *k) const {
        for (unsigned int i = 0; i < cnt; ++i) if (strcmp(keys[i], k) == 0) return vals[i];
        return nullptr;
    }
    ~OSDictionary() override { for (unsigned int i = 0; i < cnt; ++i) vals[i]->release(); }
};
class IONotifier : public OSObject { public: virtual void remove() { release(); } };
class IOService;
typedef void (*IOInterruptAction)(OSObject *target, void *refCon, IOService *nub, int source);
typedef bool (*IOServiceMatchingNotificationHandler)(void *target, void *refCon, IOService *newService, IONotifier *notifier);
class IOService : public OSObject {
public:
    OSDictionary *props = new OSDictionary();
    ~IOService() override { props->release(); }
    virtual bool init(OSDictionary *dict = nullptr) { (void)dict; return true; }
    virtual bool start(IOService *) { return true; }
    virtual void stop(IOService *) {}
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void free() {}
    void registerService() {}
    struct IODeviceMemoryMock {
        uint64_t pa, len;
        uint64_t getPhysicalAddress() const { return pa; }
        uint64_t getLength() const { return len; }
    };
    IODeviceMemoryMock devMem0{ 0x18800000ULL, 0x800000ULL };
    IODeviceMemoryMock *getDeviceMemoryWithIndex(unsigned idx) { return idx == 0 ? &devMem0 : nullptr; }
    void setProperty(const char *k, OSObject *v) { props->setObject(k, v); }
    void setProperty(const char *k, unsigned long long v, unsigned int) {
        OSData *d = OSData::withBytes(&v, sizeof(v));
        props->setObject(k, d); d->release();
    }
    OSObject *getProperty(const char *k) const { return props->getObject(k); }
    OSObject *copyProperty(const char *k) const {
        OSObject *o = props->getObject(k); if (o) o->retain(); return o;
    }
    static OSDictionary *serviceMatching(const char *) { return new OSDictionary(); }
    static IONotifier *addMatchingNotification(const void *, OSDictionary *,
        IOServiceMatchingNotificationHandler, void *, void *) {
        return new IONotifier();
    }
    static IOService *waitForMatchingService(OSDictionary *, uint64_t = 0ULL) {
        return nullptr;
    }
};
static const void *gIOFirstPublishNotification = (const void *)1;
#define OSDeclareDefaultStructors(cls) public: cls() = default; ~cls() override = default;
#define OSDefineMetaClassAndStructors(cls, sup)
#define OSDynamicCast(cls, obj) dynamic_cast<cls *>(obj)
#define OSSafeReleaseNULL(x) do { if (x) { (x)->release(); (x) = nullptr; } } while (0)
""",
    "IOKit/IOLocks.h": "#pragma once\n#include <IOKit/IOLib.h>\n",
    "IOKit/IOReturn.h": "#pragma once\n#include <IOKit/IOLib.h>\n",
    "IOKit/IODeviceMemory.h": "#pragma once\n#include <IOKit/IOService.h>\ntypedef IOService::IODeviceMemoryMock IODeviceMemory;\nclass IOMemoryMap { public: void release() {} };\n",
    "IOKit/IOPlatformExpert.h": "#pragma once\n#include <IOKit/IOService.h>\n",
    "libkern/c++/OSArray.h": "#pragma once\n#include <IOKit/IOService.h>\n",
    "libkern/c++/OSData.h": "#pragma once\n#include <IOKit/IOService.h>\n",
    "libkern/c++/OSDictionary.h": "#pragma once\n#include <IOKit/IOService.h>\n",
    "libkern/c++/OSString.h": "#pragma once\n#include <IOKit/IOService.h>\n",
    "libkern/OSAtomic.h": "#pragma once\n",
    "kern/thread_call.h": """
#pragma once
#include <stdint.h>
typedef void *thread_call_param_t;
typedef void (*thread_call_func_t)(thread_call_param_t, thread_call_param_t);
struct MockThreadCall { thread_call_func_t fn; thread_call_param_t p0; int pending; };
typedef MockThreadCall *thread_call_t;
extern int gMockDeferThreadCalls;
static inline thread_call_t thread_call_allocate(thread_call_func_t fn, thread_call_param_t p0) {
    MockThreadCall *c = (MockThreadCall *)calloc(1, sizeof(MockThreadCall));
    c->fn = fn; c->p0 = p0; return c;
}
static inline void thread_call_free(thread_call_t c) { free(c); }
static inline bool thread_call_enter(thread_call_t c) {
    if (!c) return false;
    c->pending = 1;
    if (!gMockDeferThreadCalls) {
        c->pending = 0;
        c->fn(c->p0, nullptr);
    }
    return true;
}
static inline bool thread_call_enter1(thread_call_t c, thread_call_param_t p1) {
    if (!c) return false;
    c->fn(c->p0, p1);
    return true;
}
static inline bool thread_call_cancel_wait(thread_call_t c) {
    if (c) c->pending = 0;
    return true;
}
""",
    "kern/clock.h": """
#pragma once
#include <stdint.h>
#define NSEC_PER_MSEC 1000000ULL
#define kMillisecondScale 1000u
static inline uint64_t mach_absolute_time(void) { return 1000ULL; }
static inline void clock_interval_to_absolutetime_interval(uint32_t interval, uint32_t scale, uint64_t *res) {
    *res = (uint64_t)interval * (uint64_t)scale;
}
static inline void clock_interval_to_deadline(uint32_t interval, uint64_t scale, uint64_t *res) {
    (void)scale; *res = 1000ULL + (uint64_t)interval;
}
""",
    "kern/sched_prim.h": """
#pragma once
#include <stdint.h>
typedef void *event_t;
typedef int wait_result_t;
#define THREAD_UNINT 0
#define THREAD_WAITING 1
#define THREAD_CONTINUE_NULL nullptr
#define TIMEOUT_URGENCY_SYS_CRITICAL 0
static inline void thread_wakeup(event_t) {}
static inline wait_result_t assert_wait_deadline_with_leeway(event_t, int, int, uint64_t, uint64_t) { return 0; }
static inline void thread_block(void *) {}
""",
    "pexpert/pexpert.h": """
#pragma once
#include <stdint.h>
#include <string.h>
extern uint32_t gMockIcnssMode;
static inline bool PE_parse_boot_argn(const char *arg, void *val, int max_len) {
    if (strcmp(arg, "sweeticnss") == 0 && max_len >= 4) {
        *(uint32_t *)val = gMockIcnssMode;
        return true;
    }
    return false;
}
""",
    "IOQcomGLINK.h": r"""
#pragma once
#include <IOKit/IOService.h>
enum : uint32_t {
    kIOQcomGlinkEdgeCount = 4u,
    kIOQcomGlinkEdgeMpss = 0u,
    kIOQcomGlinkDefaultRxIntents = 8u,
    kIOQcomGlinkDefaultRxIntentSz = 4096u,
};
struct IOQcomGlinkClientOps {
    void *ctx;
    void (*onRx)(void *, uint32_t, const char *, const void *, uint32_t);
    void (*onState)(void *, uint32_t, const char *, bool);
};
class IOQcomGLINK : public IOService {
public:
    static IOQcomGLINK *copyController(void) { return nullptr; }
    static IONotifier *watchController(bool (*)(void *, IOQcomGLINK *), void *) { return nullptr; }
    IOReturn registerChannelClient(uint32_t, const char *, const IOQcomGlinkClientOps *, uint32_t, uint32_t) { return kIOReturnSuccess; }
    IOReturn send(uint32_t, const char *, const void *, uint32_t) { return kIOReturnSuccess; }
};
""",
    "bsd/dev/sweet_log_level.h": """
#pragma once
#include <IOKit/IOLib.h>
#define SWEET_LOG_INFO(...)  IOLog(__VA_ARGS__)
#define SWEET_LOG_WARN(...)  IOLog(__VA_ARGS__)
#define SWEET_LOG_ERROR(...) IOLog(__VA_ARGS__)
#define SWEET_LOG_DEBUG(...) do { } while (0)
""",
}

HARNESS_CPP = r"""
#include "IOQcomWcn3990.h"
#include "IOQcomWpaCrypto.h"
#include "IOQcomSaeCrypto.h"
#include "IOQcomICNSS.h"
#include "IOQcomQRTR.h"
#include "IOQcomQMI.h"
#include "bearssl_hash.h"
#include "bearssl_block.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <vector>
#include <string>
#include <map>

/* Host-only FIPS 180-4 SHA-256 provider for BearSSL's br_sha256_* prototype
 * (matches kernel osfmk/corecrypto/ccsha256_ltc_di.c). */
static const uint32_t kHostSha256K[64] = {
	0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
	0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
	0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
	0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
	0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
	0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
	0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
	0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};
static inline uint32_t hostRotr32(uint32_t x, unsigned n) { return (x >> n) | (x << (32u - n)); }
static void hostSha256Compress(uint32_t h[8], const uint8_t b[64]) {
	uint32_t w[64];
	for (int i = 0; i < 16; ++i)
		w[i] = ((uint32_t)b[i*4]<<24)|((uint32_t)b[i*4+1]<<16)|((uint32_t)b[i*4+2]<<8)|b[i*4+3];
	for (int i = 16; i < 64; ++i) {
		uint32_t s0 = hostRotr32(w[i-15],7)^hostRotr32(w[i-15],18)^(w[i-15]>>3);
		uint32_t s1 = hostRotr32(w[i-2],17)^hostRotr32(w[i-2],19)^(w[i-2]>>10);
		w[i] = w[i-16] + s0 + w[i-7] + s1;
	}
	uint32_t a=h[0],bb=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
	for (int i = 0; i < 64; ++i) {
		uint32_t S1 = hostRotr32(e,6)^hostRotr32(e,11)^hostRotr32(e,25);
		uint32_t ch = (e & f) ^ ((~e) & g);
		uint32_t t1 = hh + S1 + ch + kHostSha256K[i] + w[i];
		uint32_t S0 = hostRotr32(a,2)^hostRotr32(a,13)^hostRotr32(a,22);
		uint32_t maj = (a & bb) ^ (a & c) ^ (bb & c);
		uint32_t t2 = S0 + maj;
		hh=g; g=f; f=e; e=d+t1; d=c; c=bb; bb=a; a=t1+t2;
	}
	h[0]+=a; h[1]+=bb; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
}
extern "C" void br_sha256_init(br_sha256_context *cc) {
	static const uint32_t iv[8] = {
		0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
		0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u
	};
	memcpy(cc->val, iv, sizeof(iv));
	cc->count = 0;
}
extern "C" void br_sha256_update(br_sha256_context *cc, const void *data, size_t len) {
	const uint8_t *p = (const uint8_t *)data;
	size_t idx = (size_t)(cc->count & 63u);
	cc->count += len;
	if (idx > 0 && idx + len >= 64u) {
		memcpy(cc->buf + idx, p, 64u - idx);
		hostSha256Compress(cc->val, cc->buf);
		p += 64u - idx; len -= 64u - idx; idx = 0;
	}
	while (len >= 64u) { hostSha256Compress(cc->val, p); p += 64u; len -= 64u; }
	if (len > 0) memcpy(cc->buf + idx, p, len);
}
extern "C" void br_sha256_out(const br_sha256_context *cc, void *dst) {
	br_sha256_context tmp = *cc;
	uint64_t bits = tmp.count * 8u;
	uint8_t pad = 0x80u;
	br_sha256_update(&tmp, &pad, 1);
	uint8_t z = 0;
	while ((tmp.count & 63u) != 56u) br_sha256_update(&tmp, &z, 1);
	uint8_t be[8];
	for (int i = 0; i < 8; ++i) be[i] = (uint8_t)(bits >> (56 - i * 8));
	br_sha256_update(&tmp, be, 8);
	uint8_t *o = (uint8_t *)dst;
	for (int i = 0; i < 8; ++i) {
		o[i*4]=(uint8_t)(tmp.val[i]>>24); o[i*4+1]=(uint8_t)(tmp.val[i]>>16);
		o[i*4+2]=(uint8_t)(tmp.val[i]>>8); o[i*4+3]=(uint8_t)tmp.val[i];
	}
}

/* Host RFC 3394 AES-128 Key Wrap helper for simulated AP EAPOL M3 testing. */
static void hostAes128EcbEnc(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) {
	br_aes_ct_cbcenc_keys cx;
	uint8_t iv[16] = {};
	memcpy(out, in, 16);
	br_aes_ct_cbcenc_init(&cx, key, 16);
	br_aes_ct_cbcenc_run(&cx, iv, out, 16);
}
static std::vector<uint8_t> hostAesKeyWrap(const uint8_t kek[16], const uint8_t *plain, uint32_t plainLen) {
	assert(plainLen >= 16 && (plainLen % 8) == 0);
	uint32_t n = plainLen / 8;
	uint8_t a[8] = { 0xa6,0xa6,0xa6,0xa6,0xa6,0xa6,0xa6,0xa6 };
	std::vector<uint8_t> r(plain, plain + plainLen);
	uint8_t in[16], out[16];
	for (uint32_t j = 0; j < 6; ++j) {
		for (uint32_t i = 1; i <= n; ++i) {
			memcpy(in, a, 8);
			memcpy(in + 8, r.data() + (i - 1) * 8, 8);
			hostAes128EcbEnc(kek, in, out);
			uint32_t t = n * j + i;
			memcpy(a, out, 8);
			a[4] ^= (uint8_t)((t >> 24) & 0xffu);
			a[5] ^= (uint8_t)((t >> 16) & 0xffu);
			a[6] ^= (uint8_t)((t >> 8) & 0xffu);
			a[7] ^= (uint8_t)(t & 0xffu);
			memcpy(r.data() + (i - 1) * 8, out + 8, 8);
		}
	}
	std::vector<uint8_t> res(8 + plainLen);
	memcpy(res.data(), a, 8);
	memcpy(res.data() + 8, r.data(), plainLen);
	return res;
}

int gMockRecursiveLockFaults = 0;
int gMockDeferThreadCalls = 0;
uint32_t gMockIcnssMode = 4u;

static size_t gLongestLog = 0;
static std::vector<std::string> gLogs;

void IOLog(const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0) {
		size_t len = (size_t)n;
		if (len > gLongestLog) gLongestLog = len;
		gLogs.emplace_back(buf);
	}
}

static uint16_t rdLe16(const uint8_t *p) { return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rdLe32(const uint8_t *p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wrLe16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v & 0xffu); p[1] = (uint8_t)(v >> 8); }
static void wrLe32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v & 0xffu); p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu); p[3] = (uint8_t)((v >> 24) & 0xffu);
}
static void putTlv(std::vector<uint8_t> &v, uint16_t tag, const void *payload, uint16_t len) {
	uint8_t hdr[4];
	wrLe16(hdr + 0, len);
	wrLe16(hdr + 2, tag);
	v.insert(v.end(), hdr, hdr + 4);
	if (len > 0 && payload) {
		const uint8_t *b = (const uint8_t *)payload;
		v.insert(v.end(), b, b + len);
	}
}

/* Build a realistic 802.11 Beacon (0x80) or ProbeResp (0x50) frame. */
static std::vector<uint8_t> make80211Frame(uint8_t fc0, const uint8_t bssid[6],
    uint16_t capInfo, const char *ssid, uint8_t dsChan,
    const std::vector<uint8_t> &extraIes)
{
	std::vector<uint8_t> f(36, 0);
	f[0] = fc0;
	memset(&f[4], 0xff, 6);
	memcpy(&f[10], bssid, 6);
	memcpy(&f[16], bssid, 6);
	wrLe16(&f[34], capInfo);
	/* SSID IE (0) */
	size_t slen = ssid ? strlen(ssid) : 0;
	f.push_back(0x00);
	f.push_back((uint8_t)slen);
	if (slen > 0) f.insert(f.end(), ssid, ssid + slen);
	/* DS Param IE (3) */
	if (dsChan > 0) {
		f.push_back(0x03);
		f.push_back(0x01);
		f.push_back(dsChan);
	}
	f.insert(f.end(), extraIes.begin(), extraIes.end());
	return f;
}

static std::vector<uint8_t> makeRsnIe(const std::vector<uint8_t> &akmTypes)
{
	/* RSN IE: id=0x30, version=1, group=CCMP(4), pairwiseCount=1 + CCMP(4), akmCount + N*4 */
	std::vector<uint8_t> body;
	body.push_back(1); body.push_back(0); /* version 1 */
	body.insert(body.end(), { 0x00, 0x0f, 0xac, 0x04 }); /* group */
	body.push_back(1); body.push_back(0); /* 1 pairwise */
	body.insert(body.end(), { 0x00, 0x0f, 0xac, 0x04 }); /* pairwise CCMP */
	body.push_back((uint8_t)akmTypes.size()); body.push_back(0);
	for (uint8_t t : akmTypes) {
		body.insert(body.end(), { 0x00, 0x0f, 0xac, t });
	}
	std::vector<uint8_t> ie;
	ie.push_back(0x30);
	ie.push_back((uint8_t)body.size());
	ie.insert(ie.end(), body.begin(), body.end());
	return ie;
}

/* ---- T1: Pure Codec Unit Tests ---- */
static void runT1Codecs(void)
{
	/* Freq -> Channel */
	assert(ioQcomWcnFreqToChannel(2412) == 1);
	assert(ioQcomWcnFreqToChannel(2437) == 6);
	assert(ioQcomWcnFreqToChannel(2462) == 11);
	assert(ioQcomWcnFreqToChannel(2472) == 13);
	assert(ioQcomWcnFreqToChannel(2484) == 14);
	assert(ioQcomWcnFreqToChannel(5180) == 36);
	assert(ioQcomWcnFreqToChannel(5220) == 44);
	assert(ioQcomWcnFreqToChannel(5745) == 149);
	assert(ioQcomWcnFreqToChannel(5825) == 165);
	assert(ioQcomWcnFreqToChannel(2400) == 0);
	assert(ioQcomWcnFreqToChannel(6000) == 0);

	/* Channel number -> Freq (WMI_MGMT_RX_EVENTID sends channel number, not MHz!) */
	assert(ioQcomWcnChannelToFreq(1) == 2412);
	assert(ioQcomWcnChannelToFreq(6) == 2437);
	assert(ioQcomWcnChannelToFreq(14) == 2484);
	assert(ioQcomWcnChannelToFreq(36) == 5180);
	assert(ioQcomWcnChannelToFreq(149) == 5745);
	assert(ioQcomWcnChannelToFreq(2437) == 2437);
	assert(ioQcomWcnChannelToFreq(5745) == 5745);

	const uint8_t b1[6] = { 0xaa, 0xbb, 0xcc, 0x11, 0x22, 0x33 };
	WcnScanBss bss;

	/* Open + TIM IE 5 (DTIM period parsing: valid 3, invalid 0/20 ignored) */
	auto fOpen = make80211Frame(0x80, b1, 0x0401, "CafeOpen", 1, { 5, 4, 0, 3, 0, 0 });
	assert(ioQcomWcnParseBeaconOrProbe(fOpen.data(), (uint32_t)fOpen.size(), 2412, -55, &bss));
	assert(bss.security == kWcnSecOpen && strcmp(ioQcomWcnSecurityName(bss.security), "OPEN") == 0);
	assert(strcmp(bss.ssid, "CafeOpen") == 0 && bss.channel == 1 && bss.rssiDbm == -55 && bss.dtimPeriod == 3u);
	auto fBadDtim = make80211Frame(0x80, b1, 0x0401, "CafeOpen", 1, { 5, 4, 0, 20, 0, 0 });
	assert(ioQcomWcnParseBeaconOrProbe(fBadDtim.data(), (uint32_t)fBadDtim.size(), 2412, -55, &bss));
	assert(bss.dtimPeriod == 0u);

	/* WEP */
	auto fWep = make80211Frame(0x80, b1, 0x0411, "OldWEP", 6, {});
	assert(ioQcomWcnParseBeaconOrProbe(fWep.data(), (uint32_t)fWep.size(), 2437, -70, &bss));
	assert(bss.security == kWcnSecWep && strcmp(ioQcomWcnSecurityName(bss.security), "WEP") == 0);

	/* WPA2-PSK ProbeResp */
	auto fWpa2 = make80211Frame(0x50, b1, 0x0411, "HomeNet", 11, makeRsnIe({ 2 }));
	assert(ioQcomWcnParseBeaconOrProbe(fWpa2.data(), (uint32_t)fWpa2.size(), 2462, -48, &bss));
	assert(bss.security == kWcnSecWpa2 && strcmp(ioQcomWcnSecurityName(bss.security), "WPA2") == 0);

	/* WPA3-SAE */
	auto fWpa3 = make80211Frame(0x80, b1, 0x0411, "Lab5G", 0, makeRsnIe({ 8 }));
	assert(ioQcomWcnParseBeaconOrProbe(fWpa3.data(), (uint32_t)fWpa3.size(), 5745, -52, &bss));
	assert(bss.security == kWcnSecWpa3Sae && strcmp(ioQcomWcnSecurityName(bss.security), "WPA3") == 0);
	assert(bss.channel == 149);

	/* WPA2/3 transition */
	auto fMix = make80211Frame(0x80, b1, 0x0411, "DualSec", 0, makeRsnIe({ 2, 8 }));
	assert(ioQcomWcnParseBeaconOrProbe(fMix.data(), (uint32_t)fMix.size(), 5180, -61, &bss));
	assert(bss.security == kWcnSecWpa23 && strcmp(ioQcomWcnSecurityName(bss.security), "WPA2/3") == 0);

	/* Legacy WPA Vendor IE */
	std::vector<uint8_t> wpaIe = { 0xdd, 0x06, 0x00, 0x50, 0xf2, 0x01, 0x01, 0x00 };
	auto fWpa = make80211Frame(0x80, b1, 0x0411, "LegacyWPA", 6, wpaIe);
	assert(ioQcomWcnParseBeaconOrProbe(fWpa.data(), (uint32_t)fWpa.size(), 2437, -65, &bss));
	assert(bss.security == kWcnSecWpa);

	/* Hidden SSID */
	auto fHid = make80211Frame(0x80, b1, 0x0401, "", 1, {});
	assert(ioQcomWcnParseBeaconOrProbe(fHid.data(), (uint32_t)fHid.size(), 2412, -75, &bss));
	assert(bss.ssidLen == 0);

	/* Negative: data frame / truncated frame rejected */
	auto fData = make80211Frame(0x08, b1, 0x0401, "Bad", 1, {});
	assert(!ioQcomWcnParseBeaconOrProbe(fData.data(), (uint32_t)fData.size(), 2412, -50, &bss));
	assert(!ioQcomWcnParseBeaconOrProbe(fOpen.data(), 20, 2412, -50, &bss));

	/* WMI_TLV_INIT exact byte check: {len, tag} order + 176B resource_config */
	WcnWmiHostMemChunk ch = { 7u, 0xa0020000u, 4096u };
	uint8_t buf[512];
	uint32_t outLen = 0;
	assert(ioQcomWcnEncodeWmiInit(&ch, 1u, true, buf, sizeof(buf), &outLen));
	assert(rdLe16(buf + 0) == 28u && rdLe16(buf + 2) == kWcnWmiTagInitCmd);
	assert(rdLe32(buf + 28) == 1u); /* num_host_mem_chunks */
	assert(rdLe16(buf + 32) == 176u && rdLe16(buf + 34) == kWcnWmiTagResourceCfg);
	assert(rdLe32(buf + 36 + 8) == kWcnTargetNumVdevs);  /* num_offload_peers */
	assert(rdLe32(buf + 36 + 12) == kWcnTargetNumVdevs); /* num_offload_reorder_bufs */
	uint32_t arrOff = 32u + 4u + 176u;
	assert(rdLe16(buf + arrOff + 0) == 16u && rdLe16(buf + arrOff + 2) == kWcnWmiTagArrayStruct);
	assert(rdLe16(buf + arrOff + 4) == 12u && rdLe16(buf + arrOff + 6) == kWcnWmiTagHostMemChunk);
	assert(rdLe32(buf + arrOff + 8) == 7u && rdLe32(buf + arrOff + 12) == 0xa0020000u && rdLe32(buf + arrOff + 16) == 4096u);

	/* WMI_TLV_START_SCAN exact byte check: active (0x3e) + passive (0x31) + zeroed mac_addr */
	uint16_t freqs[2] = { 2412, 5180 };
	assert(ioQcomWcnEncodeWmiStartScan(0u, 1u, freqs, 2u, b1, buf, sizeof(buf), &outLen, false));
	assert(rdLe16(buf + 0) == 100u && rdLe16(buf + 2) == kWcnWmiTagStartScanCmd);
	/* scan_ctrl_flags at cmd+56: active = (CHAN_STAT|ADD_BCAST|ADD_CCK|ADD_OFDM) ^ FILTER_PROBE = 0x3e */
	uint32_t scanFlags = rdLe32(buf + 4 + 56);
	assert(scanFlags == ((kWcnWmiScanCtrlChanStat | kWcnWmiScanCtrlAddBcast | kWcnWmiScanCtrlAddCck | kWcnWmiScanCtrlAddOfdm) ^ kWcnWmiScanCtrlFilterProbe));
	assert(rdLe32(buf + 4 + 64) == 2u); /* num_channels */
	assert(rdLe32(buf + 4 + 68) == 1u); /* num_bssids */
	assert(rdLe32(buf + 4 + 72) == 1u); /* num_ssids */
	for (uint32_t m = 0; m < 12; ++m) assert(buf[4 + 84 + m] == 0u); /* mac_addr/mask zeroed */

	/* Passive diagnostic fallback scan: num_ssids=0, flags=CHAN_STAT|PASSIVE|PROMISC|CAP_PHYERR ^ FILTER_PROBE */
	assert(ioQcomWcnEncodeWmiStartScan(0u, 2u, freqs, 2u, b1, buf, sizeof(buf), &outLen, true));
	assert(rdLe32(buf + 4 + 56) == ((kWcnWmiScanCtrlChanStat | kWcnWmiScanCtrlPassive | kWcnWmiScanCtrlPromisc | kWcnWmiScanCtrlCapPhyErr) ^ kWcnWmiScanCtrlFilterProbe));
	assert(rdLe32(buf + 4 + 72) == 0u); /* num_ssids = 0 for passive */

	/* Directed hidden-SSID + connected scan: num_ssids=2 ([directed, wildcard]), dwell=30, rest=100, probes=2 */
	const uint8_t hSsid[] = "_123asd";
	assert(ioQcomWcnEncodeWmiStartScan(0u, 3u, freqs, 2u, b1, buf, sizeof(buf), &outLen, true, hSsid, 7u, true));
	assert(rdLe32(buf + 4 + 20) == 30u);  /* connected dwell_time_active */
	assert(rdLe32(buf + 4 + 28) == 100u); /* connected min_rest_time */
	assert(rdLe32(buf + 4 + 72) == 2u);   /* num_ssids = 2 (directed + wildcard) */
	assert(rdLe32(buf + 4 + 80) == 2u);   /* connected num_probes */
	/* TLV3 offset = (4 + 100) + (4 + 8) = 116; payload at 120: wmi_ssid[0] = {len=7, "_123asd"}, wmi_ssid[1] = {len=0} */
	assert(rdLe16(buf + 116) == 72u && rdLe16(buf + 118) == kWcnWmiTagArrayFixedStruct);
	assert(rdLe32(buf + 120) == 7u && memcmp(buf + 124, "_123asd", 7u) == 0);
	assert(rdLe32(buf + 156) == 0u); /* wildcard second entry */

	/* Negative WMI decode tests */
	WcnWmiSvcReadyInfo sri;
	WcnWmiReadyInfo ri;
	WcnWmiMgmtRxMeta mm;
	uint32_t evT = 0, rsn = 0, frq = 0;
	assert(!ioQcomWcnDecodeWmiSvcReady(buf, 4, &sri));
	assert(!ioQcomWcnDecodeWmiReady(buf, 4, &ri));
	assert(!ioQcomWcnDecodeWmiScanEvent(buf, 4, &evT, &rsn, &frq));
	assert(!ioQcomWcnDecodeWmiMgmtRx(buf, 4, &mm));

	/* HTT H2T 64-bit codec exact byte checks (ath10k/htt.h & fw-api/fw/htt.h) */
	assert(ioQcomWcnEncodeHttVerReq(buf, sizeof(buf), &outLen));
	assert(outLen == 4u && buf[0] == kWcnHttMsgVerReq && buf[1] == 0u && buf[2] == 0u && buf[3] == 0u);

	assert(ioQcomWcnEncodeHttFragDescBankCfg64(0x00000001a0050000ULL, 255u, buf, sizeof(buf), &outLen));
	assert(outLen == 64u && buf[0] == kWcnHttMsgFragDescBankCfg && buf[2] == 1u && buf[3] == 72u);
	assert(rdLe32(buf + 4) == 0xa0050000u && rdLe32(buf + 8) == 0x1u);
	assert(rdLe16(buf + 36) == 0u && rdLe16(buf + 38) == 255u);
	assert(!ioQcomWcnEncodeHttFragDescBankCfg64(0ULL, 255u, buf, sizeof(buf), &outLen));

	assert(ioQcomWcnEncodeHttRxRingCfg64(0xa0060000ULL, 0xa0070000ULL, 128u, 63u, buf, sizeof(buf), &outLen));
	assert(outLen == 48u && buf[0] == kWcnHttMsgRxRingCfg && buf[1] == 1u);
	assert(rdLe32(buf + 4) == 0xa0060000u && rdLe32(buf + 12) == 0xa0070000u);
	assert(rdLe16(buf + 20) == 128u && rdLe16(buf + 22) == 1920u);
	assert(rdLe16(buf + 24) == kWcnHttRxFlagsScan && rdLe16(buf + 26) == 63u);
	assert(kWcnHttRxFlagsScan == 0x0fc2u); /* MGMT_RX=0 (qcacld-3.0 normal STA/scan mode) */
	assert(kWcnHttRxRingEntries == 2048u && kWcnHttRxFillLevel == 2047u); /* ath10k WCN3990 DUAL_MAC */
	assert(kWcnHttRxBufChunkCount * kWcnHttRxBufsPerChunk == kWcnHttRxRingEntries);
	assert(kWcnCe0Entries == 32u && kWcnCe4Entries == 256u);
	assert(rdLe16(buf + 28) == 74u && rdLe16(buf + 30) == 90u && rdLe16(buf + 32) == 27u && rdLe16(buf + 34) == 37u);
	assert(rdLe16(buf + 36) == 4u && rdLe16(buf + 38) == 26u && rdLe16(buf + 40) == 7u && rdLe16(buf + 42) == 12u);
	assert(rdLe16(buf + 44) == 1u && rdLe16(buf + 46) == 2u);

	/* WMI_TLV_REQUEST_STATS + WMI_TLV_UPDATE_STATS PDEV stats codec check (v1 + AR900B/WCN3990 v2 DBS) */
	assert(ioQcomWcnEncodeWmiRequestStats(kWcnWmiStatPdev, 0u, buf, sizeof(buf), &outLen));
	assert(outLen == 24u && rdLe16(buf + 0) == 20u && rdLe16(buf + 2) == kWcnWmiTagRequestStatsCmd);
	assert(rdLe32(buf + 4) == kWcnWmiStatPdev && rdLe32(buf + 8) == 0u);
	assert(!ioQcomWcnEncodeWmiRequestStats(0u, 0u, buf, sizeof(buf), &outLen));
	{
		/* Legacy v1 (180 B, rx @ +120) */
		std::vector<uint8_t> stEv;
		uint8_t shdr[24] = {};
		wrLe32(shdr + 0, kWcnWmiStatPdev);
		wrLe32(shdr + 4, 1u);
		putTlv(stEv, kWcnWmiTagStatsEv, shdr, sizeof(shdr));
		uint8_t pdev[180] = {};
		wrLe32(pdev + 28 + 20, 7u);
		wrLe32(pdev + 28 + 28, 9u);
		wrLe32(pdev + 28 + 32, 8u);
		wrLe32(pdev + 120 +  4, 42u);
		wrLe32(pdev + 120 + 28, 5u);
		wrLe32(pdev + 120 + 36, 12u);
		wrLe32(pdev + 120 + 44, 3u);
		wrLe32(pdev + 120 + 48, 2u);
		wrLe32(pdev + 120 + 52, 1u);
		putTlv(stEv, kWcnWmiTagArrayByte, pdev, sizeof(pdev));
		WcnWmiPdevStats ps;
		assert(ioQcomWcnDecodeWmiPdevStats(stEv.data(), (uint32_t)stEv.size(), &ps));
		assert(ps.numPdev == 1u && ps.dataLen == 180u);
		assert(ps.txLocalEnqued == 7u && ps.txHwQueued == 9u && ps.txHwReaped == 8u);
		assert(ps.rxStatusRcvd == 42u && ps.rxHttMpdus == 5u && ps.rxLocMpdus == 12u);
		assert(ps.rxPhyErrs == 3u && ps.rxPhyErrDrop == 2u && ps.rxMpduErrs == 1u);
		assert(!ioQcomWcnDecodeWmiPdevStats(stEv.data(), 8u, &ps));

		/* AR900B/WCN3990 v2 (240 B * 2 pdevs + 28 B MIB stats, rx @ +168) */
		std::vector<uint8_t> stV2;
		uint8_t shdr2[28] = {};
		wrLe32(shdr2 + 0, kWcnWmiStatPdev | kWcnWmiStatMib);
		wrLe32(shdr2 + 4, 2u);
		wrLe32(shdr2 + 24, 1u); /* num_mib_stats */
		putTlv(stV2, kWcnWmiTagStatsEv, shdr2, sizeof(shdr2));
		uint8_t pdev2[508] = {};
		wrLe32(pdev2 + 0, (uint32_t)-96);
		wrLe32(pdev2 + 20, 11u);         /* phy_err_count */
		wrLe32(pdev2 + 28 + 20, 4u);     /* tx.local_enqued */
		wrLe32(pdev2 + 28 + 100, 15u);   /* tx.seq_posted */
		wrLe32(pdev2 + 28 + 108, 14u);   /* tx.seq_completed */
		wrLe32(pdev2 + 168 + 4, 55u);    /* rx.status_rcvd */
		wrLe32(pdev2 + 168 + 36, 17u);   /* rx.loc_mpdus */
		wrLe32(pdev2 + 168 + 56, 3u);    /* rx.rx_ovfl_errs */
		wrLe32(pdev2 + 240 + 168 + 4, 20u); /* pdev[1] rx.status_rcvd */
		wrLe32(pdev2 + 480 + 12, 99u);   /* mib.rx_mpdu_frag_cnt */
		wrLe32(pdev2 + 480 + 20, 7u);    /* mib.rx_mpdu_fcs_err */
		wrLe32(pdev2 + 480 + 24, 18u);   /* mib.tx_msdu_frm_cnt */
		putTlv(stV2, kWcnWmiTagArrayByte, pdev2, sizeof(pdev2));
		assert(ioQcomWcnDecodeWmiPdevStats(stV2.data(), (uint32_t)stV2.size(), &ps));
		assert(ps.numPdev == 2u && ps.numMib == 1u && ps.dataLen == 508u && ps.chanNf == -96 && ps.phyErrCnt == 11u);
		assert(ps.txLocalEnqued == 4u && ps.txSeqPosted == 15u && ps.txSeqDone == 14u);
		assert(ps.rxStatusRcvd == 75u && ps.rxLocMpdus == 17u && ps.rxOvflErrs == 3u);
		assert(ps.mibRxFrag == 99u && ps.mibRxFcsErr == 7u && ps.mibTxFrm == 18u);
	}

	assert(ioQcomWcnEncodeHttAggrCfg(64u, 3u, buf, sizeof(buf), &outLen));
	assert(outLen == 4u && buf[0] == kWcnHttMsgAggrCfg && buf[1] == 64u && buf[2] == 3u && buf[3] == 0u);
	assert(!ioQcomWcnEncodeHttAggrCfg(0u, 3u, buf, sizeof(buf), &outLen));

	/* W4a WMI-TLV STA codecs & HTT64 data plane codecs */
	{
		const uint8_t bssid[6] = { 0x10, 0x20, 0x30, 0x40, 0x50, 0x01 };
		const uint8_t sta[6]   = { 0x98, 0xb8, 0xba, 0x13, 0x5d, 0x44 };
		assert(ioQcomWcnEncodeWmiVdevStart(0u, 2437u, 100u, 1u, (const uint8_t *)"HomeNet", 7u, buf, sizeof(buf), &outLen));
		assert(outLen == 108u && rdLe16(buf + 0) == 72u && rdLe16(buf + 2) == kWcnWmiTagVdevStartCmd);
		assert(rdLe16(buf + 76) == 24u && rdLe16(buf + 78) == kWcnWmiTagChannel && rdLe32(buf + 80) == 2437u);

		/* W7a: 5 GHz 2x2 VHT80 (ch 149 / 5745 MHz -> seg0=155 / 5775 MHz) & 2.4 GHz HT40+ codecs */
		{
			std::vector<uint8_t> bcn5g(36u, 0u);
			bcn5g[0] = 0x80u;
			memcpy(bcn5g.data() + 16, bssid, 6);
			wrLe16(bcn5g.data() + 32, 100u);
			wrLe16(bcn5g.data() + 34, 0x0431u);
			/* SSID "Fast5G" */
			bcn5g.push_back(0u); bcn5g.push_back(6u);
			bcn5g.insert(bcn5g.end(), {'F','a','s','t','5','G'});
			/* IE 45: HT Cap (26 B: 40MHz + SGI20/40 + 2x2 MCS 0..15) */
			bcn5g.push_back(45u); bcn5g.push_back(26u);
			uint8_t htCap[26] = {};
			wrLe16(htCap + 0, 0x016fu); htCap[3] = 0xffu; htCap[4] = 0xffu;
			bcn5g.insert(bcn5g.end(), htCap, htCap + 26);
			/* IE 61: HT Op (22 B: primary=149, sec=ABOVE(1) | STA_WIDTH_40(4) = 0x05) */
			bcn5g.push_back(61u); bcn5g.push_back(22u);
			uint8_t htOp[22] = {};
			htOp[0] = 149u; htOp[1] = 0x05u;
			bcn5g.insert(bcn5g.end(), htOp, htOp + 22);
			/* IE 191: VHT Cap (12 B: RXLDPC|SGI80|TXSTBC|RXSTBC1|AMPDU_EXP_7, 2x2 MCS 0..9 = 0xfffa) */
			bcn5g.push_back(191u); bcn5g.push_back(12u);
			uint8_t vhtCap[12] = {};
			wrLe32(vhtCap + 0, 0x038001b2u);
			wrLe16(vhtCap + 4, 0xfffau);
			wrLe16(vhtCap + 8, 0xfffau);
			bcn5g.insert(bcn5g.end(), vhtCap, vhtCap + 12);
			/* IE 192: VHT Op (5 B: width=1 (80MHz), seg0=155 -> 5775 MHz) */
			bcn5g.push_back(192u); bcn5g.push_back(5u);
			uint8_t vhtOp[5] = { 1u, 155u, 0u, 0xfcu, 0xffu };
			bcn5g.insert(bcn5g.end(), vhtOp, vhtOp + 5);

			WcnScanBss b5 = {};
			assert(ioQcomWcnParseBeaconOrProbe(bcn5g.data(), (uint32_t)bcn5g.size(), 5745u, -45, &b5));
			assert(b5.hasHt && b5.hasVht && b5.vhtOpWidth == 1u && b5.vhtCenterSeg0 == 155u);
			WcnChanModeSel sel5 = {};
			ioQcomWcnSelectChannelMode(b5, 2u, &sel5);
			assert(sel5.useVht && sel5.bwMhz == 80u && sel5.centerFreq1 == 5775u);
			assert(sel5.phyMode == kWcnWmiMode11AcVht80 && sel5.nss == 2u && sel5.rateMbps == 866u);
			assert((sel5.peerFlags & (kWcnWmiPeerFlagVht | kWcnWmiPeerFlag80Mhz | kWcnWmiPeerFlag40Mhz)) ==
			       (kWcnWmiPeerFlagVht | kWcnWmiPeerFlag80Mhz | kWcnWmiPeerFlag40Mhz));
			assert(sel5.vhtRxMcsMap == 0xfffau && sel5.vhtTxMcsMap == 0xfffau);
			/* Verify VDEV_START encodes band_center_freq1=5775 and MODE_11AC_VHT80=10 */
			assert(ioQcomWcnEncodeWmiVdevStart(0u, 5745u, 100u, 1u, (const uint8_t *)"Fast5G", 6u,
			    buf, sizeof(buf), &outLen, sel5.centerFreq1, sel5.phyMode, sel5.ht40Plus));
			assert(rdLe32(buf + 80) == 5745u && rdLe32(buf + 84) == 5775u);
			assert((rdLe32(buf + 92) & 0x3fu) == kWcnWmiMode11AcVht80);
			assert((rdLe32(buf + 92) & kWcnWmiChanFlagHt40Plus) != 0u);
			/* Verify 5 GHz AssocReq includes IE 191 (VHT Cap, len=12) */
			uint8_t ar[256]; uint32_t arLen = 0u;
			assert(ioQcomWcnBuildAssocReq(bssid, sta, 1u, (const uint8_t *)"Fast5G", 6u, true,
			    nullptr, 0u, ar, sizeof(ar), &arLen, true, 2u));
			bool sawVhtIe = false;
			for (uint32_t p = 28u; p + 2u <= arLen; ) {
				uint8_t id = ar[p], il = ar[p + 1u];
				if (id == 191u && il == 12u) { sawVhtIe = true; break; }
				p += 2u + il;
			}
			assert(sawVhtIe);

			/* 2.4 GHz HT40+ (ch 1 / 2412 MHz -> center 2422 MHz, 2x2 = 300 Mbps) */
			WcnScanBss b2 = {};
			b2.freqMhz = 2412u; b2.hasHt = true; b2.htCapInfo = 0x016eu;
			b2.htSecOffset = 1u; b2.htStaWidth40 = true; b2.htMaxNss = 2u;
			WcnChanModeSel sel2 = {};
			ioQcomWcnSelectChannelMode(b2, 2u, &sel2);
			assert(!sel2.useVht && sel2.useHt && sel2.bwMhz == 40u && sel2.centerFreq1 == 2422u);
			assert(sel2.phyMode == kWcnWmiMode11NgHt40 && sel2.ht40Plus && sel2.rateMbps == 300u);
			/* Verify exact WMI-TLV peer flags match ath10k/wmi-tlv.h */
			assert(kWcnWmiPeerFlagVht == 0x02000000u && kWcnWmiPeerFlag80Mhz == 0x04000000u &&
			       kWcnWmiPeerFlagPmf == 0x08000000u && kWcnWmiMode11NaHt20 == 4u && kWcnWmiMode11NgHt20 == 5u);
		}

		assert(ioQcomWcnEncodeWmiPeerCreate(0u, bssid, 0u, buf, sizeof(buf), &outLen));
		assert(outLen == 20u && rdLe16(buf + 0) == 16u && rdLe16(buf + 2) == kWcnWmiTagPeerCreateCmd);

		WcnWmiPeerAssocParams pa = {};
		memcpy(pa.bssid, bssid, 6);
		pa.vdevId = 0u; pa.assocId = 5u; pa.flags = kWcnWmiPeerFlagAuth | kWcnWmiPeerFlagNeedPtk4Way;
		pa.numLegacyRates = 4u; pa.numHtRates = 8u;
		assert(ioQcomWcnEncodeWmiPeerAssoc(pa, buf, sizeof(buf), &outLen));
		assert(rdLe16(buf + 0) == 76u && rdLe16(buf + 2) == kWcnWmiTagPeerAssocCmd);
		assert(rdLe16(buf + outLen - 20u) == 16u && rdLe16(buf + outLen - 18u) == kWcnWmiTagVhtRateSet);

		uint8_t tk[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
		assert(ioQcomWcnEncodeWmiVdevInstallKey(0u, bssid, 0u, kWcnWmiKeyFlagPairwise, kWcnWmiCipherAesCcm, tk, 16u, buf, sizeof(buf), &outLen));
		assert(outLen == 116u && rdLe16(buf + 0) == 92u && rdLe16(buf + 2) == kWcnWmiTagVdevInstallKeyCmd);
		assert(rdLe32(buf + 4 + 20) == kWcnWmiCipherAesCcm && rdLe32(buf + 4 + 80) == 16u);
		assert(rdLe16(buf + 96) == 16u && rdLe16(buf + 98) == kWcnWmiTagArrayByte && buf[100] == 1 && buf[115] == 16);

		uint8_t auth[64]; uint32_t authLen = 0;
		assert(ioQcomWcnBuildAuthReq(bssid, sta, 7u, auth, sizeof(auth), &authLen));
		assert(authLen == 30u && auth[0] == 0xb0u);
		assert(ioQcomWcnEncodeWmiMgmtTxSend(0u, 3u, 2437u, 0xa0100000ULL, auth, authLen, buf, sizeof(buf), &outLen));
		assert(rdLe16(buf + 0) == 28u && rdLe16(buf + 2) == kWcnWmiTagMgmtTxCmd);
		assert(rdLe32(buf + 4 + 12) == 0xa0100000u && rdLe32(buf + 4 + 20) == 30u && rdLe32(buf + 4 + 24) == 32u);

		uint8_t ethSample[42] = {};
		memcpy(ethSample, bssid, 6); memcpy(ethSample + 6, sta, 6); ethSample[12] = 0x08; ethSample[13] = 0x06;
		assert(ioQcomWcnEncodeHttTxFrm64(0u, kWcnHttTxPktTypeEth, kWcnHttTxExtTidNonQos, true, 9u,
		    0x00000001a0200000ULL, 0xffffu, 0u, ethSample, 42u, buf, sizeof(buf), &outLen));
		assert(outLen == 20u + 44u && buf[0] == kWcnHttMsgTxFrm);
		assert(buf[1] == ((kWcnHttTxPktTypeEth << 5) | kWcnHttTxFlags0NoEncrypt));
		assert(rdLe16(buf + 4) == 42u && rdLe16(buf + 6) == 9u);
		assert(rdLe32(buf + 8) == 0xa0200000u && rdLe32(buf + 12) == 0x1u);

		/* Convert 802.11 QoS + Protected CCMP IV + LLC/SNAP -> Ethernet II */
		uint8_t wifiRx[24 + 2 + 8 + 8 + 4] = {};
		wifiRx[0] = 0x88u; /* QoS Data */
		wifiRx[1] = 0x42u; /* FromDS | Protected */
		memcpy(wifiRx + 4, sta, 6);
		memcpy(wifiRx + 16, bssid, 6);
		uint32_t llc = 24 + 2 + 8;
		wifiRx[llc + 0] = 0xaa; wifiRx[llc + 1] = 0xaa; wifiRx[llc + 2] = 0x03;
		wifiRx[llc + 6] = 0x88; wifiRx[llc + 7] = 0x8e;
		wifiRx[llc + 8] = 0xde; wifiRx[llc + 9] = 0xad;
		uint8_t ethOut[64]; uint32_t ethOutLen = 0;
		assert(ioQcomWcnConvertRxToEthernet(wifiRx, sizeof(wifiRx), kWcnHttRxDecapNwifi, ethOut, sizeof(ethOut), &ethOutLen));
		assert(ethOutLen == 18u && memcmp(ethOut, sta, 6) == 0 && memcmp(ethOut + 6, bssid, 6) == 0);
		assert(ethOut[12] == 0x88u && ethOut[13] == 0x8eu && ethOut[14] == 0xdeu && ethOut[15] == 0xadu);
	}
	assert(!ioQcomWcnEncodeHttAggrCfg(64u, 32u, buf, sizeof(buf), &outLen));
}

/* ---- Simulated IOQcomICNSS Platform Bridge ---- */
class SimIcnss : public IOQcomICNSS {
public:
	std::map<uint32_t, uint32_t> regs;
	bool ceEnabled[kIOQcomIcnssCeIrqCount] = {};
	uint32_t ceEnableCalls[kIOQcomIcnssCeIrqCount] = {};
	uint32_t ceDisableCalls[kIOQcomIcnssCeIrqCount] = {};
	bool ceIrqWasMaskedInIsr = false;
	bool ceIrqsEnabledBeforeRxPost = true;
	bool rxPostSeen = false;
	uint32_t dstWrWrites[kWcnCePipeMax] = {};
	uint32_t srWrWrites[kWcnCePipeMax] = {};
	uint32_t hostIeZeroWrites = 0u;

	bool startForSim(void) {
		OSDictionary *d = new OSDictionary();
		uint64_t reg[2] = { 0x17800000ULL, 0x800000ULL };
		uint32_t abi = 1u, sid = 0x640u, sidm = 1u;
		uint64_t msaB = 0x8bc00000ULL, msaS = 0x180000ULL;
		uint64_t iovaB = 0xa0000000ULL, iovaS = 0x10000000ULL;
		uint32_t irqs[36];
		for (uint32_t i = 0; i < 12; ++i) {
			irqs[i * 3 + 0] = 446u + i;
			irqs[i * 3 + 1] = 0u;
			irqs[i * 3 + 2] = 4u;
		}
		auto setD = [&](const char *k, const void *p, unsigned int n) {
			OSData *od = OSData::withBytes(p, n);
			prov->setProperty(k, od);
			od->release();
		};
		prov = new IOService();
		setD("reg", reg, sizeof(reg));
		setD("sweet,icnss-abi", &abi, 4);
		setD("sweet,icnss-sid", &sid, 4);
		setD("sweet,icnss-sid-mask", &sidm, 4);
		setD("sweet,icnss-msa-base", &msaB, 8);
		setD("sweet,icnss-msa-size", &msaS, 8);
		setD("sweet,icnss-iova-base", &iovaB, 8);
		setD("sweet,icnss-iova-size", &iovaS, 8);
		setD("interrupts", irqs, sizeof(irqs));
		d->release();

		gMockIcnssMode = 1u; /* W0 start only so we control W3a/W3b directly */
		if (!start(prov)) return false;

		/* Enable simulated W3a state: SMMU active + MMIO mapped + 12 CE IRQs registered + MAC */
		uint32_t cb = 0, smr = 0;
		assert(setupSmmuStage1(&cb, &smr) == kIOReturnSuccess);
		assert(mapSnocMmio() == kIOReturnSuccess);
		assert(setupCeInterrupts() == kIOReturnSuccess);
		fWlanModeMission = true;
		return true;
	}

	void stopForSim(void) {
		shutdown();
		releaseResources();
		if (prov) { prov->release(); prov = nullptr; }
	}

	/* Expose protected setup helpers for test harness */
	IOReturn setupSmmuStage1(uint32_t *cbOut, uint32_t *smrOut) override {
		fSmmuActive = true;
		fSmmuCb = 1u;
		fSmmuSmr = 5u;
		if (cbOut) *cbOut = fSmmuCb;
		if (smrOut) *smrOut = fSmmuSmr;
		return kIOReturnSuccess;
	}
	void teardownSmmuStage1(void) override { fSmmuActive = false; }
	IOReturn mapSnocMmio(void) override {
		fMmioMapped = true;
		fMmioVirt = 0x1000;
		return kIOReturnSuccess;
	}
	void unmapSnocMmio(void) override { fMmioMapped = false; fMmioVirt = 0; }
	uint32_t hwReadMmio32(uint32_t off) override {
		auto it = regs.find(off);
		return (it != regs.end()) ? it->second : 0u;
	}
	void hwWriteMmio32(uint32_t off, uint32_t val) override {
		regs[off] = val;
		static const uint32_t kActiveCes[kWcnCeActivePipeCount] = { 0, 1, 2, 3, 4, 8, 9, 10, 11 };
		for (uint32_t idx = 0; idx < kWcnCeActivePipeCount; ++idx) {
			uint32_t i = kActiveCes[idx];
			uint32_t base = kIOQcomWcn3990Ce0Base + i * kIOQcomWcn3990CeStride;
			if (off == base + kWcnCeRegDstWrIdx) {
				if (!rxPostSeen) {
					rxPostSeen = true;
					for (uint32_t c = 0; c < kWcnCeActivePipeCount; ++c) {
						if (!ceEnabled[kActiveCes[c]]) ceIrqsEnabledBeforeRxPost = false;
					}
				}
				dstWrWrites[i]++;
			}
			if (off == base + kWcnCeRegHostIe && val == 0u) {
				hostIeZeroWrites++;
			}
			if (off == base + kWcnCeRegSrWrIdx) {
				srWrWrites[i]++;
			}
		}
	}
	IOReturn hwRegisterCeIrq(uint32_t ceIdx) override {
		(void)ceIdx;
		return kIOReturnSuccess;
	}
	void hwUnregisterCeIrq(uint32_t ceIdx) override {
		if (ceIdx < kIOQcomIcnssCeIrqCount) ceEnabled[ceIdx] = false;
	}
	IOReturn hwSetCeIrqEnabled(uint32_t ceIdx, bool en) override {
		if (ceIdx >= kIOQcomIcnssCeIrqCount) return kIOReturnBadArgument;
		ceEnabled[ceIdx] = en;
		if (en) ceEnableCalls[ceIdx]++;
		else    ceDisableCalls[ceIdx]++;
		return kIOReturnSuccess;
	}
	struct DmaMapEntry { uint64_t iova; void *va; size_t size; };
	std::vector<DmaMapEntry> dmaMap;

	void *resolveIova(uint64_t iova, size_t need = 1u) {
		for (const auto &e : dmaMap) {
			if (iova >= e.iova && iova + need <= e.iova + e.size) {
				return (uint8_t *)e.va + (iova - e.iova);
			}
		}
		return nullptr;
	}

	IOReturn hwAllocMapDma(uint64_t iova, size_t size, IOQcomIcnssDmaBuf *out) override {
		void *mem = nullptr;
		if (posix_memalign(&mem, 4096, size) != 0 || !mem) return kIOReturnNoMemory;
		memset(mem, 0, size);
		out->va = mem;
		out->pa = 0x15c000000ULL + (iova - 0xa0000000ULL);
		out->iova = iova;
		out->size = size;
		out->cookie = mem;
		out->mapped = true;
		dmaMap.push_back({ iova, mem, size });
		return kIOReturnSuccess;
	}
	void hwUnmapFreeDma(IOQcomIcnssDmaBuf *buf) override {
		if (buf && buf->iova != 0ULL) {
			for (size_t i = 0; i < dmaMap.size(); ++i) {
				if (dmaMap[i].iova == buf->iova) { dmaMap.erase(dmaMap.begin() + (ptrdiff_t)i); break; }
			}
		}
		if (buf && buf->cookie) ::free(buf->cookie);
		if (buf) memset(buf, 0, sizeof(*buf));
	}
	bool readFtmWlanMac(uint8_t out[6]) override {
		const uint8_t m[6] = { 0x98, 0xb8, 0xba, 0x13, 0x5d, 0x44 };
		memcpy(out, m, 6);
		return true;
	}
	bool copyWlanMacSim(void) {
		uint8_t m[6] = { 0x98, 0xb8, 0xba, 0x13, 0x5d, 0x44 };
		memcpy(fMac, m, 6);
		fMacValid = true;
		return true;
	}

private:
	IOService *prov = nullptr;
};

/* ---- Simulated WCN3990 Firmware Responder over Real CE64 Rings ---- */
class SimWcn3990 : public IOQcomWcn3990 {
public:
	SimIcnss *sim = nullptr;
	bool dropHtcReady = false;
	uint32_t ce1RxIdx = 0;
	uint32_t ce2RxIdx = 0;
	bool sawHttConn = false;
	bool sawWmiConn = false;
	bool sawSetupComplete = false;
	bool sawInit = false;
	bool sawHttVerReq = false;
	bool sawHttFragCfg = false;
	bool sawHttRxCfg = false;
	bool sawHttAggrCfg = false;
	uint32_t pdevParamCount = 0;
	uint32_t sawTxChainMask = 0;
	uint32_t sawRxChainMask = 0;
	bool sawPdevRd = false;
	bool sawVdevCreate = false;
	uint32_t vdevParamCount = 0;
	uint32_t staPsCount = 0;
	uint32_t staPsModeCount = 0;
	uint32_t lastStaPsMode = 0xffffffffu;
	bool sawScanChanList = false;
	bool sawStartScan = false;
	bool sawReqStats = false;
	bool sawVdevDelete = false;
	bool sawPdevSuspend = false;
	uint32_t initChunkCount = 0;

	/* W4a simulated AP / HTT64 state */
	uint64_t httRxRingIova = 0ULL;
	uint64_t httRxIdxIova = 0ULL;
	uint64_t httFragBankIova = 0ULL;
	uint32_t httRxReadIdx = 0u;
	bool sawPeerCreate = false;
	bool sawVdevStart = false;
	bool sawAuthTx = false;
	bool sawAssocTx = false;
	bool sawPeerAssoc = false;
	bool sawVdevUp = false;
	bool sawPtkInstall = false;
	bool sawGtkInstall = false;
	bool sawPeerAuthorize = false;
	bool sawDeauthTx = false;
	bool sawVdevDown = false;
	bool sawPeerFlush = false;
	bool sawVdevStop = false;
	bool sawPeerDelete = false;
	uint32_t httDataTxCount = 0u;
	uint8_t apBssid[6] = { 0x10, 0x20, 0x30, 0x40, 0x50, 0x01 };
	uint8_t staMac[6]  = { 0x98, 0xb8, 0xba, 0x13, 0x5d, 0x44 };
	uint8_t apAnonce[32] = {};
	uint8_t apPmk[32] = {};
	uint8_t apPtk[48] = {};
	uint8_t apGtk[16] = { 0x91,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0x9b,0x9c,0x9d,0x9e,0x9f,0xa0 };
	/* W7c WPA3-SAE + 802.11w PMF simulated AP state */
	bool simSaeMode = false;
	bool simSaeRequireAntiClog = false;
	bool sawSaeAntiClogRetry = false;
	bool sawVdevStartPmf = false;
	bool sawPeerAssocPmf = false;
	bool sawSaeConfirmTx = false;
	uint32_t saeCommitRxCount = 0u;
	WcnSaeState apSae = {};
	uint8_t apIgtk[16] = { 0x31,0x32,0x33,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x3b,0x3c,0x3d,0x3e,0x3f,0x40 };
	uint16_t apIgtkId = 4u;
	uint8_t apAcTok[16] = { 0xa1,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,0xa8,0xa9,0xaa,0xab,0xac,0xad,0xae,0xaf,0xb0 };

	void injectMgmtFrame(uint32_t freq, const uint8_t *rf, uint32_t rlen)
	{
		std::vector<uint8_t> mt;
		uint8_t mh[24] = {};
		wrLe32(mh + 0, freq);
		wrLe32(mh + 4, 50u);
		wrLe32(mh + 16, rlen);
		putTlv(mt, kWcnWmiTagMgmtRxHdr, mh, sizeof(mh));
		putTlv(mt, kWcnWmiTagArrayByte, rf, (uint16_t)rlen);
		injectWmiEvent(kWcnWmiEvMgmtRx, mt, false);
	}

	void injectHttRxEthernet(const uint8_t *ethFrame, uint32_t ethLen, bool setMsduDone = true)
	{
		uint64_t *ring = (uint64_t *)sim->resolveIova(httRxRingIova, kWcnHttRxRingEntries * 8u);
		assert(ring != nullptr);
		uint32_t idx = httRxReadIdx & (kWcnHttRxRingEntries - 1u);
		uint64_t paddr = ring[idx];
		httRxReadIdx = (idx + 1u) & (kWcnHttRxRingEntries - 1u);
		uint8_t *slot = (uint8_t *)sim->resolveIova(paddr, kWcnCeBufSize);
		assert(slot != nullptr);
		memset(slot, 0, kWcnHttRxDescSize);
		wrLe32(slot + kWcnHttRxAttnOff, setMsduDone ? kWcnHttRxAttnMsduDone : 0u);
		wrLe32(slot + kWcnHttRxMsduStartInfo1Off, (kWcnHttRxDecapEth2 << 8));
		memcpy(slot + kWcnHttRxDescSize, ethFrame, ethLen);

		uint8_t ind[8 + 12] = {};
		ind[0] = (uint8_t)kWcnHttT2hRxInOrdPaddr;
		wrLe16(ind + 2, 7u); /* peer_id */
		wrLe16(ind + 6, 1u); /* msdu_count = 1 */
		wrLe32(ind + 8, (uint32_t)(paddr & 0xffffffffULL));
		wrLe32(ind + 12, (uint32_t)(paddr >> 32));
		wrLe16(ind + 16, (uint16_t)ethLen);
		injectCe1Rx(2u, ind, sizeof(ind));
	}

	void injectCeRx(uint32_t ceId, uint32_t &rxIdx, uint8_t eid,
	    const uint8_t *body, uint32_t bodyLen,
	    const uint8_t *trailer = nullptr, uint32_t trailerLen = 0)
	{
		IOQcomIcnssDmaBuf ringDma, bufDma;
		uint32_t nentries = 0, swIdx = 0, wrIdx = 0;
		assert(getPipeDmaInfo(ceId, &ringDma, &bufDma, &nentries, &swIdx, &wrIdx));

		uint32_t totalPay = bodyLen + trailerLen;
		uint32_t totalLen = kWcnHtcHdrSize + totalPay;
		assert(totalLen <= kWcnCeBufSize);

		uint32_t slot = rxIdx & (nentries - 1u);
		uint8_t *dst = (uint8_t *)bufDma.va + (size_t)slot * kWcnCeBufSize;
		memset(dst, 0, kWcnHtcHdrSize);
		dst[0] = eid;
		dst[1] = (trailerLen > 0) ? kWcnHtcFlagTrailerPresent : 0u;
		wrLe16(dst + 2, (uint16_t)totalPay);
		dst[4] = (uint8_t)trailerLen;
		if (bodyLen > 0 && body) memcpy(dst + kWcnHtcHdrSize, body, bodyLen);
		if (trailerLen > 0 && trailer) memcpy(dst + kWcnHtcHdrSize + bodyLen, trailer, trailerLen);

		Wcn3990CeDesc64 *ring = (Wcn3990CeDesc64 *)ringDma.va;
		ring[slot].nbytes = (uint16_t)totalLen;
		rxIdx = (rxIdx + 1u) & (nentries - 1u);

		/* If CE IRQ is currently masked (nested TX->RX response inside an active drainCePipes),
		 * the descriptor is already in the ring and the outer serviceCePipe loop will drain it
		 * (matching real GICv3 level-high masked-in-ISR behavior!). */
		if (!sim->ceEnabled[ceId]) {
			return;
		}
		/* Fire real GICv3 level-high CE IRQ path & verify mask-in-ISR before drain! */
		gMockDeferThreadCalls = 1;
		sim->handleCeInterrupt(ceId);
		assert(!sim->ceEnabled[ceId]); /* MUST be masked immediately inside ISR! */
		sim->ceIrqWasMaskedInIsr = true;
		gMockDeferThreadCalls = 0;
		drainCePipes();
		assert(sim->ceEnabled[ceId]);  /* MUST be unmasked after HOST_IS clear! */
	}

	void injectCe1Rx(uint8_t eid, const uint8_t *body, uint32_t bodyLen)
	{
		injectCeRx(1u, ce1RxIdx, eid, body, bodyLen, nullptr, 0u);
	}

	void injectCe2Rx(uint8_t eid, const uint8_t *body, uint32_t bodyLen,
	    const uint8_t *trailer = nullptr, uint32_t trailerLen = 0)
	{
		injectCeRx(2u, ce2RxIdx, eid, body, bodyLen, trailer, trailerLen);
	}

	void injectWmiEvent(uint32_t evId, const std::vector<uint8_t> &tlv, bool returnCredit)
	{
		std::vector<uint8_t> body(4 + tlv.size());
		wrLe32(body.data(), evId);
		if (!tlv.empty()) memcpy(body.data() + 4, tlv.data(), tlv.size());
		uint8_t tr[8] = { 1u, 4u, 0u, 0u, 1u, 1u, 0u, 0u }; /* RECORD_CREDITS: eid=1, +1 credit */
		injectCe2Rx(1u, body.data(), (uint32_t)body.size(),
		    returnCredit ? tr : nullptr, returnCredit ? 8u : 0u);
	}

	void injectCreditOnly(uint8_t eid, uint8_t credits)
	{
		uint8_t tr[8] = { 1u, 4u, 0u, 0u, eid, credits, 0u, 0u };
		injectCe2Rx(eid, nullptr, 0u, tr, 8u);
	}

	void onAfterRxPosted(void) override
	{
		if (dropHtcReady) return;
		/* Send HTC_MSG_READY with 2 credits (tests real WCN3990 2-credit flow control!) */
		uint8_t ready[8] = {};
		wrLe16(ready + 0, kWcnHtcMsgReady);
		wrLe16(ready + 2, 2u);    /* 2 credits */
		wrLe16(ready + 4, 2048u); /* credit_size */
		ready[6] = 5u;            /* max_endpoints */
		injectCe2Rx(0u, ready, sizeof(ready));
	}

	void onAfterSendCe(uint32_t ceIdx, const uint8_t *pkt, uint32_t len, uint8_t transferId) override
	{
		/* Verify CE64 descriptor metadata shift (transferId << 4) in ring! */
		IOQcomIcnssDmaBuf ringDma, bufDma;
		uint32_t nentries = 0, swIdx = 0, wrIdx = 0;
		assert(getPipeDmaInfo(ceIdx, &ringDma, &bufDma, &nentries, &swIdx, &wrIdx));
		uint32_t lastSlot = (wrIdx + nentries - 1u) & (nentries - 1u);
		Wcn3990CeDesc64 *ring = (Wcn3990CeDesc64 *)ringDma.va;
		assert(ring[lastSlot].nbytes == len);
		assert(ring[lastSlot].flags == (uint16_t)(((uint32_t)transferId << 4) & 0xfff0u));

		/* Advance simulated CE hardware read index */
		uint32_t base = kIOQcomWcn3990Ce0Base + ceIdx * kIOQcomWcn3990CeStride;
		sim->regs[base + kWcnCeRegCurSrri] = wrIdx;

		assert(len >= kWcnHtcHdrSize);
		uint8_t eid = pkt[0];
		uint16_t payLen = rdLe16(pkt + 2);
		const uint8_t *pay = pkt + kWcnHtcHdrSize;

		if (ceIdx == 0u && eid == 0u && payLen >= 2u) {
			uint16_t msgId = rdLe16(pay);
			if (msgId == kWcnHtcMsgConnectSvc && payLen >= 8u) {
				uint16_t svcId = rdLe16(pay + 2);
				uint16_t flags = rdLe16(pay + 4);
				uint8_t resp[8] = {};
				wrLe16(resp + 0, kWcnHtcMsgConnectSvcResp);
				wrLe16(resp + 2, svcId);
				resp[4] = 0u; /* SUCCESS */
				if (svcId == kWcnHtcSvcHttData) {
					assert(flags == 0x0008u); /* DISABLE_CREDIT_FLOW_CTRL */
					sawHttConn = true;
					resp[5] = 2u;
				} else if (svcId == kWcnHtcSvcWmiControl) {
					assert(flags == (2u << 8)); /* RECV_ALLOC = fHtcCredits */
					sawWmiConn = true;
					resp[5] = 1u;
				} else {
					resp[4] = 1u;
				}
				wrLe16(resp + 6, 2048u);
				injectCe2Rx(0u, resp, sizeof(resp));
			} else if (msgId == kWcnHtcMsgSetupCompleteEx) {
				sawSetupComplete = true;
				/* Inject WMI_TLV_SERVICE_READY_EVENT with 2 host_mem_reqs & RX_FULL_REORDER */
				std::vector<uint8_t> tlv;
				uint8_t fixed[80] = {};
				wrLe32(fixed + 0, 0x41000039u); /* fwBuildVers */
				wrLe32(fixed + 4, 0x01000000u); /* abiVer0 */
				wrLe32(fixed + 8, 53u);         /* abiVer1 */
				wrLe32(fixed + 28, 0x00000003u);/* phyCapab */
				wrLe32(fixed + 36, 2u);         /* num_rf_chains */
				wrLe32(fixed + 72, 2u);         /* num_mem_reqs */
				putTlv(tlv, kWcnWmiTagSvcReadyEv, fixed, sizeof(fixed));
				uint8_t halReg[40] = {};
				wrLe32(halReg + 0, 0x819au); /* COUNTRY_ERD_FLAG | 410 (KR, real LG G8X EEPROM) */
				putTlv(tlv, kWcnWmiTagHalRegCaps, halReg, sizeof(halReg));
				/* Real WCN3990 wmi_service_bitmap is 32 * u32 (128 B, 4 bits/word):
				 * WMI_TLV_SERVICE_RX_FULL_REORDER = id 65 -> word 16 (byte 64), bit 1 (0x02). */
				uint8_t svcMap[128] = {};
				svcMap[0]  = 0x0du;
				svcMap[4]  = 0x07u;
				svcMap[64] = 0x02u; /* id 65 -> RX_FULL_REORDER */
				svcMap[76] = 0x01u; /* id 76 -> MGMT_TX_WMI (word 19, bit 0) */
				putTlv(tlv, kWcnWmiTagArrayU32, svcMap, sizeof(svcMap));
				std::vector<uint8_t> reqs;
				uint8_t r0[16] = {}, r1[16] = {};
				wrLe32(r0 + 0, 1u); wrLe32(r0 + 4, 1024u); wrLe32(r0 + 8, 0u); wrLe32(r0 + 12, 4u);
				wrLe32(r1 + 0, 2u); wrLe32(r1 + 4, 512u);  wrLe32(r1 + 8, 4u); wrLe32(r1 + 12, 1u); /* NUM_PEERS */
				putTlv(reqs, kWcnWmiTagHostMemReq, r0, 16);
				putTlv(reqs, kWcnWmiTagHostMemReq, r1, 16);
				putTlv(tlv, kWcnWmiTagArrayStruct, reqs.data(), (uint16_t)reqs.size());
				/* Real WCN3990 appends wlan_dbs_hw_mode_list as a 2nd ARRAY_UINT32! */
				uint8_t dbsList[16] = {};
				putTlv(tlv, kWcnWmiTagArrayU32, dbsList, sizeof(dbsList));
				injectWmiEvent(kWcnWmiEvServiceReady, tlv, false);
			}
		} else if (ceIdx == 3u && eid == 1u && payLen >= 4u) {
			/* Real WCN3990 FW only sends standalone credit reports when HTC TX
			 * sets ATH10K_HTC_FLAG_NEED_CREDIT_UPDATE (0x01) on WMI endpoint! */
			bool wantCreditUpdate = ((pkt[1] & kWcnHtcFlagNeedCreditUpdate) != 0u);
			uint32_t cmdId = rdLe32(pay);
			const uint8_t *tlv = pay + 4;
			uint32_t tlvLen = payLen - 4;
			if (cmdId == kWcnWmiCmdInit) {
				sawInit = true;
				assert(tlvLen >= 216u);
				assert(rdLe16(tlv + 0) == 28u && rdLe16(tlv + 2) == kWcnWmiTagInitCmd);
				initChunkCount = rdLe32(tlv + 28);
				assert(initChunkCount == 2u);
				assert(rdLe16(tlv + 32) == 176u && rdLe16(tlv + 34) == kWcnWmiTagResourceCfg);
				/* Verify RX_FULL_REORDER survived trailing wlan_dbs_hw_mode_list ARRAY_UINT32! */
				assert(rdLe32(tlv + 36 + 8) == kWcnTargetNumVdevs);
				assert(rdLe32(tlv + 36 + 12) == kWcnTargetNumVdevs);
				/* Verify allocated host chunks have 32-bit IOVA in [0xa0000000, 0xb0000000) */
				uint32_t aOff = 32u + 4u + 176u + 4u;
				for (uint32_t c = 0; c < initChunkCount; ++c) {
					uint32_t ptr = rdLe32(tlv + aOff + c * 16u + 8u);
					assert(ptr >= 0xa0000000u && ptr < 0xb0000000u);
				}
				/* Inject WMI_TLV_READY_EVENT + return 1 HTC credit via trailer */
				std::vector<uint8_t> rtlv;
				uint8_t rfixed[36] = {};
				const uint8_t mac[6] = { 0x98, 0xb8, 0xba, 0x13, 0x5d, 0x44 };
				memcpy(rfixed + 24, mac, 6);
				wrLe32(rfixed + 32, 0u); /* status = 0 */
				putTlv(rtlv, kWcnWmiTagReadyEv, rfixed, sizeof(rfixed));
				injectWmiEvent(kWcnWmiEvReady, rtlv, true);
			} else if (cmdId == kWcnWmiCmdPdevSetParam) {
				assert(tlvLen == 16u && rdLe16(tlv + 0) == 12u && rdLe16(tlv + 2) == kWcnWmiTagPdevSetParamCmd);
				uint32_t pid = rdLe32(tlv + 8);
				uint32_t pval = rdLe32(tlv + 12);
				pdevParamCount++;
				if (pid == kWcnWmiPdevParamTxChainMask) sawTxChainMask = pval;
				if (pid == kWcnWmiPdevParamRxChainMask) sawRxChainMask = pval;
				if (wantCreditUpdate) injectCreditOnly(1u, 1u);
			} else if (cmdId == kWcnWmiCmdPdevSetRegdomain) {
				assert(tlvLen == 28u && rdLe16(tlv + 0) == 24u && rdLe16(tlv + 2) == kWcnWmiTagPdevSetRdCmd);
				assert(rdLe32(tlv + 8) == 0x60u);
				assert(rdLe32(tlv + 20) == 0xffu && rdLe32(tlv + 24) == 0xffu); /* NO_CTL for WOR0_WORLD */
				assert(sawScanChanList); /* ath10k_regd_update sends SCAN_CHAN_LIST BEFORE SET_REGDOMAIN! */
				sawPdevRd = true;
				/* Emit WMI_REG_CHAN_LIST_CC_EVENTID (0x3a001) to exercise X-ray reg-cc decoder */
				{
					std::vector<uint8_t> rcc;
					uint8_t rb[56] = {};
					wrLe32(rb + 0, 0u);          /* status_code = 0 */
					wrLe32(rb + 8, 0x0000524bu); /* "KR" */
					wrLe32(rb + 48, 2u);         /* num_2g_reg_rules */
					wrLe32(rb + 52, 4u);         /* num_5g_reg_rules */
					putTlv(rcc, 611u, rb, sizeof(rb));
					injectWmiEvent(kWcnWmiEvRegChanListCc, rcc, false);
				}
				if (wantCreditUpdate) injectCreditOnly(1u, 1u);
			} else if (cmdId == kWcnWmiCmdVdevCreate) {
				sawVdevCreate = true;
				assert(tlvLen == 24u && rdLe16(tlv + 0) == 20u && rdLe16(tlv + 2) == kWcnWmiTagVdevCreateCmd);
				assert(tlv[16] == 0x98 && tlv[21] == 0x44);
				/* Return credit via bodyLen=0 credit-only HTC packet! */
				injectCreditOnly(1u, 1u);
			} else if (cmdId == kWcnWmiCmdVdevSetParam) {
				assert(tlvLen == 16u && rdLe16(tlv + 0) == 12u && rdLe16(tlv + 2) == kWcnWmiTagVdevSetParamCmd);
				vdevParamCount++;
				if (wantCreditUpdate) injectCreditOnly(1u, 1u);
			} else if (cmdId == kWcnWmiCmdStaPsMode) {
				assert(tlvLen == 12u && rdLe16(tlv + 0) == 8u && rdLe16(tlv + 2) == kWcnWmiTagStaPsModeCmd);
				assert(rdLe32(tlv + 4) == 0u);
				lastStaPsMode = rdLe32(tlv + 8);
				assert(lastStaPsMode <= 1u);
				staPsModeCount++;
				if (wantCreditUpdate) injectCreditOnly(1u, 1u);
			} else if (cmdId == kWcnWmiCmdStaPsParam) {
				assert(tlvLen == 16u && rdLe16(tlv + 0) == 12u && rdLe16(tlv + 2) == kWcnWmiTagStaPsParamCmd);
				staPsCount++;
				if (wantCreditUpdate) injectCreditOnly(1u, 1u);
			} else if (cmdId == kWcnWmiCmdScanChanList) {
				sawScanChanList = true;
				assert(rdLe16(tlv + 0) == 4u && rdLe16(tlv + 2) == kWcnWmiTagScanChanListCmd);
				assert(rdLe32(tlv + 4) == kWcnScanChanCount);
				injectCreditOnly(1u, 1u);
			} else if (cmdId == kWcnWmiCmdStartScan) {
				sawStartScan = true;
				assert(rdLe16(tlv + 0) == 100u && rdLe16(tlv + 2) == kWcnWmiTagStartScanCmd);
				assert((rdLe32(tlv + 4 + 56) & kWcnWmiScanCtrlFilterProbe) != 0u);

				/* 1. SCAN_EVENT_STARTED */
				auto sendScanEv = [&](uint32_t evType, uint32_t reason, uint32_t freq) {
					std::vector<uint8_t> st;
					uint8_t sb[24] = {};
					wrLe32(sb + 0, evType);
					wrLe32(sb + 4, reason);
					wrLe32(sb + 8, freq);
					putTlv(st, kWcnWmiTagScanEv, sb, sizeof(sb));
					injectWmiEvent(kWcnWmiEvScan, st, false);
				};
				auto sendMgmt = [&](uint32_t freq, uint32_t snr, const std::vector<uint8_t> &frame) {
					std::vector<uint8_t> mt;
					uint8_t mh[24] = {};
					wrLe32(mh + 0, freq);
					wrLe32(mh + 4, snr);
					wrLe32(mh + 16, (uint32_t)frame.size());
					putTlv(mt, kWcnWmiTagMgmtRxHdr, mh, sizeof(mh));
					putTlv(mt, kWcnWmiTagArrayByte, frame.data(), (uint16_t)frame.size());
					injectWmiEvent(kWcnWmiEvMgmtRx, mt, false);
				};

				sendScanEv(kWcnWmiScanEvStarted, 0u, 2412u);
				/* Emit a realistic WMI_CHAN_INFO_EVENT to verify RF telemetry decode! */
				{
					std::vector<uint8_t> ci;
					uint8_t cb[48] = {};
					wrLe32(cb +  0, 0u);          /* err_code */
					wrLe32(cb +  4, 2437u);       /* freq */
					wrLe32(cb + 12, (uint32_t)-95); /* noise_floor */
					wrLe32(cb + 16, 12000u);      /* rx_clear_count */
					wrLe32(cb + 20, 100000u);     /* cycle_count */
					wrLe32(cb + 32, 14u);         /* rx_frame_count */
					wrLe32(cb + 44, 3u);          /* tx_frame_cnt */
					putTlv(ci, kWcnWmiTagChanInfoEv, cb, sizeof(cb));
					injectWmiEvent(kWcnWmiEvChanInfo, ci, false);
				}
				const uint8_t ap1[6] = { 0x10, 0x20, 0x30, 0x40, 0x50, 0x01 };
				const uint8_t ap2[6] = { 0x10, 0x20, 0x30, 0x40, 0x50, 0x02 };
				const uint8_t ap3[6] = { 0x10, 0x20, 0x30, 0x40, 0x50, 0x03 };
				/* Test both real WCN3990 channel numbers (6, 149, 1) and MHz values in MGMT_RX! */
				sendMgmt(6,    35, make80211Frame(0x80, ap1, 0x0411, "HomeNet", 6, makeRsnIe({ 2 })));       /* -60 dBm */
				sendMgmt(149,  45, make80211Frame(0x80, ap2, 0x0411, "Lab5G", 0, makeRsnIe({ 8 })));         /* -50 dBm */
				sendMgmt(1,    30, make80211Frame(0x50, ap3, 0x0401, "CafeGuest", 1, {}));                   /* -65 dBm */
				sendMgmt(2437, 53, make80211Frame(0x50, ap1, 0x0411, "HomeNet", 6, makeRsnIe({ 2 })));       /* -42 dBm dedup */
				sendScanEv(kWcnWmiScanEvCompleted, 0u, 5825u);
				injectCreditOnly(1u, 1u);
			} else if (cmdId == kWcnWmiCmdRequestStats) {
				assert(tlvLen == 24u && rdLe16(tlv + 0) == 20u && rdLe16(tlv + 2) == kWcnWmiTagRequestStatsCmd);
				assert(rdLe32(tlv + 4) == (kWcnWmiStatPdev | kWcnWmiStatMib));
				sawReqStats = true;
				std::vector<uint8_t> stEv;
				uint8_t shdr[28] = {};
				wrLe32(shdr + 0, kWcnWmiStatPdev | kWcnWmiStatMib);
				wrLe32(shdr + 4, 1u);
				wrLe32(shdr + 24, 1u);
				putTlv(stEv, kWcnWmiTagStatsEv, shdr, sizeof(shdr));
				uint8_t pdev[268] = {};
				wrLe32(pdev + 28 + 28, 3u);
				wrLe32(pdev + 168 + 4, 11u);
				wrLe32(pdev + 168 + 36, 4u);
				wrLe32(pdev + 240 + 12, 5u);
				wrLe32(pdev + 240 + 24, 9u);
				putTlv(stEv, kWcnWmiTagArrayByte, pdev, sizeof(pdev));
				injectWmiEvent(kWcnWmiEvUpdateStats, stEv, true);
			} else if (cmdId == kWcnWmiCmdPeerCreate) {
				sawPeerCreate = true;
				assert(tlvLen == 20u && rdLe16(tlv + 0) == 16u && rdLe16(tlv + 2) == kWcnWmiTagPeerCreateCmd);
				uint8_t pm[12] = {};
				pm[0] = (uint8_t)kWcnHttT2hPeerMap;
				pm[1] = 0u; /* vdev_id */
				wrLe16(pm + 2, 7u); /* peer_id */
				memcpy(pm + 4, tlv + 8, 6);
				injectCe1Rx(2u, pm, sizeof(pm));
				if (wantCreditUpdate) injectCreditOnly(1u, 1u);
			} else if (cmdId == kWcnWmiCmdVdevStartRequest) {
				sawVdevStart = true;
				assert(tlvLen == 108u && rdLe16(tlv + 0) == 72u && rdLe16(tlv + 2) == kWcnWmiTagVdevStartCmd);
				if ((rdLe32(tlv + 4 + 16) & (1u << 1)) != 0u) sawVdevStartPmf = true;
				std::vector<uint8_t> sr;
				uint8_t sb[16] = {};
				putTlv(sr, kWcnWmiTagVdevStartRespEv, sb, sizeof(sb));
				injectWmiEvent(kWcnWmiEvVdevStartResp, sr, wantCreditUpdate);
			} else if (cmdId == kWcnWmiCmdMgmtTxSend) {
				assert(rdLe16(tlv + 0) == 28u && rdLe16(tlv + 2) == kWcnWmiTagMgmtTxCmd);
				uint64_t paddr = (uint64_t)rdLe32(tlv + 16) | ((uint64_t)rdLe32(tlv + 20) << 32);
				uint32_t flen  = rdLe32(tlv + 24);
				const uint8_t *frm = (const uint8_t *)sim->resolveIova(paddr, flen);
				assert(frm != nullptr && flen >= 24u);
				uint8_t sub = (uint8_t)((frm[0] >> 4) & 0xfu);
				auto sendMgmtEv = [&](const uint8_t *rf, uint32_t rlen) {
					injectMgmtFrame(simSaeMode ? 5745u : 2437u, rf, rlen);
				};
				if (sub == 11u) { /* Auth Req -> Open or WPA3-SAE Dragonfly */
					sawAuthTx = true;
					uint16_t aAlg = (flen >= 30u) ? rdLe16(frm + 24) : 0u;
					uint16_t aSeq = (flen >= 30u) ? rdLe16(frm + 26) : 0u;
					if (simSaeMode && aAlg == kWpaAuthAlgSae && aSeq == kWpaSaeSeqCommit) {
						saeCommitRxCount++;
						assert(flen >= 32u && rdLe16(frm + 30) == kWpaSaeGroupP256);
						if (simSaeRequireAntiClog && saeCommitRxCount == 1u) {
							/* First Commit -> AP demands Anti-Clogging Token (status 76) */
							uint8_t ac[32 + 16] = {};
							ac[0] = 0xb0u;
							memcpy(ac + 4, staMac, 6); memcpy(ac + 10, apBssid, 6); memcpy(ac + 16, apBssid, 6);
							wrLe16(ac + 24, kWpaAuthAlgSae); wrLe16(ac + 26, kWpaSaeSeqCommit);
							wrLe16(ac + 28, kWpaStatusAntiCloggingReq); wrLe16(ac + 30, kWpaSaeGroupP256);
							memcpy(ac + 32, apAcTok, sizeof(apAcTok));
							sendMgmtEv(ac, sizeof(ac));
						} else {
							uint32_t off = 32u;
							if (simSaeRequireAntiClog) {
								assert(flen == 32u + sizeof(apAcTok) + 96u);
								assert(memcmp(frm + 32u, apAcTok, sizeof(apAcTok)) == 0);
								sawSaeAntiClogRetry = true;
								off += (uint32_t)sizeof(apAcTok);
							} else {
								assert(flen == 32u + 96u);
							}
							assert(ioQcomSaeProcessPeerCommit(&apSae, frm + off, frm + off + 32u, frm + off + 64u));
							memcpy(apPmk, apSae.pmk, 32u);
							/* Send AP Commit + AP Confirm BACK-TO-BACK (like hostapd!) */
							uint8_t apCommit[192], apConfirm[96];
							uint32_t cLen = 0u, cfLen = 0u;
							assert(ioQcomSaeBuildCommitFrame(staMac, apBssid, 1u, &apSae, nullptr, 0u, apCommit, sizeof(apCommit), &cLen));
							memcpy(apCommit + 16, apBssid, 6);
							assert(ioQcomSaeBuildConfirmFrame(staMac, apBssid, 2u, &apSae, apConfirm, sizeof(apConfirm), &cfLen));
							memcpy(apConfirm + 16, apBssid, 6);
							sendMgmtEv(apCommit, cLen);
							sendMgmtEv(apConfirm, cfLen);
						}
					} else if (simSaeMode && aAlg == kWpaAuthAlgSae && aSeq == kWpaSaeSeqConfirm) {
						assert(flen == 64u);
						uint16_t staSc = rdLe16(frm + 30);
						assert(ioQcomSaeVerifyPeerConfirm(&apSae, staSc, frm + 32));
						sawSaeConfirmTx = true;
					} else {
						uint8_t resp[30] = {};
						resp[0] = 0xb0u;
						memcpy(resp + 4, staMac, 6); memcpy(resp + 10, apBssid, 6); memcpy(resp + 16, apBssid, 6);
						wrLe16(resp + 26, 2u); wrLe16(resp + 28, 0u);
						sendMgmtEv(resp, sizeof(resp));
					}
				} else if (sub == 0u) { /* Assoc Req -> send Assoc Resp status 0 AID 5 */
					sawAssocTx = true;
					uint8_t resp[30] = {};
					resp[0] = 0x10u;
					memcpy(resp + 4, staMac, 6); memcpy(resp + 10, apBssid, 6); memcpy(resp + 16, apBssid, 6);
					wrLe16(resp + 26, 0u); wrLe16(resp + 28, 0xc005u);
					sendMgmtEv(resp, sizeof(resp));
				} else if (sub == 12u) {
					sawDeauthTx = true;
					std::vector<uint8_t> mc;
					uint8_t mb[12] = {};
					wrLe32(mb + 0, rdLe32(tlv + 8)); /* desc_id */
					putTlv(mc, kWcnWmiTagMgmtTxComplEv, mb, sizeof(mb));
					injectWmiEvent(kWcnWmiEvMgmtTxCompl, mc, false);
				}
				if (wantCreditUpdate) injectCreditOnly(1u, 1u);
			} else if (cmdId == kWcnWmiCmdPeerAssoc) {
				sawPeerAssoc = true;
				assert(rdLe16(tlv + 0) == 76u && rdLe16(tlv + 2) == kWcnWmiTagPeerAssocCmd);
				assert((rdLe32(tlv + 4 + 20) & kWcnWmiPeerFlagNeedPtk4Way) != 0u);
				if ((rdLe32(tlv + 4 + 20) & kWcnWmiPeerFlagPmf) != 0u) sawPeerAssocPmf = true;
				if (wantCreditUpdate) injectCreditOnly(1u, 1u);
			} else if (cmdId == kWcnWmiCmdVdevUp) {
				sawVdevUp = true;
				assert(tlvLen == 20u && rdLe16(tlv + 0) == 16u && rdLe16(tlv + 2) == kWcnWmiTagVdevUpCmd);
				if (wantCreditUpdate) injectCreditOnly(1u, 1u);
				/* AP immediately sends EAPOL-Key M1 over HTT RX_IN_ORD_PADDR_IND! */
				uint8_t m1[14 + kWpaEapolKeyFixedLen] = {};
				memcpy(m1 + 0, staMac, 6); memcpy(m1 + 6, apBssid, 6);
				m1[12] = 0x88; m1[13] = 0x8e;
				m1[14 + 0] = 0x02; m1[14 + 1] = 0x03; m1[14 + 2] = 0x00; m1[14 + 3] = 95;
				m1[14 + 4] = 0x02;
				/* KeyInfo = ver(0 for SAE, 2 for WPA2) | Pairwise | Ack */
				uint16_t m1Ki = (uint16_t)((simSaeMode ? kWpaKeyInfoVerSae : kWpaKeyInfoVerHmacSha1) |
				    kWpaKeyInfoPairwise | kWpaKeyInfoAck);
				m1[14 + 5] = (uint8_t)(m1Ki >> 8); m1[14 + 6] = (uint8_t)(m1Ki & 0xffu);
				m1[14 + 7] = 0x00; m1[14 + 8] = 16;
				m1[14 + 16] = 1; /* replay_counter = 1 */
				for (uint32_t i = 0; i < 32; ++i) apAnonce[i] = (uint8_t)(0x10u + i);
				memcpy(m1 + 14 + 17, apAnonce, 32);
				injectHttRxEthernet(m1, sizeof(m1));
			} else if (cmdId == kWcnWmiCmdVdevInstallKey) {
				assert(rdLe16(tlv + 0) == 92u && rdLe16(tlv + 2) == kWcnWmiTagVdevInstallKeyCmd);
				uint32_t kIdx   = rdLe32(tlv + 4 + 12);
				uint32_t kFlags = rdLe32(tlv + 4 + 16);
				uint32_t kLen   = rdLe32(tlv + 4 + 80);
				assert(kLen == 16u && rdLe32(tlv + 4 + 20) == kWcnWmiCipherAesCcm);
				if (kFlags == kWcnWmiKeyFlagPairwise) {
					assert(kIdx == 0u && memcmp(tlv + 100, apPtk + 32, 16) == 0);
					sawPtkInstall = true;
				} else if (kFlags == kWcnWmiKeyFlagGroup) {
					assert(kIdx == 1u && memcmp(tlv + 8, apBssid, 6) == 0 && memcmp(tlv + 100, apGtk, 16) == 0);
					sawGtkInstall = true;
				}
				uint8_t sec[8] = { (uint8_t)kWcnHttT2hSecInd, (uint8_t)(6u | (kFlags == 0u ? 0x80u : 0u)), 7u, 0u, 0,0,0,0 };
				injectCe1Rx(2u, sec, sizeof(sec));
				if (wantCreditUpdate) injectCreditOnly(1u, 1u);
			} else if (cmdId == kWcnWmiCmdPeerSetParam) {
				assert(tlvLen == 24u && rdLe16(tlv + 0) == 20u && rdLe16(tlv + 2) == kWcnWmiTagPeerSetParamCmd);
				if (rdLe32(tlv + 4 + 12) == kWcnWmiPeerParamAuthorize && rdLe32(tlv + 4 + 16) == 1u) {
					sawPeerAuthorize = true;
				}
				if (wantCreditUpdate) injectCreditOnly(1u, 1u);
			} else if (cmdId == kWcnWmiCmdVdevDown) {
				sawVdevDown = true;
				if (wantCreditUpdate) injectCreditOnly(1u, 1u);
			} else if (cmdId == kWcnWmiCmdPeerFlushTids) {
				assert(sawVdevDown && !sawPeerDelete && !sawVdevStop);
				assert(tlvLen == 20u && rdLe16(tlv + 0) == 16u && rdLe16(tlv + 2) == kWcnWmiTagPeerFlushTidsCmd);
				assert(rdLe32(tlv + 4) == 0u && memcmp(tlv + 8, apBssid, 6) == 0 && rdLe32(tlv + 16) == 0x1ffffu);
				sawPeerFlush = true;
				if (wantCreditUpdate) injectCreditOnly(1u, 1u);
			} else if (cmdId == kWcnWmiCmdPeerDelete) {
				assert(sawVdevDown && sawPeerFlush && !sawVdevStop);
				sawPeerDelete = true;
				uint8_t pu[4] = { (uint8_t)kWcnHttT2hPeerUnmap, 0u, 7u, 0u };
				injectCe1Rx(2u, pu, sizeof(pu));
				if (wantCreditUpdate) injectCreditOnly(1u, 1u);
			} else if (cmdId == kWcnWmiCmdVdevStop) {
				assert(sawVdevDown && sawPeerDelete);
				sawVdevStop = true;
				std::vector<uint8_t> st;
				uint8_t sb[4] = {};
				putTlv(st, kWcnWmiTagVdevStoppedEv, sb, sizeof(sb));
				injectWmiEvent(kWcnWmiEvVdevStopped, st, wantCreditUpdate);
			} else if (cmdId == kWcnWmiCmdVdevDelete) {
				sawVdevDelete = true;
				if (wantCreditUpdate) injectCreditOnly(1u, 1u);
			} else if (cmdId == kWcnWmiCmdPdevSuspend) {
				assert(tlvLen == 8u && rdLe16(tlv + 0) == 4u && rdLe16(tlv + 2) == kWcnWmiTagPdevSuspendCmd);
				assert(rdLe32(tlv + 4) == kWcnWmiPdevSuspendDisableIntr);
				sawPdevSuspend = true;
				uint8_t sc[4] = {};
				wrLe16(sc + 0, kWcnHtcMsgSendSuspendComplete);
				injectCe2Rx(0u, sc, sizeof(sc));
				if (wantCreditUpdate) injectCreditOnly(1u, 1u);
			}
		} else if (ceIdx == 4u && eid == 2u && payLen >= 4u) {
			uint8_t msgType = pay[0];
			if (msgType == kWcnHttMsgVerReq) {
				assert(payLen == 4u);
				sawHttVerReq = true;
				uint8_t resp[4] = { (uint8_t)kWcnHttT2hVerConf, 3u, 3u, 0u }; /* HTT v3.3 */
				injectCe1Rx(2u, resp, sizeof(resp));
			} else if (msgType == kWcnHttMsgFragDescBankCfg) {
				assert(payLen == 64u && pay[2] == 1u && pay[3] == 72u);
				httFragBankIova = (uint64_t)rdLe32(pay + 4) | ((uint64_t)rdLe32(pay + 8) << 32);
				assert(httFragBankIova >= 0xa0000000ULL && httFragBankIova < 0xb0000000ULL);
				sawHttFragCfg = true;
			} else if (msgType == kWcnHttMsgRxRingCfg) {
				assert(payLen == 48u && pay[1] == 1u);
				httRxIdxIova  = (uint64_t)rdLe32(pay + 4)  | ((uint64_t)rdLe32(pay + 8) << 32);
				httRxRingIova = (uint64_t)rdLe32(pay + 12) | ((uint64_t)rdLe32(pay + 16) << 32);
				assert(rdLe16(pay + 20) == kWcnHttRxRingEntries && rdLe16(pay + 22) == kWcnHttRxBufSize);
				assert(rdLe16(pay + 24) == kWcnHttRxFlagsScan && rdLe16(pay + 26) == kWcnHttRxFillLevel);
				assert(rdLe16(pay + 30) == 90u && rdLe16(pay + 44) == 1u);
				sawHttRxCfg = true;
			} else if (msgType == kWcnHttMsgAggrCfg) {
				assert(payLen == 4u && pay[1] == 64u && pay[2] == 3u);
				sawHttAggrCfg = true;
			} else if (msgType == kWcnHttMsgTxFrm && payLen >= 20u) {
				uint8_t flags0 = pay[1];
				uint16_t flen  = rdLe16(pay + 4);
				uint16_t mid   = rdLe16(pay + 6);
				uint64_t fp    = (uint64_t)rdLe32(pay + 8) | ((uint64_t)rdLe32(pay + 12) << 32);
				assert(fp == httFragBankIova + (uint64_t)mid * kWcnHttFragDescSize64);
				const uint8_t *ext = (const uint8_t *)sim->resolveIova(fp, kWcnHttFragDescSize64);
				assert(ext != nullptr);
				uint64_t dataIova = (uint64_t)rdLe32(ext + 24) | ((uint64_t)rdLe16(ext + 28) << 32);
				assert(rdLe16(ext + 30) == flen);
				const uint8_t *eth = (const uint8_t *)sim->resolveIova(dataIova, flen);
				assert(eth != nullptr && flen >= 14u);
				httDataTxCount++;

				/* Acknowledge TX completion on CE1 */
				uint8_t tc[6] = { (uint8_t)kWcnHttT2hTxCompl, 0u, 1u, 0u, 0u, 0u };
				wrLe16(tc + 4, mid);
				injectCe1Rx(2u, tc, sizeof(tc));

				/* If EAPOL M2: verify NO_ENCRYPT + MIC, then respond with M3 (wrapped GTK)! */
				if (eth[12] == 0x88u && eth[13] == 0x8eu) {
					WcnEapolKeyMsg km;
					assert(ioQcomWpaParseEapolKey(eth + 14, flen - 14u, &km));
					uint16_t expVer = simSaeMode ? kWpaKeyInfoVerSae : kWpaKeyInfoVerHmacSha1;
					if ((km.keyInfo & kWpaKeyInfoSecure) == 0u) {
						/* EAPOL M2 */
						assert((flags0 & kWcnHttTxFlags0NoEncrypt) != 0u);
						assert(ioQcomWpaDerivePtk(apPmk, apBssid, staMac, apAnonce, km.nonce, simSaeMode, apPtk));
						assert(ioQcomWpaVerifyEapolMic(eth + 14, flen - 14u, apPtk, expVer));
						/* Build M3 with RFC3394 wrapped GTK KDE (keyIdx=1) + optional IGTK KDE (PMF) */
						std::vector<uint8_t> kdPlain(simSaeMode ? 56u : 24u, 0u);
						kdPlain[0] = 0xdd; kdPlain[1] = 22;
						kdPlain[2] = 0x00; kdPlain[3] = 0x0f; kdPlain[4] = 0xac; kdPlain[5] = 0x01;
						kdPlain[6] = 0x01; kdPlain[7] = 0x00;
						memcpy(kdPlain.data() + 8, apGtk, 16);
						if (simSaeMode) {
							kdPlain[24] = 0xdd; kdPlain[25] = 28;
							kdPlain[26] = 0x00; kdPlain[27] = 0x0f; kdPlain[28] = 0xac; kdPlain[29] = 0x09;
							kdPlain[30] = (uint8_t)(apIgtkId & 0xffu); kdPlain[31] = (uint8_t)(apIgtkId >> 8);
							kdPlain[32] = 1; kdPlain[33] = 2; kdPlain[34] = 3;
							memcpy(kdPlain.data() + 38, apIgtk, 16);
							kdPlain[54] = 0xdd; kdPlain[55] = 0x00; /* IEEE 802.11 padding */
						}
						auto wrapped = hostAesKeyWrap(apPtk + 16, kdPlain.data(), (uint32_t)kdPlain.size());
						std::vector<uint8_t> m3(14 + kWpaEapolKeyFixedLen + wrapped.size(), 0u);
						memcpy(m3.data() + 0, staMac, 6); memcpy(m3.data() + 6, apBssid, 6);
						m3[12] = 0x88; m3[13] = 0x8e;
						uint16_t bodyLen = (uint16_t)(95 + wrapped.size());
						m3[14 + 0] = 0x02; m3[14 + 1] = 0x03;
						m3[14 + 2] = (uint8_t)(bodyLen >> 8); m3[14 + 3] = (uint8_t)(bodyLen & 0xffu);
						m3[14 + 4] = 0x02;
						uint16_t ki = expVer | kWpaKeyInfoPairwise | kWpaKeyInfoInstall |
						              kWpaKeyInfoAck | kWpaKeyInfoMic | kWpaKeyInfoSecure | kWpaKeyInfoEncKeyData;
						m3[14 + 5] = (uint8_t)(ki >> 8); m3[14 + 6] = (uint8_t)(ki & 0xffu);
						m3[14 + 7] = 0x00; m3[14 + 8] = 16;
						m3[14 + 16] = 2; /* replay_counter = 2 */
						memcpy(m3.data() + 14 + 17, apAnonce, 32);
						m3[14 + 97] = (uint8_t)(wrapped.size() >> 8);
						m3[14 + 98] = (uint8_t)(wrapped.size() & 0xffu);
						memcpy(m3.data() + 14 + 99, wrapped.data(), wrapped.size());
						if (simSaeMode) {
							uint8_t cmac16[16];
							assert(ioQcomWpaAesCmac128(apPtk, m3.data() + 14, (uint32_t)(m3.size() - 14), cmac16));
							memcpy(m3.data() + 14 + 81, cmac16, 16);
						} else {
							uint8_t mic20[20];
							ioQcomWpaHmacSha1(apPtk, 16u, m3.data() + 14, (uint32_t)(m3.size() - 14), mic20);
							memcpy(m3.data() + 14 + 81, mic20, 16);
						}
						injectHttRxEthernet(m3.data(), (uint32_t)m3.size());
					} else {
						/* EAPOL M4 */
						assert((flags0 & kWcnHttTxFlags0NoEncrypt) != 0u);
						assert(ioQcomWpaVerifyEapolMic(eth + 14, flen - 14u, apPtk, expVer));
					}
				}
			}
		}
	}

	bool waitFlag(const bool *flag, uint32_t timeoutMs) override
	{
		(void)timeoutMs;
		return flag && *flag;
	}
};

static void runT2EndToEndScan(void)
{
	SimIcnss *icnss = new SimIcnss();
	assert(icnss->startForSim());
	icnss->copyWlanMacSim();

	SimWcn3990 drv;
	drv.sim = icnss;
	IOReturn rc = drv.runBringupAndScan(icnss);
	assert(rc == kIOReturnSuccess);

	/* Verify RRI + CTRL1_UPD programmed across all 12 CEs */
	assert(icnss->regs[kIOQcomWcn3990CeRriLowOff] >= 0xa0000000u);
	for (uint32_t i = 0; i < kIOQcomIcnssCeIrqCount; ++i) {
		uint32_t c1 = icnss->regs[kIOQcomWcn3990Ce0Base + i * kIOQcomWcn3990CeStride + kWcnCeRegCtrl1];
		assert((c1 & kWcnCeCtrl1UpdBit) != 0u);
	}
	assert(icnss->ceIrqsEnabledBeforeRxPost);
	assert(icnss->ceIrqWasMaskedInIsr);
	assert(icnss->dstWrWrites[2u] >= 5u); /* initial post + reposts on RX! */

	assert(drv.sawHttConn && drv.sawWmiConn && drv.sawSetupComplete);
	assert(drv.sawInit && drv.initChunkCount == 2u);
	assert(drv.sawHttVerReq && drv.sawHttFragCfg && drv.sawHttRxCfg && drv.sawHttAggrCfg);
	assert(drv.pdevParamCount == 9u && drv.sawTxChainMask == 0x3u && drv.sawRxChainMask == 0x3u && drv.sawPdevRd);
	assert(drv.sawVdevCreate && drv.vdevParamCount == 3u && drv.staPsCount == 4u);
	assert(drv.sawScanChanList && drv.sawStartScan && drv.sawReqStats && drv.sawVdevDelete);
	assert(icnss->dstWrWrites[8u] >= 1u && icnss->dstWrWrites[9u] >= 1u && icnss->dstWrWrites[10u] >= 1u && icnss->dstWrWrites[11u] >= 1u);

	Wcn3990Snapshot snap;
	drv.copySnapshot(&snap);
	assert(snap.htcReady && snap.htcCredits == 2u && snap.htcCreditSize == 2048u);
	assert(snap.wmiEid == 1u && snap.httEid == 2u);
	assert(snap.httVerReady && snap.httVerMajor == 3u && snap.httVerMinor == 3u && snap.httRxCfgSent && snap.httT2hCount == 1u);
	assert(snap.wmiSvcReady && snap.fwBuildVers == 0x41000039u && snap.numRfChains == 2u);
	assert(snap.wmiReady && snap.scanStarted && snap.scanCompleted && snap.w3bReady);
	assert(snap.mgmtRxCount == 4u && snap.bssCount == 3u);

	WcnScanBss bss[8];
	uint32_t n = drv.copyScanResults(bss, 8);
	assert(n == 3u);
	assert(strcmp(bss[0].ssid, "HomeNet") == 0 && bss[0].channel == 6 && bss[0].rssiDbm == -42 && bss[0].security == kWcnSecWpa2 && bss[0].seenCount == 2u);
	assert(strcmp(bss[1].ssid, "Lab5G") == 0 && bss[1].channel == 149 && bss[1].rssiDbm == -50 && bss[1].security == kWcnSecWpa3Sae);
	assert(strcmp(bss[2].ssid, "CafeGuest") == 0 && bss[2].channel == 1 && bss[2].rssiDbm == -65 && bss[2].security == kWcnSecOpen);

	/* Verify zero DMA leaks, CE0..CE3 HOST_IE masked exactly once BEFORE WLAN_MODE=OFF
	 * (zero MMIO writes in teardownCopyEngines(false) after WLAN_MODE=OFF!), & all IRQs masked */
	assert(icnss->hostIeZeroWrites == kWcnCeActivePipeCount);
	IOQcomIcnssSnapshot isnap;
	assert(icnss->copySnapshot(&isnap) == kIOReturnSuccess);
	assert(isnap.dmaLiveCount == 0u && isnap.dmaLiveBytes == 0u);
	assert(isnap.ceIrqSpurious == 0u);
	for (uint32_t i = 0; i < kWcnCePipeMax; ++i) {
		assert(!icnss->ceEnabled[i]);
	}

	icnss->stopForSim();
	icnss->release();
}

static void runT3TimeoutRollback(void)
{
	SimIcnss *icnss = new SimIcnss();
	assert(icnss->startForSim());
	icnss->copyWlanMacSim();

	SimWcn3990 drv;
	drv.sim = icnss;
	drv.dropHtcReady = true;
	IOReturn rc = drv.runBringupAndScan(icnss);
	assert(rc == kIOReturnTimeout);

	IOQcomIcnssSnapshot isnap;
	assert(icnss->copySnapshot(&isnap) == kIOReturnSuccess);
	assert(isnap.dmaLiveCount == 0u && isnap.dmaLiveBytes == 0u);
	for (uint32_t i = 0; i < kWcnCePipeMax; ++i) {
		assert(!icnss->ceEnabled[i]);
	}

	icnss->stopForSim();
	icnss->release();
}

static void runT4W4aStaJoinAndDataPlane(void)
{
	SimIcnss *icnss = new SimIcnss();
	assert(icnss->startForSim());
	icnss->copyWlanMacSim();

	SimWcn3990 drv;
	drv.sim = icnss;
	assert(ioQcomWpaPbkdf2Sha1((const uint8_t *)"supersecret", 11u, (const uint8_t *)"HomeNet", 7u, drv.apPmk));

	uint32_t rxDelivered = 0u;
	uint8_t lastRx[64] = {};
	uint32_t lastRxLen = 0u;
	struct RxCtx { uint32_t *cnt; uint8_t *buf; uint32_t *len; } rctx = { &rxDelivered, lastRx, &lastRxLen };
	drv.setRxDataCallback([](void *c, const uint8_t *eth, uint32_t len) {
		auto *r = (RxCtx *)c;
		(*r->cnt)++;
		*r->len = len;
		if (len <= 64u) memcpy(r->buf, eth, len);
	}, &rctx);

	uint32_t linkUps = 0u, linkDowns = 0u, scanDones = 0u, assocDones = 0u;
	struct LinkCtx { uint32_t *u, *d, *s, *a; } lctx = { &linkUps, &linkDowns, &scanDones, &assocDones };
	drv.setLinkCallback([](void *c, WcnLinkEventType ev, int32_t st) {
		auto *l = (LinkCtx *)c;
		if (ev == kWcnLinkEvLinkUp && st == 0) (*l->u)++;
		else if (ev == kWcnLinkEvLinkDown) (*l->d)++;
		else if (ev == kWcnLinkEvScanDone) (*l->s)++;
		else if (ev == kWcnLinkEvAssocDone && st == 0) (*l->a)++;
	}, &lctx);

	/* 1. Start persistent W4a runtime (MISSION stays alive after initial scan!) */
	assert(drv.startRuntime(icnss) == kIOReturnSuccess);
	assert(scanDones == 1u);
	Wcn3990Snapshot snap;
	drv.copySnapshot(&snap);
	assert(snap.runtimeActive && snap.bssCount == 3u && snap.staState == kWcnStaInit);

	/* 2. Join WPA2-PSK AP "HomeNet" -> Auth -> Assoc -> EAPOL M1/M2/M3/M4 -> PTK+GTK -> Authorize -> RUN! */
	WcnJoinConfig jcfg = {};
	memcpy(jcfg.ssid, "HomeNet", 7); jcfg.ssidLen = 7;
	memcpy(jcfg.passphrase, "supersecret", 11); jcfg.passphraseLen = 11;
	jcfg.security = kWcnSecWpa2;
	assert(drv.joinNetwork(jcfg) == kIOReturnSuccess);
	assert(drv.getStaState() == kWcnStaRun);
	assert(drv.sawPeerCreate && drv.sawVdevStart && drv.sawAuthTx && drv.sawAssocTx);
	assert(drv.sawPeerAssoc && drv.sawVdevUp && drv.sawPtkInstall && drv.sawGtkInstall && drv.sawPeerAuthorize);
	assert(assocDones == 1u && linkUps == 1u);

	/* 3. Transmit an Ethernet ARP frame via HTT64 TX_FRM & verify TX_COMPL_IND! */
	uint8_t arpReq[42] = {};
	memset(arpReq + 0, 0xff, 6); memcpy(arpReq + 6, drv.staMac, 6);
	arpReq[12] = 0x08; arpReq[13] = 0x06; arpReq[14] = 0x00; arpReq[15] = 0x01;
	assert(drv.sendEthernetFrame(arpReq, sizeof(arpReq), false) == kIOReturnSuccess);
	drv.copySnapshot(&snap);
	assert(snap.dataTxSubmitted == 3u && snap.dataTxCompleted == 3u); /* M2 + M4 + ARP */
	assert(snap.eapolRxCount == 2u && snap.eapolTxCount == 2u);

	/* 4. Receive an Ethernet ARP reply via HTT64 RX_IN_ORD_PADDR_IND + verify bad MSDU_DONE dropped! */
	uint8_t arpRep[42] = {};
	memcpy(arpRep + 0, drv.staMac, 6); memcpy(arpRep + 6, drv.apBssid, 6);
	arpRep[12] = 0x08; arpRep[13] = 0x06; arpRep[41] = 0x77;
	uint32_t *rxShadow = (uint32_t *)icnss->resolveIova(drv.httRxIdxIova, 4u);
	assert(rxShadow != nullptr);
	uint32_t idxBefore = *rxShadow;
	drv.injectHttRxEthernet(arpRep, sizeof(arpRep), true);
	assert(rxDelivered == 1u && lastRxLen == 42u && lastRx[41] == 0x77u);
	assert(*rxShadow == ((idxBefore + 1u) & (kWcnHttRxRingEntries - 1u)));
	/* Frame without MSDU_DONE MUST be dropped, not delivered! */
	drv.injectHttRxEthernet(arpRep, sizeof(arpRep), false);
	assert(rxDelivered == 1u);

	/* 4b. W6 STA Power-Save codec + runtime setPowerSave(true/false) + deduplication */
	{
		uint8_t psBuf[16] = {};
		uint32_t psLen = 0u;
		assert(!ioQcomWcnEncodeWmiStaPsMode(0u, true, psBuf, 11u, &psLen));
		assert(ioQcomWcnEncodeWmiStaPsMode(0u, true, psBuf, sizeof(psBuf), &psLen) && psLen == 12u);
		assert(rdLe16(psBuf + 0) == 8u && rdLe16(psBuf + 2) == kWcnWmiTagStaPsModeCmd);
		assert(rdLe32(psBuf + 4) == 0u && rdLe32(psBuf + 8) == 1u);
		assert(ioQcomWcnEncodeWmiStaPsMode(0u, false, psBuf, sizeof(psBuf), &psLen) && psLen == 12u);
		assert(rdLe32(psBuf + 8) == 0u);

		assert(drv.setPowerSave(true) == kIOReturnSuccess);
		assert(drv.staPsModeCount == 1u && drv.lastStaPsMode == 1u);
		assert(drv.setPowerSave(true) == kIOReturnSuccess);
		assert(drv.staPsModeCount == 1u); /* Deduplicated! */
		assert(drv.setPowerSave(false) == kIOReturnSuccess);
		assert(drv.staPsModeCount == 2u && drv.lastStaPsMode == 0u);
	}

	/* 5. Clean leaveNetwork() + stop() -> 0 DMA leaks! */
	assert(drv.leaveNetwork() == kIOReturnSuccess);
	assert(drv.sawDeauthTx && drv.sawVdevDown && drv.sawPeerFlush && drv.sawPeerDelete && drv.sawVdevStop);
	assert(drv.getStaState() == kWcnStaInit && linkDowns == 1u);

	drv.stop(false, true);
	assert(drv.sawVdevDelete && drv.sawPdevSuspend);
	IOQcomIcnssSnapshot isnap;
	assert(icnss->copySnapshot(&isnap) == kIOReturnSuccess);
	assert(isnap.dmaLiveCount == 0u && isnap.dmaLiveBytes == 0u);

	/* 6. W7b Radio ON resume (skipInitialScan=true -> instant ready, 0 DMA leaks on 2nd OFF!) */
	{
		SimWcn3990 drv2;
		drv2.sim = icnss;
		assert(drv2.startRuntime(icnss, true, true) == kIOReturnSuccess);
		Wcn3990Snapshot snap2;
		drv2.copySnapshot(&snap2);
		assert(snap2.runtimeActive && !drv2.sawStartScan);
		drv2.stop(false, true);
		assert(drv2.sawVdevDelete && drv2.sawPdevSuspend);
		assert(icnss->copySnapshot(&isnap) == kIOReturnSuccess);
		assert(isnap.dmaLiveCount == 0u && isnap.dmaLiveBytes == 0u);
	}

	/* 7. W7c End-to-End WPA3-SAE (Anti-Clogging + back-to-back Commit/Confirm) + 802.11w PMF + BIP-CMAC-128 */
	{
		SimWcn3990 drv3;
		drv3.sim = icnss;
		drv3.simSaeMode = true;
		drv3.simSaeRequireAntiClog = true;
		const uint8_t ap2Bssid[6] = { 0x10, 0x20, 0x30, 0x40, 0x50, 0x02 };
		memcpy(drv3.apBssid, ap2Bssid, 6u);
		uint8_t apR[32], apM[32];
		for (uint32_t i = 0; i < 32; ++i) { apR[i] = (uint8_t)(0x55 + i * 7); apM[i] = (uint8_t)(0x91 + i * 11); }
		assert(ioQcomSaePrepareCommit(&drv3.apSae, ap2Bssid, drv3.staMac,
		    (const uint8_t *)"wpa3secret99", 12u, apR, apM));

		assert(drv3.startRuntime(icnss, false, false) == kIOReturnSuccess);
		WcnJoinConfig scfg = {};
		memcpy(scfg.ssid, "Lab5G", 5); scfg.ssidLen = 5;
		memcpy(scfg.passphrase, "wpa3secret99", 12); scfg.passphraseLen = 12;
		scfg.security = kWcnSecWpa3Sae;
		assert(drv3.joinNetwork(scfg) == kIOReturnSuccess);
		assert(drv3.getStaState() == kWcnStaRun);
		assert(drv3.sawSaeAntiClogRetry && drv3.sawSaeConfirmTx);
		assert(drv3.sawVdevStartPmf && drv3.sawPeerAssocPmf);
		assert(drv3.sawPtkInstall && drv3.sawGtkInstall && drv3.sawPeerAuthorize);

		/* Spoofed broadcast Deauth (no MMIE) MUST be dropped under 802.11w PMF! */
		uint8_t spoofDeauth[26] = {};
		spoofDeauth[0] = 0xc0u;
		memset(spoofDeauth + 4, 0xff, 6);
		memcpy(spoofDeauth + 10, ap2Bssid, 6);
		memcpy(spoofDeauth + 16, ap2Bssid, 6);
		spoofDeauth[24] = 3u;
		drv3.injectMgmtFrame(5745u, spoofDeauth, sizeof(spoofDeauth));
		assert(drv3.getStaState() == kWcnStaRun);

		/* Valid BIP-CMAC-128 signed broadcast Deauth MUST disconnect cleanly! */
		uint8_t validDeauth[26 + 18] = {};
		memcpy(validDeauth, spoofDeauth, 26);
		uint8_t *mmie = validDeauth + 26;
		mmie[0] = 76u; mmie[1] = 16u;
		mmie[2] = (uint8_t)(drv3.apIgtkId & 0xffu); mmie[3] = (uint8_t)(drv3.apIgtkId >> 8);
		mmie[4] = 1u; mmie[5] = 2u; mmie[6] = 3u;
		uint8_t aad[20 + 20] = {};
		aad[0] = validDeauth[0];
		aad[1] = (uint8_t)(validDeauth[1] & ~(0x08u | 0x10u | 0x20u));
		memcpy(aad + 2, validDeauth + 4, 18);
		memcpy(aad + 20, validDeauth + 24, 20);
		uint8_t cmac16[16];
		assert(ioQcomWpaAesCmac128(drv3.apIgtk, aad, sizeof(aad), cmac16));
		memcpy(mmie + 10, cmac16, 8);
		drv3.injectMgmtFrame(5745u, validDeauth, sizeof(validDeauth));
		assert(drv3.getStaState() == kWcnStaInit);

		drv3.stop(false, true);
		assert(icnss->copySnapshot(&isnap) == kIOReturnSuccess);
		assert(isnap.dmaLiveCount == 0u && isnap.dmaLiveBytes == 0u);
	}

	icnss->stopForSim();
	icnss->release();
}

int main(void)
{
	runT1Codecs();
	runT2EndToEndScan();
	runT3TimeoutRollback();
	runT4W4aStaJoinAndDataPlane();
	assert(gMockRecursiveLockFaults == 0);
	assert(gLongestLog <= 254u);
	printf("PASS: W3b+W4a IOQcomWcn3990 (codecs + CE64/HTC/WMI-TLV/scan + WPA2-4way/HTT64-TX-RX/leave/rollback, longest_log=%zu/254)\n",
	    gLongestLog);
	return 0;
}
"""

_SHARED_TD = tempfile.TemporaryDirectory(prefix="sweet_w3b_test_")
_TD_PATH = Path(_SHARED_TD.name)
_INC_DIR = _TD_PATH / "inc"
for _rel, _content in MOCK_HEADERS.items():
    _p = _INC_DIR / _rel
    _p.parent.mkdir(parents=True, exist_ok=True)
    _p.write_text(_content)

_DEEP_ARM = _TD_PATH / "dxb/xnu/iokit/Kernel/arm"
_DEEP_BSD = _TD_PATH / "dxb/xnu/bsd/dev"
_DEEP_ARM.mkdir(parents=True, exist_ok=True)
_DEEP_BSD.mkdir(parents=True, exist_ok=True)
(_DEEP_BSD / "sweet_log_level.h").write_text(MOCK_HEADERS["bsd/dev/sweet_log_level.h"])
for _name in ("IOQcomQRTR.h", "IOQcomQRTR.cpp", "IOQcomQMI.h", "IOQcomQMI.cpp",
              "IOQcomExt4.h", "IOQcomICNSS.h", "IOQcomICNSS.cpp", "IOQcomServiceReady.h",
              "IOQcomWpaCrypto.h", "IOQcomWpaCrypto.cpp",
              "IOQcomSaeCrypto.h", "IOQcomSaeCrypto.cpp",
              "IOQcomWcn3990.h", "IOQcomWcn3990Internal.h", *WCN_UNIT_NAMES):
    (_DEEP_ARM / _name).write_text((arm_dir / _name).read_text())

_HARNESS_PATH = _TD_PATH / "harness.cpp"
_HARNESS_PATH.write_text(HARNESS_CPP)
_BEARSSL = xnu_root / "libkern/crypto/sweet_bearssl"
_BASE_FLAGS = [
    "-std=c++17", "-g", "-O1",
    "-Wall", "-Wextra", "-Werror", "-Wimplicit-int-conversion",
    "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
    "-DARM64_BOARD_CONFIG_MH2LM=1",
    "-DSWEET_QRTR_HOST_TEST=1",
    "-DSWEET_ICNSS_HOST_TEST=1",
    "-DSWEET_WCN3990_HOST_TEST=1",
    f"-I{_INC_DIR}", f"-I{_DEEP_ARM}", f"-I{_BEARSSL / 'inc'}",
]
_STATIC_OBJS = []
for _bi, _cs in enumerate([
    _BEARSSL / "src/hash/sha1.c",
    _BEARSSL / "src/symcipher/aes_ct.c",
    _BEARSSL / "src/symcipher/aes_ct_enc.c",
    _BEARSSL / "src/symcipher/aes_ct_dec.c",
    _BEARSSL / "src/symcipher/aes_ct_cbcenc.c",
    _BEARSSL / "src/symcipher/aes_ct_cbcdec.c",
    _BEARSSL / "src/codec/enc32be.c",
    _BEARSSL / "src/codec/dec32be.c",
    _BEARSSL / "src/codec/enc32le.c",
    _BEARSSL / "src/codec/dec32le.c",
    _BEARSSL / "src/codec/enc64be.c",
    _BEARSSL / "src/codec/dec64be.c",
]):
    _bo = _TD_PATH / f"br_{_bi}.o"
    _cp = subprocess.run(
        ["clang", "-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
         f"-I{_BEARSSL / 'inc'}", f"-I{_BEARSSL / 'src'}", "-c", str(_cs), "-o", str(_bo)],
        capture_output=True, text=True,
    )
    if _cp.returncode != 0:
        print(f"BEARSSL_COMPILE_FAIL:\n{_cp.stdout}\n{_cp.stderr}")
        sys.exit(1)
    _STATIC_OBJS.append(str(_bo))

for _src in (_DEEP_ARM / "IOQcomQRTR.cpp", _DEEP_ARM / "IOQcomQMI.cpp",
             _DEEP_ARM / "IOQcomICNSS.cpp", _DEEP_ARM / "IOQcomWpaCrypto.cpp",
             _DEEP_ARM / "IOQcomSaeCrypto.cpp", _HARNESS_PATH):
    _oo = _TD_PATH / (_src.stem + ".o")
    _cp = subprocess.run(["clang++", *_BASE_FLAGS, "-c", str(_src), "-o", str(_oo)],
                         capture_output=True, text=True)
    if _cp.returncode != 0:
        print(f"STATIC_COMPILE_FAIL ({_src.name}):\n{_cp.stdout}\n{_cp.stderr}")
        sys.exit(1)
    _STATIC_OBJS.append(str(_oo))

_WCN_BASE_OBJS = {}
for _uname in WCN_UNIT_NAMES:
    _src = _DEEP_ARM / _uname
    _oo = _TD_PATH / (_src.stem + ".base.o")
    _cp = subprocess.run(["clang++", *_BASE_FLAGS, "-c", str(_src), "-o", str(_oo)],
                         capture_output=True, text=True)
    if _cp.returncode != 0:
        print(f"WCN_COMPILE_FAIL ({_uname}):\n{_cp.stdout}\n{_cp.stderr}")
        sys.exit(1)
    _WCN_BASE_OBJS[_uname] = str(_oo)

def build_and_run(override_file=None, override_src=None):
    exe = _TD_PATH / "test_w3b"
    objs = list(_STATIC_OBJS)
    if override_file is None:
        objs.extend(_WCN_BASE_OBJS[u] for u in WCN_UNIT_NAMES)
    elif override_file == "IOQcomWcn3990Internal.h":
        (_DEEP_ARM / "IOQcomWcn3990Internal.h").write_text(override_src)
        for _u in WCN_UNIT_NAMES:
            _mo = _TD_PATH / (Path(_u).stem + ".mut.o")
            cp = subprocess.run(["clang++", *_BASE_FLAGS, "-c", str(_DEEP_ARM / _u), "-o", str(_mo)],
                                capture_output=True, text=True)
            if cp.returncode != 0:
                (_DEEP_ARM / "IOQcomWcn3990Internal.h").write_text(wcn_internal_h)
                return False, f"COMPILE_FAIL ({_u}):\n{cp.stdout}\n{cp.stderr}"
            objs.append(str(_mo))
        (_DEEP_ARM / "IOQcomWcn3990Internal.h").write_text(wcn_internal_h)
    else:
        _mp = _DEEP_ARM / override_file
        _mp.write_text(override_src)
        _mo = _TD_PATH / (Path(override_file).stem + ".mut.o")
        cp = subprocess.run(["clang++", *_BASE_FLAGS, "-c", str(_mp), "-o", str(_mo)],
                            capture_output=True, text=True)
        _mp.write_text(wcn_units[override_file])
        if cp.returncode != 0:
            return False, f"COMPILE_FAIL ({override_file}):\n{cp.stdout}\n{cp.stderr}"
        for _u in WCN_UNIT_NAMES:
            objs.append(str(_mo) if _u == override_file else _WCN_BASE_OBJS[_u])
    lp = subprocess.run(["clang++", "-fsanitize=address,undefined", *objs, "-o", str(exe)],
                        capture_output=True, text=True)
    if lp.returncode != 0:
        return False, f"LINK_FAIL:\n{lp.stdout}\n{lp.stderr}"
    rp = subprocess.run([str(exe)], capture_output=True, text=True)
    return rp.returncode == 0, rp.stdout + rp.stderr

ok, out = build_and_run()
if not ok:
    print(out)
    sys.exit(1)
print(out.strip())

# ---- 3. 12 Targeted W3b Mutation Tests ----
MUTATIONS = [
    ("M1_swap_wmi_tlv_tag_len",
     "wcnPutLe16(p + 0u, len);\n\twcnPutLe16(p + 2u, tag);",
     "wcnPutLe16(p + 0u, tag);\n\twcnPutLe16(p + 2u, len);"),
    ("M2_no_scan_filter_invert",
     "wcnPutLe32(c + 56u, ctrlFlags ^ kWcnWmiScanCtrlFilterProbe);",
     "wcnPutLe32(c + 56u, ctrlFlags);"),
    ("M3_wrong_res_cfg_size",
     "const uint32_t kResCfgLen  = 176u;",
     "const uint32_t kResCfgLen  = 172u;"),
    ("M4_skip_ce_irq_mask_in_isr",
     "(void)fIcnss->disableCeIrq(ceIdx);",
     "/* MUTATED: skip mask-in-ISR */"),
    ("M5_skip_rri_upd_bit",
     "c1 | kWcnCeCtrl1UpdBit",
     "c1"),
    ("M6_skip_htc_wmi_credit_alloc",
     "(uint16_t)(((uint32_t)(fHtcCredits & 0xffu)) << 8)",
     "(uint16_t)0u"),
    ("M7_skip_htc_trailer_credits",
     "processHtcTrailer(payload + bodyLen, (uint32_t)trailerLen);",
     "/* MUTATED: skip trailer credits */"),
    ("M8_skip_free_host_chunks",
     "freeHostMemChunks();\n\tfIcnss = NULL;",
     "/* MUTATED: leak host chunks */\n\tfIcnss = NULL;"),
    ("M9_skip_rx_repost_doorbell",
     "(void)fIcnss->writeMmio32(base + kWcnCeRegDstWrIdx, p.wrIdx);\n\n\t\t\thandleRxPacket",
     "/* MUTATED: skip repost */\n\n\t\t\thandleRxPacket"),
    ("M10_wrong_ce_desc_meta_shift",
     "(uint32_t)transferId << kWcnCeDescMetaShift",
     "(uint32_t)transferId << 2u"),
    ("M11_skip_wpa3_sae_akm",
     "if (suite == 8u) hasSae = true;",
     "if (suite == 99u) hasSae = true;"),
    ("M12_skip_vdev_delete",
     "(void)wmiSendCmd(kWcnWmiCmdVdevDelete, delTlv, delLen);",
     "/* MUTATED: skip VDEV_DELETE */"),
    ("M13_teardown_mmio_after_wlan_off",
     "teardownCopyEngines(false);",
     "teardownCopyEngines(true);"),
    ("M14_skip_need_credit_update_flag",
     "hdr[1] = (eid == fWmiEid && fHtcCredits > 0u) ? kWcnHtcFlagNeedCreditUpdate : 0u;",
     "hdr[1] = 0u;"),
    ("M15_skip_setup_htt",
     "rc = setupHtt();",
     "rc = kIOReturnSuccess;"),
    ("M16_skip_free_htt_resources",
     "freeHttResources();\n\tfreeHostMemChunks();",
     "/* MUTATED: leak HTT DMA */\n\tfreeHostMemChunks();"),
    ("M17_wrong_htt_rx_desc_offset",
     "wcnPutLe16(buf + 30u, 90u);",
     "wcnPutLe16(buf + 30u, 88u);"),
    ("M18_wrong_htt_ce_pipe",
     "htcSend(fHttEid, 4u, msg, mlen)",
     "htcSend(fHttEid, 3u, msg, mlen)"),
    ("M19_overwrite_svc_bitmap_by_dbs_list",
     "tag == kWcnWmiTagArrayU32 && !gotSvcBitmap && len >= 12u",
     "tag == kWcnWmiTagArrayU32 && len >= 12u"),
    ("M20_pass_country_erd_to_regd",
     "(fSvcInfo.eepromRd != 0u && (fSvcInfo.eepromRd & 0x8000u) == 0u)",
     "(fSvcInfo.eepromRd != 0u)"),
    ("M21_skip_mgmt_chan_to_freq",
     "uint16_t freqMhz = ioQcomWcnChannelToFreq(meta.channelMhz);",
     "uint16_t freqMhz = (uint16_t)meta.channelMhz;"),
    ("M22_wrong_world_regd_ctl",
     "uint32_t ctl = (rd == 0x0060u) ? 0xffu : 0x10u;",
     "uint32_t ctl = 0x10u;"),
    ("M23_wrong_v2_rx_stats_offset",
     "const uint8_t *rx = elem + (isV2 ? 168u : 120u);",
     "const uint8_t *rx = elem + 120u;"),
    ("M24_wrong_install_key_struct_len",
     "wcnPutTlvHdr(buf + pos, kWcnWmiTagVdevInstallKeyCmd, 92u);",
     "wcnPutTlvHdr(buf + pos, kWcnWmiTagVdevInstallKeyCmd, 84u);"),
    ("M25_wrong_vht_rate_set_len",
     "wcnPutTlvHdr(buf + pos, kWcnWmiTagVhtRateSet, 16u);",
     "wcnPutTlvHdr(buf + pos, kWcnWmiTagVhtRateSet, 20u);"),
    ("M26_skip_msdu_done_check",
     "((attn & kWcnHttRxAttnMsduDone) != 0u) &&",
     "true &&"),
    ("M27_encrypt_eapol_m2",
     "if (sendEthernetFrame(m2Frame, 14u + m2PayLen, true) == kIOReturnSuccess)",
     "if (sendEthernetFrame(m2Frame, 14u + m2PayLen, false) == kIOReturnSuccess)"),
    ("M28_skip_free_htt_tx_buf",
     "if (fHttTxBufDma.size    != 0u) fIcnss->freeDma(&fHttTxBufDma);",
     "/* MUTATED: leak HTT TX buf */"),
    ("M29_wrong_htt_tx_frag_paddr_off",
     "wcnPutLe64(outHttPayload +  8u, fragDescOrBufPaddr);",
     "wcnPutLe64(outHttPayload +  6u, fragDescOrBufPaddr);"),
    ("M30_skip_data_ce_dispatch",
     "__atomic_fetch_or(&fCeDataPendingMask, bit, __ATOMIC_ACQ_REL);",
     "/* MUTATED: drop data CE pending bit */"),
    ("M31_wrong_sta_ps_mode_tag",
     "wcnPutTlvHdr(buf, kWcnWmiTagStaPsModeCmd, 8u);",
     "wcnPutTlvHdr(buf, kWcnWmiTagStaPsParamCmd, 8u);"),
    ("M32_invert_sta_ps_mode_val",
     "wcnPutLe32(buf + 8u, enable ? 1u : 0u);",
     "wcnPutLe32(buf + 8u, enable ? 0u : 1u);"),
    ("M33_skip_sta_ps_dedup",
     "bool already = (fPowerSaveActive == enable);",
     "bool already = false;"),
    ("M34_skip_vht80_center_freq",
     "wcnPutLe32(buf + pos +  4u, (uint32_t)cf1);",
     "wcnPutLe32(buf + pos +  4u, (uint32_t)freqMhz);"),
    ("M35_skip_assoc_vht_ie191",
     "if (is5g && allowVht) {",
     "if (false && is5g && allowVht) {"),
    ("M36_wrong_vht80_phymode",
     "out->phyMode     = (uint8_t)kWcnWmiMode11AcVht80;",
     "out->phyMode     = (uint8_t)kWcnWmiMode11NaHt20;"),
    ("M37_skip_skipInitialScan_guard",
     "if (!skipInitialScan) {\n\t\t/* Run initial 2.4G/5G scan",
     "if (true || !skipInitialScan) {\n\t\t/* Run initial 2.4G/5G scan"),
    ("M38_skip_vdev_start_pmf",
     "wcnPutLe32(c + 16u, pmfEnabled ? (1u << 1) : 0u);",
     "wcnPutLe32(c + 16u, 0u);"),
    ("M39_skip_peer_assoc_pmf",
     "(usePmf ? kWcnWmiPeerFlagPmf : 0u)",
     "0u"),
    ("M40_skip_bip_bcast_check",
     "if (bcastDa && fJoinPmfActive && fJoinIgtkReady) {",
     "if (false && bcastDa && fJoinPmfActive && fJoinIgtkReady) {"),
    ("M41_skip_pdev_suspend",
     "wmiSendCmd(kWcnWmiCmdPdevSuspend, suspTlv, suspLen) == kIOReturnSuccess",
     "false"),
]

killed = 0
_MUT_FILES = {"IOQcomWcn3990Internal.h": wcn_internal_h, **wcn_units}
for name, old, new in MUTATIONS:
    matches = [fn for fn, txt in _MUT_FILES.items() if old in txt]
    assert len(matches) == 1, f"Mutation target for {name} matched {matches}"
    fn = matches[0]
    mutated = _MUT_FILES[fn].replace(old, new, 1)
    assert mutated != _MUT_FILES[fn]
    mok, mout = build_and_run(fn, mutated)
    if mok:
        print(f"FAIL: Mutation {name} ({fn}) SURVIVED!\n{mout}")
        sys.exit(1)
    killed += 1

print(f"PASS: W3b mutation tests ({killed}/{len(MUTATIONS)} killed)")
