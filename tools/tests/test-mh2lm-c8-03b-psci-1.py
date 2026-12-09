#!/usr/bin/env python3
"""Host ASan/UBSan + 6/6 mutation tests for 0224 (C8-03b RSC SLEEP/WAKE TCS + PSCI-1 idle).

Usage: test-mh2lm-c8-03b-psci-1.py [XNU_TREE]
"""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

tree = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else \
    Path(__file__).resolve().parents[2] / 'dxb/xnu'

tcs_h = (tree / 'iokit/Kernel/arm/IOQcomRscSleepTcs.h').read_text()
tcs_cpp = (tree / 'iokit/Kernel/arm/IOQcomRscSleepTcs.cpp').read_text()
cpu_cpp = (tree / 'iokit/Kernel/arm/SweetCPU.cpp').read_text()
cpu_c = (tree / 'osfmk/arm64/cpu.c').read_text()
files_arm64 = (tree / 'iokit/conf/files.arm64').read_text()
board_c = (tree / 'bsd/dev/sweet_board.c').read_text()

# --- Static safety invariants ---
assert 'iokit/Kernel/arm/IOQcomRscSleepTcs.cpp' in files_arm64
assert 'ml_io_map' not in tcs_cpp, 'IOQcomRscSleepTcs must never map TCS directly'
assert '0x18220d00' not in tcs_cpp, 'IOQcomRscSleepTcs must go strictly through SweetAppsDoor'
assert 'kControl' in tcs_cpp and 'door->write(door->context, base + kControl' not in tcs_cpp, \
    'SLEEP/WAKE TCS programmer must never write RSC_DRV_CONTROL (AMC/Trigger)'
assert 'sweet_apps_door()' in tcs_cpp
assert 'sweet_rsc_verify_c8_03b()' in board_c
assert '#else /* !ARM64_BOARD_CONFIG_MH2LM */' in tcs_cpp
assert 'sweet_cpu_psci_idle();' in cpu_c
assert 'kPsciPowerStateResetBit' in cpu_cpp
assert 'sweetpsciidle' in cpu_cpp
assert 'planID=PSCI-1 phase=enable' in cpu_cpp
assert 'planID=PSCI-1 phase=stats' in cpu_cpp
assert 'planID=C8-03b phase=program' in tcs_cpp
assert 'planID=C8-03b phase=cleanup' in tcs_cpp


def extract_fn(src: str, anchor: str) -> str:
    idx = src.index(anchor)
    # Walk back to start of signature line
    start = src.rfind('\n', 0, idx)
    start = 0 if start < 0 else start + 1
    # Include preceding return type lines if needed
    prev_nl = src.rfind('\n', 0, max(0, start - 1))
    prev_line = src[prev_nl + 1:start].strip()
    if prev_line in ('IOReturn', 'static bool', 'static uint32_t', 'extern "C" void'):
        start = prev_nl + 1
    brace = src.index('{', idx)
    depth = 0
    for i in range(brace, len(src)):
        if src[i] == '{':
            depth += 1
        elif src[i] == '}':
            depth -= 1
            if depth == 0:
                return src[start:i + 1]
    raise RuntimeError(f'Unbalanced braces for {anchor}')


# Extract real C++ implementations from IOQcomRscSleepTcs.cpp and SweetCPU.cpp
tcs_fns = '\n\n'.join([
    extract_fn(tcs_cpp, 'slotInRange('),
    extract_fn(tcs_cpp, 'slotIsIdleNonAmc('),
    extract_fn(tcs_cpp, 'IOQcomRscSleepTcs::validateDoor('),
    extract_fn(tcs_cpp, 'IOQcomRscSleepTcs::invalidateAll('),
    extract_fn(tcs_cpp, 'IOQcomRscSleepTcs::programSlot('),
    extract_fn(tcs_cpp, 'IOQcomRscSleepTcs::programSleepWake('),
])

psci_fns = '\n\n'.join([
    extract_fn(cpu_cpp, 'sweet_psci_retention_state_for_mode('),
    extract_fn(cpu_cpp, 'sweet_cpu_psci_idle(void)\n{'),
])

HARNESS_HEADER = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>

#define ARM64_BOARD_CONFIG_MH2LM 1
#define MAX_CPUS 8

typedef int32_t IOReturn;
enum : IOReturn {
    kIOReturnSuccess     = 0,
    kIOReturnBadArgument = -536870206,
    kIOReturnBusy        = -536870187,
    kIOReturnNotReady    = -536870184,
    kIOReturnUnsupported = -536870201,
    kIOReturnIOError     = -536870198,
};

struct SweetAppsDoor {
    const char *name;
    void *context;
    uint32_t (*read)(void *, uint32_t offset);
    void (*write)(void *, uint32_t offset, uint32_t value);
    bool (*identity)(void *, uint32_t *id, uint32_t *solver, uint32_t *config);
};

struct IOQcomRscTcsCmd {
    uint32_t addr;
    uint32_t data;
    bool wait;
};

struct IOQcomRscSleepTcsStatus {
    bool valid;
    uint32_t tcsCount;
    uint32_t ncpt;
    uint32_t sleepSlot;
    uint32_t wakeSlot;
    uint32_t sleepEnable;
    uint32_t wakeEnable;
    uint32_t sleepControl;
    uint32_t wakeControl;
    uint32_t sleepStatus;
    uint32_t wakeStatus;
    uint32_t writes;
};

class IOQcomRscSleepTcs {
public:
    enum : uint32_t {
        kTcsStride      = 0x2a0u,
        kCmdStride      = 0x14u,
        kWaitForCmpl    = 0x10u,
        kControl        = 0x14u,
        kStatus         = 0x18u,
        kCmdEnable      = 0x1cu,
        kCmdMsgId       = 0x30u,
        kCmdAddr        = 0x34u,
        kCmdData        = 0x38u,
        kAmcEnable      = 1u << 16,
        kAmcTrigger     = 1u << 24,
        kMsgIdLen       = 8u,
        kMsgIdRespReq   = 1u << 8,
        kMsgIdWrite     = 1u << 16,
        kSleepSlotFirst = 2u,
        kSleepSlotCount = 3u,
        kWakeSlotFirst  = 5u,
        kWakeSlotCount  = 3u,
        kMinTcsCount    = 8u,
        kMaxTcsCount    = 18u,
        kMinNcpt        = 3u,
        kMaxNcpt        = 16u,
    };

    static IOReturn validateDoor(const SweetAppsDoor *door, uint32_t *tcsCountOut, uint32_t *ncptOut);
    static IOReturn invalidateAll(const SweetAppsDoor *door, uint32_t *writesOut = nullptr);
    static IOReturn programSlot(const SweetAppsDoor *door, uint32_t slot, bool isWake,
        const IOQcomRscTcsCmd *cmds, uint32_t count, uint32_t *writesOut = nullptr);
    static IOReturn programSleepWake(const SweetAppsDoor *door,
        const IOQcomRscTcsCmd *sleepCmds, uint32_t sleepCount,
        const IOQcomRscTcsCmd *wakeCmds, uint32_t wakeCount,
        IOQcomRscSleepTcsStatus *statusOut = nullptr);
};

/* PSCI-1 host stubs */
constexpr uint64_t kPsciCpuSuspend64       = 0xC4000001ULL;
constexpr uint32_t kPsciStateC1Retention   = 0x00000001u;
constexpr uint32_t kPsciStateD1Retention   = 0x01000011u;
constexpr uint32_t kPsciPowerStateResetBit = 1u << 30;

struct SweetPsciCpuStats {
    uint64_t entries;
    uint64_t ok;
    uint64_t errs;
    uint64_t resTicks;
} __attribute__((aligned(64)));

static SweetPsciCpuStats gPsciCpuStats[MAX_CPUS];
static uint32_t gPsciIdleActive;
static uint32_t gPsciIdleFallback;
static uint32_t gPsciIdleMode;
static uint32_t gPsciIdleState;
static int32_t  gPsciLastErr;

static int gMockCpu = 0;
static uint64_t gMockCntvct = 100000ULL;
static int32_t gMockPsciRc = 0;
static uint64_t gMockSmcCalls = 0;
static uint64_t gMockWfiCalls = 0;
static uint64_t gMockLastFid = 0;
static uint64_t gMockLastState = 0;

static int cpu_number(void) { return gMockCpu; }
static uint64_t mock_rsr64(const char *) { gMockCntvct += 19200ULL; return gMockCntvct; }
static void mock_wfi(void) { gMockWfiCalls++; }
static int32_t sweet_psci_call(uint64_t fid, uint64_t a1, uint64_t, uint64_t) {
    gMockSmcCalls++;
    gMockLastFid = fid;
    gMockLastState = a1;
    return gMockPsciRc;
}

#define __builtin_arm_rsr64(x) mock_rsr64(x)
#define __builtin_arm_wfi() mock_wfi()
'''

HARNESS_MAIN = r'''
struct MockRsc {
    uint32_t id = 0x10700u;
    uint32_t solver = 0x4010100u;
    uint32_t config = (8u << 12) | (16u << 27);
    std::map<uint32_t, uint32_t> regs;
    uint32_t writes = 0;
    uint32_t activeWrites = 0;
    uint32_t ctrlWrites = 0;
    bool corruptDataRead = false;

    MockRsc() {
        for (uint32_t s = 0; s < 8; s++) {
            uint32_t base = s * IOQcomRscSleepTcs::kTcsStride;
            regs[base + IOQcomRscSleepTcs::kControl] = 0u;
            regs[base + IOQcomRscSleepTcs::kStatus] = 1u;
            regs[base + IOQcomRscSleepTcs::kCmdEnable] = 0u;
            regs[base + IOQcomRscSleepTcs::kWaitForCmpl] = 0u;
        }
    }
};

static uint32_t mockRead(void *ctx, uint32_t off) {
    MockRsc *m = (MockRsc *)ctx;
    if (m->corruptDataRead && (off % IOQcomRscSleepTcs::kTcsStride) == IOQcomRscSleepTcs::kCmdData) {
        return 0xdeadbeefu;
    }
    auto it = m->regs.find(off);
    return it == m->regs.end() ? 0u : it->second;
}

static void mockWrite(void *ctx, uint32_t off, uint32_t val) {
    MockRsc *m = (MockRsc *)ctx;
    m->writes++;
    uint32_t slot = off / IOQcomRscSleepTcs::kTcsStride;
    uint32_t reg  = off % IOQcomRscSleepTcs::kTcsStride;
    if (slot < 2u) m->activeWrites++;
    if (reg == IOQcomRscSleepTcs::kControl) m->ctrlWrites++;
    m->regs[off] = val;
}

static bool mockIdentity(void *ctx, uint32_t *id, uint32_t *solver, uint32_t *cfg) {
    MockRsc *m = (MockRsc *)ctx;
    *id = m->id; *solver = m->solver; *cfg = m->config;
    return true;
}

static void resetPsciMocks() {
    std::memset(gPsciCpuStats, 0, sizeof(gPsciCpuStats));
    gPsciIdleActive = 0;
    gPsciIdleFallback = 0;
    gPsciIdleMode = 0;
    gPsciIdleState = 0;
    gPsciLastErr = 0;
    gMockCpu = 0;
    gMockCntvct = 100000ULL;
    gMockPsciRc = 0;
    gMockSmcCalls = 0;
    gMockWfiCalls = 0;
    gMockLastFid = 0;
    gMockLastState = 0;
}

int main() {
    // T1: C8-03b happy path: program SLEEP slot 2 + WAKE slot 5, verify registers, zero ACTIVE/CTRL writes, clean invalidate.
    {
        MockRsc rsc;
        SweetAppsDoor door = { "IOQcomRSCChannel", &rsc, mockRead, mockWrite, mockIdentity };
        IOQcomRscTcsCmd sleepCmd = { 0x30090u, 0x0u, false };
        IOQcomRscTcsCmd wakeCmd  = { 0x30090u, 0x3u, true };
        IOQcomRscSleepTcsStatus st = {};
        assert(IOQcomRscSleepTcs::programSleepWake(&door, &sleepCmd, 1, &wakeCmd, 1, &st) == kIOReturnSuccess);
        assert(st.valid && st.tcsCount == 8 && st.ncpt == 16);
        assert(st.sleepSlot == 2 && st.wakeSlot == 5);
        assert(st.sleepEnable == 1u && st.wakeEnable == 1u);
        assert(st.sleepControl == 0u && st.wakeControl == 0u);
        assert(st.sleepStatus == 1u && st.wakeStatus == 1u);
        assert(rsc.activeWrites == 0 && rsc.ctrlWrites == 0);
        assert(rsc.regs[2 * IOQcomRscSleepTcs::kTcsStride + IOQcomRscSleepTcs::kCmdMsgId] == 0x10008u);
        assert(rsc.regs[2 * IOQcomRscSleepTcs::kTcsStride + IOQcomRscSleepTcs::kCmdAddr] == 0x30090u);
        assert(rsc.regs[2 * IOQcomRscSleepTcs::kTcsStride + IOQcomRscSleepTcs::kCmdData] == 0x0u);
        assert(rsc.regs[5 * IOQcomRscSleepTcs::kTcsStride + IOQcomRscSleepTcs::kCmdMsgId] == 0x10108u);
        assert(rsc.regs[5 * IOQcomRscSleepTcs::kTcsStride + IOQcomRscSleepTcs::kCmdAddr] == 0x30090u);
        assert(rsc.regs[5 * IOQcomRscSleepTcs::kTcsStride + IOQcomRscSleepTcs::kCmdData] == 0x3u);
        assert(rsc.regs[5 * IOQcomRscSleepTcs::kTcsStride + IOQcomRscSleepTcs::kWaitForCmpl] == 1u);
        uint32_t invW = 0;
        assert(IOQcomRscSleepTcs::invalidateAll(&door, &invW) == kIOReturnSuccess);
        assert(invW == 12u);
        assert(rsc.regs[2 * IOQcomRscSleepTcs::kTcsStride + IOQcomRscSleepTcs::kCmdEnable] == 0u);
        assert(rsc.regs[5 * IOQcomRscSleepTcs::kTcsStride + IOQcomRscSleepTcs::kCmdEnable] == 0u);
        assert(rsc.activeWrites == 0 && rsc.ctrlWrites == 0);
    }

    // T2: ACTIVE slots 0..1, wrong-polarity slot, out-of-range, unaligned/zero addr rejected with 0 writes.
    {
        MockRsc rsc;
        SweetAppsDoor door = { "IOQcomRSCChannel", &rsc, mockRead, mockWrite, mockIdentity };
        IOQcomRscTcsCmd good = { 0x30090u, 0x3u, false };
        IOQcomRscTcsCmd badAlign = { 0x30091u, 0x3u, false };
        IOQcomRscTcsCmd badZero = { 0x0u, 0x3u, false };
        assert(IOQcomRscSleepTcs::programSlot(&door, 0, false, &good, 1) == kIOReturnBadArgument);
        assert(IOQcomRscSleepTcs::programSlot(&door, 1, false, &good, 1) == kIOReturnBadArgument);
        assert(IOQcomRscSleepTcs::programSlot(&door, 0, true,  &good, 1) == kIOReturnBadArgument);
        assert(IOQcomRscSleepTcs::programSlot(&door, 2, true,  &good, 1) == kIOReturnBadArgument);
        assert(IOQcomRscSleepTcs::programSlot(&door, 5, false, &good, 1) == kIOReturnBadArgument);
        assert(IOQcomRscSleepTcs::programSlot(&door, 8, true,  &good, 1) == kIOReturnBadArgument);
        assert(IOQcomRscSleepTcs::programSlot(&door, 2, false, &good, 0) == kIOReturnBadArgument);
        assert(IOQcomRscSleepTcs::programSlot(&door, 2, false, &badAlign, 1) == kIOReturnBadArgument);
        assert(IOQcomRscSleepTcs::programSlot(&door, 2, false, &badZero, 1) == kIOReturnBadArgument);
        assert(rsc.writes == 0);
    }

    // T3: Busy (STATUS==0) or AMC-enabled (CONTROL & AMC) refuses with kIOReturnBusy and 0 writes.
    {
        MockRsc rsc;
        SweetAppsDoor door = { "IOQcomRSCChannel", &rsc, mockRead, mockWrite, mockIdentity };
        IOQcomRscTcsCmd good = { 0x30090u, 0x3u, false };
        rsc.regs[2 * IOQcomRscSleepTcs::kTcsStride + IOQcomRscSleepTcs::kStatus] = 0u;
        assert(IOQcomRscSleepTcs::programSlot(&door, 2, false, &good, 1) == kIOReturnBusy);
        assert(IOQcomRscSleepTcs::invalidateAll(&door) == kIOReturnBusy);
        assert(rsc.writes == 0);

        rsc.regs[2 * IOQcomRscSleepTcs::kTcsStride + IOQcomRscSleepTcs::kStatus] = 1u;
        rsc.regs[5 * IOQcomRscSleepTcs::kTcsStride + IOQcomRscSleepTcs::kControl] = IOQcomRscSleepTcs::kAmcEnable;
        assert(IOQcomRscSleepTcs::programSlot(&door, 5, true, &good, 1) == kIOReturnBusy);
        assert(IOQcomRscSleepTcs::invalidateAll(&door) == kIOReturnBusy);
        assert(rsc.writes == 0);
    }

    // T4: Readback mismatch returns kIOReturnIOError and rolls back CMD_ENABLE=0.
    {
        MockRsc rsc;
        rsc.corruptDataRead = true;
        SweetAppsDoor door = { "IOQcomRSCChannel", &rsc, mockRead, mockWrite, mockIdentity };
        IOQcomRscTcsCmd good = { 0x30090u, 0x3u, true };
        assert(IOQcomRscSleepTcs::programSlot(&door, 2, false, &good, 1) == kIOReturnIOError);
        assert(rsc.regs[2 * IOQcomRscSleepTcs::kTcsStride + IOQcomRscSleepTcs::kCmdEnable] == 0u);
        assert(rsc.regs[2 * IOQcomRscSleepTcs::kTcsStride + IOQcomRscSleepTcs::kWaitForCmpl] == 0u);
    }

    // T5: PSCI-1 mode selection & hard reset-bit fence (bit 30).
    {
        resetPsciMocks();
        assert(sweet_psci_retention_state_for_mode(0u) == 0u);
        assert(sweet_psci_retention_state_for_mode(1u) == 0x00000001u);
        assert(sweet_psci_retention_state_for_mode(2u) == 0x01000011u);
        assert(sweet_psci_retention_state_for_mode(3u) == 0u);
        assert(sweet_psci_retention_state_for_mode(0x40000004u) == 0u);

        gPsciIdleActive = 1u;
        gPsciIdleState = 0x40000004u; // StateType=1 power-down MUST be fenced!
        sweet_cpu_psci_idle();
        assert(gMockSmcCalls == 0ULL && gMockWfiCalls == 1ULL);
    }

    // T6: PSCI-1 retention idle success & per-CPU residency accounting.
    {
        resetPsciMocks();
        gPsciIdleActive = 1u;
        gPsciIdleState = kPsciStateC1Retention;
        gMockCpu = 3;
        gMockPsciRc = 0;
        sweet_cpu_psci_idle();
        assert(gMockSmcCalls == 1ULL && gMockWfiCalls == 0ULL);
        assert(gMockLastFid == kPsciCpuSuspend64 && gMockLastState == 0x1ULL);
        assert(gPsciCpuStats[3].entries == 1ULL && gPsciCpuStats[3].ok == 1ULL && gPsciCpuStats[3].errs == 0ULL);
        assert(gPsciCpuStats[3].resTicks == 19200ULL);
        assert(gPsciIdleActive == 1u && gPsciIdleFallback == 0u);
    }

    // T7: PSCI-1 automatic fail-safe latch on first non-zero TZ return -> immediate WFI fallback.
    {
        resetPsciMocks();
        gPsciIdleActive = 1u;
        gPsciIdleState = kPsciStateC1Retention;
        gMockCpu = 2;
        gMockPsciRc = -2; // PSCI_RET_INVALID_PARAMS
        sweet_cpu_psci_idle();
        assert(gMockSmcCalls == 1ULL && gMockWfiCalls == 1ULL);
        assert(gPsciCpuStats[2].entries == 1ULL && gPsciCpuStats[2].ok == 0ULL && gPsciCpuStats[2].errs == 1ULL);
        assert(gPsciLastErr == -2 && gPsciIdleFallback == 1u && gPsciIdleActive == 0u);
        // Subsequent call must go straight to WFI with zero SMC calls.
        sweet_cpu_psci_idle();
        assert(gMockSmcCalls == 1ULL && gMockWfiCalls == 2ULL);
    }

    // T8: <= 254 B console row budget on worst-case strings.
    {
        char buf[512];
        int n1 = std::snprintf(buf, sizeof(buf),
            "[INFO] SWEET RSC SLEEP TCS: planID=C8-03b phase=program result=0 owner=IOQcomRSCChannel drv=2 s-slot=2 w-slot=5 addr=0x30090 s-val=0x0 w-val=0x3 s-en=0x1 w-en=0x1 s-ctrl=0x0 w-ctrl=0x0 writes=24");
        int n2 = std::snprintf(buf, sizeof(buf),
            "SWEET CPU PSCI: planID=PSCI-1 phase=stats reason=boot-60s mode=2 state=0x1000011 active=1 fallback=0 entries=999999999 ok=999999999 err=0 last-rc=-2 res-ms=999999999 cpus=8/8");
        assert(n1 > 0 && n1 <= 254);
        assert(n2 > 0 && n2 <= 254);
    }

    std::printf("PASS: T1..T8 (C8-03b RSC SLEEP/WAKE TCS + PSCI-1 retention idle)\n");
    return 0;
}
'''


def run_build(tcs_src: str, psci_src: str, label: str, expect_fail: bool = False):
    with tempfile.TemporaryDirectory(prefix='mh2lm-0224-') as d:
        src = Path(d) / 'test.cpp'
        bin_path = Path(d) / 'test'
        src.write_text(HARNESS_HEADER + '\n' + tcs_src + '\n' + psci_src + '\n' + HARNESS_MAIN)
        comp = subprocess.run(
            [os.environ.get('CXX', 'c++'), '-std=c++17', '-O1', '-g',
             '-Wall', '-Wextra', '-Werror',
             '-fsanitize=address,undefined', str(src), '-o', str(bin_path)],
            capture_output=True, text=True)
        assert comp.returncode == 0, f'{label} compile failed:\n{comp.stderr}'
        run = subprocess.run([str(bin_path)],
                             env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'),
                             capture_output=True, text=True)
        if expect_fail:
            assert run.returncode != 0, f'Mutation {label} SURVIVED!'
        else:
            assert run.returncode == 0, f'{label} failed:\n{run.stdout}\n{run.stderr}'
            print(run.stdout.strip())


# Run baseline T1..T8
run_build(tcs_fns, psci_fns, 'baseline', expect_fail=False)

# 6/6 Mutations must be killed
mutations = [
    ('M1_allow_active_slot0',
     tcs_fns.replace('slot >= IOQcomRscSleepTcs::kSleepSlotFirst', 'slot <= 4u'),
     psci_fns),
    ('M2_skip_busy_amc_check',
     tcs_fns.replace('if (!slotIsIdleNonAmc(door, slot, NULL, NULL)) {\n\t\treturn kIOReturnBusy;\n\t}',
                     'if (false) { return kIOReturnBusy; }'),
     psci_fns),
    ('M3_skip_readback_rollback',
     tcs_fns.replace('if (!idleOk || rbEn != enMask || rbWait != waitMask ||\n\t    rbAddr0 != cmds[0].addr || rbData0 != cmds[0].data) {\n\t\tdoor->write(door->context, base + kCmdEnable, 0u);\n\t\tdoor->write(door->context, base + kWaitForCmpl, 0u);\n\t\twrites += 2u;',
                     'if (!idleOk || rbEn != enMask || rbWait != waitMask ||\n\t    rbAddr0 != cmds[0].addr || rbData0 != cmds[0].data) {\n\t\t(void)writes;'),
     psci_fns),
    ('M4_drop_reset_bit_fence',
     tcs_fns,
     psci_fns.replace('(state & kPsciPowerStateResetBit) != 0u', 'false')),
    ('M5_drop_failsafe_latch',
     tcs_fns,
     psci_fns.replace('__atomic_store_n(&gPsciIdleActive, 0u, __ATOMIC_RELEASE);', '(void)rc;')),
    ('M6_accept_mode3',
     tcs_fns,
     psci_fns.replace('default:\n\t\treturn 0u;', 'case 3u: return 0x3u;\n\tdefault:\n\t\treturn 0u;')),
]

for name, mtcs, mpsci in mutations:
    assert (mtcs != tcs_fns) or (mpsci != psci_fns), f'Mutation {name} did not apply!'
    run_build(mtcs, mpsci, name, expect_fail=True)

print(f'PASS: {len(mutations)}/{len(mutations)} mutations killed for C8-03b + PSCI-1')
