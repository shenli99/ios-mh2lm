#!/usr/bin/env python3
"""
Host ASan/UBSan + static-invariant + mutation test for 0237 D2b + D3:
  - D2b: Early-boot 2-slot contiguous <4 GiB ZC pool in SweetSurface.cpp
  - D3:  Per-frame command-mode kickoff in SweetMDSS (TE-off -> autorefresh=0 -> TE-on,
         W1C/arm PP0_TX_DONE -> SRC0_ADDR -> CTL_FLUSH=1 -> CTL_START=1, immediate & next-TE
         completion, 100 ms timeout fallback restoring autorefresh without killing D1/D2,
         150 ms RD_PTR stall guard, pauseIRQ reset across L1-3 wake, sweetfbkick=0 kill-switch)
Usage: test-mh2lm-d3-kickoff.py EXTRACTED_XNU
"""
from pathlib import Path
import os, re, subprocess, sys, tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)
root = Path(sys.argv[1]).resolve()
arm = root / 'iokit/Kernel/arm'

surf_h = (arm / 'SweetSurface.h').read_text()
surf_cpp = (arm / 'SweetSurface.cpp').read_text()
hdr = (arm / 'SweetDisplayBackend.h').read_text()
mdss = (arm / 'SweetMDSS.cpp').read_text()
irq = (arm / 'SweetMDSSIRQ.inc').read_text()
scan = (arm / 'SweetMDSSScanout.inc').read_text()
fbperf = (arm / 'SweetFBPerf.inc').read_text()

# --- Static invariants (D2b + D3) ---
assert 'int8_t                    scanoutPoolSlot;' in surf_h
for s in ('SWEET_SURFACE_ZC_POOL_SLOTS', 'SWEET_SURFACE_ZC_POOL_BYTES',
          'sweet_surface_init_zc_pool', 'sweet_surface_alloc_contig32',
          'SWEET SURF ZC: planID=D2b phase=pool-init',
          's->scanoutPoolSlot = -1;', 'sweet_zc_pool[poolSlot].inUse = false;'):
    assert s in surf_cpp, f'Missing D2b invariant in SweetSurface.cpp: {s}'
for s in ('kickoffCount', 'kickoffFallbacks', 'kickoffEnabled', 'kickoffActive', 'kickoffFallback'):
    assert s in hdr, f'Missing {s} in SweetDisplayBackend.h'
for s in ('sweetfbkick', 'fKickoffEnabled', 'fKickoffActive', 'fKickoffFallback'):
    assert s in mdss, f'Missing {s} in SweetMDSS.cpp'
for s in ('SWEET MDSS KICK: planID=D3 phase=enable autorefresh=0 ctl-start=1',
          'SWEET MDSS KICK: planID=D3 phase=fallback reason=timeout',
          'SWEET MDSS KICK: planID=D3 phase=fallback reason=rdptr-stall',
          'fKickoffActive=false;'):
    assert s in irq, f'Missing {s} in SweetMDSSIRQ.inc'
assert 'dp_wr(s->dp_ctl,0x1c,1u);' in scan
assert 'SWEET FB KICK: planID=D3 phase=stats' in fbperf

for txt in (surf_cpp, irq, fbperf):
    for s in re.findall(r'"(SWEET [A-Z ]+: planID=D(?:2b|3)[^"]*)"', txt):
        assert len(s) <= 220, f'Log format too long ({len(s)}): {s}'
print('Static invariants: OK')

# Extract the real D3 logic directly from SweetMDSSIRQ.inc and SweetMDSSScanout.inc
def extract_fn(src, sig):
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

def build_harness(irq_src, scan_src):
    complete_fn = extract_fn(irq_src, 'void\nSweetMDSS::completeFlipLocked(')
    pause_fn = extract_fn(irq_src, 'void\nSweetMDSS::pauseIRQ(')
    irq_fn = extract_fn(irq_src, 'void\nSweetMDSS::irqAction(')
    timer_fn = extract_fn(irq_src, 'void\nSweetMDSS::irqTimerAction(')
    submit_fn = extract_fn(scan_src, 'IOReturn\nSweetMDSS::flipSubmitAction(')
    status_fn = extract_fn(scan_src, 'IOReturn\nSweetMDSS::flipStatusAction(')

    code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using IOReturn = uint32_t;
using vm_offset_t = uintptr_t;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnBadArgument = 0xe00002c2,
 kIOReturnUnsupported = 0xe00002c7, kIOReturnNotReady = 0xe00002d8,
 kIOReturnBusy = 0xe00002d5, kIOReturnAborted = 0xe00002eb;
#define MDSS_IRQ_BIT (1u<<19)
#define MDSS_RDPTR_BIT (1u<<2)
#define MDSS_PP0_DONE_BIT (1u<<8)
#define SWEET_LOG_INFO(...) do {} while (0)
#define SWEET_LOG_WARN(...) do { ++warnLogs; } while (0)
#define SWEET_LOG_ERROR(...) do { ++errLogs; } while (0)

static unsigned warnLogs = 0, errLogs = 0, gMdssPanicDisplayOn = 1;
static uint64_t gNowNs = 1000000000ULL;
static uint64_t mach_absolute_time() { return gNowNs; }
static uint64_t mdss_irq_ns(uint64_t t) { return t; }
static uint64_t scanout_now() { return gNowNs; }

struct RegWrite { vm_offset_t base; uint32_t off, val; };
static std::vector<RegWrite> gWrites;

struct MemMap {
 uint32_t regs[0x4000 / 4]{};
 vm_offset_t getVirtualAddress() { return (vm_offset_t)regs; }
};

static uint32_t dp_rd(vm_offset_t base, uint32_t off) {
 return *(volatile uint32_t *)(base + off);
}
static void dp_wr(vm_offset_t base, uint32_t off, uint32_t val) {
 gWrites.push_back({base, off, val});
 *(volatile uint32_t *)(base + off) = val;
}

struct OSObject {};
struct IOInterruptEventSource {};
struct IOTimerEventSource {
 unsigned lastMs = 0; bool cancelled = false;
 void setTimeoutMS(unsigned ms) { lastMs = ms; cancelled = false; }
 void cancelTimeout() { cancelled = true; }
};
struct SweetScanoutPool {
 uint64_t pa[2]{0xc3d00000ULL, 0xc4800000ULL};
 uint64_t physical(unsigned i) const { return pa[i]; }
};
enum { SweetScanoutIdle = 0, SweetScanoutActive = 2 };
enum { SweetVsyncWaiting = 0, SweetVsyncFrame = 1, SweetVsyncOff = 2 };
struct SweetScanoutStatus { uint64_t address = 0; };
struct SweetFlipStatus {
 uint64_t submittedSeq, completedSeq, activeAddress, ppDoneCount, flipCount, timeouts;
 uint64_t kickoffCount, kickoffFallbacks;
 bool enabled, inFlight, latched, fallback;
 bool kickoffEnabled, kickoffActive, kickoffFallback;
};
struct SweetVsyncChannel {
 unsigned publishes = 0, flipEvents = 0;
 uint64_t lastFlipSeq = 0, lastFlipAddr = 0;
 void publish(uint64_t, uint64_t, unsigned, uint64_t seq = 0, uint64_t addr = 0, bool fe = false) {
  ++publishes;
  if (fe) { ++flipEvents; lastFlipSeq = seq; lastFlipAddr = addr; }
 }
};

struct SweetMDSS : OSObject {
 enum { IrqIdle = 0, IrqArmed = 1, IrqPending = 2, IrqFailed = 3, IrqStopped = 4 };
 enum { PanelOff = 0, PanelOn = 1 };
 enum { CoreIdle = 0 };
 MemMap mapTop, mapTear, mapGic, mapSspp, mapCtl, mapIntf1, mapIntf2;
 MemMap *fMaps[12]{};
 vm_offset_t dp_sspp = 0, dp_ctl = 0, dp_intf1 = 0, dp_intf2 = 0;
 bool fAccepting = true, fInactive = false, fIrqDisplayOn = true, fSourceOwned = true, fIrqClaimed = true;
 bool fGicTouched = true, fScanoutTouched = true, fLifecycleEnabled = false;
 unsigned fPanelState = PanelOn, fScanoutState = SweetScanoutActive;
 unsigned fIrqState = IrqArmed, fIrqPhase = 2, fIrqMode = 2, fCorePhase = CoreIdle;
 unsigned fFallbackRequested = 0, fProbeHits = 1;
 uint64_t fIrqTicks = 1000000000ULL, fStormStartNs = 1000000000ULL, fLastTopNs = 0;
 uint64_t fLastFrameNs = 1000000000ULL, fFrameTicks = 1000000000ULL, fWindowStartNs = 1000000000ULL;
 uint64_t fFrameCount = 10, fEpochFrames = 10;
 unsigned fStormFrames = 0, fWindowFrames = 0, fIntervalCount = 0, fIntervalDropped = 0;
 uint32_t fIntervals[64]{};
 SweetScanoutPool fPoolObj;
 SweetScanoutPool *fHardwarePool = &fPoolObj;
 SweetScanoutStatus fScanoutStatus;
 SweetVsyncChannel fChanObj;
 SweetVsyncChannel *fVsyncChannel = &fChanObj;
 IOTimerEventSource fTimerObj;
 IOTimerEventSource *fIrqTimer = &fTimerObj;

 bool fFlipEnabled = true, fFlipInFlight = false, fFlipLatched = false, fFlipFallback = false;
 bool fKickoffEnabled = true, fKickoffActive = false, fKickoffFallback = false;
 uint64_t fActiveScanoutPA = 0xc3d00000ULL, fFlipPendingPA = 0, fFlipNextSeq = 0;
 uint64_t fFlipPendingSeq = 0, fFlipCompletedSeq = 0;
 uint64_t fFlipSubmitFrame = 0, fFlipLatchFrame = 0, fFlipDeadlineNs = 0;
 uint64_t fFlipCount = 0, fFlipPpDoneCount = 0, fFlipTimeouts = 0;
 uint64_t fKickoffCount = 0, fKickoffFallbacks = 0;
 unsigned fPpDoneStormFrames = 0;
 bool fIrqFailed = false;
 unsigned fVsyncPublished = 0;

 struct FlipSubmitReq { uint64_t physAddr; uint32_t stride, cropX, cropY; uint64_t seq; };

 SweetMDSS() {
  fMaps[9] = &mapTop; fMaps[10] = &mapTear; fMaps[11] = &mapGic;
  dp_sspp = mapSspp.getVirtualAddress();
  dp_ctl = mapCtl.getVirtualAddress();
  dp_intf1 = mapIntf1.getVirtualAddress();
  dp_intf2 = mapIntf2.getVirtualAddress();
  dp_wr(mapTop.getVirtualAddress(), 0x10, 1u);
  dp_wr(mapTear.getVirtualAddress(), 0, MDSS_RDPTR_BIT);
  dp_wr(dp_intf1, 0x288, 0x180087u);
  dp_wr(dp_intf1, 0x2b4, 0x80000001u);
  gWrites.clear();
 }
 bool isInactive() const { return fInactive; }
 bool dp_clocks_on() const { return true; }
 bool coreReady() const { return true; }
 bool lifecycleBusy() const { return false; }
 bool configureIRQ() { return true; }
 bool armIRQ() { return true; }
 bool waitIRQ() { return true; }
 void reportIRQ(bool) {}
 void setProperty(const char *, bool) {}
 void failIRQ(const char *) { fIrqFailed = true; fIrqState = IrqFailed; }
 void publishVsync(unsigned s) { ++fVsyncPublished; fChanObj.publish(fFrameCount, fFrameTicks, s, fFlipCompletedSeq, activeScanoutPhys(), false); }
 uint64_t activeScanoutPhys(void) const {
  return fActiveScanoutPA ? fActiveScanoutPA : (fHardwarePool ? fHardwarePool->physical(0) : 0ULL);
 }
 void completeFlipLocked(const vm_offset_t top);
 void pauseIRQ(void);
 static void irqAction(OSObject *, IOInterruptEventSource *, int);
 static void irqTimerAction(OSObject *, IOTimerEventSource *);
 static IOReturn flipSubmitAction(OSObject *, void *, void *, void *, void *);
 static IOReturn flipStatusAction(OSObject *, void *, void *, void *, void *);
};

''' + complete_fn + '\n' + pause_fn + '\n' + irq_fn + '\n' + timer_fn + '\n' + submit_fn + '\n' + status_fn + r'''

static void fireRdPtr(SweetMDSS &m, bool clearCtlFlush = true) {
 gNowNs += 16667000ULL;
 m.fIrqTicks = gNowNs;
 m.fIrqState = SweetMDSS::IrqPending;
 if (clearCtlFlush) {
  *(volatile uint32_t *)(m.dp_ctl + 0x18) = 0;
  *(volatile uint32_t *)(m.dp_ctl + 0x1c) = 0;
 }
 *(volatile uint32_t *)(m.mapTear.getVirtualAddress() + 4) = MDSS_RDPTR_BIT;
 SweetMDSS::irqAction(&m, nullptr, 0);
 *(volatile uint32_t *)(m.mapTear.getVirtualAddress() + 4) = 0;
}

static void firePpDone(SweetMDSS &m, bool clearCtlFlush = true) {
 gNowNs += 10000000ULL;
 m.fIrqTicks = gNowNs;
 m.fIrqState = SweetMDSS::IrqPending;
 if (clearCtlFlush) {
  *(volatile uint32_t *)(m.dp_ctl + 0x18) = 0;
  *(volatile uint32_t *)(m.dp_ctl + 0x1c) = 0;
 }
 *(volatile uint32_t *)(m.mapTop.getVirtualAddress() + 0x1014) = MDSS_PP0_DONE_BIT;
 SweetMDSS::irqAction(&m, nullptr, 0);
 *(volatile uint32_t *)(m.mapTop.getVirtualAddress() + 0x1014) = 0;
}

int main() {
 // --- T1: First completed flip transitions TE-off -> auto=0 -> TE-on & activates D3 ---
 {
  SweetMDSS m; warnLogs = errLogs = 0;
  SweetMDSS::FlipSubmitReq req{0xc4800000ULL, 4608, 22, 48, 0};
  assert(SweetMDSS::flipSubmitAction(&m, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess);
  assert(req.seq == 1 && !m.fKickoffActive && m.fKickoffCount == 0);
  // First flip runs under autorefresh=0x80000001 -> RD_PTR latches -> PP0_TX_DONE completes
  fireRdPtr(m, true);
  assert(m.fFlipLatched && dp_rd(m.mapTop.getVirtualAddress(), 0x1010) == MDSS_PP0_DONE_BIT);
  gWrites.clear();
  firePpDone(m, true);
  assert(!m.fIrqFailed && m.fFlipCompletedSeq == 1 && m.fActiveScanoutPA == 0xc4800000ULL);
  assert(m.fKickoffActive && dp_rd(m.dp_intf1, 0x2b4) == 0u && dp_rd(m.dp_intf1, 0x288) == 0x180087u);
  // Verify exact Qualcomm TE-off -> autorefresh=0 -> TE-on register write ordering!
  int idxTeOff = -1, idxAutoOff = -1, idxTeOn = -1;
  for (int i = 0; i < (int)gWrites.size(); ++i) {
   if (gWrites[i].base == m.dp_intf1 && gWrites[i].off == 0x288 && gWrites[i].val == (0x180087u & ~(1u << 20))) idxTeOff = i;
   if (gWrites[i].base == m.dp_intf1 && gWrites[i].off == 0x2b4 && gWrites[i].val == 0u) idxAutoOff = i;
   if (gWrites[i].base == m.dp_intf1 && gWrites[i].off == 0x288 && gWrites[i].val == 0x180087u) idxTeOn = i;
  }
  assert(idxTeOff >= 0 && idxAutoOff > idxTeOff && idxTeOn > idxAutoOff);

  // --- T2a: Per-frame kickoff submit writes W1C -> ARM PP0 -> SRC0 -> FLUSH -> START ---
  gWrites.clear();
  SweetMDSS::FlipSubmitReq req2{0xc6000000ULL, 4608, 22, 48, 0};
  assert(SweetMDSS::flipSubmitAction(&m, &req2, nullptr, nullptr, nullptr) == kIOReturnSuccess);
  assert(req2.seq == 2 && m.fKickoffCount == 1 && m.fFlipLatched);
  int idxW1c = -1, idxArm = -1, idxSrc = -1, idxFlush = -1, idxStart = -1;
  for (int i = 0; i < (int)gWrites.size(); ++i) {
   if (gWrites[i].base == m.mapTop.getVirtualAddress() && gWrites[i].off == 0x1018 && gWrites[i].val == MDSS_PP0_DONE_BIT) idxW1c = i;
   if (gWrites[i].base == m.mapTop.getVirtualAddress() && gWrites[i].off == 0x1010 && gWrites[i].val == MDSS_PP0_DONE_BIT) idxArm = i;
   if (gWrites[i].base == m.dp_sspp && gWrites[i].off == 0x14 && gWrites[i].val == 0xc6000000u) idxSrc = i;
   if (gWrites[i].base == m.dp_ctl && gWrites[i].off == 0x18 && gWrites[i].val == 1u) idxFlush = i;
   if (gWrites[i].base == m.dp_ctl && gWrites[i].off == 0x1c && gWrites[i].val == 1u) idxStart = i;
  }
  assert(idxW1c >= 0 && idxArm > idxW1c && idxSrc > idxArm && idxFlush > idxSrc && idxStart > idxFlush);
  // Immediate-TE case: PP0_TX_DONE fires without extra RD_PTR
  firePpDone(m, true);
  assert(!m.fIrqFailed && !m.fFlipInFlight && m.fFlipCompletedSeq == 2 && m.fActiveScanoutPA == 0xc6000000ULL);
  assert(m.fChanObj.flipEvents == 2 && dp_rd(m.mapTop.getVirtualAddress(), 0x1010) == 0u);

  // --- T2b: Next-TE case: RD_PTR arrives first while armed, leaves PP0_TX_DONE armed, then PP0 completes ---
  SweetMDSS::FlipSubmitReq req3{0xc7000000ULL, 4608, 22, 48, 0};
  assert(SweetMDSS::flipSubmitAction(&m, &req3, nullptr, nullptr, nullptr) == kIOReturnSuccess);
  assert(m.fKickoffCount == 2);
  fireRdPtr(m, true);
  assert(!m.fIrqFailed && m.fFlipInFlight && dp_rd(m.mapTop.getVirtualAddress(), 0x1010) == MDSS_PP0_DONE_BIT);
  firePpDone(m, true);
  assert(!m.fIrqFailed && !m.fFlipInFlight && m.fFlipCompletedSeq == 3 && m.fActiveScanoutPA == 0xc7000000ULL);

  // --- T3: pauseIRQ (Display OFF / L1-3) resets fKickoffActive; wake re-enables cleanly ---
  m.pauseIRQ();
  assert(!m.fKickoffActive && !m.fFlipInFlight);
  // Simulate wake restoring autorefresh=0x80000001
  dp_wr(m.dp_intf1, 0x2b4, 0x80000001u);
  dp_wr(m.mapTear.getVirtualAddress(), 0, MDSS_RDPTR_BIT);
  m.fIrqState = SweetMDSS::IrqArmed;
  SweetMDSS::FlipSubmitReq req4{0xc3d00000ULL, 4608, 22, 48, 0};
  assert(SweetMDSS::flipSubmitAction(&m, &req4, nullptr, nullptr, nullptr) == kIOReturnSuccess);
  fireRdPtr(m, true);
  firePpDone(m, true);
  assert(m.fKickoffActive && dp_rd(m.dp_intf1, 0x2b4) == 0u);

  SweetFlipStatus st{};
  SweetMDSS::flipStatusAction(&m, &st, nullptr, nullptr, nullptr);
  assert(st.kickoffEnabled && st.kickoffActive && !st.kickoffFallback && st.kickoffCount == 2 && st.kickoffFallbacks == 0);
 }

 // --- T4: 100 ms timeout under D3 falls back ONLY D3 (restores autorefresh), keeps D1/D2 alive! ---
 {
  SweetMDSS m; warnLogs = errLogs = 0;
  m.fKickoffActive = true;
  dp_wr(m.dp_intf1, 0x2b4, 0u);
  SweetMDSS::FlipSubmitReq req{0xc6000000ULL, 4608, 22, 48, 0};
  assert(SweetMDSS::flipSubmitAction(&m, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess);
  gNowNs += 110000000ULL;
  m.fLastFrameNs = gNowNs; // RD_PTR alive, only CTL_START didn't finish
  SweetMDSS::irqTimerAction(&m, &m.fTimerObj);
  assert(!m.fKickoffActive && m.fKickoffFallback && m.fKickoffFallbacks == 1);
  assert(!m.fFlipFallback && m.fFlipInFlight && !m.fFlipLatched); // D1 still alive!
  assert(dp_rd(m.dp_intf1, 0x2b4) == 0x80000001u && dp_rd(m.dp_ctl, 0x18) == 1u);
  assert(warnLogs >= 1 && errLogs == 0);
  // Flip now completes under restored autorefresh!
  fireRdPtr(m, true);
  firePpDone(m, true);
  assert(!m.fFlipInFlight && m.fFlipCompletedSeq == 1 && !m.fKickoffActive);
 }

 // --- T5: 150 ms RD_PTR stall guard restores autorefresh BEFORE 250 ms watchdog! ---
 {
  SweetMDSS m; warnLogs = errLogs = 0;
  m.fKickoffActive = true;
  dp_wr(m.dp_intf1, 0x2b4, 0u);
  m.fLastFrameNs = gNowNs;
  gNowNs += 160000000ULL;
  SweetMDSS::irqTimerAction(&m, &m.fTimerObj);
  assert(!m.fIrqFailed && !m.fKickoffActive && m.fKickoffFallback && m.fKickoffFallbacks == 1);
  assert(dp_rd(m.dp_intf1, 0x2b4) == 0x80000001u && warnLogs >= 1);
 }

 // --- T6: sweetfbkick=0 kill-switch keeps autorefresh=0x80000001 and never writes CTL_START ---
 {
  SweetMDSS m; m.fKickoffEnabled = false;
  SweetMDSS::FlipSubmitReq req{0xc4800000ULL, 4608, 22, 48, 0};
  assert(SweetMDSS::flipSubmitAction(&m, &req, nullptr, nullptr, nullptr) == kIOReturnSuccess);
  fireRdPtr(m, true);
  firePpDone(m, true);
  assert(!m.fKickoffActive && dp_rd(m.dp_intf1, 0x2b4) == 0x80000001u);
  gWrites.clear();
  SweetMDSS::FlipSubmitReq req2{0xc3d00000ULL, 4608, 22, 48, 0};
  assert(SweetMDSS::flipSubmitAction(&m, &req2, nullptr, nullptr, nullptr) == kIOReturnSuccess);
  for (auto &w : gWrites) assert(!(w.base == m.dp_ctl && w.off == 0x1c));
 }

 puts("ALL D2b/D3 KICKOFF TESTS PASSED!");
 return 0;
}
'''
    return code

def run_test(cpp_code, expect_pass=True, label='baseline'):
    with tempfile.TemporaryDirectory(prefix='mh2lm-d3-') as td:
        td = Path(td)
        cpp = td / 'test.cpp'; binp = td / 'test'
        cpp.write_text(cpp_code)
        flags = ['-std=c++17', '-g', '-fsanitize=address,undefined', '-fno-omit-frame-pointer']
        c = subprocess.run([os.environ.get('CXX', 'clang++-19'), *flags, str(cpp), '-o', str(binp)],
                           capture_output=True, text=True)
        if c.returncode != 0:
            if expect_pass:
                print(f'COMPILE FAIL [{label}]:\n{c.stderr[:3000]}'); sys.exit(1)
            return False
        r = subprocess.run([str(binp)],
                           env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0', UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1'),
                           capture_output=True, text=True, timeout=60)
        if expect_pass:
            if r.returncode != 0:
                print(f'FAIL [{label}]: rc={r.returncode}\n{r.stdout}\n{r.stderr}'); sys.exit(1)
            print(r.stdout.strip()); return True
        return r.returncode != 0

run_test(build_harness(irq, scan), expect_pass=True, label='baseline')

mutations = [
    ('MUT_SKIP_TE_OFF_BEFORE_AUTO_OFF', irq.replace('dp_wr(dp_intf1,0x288,te&~(1u<<20));', '/* mutated */'), scan),
    ('MUT_SKIP_TE_RECONNECT', irq.replace('dp_wr(dp_intf1,0x288,te);', '/* mutated */'), scan),
    ('MUT_SKIP_PAUSE_RESET_KICK', irq.replace('fFlipInFlight=false; fFlipLatched=false; fKickoffActive=false;', 'fFlipInFlight=false; fFlipLatched=false;'), scan),
    ('MUT_TIMEOUT_KILLS_D1', irq.replace('if (self->fKickoffActive) {', 'if (false && self->fKickoffActive) {'), scan),
    ('MUT_NO_RDPTR_STALL_GUARD', irq.replace('if (self->fKickoffActive && now-self->fLastFrameNs>150000000ULL)', 'if (false && self->fKickoffActive && now-self->fLastFrameNs>150000000ULL)'), scan),
    ('MUT_SKIP_CTL_START', irq, scan.replace('dp_wr(s->dp_ctl,0x1c,1u);', '/* mutated */')),
    ('MUT_ARM_PP0_AFTER_START', irq, scan.replace(
        'dp_wr(top,0x1010,MDSS_PP0_DONE_BIT);\n  dp_wr(s->dp_sspp,0x14,(uint32_t)r->physAddr);\n  dp_wr(s->dp_ctl,0x18,1u);\n  dp_wr(s->dp_ctl,0x1c,1u);',
        'dp_wr(s->dp_sspp,0x14,(uint32_t)r->physAddr);\n  dp_wr(s->dp_ctl,0x18,1u);\n  dp_wr(s->dp_ctl,0x1c,1u);\n  dp_wr(top,0x1010,MDSS_PP0_DONE_BIT);')),
]
killed = 0
for name, m_irq, m_scan in mutations:
    assert m_irq != irq or m_scan != scan, f'mutation {name} had no effect'
    if run_test(build_harness(m_irq, m_scan), expect_pass=False, label=name):
        killed += 1
    else:
        print(f'SURVIVED: {name}'); sys.exit(1)
print(f'Mutation suite: {killed}/{len(mutations)} killed')
