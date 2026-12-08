#!/usr/bin/env python3
"""C8-04 host verification test: IOKit Power Plane attachment for IOQcomRPMhCC
(PMinit / joinPMtree / registerPowerDriver / setPowerState / willTerminate / PMstop).

Verifies:
  1. Static boundaries (zero TCS/MMIO writes in PM paths, no fake power-parent
     property hand-written, only IOQcomRPMhCC joins gIOPowerPlane).
  2. Normal boot attachment: PMinit / joinPMtree / registerPowerDriver all run
     once, real 2-hop gIOPowerPlane parent (IOPowerConnection -> IOPMrootDomain)
     verified, 2 states declared, cur=1, onCallbacks >= 1, offSupported=false,
     zero TCS/MMIO writes.
  3. Unsupported OFF transition refusal: setPowerState(0) / requestPmTransition(0)
     / out-of-range state return kIOReturnUnsupported, cur stays 1, zero TCS
     writes, and normal ACTIVE/SLEEP/WAKE clock operations continue unaffected.
  4. Late-appearing PM root domain: start() defers cleanly without calling
     PMinit(), normal clock votes still work, and retryPowerPlaneAttach()
     completes PMinit/joinPMtree/registerPowerDriver once IOPMrootDomain appears.
  5. registerPowerDriver failure unwinds strictly via PMstop() (PMinit == PMstop),
     never faking attachment.
  6. Parent withdrawal (willTerminate) + stop() + free() strictly pair PMinit
     and PMstop idempotently, detach gIOPowerPlane, and refuse subsequent
     transitions with kIOReturnNotReady.
  7. Non-PM controller refuses copyPmState/requestPmTransition with Unsupported.
  8. Lock safety: setPowerState / powerStateWillChangeTo / powerStateDidChangeTo
     never acquire provider->fLock or call back into IOQcomClockProvider.
  9. Board-shaped runDiagnostics() -> diagnosePowerPlane() produces all 3 pm-*
     rows strictly <= 254 B with pm-topology-connected and tcs-writes=0.

Usage: test-mh2lm-c8-04-pm-plane.py EXTRACTED_XNU
"""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

xnu = Path(sys.argv[1]).resolve()
arm = xnu / 'iokit/Kernel/arm'

clk_h = (arm / 'IOQcomClock.h').read_text()
clk_cpp = (arm / 'IOQcomClock.cpp').read_text()
rpm_h = (arm / 'IOQcomRPMhCC.h').read_text()
rpm_cpp = (arm / 'IOQcomRPMhCC.cpp').read_text()

# ---- Static C8-04 architectural assertions ----
for sym in (
    'enum IOQcomPmAttachState',
    'struct IOQcomClockPmState',
    'virtual IOReturn copyPmState(IOQcomClockPmState *state);',
    'virtual IOReturn requestPmTransition(uint32_t targetState,IOQcomClockPmState *state);',
    'void diagnosePowerPlane(IOService *consumer);',
):
    assert sym in clk_h, f'missing {sym} in IOQcomClock.h'

for sym in (
    'IOQcomClockController::copyPmState(',
    'IOQcomClockController::requestPmTransition(',
    'IOQcomClockProvider::diagnosePowerPlane(',
    'phase=pm-topology result=%d',
    'phase=pm-refuse result=%d',
    'phase=pm-done result=%d',
):
    assert sym in clk_cpp, f'missing {sym} in IOQcomClock.cpp'

for sym in (
    'attachPowerPlane(IOService *provider)',
    'detachPowerPlane(void)',
    'retryPowerPlaneAttach(void)',
    'copyPmState(IOQcomClockPmState *state) APPLE_KEXT_OVERRIDE',
    'setPowerState(unsigned long powerStateOrdinal,',
    'willTerminate(IOService *provider,IOOptionBits options) APPLE_KEXT_OVERRIDE',
):
    assert sym in rpm_h, f'missing {sym} in IOQcomRPMhCC.h'

# C8-04 boundary: PM methods must NEVER write TCS/MMIO or fake a power-parent property
pm_idx = rpm_cpp.index('IOQcomRPMhCC::attachPowerPlane(')
pm_tail = rpm_cpp[pm_idx:]
for banned in ('requestClockVote', 'requestClockWithdrawal', 'IOSleep(', '*(volatile', 'setProperty("power'):
    assert banned not in pm_tail, f'C8-04 violation: {banned} found in PM paths!'

here = Path(__file__).resolve().parent
base_script = here / 'test-mh2lm-rpmhcc-backend.py'
base_prefix = base_script.read_text().split("\ntests = r'''", 1)[0]
base_ns = {'__file__': str(base_script), '__name__': 'c804_rpmhcc_base', '__doc__': ''}
exec(compile(base_prefix, str(base_script), 'exec'), base_ns)

base_tests = base_script.read_text().split("\ntests = r'''", 1)[1].split("\n'''", 1)[0]
base_helpers = base_tests.split('\nint main()', 1)[0]

c804_main = r'''
struct PlainController : IOQcomClockController {
 uint32_t clockControllerID() const override { return kIOQcomCCGCC; }
 IOReturn copyClockInfo(uint32_t id,IOQcomClockInfo *info) override {
  if (id!=1||!info) return kIOReturnNotFound;
  memset(info,0,sizeof *info);
  info->controller=kIOQcomCCGCC; info->localID=1;
  info->kind=kIOQcomClockBranch; info->capabilities=kIOQcomCapQueryRate;
  return kIOReturnSuccess;
 }
 IOReturn copyClockState(uint32_t id,IOQcomClockState *st) override {
  if (id!=1||!st) return kIOReturnNotFound;
  memset(st,0,sizeof *st); return kIOReturnSuccess;
 }
};

static void resetPmCounters() {
 IOService::pmInitCalls = 0;
 IOService::pmJoinCalls = 0;
 IOService::pmRegisterCalls = 0;
 IOService::pmStopCalls = 0;
 IOService::pmRegisterResult = kIOReturnSuccess;
 IOService::pmRootEnabled = true;
}

int main() {
 clockEntry();
 auto *on = nub();
 auto *owner = ownerMake(on);
 waitHook = sleepStep;
 sleepOwner = owner;
 publishOwner(owner);

 auto *pn = clockNub(true);
 auto *provider = startProvider(pn);

 /* ===== T1 & T2: Normal PM attachment, Registry check, and OFF refusal ===== */
 {
  resetPmCounters();
  auto *node = rpmhccNub();
  auto *backend = rpmhcc();
  trace.clear();
  assert(backend->start(node));
  assert(IOService::pmInitCalls == 1 && IOService::pmJoinCalls == 1 &&
         IOService::pmRegisterCalls == 1 && IOService::pmStopCalls == 0);
  assert(writes() == 0u && backend->registerWrites() == 0u);
  trace.clear();

  IOQcomClockPmState pm{};
  assert(backend->copyPmState(&pm) == kIOReturnSuccess);
  assert(pm.controller == kIOQcomCCRPMh && pm.attachState == kIOQcomPmAttached);
  assert(pm.pmInitialized && pm.joinedTree && pm.registeredDriver && pm.registryConnected);
  assert(pm.powerStates == 2u && pm.currentState == 1u && !pm.offSupported);
  assert(pm.onCallbacks >= 1u && pm.refusedTransitions == 0u);
  assert(strcmp(pm.parentName, "IOPMrootDomain") == 0);

  /* T2: Unsupported OFF & out-of-range transitions are explicitly refused */
  assert(backend->requestPmTransition(0u, &pm) == kIOReturnUnsupported);
  assert(pm.currentState == 1u && pm.refusedTransitions == 1u &&
         pm.lastRefusal == kIOReturnUnsupported && !pm.offSupported);
  assert(backend->setPowerState(2u, backend) == kIOReturnUnsupported);
  assert(backend->copyPmState(&pm) == kIOReturnSuccess);
  assert(pm.currentState == 1u && pm.refusedTransitions == 2u);
  assert(trace.empty()); /* ZERO TCS/MMIO writes! */

  /* T7: Lock safety — calling PM callbacks while provider->fLock is held must NOT deadlock/re-enter */
  IOLockLock(provider->fLock);
  assert(backend->powerStateWillChangeTo(kIOPMPowerOn, 1, backend) == kIOPMAckImplied);
  assert(backend->setPowerState(1, backend) == kIOPMAckImplied);
  assert(backend->powerStateDidChangeTo(kIOPMPowerOn, 1, backend) == kIOPMAckImplied);
  assert(backend->setPowerState(0, backend) == kIOReturnUnsupported);
  IOLockUnlock(provider->fLock);

  /* Normal ACTIVE/SLEEP/WAKE operations continue unaffected while attached to PM plane */
  auto *c1 = clockConsumer("c84-norm", "xo.lvl", 1);
  IOQcomClockHandle *h1 = nullptr;
  assert(provider->acquireClock(c1, "xo.lvl", &h1) == kIOReturnSuccess && h1);
  assert(h1->enable() == kIOReturnSuccess);
  IOQcomClockSleepState ss{};
  IOQcomClockWakeState ws{};
  assert(h1->setSleepDemand(true, &ss) == kIOReturnSuccess && ss.desiredLevel == 3u);
  assert(h1->setWakeDemand(true, 0, &ws) == kIOReturnSuccess && ws.desiredLevel == 3u);
  assert(h1->setWakeDemand(false, 0, &ws) == kIOReturnSuccess);
  assert(h1->setSleepDemand(false, &ss) == kIOReturnSuccess);
  assert(h1->disable() == kIOReturnSuccess);
  h1->release(); c1->release();

  /* T8: Board-shaped runDiagnostics() -> diagnosePowerPlane() */
  messages.clear();
  trace.clear();
  fireDelayed();
  const unsigned activeAddrBefore = addressWords(0x30008);
  const size_t traceBeforeDiag = trace.size();
  provider->diagnosePowerPlane(nullptr);
  assert(addressWords(0x30008) == activeAddrBefore);
  assert(trace.size() == traceBeforeDiag);

  assert(logged("planID=C8 resource=cc3:0x0 consumer=sweetclock-diag phase=pm-topology result=0 attached=1 joined=1 reg=1 reg-conn=1 parent=IOPMrootDomain states=2 cur=1 "));
  assert(logged("planID=C8 resource=cc3:0x0 consumer=sweetclock-diag phase=pm-refuse result=" + std::to_string(kIOReturnUnsupported) + " target=0 detail=power-off-unsupported cur=1 "));
  assert(logged("planID=C8 resource=cc3:0x0 consumer=sweetclock-diag phase=pm-done result=0 detail=pm-topology-connected parent=IOPMrootDomain states=2 off-ref=1 active-ok=1 sleep-ok=1 wake-ok=1 tcs-writes=0; no system sleep"));

  unsigned pmRows = 0;
  for (auto &m : messages) {
   if (m.find("planID=C8") != std::string::npos && m.find("phase=pm-") != std::string::npos) {
    ++pmRows;
    size_t len = m.size();
    while (len > 0 && (m[len - 1] == '\n' || m[len - 1] == '\r')) --len;
    assert(len <= 254u);
    if (getenv("MH2LM_C804_DUMP")) printf("C804_ROW:%s", m.c_str());
   }
  }
  assert(pmRows >= 3u);

  /* T5: Parent withdrawal (willTerminate) + stop() + free() pair PMinit/PMstop idempotently */
  assert(backend->willTerminate(node, 0));
  assert(IOService::pmStopCalls == 1 && IOService::pmInitCalls == IOService::pmStopCalls);
  assert(backend->copyPmState(&pm) == kIOReturnSuccess);
  assert(pm.attachState == kIOQcomPmStopped && !pm.pmInitialized && !pm.joinedTree &&
         !pm.registeredDriver && !pm.registryConnected);
  assert(backend->requestPmTransition(0u, &pm) == kIOReturnNotReady);
  /* Subsequent stop() must be idempotent (no second PMstop call!) */
  backend->stop(node);
  assert(IOService::pmStopCalls == 1);
  backend->release();
  node->release();
 }

 /* ===== T3: Late-appearing PM root domain defers cleanly and retries ===== */
 {
  resetPmCounters();
  IOService::pmRootEnabled = false;
  auto *node = rpmhccNub();
  auto *backend = rpmhcc();
  assert(backend->start(node));
  assert(IOService::pmInitCalls == 0 && IOService::pmJoinCalls == 0 &&
         IOService::pmRegisterCalls == 0 && IOService::pmStopCalls == 0);
  IOQcomClockPmState pm{};
  assert(backend->copyPmState(&pm) == kIOReturnSuccess);
  assert(pm.attachState == kIOQcomPmDeferred && !pm.pmInitialized && !pm.registryConnected);
  assert(!backend->retryPowerPlaneAttach()); /* still absent */

  /* PM root domain appears late -> retry attaches cleanly! */
  IOService::pmRootEnabled = true;
  assert(backend->retryPowerPlaneAttach());
  assert(IOService::pmInitCalls == 1 && IOService::pmJoinCalls == 1 && IOService::pmRegisterCalls == 1);
  assert(backend->copyPmState(&pm) == kIOReturnSuccess);
  assert(pm.attachState == kIOQcomPmAttached && pm.registryConnected &&
         strcmp(pm.parentName, "IOPMrootDomain") == 0);
  backend->stop(node);
  assert(IOService::pmStopCalls == 1);
  backend->release();
  node->release();
 }

 /* ===== T4: registerPowerDriver failure unwinds strictly via PMstop() ===== */
 {
  resetPmCounters();
  IOService::pmRegisterResult = kIOReturnNoMemory;
  auto *node = rpmhccNub();
  auto *backend = rpmhcc();
  assert(backend->start(node));
  assert(IOService::pmInitCalls == 1 && IOService::pmJoinCalls == 1 &&
         IOService::pmRegisterCalls == 1 && IOService::pmStopCalls == 1);
  IOQcomClockPmState pm{};
  assert(backend->copyPmState(&pm) == kIOReturnSuccess);
  assert(pm.attachState == kIOQcomPmFailed && !pm.pmInitialized &&
         !pm.registeredDriver && !pm.registryConnected);
  assert(backend->requestPmTransition(0u, &pm) == kIOReturnNotReady);
  backend->stop(node);
  assert(IOService::pmStopCalls == 1); /* already unwound, no double PMstop */
  backend->release();
  node->release();
 }

 /* ===== T6: Non-PM controller refuses copyPmState/requestPmTransition ===== */
 {
  auto *plain = fixtureAlloc<PlainController>();
  assert(provider->registerController(plain) == kIOReturnSuccess);
  IOQcomClockPmState pg{};
  assert(plain->copyPmState(&pg) == kIOReturnUnsupported);
  assert(plain->requestPmTransition(0u, &pg) == kIOReturnUnsupported);
  assert(provider->withdrawController(plain) == kIOReturnSuccess);
  plain->release();
 }

 assert(provider->registeredWrites() == 0);
 provider->stop(pn); provider->release();
 sleepOwner = nullptr; waitHook = nullptr; unpublishOwner();
 owner->stop(on); owner->release(); on->release();
 pn->release();
 assert(!live && !liveMaps);
 printf("PASS: C8-04 IOKit Power Plane attachment on IOQcomRPMhCC (PMinit/joinPMtree/registerPowerDriver/PMstop pairing, real IOPMrootDomain Registry topology, OFF transition Unsupported refusal, late-parent deferral & retry, registerPowerDriver failure unwind, willTerminate/stop withdrawal, lock-free PM callbacks, non-PM controller refusal, and diagnosePowerPlane under 254-byte budget)\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-c804-') as temp:
    cpp = Path(temp) / 'test.cpp'
    clk_hdr_pub = base_ns['clock_header'].replace(
        'class IOQcomClockProvider : public IOService {',
        'struct IOQcomClockProvider : public IOService {',
        1,
    )
    cpp.write_text(
        base_ns['prelude'] + base_ns['extra'] +
        base_ns['dn']['DSI_MEMORY_FIXTURE'] + base_ns['dn']['pool_fixture'] +
        base_ns['dn']['header'] + base_ns['dn']['source'] +
        clk_hdr_pub + base_ns['provider'] +
        base_ns['rpmhcc_header'] + base_ns['rpmhcc_source'] +
        base_ns['rpmh_helpers'] + base_helpers + '\n' + c804_main
    )
    binary = Path(temp) / 'test'
    subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                    str(cpp), '-o', str(binary)], check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '') + ':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=60)
