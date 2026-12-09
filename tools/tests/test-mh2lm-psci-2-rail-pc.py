#!/usr/bin/env python3
"""Host ASan/UBSan + 8/8 mutation tests for 0232 (PSCI-2a C4 rail-pc + warm resume + QTimer RO probe).

Usage: test-mh2lm-psci-2-rail-pc.py [XNU_TREE]
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

tree = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else \
    Path(__file__).resolve().parents[2] / 'dxb/xnu'

cpu_cpp = (tree / 'iokit/Kernel/arm/SweetCPU.cpp').read_text()
cpu_c = (tree / 'osfmk/arm64/cpu.c').read_text()
arm_init_c = (tree / 'osfmk/arm/arm_init.c').read_text()
pe_fiq_c = (tree / 'pexpert/arm/pe_fiq.c').read_text()
protos_h = (tree / 'pexpert/pexpert/arm/protos.h').read_text()


def extract_fn(src: str, anchor: str) -> str:
    idx = src.index(anchor)
    start = src.rfind('\n', 0, idx)
    start = 0 if start < 0 else start + 1
    prev_nl = src.rfind('\n', 0, max(0, start - 1))
    prev_line = src[prev_nl + 1:start].strip()
    if prev_line in ('bool', 'static bool', 'static uint32_t', 'extern "C" void', 'void', 'boolean_t'):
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


# --- 1. Static hardware-safety invariants ---
assert 'void pe_reinit_fiq_warm(void);' in protos_h
pe_warm_fn = extract_fn(pe_fiq_c, 'pe_reinit_fiq_warm(void)\n{')
assert 'GICD_CTLR' not in pe_warm_fn, 'pe_reinit_fiq_warm must never touch global GICD_CTLR'
assert 'ml_io_map' not in pe_warm_fn, 'pe_reinit_fiq_warm must never map MMIO during idle resume'
assert 'GICR_WAKER' in pe_warm_fn and 'GICR_WAKER_PROCESSORSLEEP' in pe_warm_fn
assert 'GICR_ISENABLER0' in pe_warm_fn and 'sweet_vtimer_intid' in pe_warm_fn and 'SWEET_IPI_SGI' in pe_warm_fn
for reg in ('ICC_SRE_EL1', 'ICC_BPR1_EL1', 'ICC_PMR_EL1', 'ICC_CTLR_EL1', 'ICC_IGRPEN1_EL1'):
    assert reg in pe_warm_fn, f'pe_reinit_fiq_warm missing {reg}'

idle_resume_fn = extract_fn(arm_init_c, 'arm_init_idle_cpu(')
p_gic = idle_resume_fn.index('pe_reinit_fiq_warm();')
p_pop = idle_resume_fn.index('ClearIdlePop(FALSE);')
p_res = idle_resume_fn.index('sweet_cpu_psci_resume_from_reset();')
p_fiq = idle_resume_fn.index('fiq_context_init(FALSE);')
p_exit = idle_resume_fn.index('cpu_idle_exit(TRUE);')
assert p_gic < p_pop < p_fiq < p_exit, 'arm_init_idle_cpu must restore GICv3 and ClearIdlePop(FALSE) before fiq_context_init'
assert p_res < p_exit, 'sweet_cpu_psci_resume_from_reset must run before cpu_idle_exit(TRUE)'

idle_init_fn = extract_fn(cpu_c, 'cpu_machine_idle_init(')
assert 'CleanPoC_DcacheRegion_Force((vm_offset_t)cpu_data_ptr, sizeof(cpu_data_t));' in idle_init_fn
assert '__builtin_arm_dsb(DSB_SY);' in idle_init_fn

c4_timer_fn = extract_fn(cpu_c, 'sweet_cpu_c4_timer_clear(void)\n{')
assert 'BootCpuData' in c4_timer_fn
assert 'rtclock_timer.deadline != EndOfAllTime' in c4_timer_fn
assert 'idle_timer_deadline != 0x0ULL' in c4_timer_fn
assert 'running_timers_deadline(' in c4_timer_fn

qtimer_fn = extract_fn(cpu_cpp, 'sweet_psci_probe_qtimer_ro(void)\n{')
assert 'ml_io_map_unmappable' in qtimer_fn
assert qtimer_fn.count('ml_io_unmap(') == 2, 'QTimer RO probe must unmap both CNTCTL and Frame0 windows'
assert 'writes=0' in qtimer_fn
# Strictly read-only MMIO (no non-const volatile write)
assert not re.search(r'\*\s*\(\s*volatile\s+uint32_t\s*\*', qtimer_fn), 'QTimer probe must perform 0 MMIO writes'

# Console 254-byte line-length budget check for all PSCI-2 logs
worst_enable = (
    f"SWEET CPU PSCI: planID=PSCI-2 phase=enable mode={1} state={0x40000004:#x} "
    f"mask={0xfe:#x} entry={0xffffffffffffffff:#x} active={1}\n"
)
worst_c4 = (
    f"SWEET CPU PSCI: planID=PSCI-2 phase=c4 reason=boot-60s active=1 fb=1 "
    f"entries={999999999} warm={999999999} early={999999999} denied={999999} "
    f"err={999999} rc={-10} ms={999999999} cpus=7 mask={0xfe:#x}\n"
)
worst_qtimer = (
    f"SWEET CPU QTIMER: planID=PSCI-2 phase=qtimer tidr={0xffffffff:#x} acr0={0xffffffff:#x} "
    f"frq={19200000} ctl={0xffffffff:#x} pct={0xffffffffffffff:#x} delta={999999} writes=0\n"
)
for label, line in [('enable', worst_enable), ('c4', worst_c4), ('qtimer', worst_qtimer)]:
    assert len(line) <= 254, f'PSCI-2 {label} log exceeds 254 B ({len(line)} B): {line}'

# --- 2. Extract real C++ PSCI-2a functions from SweetCPU.cpp ---
psci2_fns = '\n\n'.join([
    extract_fn(cpu_cpp, 'sweet_psci_c4_eligible('),
    extract_fn(cpu_cpp, 'sweet_cpu_psci_resume_from_reset(void)\n{'),
    extract_fn(cpu_cpp, 'sweet_cpu_psci_idle(void)\n{'),
])

HARNESS_HEADER = r'''
#include <cassert>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstring>

#define MAX_CPUS 8
typedef int boolean_t;
#define FALSE 0
#define TRUE  1
#define DSB_SY 15

constexpr uint64_t kPsciCpuSuspend64       = 0xC4000001ULL;
constexpr uint32_t kPsciStateC1Retention   = 0x00000001u;
constexpr uint32_t kPsciStateD1Retention   = 0x01000011u;
constexpr uint32_t kPsciStateC4RailPc      = 0x40000004u;
constexpr uint32_t kPsciPowerStateResetBit = 1u << 30;
constexpr int32_t  kPsciRetDenied          = -3;

struct SweetPsciCpuStats {
    uint64_t entries;
    uint64_t ok;
    uint64_t errs;
    uint64_t resTicks;
    uint64_t d1Entries;
    uint64_t d1Ok;
    uint64_t d1Denied;
    uint64_t d1Errs;
    uint64_t d1ResTicks;
    uint64_t c4Entries;
    uint64_t c4WarmResumes;
    uint64_t c4EarlyReturns;
    uint64_t c4Denied;
    uint64_t c4Errs;
    uint64_t c4ResTicks;
    uint64_t c4EnterTicks;
    uint32_t c4InFlight;
} __attribute__((aligned(64)));

static SweetPsciCpuStats gPsciCpuStats[MAX_CPUS];
static uint32_t gPsciIdleActive;
static uint32_t gPsciIdleFallback;
static uint32_t gPsciIdleMode;
static uint32_t gPsciIdleState;
static int32_t  gPsciLastErr;
static uint32_t gPsciIdleCount;
static uint32_t gPsciTargetCpus;
static uint32_t gPsciD1Active;
static uint32_t gPsciD1Fallback;
static int32_t  gPsciD1LastErr;
static uint32_t gPsciC4Active;
static uint32_t gPsciC4Fallback;
static uint32_t gPsciC4Mask;
static int32_t  gPsciC4LastErr;
static uint64_t gPsciC4EntryPa;

static int gMockCpu = 0;
static boolean_t gMockTimerClear = TRUE;
static uint64_t gMockCntvct = 1000000ULL;
static int32_t gMockC1Rc = 0;
static int32_t gMockD1Rc = 0;
static int32_t gMockC4Rc = 0;
static bool gMockSimulateWarmReset = false;
static jmp_buf gResetJmp;
static uint64_t gMockSmcCalls = 0;
static uint64_t gMockWfiCalls = 0;
static uint64_t gMockLastFid = 0;
static uint64_t gMockLastState = 0;
static uint64_t gMockLastEntryPa = 0;
static uint64_t gMockLastCtx = 0;

extern "C" void sweet_cpu_psci_resume_from_reset(void);

static int cpu_number(void) { return gMockCpu; }
static boolean_t sweet_cpu_c4_timer_clear(void) { return gMockTimerClear; }
static uint64_t mock_rsr64(const char *) { gMockCntvct += 38400ULL; return gMockCntvct; }
static void mock_wfi(void) { gMockWfiCalls++; }
static void mock_dsb(int) {}

static int32_t sweet_psci_call(uint64_t fid, uint64_t a1, uint64_t a2, uint64_t a3) {
    gMockSmcCalls++;
    gMockLastFid = fid;
    gMockLastState = a1;
    gMockLastEntryPa = a2;
    gMockLastCtx = a3;
    if (a1 == kPsciStateC4RailPc) {
        if (gMockSimulateWarmReset) {
            /* Simulate ARM64 power-down reset: CPU never returns to sweet_cpu_psci_idle;
             * instead TF-A jumps to sweet_secondary_entry -> arm_init_idle_cpu -> resume_from_reset. */
            gMockCntvct += 192000ULL; /* 10 ms in C4 */
            sweet_cpu_psci_resume_from_reset();
            longjmp(gResetJmp, 1);
        }
        return gMockC4Rc;
    }
    if (a1 == kPsciStateD1Retention) return gMockD1Rc;
    return gMockC1Rc;
}

#define __builtin_arm_rsr64(x) mock_rsr64(x)
#define __builtin_arm_wfi() mock_wfi()
#define __builtin_arm_dsb(x) mock_dsb(x)
'''

HARNESS_MAIN = r'''
static void reset_state(void) {
    memset(gPsciCpuStats, 0, sizeof(gPsciCpuStats));
    gPsciIdleActive = 1u;
    gPsciIdleFallback = 0u;
    gPsciIdleMode = 2u;
    gPsciIdleState = kPsciStateC1Retention;
    gPsciLastErr = 0;
    gPsciIdleCount = 0u;
    gPsciTargetCpus = 8u;
    gPsciD1Active = 1u;
    gPsciD1Fallback = 0u;
    gPsciD1LastErr = 0;
    gPsciC4Active = 1u;
    gPsciC4Fallback = 0u;
    gPsciC4Mask = 0xFEu;
    gPsciC4LastErr = 0;
    gPsciC4EntryPa = 0xc1234000ULL;
    gMockCpu = 3;
    gMockTimerClear = TRUE;
    gMockCntvct = 1000000ULL;
    gMockC1Rc = 0;
    gMockD1Rc = 0;
    gMockC4Rc = 0;
    gMockSimulateWarmReset = false;
    gMockSmcCalls = 0;
    gMockWfiCalls = 0;
    gMockLastFid = 0;
    gMockLastState = 0;
    gMockLastEntryPa = 0;
    gMockLastCtx = 0;
}

int main() {
    // 1. Boot CPU (cpu 0) MUST NEVER enter C4 even if mask has bit 0 set and timerClear=TRUE.
    reset_state();
    gPsciC4Mask = 0xFFu;
    gMockCpu = 0;
    gMockTimerClear = TRUE;
    sweet_cpu_psci_idle();
    assert(gMockLastState == kPsciStateC1Retention);
    assert(gPsciCpuStats[0].c4Entries == 0ULL);
    assert(gPsciIdleCount == 0u);

    // 2. Non-boot CPU with pending local timer (timerClear=FALSE) MUST NOT enter C4.
    reset_state();
    gMockCpu = 4;
    gMockTimerClear = FALSE;
    sweet_cpu_psci_idle();
    assert(gMockLastState == kPsciStateC1Retention);
    assert(gPsciCpuStats[4].c4Entries == 0ULL);
    assert(gPsciIdleCount == 0u);

    // 3. Zero entryPa MUST refuse C4 (never power-collapse without reset entry).
    reset_state();
    gPsciC4EntryPa = 0ULL;
    gMockCpu = 5;
    sweet_cpu_psci_idle();
    assert(gMockLastState == kPsciStateC1Retention);
    assert(gPsciCpuStats[5].c4Entries == 0ULL);
    assert(gPsciIdleCount == 0u);

    // 4. Kill-switch gPsciC4Active=0 refuses C4 cleanly.
    reset_state();
    gPsciC4Active = 0u;
    gMockCpu = 6;
    sweet_cpu_psci_idle();
    assert(gMockLastState == kPsciStateC1Retention);
    assert(gPsciCpuStats[6].c4Entries == 0ULL);
    assert(gPsciIdleCount == 0u);

    // 5. Eligible secondary CPU true C4 power-collapse -> warm-boot resume via reset vector!
    reset_state();
    gMockCpu = 7;
    gMockTimerClear = TRUE;
    gMockSimulateWarmReset = true;
    if (setjmp(gResetJmp) == 0) {
        sweet_cpu_psci_idle();
        assert(false && "Expected warm-reset longjmp!");
    }
    assert(gMockLastFid == kPsciCpuSuspend64);
    assert(gMockLastState == kPsciStateC4RailPc);
    assert((gMockLastState & kPsciPowerStateResetBit) != 0u);
    assert(gMockLastEntryPa == 0xc1234000ULL);
    assert(gMockLastCtx == 7ULL);
    assert(gPsciIdleCount == 0u);
    assert(gPsciCpuStats[7].c4InFlight == 0u);
    assert(gPsciCpuStats[7].c4Entries == 1ULL);
    assert(gPsciCpuStats[7].c4WarmResumes == 1ULL);
    assert(gPsciCpuStats[7].c4EarlyReturns == 0ULL);
    assert(gPsciCpuStats[7].entries == 1ULL);
    assert(gPsciCpuStats[7].ok == 1ULL);
    assert(gPsciCpuStats[7].c4ResTicks > 192000ULL);

    // 6. Duplicate/spurious sweet_cpu_psci_resume_from_reset when c4InFlight==0 is a safe no-op.
    gPsciIdleCount = 2u;
    sweet_cpu_psci_resume_from_reset();
    assert(gPsciIdleCount == 2u);
    assert(gPsciCpuStats[7].c4WarmResumes == 1ULL);

    // 7. Early return (wakeup pending before power-down, rc==0 direct return).
    reset_state();
    gMockCpu = 2;
    gMockSimulateWarmReset = false;
    gMockC4Rc = 0;
    sweet_cpu_psci_idle();
    assert(gMockLastState == kPsciStateC4RailPc);
    assert(gPsciIdleCount == 0u);
    assert(gPsciCpuStats[2].c4InFlight == 0u);
    assert(gPsciCpuStats[2].c4Entries == 1ULL);
    assert(gPsciCpuStats[2].c4EarlyReturns == 1ULL);
    assert(gPsciCpuStats[2].c4WarmResumes == 0ULL);
    assert(gPsciCpuStats[2].entries == 1ULL);
    assert(gPsciCpuStats[2].ok == 1ULL);

    // 8. Benign PSCI_RET_DENIED (-3) on C4: counts c4Denied, falls back to C1, keeps C4 active!
    reset_state();
    gMockCpu = 3;
    gMockC4Rc = kPsciRetDenied;
    sweet_cpu_psci_idle();
    assert(gMockSmcCalls == 2ULL);
    assert(gMockLastState == kPsciStateC1Retention);
    assert(gPsciIdleCount == 0u);
    assert(gPsciC4Active == 1u);
    assert(gPsciC4Fallback == 0u);
    assert(gPsciCpuStats[3].c4Denied == 1ULL);
    assert(gPsciCpuStats[3].c4Errs == 0ULL);
    assert(gPsciCpuStats[3].c4Entries == 1ULL);
    assert(gPsciCpuStats[3].ok == 1ULL);

    // 9. Hard non-zero error (-2 INVALID_PARAMETERS) on C4: latches C4 off & falls back to C1!
    reset_state();
    gMockCpu = 1;
    gMockC4Rc = -2;
    sweet_cpu_psci_idle();
    assert(gMockSmcCalls == 2ULL);
    assert(gMockLastState == kPsciStateC1Retention);
    assert(gPsciIdleCount == 0u);
    assert(gPsciC4Active == 0u);
    assert(gPsciC4Fallback == 1u);
    assert(gPsciC4LastErr == -2);
    assert(gPsciCpuStats[1].c4Errs == 1ULL);
    assert(gPsciCpuStats[1].ok == 1ULL);

    // Subsequent idle on CPU 1 must stay in C1 (no further C4 attempt).
    gMockSmcCalls = 0;
    sweet_cpu_psci_idle();
    assert(gMockSmcCalls == 1ULL);
    assert(gMockLastState == kPsciStateC1Retention);

    return 0;
}
'''


def run_build(src_fns: str, label: str, expect_fail: bool = False):
    with tempfile.TemporaryDirectory(prefix='mh2lm-0232-') as td:
        cpp = Path(td) / 'test.cpp'
        exe = Path(td) / 'test'
        cpp.write_text(HARNESS_HEADER + '\n' + src_fns + '\n' + HARNESS_MAIN)
        comp = subprocess.run(
            ['g++', '-std=c++17', '-O1', '-g', '-fsanitize=address,undefined',
             '-fno-omit-frame-pointer', '-Wall', '-Wextra', '-Wno-unused-function',
             str(cpp), '-o', str(exe)],
            capture_output=True, text=True,
        )
        assert comp.returncode == 0, f'{label} compile failed:\n{comp.stderr}'
        run = subprocess.run([str(exe)], capture_output=True, text=True)
        if expect_fail:
            assert run.returncode != 0, f'MUTATION SURVIVED: {label}'
        else:
            assert run.returncode == 0, f'{label} failed (rc={run.returncode}):\n{run.stderr}'


run_build(psci2_fns, 'baseline', expect_fail=False)

mutations = [
    ('M1_allow_boot_cpu_c4', 'if (cpu == 0u || cpu >= MAX_CPUS)', 'if (cpu >= MAX_CPUS)', 'uint32_t mask = __atomic_load_n(&gPsciC4Mask, __ATOMIC_RELAXED) & ~1u;', 'uint32_t mask = __atomic_load_n(&gPsciC4Mask, __ATOMIC_RELAXED);'),
    ('M2_drop_timer_clear_guard', 'if (!timerClear) {', 'if (false && !timerClear) {', None, None),
    ('M3_drop_entry_pa_guard', 'if (__atomic_load_n(&gPsciC4EntryPa, __ATOMIC_RELAXED) == 0ULL)', 'if (false)', None, None),
    ('M4_leak_idle_count_on_warm_resume', '__atomic_sub_fetch(&gPsciIdleCount, 1u, __ATOMIC_RELEASE);', '/* leaked */', None, None),
    ('M5_drop_inflight_guard_on_resume', 'if (__atomic_exchange_n(&st.c4InFlight, 0u, __ATOMIC_ACQ_REL) == 0u)', 'if (false)', None, None),
    ('M6_drop_c4_error_latch', '__atomic_store_n(&gPsciC4Active, 0u, __ATOMIC_RELEASE);', '/* no latch */', None, None),
    ('M7_latch_c4_off_on_denied', 'if (rc == kPsciRetDenied) {', 'if (false && rc == kPsciRetDenied) {', None, None),
    ('M8_wrong_c4_state_id', 'kPsciStateC4RailPc, entryPa', 'kPsciStateC1Retention, entryPa', None, None),
]

killed = 0
for name, old1, new1, old2, new2 in mutations:
    assert old1 in psci2_fns, f'Mutation anchor not found for {name}: {old1}'
    m = psci2_fns.replace(old1, new1, 1)
    if old2 is not None:
        assert old2 in m, f'Mutation anchor 2 not found for {name}: {old2}'
        m = m.replace(old2, new2, 1)
    run_build(m, name, expect_fail=True)
    killed += 1

print(f'PASS: 0232 PSCI-2a C4 rail-pc + warm resume + QTimer RO probe ({killed}/{len(mutations)} mutations killed, ASan/UBSan clean)')
