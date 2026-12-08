#!/usr/bin/env python3
"""C8-01 host verification test: software-only SLEEP state-set demand on
IOQcomRPMhCC (xo.lvl / xo.lvl.ao) through IOQcomClockHandle & IOQcomClockProvider.

Verifies:
  1. Static single-writer & software-only boundaries (zero TCS/channel writes
     from setSleepDemand/copySleepState).
  2. ACTIVE / SLEEP independence (pure SLEEP demand/withdraw causes 0 TCS writes
     and 0 ACTIVE trigger changes; ACTIVE enable/disable leaves SLEEP untouched).
  3. Alias semantics: xo.lvl (cc3:0x1, active|wake-only|sleep) accepts SLEEP
     demand; xo.lvl.ao (cc3:0x2, active|wake-only) refuses with Unsupported
     and zero ledger mutation.
  4. Multi-holder aggregation, idempotency, withdrawal, double-withdraw refusal,
     and 8-slot capacity boundary.
  5. Dirty vs confirmed/desired separation (both unconfirmed C8-01 baseline and
     future confirmed baseline, plus invalidateCache() non-interference).
  6. Non-RPMh controller refusal (Unsupported) and withdrawn controller refusal
     (NotReady).
  7. Board-shaped runDiagnostics() -> diagnoseSleepDemand() produces valid
     planID=C8 rows strictly <= 254 B with 0 TCS writes and active-unchanged=1.

Usage: test-mh2lm-c8-01-sleep-demand.py EXTRACTED_XNU
"""
from pathlib import Path
import os
import re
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

# ---- Static C8-01 architectural assertions ----
for sym in (
    'struct IOQcomClockSleepState',
    'virtual IOReturn setSleepDemand(uint32_t localID,uint64_t token,bool demand,',
    'virtual IOReturn copySleepState(uint32_t localID,uint64_t token,',
    'IOReturn setSleepDemand(bool demand,IOQcomClockSleepState *state=NULL);',
    'IOReturn copySleepState(IOQcomClockSleepState *state);',
    'void diagnoseSleepDemand(IOService *consumer);',
):
    assert sym in clk_h, f'missing {sym} in IOQcomClock.h'

for sym in (
    'IOQcomClockController::setSleepDemand(',
    'IOQcomClockController::copySleepState(',
    'IOQcomClockHandle::setSleepDemand(',
    'IOQcomClockHandle::copySleepState(',
    'IOQcomClockProvider::diagnoseSleepDemand(',
    'phase=sleep-query result=%d',
    'phase=sleep-done result=%d detail=%s',
):
    assert sym in clk_cpp, f'missing {sym} in IOQcomClock.cpp'

for sym in (
    'struct IOQcomRpmSleepHolder',
    'kIOQcomRpmSleepSlots=8',
    'setSleepDemand(uint32_t localID,uint64_t token,bool demand,',
    'copySleepState(uint32_t localID,uint64_t token,',
):
    assert sym in rpm_h, f'missing {sym} in IOQcomRPMhCC.h'

# C8-01 software-only guarantee: setSleepDemand & copySleepState must NEVER call
# requestClockVote, requestClockWithdrawal, or IOSleep!
s_idx = rpm_cpp.index('IOQcomRPMhCC::setSleepDemand(')
s_tail = rpm_cpp[s_idx:]
for banned in ('requestClockVote', 'requestClockWithdrawal', 'IOSleep(', '*(volatile'):
    assert banned not in s_tail, f'C8-01 violation: {banned} found in sleep paths!'

# Reuse test-mh2lm-rpmhcc-backend.py's real IOQcomClockProvider + IOQcomRPMhCC + SweetRPMh harness
here = Path(__file__).resolve().parent
base_script = here / 'test-mh2lm-rpmhcc-backend.py'
base_prefix = base_script.read_text().split('\ntests = r\'\'\'', 1)[0]
base_ns = {'__file__': str(base_script), '__name__': 'c801_rpmhcc_base', '__doc__': ''}
exec(compile(base_prefix, str(base_script), 'exec'), base_ns)

# Extract the C++ helper definitions before `int main()` from test-mh2lm-rpmhcc-backend.py
base_tests = base_script.read_text().split('\ntests = r\'\'\'', 1)[1].split('\n\'\'\'', 1)[0]
base_helpers = base_tests.split('\nint main()', 1)[0]

c801_main = r'''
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
 /* Set up real SweetRPMh + IOQcomClockProvider + IOQcomRPMhCC */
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

 /* ===== T1: ACTIVE / SLEEP strict independence & zero hardware writes ===== */
 {
  auto *c1 = clockConsumer("c8-one", "xo.lvl", 1);
  auto *c2 = clockConsumer("c8-two", "xo.lvl", 1);
  auto *cao = clockConsumer("c8-ao", "xo.lvl.ao", 2);
  IOQcomClockHandle *h1 = nullptr, *h2 = nullptr, *hao = nullptr;
  assert(provider->acquireClock(c1, "xo.lvl", &h1) == kIOReturnSuccess && h1);
  assert(provider->acquireClock(c2, "xo.lvl", &h2) == kIOReturnSuccess && h2);
  assert(provider->acquireClock(cao, "xo.lvl.ao", &hao) == kIOReturnSuccess && hao);

  trace.clear();
  IOQcomClockSleepState st{};
  assert(h1->copySleepState(&st) == kIOReturnSuccess);
  assert(st.supported && !st.aliasHeld && st.sleepHolders == 0 && st.desiredLevel == 0);
  assert(!st.confirmedValid && st.confirmedLevel == 0 && !st.dirty);
  assert(st.activeHolders == 0 && !st.activeApplied && st.activeLevel == 0);
  assert(trace.empty()); /* zero MMIO on query */

  /* Demand SLEEP while ACTIVE is OFF -> 0 TCS writes, dirty=true, confirmedValid=false */
  assert(h1->setSleepDemand(true, &st) == kIOReturnSuccess);
  assert(st.supported && st.aliasHeld && st.sleepHolders == 1 && st.desiredLevel == 3u);
  assert(!st.confirmedValid && st.confirmedLevel == 0 && st.dirty && st.revisions == 1u);
  assert(st.activeHolders == 0 && !st.activeApplied && st.activeLevel == 0);
  assert(trace.empty() && addressWords(0x30008) == 0u && backend->registerWrites() == 0u);

  /* Idempotent repeat by same handle -> no extra holder, no revision bump, 0 writes */
  assert(h1->setSleepDemand(true, &st) == kIOReturnSuccess);
  assert(st.sleepHolders == 1 && st.desiredLevel == 3u && st.dirty && st.revisions == 1u);
  assert(trace.empty());

  /* Enable ACTIVE on xo.lvl -> fires 1 ACTIVE vote; SLEEP state untouched */
  assert(h1->enable() == kIOReturnSuccess);
  assert(addressWords(0x30008) == 1u);
  assert(h1->copySleepState(&st) == kIOReturnSuccess);
  assert(st.sleepHolders == 1 && st.desiredLevel == 3u && st.dirty && !st.confirmedValid);
  assert(st.activeHolders == 1 && st.activeApplied && st.activeLevel == 3u);
  const uint64_t tokAfterActive = st.activeToken;
  const uint64_t genAfterActive = st.activeGeneration;
  assert(tokAfterActive > 0 && genAfterActive > 0);

  /* ===== T2: Active-only alias xo.lvl.ao refuses SLEEP with zero mutation ===== */
  const size_t traceBeforeAO = trace.size();
  IOQcomClockSleepState qao{}, sao{};
  assert(hao->copySleepState(&qao) == kIOReturnSuccess);
  assert(!qao.supported && !qao.aliasHeld && qao.sleepHolders == 1 && qao.desiredLevel == 3u && qao.dirty);
  assert(hao->setSleepDemand(true, &sao) == kIOReturnUnsupported);
  assert(!sao.supported && !sao.aliasHeld && sao.sleepHolders == 1 && sao.desiredLevel == 3u && sao.revisions == 1u);
  assert(hao->setSleepDemand(false, &sao) == kIOReturnUnsupported);
  assert(sao.sleepHolders == 1 && sao.desiredLevel == 3u && sao.revisions == 1u);
  assert(trace.size() == traceBeforeAO); /* ZERO TCS writes! */

  /* ===== T3: Multi-holder SLEEP aggregation & withdrawal ===== */
  assert(h2->setSleepDemand(true, &st) == kIOReturnSuccess);
  assert(st.sleepHolders == 2 && st.aliasHeld && st.desiredLevel == 3u && st.dirty && st.revisions == 2u);
  assert(st.activeToken == tokAfterActive && st.activeGeneration == genAfterActive);
  assert(trace.size() == traceBeforeAO);

  /* Retire ACTIVE while SLEEP has 2 holders -> SLEEP unaffected */
  assert(h1->disable() == kIOReturnSuccess);
  assert(addressWords(0x30008) == 2u);
  const size_t traceAfterDisable = trace.size();
  assert(h1->copySleepState(&st) == kIOReturnSuccess);
  assert(st.activeHolders == 0 && !st.activeApplied && st.sleepHolders == 2 && st.desiredLevel == 3u && st.dirty);

  /* Withdraw h1 SLEEP -> h2 still holds, desired stays 3, dirty stays true */
  assert(h1->setSleepDemand(false, &st) == kIOReturnSuccess);
  assert(!st.aliasHeld && st.sleepHolders == 1 && st.desiredLevel == 3u && st.dirty && st.revisions == 3u);
  /* Double-withdraw h1 -> refused NotPermitted, zero mutation */
  assert(h1->setSleepDemand(false, &st) == kIOReturnNotPermitted);
  assert(st.sleepHolders == 1 && st.desiredLevel == 3u && st.dirty && st.revisions == 3u);
  /* Withdraw h2 -> holders=0, desired=0, dirty=false */
  assert(h2->setSleepDemand(false, &st) == kIOReturnSuccess);
  assert(!st.aliasHeld && st.sleepHolders == 0 && st.desiredLevel == 0u && !st.dirty && !st.confirmedValid && st.revisions == 4u);
  assert(trace.size() == traceAfterDisable); /* ZERO TCS writes for all SLEEP ops! */

  /* Capacity boundary: 8 slots accept, 9th refuses kIOReturnNoResources */
  for (uint64_t t = 100; t < 108; ++t) {
   assert(backend->setSleepDemand(1, t, true, &st) == kIOReturnSuccess);
  }
  assert(st.sleepHolders == 8 && st.desiredLevel == 3u && st.dirty);
  assert(backend->setSleepDemand(1, 108, true, &st) == kIOReturnNoResources);
  assert(st.sleepHolders == 8);
  for (uint64_t t = 100; t < 108; ++t) {
   assert(backend->setSleepDemand(1, t, false, &st) == kIOReturnSuccess);
  }
  assert(st.sleepHolders == 0 && st.desiredLevel == 0u && !st.dirty);
  assert(backend->setSleepDemand(1, 0, true, &st) == kIOReturnBadArgument);

  /* ===== T4: Dirty vs Confirmed/Desired separation & invalidateCache() independence ===== */
  assert(h1->setSleepDemand(true, &st) == kIOReturnSuccess);
  assert(st.desiredLevel == 3u && !st.confirmedValid && st.dirty);
  /* Simulate future C8-03 hardware confirmation of level 3 */
  backend->fSleepConfirmedValid = true;
  backend->fSleepConfirmedLevel = 3u;
  backend->recomputeSleepAggregate(0u);
  assert(h1->copySleepState(&st) == kIOReturnSuccess);
  assert(st.confirmedValid && st.confirmedLevel == 3u && st.desiredLevel == 3u && !st.dirty);
  /* Withdraw desired -> desired=0 != confirmed=3 => dirty becomes true! */
  assert(h1->setSleepDemand(false, &st) == kIOReturnSuccess);
  assert(st.confirmedValid && st.confirmedLevel == 3u && st.desiredLevel == 0u && st.dirty);
  /* Re-demand -> desired=3 == confirmed=3 => dirty clears back to false! */
  assert(h1->setSleepDemand(true, &st) == kIOReturnSuccess);
  assert(st.confirmedValid && st.confirmedLevel == 3u && st.desiredLevel == 3u && !st.dirty);
  /* Channel invalidateCache() does NOT disturb software SLEEP demand */
  unsigned ep = 0;
  assert(h1->invalidateCache(&ep) == kIOReturnSuccess);
  assert(h1->copySleepState(&st) == kIOReturnSuccess);
  assert(st.sleepHolders == 1 && st.desiredLevel == 3u && st.confirmedValid && !st.dirty);
  /* Reset back to C8-01 unconfirmed clean baseline */
  backend->fSleepConfirmedValid = false;
  backend->fSleepConfirmedLevel = 0u;
  assert(h1->setSleepDemand(false, &st) == kIOReturnSuccess);
  assert(st.sleepHolders == 0 && st.desiredLevel == 0u && !st.dirty && !st.confirmedValid);

  h1->release(); h2->release(); hao->release();
  c1->release(); c2->release(); cao->release();
 }

 /* ===== T5: Non-RPMh controller refuses SLEEP with Unsupported ===== */
 {
  auto *plain = fixtureAlloc<PlainController>();
  assert(provider->registerController(plain) == kIOReturnSuccess);
  auto *cg = fixtureAlloc<IOService>(); cg->setName("c8-gcc");
  const char nm[] = "gcc1";
  const uint32_t pair[2] = {kIOQcomCCGCC, 1};
  setData(cg, "sweet,clock-names", nm, sizeof nm);
  setData(cg, "sweet,clocks", pair, sizeof pair);
  IOQcomClockHandle *hg = nullptr;
  assert(provider->acquireClock(cg, "gcc1", &hg) == kIOReturnSuccess && hg);
  IOQcomClockSleepState sg{};
  assert(hg->setSleepDemand(true, &sg) == kIOReturnUnsupported);
  assert(hg->copySleepState(&sg) == kIOReturnUnsupported);
  hg->release(); cg->release();
  assert(provider->withdrawController(plain) == kIOReturnSuccess);
  plain->release();
 }

 /* ===== T6: Board-shaped runDiagnostics() -> diagnoseSleepDemand() ===== */
 {
  messages.clear();
  trace.clear();
  fireDelayed();
  /* Count ACTIVE TCS writes before and after an isolated diagnoseSleepDemand() call */
  const unsigned activeAddrBefore = addressWords(0x30008);
  const size_t traceBeforeDiag = trace.size();
  provider->diagnoseSleepDemand(nullptr);
  assert(addressWords(0x30008) == activeAddrBefore);
  assert(trace.size() == traceBeforeDiag); /* ZERO TCS writes! */

  assert(logged("planID=C8 resource=cc3:0x1 consumer=sweetclock-diag phase=sleep-query result=0 supported=1 alias-held=1 holders=1 desired=0x3 confirmed=0/0 dirty=1 "));
  assert(logged("planID=C8 resource=cc3:0x2 clock=xo.lvl.ao phase=sleep-set result=" + std::to_string(kIOReturnUnsupported) + " detail=sleep-unsupported states=active,wake-only dirty=1; software-only, no TCS write"));
  assert(logged("planID=C8 resource=cc3:0x1 consumer=sweetclock-diag phase=sleep-done result=0 detail=sleep-demand-saved peak-desired=0x3 final-desired=0 final-dirty=0 ao-refused=1 active-unchanged=1 tcs-writes=0; software-only"));

  /* Verify EVERY C8 row fits strictly within the 254-byte serial console budget! */
  unsigned c8Rows = 0;
  for (auto &m : messages) {
   if (m.find("planID=C8") != std::string::npos) {
    ++c8Rows;
    size_t len = m.size();
    while (len > 0 && (m[len - 1] == '\n' || m[len - 1] == '\r')) --len;
    assert(len <= 254u);
    if (getenv("MH2LM_C801_DUMP")) printf("C801_ROW:%s", m.c_str());
   }
  }
  assert(c8Rows >= 7u);
 }

 /* ===== T7: Withdrawn controller returns NotReady on bound handle ===== */
 {
  auto *c = clockConsumer("c8-wd", "xo.lvl", 1);
  IOQcomClockHandle *h = nullptr;
  assert(provider->acquireClock(c, "xo.lvl", &h) == kIOReturnSuccess && h);
  backend->stop(node);
  IOQcomClockSleepState sw{};
  assert(h->setSleepDemand(true, &sw) == kIOReturnNotReady);
  assert(h->copySleepState(&sw) == kIOReturnNotReady);
  h->release(); c->release();
 }

 assert(provider->registeredWrites() == 0);
 backend->release();
 provider->stop(pn); provider->release();
 sleepOwner = nullptr; waitHook = nullptr; unpublishOwner();
 owner->stop(on); owner->release(); on->release();
 node->release(); pn->release();
 assert(!live && !liveMaps);
 printf("PASS: C8-01 software-only SLEEP state-set demand on IOQcomRPMhCC (ACTIVE/SLEEP independence, zero TCS writes, xo.lvl demand/withdraw/multi-holder/8-slot-cap, xo.lvl.ao Unsupported refusal, dirty vs confirmed/desired separation, non-RPMh & withdrawn refusal, and board-shaped diagnoseSleepDemand under 254-byte budget)\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-c801-') as temp:
    cpp = Path(temp) / 'test.cpp'
    clk_hdr_pub = base_ns['clock_header'].replace(
        'void diagnoseSleepDemand(IOService *consumer);',
        'public:\n\tvoid diagnoseSleepDemand(IOService *consumer);\nprivate:',
        1,
    )
    rpm_hdr_pub = base_ns['rpmhcc_header'].replace(
        'bool fSleepConfirmedValid;',
        'public:\n\tbool fSleepConfirmedValid;',
        1,
    ).replace(
        'void fillSleepState(',
        'private:\n\tvoid fillSleepState(',
        1,
    )
    cpp.write_text(
        base_ns['prelude'] + base_ns['extra'] +
        base_ns['dn']['DSI_MEMORY_FIXTURE'] + base_ns['dn']['pool_fixture'] +
        base_ns['dn']['header'] + base_ns['dn']['source'] +
        clk_hdr_pub + base_ns['provider'] +
        rpm_hdr_pub + base_ns['rpmhcc_source'] +
        base_ns['rpmh_helpers'] + base_helpers + '\n' + c801_main
    )
    binary = Path(temp) / 'test'
    subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                    str(cpp), '-o', str(binary)], check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '') + ':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=60)
