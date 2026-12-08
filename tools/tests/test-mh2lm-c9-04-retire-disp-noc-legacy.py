#!/usr/bin/env python3
"""C9-04 host verification test: retirement of SweetMDSS's legacy non-delegated
display RSC/GIC direct-write path and tightly-coupled legacy [MM1, MM0]
dual-ledger compatibility branch.

Verifies both static source-level removal invariants and full-stack ASan/UBSan
runtime behavior (with real IOQcomClockProvider + IOQcomDispCC +
IOQcomRSCChannel(apps) + IOQcomRSCChannel(display) + IOQcomDispBCM + SweetMDSS,
ZERO fixture doors):
  1. Missing sweet,display-noc-delegated -> SweetMDSS::start() fails closed,
     zero fMaps[13..15], zero RSC/GIC accesses, zero fallback.
  2. Invalid sweet,display-noc-delegated (0, 2, wrong length) -> fails closed.
  3. Read-only display IOQcomRSCChannel -> refused with detail=channel-read-only,
     zero fallback, zero RSC writes.
  4. Non-exclusive [MM1, MM0] VCD -> unconditionally refused with
     detail=vcd-not-exclusive, zero fallback, zero RSC writes.
  5. Full natural boot + screen-off + wake through sole production path
     (IOQcomRSCChannel(display) + IOQcomDispBCM + IOQcomDispCC), proving
     zero dual-owner diagnostics, zero legacy MM1/MM0 ledger writes, and
     preservation of unmigrated MC0/SH0/ACV compatibility path.

Usage: test-mh2lm-c9-04-retire-disp-noc-legacy.py EXTRACTED_XNU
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

disp_cpp = (arm / 'IOQcomDispCC.cpp').read_text()
door_h = (arm / 'SweetDispRscDoor.h').read_text()
door_cpp = (arm / 'SweetDispRscDoor.cpp').read_text()
mdss_cpp = (arm / 'SweetMDSS.cpp').read_text()
mdss_core = (arm / 'SweetMDSSCore.inc').read_text()
mdss_clk = (arm / 'SweetMDSSClock.inc').read_text()
mdss_noc = (arm / 'SweetMDSSNoC.inc').read_text()
mdss_link = (arm / 'SweetMDSSLink.inc').read_text()


def strip_comments(src: str) -> str:
    src = re.sub(r'/\*.*?\*/', '', src, flags=re.S)
    src = re.sub(r'//[^\n]*', '', src)
    return src


core_code = strip_comments(mdss_core)
clk_code = strip_comments(mdss_clk)
noc_code = strip_comments(mdss_noc)

# ---- 1. Static C9-04 single-writer & retired-path-removal invariants ----
assert disp_cpp.count('writeRegister(') == 10
assert disp_cpp.count('*(volatile uint32_t *)') == 1
assert disp_cpp.count('kIOQcomGdscOnMask') == 5
assert disp_cpp.count('kIOQcomDomainCapPowerOn') == 1
assert disp_cpp.count('kIOQcomDomainCapPowerOff') == 1

assert 'dp_wr(' not in core_code and '0x3000' not in core_code
assert 'dp_wr(' not in clk_code
assert 'dp_wr(' not in noc_code and 'dp_wr64(' not in noc_code

for banned in (
    'fMaps[11]', 'fMaps[13]', 'fMaps[14]', 'fMaps[15]',
    '0x0af20000', '0x0af21c00', '0x0af30000', '0x17a00000',
    'noCLegacyIRQThunk', 'handleNoCIRQ', 'active-exec=module',
    'sweet_disp_rsc_irq_claim_legacy', 'sweet_disp_rsc_irq_release_legacy',
    'fDispBCMActive', 'firstLegacy', 'firstOrder', 'fNoCTCSBase',
    'fNoCWrapper', 'fNoCIRQClaimed', 'fNoCIRQTouched', 'fNoCIRQConfigured',
    'fNoCIRQOnline', 'fNoCIRQArmed', 'fNoCIRQEntries', 'fNoCIRQDeadline',
):
    assert banned not in noc_code, f'retired symbol {banned} still in SweetMDSSNoC.inc'

for banned_re in (r'\bfNoCDelegated\b', r'\bfNoCRSC\b'):
    assert not re.search(banned_re, noc_code), f'retired {banned_re} still in SweetMDSSNoC.inc'
    assert not re.search(banned_re, mdss_cpp), f'retired {banned_re} still in SweetMDSS.cpp'
for banned in (
    'fDispBCMActive', 'fNoCRSC,', 'fNoCTCSBase', 'fNoCWrapper',
    'fNoCIRQClaimed', 'fNoCIRQTouched', 'fNoCIRQConfigured',
    'fNoCIRQOnline', 'fNoCIRQArmed', 'fNoCIRQEntries', 'fNoCIRQDeadline',
    'noCLegacyIRQThunk', 'handleNoCIRQ',
):
    assert banned not in mdss_cpp, f'retired member {banned} still in SweetMDSS.cpp'

for banned in ('sweet_disp_rsc_irq_claim_legacy', 'sweet_disp_rsc_irq_release_legacy'):
    assert banned not in door_h, f'retired {banned} still in SweetDispRscDoor.h'
    assert banned not in door_cpp, f'retired {banned} still in SweetDispRscDoor.cpp'

# Mandatory delegated gate and unconditional single-path markers
for req in (
    'SWEET MDSS NOC: sweet,display-noc-delegated=1 required; legacy display RSC path retired, no fallback',
    'SWEET MDSS NOC: disp-exec=delegated maps=none; no rsc/tcs/wrapper/gic window here, no irq handler here',
    'SWEET MDSS NOC: active-exec=delegated tcs=%u commands=%u open=%u owner=IOQcomRSCChannel irq=161 epoch=%u channel-irqs=%u channel-stores=%u',
    'SWEET DISP BCM: group=mm-vcd phase=bind detail=vcd-not-exclusive',
    'for (unsigned r=SweetBCMSH0;r<SweetDisplayBCMCount;++r)',
):
    assert req in mdss_noc, f'missing {req} in SweetMDSSNoC.inc'

# Unmigrated code must remain intact (C9-04 boundary)
assert 'SweetBCMSH0' in mdss_noc
assert mdss_link.count('dp_wr(dp_dispcc') >= 9

# ---- 2. Reuse C6-14 / C6-13 full-stack E2E harness (ZERO fixture doors) ----
here = Path(__file__).resolve().parent
c614_script = here / 'test-mh2lm-disp-bcm-group.py'
c614_src = c614_script.read_text()
c614_prefix = c614_src.rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0]
c614_ns = {'__file__': str(c614_script), '__name__': 'c904_base'}
exec(compile(c614_prefix, str(c614_script), 'exec'), c614_ns)

c613_ns = c614_ns['c613_ns']
c613_glue_header = c614_ns['c613_glue_header']
real_bcm_helpers = c614_ns['real_bcm_helpers']

c904_main = r'''
int main() {
 /* ===== TEST 1: Missing sweet,display-noc-delegated refuses start() (zero maps, zero fallback) ===== */
 {
  resetRegs(); messages.clear(); trace.clear(); offPLLs = 2;
  seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
  RealClockStack cs; cs.start();
  nocFixtures();
  auto *d = displayNub();
  if (d->properties.count("sweet,display-noc-delegated")) {
   d->properties["sweet,display-noc-delegated"]->release();
   d->properties.erase("sweet,display-noc-delegated");
  }
  auto *m = new SweetMDSS();
  assert(!m->start(d));
  assert(m->fMaps[13] == nullptr && m->fMaps[14] == nullptr && m->fMaps[15] == nullptr);
  assert(!m->fNoCEnabled);
  assert(hasMsg("SWEET MDSS NOC: sweet,display-noc-delegated=1 required; legacy display RSC path retired, no fallback"));
  assert(countDispRscWrites() == 0u);
  m->release();
  dropNub(d);
  cs.stop();
 }

 /* ===== TEST 2: Invalid sweet,display-noc-delegated (0, 2, short) refuses start() ===== */
 {
  const uint32_t badVals[] = {0u, 2u};
  for (unsigned k = 0; k < 3; ++k) {
   resetRegs(); messages.clear(); trace.clear(); offPLLs = 2;
   seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
   RealClockStack cs; cs.start();
   nocFixtures();
   auto *d = displayNub();
   if (d->properties.count("sweet,display-noc-delegated")) {
    d->properties["sweet,display-noc-delegated"]->release();
    d->properties.erase("sweet,display-noc-delegated");
   }
   if (k < 2) {
    d->properties["sweet,display-noc-delegated"] = OSData::withBytes(&badVals[k], 4);
   } else {
    uint16_t shortOne = 1;
    d->properties["sweet,display-noc-delegated"] = OSData::withBytes(&shortOne, 2);
   }
   auto *m = new SweetMDSS();
   assert(!m->start(d));
   assert(!m->fNoCEnabled && m->fMaps[13] == nullptr && m->fMaps[14] == nullptr && m->fMaps[15] == nullptr);
   assert(countDispRscWrites() == 0u);
   m->release();
   dropNub(d);
   cs.stop();
  }
 }

 /* ===== TEST 3: Read-only display IOQcomRSCChannel refused (zero fallback, zero RSC writes) ===== */
 {
  resetRegs(); messages.clear(); trace.clear(); offPLLs = 2;
  seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
  RealClockStack cs; cs.start();
  auto *anub = makeAppsRscNub(true);
  auto *apps = new IOQcomRSCChannel();
  assert(apps->start(anub));
  auto *dnub = makeDispRscNub(false); /* read-only */
  auto *disp = new IOQcomRSCChannel();
  assert(disp->start(dnub));
  {
   DelegateScope ds(true, true);
   Harness h;
   initNaturalRegs(); seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
   h.begin();
   for (unsigned j = 0; j < 2000 && h.m->fScanoutState != SweetScanoutFailed; ++j) h.step();
   assert(h.m->fScanoutState == SweetScanoutFailed);
   assert(!h.m->fNoCInstalled);
   assert(hasMsg("detail=channel-read-only stores-here=0 irq-handlers-here=0"));
   assert(countDispRscWrites() == 0u && disp->channelStores() == 0u);
  }
  disp->stop(dnub); disp->release(); dnub->release();
  apps->stop(anub); apps->release(); anub->release();
  cs.stop();
 }

 /* ===== TEST 4: Non-exclusive [MM1, MM0] VCD unconditionally refused (zero fallback) ===== */
 {
  resetRegs(); messages.clear(); trace.clear(); offPLLs = 2;
  seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
  RealClockStack cs; cs.start();
  auto *anub = makeAppsRscNub(true);
  auto *apps = new IOQcomRSCChannel();
  assert(apps->start(anub));
  auto *dnub = makeDispRscNub(true);
  auto *disp = new IOQcomRSCChannel();
  assert(disp->start(dnub));
  {
   DelegateScope ds(true, true);
   Harness h;
   initNaturalRegs(); seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
   regs[DB + 564 + 8 * 3] = 64u | (4u << 16); /* SH0 collides with MM1/MM0 VCD 4 */
   h.begin();
   for (unsigned j = 0; j < 2000 && h.m->fScanoutState != SweetScanoutFailed; ++j) h.step();
   assert(h.m->fScanoutState == SweetScanoutFailed);
   assert(!h.m->fDispBCM.bound());
   assert(hasMsg("SWEET DISP BCM: group=mm-vcd phase=bind detail=vcd-not-exclusive"));
   assert(countDispRscWrites() == 0u && disp->channelStores() == 0u);
  }
  disp->stop(dnub); disp->release(); dnub->release();
  apps->stop(anub); apps->release(); anub->release();
  cs.stop();
 }

 /* ===== TEST 5: Natural boot + release/reacquire through sole production path ===== */
 {
  resetRegs(); messages.clear(); trace.clear(); offPLLs = 2;
  seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
  RealClockStack cs; cs.start();
  auto *anub = makeAppsRscNub(true);
  auto *apps = new IOQcomRSCChannel();
  assert(apps->start(anub));
  auto *dnub = makeDispRscNub(true);
  auto *disp = new IOQcomRSCChannel();
  assert(disp->start(dnub));
  {
   DelegateScope ds(true, true);
   Harness h;
   initNaturalRegs(); seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
   h.begin();
   h.finish();
   assert(h.m->fScanoutState == SweetScanoutActive && sourceWritten());
   assert(h.m->fNoCInstalled && h.m->fNoCDelegatedEpoch >= 1u);
   assert(h.m->fMaps[13] == nullptr && h.m->fMaps[14] == nullptr && h.m->fMaps[15] == nullptr);
   assert(h.m->fDispBCM.bound() && h.m->fDispBCM.owned());
   /* Zero legacy MM1/MM0 ledger writes; unmigrated MC0/SH0/ACV intact */
   assert(h.m->fNoCApplied[SweetBCMMM1] == 0u && h.m->fNoCApplied[SweetBCMMM0] == 0u);
   assert((h.m->fNoCOwned & ((1u << SweetBCMMM1) | (1u << SweetBCMMM0))) == 0u);
   assert((h.m->fNoCOwned & ((1u << SweetBCMSH0) | (1u << SweetBCMMC0) | (1u << SweetBCMACV))) ==
          ((1u << SweetBCMSH0) | (1u << SweetBCMMC0) | (1u << SweetBCMACV)));
   /* Zero dual-owner diagnostics */
   assert(hasMsg("SWEET MDSS NOC: active-exec=delegated "));
   assert(!hasMsg("active-exec=module"));
   assert(!hasMsg("SWEET MDSS NOC IRQ: INTID161 configured"));
   assert(disp->channelStores() > 0u && sweet_disp_rsc_door_irqs() >= 4u);
   assert(apps->channelStores() > 0u);
  }
  disp->stop(dnub); disp->release(); dnub->release();
  apps->stop(anub); apps->release(); anub->release();
  cs.stop();
 }

 printf("PASS: C9-04 retired legacy display RSC direct-write path & [MM1, MM0] dual-ledger fallback (sole production path IOQcomRSCChannel + IOQcomDispBCM verified, mandatory delegation enforced, zero fallback, zero dual-owner diagnostics, unmigrated MC0/SH0/ACV & Link RCG preserved)\n");
 return 0;
}
'''

full_cpp = (
    c613_ns['patched_prelude'] + '\n'
    + c613_ns['c605_ns']['actual']['DSI_MEMORY_FIXTURE'] + '\n'
    + c613_ns['c605_ns']['actual']['pool_fixture'] + '\n'
    + c613_ns['c605_ns']['actual']['header'] + '\n'
    + c613_ns['actual_source'] + '\n'
    + c613_ns['c605_ns']['clock_header'] + '\n'
    + c613_ns['c605_ns']['disp_header'] + '\n'
    + c613_ns['c605_ns']['clock_source'] + '\n'
    + c613_ns['c605_ns']['disp_source'] + '\n'
    + c613_ns['db_header'] + '\n'
    + c613_ns['rsc_header'] + '\n'
    + c613_ns['db_source'] + '\n'
    + c613_ns['rsc_source'] + '\n'
    + 'static bool gDelegateMdss = false;\nstatic bool gDelegateRpmh = false;\n'
    + real_bcm_helpers + '\n'
    + c613_ns['patched_base_header'] + '\n'
    + c613_glue_header + '\n'
    + c904_main
)

with tempfile.TemporaryDirectory(prefix='mh2lm-c904-') as td:
    td = Path(td)
    cpp = td / 'test.cpp'
    binary = td / 'test'
    cpp.write_text(full_cpp)
    subprocess.run(
        [os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
         '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
         str(cpp), '-o', str(binary)],
        check=True,
    )
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '') + ':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=120)
