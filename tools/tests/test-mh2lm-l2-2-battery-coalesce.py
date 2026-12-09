#!/usr/bin/env python3
"""Host ASan/UBSan + mutation test for 0223:
  - L2-2 SweetBattery IRQ storm coalescing (battery-chgr / battery-usbin-uv)
    + SweetSpmiInterruptMux noisy battery route log rate-limiting
  - C8-03a Apps RSC DRV2 SLEEP/WAKE TCS 0-write baseline probe
  - PSCI-0 SweetCPU read-only SMCCC capability discovery
"""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit('usage: test-mh2lm-l2-2-battery-coalesce.py XNU_TREE')

xnu = Path(sys.argv[1]).resolve()
arm = xnu / 'iokit/Kernel/arm'
batt_cpp = (arm / 'SweetBattery.cpp').read_text()
mux_cpp = (arm / 'SweetSpmiInterruptMux.cpp').read_text()
probe_cpp = (arm / 'SweetPlatformProbe.cpp').read_text()
cpu_cpp = (arm / 'SweetCPU.cpp').read_text()

# ---- 1. Static invariants ----
assert 'planID=L2-2 phase=coalesce' in batt_cpp
assert 'planID=L2-2 phase=flush' in batt_cpp
assert 'sweetbattcoalesce' in batt_cpp
assert 'bool noisyBattStorm = (route.group == MUX_BATTERY &&' in mux_cpp
assert 'planID=C8-03a drv=2' in probe_cpp
assert '*(volatile' not in probe_cpp, 'SweetPlatformProbe must stay strictly 0-write'
assert 'planID=PSCI-0 ver=%u.%u' in cpu_cpp
assert 'kPsciCpuSuspend64  = 0xC4000001ULL;' in cpu_cpp
assert 'kPsciFeatures      = 0x8400000AULL;' in cpu_cpp
# PSCI-0 must NEVER actually invoke CPU_SUSPEND as fid in SweetCPU.cpp
probe_body = cpu_cpp[cpu_cpp.index('sweet_psci_probe_capabilities(void)'):cpu_cpp.index('class SweetCPU')]
assert 'sweet_psci_call(kPsciCpuSuspend64' not in probe_body, 'PSCI-0 probe must stay strictly read-only'
print('PASS: static L2-2, C8-03a (0-write), and PSCI-0 (0-transition) invariants')

# ---- 2. Extract real SweetBattery::irqAction + timerFired + stopPolling ----
def extract_func(src, sig):
    idx = src.index(sig)
    brace = src.index('{', idx)
    depth = 0
    for i in range(brace, len(src)):
        if src[i] == '{':
            depth += 1
        elif src[i] == '}':
            depth -= 1
            if depth == 0:
                return src[idx:i + 1]
    raise RuntimeError(f'unclosed {sig}')

def run_l2_2(batt_src):
    irq_fn = extract_func(batt_src, 'void\nSweetBattery::irqAction(')
    timer_fn = extract_func(batt_src, 'void\nSweetBattery::timerFired(')
    stop_fn = extract_func(batt_src, 'IOReturn\nSweetBattery::stopPolling(')
    harness = r'''
#define ARM64_BOARD_CONFIG_MH2LM 1
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

static std::vector<std::string> gLogs;
static void IOLog(const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    assert(n > 0 && n < 254);
    gLogs.emplace_back(buf);
}
#define SWEET_LOG_INFO(...) IOLog(__VA_ARGS__)
#define SWEET_LOG_ERROR(...) IOLog(__VA_ARGS__)
#define SWEET_LOG_SINK IOLog

typedef int IOReturn;
enum { kIOReturnSuccess = 0, kIOReturnBadArgument = -1 };
enum {
    SWEET_MUX_READY            = 1u << 16,
    SWEET_MUX_FAILED           = 1u << 17,
    SWEET_BATT_IRQ_USB         = 1u << 0,
    SWEET_BATT_IRQ_CHG         = 1u << 1,
    SWEET_BATT_IRQ_MSOC        = 1u << 2,
    SWEET_BATT_IRQ_READY       = 1u << 3,
    SWEET_BATT_IRQ_SOURCE      = 1u << 4,
    SWEET_BATT_IRQ_FAULT       = 1u << 5,
    SWEET_BATT_IRQ_TYPEC       = 1u << 6,
    SWEET_BATT_IRQ_INPUT_FAULT = 1u << 7,
    SWEET_BATT_IRQ_WDOG        = 1u << 8,
    SWEET_BATT_IRQ_TEMP        = 1u << 9,
    SWEET_BATT_IRQ_ALL         = 0x3ffu,
    SB_R_HARDWARE              = 1u,
    SWEET_BATT_POLL_MS         = 2000u,
};

static uint64_t gNowNs = 1000000000ULL;
static void clock_get_uptime(uint64_t *t) { *t = gNowNs; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }

struct OSObject { virtual ~OSObject() = default; };
template <typename T> T *OSDynamicCastImpl(OSObject *o) { return dynamic_cast<T *>(o); }
#define OSDynamicCast(T, o) OSDynamicCastImpl<T>(o)

struct IOTimerEventSource {
    uint32_t lastTimeoutMs = 0;
    int setCalls = 0;
    int cancelCalls = 0;
    void setTimeoutMS(uint32_t ms) { lastTimeoutMs = ms; setCalls++; }
    void cancelTimeout() { cancelCalls++; }
    void disable() {}
};
struct IOInterruptEventSource { void disable() {} };
struct SweetSpmiMuxClient { void detach() {} };
struct SweetAdc5Client { void invalidate() {} };

struct SweetBattery : public OSObject {
    struct { bool fault = false; unsigned faultReasons = 0; } fController;
    unsigned fRuntimeMode = 3, fRuntimeInputEvents = 0;
    bool fWatchdogPending = false, fRunning = true, fIrqAttached = true, fIrqFailed = false;
    bool fSettlePending = false, fCoalescePending = false;
    unsigned fTempIrqs = 0, fIrqMode = 4, fIrqSamples = 0, fSettleBudget = 0;
    uint32_t fCoalesceMs = 1000u;
    uint64_t fLastStormSampleNs = 0;
    unsigned fCoalescedEvents = 0, fCoalescedDrops = 0;
    volatile unsigned fIrqPending = 0, fIrqNotifications = 0;
    volatile uint64_t fIrqNotifyTime = 0;
    IOTimerEventSource *fTimer = nullptr, *fMonitor = nullptr;
    IOInterruptEventSource *fIrqEvent = nullptr;
    SweetSpmiMuxClient *fMuxClient = nullptr;
    SweetAdc5Client *fAdcClient = nullptr;
    int pollCalls = 0;

    void tryAttachIrq() {}
    void failIrq(const char *) { fIrqFailed = true; }
    void stopRuntime() {}
    void publishAdc() {}
    void poll() { pollCalls++; }

    static void irqAction(OSObject *owner, IOInterruptEventSource *src, int count);
    static void timerFired(OSObject *owner, IOTimerEventSource *sender);
    static IOReturn stopPolling(OSObject *owner, void *, void *, void *, void *);
};
''' + '\n' + irq_fn + '\n' + timer_fn + '\n' + stop_fn + r'''
int main() {
    IOTimerEventSource timer;
    SweetBattery b;
    b.fTimer = &timer;

    // T1: First CHG|INPUT_FAULT edge fires immediately (0 ms delay)
    b.fIrqPending = SWEET_BATT_IRQ_CHG | SWEET_BATT_IRQ_INPUT_FAULT;
    b.fIrqNotifyTime = gNowNs;
    SweetBattery::irqAction(&b, nullptr, 1);
    assert(b.pollCalls == 1 && b.fIrqSamples == 1 && b.fCoalescedDrops == 0 && !b.fCoalescePending);

    // T2: 10 rapid storm hits at 100 ms intervals (< 1000 ms) are coalesced into 0 extra polls!
    for (int i = 1; i <= 9; ++i) {
        gNowNs += 100000000ULL; // +100 ms (total +900 ms < 1000 ms)
        b.fIrqPending = SWEET_BATT_IRQ_CHG | SWEET_BATT_IRQ_INPUT_FAULT;
        b.fIrqNotifyTime = gNowNs;
        SweetBattery::irqAction(&b, nullptr, 1);
    }
    assert(b.pollCalls == 1);
    assert(b.fCoalescedDrops == 9u);
    assert(b.fCoalescePending && timer.setCalls == 1 && timer.lastTimeoutMs == 900u);

    // T3: Deferred timer flush fires ONE clean poll with all coalesced bits!
    gNowNs += 100000000ULL;
    SweetBattery::timerFired(&b, &timer);
    assert(b.pollCalls == 2 && b.fIrqSamples == 2 && !b.fCoalescePending && b.fCoalescedEvents == 0u);
    assert(b.fRuntimeInputEvents == SWEET_BATT_IRQ_INPUT_FAULT);

    // T4: Safety / USB / Type-C / Temp IRQ bypasses coalescing immediately and folds pending storm bits!
    gNowNs += 50000000ULL; // +50 ms
    b.fIrqPending = SWEET_BATT_IRQ_INPUT_FAULT;
    SweetBattery::irqAction(&b, nullptr, 1);
    assert(b.pollCalls == 2 && b.fCoalescePending);

    gNowNs += 50000000ULL; // +100 ms total, USB unplug arrives -> immediate flush!
    b.fIrqPending = SWEET_BATT_IRQ_USB;
    SweetBattery::irqAction(&b, nullptr, 1);
    assert(b.pollCalls == 3 && !b.fCoalescePending && b.fCoalescedEvents == 0u);
    assert((b.fRuntimeInputEvents & SWEET_BATT_IRQ_USB) && (b.fRuntimeInputEvents & SWEET_BATT_IRQ_INPUT_FAULT));

    // T5: sweetbattcoalesce=0 disables throttling completely
    b.fCoalesceMs = 0u;
    gNowNs += 50000000ULL;
    b.fIrqPending = SWEET_BATT_IRQ_CHG;
    SweetBattery::irqAction(&b, nullptr, 1);
    assert(b.pollCalls == 4);

    // T6: stopPolling clears coalesce state cleanly
    b.fCoalescePending = true;
    b.fCoalescedEvents = SWEET_BATT_IRQ_CHG;
    assert(SweetBattery::stopPolling(&b, nullptr, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    assert(!b.fCoalescePending && b.fCoalescedEvents == 0u);

    std::printf("PASS: L2-2 SweetBattery storm coalescing T1..T6 (%zu log rows <= 254B)\n", gLogs.size());
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix='mh2lm-l2-2-') as d:
        src = Path(d) / 'test.cpp'
        exe = Path(d) / 'test'
        src.write_text(harness)
        r = subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-O1', '-g',
                            '-fsanitize=address,undefined', str(src), '-o', str(exe)],
                           capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f'compile failed:\n{r.stderr}')
        rr = subprocess.run([str(exe)], capture_output=True, text=True)
        return rr.returncode, rr.stdout + rr.stderr

rc, out = run_l2_2(batt_cpp)
assert rc == 0, f'L2-2 failed ({rc}):\n{out}'
print(out.strip())

# ---- 3. 6/6 Mutations Killed ----
mutations = [
    ('M1-disable-coalesce-gate',
     batt_cpp.replace('if (elapsedMs < (uint64_t)self->fCoalesceMs)', 'if (false)')),
    ('M2-coalesce-usb-irq-too',
     batt_cpp.replace('(pending & ~kStormMask) == 0u', 'true')),
    ('M3-skip-timer-schedule',
     batt_cpp.replace('self->fTimer->setTimeoutMS(remMs);', '(void)remMs;')),
    ('M4-skip-timer-flush',
     batt_cpp.replace('if (self->fIrqAttached && self->fCoalescePending && self->fCoalescedEvents)', 'if (false)')),
    ('M5-drop-coalesced-bits-on-bypass',
     batt_cpp.replace('pending |= self->fCoalescedEvents;', '(void)pending;')),
    ('M6-skip-stop-clear-coalesce',
     batt_cpp.replace('self->fCoalescePending = false;\n\tself->fCoalescedEvents = 0u;', '')),
]
for name, mut in mutations:
    assert mut != batt_cpp, f'mutation {name} had no effect'
    mrc, _ = run_l2_2(mut)
    assert mrc != 0, f'mutation {name} survived!'
print(f'PASS: {len(mutations)}/{len(mutations)} L2-2 mutations killed')
