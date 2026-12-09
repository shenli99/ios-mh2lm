#!/usr/bin/env python3
"""S1 host test: IOQcomSMMU single-writer framework (apps_smmu @ 0x15000000),
0-write arrival snapshot, permanent ABL/MDSS/USB CB0..CB3 & SMR[0..5] reservation,
free CB/SMR allocators with masked Stream-ID overlap rejection, fault diagnostics,
gIOPowerPlane attachment, <= 254 B log row budget, and 6/6 mutation kills.

Usage: test-mh2lm-s1-smmu.py EXTRACTED_XNU
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

root = Path(sys.argv[1]).resolve()
smmu_h = (root / 'iokit/Kernel/arm/IOQcomSMMU.h').read_text()
smmu_cpp = (root / 'iokit/Kernel/arm/IOQcomSMMU.cpp').read_text()
dom_h = (root / 'iokit/Kernel/arm/IOQcomIommuDomain.h').read_text()
dom_cpp = (root / 'iokit/Kernel/arm/IOQcomIommuDomain.cpp').read_text()
board_c = (root / 'bsd/dev/sweet_board.c').read_text()
files_arm64 = (root / 'iokit/conf/files.arm64').read_text()
cfg_tables = (root / 'iokit/KernelConfigTables.cpp').read_text()

# ---- Static S1 invariants ----
assert 'iokit/Kernel/arm/IOQcomSMMU.cpp' in files_arm64
assert "'IOClass'         = IOQcomSMMU;" in cfg_tables
assert "'IOProviderClass' = IOQcomSMMUDevice;" in cfg_tables
assert 'sweet_smmu_start()' in board_c
assert board_c.index('sweet_pdc_start()') < board_c.index('sweet_smmu_start()')
assert board_c.index('sweet_smmu_start()') < board_c.index('sweet_platform_probe_run()')
assert '*(const volatile uint32_t *)' in smmu_cpp

def strip_includes(txt):
    return re.sub(r'^#include .*$', '', txt, flags=re.M)

def replace_fn(txt, name, new_body):
    m = re.search(r'\n' + re.escape(name) + r'\([^)]*\)\n\{', txt)
    assert m, f'missing {name}'
    brace = m.end() - 1
    end, depth = brace + 1, 1
    while depth:
        depth += (txt[end] == '{') - (txt[end] == '}')
        end += 1
    return txt[:brace] + '{ ' + new_body + ' }' + txt[end:]

def build_and_run(tu_cpp, label, expect_pass=True):
    tu = strip_includes(tu_cpp)
    tu = replace_fn(tu, 'smmuRead32', 'return hwRead(base, off);')
    tu = replace_fn(tu, 'smmuWrite32', '(void)base; (void)off; (void)v; assert(false && "S1 test must perform 0 MMIO writes");')
    tu = replace_fn(tu, 'smmuRead64', 'return ((uint64_t)hwRead(base, off + 4u) << 32) | (uint64_t)hwRead(base, off);')
    tu = replace_fn(tu, 'smmuWrite64', '(void)base; (void)off; (void)v; assert(false && "S1 test must perform 0 MMIO writes");')
    tu = replace_fn(tu, 'smmuCleanRange', '(void)va; (void)len;')

    prelude = r'''
#include <atomic>
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#define ARM64_BOARD_CONFIG_MH2LM 1
#define PAGE_MASK 0x3fffu
#define trunc_page(x) ((x)&~uintptr_t(PAGE_MASK))
#define round_page(x) (((x)+PAGE_MASK)&~uintptr_t(PAGE_MASK))
#define VM_WIMG_IO 7u
using vm_offset_t = uintptr_t;
using vm_size_t = size_t;
using mach_vm_size_t = size_t;
using IOByteCount = size_t;
using IOPhysicalAddress = uint64_t;
using IOReturn = int;
using IOOptionBits = unsigned;
using IOPMPowerFlags = unsigned long;
static constexpr int kIOReturnSuccess=0, kIOReturnNotReady=1, kIOReturnNotPermitted=2,
    kIOReturnIOError=3, kIOReturnBadArgument=4, kIOReturnNoMemory=5, kIOReturnBusy=6,
    kIOReturnNotFound=7, kIOReturnUnsupported=8, kIOReturnNoResources=9, kIOReturnTimeout=10;
enum : unsigned {
    kIODirectionInOut=3, kIOMemoryPhysicallyContiguous=0x10,
    kIOMemoryMapperNone=0x20, kIOMapWriteCombineCache=0x40
};
static void *kernel_task = (void *)0x1;
static void *IOMalloc(size_t sz) { return std::malloc(sz); }
static void IOFree(void *p, size_t) { std::free(p); }
static void delay(unsigned) {}
extern "C" void flush_dcache(vm_offset_t, unsigned, int) {}
class IOBufferMemoryDescriptor {
public:
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(void *, unsigned, mach_vm_size_t, uint64_t) { return nullptr; }
    void *getBytesNoCopy() { return nullptr; }
    size_t getLength() { return 0; }
    IOReturn prepare(unsigned) { return kIOReturnNoMemory; }
    IOReturn complete(unsigned) { return kIOReturnSuccess; }
    IOPhysicalAddress getPhysicalSegment(size_t, IOByteCount *, unsigned) { return 0; }
    void release() { delete this; }
};
enum : unsigned long {
    kIOPMPowerStateVersion1=1, kIOPMPowerOn=0x00000002, kIOPMDeviceUsable=0x00008000, kIOPMAckImplied=0
};
struct IOPMPowerState {
    unsigned long version;
    IOPMPowerFlags capabilityFlags, outputPowerCharacter, inputPowerRequirement;
    unsigned long staticPower, stateOrder, powerToAttain, timeToAttain, settleUpTime, timeToLower, settleDownTime, powerDomainBudget;
};
#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, base)
#define APPLE_KEXT_OVERRIDE override
using IOLock = std::mutex;
static IOLock *IOLockAlloc() { return new IOLock; }
static void IOLockFree(IOLock *p) { delete p; }
static void IOLockLock(IOLock *p) { p->lock(); }
static void IOLockUnlock(IOLock *p) { p->unlock(); }
using IOSimpleLock = std::mutex;
using IOInterruptState = bool;
static IOSimpleLock *IOSimpleLockAlloc() { return new IOSimpleLock; }
static void IOSimpleLockFree(IOSimpleLock *p) { delete p; }
static IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *p) { p->lock(); return false; }
static void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *p, IOInterruptState) { p->unlock(); }
static std::vector<std::string> gLogs;
static void IOLog(const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    gLogs.emplace_back(buf);
}
#define SWEET_LOG_INFO(...) IOLog("[INFO] " __VA_ARGS__)
#define SWEET_LOG_WARN(...) IOLog("[WARN] " __VA_ARGS__)
#define SWEET_LOG_ERROR(...) IOLog("[ERROR] " __VA_ARGS__)
#define SWEET_LOG_DEBUG(...) IOLog("[DEBUG] " __VA_ARGS__)

struct IORegistryPlane {};
static IORegistryPlane gPlaneObj;
static const IORegistryPlane *gIOPowerPlane = &gPlaneObj;
struct OSDictionary {};
struct OSObject {
    std::atomic<int> refs{1};
    std::string objName;
    virtual ~OSObject() = default;
    virtual void free() { delete this; }
    void retain() { refs.fetch_add(1); }
    void release() { if (refs.fetch_sub(1) == 1) free(); }
    const char *getName() const { return objName.c_str(); }
    void setName(const char *n) { objName = n ? n : ""; }
};
struct IORegistryEntry : OSObject {
    IORegistryEntry *pmParent = nullptr;
    IORegistryEntry *getParentEntry(const IORegistryPlane *) const { return pmParent; }
};
enum { kIOServiceSynchronous = 1 };
struct IOService : IORegistryEntry {
    static IOService *sPlatform;
    static IOService *sRootDomain;
    static IOService *sMatchedDriver;
    static bool sFailRegisterPowerDriver;
    bool pmInited = false, pmJoined = false, pmReg = false;
    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual bool start(IOService *) { return true; }
    virtual bool willTerminate(IOService *, IOOptionBits) { return true; }
    virtual void stop(IOService *) {}
    bool attach(IOService *) { return true; }
    void registerService(unsigned = 0);
    static IOService *getPlatform() { return sPlatform; }
    static IOService *getPMRootDomain() { return sRootDomain; }
    void PMinit() { pmInited = true; }
    void joinPMtree(IOService *child) { child->pmJoined = true; child->pmParent = this; }
    IOReturn registerPowerDriver(IOService *, IOPMPowerState *, unsigned long) {
        if (sFailRegisterPowerDriver) return kIOReturnError;
        pmReg = true;
        return kIOReturnSuccess;
    }
    void PMstop() { pmInited = false; pmJoined = false; pmReg = false; pmParent = nullptr; }
    virtual IOReturn setPowerState(unsigned long, IOService *) { return kIOPMAckImplied; }
    virtual IOReturn powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
    virtual IOReturn powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
    static constexpr int kIOReturnError = -1;
};
IOService *IOService::sPlatform = nullptr;
IOService *IOService::sRootDomain = nullptr;
IOService *IOService::sMatchedDriver = nullptr;
bool IOService::sFailRegisterPowerDriver = false;
#define OSTypeAlloc(T) (new T())

static std::map<uint32_t, uint32_t> gRegs;
static uint32_t gReadCount = 0;
static uint32_t gMapCount = 0;
static uint32_t gUnmapCount = 0;
static bool gFailMap = false;

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned int) {
    if (gFailMap) return 0;
    assert(phys == 0x15000000u && size == 0x2000u);
    gMapCount++;
    return 0x15000000u;
}
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t) { gUnmapCount++; }
static uint32_t hwRead(vm_offset_t base, uint32_t off) {
    assert(base == 0x15000000u);
    assert(off < 0x2000u && (off & 3u) == 0u);
    gReadCount++;
    auto it = gRegs.find(off);
    return it == gRegs.end() ? 0u : it->second;
}
'''

    harness = r'''
void IOService::registerService(unsigned opts) {
    if (opts == kIOServiceSynchronous && objName == "apps-smmu") {
        auto *drv = new IOQcomSMMU();
        assert(drv->init());
        if (drv->start(this)) {
            sMatchedDriver = drv;
        } else {
            drv->release();
        }
    }
}

static void seedReal0207Silicon(bool extraCbar5 = false) {
    gRegs.clear();
    gReadCount = 0;
    /* Exact 0207 mh2lm real-silicon apps_smmu values (sweetlog-0207-0.bin L642..645). */
    gRegs[0x0000u] = 0x002b0406u; /* sCR0: CLIENTPD=0, USFCFG=1 */
    gRegs[0x0020u] = 0x4c017e5eu; /* ID0: 94 SMR */
    gRegs[0x0024u] = 0x60000038u; /* ID1: 56 CB, 4K page, NUMPAGENDXB=6 -> 0x80000 */
    gRegs[0x0028u] = 0x00005555u; /* ID2: 48-bit IAS/OAS/UBS */
    gRegs[0x0048u] = 0x00000000u; /* sGFSR */
    gRegs[0x0050u] = 0x00000000u; /* sGFSYNR0 */
    gRegs[0x0054u] = 0x00000000u; /* sGFSYNR1 */

    auto setSmr = [](uint32_t idx, uint32_t sid, uint32_t mask, uint32_t cb) {
        gRegs[0x0800u + idx * 4u] = 0x80000000u | ((mask & 0x7fffu) << 16) | (sid & 0x7fffu);
        gRegs[0x0c00u + idx * 4u] = cb & 0xffu; /* TYPE=0 TRANS */
    };
    setSmr(0, 0x06a0u, 0x0000u, 0);
    setSmr(1, 0x06c0u, 0x0000u, 0);
    setSmr(2, 0x0300u, 0x0000u, 1);
    setSmr(3, 0x0800u, 0x0420u, 2); /* MDSS display */
    setSmr(4, 0x0140u, 0x0000u, 3); /* USB0 */
    setSmr(5, 0x0160u, 0x0000u, 3); /* USB1 */

    for (uint32_t cb = 0; cb < 4u; ++cb) {
        gRegs[0x1000u + cb * 4u] = 0x00010000u; /* non-zero S1 CBAR */
        gRegs[0x1800u + cb * 4u] = 0x00000001u; /* VA64 */
    }
    if (extraCbar5) {
        gRegs[0x1000u + 5u * 4u] = 0x00010000u; /* unlinked non-zero CBAR[5] */
    }
}

static void stopMatched(IOService *prov) {
    if (IOService::sMatchedDriver) {
        IOService::sMatchedDriver->willTerminate(prov, 0);
        IOService::sMatchedDriver->stop(prov);
        IOService::sMatchedDriver->release();
        IOService::sMatchedDriver = nullptr;
    }
}

int main() {
    IOService platform, rootDomain;
    platform.setName("IOPlatformExpert");
    rootDomain.setName("IOPMrootDomain");
    IOService::sPlatform = &platform;
    IOService::sRootDomain = &rootDomain;

    /* T1: Real 0207 silicon arrival snapshot, 0 writes, Power Plane, singleton guard. */
    seedReal0207Silicon(false);
    gLogs.clear();
    assert(sweet_smmu_start() == 0);
    IOQcomSMMU *ctrl = IOQcomSMMU::copyController();
    assert(ctrl != nullptr);

    IOQcomSmmuSnapshot snap{};
    assert(ctrl->copySnapshot(&snap) == kIOReturnSuccess);
    assert(snap.ready && snap.basePa == 0x15000000u);
    assert(snap.numSmr == 94u && snap.numCb == 56u);
    assert(snap.pageSize == 4096u && snap.grHalfSize == 0x80000u);
    assert(snap.oasBits == 48u && snap.iasBits == 48u);
    assert(snap.scr0 == 0x2b0406u && snap.gfsr == 0u);
    assert(snap.reservedSmrCount == 6u && snap.allocatedSmrCount == 0u && snap.freeSmrCount == 88u);
    assert(snap.reservedCbCount == 4u && snap.allocatedCbCount == 0u && snap.freeCbCount == 52u);
    assert(snap.writeCount == 0u);

    /* Power plane check & OFF refusal */
    IOQcomSmmuPowerPlaneState pm{};
    assert(ctrl->copyPowerPlaneState(&pm) == kIOReturnSuccess);
    assert(pm.attachState == kIOQcomSmmuPmAttached && pm.registryConnected);
    assert(std::strcmp(pm.parentName, "IOPMrootDomain") == 0);
    assert(pm.currentState == 1u && !pm.offSupported);
    assert(ctrl->requestPowerPlaneTransition(0, &pm) == kIOReturnUnsupported);
    assert(pm.refusedTransitions == 1u && pm.currentState == 1u);
    assert(ctrl->requestPowerPlaneTransition(1, &pm) == kIOReturnSuccess);
    assert(pm.onCallbacks == 1u);

    /* Competing instance must be refused before mapping MMIO */
    uint32_t mapsBefore = gMapCount;
    auto *rival = new IOQcomSMMU();
    assert(rival->init());
    assert(!rival->start(&platform));
    rival->release();
    assert(gMapCount == mapsBefore);

    /* T2: Permanent ABL/MDSS/USB protection (CB0..CB3 & SMR[0..5]) */
    for (uint32_t cb = 0; cb < 4u; ++cb) {
        IOQcomSmmuCbInfo cbi{};
        assert(ctrl->queryContextBank(cb, &cbi) == kIOReturnSuccess);
        assert(cbi.state == kIOQcomSmmuSlotReserved && cbi.firmwareOwned);
        assert(ctrl->releaseContextBank(cb, 1) == kIOReturnNotPermitted);
    }
    for (uint32_t i = 0; i < 6u; ++i) {
        IOQcomSmmuSmrInfo si{};
        assert(ctrl->querySmr(i, &si) == kIOReturnSuccess);
        assert(si.state == kIOQcomSmmuSlotReserved && si.firmwareOwned);
        assert(ctrl->releaseSmr(i, 1) == kIOReturnNotPermitted);
    }

    /* Stream lookup confirms MDSS 0x800 & masked alias 0xc20 hit CB2; QUPv3_2 is unmapped */
    IOQcomSmmuStreamLookup lk{};
    assert(ctrl->lookupStream(0x0800u, &lk) == kIOReturnSuccess);
    assert(lk.found && lk.firmwareOwned && lk.smrIndex == 3u && lk.cb == 2u);
    assert(ctrl->lookupStream(0x0c20u, &lk) == kIOReturnSuccess);
    assert(lk.found && lk.firmwareOwned && lk.smrIndex == 3u && lk.cb == 2u);
    assert(ctrl->lookupStream(0x07a3u, &lk) == kIOReturnSuccess && !lk.found);
    assert(ctrl->lookupStream(0x07b6u, &lk) == kIOReturnSuccess && !lk.found);

    /* T3: Free CB & SMR allocator + overlap rejection + refcount guard + exhaustion */
    uint32_t cbQup = 0, smrSe = 0, smrGpi = 0;
    uint64_t tokCb = 0, tokSe = 0, tokGpi = 0;
    assert(ctrl->allocateContextBank("qup2", &cbQup, &tokCb) == kIOReturnSuccess);
    assert(cbQup == 4u && tokCb != 0u);

    /* Cannot bind onto reserved MDSS CB2 or with wrong token */
    uint32_t tmpSmr = 0; uint64_t tmpTok = 0;
    assert(ctrl->allocateSmr(0x07a3u, 0u, 2u, tokCb, "bad", &tmpSmr, &tmpTok) == kIOReturnNotPermitted);
    assert(ctrl->allocateSmr(0x07a3u, 0u, cbQup, tokCb + 99u, "bad", &tmpSmr, &tmpTok) == kIOReturnNotPermitted);

    /* Cannot overlap any firmware SMR (exact, masked MDSS alias, wildcard mask, USB0/1) */
    assert(ctrl->allocateSmr(0x0800u, 0u, cbQup, tokCb, "mdss-dup", &tmpSmr, &tmpTok) == kIOReturnNotPermitted);
    assert(ctrl->allocateSmr(0x0c20u, 0u, cbQup, tokCb, "mdss-alias", &tmpSmr, &tmpTok) == kIOReturnNotPermitted);
    assert(ctrl->allocateSmr(0x0000u, 0x7fffu, cbQup, tokCb, "wildcard", &tmpSmr, &tmpTok) == kIOReturnNotPermitted);
    assert(ctrl->allocateSmr(0x0140u, 0u, cbQup, tokCb, "usb0-dup", &tmpSmr, &tmpTok) == kIOReturnNotPermitted);
    assert(ctrl->allocateSmr(0x0160u, 0u, cbQup, tokCb, "usb1-dup", &tmpSmr, &tmpTok) == kIOReturnNotPermitted);

    /* Reject non-canonical (sid & mask != 0) and out-of-range SID */
    assert(ctrl->allocateSmr(0x07a3u, 0x3u, cbQup, tokCb, "non-canon", &tmpSmr, &tmpTok) == kIOReturnBadArgument);
    assert(ctrl->allocateSmr(0x8000u, 0u, cbQup, tokCb, "oob-sid", &tmpSmr, &tmpTok) == kIOReturnBadArgument);

    /* Valid QUPv3_2 SE17 (0x7a3) + GPI (0x7b6) allocations */
    assert(ctrl->allocateSmr(0x07a3u, 0u, cbQup, tokCb, "qup2-se", &smrSe, &tokSe) == kIOReturnSuccess);
    assert(smrSe == 6u && tokSe != 0u);
    assert(ctrl->allocateSmr(0x07b6u, 0u, cbQup, tokCb, "qup2-gpi", &smrGpi, &tokGpi) == kIOReturnSuccess);
    assert(smrGpi == 7u && tokGpi != 0u);

    /* Duplicate and masked overlap against HLOS SMRs refused with kIOReturnBusy */
    assert(ctrl->allocateSmr(0x07a3u, 0u, cbQup, tokCb, "dup", &tmpSmr, &tmpTok) == kIOReturnBusy);
    assert(ctrl->allocateSmr(0x07a0u, 0x3u, cbQup, tokCb, "mask-overlap", &tmpSmr, &tmpTok) == kIOReturnBusy);

    /* CB cannot be released while SMRs reference it */
    assert(ctrl->releaseContextBank(cbQup, tokCb) == kIOReturnBusy);
    assert(ctrl->releaseSmr(smrSe, tokSe + 1u) == kIOReturnNotPermitted);
    assert(ctrl->releaseSmr(smrSe, tokSe) == kIOReturnSuccess);
    assert(ctrl->releaseContextBank(cbQup, tokCb) == kIOReturnBusy);
    assert(ctrl->releaseSmr(smrGpi, tokGpi) == kIOReturnSuccess);
    assert(ctrl->releaseContextBank(cbQup, tokCb) == kIOReturnSuccess);

    /* Exhaust all 52 free CBs and 88 free SMRs */
    std::vector<std::pair<uint32_t, uint64_t>> cbs;
    for (uint32_t n = 0; n < 52u; ++n) {
        uint32_t c = 0; uint64_t t = 0;
        assert(ctrl->allocateContextBank("bulk", &c, &t) == kIOReturnSuccess);
        assert(c >= 4u && c < 56u);
        cbs.push_back({c, t});
    }
    uint32_t extraC = 0; uint64_t extraT = 0;
    assert(ctrl->allocateContextBank("overflow", &extraC, &extraT) == kIOReturnNoResources);

    std::vector<std::pair<uint32_t, uint64_t>> smrs;
    for (uint32_t n = 0; n < 88u; ++n) {
        uint32_t s = 0; uint64_t t = 0;
        uint32_t sid = 0x2000u + n; /* disjoint from all ABL SIDs */
        assert(ctrl->allocateSmr(sid, 0u, cbs[0].first, cbs[0].second, "bulk-s", &s, &t) == kIOReturnSuccess);
        assert(s >= 6u && s < 94u);
        smrs.push_back({s, t});
    }
    assert(ctrl->allocateSmr(0x3000u, 0u, cbs[0].first, cbs[0].second, "overflow", &extraC, &extraT) == kIOReturnNoResources);
    for (auto &p : smrs) assert(ctrl->releaseSmr(p.first, p.second) == kIOReturnSuccess);
    for (auto &p : cbs) assert(ctrl->releaseContextBank(p.first, p.second) == kIOReturnSuccess);

    /* T5: Live global fault read-only diagnostic (C++ & C facade) */
    gRegs[0x0048u] = 0x80000002u; /* USFCFG fault */
    gRegs[0x0050u] = 0x000007a3u;
    gRegs[0x0054u] = 0x12345678u;
    IOQcomSmmuFaultStatus fs{};
    assert(ctrl->queryGlobalFault(&fs) == kIOReturnSuccess);
    assert(fs.faultActive && !fs.clientPortDisabled && fs.unidentifiedFault);
    assert(fs.gfsr == 0x80000002u && fs.gfsynr0 == 0x7a3u && fs.gfsynr1 == 0x12345678u);
    uint32_t cScr0 = 0, cGfsr = 0, cSyn0 = 0, cSyn1 = 0;
    assert(sweet_smmu_query_fault(&cScr0, &cGfsr, &cSyn0, &cSyn1) == 0);
    assert(cScr0 == 0x2b0406u && cGfsr == 0x80000002u && cSyn0 == 0x7a3u && cSyn1 == 0x12345678u);

    /* Console row length budget (<= 254 bytes per row) */
    assert(!gLogs.empty());
    bool sawStart = false;
    for (const auto &row : gLogs) {
        size_t len = row.size();
        if (len && row.back() == '\n') len--;
        assert(len <= 254u);
        if (row.find("SWEET SMMU: planID=S1 phase=start result=0") != std::string::npos) {
            sawStart = true;
            assert(row.find("res-smr=6 free-smr=88 cb=56 res-cb=4 free-cb=52") != std::string::npos);
            assert(row.find("writes=0") != std::string::npos);
        }
    }
    assert(sawStart);

    ctrl->release();
    stopMatched(&platform);
    assert(IOQcomSMMU::copyController() == nullptr);

    /* T4: Defense-in-depth non-zero CBAR[5] is also reserved even with no SMR referencing CB5 */
    seedReal0207Silicon(true);
    assert(sweet_smmu_start() == 0);
    ctrl = IOQcomSMMU::copyController();
    assert(ctrl != nullptr);
    assert(ctrl->copySnapshot(&snap) == kIOReturnSuccess);
    assert(snap.reservedCbCount == 5u && snap.freeCbCount == 51u);
    uint32_t c1 = 0, c2 = 0; uint64_t t1 = 0, t2 = 0;
    assert(ctrl->allocateContextBank("a", &c1, &t1) == kIOReturnSuccess && c1 == 4u);
    assert(ctrl->allocateContextBank("b", &c2, &t2) == kIOReturnSuccess && c2 == 6u);
    assert(ctrl->releaseContextBank(5u, 1) == kIOReturnNotPermitted);
    ctrl->release();
    stopMatched(&platform);

    /* Bad geometry fails closed without leaving singleton set */
    seedReal0207Silicon(false);
    gRegs[0x0024u] = 0xe0000038u; /* 64K page unsupported */
    assert(sweet_smmu_start() == -1);
    assert(IOQcomSMMU::copyController() == nullptr);

    std::printf("PASS: IOQcomSMMU S1 (%s)\n", "''' + label + r'''");
    return 0;
}
'''

    with tempfile.TemporaryDirectory(prefix='mh2lm-s1-smmu-') as d:
        src = Path(d) / 'test.cpp'
        binp = Path(d) / 'test'
        src.write_text(prelude + strip_includes(dom_h) + '\n' + strip_includes(dom_cpp) + '\n' +
                       strip_includes(smmu_h) + '\n' + tu + '\n' + harness)
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-O1', '-g',
                        '-fsanitize=address,undefined', str(src), '-o', str(binp)], check=True)
        res = subprocess.run([str(binp)], env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'),
                             capture_output=True, text=True)
        if expect_pass:
            if res.returncode != 0:
                sys.stderr.write(res.stdout + res.stderr)
                raise AssertionError(f'{label} failed rc={res.returncode}')
            print(res.stdout.strip())
        else:
            assert res.returncode != 0, f'MUTATION SURVIVED: {label}'
            print(f'KILLED mutation: {label} (rc={res.returncode})')

build_and_run(smmu_cpp, 'baseline-T1-T6', expect_pass=True)

# ---- 6 targeted mutations (all must be killed) ----
mutations = [
    ('M1_skip_firmware_smr_reserve',
     'if ((smr & kIOQcomSmmuSmrValid) == 0u) continue;',
     'if ((smr & kIOQcomSmmuSmrValid) == 0u || i == 3u) continue;'),
    ('M2_skip_cbar_nz_reserve',
     'if (cbar != 0u && fCbSlots[k].state == kIOQcomSmmuSlotFree)',
     'if (false && cbar != 0u && fCbSlots[k].state == kIOQcomSmmuSlotFree)'),
    ('M3_allow_overlapping_sid',
     'if (streamsOverlap(sid, mask, fSmrSlots[i].sid, fSmrSlots[i].mask))',
     'if (sid == fSmrSlots[i].sid && mask == fSmrSlots[i].mask)'),
    ('M4_allow_release_busy_cb',
     'if (fCbSlots[cb].smrRefCount != 0u || fCbSlots[cb].hwProgrammed)',
     'if (false && fCbSlots[cb].smrRefCount != 0u)'),
    ('M5_allow_competing_instance',
     'bool taken = !smmuRegisterInstanceLocked(this, mapPa);',
     'bool taken = false;'),
    ('M6_allow_off_power_state',
     'if (powerStateOrdinal == kIOQcomSmmuPowerStateOff) {\n\t\tfPmRefusedTransitions++;\n\t\tfPmLastRefusal = kIOReturnUnsupported;\n\t\tIOLockUnlock(fPmLock);\n\t\treturn kIOReturnUnsupported;\n\t}',
     'if (powerStateOrdinal == kIOQcomSmmuPowerStateOff) { fPmCurrentState = 0; IOLockUnlock(fPmLock); return kIOPMAckImplied; }'),
]

for mname, old, new in mutations:
    assert old in smmu_cpp, f'mutation anchor missing for {mname}'
    build_and_run(smmu_cpp.replace(old, new, 1), mname, expect_pass=False)

print('ALL S1 IOQcomSMMU tests + 6/6 mutations PASSED')
