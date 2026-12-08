#!/usr/bin/env python3
"""S3 + S4 host test: IOQcomSMMU controlled hardware programming of free CB4 &
SMR[6..7] for QUPv3_2 (0x07b6 / 0x07a3) with IOQcomIommuDomain 4K Stage-1 page
tables, coherent 4K DMA buffer allocation/mapping, ARM SMMU-500 programming order
(CBA2R->CBAR->TTBCR2->TTBCR->TTBR0->MAIR->SCTLR->TLBIASID/TLBSYNC, S2CR before
SMR VALID, SMR=0 before S2CR=0), absolute ABL CB0..CB3 & SMR[0..5] write refusal,
zero DMA/page-table leaks, <= 254 B log rows, and 6/6 mutations killed.

Usage: test-mh2lm-s3-s4-smmu-bind.py EXTRACTED_XNU
"""
from pathlib import Path
import os, re, subprocess, sys, tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

root = Path(sys.argv[1]).resolve()
dom_h = (root / 'iokit/Kernel/arm/IOQcomIommuDomain.h').read_text()
dom_cpp = (root / 'iokit/Kernel/arm/IOQcomIommuDomain.cpp').read_text()
smmu_h = (root / 'iokit/Kernel/arm/IOQcomSMMU.h').read_text()
smmu_cpp = (root / 'iokit/Kernel/arm/IOQcomSMMU.cpp').read_text()
board_c = (root / 'bsd/dev/sweet_board.c').read_text()

assert 'sweet_smmu_verify_s3_s4()' in board_c
assert board_c.index('sweet_qup2_probe_clocked()') < board_c.index('sweet_smmu_verify_s3_s4()')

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

def run_test(tu_smmu, label, expect_pass=True):
    tu = strip_includes(tu_smmu)
    tu = replace_fn(tu, 'smmuRead32', 'return hwRead(base, off);')
    tu = replace_fn(tu, 'smmuWrite32', 'hwWrite(base, off, v);')
    tu = replace_fn(tu, 'smmuRead64', 'return hwRead64(base, off);')
    tu = replace_fn(tu, 'smmuWrite64', 'hwWrite64(base, off, v);')
    tu = replace_fn(tu, 'smmuCleanRange', '(void)va; (void)len; gCleans++;')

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
enum : unsigned long {
    kIOPMPowerStateVersion1=1, kIOPMPowerOn=0x00000002, kIOPMDeviceUsable=0x00008000, kIOPMAckImplied=0
};
enum : unsigned {
    kIODirectionInOut=3, kIOMemoryPhysicallyContiguous=0x10,
    kIOMemoryMapperNone=0x20, kIOMapWriteCombineCache=0x40
};
static void *kernel_task = (void *)0x1;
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
static void delay(unsigned) {}
static size_t gHeapAllocs = 0, gHeapFrees = 0, gBmdAllocs = 0, gBmdFrees = 0, gCleans = 0;
static uint64_t gNextDmaPa = 0x88000000ULL;
static void *IOMalloc(size_t sz) { gHeapAllocs++; return std::malloc(sz); }
static void IOFree(void *p, size_t) { if (p) { gHeapFrees++; std::free(p); } }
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

class IOBufferMemoryDescriptor {
    void *mem_;
    size_t len_;
    uint64_t pa_;
    bool prepared_ = false;
public:
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(void *, unsigned, mach_vm_size_t sz, uint64_t mask) {
        assert(mask == 0xffffffffULL);
        auto *d = new IOBufferMemoryDescriptor();
        d->mem_ = std::aligned_alloc(4096, sz);
        assert(d->mem_);
        d->len_ = sz;
        d->pa_ = gNextDmaPa;
        gNextDmaPa += ((sz + 4095) & ~size_t(4095));
        gBmdAllocs++;
        return d;
    }
    void *getBytesNoCopy() { return mem_; }
    size_t getLength() { return len_; }
    IOReturn prepare(unsigned) { prepared_ = true; return kIOReturnSuccess; }
    IOReturn complete(unsigned) { assert(prepared_); prepared_ = false; return kIOReturnSuccess; }
    IOPhysicalAddress getPhysicalSegment(size_t, IOByteCount *seg, unsigned) { *seg = len_; return pa_; }
    void release() { assert(!prepared_); std::free(mem_); gBmdFrees++; delete this; }
};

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
    IOReturn registerPowerDriver(IOService *, IOPMPowerState *, unsigned long) { pmReg = true; return kIOReturnSuccess; }
    void PMstop() { pmInited = false; pmJoined = false; pmReg = false; pmParent = nullptr; }
    virtual IOReturn setPowerState(unsigned long, IOService *) { return kIOPMAckImplied; }
    virtual IOReturn powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
    virtual IOReturn powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
};
IOService *IOService::sPlatform = nullptr;
IOService *IOService::sRootDomain = nullptr;
IOService *IOService::sMatchedDriver = nullptr;
#define OSTypeAlloc(T) (new T())

static std::map<uint64_t, uint32_t> gRegs;
static std::vector<std::pair<uint64_t, uint32_t>> gWrites;
static bool gForceTlbHang = false;
static bool gInjectCbFault = false;
static uint32_t gStaleCbFsr = 0u;
static bool gCbResumeHit = false;

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t size, unsigned int) {
    /* CRITICAL HARDWARE ISOLATION: ABL CB0..CB3 (0x15080000..0x15083fff) MUST NEVER BE MAPPED! */
    assert(!(phys >= 0x15080000u && phys < 0x15084000u));
    (void)size;
    return phys;
}
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t) {}
extern "C" void flush_dcache(vm_offset_t, unsigned, int) {}

static uint32_t hwRead(vm_offset_t base, uint32_t off) {
    uint64_t pa = (uint64_t)base + off;
    if ((off == 0x7f4u) && base >= 0x15084000u) {
        return gForceTlbHang ? 1u : 0u;
    }
    if ((off == 0x58u) && base >= 0x15084000u) {
        if (gInjectCbFault) return 0x40000002u; /* simulated TF */
        return gStaleCbFsr;
    }
    auto it = gRegs.find(pa);
    return it == gRegs.end() ? 0u : it->second;
}

static uint64_t hwRead64(vm_offset_t base, uint32_t off) {
    assert((off & 7u) == 0u);
    return ((uint64_t)hwRead(base, off + 4u) << 32) | (uint64_t)hwRead(base, off);
}

static void hwWrite(vm_offset_t base, uint32_t off, uint32_t val) {
    uint64_t pa = (uint64_t)base + off;
    /* CRITICAL HARDWARE ISOLATION: NEVER write sCR0, ABL SMR[0..5], ABL S2CR[0..5], ABL CBAR/CBA2R[0..3], or CB0..CB3! */
    assert(pa != 0x15000000u);
    assert(!(pa >= 0x15000800u && pa < 0x15000818u));
    assert(!(pa >= 0x15000c00u && pa < 0x15000c18u));
    assert(!(pa >= 0x15001000u && pa < 0x15001010u));
    assert(!(pa >= 0x15001800u && pa < 0x15001810u));
    assert(!(pa >= 0x15080000u && pa < 0x15084000u));
    gWrites.push_back({pa, val});
    if (base >= 0x15084000u && off == 0x58u) {
        /* W1C fault bits except SS (bit 30, cleared only by CB_RESUME). */
        gStaleCbFsr &= ~(val & 0x800001feu);
        return;
    }
    if (base >= 0x15084000u && off == 0x08u && (val & 1u)) {
        gCbResumeHit = true;
        gStaleCbFsr &= ~0x40000000u;
        return;
    }
    gRegs[pa] = val;
}

static void hwWrite64(vm_offset_t base, uint32_t off, uint64_t val) {
    assert((off & 7u) == 0u);
    hwWrite(base, off, (uint32_t)(val & 0xffffffffULL));
    hwWrite(base, off + 4u, (uint32_t)(val >> 32));
}
'''

    harness = r'''
void IOService::registerService(unsigned opts) {
    if (opts == kIOServiceSynchronous && objName == "apps-smmu") {
        auto *drv = new IOQcomSMMU();
        assert(drv->init());
        if (drv->start(this)) sMatchedDriver = drv;
        else drv->release();
    }
}

static void seed0207Silicon() {
    gRegs.clear();
    gWrites.clear();
    gForceTlbHang = false;
    gInjectCbFault = false;
    gRegs[0x15000000u] = 0x002b0406u;
    gRegs[0x15000020u] = 0x4c017e5eu;
    gRegs[0x15000024u] = 0x60000038u;
    gRegs[0x15000028u] = 0x00005555u;
    gRegs[0x15000048u] = 0x00000000u;
    auto setSmr = [](uint32_t idx, uint32_t sid, uint32_t mask, uint32_t cb) {
        gRegs[0x15000800u + idx * 4u] = 0x80000000u | (mask << 16) | sid;
        gRegs[0x15000c00u + idx * 4u] = cb;
    };
    setSmr(0, 0x06a0u, 0x0000u, 0);
    setSmr(1, 0x06c0u, 0x0000u, 0);
    setSmr(2, 0x0300u, 0x0000u, 1);
    setSmr(3, 0x0800u, 0x0420u, 2);
    setSmr(4, 0x0140u, 0x0000u, 3);
    setSmr(5, 0x0160u, 0x0000u, 3);
    for (uint32_t cb = 0; cb < 4u; ++cb) {
        gRegs[0x15001000u + cb * 4u] = 0x00010000u;
        gRegs[0x15001800u + cb * 4u] = 0x00000001u;
    }
}

int main() {
    IOService platform, rootDomain;
    platform.setName("IOPlatformExpert");
    rootDomain.setName("IOPMrootDomain");
    IOService::sPlatform = &platform;
    IOService::sRootDomain = &rootDomain;

    seed0207Silicon();
    gLogs.clear();
    assert(sweet_smmu_start() == 0);
    assert(gWrites.empty()); /* start() MUST remain 0-write! */
    IOQcomSMMU *ctrl = IOQcomSMMU::copyController();
    assert(ctrl != nullptr);

    /* T1: Full S3+S4 QUPv3_2 verification (CB4 + SMR[6..7] bind -> readback -> unbind) */
    IOQcomSmmuS3S4Report rep{};
    assert(ctrl->runS3S4Qup2Verification(&rep) == kIOReturnSuccess);
    assert(rep.passed && rep.ablIntact && rep.cb == 4u && rep.asid == 5u);
    assert(rep.smrGpi == 6u && rep.smrSe == 7u && rep.iova == 0x100000ULL);
    assert(rep.cbFsr == 0u && rep.gfsrBefore == 0u && rep.gfsrAfter == 0u);
    assert((rep.sctlrReadback & 1u) == 1u && (rep.ttbr0Readback >> 48) == 5u);
    assert(gBmdAllocs == gBmdFrees && gBmdAllocs > 0u);
    assert(gHeapAllocs == gHeapFrees);

    /* Verify exact ARM SMMU-500 programming order in recorded writes:
     * 1) TTBCR2 (0x15084010) & TTBCR (0x15084030) BEFORE TTBR0 (0x15084020)
     * 2) S2CR[6] (0x15000c18) BEFORE SMR[6] (0x15000818)
     * 3) On unbind: SMR[6]=0 BEFORE S2CR[6]=0 */
    auto findFirst = [](uint64_t pa) -> int {
        for (size_t i = 0; i < gWrites.size(); ++i) if (gWrites[i].first == pa) return (int)i;
        return -1;
    };
    auto findLast = [](uint64_t pa) -> int {
        for (int i = (int)gWrites.size() - 1; i >= 0; --i) if (gWrites[i].first == pa) return i;
        return -1;
    };
    int idxTcr2 = findFirst(0x15084010u);
    int idxTcr  = findFirst(0x15084030u);
    int idxTtbr = findFirst(0x15084020u);
    assert(idxTcr2 >= 0 && idxTcr >= 0 && idxTtbr >= 0);
    assert(idxTcr2 < idxTtbr && idxTcr < idxTtbr);

    int idxS2cr6Bind = findFirst(0x15000c18u);
    int idxSmr6Bind  = findFirst(0x15000818u);
    assert(idxS2cr6Bind >= 0 && idxSmr6Bind >= 0 && idxS2cr6Bind < idxSmr6Bind);

    int idxSmr6Unbind  = findLast(0x15000818u);
    int idxS2cr6Unbind = findLast(0x15000c18u);
    assert(idxSmr6Unbind > idxSmr6Bind && idxSmr6Unbind < idxS2cr6Unbind);

    /* Post-unbind: CB4 SCTLR/CBA2R and SMR[6..7] cleared in hardware & free in ledger */
    assert(gRegs[0x15000818u] == 0u && gRegs[0x1500081cu] == 0u);
    assert(gRegs[0x15001810u] == 0u && gRegs[0x15084000u] == 0u);
    IOQcomSmmuSnapshot snap{};
    assert(ctrl->copySnapshot(&snap) == kIOReturnSuccess);
    assert(snap.reservedSmrCount == 6u && snap.freeSmrCount == 88u);
    assert(snap.reservedCbCount == 4u && snap.freeCbCount == 52u);

    /* T2: Refusal checks — cannot program firmware CB2 or SMR3, cannot unprogram CB while SMR active, cannot release programmed CB/SMR */
    IOQcomIommuContextRegs dummyRegs{};
    dummyRegs.ttbr0 = (5ULL << 48) | 0x88000000ULL;
    dummyRegs.sctlr = 1u;
    assert(ctrl->programContextBank(2u, 1u, dummyRegs) == kIOReturnNotPermitted);
    assert(ctrl->programSmr(3u, 1u) == kIOReturnNotPermitted);

    uint32_t cb = 0, smr = 0; uint64_t cbTok = 0, smrTok = 0;
    assert(ctrl->allocateContextBank("t2", &cb, &cbTok) == kIOReturnSuccess && cb == 4u);
    assert(ctrl->allocateSmr(0x07b6u, 0u, cb, cbTok, "t2s", &smr, &smrTok) == kIOReturnSuccess && smr == 6u);
    /* Cannot program SMR before CB is programmed */
    assert(ctrl->programSmr(smr, smrTok) == kIOReturnNotReady);
    assert(ctrl->programContextBank(cb, cbTok, dummyRegs) == kIOReturnSuccess);
    assert(ctrl->programSmr(smr, smrTok) == kIOReturnSuccess);
    /* Cannot release programmed SMR or unprogram CB while SMR is active */
    assert(ctrl->releaseSmr(smr, smrTok) == kIOReturnBusy);
    assert(ctrl->unprogramContextBank(cb, cbTok) == kIOReturnBusy);
    assert(ctrl->unprogramSmr(smr, smrTok) == kIOReturnSuccess);
    assert(ctrl->releaseContextBank(cb, cbTok) == kIOReturnBusy); /* still hwProgrammed & smrRefCount=1 */
    assert(ctrl->releaseSmr(smr, smrTok) == kIOReturnSuccess);
    assert(ctrl->releaseContextBank(cb, cbTok) == kIOReturnBusy); /* still hwProgrammed */
    assert(ctrl->unprogramContextBank(cb, cbTok) == kIOReturnSuccess);
    assert(ctrl->releaseContextBank(cb, cbTok) == kIOReturnSuccess);

    /* T3: TLB sync timeout fails programContextBank cleanly and restores CB registers to 0 */
    gForceTlbHang = true;
    assert(ctrl->allocateContextBank("tlb", &cb, &cbTok) == kIOReturnSuccess);
    assert(ctrl->programContextBank(cb, cbTok, dummyRegs) == kIOReturnTimeout);
    assert(gRegs[0x15084000u] == 0u && gRegs[0x15001010u] == 0u);
    assert(ctrl->releaseContextBank(cb, cbTok) == kIOReturnSuccess);
    gForceTlbHang = false;

    /* T4: CB fault detection fails BOTH programContextBank() directly AND S3+S4 verification without leaks;
     * ablIntact MUST still report true when ABL slots are untouched during early CB failure. */
    gInjectCbFault = true;
    assert(ctrl->allocateContextBank("fault-cb", &cb, &cbTok) == kIOReturnSuccess);
    assert(ctrl->programContextBank(cb, cbTok, dummyRegs) == kIOReturnIOError);
    assert(ctrl->releaseContextBank(cb, cbTok) == kIOReturnSuccess);
    assert(ctrl->runS3S4Qup2Verification(&rep) != kIOReturnSuccess);
    assert(!rep.passed && rep.ablIntact && gBmdAllocs == gBmdFrees && gHeapAllocs == gHeapFrees);
    gInjectCbFault = false;

    /* T5: Stale arrival CB_FSR with non-fault RES0 bits + FSR_SS|FSR_TF clears via W1C + CB_RESUME */
    gStaleCbFsr = 0x40001002u; /* SS | non-fault bit 12 | TF */
    gCbResumeHit = false;
    assert(ctrl->runS3S4Qup2Verification(&rep) == kIOReturnSuccess);
    assert(rep.passed && rep.ablIntact && gCbResumeHit && (gStaleCbFsr & 0xc00001feu) == 0u);
    gStaleCbFsr = 0u;

    /* Console row length budget (<= 254 bytes) */
    for (const auto &row : gLogs) {
        size_t len = row.size();
        if (len && row.back() == '\n') len--;
        assert(len <= 254u);
    }

    ctrl->release();
    IOService::sMatchedDriver->willTerminate(&platform, 0);
    IOService::sMatchedDriver->stop(&platform);
    IOService::sMatchedDriver->release();
    IOService::sMatchedDriver = nullptr;

    std::printf("PASS: S3+S4 IOQcomSMMU (%s)\n", "''' + label + r'''");
    return 0;
}
'''

    with tempfile.TemporaryDirectory(prefix='mh2lm-s3s4-') as d:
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

run_test(smmu_cpp, 'baseline-T1-T4', expect_pass=True)

mutations = [
    ('M1_ttbr0_before_ttbcr',
     'writeCb32Locked(cb, kIOQcomSmmuCbTtbcr2, regs.tcr2);\n\twriteCb32Locked(cb, kIOQcomSmmuCbTtbcr, regs.tcr);\n\twriteCb64Locked(cb, kIOQcomSmmuCbTtbr0, regs.ttbr0);',
     'writeCb64Locked(cb, kIOQcomSmmuCbTtbr0, regs.ttbr0);\n\twriteCb32Locked(cb, kIOQcomSmmuCbTtbcr2, regs.tcr2);\n\twriteCb32Locked(cb, kIOQcomSmmuCbTtbcr, regs.tcr);'),
    ('M2_smr_before_s2cr_bind',
     'writeGrSmrOrS2crLocked(smr, kIOQcomSmmuGr0S2crBase + smr * 4u, s2crVal);\n\twriteGrSmrOrS2crLocked(smr, kIOQcomSmmuGr0SmrBase + smr * 4u, smrVal);',
     'writeGrSmrOrS2crLocked(smr, kIOQcomSmmuGr0SmrBase + smr * 4u, smrVal);\n\twriteGrSmrOrS2crLocked(smr, kIOQcomSmmuGr0S2crBase + smr * 4u, s2crVal);'),
    ('M3_s2cr_before_smr_unbind',
     'writeGrSmrOrS2crLocked(smr, kIOQcomSmmuGr0SmrBase + smr * 4u, 0u);\n\tuint32_t rbSmr = readRegister(kIOQcomSmmuGr0SmrBase + smr * 4u);\n\tif ((rbSmr & kIOQcomSmmuSmrValid) != 0u) {\n\t\tSWEET_LOG_WARN(\n\t\t    "SWEET SMMU: planID=S3S4 phase=unbind-diag kind=smr smr=%u val=%#x\\n",\n\t\t    smr, rbSmr);\n\t}\n\twriteGrSmrOrS2crLocked(smr, kIOQcomSmmuGr0S2crBase + smr * 4u, 0u);',
     'writeGrSmrOrS2crLocked(smr, kIOQcomSmmuGr0S2crBase + smr * 4u, 0u);\n\twriteGrSmrOrS2crLocked(smr, kIOQcomSmmuGr0SmrBase + smr * 4u, 0u);\n\tuint32_t rbSmr = readRegister(kIOQcomSmmuGr0SmrBase + smr * 4u);'),
    ('M4_allow_unprogram_cb_with_active_smr',
     'if (fCbSlots[cb].hwSmrRefCount != 0u)',
     'if (false && fCbSlots[cb].hwSmrRefCount != 0u)'),
    ('M5_ignore_tlb_sync_timeout',
     '(syncRc == kIOReturnSuccess) &&',
     'true &&'),
    ('M6_ignore_cb_fsr',
     '((rbFsr & kIOQcomSmmuFsrFaultMask) == 0u);',
     'true;'),
]
for mname, old, new in mutations:
    assert old in smmu_cpp, f'missing anchor for {mname}'
    run_test(smmu_cpp.replace(old, new, 1), mname, expect_pass=False)

print('ALL S3+S4 IOQcomSMMU tests + 6/6 mutations PASSED')
