#!/usr/bin/env python3
"""C8-02 host verification test: software-only WAKE state-set demand & explicit
ACTIVE-floor linkage policy on IOQcomRPMhCC (xo.lvl / xo.lvl.ao) through
IOQcomClockHandle & IOQcomClockProvider.

Verifies:
  1. Static single-writer & software-only boundaries (zero TCS/channel writes
     from setWakeDemand/copyWakeState).
  2. Explicit WAKE demand on BOTH xo.lvl (cc3:0x1) and xo.lvl.ao (cc3:0x2)
     with zero TCS writes and zero ACTIVE/SLEEP side effects.
  3. Full 3-context combination matrix (ACTIVE, SLEEP, WAKE) across plain and
     AO aliases: explicit kIOQcomWakePolicyActiveFloor owned by IOQcomRPMhCC,
     ACTIVE hold raises WAKE floor without touching SLEEP, explicit WAKE
     withdrawal never clobbers ACTIVE floor, ACTIVE disable never erases
     explicit WAKE holders.
  4. Unintended overwrite refusal: cross-alias token collision (both demand
     and withdraw), unsupported level overwrite (new & existing holder),
     double/unheld withdraw refusal, token=0 refusal, 8-slot cap, idempotency.
  5. Dirty vs confirmed/desired separation & invalidateCache() non-interference.
  6. Non-RPMh controller refusal (Unsupported) and withdrawn controller refusal
     (NotReady).
  7. Board-shaped runDiagnostics() -> diagnoseWakeDemand() produces all 7 WAKE
     planID=C8 rows strictly <= 254 B with 0 TCS writes and
     ao-ok=1 ovw-ref=1 sleep-ok=1 active-ok=1.

Usage: test-mh2lm-c8-02-wake-demand.py EXTRACTED_XNU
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

# ---- Static C8-02 architectural assertions ----
for sym in (
    'enum IOQcomWakePolicy',
    'kIOQcomWakePolicyActiveFloor=1',
    'struct IOQcomClockWakeState',
    'virtual IOReturn setWakeDemand(uint32_t localID,uint64_t token,bool demand,',
    'virtual IOReturn copyWakeState(uint32_t localID,uint64_t token,',
    'IOReturn setWakeDemand(bool demand,uint32_t requestedLevel=0,',
    'IOReturn copyWakeState(IOQcomClockWakeState *state);',
    'void diagnoseWakeDemand(IOService *consumer);',
):
    assert sym in clk_h, f'missing {sym} in IOQcomClock.h'

for sym in (
    'IOQcomClockController::setWakeDemand(',
    'IOQcomClockController::copyWakeState(',
    'IOQcomClockHandle::setWakeDemand(',
    'IOQcomClockHandle::copyWakeState(',
    'IOQcomClockProvider::diagnoseWakeDemand(',
    'phase=wake-query result=%d',
    'phase=wake-done result=%d detail=%s',
):
    assert sym in clk_cpp, f'missing {sym} in IOQcomClock.cpp'

for sym in (
    'struct IOQcomRpmWakeHolder',
    'kIOQcomRpmWakeSlots=8',
    'setWakeDemand(uint32_t localID,uint64_t token,bool demand,',
    'copyWakeState(uint32_t localID,uint64_t token,',
):
    assert sym in rpm_h, f'missing {sym} in IOQcomRPMhCC.h'

# C8-02 software-only guarantee: WAKE paths must NEVER touch TCS/channel writes!
w_idx = rpm_cpp.index('IOQcomRPMhCC::resetWakeState(')
w_tail = rpm_cpp[w_idx:]
for banned in ('requestClockVote', 'requestClockWithdrawal', 'IOSleep(', '*(volatile'):
    assert banned not in w_tail, f'C8-02 violation: {banned} found in wake paths!'

here = Path(__file__).resolve().parent
base_script = here / 'test-mh2lm-rpmhcc-backend.py'
base_prefix = base_script.read_text().split("\ntests = r'''", 1)[0]
base_ns = {'__file__': str(base_script), '__name__': 'c802_rpmhcc_base', '__doc__': ''}
exec(compile(base_prefix, str(base_script), 'exec'), base_ns)

base_tests = base_script.read_text().split("\ntests = r'''", 1)[1].split("\n'''", 1)[0]
base_helpers = base_tests.split('\nint main()', 1)[0]

c802_main = r'''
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

int main() {
 clockEntry();
 auto *on = nub();
 auto *owner = ownerMake(on);
 waitHook = sleepStep;
 sleepOwner = owner;
 publishOwner(owner);

 auto *pn = clockNub(true);
 auto *provider = startProvider(pn);

 auto *node = rpmhccNub();
 auto *backend = rpmhcc();
 assert(backend->start(node));

 /* ===== T1: Explicit WAKE on BOTH xo.lvl and xo.lvl.ao (zero TCS writes) ===== */
 {
  auto *c1 = clockConsumer("c82-plain", "xo.lvl", 1);
  auto *cao = clockConsumer("c82-ao", "xo.lvl.ao", 2);
  IOQcomClockHandle *h1 = nullptr, *hao = nullptr;
  assert(provider->acquireClock(c1, "xo.lvl", &h1) == kIOReturnSuccess && h1);
  assert(provider->acquireClock(cao, "xo.lvl.ao", &hao) == kIOReturnSuccess && hao);

  trace.clear();
  IOQcomClockWakeState w{};
  assert(h1->copyWakeState(&w) == kIOReturnSuccess);
  assert(w.supported && w.policy == kIOQcomWakePolicyActiveFloor);
  assert(!w.aliasHeld && w.explicitHolders == 0 && w.explicitDesiredLevel == 0);
  assert(!w.activeLinked && w.desiredLevel == 0 && !w.confirmedValid && !w.dirty);
  assert(w.sleepHolders == 0 && w.sleepDesiredLevel == 0 && !w.sleepDirty);
  assert(w.activeHolders == 0 && !w.activeApplied && w.activeLevel == 0);
  assert(trace.empty());

  /* Plain alias xo.lvl explicit WAKE demand */
  assert(h1->setWakeDemand(true, 0, &w) == kIOReturnSuccess);
  assert(w.supported && w.aliasHeld && w.explicitHolders == 1 && w.explicitDesiredLevel == 3u);
  assert(!w.activeLinked && w.desiredLevel == 3u && !w.confirmedValid && w.dirty && w.revisions == 1u);
  assert(w.sleepDesiredLevel == 0 && w.activeHolders == 0 && !w.activeApplied);
  assert(trace.empty() && addressWords(0x30008) == 0u && backend->registerWrites() == 0u);

  /* Idempotent repeat with default 0 and explicit onValue=3 -> no rev bump */
  assert(h1->setWakeDemand(true, 0, &w) == kIOReturnSuccess);
  assert(w.explicitHolders == 1 && w.revisions == 1u);
  assert(h1->setWakeDemand(true, 3u, &w) == kIOReturnSuccess);
  assert(w.explicitHolders == 1 && w.revisions == 1u);
  assert(trace.empty());

  /* AO alias xo.lvl.ao ALSO supports WAKE (unlike SLEEP!) */
  assert(hao->setWakeDemand(true, 0, &w) == kIOReturnSuccess);
  assert(w.supported && w.aliasHeld && w.explicitHolders == 2 && w.explicitDesiredLevel == 3u);
  assert(!w.activeLinked && w.desiredLevel == 3u && !w.confirmedValid && w.dirty && w.revisions == 2u);
  assert(w.sleepDesiredLevel == 0 && w.activeHolders == 0 && !w.activeApplied);
  assert(trace.empty());

  /* ===== T2: Full 3-context combination (ACTIVE + SLEEP + WAKE across plain & AO) ===== */
  /* Enable ACTIVE on AO alias -> 1 ACTIVE TCS write; raises activeLinked floor */
  assert(hao->enable() == kIOReturnSuccess);
  assert(addressWords(0x30008) == 1u);
  const size_t traceAfterAoEnable = trace.size();

  /* SLEEP demand on plain xo.lvl works; AO still refuses SLEEP */
  IOQcomClockSleepState s{};
  assert(h1->setSleepDemand(true, &s) == kIOReturnSuccess);
  assert(s.sleepHolders == 1 && s.desiredLevel == 3u && s.dirty);
  assert(hao->setSleepDemand(true, &s) == kIOReturnUnsupported);
  assert(trace.size() == traceAfterAoEnable);

  /* Query WAKE: all 3 contexts visible and separated */
  assert(h1->copyWakeState(&w) == kIOReturnSuccess);
  assert(w.activeLinked && w.activeHolders == 1 && w.activeApplied && w.activeLevel == 3u);
  assert(w.sleepHolders == 1 && w.sleepDesiredLevel == 3u && w.sleepDirty);
  assert(w.explicitHolders == 2 && w.explicitDesiredLevel == 3u && w.desiredLevel == 3u && w.dirty);
  const uint64_t tokActive = w.activeToken;
  const uint64_t genActive = w.activeGeneration;

  /* Withdraw BOTH explicit WAKE demands while ACTIVE is held ->
   * explicitDesired drops to 0, but ACTIVE-floor keeps effective desired=3 & dirty=1!
   * Neither ACTIVE nor SLEEP is disturbed! */
  assert(h1->setWakeDemand(false, 0, &w) == kIOReturnSuccess);
  assert(!w.aliasHeld && w.explicitHolders == 1 && w.explicitDesiredLevel == 3u && w.desiredLevel == 3u && w.revisions == 3u);
  assert(hao->setWakeDemand(false, 0, &w) == kIOReturnSuccess);
  assert(!w.aliasHeld && w.explicitHolders == 0 && w.explicitDesiredLevel == 0u);
  assert(w.activeLinked && w.desiredLevel == 3u && !w.confirmedValid && w.dirty && w.revisions == 4u);
  assert(w.activeHolders == 1 && w.activeToken == tokActive && w.activeGeneration == genActive);
  assert(w.sleepHolders == 1 && w.sleepDesiredLevel == 3u && w.sleepDirty);
  assert(trace.size() == traceAfterAoEnable); /* ZERO TCS writes! */

  /* Retire ACTIVE on AO -> activeLinked clears, effective WAKE drops 3->0 (dirty=0),
   * while SLEEP STILL stays 3! */
  assert(hao->disable() == kIOReturnSuccess);
  assert(addressWords(0x30008) == 2u);
  const size_t traceAfterAoDisable = trace.size();
  assert(hao->copyWakeState(&w) == kIOReturnSuccess);
  assert(!w.activeLinked && w.activeHolders == 0 && !w.activeApplied);
  assert(w.explicitHolders == 0 && w.explicitDesiredLevel == 0u && w.desiredLevel == 0u && !w.dirty);
  assert(w.sleepHolders == 1 && w.sleepDesiredLevel == 3u && w.sleepDirty);

  /* Explicit WAKE survives an ACTIVE enable->disable cycle without being erased */
  assert(h1->setWakeDemand(true, 0, &w) == kIOReturnSuccess);
  assert(w.explicitHolders == 1 && w.desiredLevel == 3u && w.dirty);
  assert(h1->enable() == kIOReturnSuccess);
  assert(h1->disable() == kIOReturnSuccess);
  assert(h1->copyWakeState(&w) == kIOReturnSuccess);
  assert(!w.activeLinked && w.explicitHolders == 1 && w.explicitDesiredLevel == 3u && w.desiredLevel == 3u && w.dirty);
  assert(h1->setWakeDemand(false, 0, &w) == kIOReturnSuccess);
  assert(w.explicitHolders == 0 && w.desiredLevel == 0u && !w.dirty);
  assert(h1->setSleepDemand(false, &s) == kIOReturnSuccess);
  assert(s.sleepHolders == 0 && s.desiredLevel == 0u && !s.dirty);

  /* ===== T3: Unintended overwrite refusal matrix ===== */
  const size_t traceBeforeOvw = trace.size();
  /* Place explicit WAKE under xo.lvl (id=1) with token=42 */
  assert(backend->setWakeDemand(1, 42, true, 0, &w) == kIOReturnSuccess);
  const uint32_t revAt42 = w.revisions;
  assert(w.explicitHolders == 1 && w.explicitDesiredLevel == 3u);

  /* Cross-alias overwrite (demand): id=2 with same token=42 -> NotPermitted, zero mutation */
  assert(backend->setWakeDemand(2, 42, true, 0, &w) == kIOReturnNotPermitted);
  assert(w.explicitHolders == 1 && w.revisions == revAt42 && !w.aliasHeld);

  /* Cross-alias overwrite (withdraw): id=2 with same token=42 -> NotPermitted, id=1 stays held */
  assert(backend->setWakeDemand(2, 42, false, 0, &w) == kIOReturnNotPermitted);
  assert(w.explicitHolders == 1 && w.revisions == revAt42);
  assert(backend->copyWakeState(1, 42, &w) == kIOReturnSuccess && w.aliasHeld);

  /* Unsupported level overwrite (new token & existing token) -> BadArgument, zero mutation */
  assert(backend->setWakeDemand(1, 43, true, 7u, &w) == kIOReturnBadArgument);
  assert(w.explicitHolders == 1 && w.revisions == revAt42);
  assert(backend->setWakeDemand(1, 42, true, 7u, &w) == kIOReturnBadArgument);
  assert(w.explicitHolders == 1 && w.revisions == revAt42 && w.explicitDesiredLevel == 3u);

  /* Token 0 refused; unheld withdraw refused; never alters state */
  assert(backend->setWakeDemand(1, 0, true, 0, &w) == kIOReturnBadArgument);
  assert(backend->setWakeDemand(1, 99, false, 0, &w) == kIOReturnNotPermitted);
  assert(w.explicitHolders == 1 && w.revisions == revAt42);

  /* Cleanly withdraw token=42, then verify double-withdraw refuses */
  assert(backend->setWakeDemand(1, 42, false, 0, &w) == kIOReturnSuccess);
  assert(w.explicitHolders == 0 && w.desiredLevel == 0u && !w.dirty);
  assert(backend->setWakeDemand(1, 42, false, 0, &w) == kIOReturnNotPermitted);

  /* 8-slot capacity boundary across both aliases: 8 accept, 9th refuses NoResources */
  for (uint64_t t = 200; t < 208; ++t) {
   uint32_t id = (t & 1u) ? 2u : 1u;
   assert(backend->setWakeDemand(id, t, true, 0, &w) == kIOReturnSuccess);
  }
  assert(w.explicitHolders == 8 && w.explicitDesiredLevel == 3u && w.dirty);
  assert(backend->setWakeDemand(1, 208, true, 0, &w) == kIOReturnNoResources);
  assert(w.explicitHolders == 8);
  for (uint64_t t = 200; t < 208; ++t) {
   uint32_t id = (t & 1u) ? 2u : 1u;
   assert(backend->setWakeDemand(id, t, false, 0, &w) == kIOReturnSuccess);
  }
  assert(w.explicitHolders == 0 && w.desiredLevel == 0u && !w.dirty);
  assert(trace.size() == traceBeforeOvw); /* ZERO TCS writes across entire T3! */

  /* ===== T4: Dirty vs confirmed/desired separation & invalidateCache() independence ===== */
  assert(h1->setWakeDemand(true, 0, &w) == kIOReturnSuccess);
  assert(w.desiredLevel == 3u && !w.confirmedValid && w.dirty);
  backend->fWakeConfirmedValid = true;
  backend->fWakeConfirmedLevel = 3u;
  backend->recomputeWakeAggregate(3u, 0u);
  assert(h1->copyWakeState(&w) == kIOReturnSuccess);
  assert(w.confirmedValid && w.confirmedLevel == 3u && w.desiredLevel == 3u && !w.dirty);
  /* Withdraw -> desired=0 != confirmed=3 => dirty becomes true */
  assert(h1->setWakeDemand(false, 0, &w) == kIOReturnSuccess);
  assert(w.confirmedValid && w.confirmedLevel == 3u && w.desiredLevel == 0u && w.dirty);
  /* Re-demand -> desired=3 == confirmed=3 => dirty clears */
  assert(h1->setWakeDemand(true, 0, &w) == kIOReturnSuccess);
  assert(w.confirmedValid && w.confirmedLevel == 3u && w.desiredLevel == 3u && !w.dirty);
  /* Channel invalidateCache() does NOT disturb software WAKE demand */
  unsigned ep = 0;
  assert(h1->invalidateCache(&ep) == kIOReturnSuccess);
  assert(h1->copyWakeState(&w) == kIOReturnSuccess);
  assert(w.explicitHolders == 1 && w.desiredLevel == 3u && w.confirmedValid && !w.dirty);
  /* Restore clean C8-02 baseline */
  backend->fWakeConfirmedValid = false;
  backend->fWakeConfirmedLevel = 0u;
  assert(h1->setWakeDemand(false, 0, &w) == kIOReturnSuccess);
  assert(w.explicitHolders == 0 && w.desiredLevel == 0u && !w.dirty && !w.confirmedValid);

  h1->release(); hao->release();
  c1->release(); cao->release();
 }

 /* ===== T5: Non-RPMh controller refuses WAKE with Unsupported ===== */
 {
  auto *plain = fixtureAlloc<PlainController>();
  assert(provider->registerController(plain) == kIOReturnSuccess);
  auto *cg = fixtureAlloc<IOService>(); cg->setName("c82-gcc");
  const char nm[] = "gcc1";
  const uint32_t pair[2] = {kIOQcomCCGCC, 1};
  setData(cg, "sweet,clock-names", nm, sizeof nm);
  setData(cg, "sweet,clocks", pair, sizeof pair);
  IOQcomClockHandle *hg = nullptr;
  assert(provider->acquireClock(cg, "gcc1", &hg) == kIOReturnSuccess && hg);
  IOQcomClockWakeState wg{};
  assert(hg->setWakeDemand(true, 0, &wg) == kIOReturnUnsupported);
  assert(hg->copyWakeState(&wg) == kIOReturnUnsupported);
  hg->release(); cg->release();
  assert(provider->withdrawController(plain) == kIOReturnSuccess);
  plain->release();
 }

 /* ===== T6: Board-shaped runDiagnostics() -> diagnoseWakeDemand() ===== */
 {
  backend->fWakeRevisions = 0u;
  messages.clear();
  trace.clear();
  fireDelayed();
  const unsigned activeAddrBefore = addressWords(0x30008);
  const size_t traceBeforeDiag = trace.size();
  provider->diagnoseWakeDemand(nullptr);
  assert(addressWords(0x30008) == activeAddrBefore);
  assert(trace.size() == traceBeforeDiag); /* ZERO TCS writes! */

  assert(logged("planID=C8 resource=cc3:0x1 consumer=sweetclock-diag phase=wake-query result=0 supported=1 policy=active-floor active-linked=1 exp-holders=0 exp-desired=0 desired=0x3 confirmed=0/0 dirty=1 "));
  assert(logged("planID=C8 resource=cc3:0x2 clock=xo.lvl.ao phase=wake-set result=0 action=demand handle=2 holders=2 exp=0x3 desired=0x3 linked=1 confirmed=0/0 dirty=1 sleep=0 rev=2; software-only, no TCS write"));
  assert(logged("planID=C8 resource=cc3:0x2 clock=xo.lvl.ao phase=wake-set result=" + std::to_string(kIOReturnNotPermitted) + " detail=cross-alias-overwrite handle=1 owner-id=1 holders=2 rev=2; software-only, no TCS write"));
  assert(logged("planID=C8 resource=cc3:0x2 clock=xo.lvl.ao phase=wake-set result=0 action=withdraw handle=2 holders=0 exp=0 desired=0x3 linked=1 confirmed=0/0 dirty=1 sleep=0 rev=4; software-only, no TCS write"));
  assert(logged("planID=C8 resource=cc3:0x1 consumer=sweetclock-diag phase=wake-done result=0 detail=wake-demand-saved policy=active-floor peak-exp=0x3 final-exp=0 final-eff=0x3 ao-ok=1 ovw-ref=1 sleep-ok=1 active-ok=1 tcs-writes=0"));

  /* Verify EVERY C8 wake row fits strictly within 254-byte console budget! */
  unsigned wakeRows = 0;
  for (auto &m : messages) {
   if (m.find("planID=C8") != std::string::npos && m.find("phase=wake-") != std::string::npos) {
    ++wakeRows;
    size_t len = m.size();
    while (len > 0 && (m[len - 1] == '\n' || m[len - 1] == '\r')) --len;
    assert(len <= 254u);
    if (getenv("MH2LM_C802_DUMP")) printf("C802_ROW:%s", m.c_str());
   }
  }
  assert(wakeRows >= 7u);
 }

 /* ===== T7: Withdrawn controller returns NotReady on bound handle ===== */
 {
  auto *c = clockConsumer("c82-wd", "xo.lvl", 1);
  IOQcomClockHandle *h = nullptr;
  assert(provider->acquireClock(c, "xo.lvl", &h) == kIOReturnSuccess && h);
  backend->stop(node);
  IOQcomClockWakeState ww{};
  assert(h->setWakeDemand(true, 0, &ww) == kIOReturnNotReady);
  assert(h->copyWakeState(&ww) == kIOReturnNotReady);
  h->release(); c->release();
 }

 assert(provider->registeredWrites() == 0);
 backend->release();
 provider->stop(pn); provider->release();
 sleepOwner = nullptr; waitHook = nullptr; unpublishOwner();
 owner->stop(on); owner->release(); on->release();
 node->release(); pn->release();
 assert(!live && !liveMaps);
 printf("PASS: C8-02 software-only WAKE state-set demand & ACTIVE-floor policy on IOQcomRPMhCC (3-context ACTIVE/SLEEP/WAKE matrix, xo.lvl & xo.lvl.ao WAKE support, ACTIVE floor retention & non-clobber, cross-alias/level unintended-overwrite refusal, dirty vs confirmed separation, non-RPMh & withdrawn refusal, and board-shaped diagnoseWakeDemand under 254-byte budget)\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-c802-') as temp:
    cpp = Path(temp) / 'test.cpp'
    clk_hdr_pub = base_ns['clock_header'].replace(
        'void diagnoseWakeDemand(IOService *consumer);',
        'public:\n\tvoid diagnoseWakeDemand(IOService *consumer);\nprivate:',
        1,
    )
    rpm_hdr_pub = base_ns['rpmhcc_header'].replace(
        'bool fWakeConfirmedValid;',
        'public:\n\tbool fWakeConfirmedValid;',
        1,
    ).replace(
        'void fillWakeState(',
        'private:\n\tvoid fillWakeState(',
        1,
    )
    cpp.write_text(
        base_ns['prelude'] + base_ns['extra'] +
        base_ns['dn']['DSI_MEMORY_FIXTURE'] + base_ns['dn']['pool_fixture'] +
        base_ns['dn']['header'] + base_ns['dn']['source'] +
        clk_hdr_pub + base_ns['provider'] +
        rpm_hdr_pub + base_ns['rpmhcc_source'] +
        base_ns['rpmh_helpers'] + base_helpers + '\n' + c802_main
    )
    binary = Path(temp) / 'test'
    subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                    str(cpp), '-o', str(binary)], check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '') + ':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=60)
