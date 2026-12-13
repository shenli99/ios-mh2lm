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
wcn_cpp = (arm_dir / "IOQcomWcn3990.cpp").read_text()

# ---- 1. Static architectural invariants ----
assert "iokit/Kernel/arm/IOQcomWcn3990.cpp" in files_arm64
assert "sweet_wcn3990_run_scan(this)" in icnss_cpp
assert "sweet_wcn3990_stop();" in icnss_cpp
assert "IOSleep(" not in wcn_cpp, "IOQcomWcn3990.cpp must not poll with IOSleep()"
assert "ldoc10" not in wcn_cpp and "ldoc10" not in wcn_h
print("PASS: W3b static invariants (files.arm64, ICNSS wiring, zero IOSleep, zero ldoc10)")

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
#include "IOQcomICNSS.h"
#include "IOQcomQRTR.h"
#include "IOQcomQMI.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <vector>
#include <string>
#include <map>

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

	/* Open */
	auto fOpen = make80211Frame(0x80, b1, 0x0401, "CafeOpen", 1, {});
	assert(ioQcomWcnParseBeaconOrProbe(fOpen.data(), (uint32_t)fOpen.size(), 2412, -55, &bss));
	assert(bss.security == kWcnSecOpen && strcmp(ioQcomWcnSecurityName(bss.security), "OPEN") == 0);
	assert(strcmp(bss.ssid, "CafeOpen") == 0 && bss.channel == 1 && bss.rssiDbm == -55);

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
		return kIOReturnSuccess;
	}
	void hwUnmapFreeDma(IOQcomIcnssDmaBuf *buf) override {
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
	bool sawScanChanList = false;
	bool sawStartScan = false;
	bool sawReqStats = false;
	bool sawVdevDelete = false;
	uint32_t initChunkCount = 0;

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
				svcMap[64] = 0x02u; /* id 65 -> svcBitmap[16] & BIT(1) */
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
			} else if (cmdId == kWcnWmiCmdVdevDelete) {
				sawVdevDelete = true;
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
				assert(rdLe32(pay + 4) >= 0xa0000000u && rdLe32(pay + 4) < 0xb0000000u);
				sawHttFragCfg = true;
			} else if (msgType == kWcnHttMsgRxRingCfg) {
				assert(payLen == 48u && pay[1] == 1u);
				assert(rdLe16(pay + 20) == kWcnHttRxRingEntries && rdLe16(pay + 22) == kWcnHttRxBufSize);
				assert(rdLe16(pay + 24) == kWcnHttRxFlagsScan && rdLe16(pay + 26) == kWcnHttRxFillLevel);
				assert(rdLe16(pay + 30) == 90u && rdLe16(pay + 44) == 1u);
				sawHttRxCfg = true;
			} else if (msgType == kWcnHttMsgAggrCfg) {
				assert(payLen == 4u && pay[1] == 64u && pay[2] == 3u);
				sawHttAggrCfg = true;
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
	assert(drv.sawVdevCreate && drv.vdevParamCount == 3u && drv.staPsCount == 3u);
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

int main(void)
{
	runT1Codecs();
	runT2EndToEndScan();
	runT3TimeoutRollback();
	assert(gMockRecursiveLockFaults == 0);
	assert(gLongestLog <= 254u);
	printf("PASS: W3b IOQcomWcn3990 (codecs + CE64/HTC/2-credit-flow/WMI-TLV/2.4G+5G-scan/dedup/rollback, longest_log=%zu/254)\n",
	    gLongestLog);
	return 0;
}
"""

def build_and_run(wcn_cpp_override=None):
    with tempfile.TemporaryDirectory(prefix="sweet_w3b_test_") as td:
        td_path = Path(td)
        inc_dir = td_path / "inc"
        for rel, content in MOCK_HEADERS.items():
            p = inc_dir / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(content)

        # Copy arm headers & sources into temp dir so relative includes work & we can mutate safely
        src_dir = td_path / "arm"
        src_dir.mkdir(parents=True, exist_ok=True)
        for name in ("IOQcomQRTR.h", "IOQcomQRTR.cpp", "IOQcomQMI.h", "IOQcomQMI.cpp",
                     "IOQcomICNSS.h", "IOQcomICNSS.cpp", "IOQcomServiceReady.h",
                     "IOQcomWcn3990.h", "IOQcomWcn3990.cpp"):
            src = arm_dir / name
            dst = src_dir / name
            if name == "IOQcomWcn3990.cpp" and wcn_cpp_override is not None:
                dst.write_text(wcn_cpp_override)
            else:
                dst.write_text(src.read_text())

        # Create relative path ../../../bsd/dev/sweet_log_level.h from td/arm/ -> td/bsd/dev?
        # IOQcomICNSS.cpp does #include "../../../bsd/dev/sweet_log_level.h"
        # Put sources at td/dxb/xnu/iokit/Kernel/arm/ so ../../../bsd/dev/ resolves to td/dxb/xnu/bsd/dev/!
        deep_arm = td_path / "dxb/xnu/iokit/Kernel/arm"
        deep_bsd = td_path / "dxb/xnu/bsd/dev"
        deep_arm.mkdir(parents=True, exist_ok=True)
        deep_bsd.mkdir(parents=True, exist_ok=True)
        (deep_bsd / "sweet_log_level.h").write_text(MOCK_HEADERS["bsd/dev/sweet_log_level.h"])
        for f in src_dir.iterdir():
            (deep_arm / f.name).write_text(f.read_text())

        harness_path = td_path / "harness.cpp"
        harness_path.write_text(HARNESS_CPP)
        exe = td_path / "test_w3b"

        cmd = [
            "clang++", "-std=c++17", "-g", "-O1",
            "-Wall", "-Wextra", "-Werror", "-Wimplicit-int-conversion",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            "-DARM64_BOARD_CONFIG_MH2LM=1",
            "-DSWEET_QRTR_HOST_TEST=1",
            "-DSWEET_ICNSS_HOST_TEST=1",
            "-DSWEET_WCN3990_HOST_TEST=1",
            f"-I{inc_dir}", f"-I{deep_arm}",
            str(deep_arm / "IOQcomQRTR.cpp"),
            str(deep_arm / "IOQcomQMI.cpp"),
            str(deep_arm / "IOQcomICNSS.cpp"),
            str(deep_arm / "IOQcomWcn3990.cpp"),
            str(harness_path),
            "-o", str(exe),
        ]
        cp = subprocess.run(cmd, capture_output=True, text=True)
        if cp.returncode != 0:
            return False, f"COMPILE_FAIL:\n{cp.stdout}\n{cp.stderr}"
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
     "pkt[1] = (eid == fWmiEid && fHtcCredits > 0u) ? kWcnHtcFlagNeedCreditUpdate : 0u;",
     "pkt[1] = 0u;"),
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
]

killed = 0
for name, old, new in MUTATIONS:
    assert old in wcn_cpp, f"Mutation target not found for {name}"
    mutated = wcn_cpp.replace(old, new, 1)
    assert mutated != wcn_cpp
    mok, mout = build_and_run(mutated)
    if mok:
        print(f"FAIL: Mutation {name} SURVIVED!\n{mout}")
        sys.exit(1)
    killed += 1

print(f"PASS: W3b mutation tests ({killed}/{len(MUTATIONS)} killed)")
