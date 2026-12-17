#!/usr/bin/env python3
"""Host ASan/UBSan + mutation test for GenericInterruptController::routeForTarget & E-core SPI spread."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

if len(sys.argv) != 2:
    sys.exit("Usage: test-mh2lm-gic-ecore-spread.py <path-to-dxb-xnu>")

xnu = Path(sys.argv[1]).resolve()
arm_dir = xnu / "iokit/Kernel/arm"
gic_h = (arm_dir / "GenericInterruptController.h").read_text()
gic_cpp = (arm_dir / "GenericInterruptController.cpp").read_text()
gic_pub_h = (xnu / "pexpert/pexpert/arm64/generic_interrupt_controller.h").read_text()
sweet_cpu = (arm_dir / "SweetCPU.cpp").read_text()

# 1. Static invariants
assert "void gic_enable_ecore_spread(void);" in gic_pub_h
assert "void gic_log_cpu_hits(const char *tag);" in gic_pub_h
assert "sweetgicspread" in gic_cpp
assert "IOSimpleLockLockDisableInterrupt(controllerLock)" in gic_cpp
assert "IOSimpleLockUnlockEnableInterrupt(controllerLock, istate)" in gic_cpp
pos_max = sweet_cpu.find("ml_set_max_cpus(")
pos_spread = sweet_cpu.find("gic_enable_ecore_spread()")
pos_psci = sweet_cpu.find("sweet_psci_probe_capabilities()")
assert 0 < pos_max < pos_spread < pos_psci, "gic_enable_ecore_spread must run after ml_set_max_cpus and before PSCI probe"
print("PASS: GIC E-core spread static invariants (boot order, IRQ-safe controllerLock, boot-arg sweetgicspread)")

# Extract exact pure functions + route/spread logic by compiling real GenericInterruptController.cpp against minimal stubs!
HARNESS = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstring>

#define SWEET 1
#define APPLE_KEXT_OVERRIDE override
#define OSDeclareDefaultStructors(cls)
#define OSDefineMetaClassAndStructors(cls, sup)

using IOReturn = int;
using vm_offset_t = uintptr_t;
using vm_size_t = size_t;
using IOInterruptVectorNumber = int;
using IOInterruptState = unsigned int;
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnBadArgument = -1;
constexpr IOReturn kIOReturnNoMemory = -2;
constexpr IOReturn kIOReturnNoResources = -3;
constexpr IOReturn kIOReturnNotReady = -4;
constexpr IOReturn kIOReturnNoInterrupt = -5;
constexpr IOReturn kIOReturnInvalid = -6;
constexpr int kIOInterruptTypeLevel = 0;
constexpr int kIOInterruptTypeEdge = 1;
constexpr unsigned int VM_WIMG_IO = 0;

static size_t gLongestLog = 0;
static void IOLog(const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0 && (size_t)n > gLongestLog) gLongestLog = (size_t)n;
    assert(n < 255);
}

struct IOSimpleLock { bool locked = false; };
struct IOLock {};
static IOSimpleLock *IOSimpleLockAlloc() { return new IOSimpleLock(); }
static void IOSimpleLockFree(IOSimpleLock *l) { delete l; }
static void IOSimpleLockLock(IOSimpleLock *l) { assert(!l->locked); l->locked = true; }
static void IOSimpleLockUnlock(IOSimpleLock *l) { assert(l->locked); l->locked = false; }
static IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) { assert(!l->locked); l->locked = true; return 1u; }
static void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState s) { assert(l->locked && s == 1u); l->locked = false; }
static IOLock *IOLockAlloc() { return new IOLock(); }
static void IOLockFree(IOLock *l) { delete l; }

struct thread_call { void (*fn)(void *, void *); void *p0; };
using thread_call_t = struct thread_call *;
using thread_call_param_t = void *;
using thread_call_func_t = void (*)(void *, void *);
static thread_call_t thread_call_allocate(thread_call_func_t fn, thread_call_param_t p0) {
    auto *c = new thread_call(); c->fn = fn; c->p0 = p0; return c;
}
static void thread_call_enter(thread_call_t c) { if (c && c->fn) c->fn(c->p0, nullptr); }
static void thread_call_cancel_wait(thread_call_t) {}
static void thread_call_free(thread_call_t c) { delete c; }

#define IONewZero(T, N) (new T[N]())
#define IODelete(P, T, N) (delete[] (P))

struct OSObject {
    int refs = 1;
    virtual ~OSObject() = default;
    void retain() { ++refs; }
    void release() { if (--refs == 0) delete this; }
};
struct OSSymbol : OSObject {
    static OSSymbol *withCStringNoCopy(const char *) { return new OSSymbol(); }
};
struct OSData : OSObject {
    uint8_t buf[32] = {};
    size_t len = 0;
    static OSData *withBytes(const void *b, size_t l) {
        auto *d = new OSData();
        d->len = l;
        memcpy(d->buf, b, l);
        return d;
    }
    size_t getLength() const { return len; }
    const void *getBytesNoCopy() const { return buf; }
};
struct OSArray : OSObject {
    OSObject *getObject(unsigned) const { return nullptr; }
};
#define OSDynamicCast(T, V) (static_cast<T *>(V))

static const char *gIOInterruptSpecifiersKey = "IOInterruptSpecifiers";
static const char *gIODTPlane = "IODeviceTree";

struct IORegistryEntry : OSObject {
    static IORegistryEntry *fromPath(const char *, const char *) { return nullptr; }
    OSObject *getProperty(const char *) const { return nullptr; }
    const char *getName() const { return "mock"; }
};

struct IOService : IORegistryEntry {
    virtual bool start(IOService *) { return true; }
    virtual void free() {}
    void registerService() {}
    static struct IOPlatformExpert *getPlatform() { return nullptr; }
};

struct IOPlatformExpert {
    IOReturn registerInterruptController(OSSymbol *, IOService *) { return kIOReturnSuccess; }
};

using IOInterruptHandler = void (*)(void *, void *, void *, int);
using IOInterruptAction = IOReturn (*)(void *, void *, IOService *, int);
#define OSMemberFunctionCast(T, O, F) ((T)nullptr)

struct IOInterruptVector {
    IOLock *interruptLock = nullptr;
    IOService *nub = nullptr;
    int source = 0;
    void *target = nullptr;
    IOInterruptHandler handler = nullptr;
    void *refCon = nullptr;
    uint8_t interruptRegistered = 0;
    uint8_t interruptDisabledSoft = 0;
    uint8_t interruptDisabledHard = 0;
    uint8_t interruptActive = 0;
};

class IOInterruptController : public IOService {
public:
    IOInterruptVector *vectors = nullptr;
    IOSimpleLock *controllerLock = nullptr;
    virtual IOReturn registerInterrupt(IOService *, int, void *, IOInterruptHandler, void *) { return kIOReturnSuccess; }
    virtual IOReturn disableInterrupt(IOService *, int) { return kIOReturnSuccess; }
    virtual IOReturn unregisterInterrupt(IOService *, int) { return kIOReturnSuccess; }
    virtual IOInterruptAction getInterruptHandlerAddress(void) { return nullptr; }
    virtual IOReturn handleInterrupt(void *, IOService *, int) { return kIOReturnSuccess; }
    virtual bool vectorCanBeShared(IOInterruptVectorNumber, IOInterruptVector *) { return true; }
    virtual void initVector(IOInterruptVectorNumber, IOInterruptVector *) {}
    virtual int getVectorType(IOInterruptVectorNumber, IOInterruptVector *) { return 0; }
    virtual void disableVectorHard(IOInterruptVectorNumber, IOInterruptVector *) {}
    virtual void enableVector(IOInterruptVectorNumber, IOInterruptVector *) {}
    virtual void causeVector(IOInterruptVectorNumber, IOInterruptVector *) {}
};

struct ml_topology_cpu_t {
    uint32_t cpu_id;
    uint32_t phys_id;
};
struct ml_topology_info_t {
    uint32_t num_cpus;
    ml_topology_cpu_t *cpus;
};

static ml_topology_cpu_t gFakeCpus[8] = {
    {0, 0x000}, {1, 0x100}, {2, 0x200}, {3, 0x300},
    {4, 0x400}, {5, 0x500}, {6, 0x600}, {7, 0x700},
};
static ml_topology_info_t gFakeTopo = { 8u, gFakeCpus };
static int gFakeCpuNum = 0;
static int gFakeSpreadBootArg = 1;

extern "C" {
const ml_topology_info_t *ml_get_topology_info(void) { return &gFakeTopo; }
int cpu_number(void) { return gFakeCpuNum; }
int PE_parse_boot_argn(const char *arg, void *buf, int len) {
    if (strcmp(arg, "sweetgicspread") == 0 && len == (int)sizeof(int)) {
        *(int *)buf = gFakeSpreadBootArg;
        return 1;
    }
    return 0;
}
vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int) { return 0; }
void ml_io_unmap(vm_offset_t, vm_size_t) {}
}

#include "generic_interrupt_controller.h"
#include "GenericInterruptController_testable.h"
#include "GenericInterruptController_testable.cpp"

alignas(64) static uint8_t gFakeGicd[0x10000];

static uint64_t readFakeRouter(int intid) {
    return *(volatile uint64_t *)(gFakeGicd + GICD_IROUTER + 8u * (uint32_t)intid);
}

static void dummyHandler(void *, void *, void *, int) {}

int main() {
    // 1. Pure helpers: affinityFromPhysId & clampEcoreCount
    assert(GenericInterruptController::affinityFromPhysId(0x000u) == 0x000ULL);
    assert(GenericInterruptController::affinityFromPhysId(0x100u) == 0x100ULL);
    assert(GenericInterruptController::affinityFromPhysId(0x200u) == 0x200ULL);
    assert(GenericInterruptController::affinityFromPhysId(0x300u) == 0x300ULL);
    assert(GenericInterruptController::affinityFromPhysId(0x80000300u) == 0x300ULL); /* Clears IRM bit 31 */
    assert(GenericInterruptController::clampEcoreCount(0u) == 1u);
    assert(GenericInterruptController::clampEcoreCount(1u) == 1u);
    assert(GenericInterruptController::clampEcoreCount(2u) == 2u);
    assert(GenericInterruptController::clampEcoreCount(4u) == 4u);
    assert(GenericInterruptController::clampEcoreCount(8u) == 4u);

    // 2. Pre-SMP boot safety + post-SMP E-core spread + dispatch per-CPU hit tracking
    {
        memset(gFakeGicd, 0, sizeof(gFakeGicd));
        *(uint32_t *)(gFakeGicd + GICD_TYPER) = 15u; /* 512 lines -> maxIntID = 511 */
        gFakeSpreadBootArg = 1;
        gFakeTopo.num_cpus = 8u;

        auto *gic = new GenericInterruptController();
        assert(gic->testInitWithFakeGicd((vm_offset_t)gFakeGicd));

        /* Route translation check */
        assert(gic->testRouteForTarget(0u) == 0x000ULL);
        assert(gic->testRouteForTarget(1u) == 0x100ULL);
        assert(gic->testRouteForTarget(2u) == 0x200ULL);
        assert(gic->testRouteForTarget(3u) == 0x300ULL);
        assert(gic->testRouteForTarget(4u) == 0x400ULL);
        assert(gic->testRouteForTarget(8u) == 0x000ULL); /* Out-of-range safe fallback to cpu0 */

        /* Register 8 early SPIs BEFORE SMP is online -> ALL must stay on cpu0 (0x000)! */
        const int earlyIntids[8] = { 40, 41, 42, 43, 100, 101, 200, 201 };
        for (int id : earlyIntids) {
            gic->testRegisterFakeSpi(id, dummyHandler);
            assert(readFakeRouter(id) == 0x000ULL);
            assert(gic->targetCpuForIntid(id) == 0u);
        }
        /* Unregistered SPI 300 gets sentinel route 0xDEAD -> must remain untouched */
        *(uint64_t *)(gFakeGicd + GICD_IROUTER + 8u * 300u) = 0xDEADULL;

        /* Now SMP finishes -> enableEcoreSpread() re-routes all 8 registered SPIs across cpu0..3! */
        gic->enableEcoreSpread();
        uint32_t counts[4] = {};
        for (int id : earlyIntids) {
            uint32_t tgt = gic->targetCpuForIntid(id);
            assert(tgt < 4u); /* Strictly Silver E-cores 0..3, never Gold/Prime 4..7 */
            assert(readFakeRouter(id) == (uint64_t)(tgt << 8));
            counts[tgt]++;
        }
        assert(counts[0] == 2u && counts[1] == 2u && counts[2] == 2u && counts[3] == 2u);
        assert(readFakeRouter(300) == 0xDEADULL); /* Unregistered SPI untouched */

        /* Subsequent SPIs registered post-SMP also spread across cpu0..3 */
        const int lateIntids[4] = { 310, 311, 312, 313 };
        uint32_t lateCounts[4] = {};
        for (int id : lateIntids) {
            gic->testRegisterFakeSpi(id, dummyHandler);
            uint32_t tgt = gic->targetCpuForIntid(id);
            assert(tgt < 4u);
            assert(readFakeRouter(id) == (uint64_t)(tgt << 8));
            lateCounts[tgt]++;
        }
        assert(lateCounts[0] == 1u && lateCounts[1] == 1u && lateCounts[2] == 1u && lateCounts[3] == 1u);

        /* Dispatch on cpu0..3 increments per-CPU counters cleanly */
        for (int c = 0; c < 4; ++c) {
            gFakeCpuNum = c;
            assert(gic->dispatch((uint32_t)earlyIntids[c]));
        }
        gic->logCpuHits("test");
        gic->free();
        delete gic;
    }

    // 3. Boot-arg sweetgicspread=0 disables spreading completely
    {
        memset(gFakeGicd, 0, sizeof(gFakeGicd));
        *(uint32_t *)(gFakeGicd + GICD_TYPER) = 15u;
        gFakeSpreadBootArg = 0;
        gFakeTopo.num_cpus = 8u;

        auto *gic = new GenericInterruptController();
        assert(gic->testInitWithFakeGicd((vm_offset_t)gFakeGicd));
        gic->testRegisterFakeSpi(50, dummyHandler);
        gic->testRegisterFakeSpi(51, dummyHandler);
        gic->enableEcoreSpread();
        assert(readFakeRouter(50) == 0x000ULL);
        assert(readFakeRouter(51) == 0x000ULL);
        gic->testRegisterFakeSpi(52, dummyHandler);
        assert(readFakeRouter(52) == 0x000ULL);
        gic->free();
        delete gic;
    }

    printf("PASS: GIC routeForTarget + E-core spread ASan/UBSan (longest_log=%zu/254)\n", gLongestLog);
    return 0;
}
'''

def make_testable_sources(h_text: str, cpp_text: str):
    # Strip XNU kernel includes replaced by our host harness and expose a tiny test hook block
    strip_h = [
        "#include <IOKit/IOInterruptController.h>",
        "#include <IOKit/IOLocks.h>",
        "#include <IOKit/IOPlatformExpert.h>",
        "#include <IOKit/IODeviceTreeSupport.h>",
        "#include <libkern/c++/OSObject.h>",
        "#include <mach/vm_types.h>",
        "#include <pexpert/arm64/board_config.h>",
        "#include <pexpert/arm64/generic_interrupt_controller.h>",
    ]
    for line in strip_h:
        h_text = h_text.replace(line, f"// {line}")
    test_methods = """
public:
	bool testInitWithFakeGicd(vm_offset_t fakeGicd) {
		if (!allocateTables()) return false;
		fGICD = fakeGicd;
		fGICDSize = 0x10000;
		return bringUp() == kIOReturnSuccess;
	}
	uint64_t testRouteForTarget(uint32_t target) const { return routeForTarget(target); }
	void testRegisterFakeSpi(int intid, IOInterruptHandler h) {
		SourceSpec sp = { (uint32_t)intid, GIC_ADT_TYPE_SPI, GIC_ADT_FLAG_LEVEL_HIGH };
		vectors[intid].interruptRegistered = 1;
		vectors[intid].handler = h;
		programSpec(intid, &sp);
	}
private:
"""
    h_text = h_text.replace("private:", test_methods, 1)

    strip_cpp = [
        '#include "GenericInterruptController.h"',
        "#include <IOKit/IOLib.h>",
        "#include <kern/cpu_number.h>",
        "#include <kern/thread_call.h>",
        "#include <mach/vm_param.h>",
        "#include <machine/machine_routines.h>",
        "#include <pexpert/pexpert.h>",
        "#include <vm/memory_types.h>",
        'extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);',
        'extern "C" void ml_io_unmap(vm_offset_t, vm_size_t);',
    ]
    for line in strip_cpp:
        cpp_text = cpp_text.replace(line, f"// {line}")
    # Replace ARM inline asm barriers with portable compiler barrier on x86_64 host
    cpp_text = cpp_text.replace('__asm__ volatile ("dsb ish" ::: "memory");', '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
    cpp_text = cpp_text.replace('__asm__ volatile ("yield" ::: "memory");', '')
    return h_text, cpp_text

def run_build(work_dir: Path, cpp_raw: str) -> int:
    work_dir.mkdir(parents=True, exist_ok=True)
    th, tcpp = make_testable_sources(gic_h, cpp_raw)
    (work_dir / "generic_interrupt_controller.h").write_text(gic_pub_h)
    (work_dir / "GenericInterruptController_testable.h").write_text(th)
    (work_dir / "GenericInterruptController_testable.cpp").write_text(tcpp)
    (work_dir / "test.cpp").write_text(HARNESS)
    # Minimal sweet_log_level.h stub relative to work_dir
    (work_dir / "bsd/dev").mkdir(parents=True, exist_ok=True)
    # Redirect ../../../bsd/dev/sweet_log_level.h
    tcpp = tcpp.replace('#include "../../../bsd/dev/sweet_log_level.h"',
                        '#define SWEET_LOG_INFO(...) IOLog(__VA_ARGS__)\n'
                        '#define SWEET_LOG_WARN(...) IOLog(__VA_ARGS__)\n'
                        '#define SWEET_LOG_ERROR(...) IOLog(__VA_ARGS__)')
    (work_dir / "GenericInterruptController_testable.cpp").write_text(tcpp)
    exe = work_dir / "test"
    comp = subprocess.run(
        ["clang++-19", "-std=c++17", "-Wall", "-Wextra", "-Wno-unused-function",
         "-Wno-unused-parameter", "-g", "-fsanitize=address,undefined",
         "-fno-omit-frame-pointer", f"-I{work_dir}", str(work_dir / "test.cpp"), "-o", str(exe)],
        capture_output=True, text=True
    )
    if comp.returncode != 0:
        print(comp.stderr)
        return 99
    env = dict(os.environ)
    env["ASAN_OPTIONS"] = "detect_leaks=0"
    res = subprocess.run([str(exe)], env=env, capture_output=True, text=True)
    if res.returncode == 0:
        sys.stdout.write(res.stdout)
    else:
        if res.stderr:
            sys.stderr.write(res.stderr[:500])
    return res.returncode

mutations = [
    ("M1_hardcode_route_zero",
     "return affinityFromPhysId(topology->cpus[target].phys_id);",
     "return 0ULL;"),
    ("M2_skip_ecore_clamp_to_4",
     "return (onlineCpus > 4u) ? 4u : onlineCpus;",
     "return onlineCpus;"),
    ("M3_spread_before_smp_online",
     "if (!__atomic_load_n(&fSpreadActive, __ATOMIC_ACQUIRE) ||\n\t    fSpreadCpuCount <= 1u) {\n\t\treturn 0u;\n\t}",
     "return __atomic_fetch_add(&fSpreadNextCpu, 1u, __ATOMIC_RELAXED) % 4u;"),
    ("M4_ignore_sweetgicspread_bootarg",
     "fSpreadEnabled = (spreadArg != 0);",
     "fSpreadEnabled = true;"),
    ("M5_reroute_unregistered_spis",
     "if (!vectors[intid].interruptRegistered) {\n\t\t\tcontinue;\n\t\t}",
     "/* mutated: touch unregistered SPIs */"),
    ("M6_keep_irm_bit_in_affinity",
     "return (uint64_t)(physId & 0x00ffffffu);",
     "return (uint64_t)physId;"),
]

with tempfile.TemporaryDirectory(prefix="gic-ecore-spread-") as td:
    base_rc = run_build(Path(td) / "base", gic_cpp)
    assert base_rc == 0, f"Baseline failed: rc={base_rc}"
    for name, old, new in mutations:
        assert old in gic_cpp, f"Mutation target not found: {name}"
        mrc = run_build(Path(td) / name, gic_cpp.replace(old, new, 1))
        assert mrc != 0 and mrc != 99, f"SURVIVED or compile-error mutation: {name} (rc={mrc})"
        print(f"KILLED mutation: {name} (rc={mrc})")

print(f"ALL GIC E-CORE SPREAD HOST TESTS & {len(mutations)}/{len(mutations)} MUTATIONS PASSED!")
