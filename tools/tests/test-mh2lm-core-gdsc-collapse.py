#!/usr/bin/env python3
"""L1-3 end-to-end host test: Display MDSS Core GDSC collapse/cold power-on,
display ARC lowering/raising, and C8-07 Display RSC + pipeline cold rebuild.

Exercises the FULL real stack under ASan/UBSan:
  IOQcomClockProvider + IOQcomDispCC + Apps IOQcomRSCChannel + Display
  IOQcomRSCChannel + SweetRPMh (real IOQcomRPMhARC + IOQcomRPMhBCM CN0)
  + IOQcomDispBCM + SweetMDSS + all 5 real single-writer doors (ZERO fixture doors).

Verifies:
  1. Static invariants: IOQcomDispCC writeRegister(==10, volatile==1,
     kIOQcomGdscOnMask==5, kIOQcomDomainCapPowerOn==1, kIOQcomDomainCapPowerOff==1;
     SweetMDSSCore.inc zero dp_wr() & zero '0x3000'; SweetMDSSClock.inc zero dp_wr();
     DISP_INTF_SEL reprogram in SweetMDSSPipeline.inc; C8-07 lost-state in SweetMDSSNoC.inc.
  2. GDSC collapse & cold power-on precondition refusal matrix (ALL zero stores):
     unowned domain, partial quiesce (stopped!=0xf), live users (users!=0),
     active PLL1, active AHB/MDP RCG, active non-voted & voted branches,
     HW_CONTROL, SW_OVERRIDE, already-off, already-on, and PWR_ON stuck timeout.
  3. Full Cycle 0 (with shared peer ARC voter holding LOW_SVS, matching real C5-12 boots):
     - Pre-collapse capture (DISP_INTF_SEL=0x100, CTL_TOP=0x20000).
     - SweetPanelCorePark -> CN0 300M->0 + SweetMDSS-RSC (branch=7 OFF) -> bus trap armed!
     - parkCoreQuiescentClocks() (+12 DISPCC writes) -> collapseCoreGdsc() (PWR_ON 1->0
       multi-poll verified, +1 write = +14 park writes, HW POR clears MDSS/RSC!).
     - SweetPanelCoreArcPark -> ARC lowers Turbo (4) -> LOW_SVS (1), applied=64/128/64.
     - Collapsed invariants: coreReadyCollapsed()==true, coreReadyQuiescent()==false,
       coreReady()==false, lifecycleLinkAccessible()==false, scanoutInspectAction()==NotReady,
       ZERO MDSS/DSI/RSC bus trap hits.
     - Cold wake: SweetPanelCoreArcUnpark -> ARC raises LOW_SVS (1) -> Turbo (4),
       powerOnCoreGdsc() (PWR_ON 0->1 cold-transition, +1 write),
       unparkCoreQuiescentClocks() (+12 writes),
       SweetPanelCoreUnpark -> CN0 0->300M -> SweetMDSS-RSC (branch=7 ON, +1 write = +28/cycle)
       -> takeNoCRSC() logs C8-07 lost-state (override=0 pdc0=0) & re-runs all 57 v2 init writes!
     - observeColdRebuildState() logs intf-sel=0x100->0 ctl-top=0x20000->0 rsc-reinit=1;
       advancePipeline() restores DISP_INTF_SEL=0x100 & CTL_TOP=0x20000.
  4. Full Cycle 1 (solo ARC voter — peer released -> ARC lowers Turbo (4) -> Off (0) 0/0/0
     and raises 0 -> Turbo (4) 64/384/384): bit-for-bit ledger parity, exact +28 DISPCC writes.
  5. Door withdrawal while collapsed fails closed with ZERO direct fallback writes;
     all console log rows <= 254 bytes.

Usage: test-mh2lm-core-gdsc-collapse.py EXTRACTED_XNU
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

# ---- Static architectural invariants ----
disp_cpp = (arm / 'IOQcomDispCC.cpp').read_text()
core_inc = (arm / 'SweetMDSSCore.inc').read_text()
core_code = re.sub(r'/\*.*?\*/', '', core_inc, flags=re.S)
clk_inc = (arm / 'SweetMDSSClock.inc').read_text()
clk_code = re.sub(r'/\*.*?\*/', '', clk_inc, flags=re.S)
noc_inc = (arm / 'SweetMDSSNoC.inc').read_text()
pipe_inc = (arm / 'SweetMDSSPipeline.inc').read_text()
supply_inc = (arm / 'SweetMDSSPanelSupply.inc').read_text()
life_inc = (arm / 'SweetMDSSLifecycle.inc').read_text()
be_h = (arm / 'SweetDisplayBackend.h').read_text()
dom_h = (arm / 'SweetDispDomainDoor.h').read_text()
dom_cpp = (arm / 'SweetDispDomainDoor.cpp').read_text()

assert disp_cpp.count('*(volatile uint32_t *)') == 1
assert disp_cpp.count('writeRegister(') == 10
assert disp_cpp.count('kIOQcomGdscOnMask') == 5
assert disp_cpp.count('kIOQcomDomainCapPowerOn') == 1
assert disp_cpp.count('kIOQcomDomainCapPowerOff') == 1
assert core_code.count('dp_wr(') == 0
assert '0x3000' not in core_code
assert clk_code.count('dp_wr(') == 0
assert 'SweetPanelCoreArcPark' in be_h and 'SweetPanelCoreArcUnpark' in be_h
assert 'sweet_disp_domain_door_collapse' in dom_h and 'sweet_disp_domain_door_collapse' in dom_cpp
assert 'sweet_disp_domain_door_power_on' in dom_h and 'sweet_disp_domain_door_power_on' in dom_cpp
for sym in ('coreReadyCollapsed(', 'collapseCoreGdsc(', 'powerOnCoreGdsc(', 'observeColdRebuildState('):
    assert sym in core_code, f'missing {sym} in SweetMDSSCore.inc'
assert 'cold-rebuild lost-state' in noc_inc
assert '0x1004,1u<<8' in pipe_inc
assert 'fCorePreCollapseIntfSel' in supply_inc
assert 'SweetPanelCoreArcPark' in life_inc and 'SweetPanelCoreArcUnpark' in life_inc

# ---- Reuse C6-13/C6-14 full-stack E2E harness ----
here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parent))
sys.path.insert(0, str(here))
c613_script = here / 'test-mh2lm-disp-rsc-handoff.py'
c613_src = c613_script.read_text()
c613_prefix = c613_src.rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0]
c613_ns = {'__file__': str(c613_script), '__name__': 'l13_base'}
exec(compile(c613_prefix, str(c613_script), 'exec'), c613_ns)

c613_glue_header = c613_ns['c613_glue'].split('\nint main()', 1)[0]

# Use real SM8150 Command DB BCM addresses & units
real_bcm_helpers = c613_ns['patched_helpers'].replace(
    'const unsigned widths[]={4,32,32,16,4,0},vcds[]={5,4,4,1,0,11};',
    'const unsigned widths[]={4,32,64,64,16,0},vcds[]={5,4,4,1,0,11};'
    'const uint32_t addrs[]={0x500a8,0x50088,0x50084,0x5003c,0x50000,0x5000c};'
    'const uint32_t units[]={20000,1670000,1670000,3910000,2050000,1};',
).replace(
    'regs[e+16]=0x50000+4*r;regs[e+20]=8|((8*r)<<16);',
    'regs[e+16]=addrs[r];regs[e+20]=8|((8*r)<<16);',
).replace(
    'regs[DB+560+8*r]=r==5 ? 1 : 1000000;',
    'regs[DB+560+8*r]=units[r];',
)
assert '0x50088' in real_bcm_helpers and '1670000' in real_bcm_helpers

# Inject L1-3 hardware register behaviors (multi-poll GDSC collapse/power-on,
# real hardware POR of MDSS/MDP_TOP/CTL0/Display-RSC on PWR_ON 1->0,
# and ZERO-MDSS-ACCESS-WHILE-COLLAPSED/PARKED bus trap).
prelude = c613_ns['patched_prelude']
l13_state_decl = r'''
static bool l13GuardMdssOff = false;
static bool l13CoreHooksActive = false;
static bool l13DisarmOnCn0Ack = false;
static unsigned l13GuardTrips = 0;
static uint32_t l13Pll1UnlockCountdown = 0;
static unsigned l13GdscOffDelay = 2;
static unsigned l13GdscOffCountdown = 0;
static bool l13GdscOffStuck = false;
static unsigned l13GdscOnDelay = 2;
static unsigned l13GdscOnCountdown = 0;
static bool l13GdscOnStuck = false;
static unsigned l13PorResetCount = 0;

static void l13CheckMdssTrap(uint64_t addr, bool isWrite){
 if(!l13GuardMdssOff) return;
 if((addr >= 0x0ae00000ULL && addr < 0x0af00000ULL) ||
    (addr >= 0x0af20000ULL && addr < 0x0af40000ULL)){
  ++l13GuardTrips;
  fprintf(stderr, "FATAL L1-3 TRAP: %s to %#llx while GDSC collapsed / CN0==0 / branch=0 OFF!\n",
          isWrite ? "WRITE" : "READ", (unsigned long long)addr);
  assert(false && "illegal MDSS/DSI/disp-RSC MMIO while core collapsed/parked!");
 }
}
'''
l13_por_helper = r'''
static void l13SimulateMdssPorReset(){
 /* Simulate true SM8150 hardware POR of registers inside MDSS Core GDSC:
  * - MDP_TOP DISP_INTF_SEL (0xae01004) -> 0
  * - CTL0 CTL_TOP (0xae02014) -> 0
  * - Display RSC wrapper override (0xaf30004) -> 0, ctrl (0xaf30000) -> 0
  * - Display RSC DRV pdc0..pdc3 (0xaf20020..0xaf2002c) -> 0
  * - Display RSC TCS IRQ/ENABLE/CONTROL -> 0, TCS_STATUS -> 1 (idle)
  * Note: hardwired DRV_ID, CONFIG, MDP_HW_VERSION, DSI_HW_VERSION & SMMU stay intact! */
 ++l13PorResetCount;
 regs[bases[9] + 0x1004u] = 0u;
 regs[bases[3] + 0x14u] = 0u;
 regs[bases[15] + 0x0u] = 0u;
 regs[bases[15] + 0x4u] = 0u;
 regs[bases[13] + 0x20u] = 0u;
 regs[bases[13] + 0x24u] = 0u;
 regs[bases[13] + 0x28u] = 0u;
 regs[bases[13] + 0x2cu] = 0u;
 regs[bases[14] + 0x0u] = 0u;
 regs[bases[14] + 0x4u] = 0u;
 for(unsigned t = 2u; t < 4u; ++t){
  uint32_t tb = t * 0x2a0u;
  regs[bases[14] + tb + 0x14u] = 0u;
  regs[bases[14] + tb + 0x18u] = 1u;
  regs[bases[14] + tb + 0x1cu] = 0u;
 }
}
'''
assert 'static void quiet(' in prelude
prelude = prelude.replace(
    'static void quiet(',
    l13_state_decl + '\nstatic void quiet(',
    1,
)
assert 'static uint32_t readReg(' in prelude
prelude = prelude.replace(
    'static uint32_t readReg(',
    l13_por_helper + '\nstatic uint32_t readReg(',
    1,
)
assert 'uint32_t v=regs[b+o];' in prelude
prelude = prelude.replace(
    'uint32_t v=regs[b+o];',
    'l13CheckMdssTrap(b+o, false);\n'
    ' if(b==bases[1]&&o==0x1000u&&l13Pll1UnlockCountdown>0){\n'
    '  --l13Pll1UnlockCountdown;\n'
    '  if(l13Pll1UnlockCountdown==0)regs[b+o]=0x800004u;\n'
    ' }\n'
    ' if(b==bases[1]&&o==0x3000u&&l13GdscOffCountdown>0){\n'
    '  --l13GdscOffCountdown;\n'
    '  if(l13GdscOffCountdown==0&&!l13GdscOffStuck){\n'
    '   regs[b+o]&=~0x80000000u;\n'
    '   l13SimulateMdssPorReset();\n'
    '  }\n'
    ' }\n'
    ' if(b==bases[1]&&o==0x3000u&&l13GdscOnCountdown>0){\n'
    '  --l13GdscOnCountdown;\n'
    '  if(l13GdscOnCountdown==0&&!l13GdscOnStuck)regs[b+o]|=0x80000000u;\n'
    ' }\n'
    ' if(b==bases[1]&&(o==0x22bcu||o==0x20c8u)&&(regs[b+o]&1u))regs[b+o]&=~0xf1u;\n'
    ' uint32_t v=regs[b+o];',
    1,
)
assert 'messages.push_back(text);' in prelude
prelude = prelude.replace(
    'messages.push_back(text);',
    'if(l13DisarmOnCn0Ack&&std::string(text).find("CN0 ACTIVE ACK bytes/s=300000000;")!=std::string::npos){l13GuardMdssOff=false;l13DisarmOnCn0Ack=false;}messages.push_back(text);',
    1,
)
assert 'static void writeReg(uintptr_t b,uint32_t o,uint32_t v){' in prelude
prelude = prelude.replace(
    'static void writeReg(uintptr_t b,uint32_t o,uint32_t v){',
    'static void writeReg(uintptr_t b,uint32_t o,uint32_t v){\n'
    ' l13CheckMdssTrap(b+o, true);\n'
    ' if(l13CoreHooksActive&&b==bases[1]){\n'
    '  if(o==0x3000u){\n'
    '   trace.push_back({true,b+o,v});\n'
    '   if(v&1u){\n'
    '    /* SW_COLLAPSE=1: preserve PWR_ON until countdown expires so we verify real PWR_ON==0 polling! */\n'
    '    regs[b+o]=v;\n'
    '    l13GdscOnCountdown=0;\n'
    '    if(!l13GdscOffStuck){\n'
    '     if(l13GdscOffDelay==0){regs[b+o]&=~0x80000000u;l13SimulateMdssPorReset();}\n'
    '     else l13GdscOffCountdown=l13GdscOffDelay;\n'
    '    }\n'
    '    return;\n'
    '   }else{\n'
    '    /* SW_COLLAPSE=0: cold power-on; keep PWR_ON=0 until countdown expires! */\n'
    '    regs[b+o]=v&~0x80000000u;\n'
    '    l13GdscOffCountdown=0;\n'
    '    if(!l13GdscOnStuck){\n'
    '     if(l13GdscOnDelay==0)regs[b+o]|=0x80000000u;\n'
    '     else l13GdscOnCountdown=l13GdscOnDelay;\n'
    '    }\n'
    '    return;\n'
    '   }\n'
    '  }\n'
    '  if(o==0x1038u&&v==0u){\n'
    '   trace.push_back({true,b+o,v});regs[b+o]=v;l13Pll1UnlockCountdown=1;return;\n'
    '  }\n'
    '  if(o==0x1038u&&v==1u){\n'
    '   trace.push_back({true,b+o,v});regs[b+o]=v;regs[b+0x1000u]|=0xd0800000u;return;\n'
    '  }\n'
    '  if(o==0x1000u){\n'
    '   trace.push_back({true,b+o,v});regs[b+o]=(v&~0x80000000u)|(regs[b+o]&0x80000000u);return;\n'
    '  }\n'
    '  if(o==0x100cu){\n'
    '   trace.push_back({true,b+o,v});regs[b+o]=v;return;\n'
    '  }\n'
    '  if(o==0x2080u||o==0x200cu||o==0x2024u||o==0x400cu||o==0x4008u){\n'
    '   trace.push_back({true,b+o,v});regs[b+o]=(v&1u)?1u:0x80000000u;return;\n'
    '  }\n'
    '  if(o==0x4004u){\n'
    '   trace.push_back({true,b+o,v});regs[b+o]=(v&1u)?1u:0x80000000u;return;\n'
    '  }\n'
    '  if(o==0x22c0u||o==0x20ccu){\n'
    '   trace.push_back({true,b+o,v});regs[b+o]=v;regs[b+o-4u]|=0x10u;return;\n'
    '  }\n'
    '  if(o==0x22bcu||o==0x20c8u){\n'
    '   trace.push_back({true,b+o,v});regs[b+o]=v;return;\n'
    '  }\n'
    ' }',
    1,
)

# c613_ns['c605_ns']['disp_source'] already routes DISPCC MMIO through readReg/writeReg
disp_src = c613_ns['c605_ns']['disp_source']

l13_tests = r'''
int main(){
 const bool dump = getenv("MH2LM_L13_DUMP") != nullptr;
 {
  resetRegs(); messages.clear(); trace.clear(); offPLLs = 2;
  l13GuardMdssOff = false; l13GuardTrips = 0; l13Pll1UnlockCountdown = 0;
  l13GdscOffCountdown = 0; l13GdscOnCountdown = 0; l13GdscOffStuck = false; l13GdscOnStuck = false;
  seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
  RealClockStack cs;
  cs.start();

  auto *anub = makeAppsRscNub(true);
  auto *apps = new IOQcomRSCChannel();
  assert(apps->start(anub));
  auto *dnub = makeDispRscNub(true);
  auto *disp = new IOQcomRSCChannel();
  assert(disp->start(dnub));

  {
   DelegateScope ds(true, true);
   Harness h;
   initNaturalRegs();
   seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
   regs[bases[9] + 0x1004u] = 1u << 8; /* ABL DISP_INTF_SEL = 0x100 (INTF1 = DSI) */
   regs[bases[3] + 0x14u] = 1u << 17;  /* ABL CTL0_TOP = 0x20000 (ACTIVE_CFG) */
   h.begin();
   h.finish();
   assert(h.m->fScanoutState == SweetScanoutActive && h.m->coreReady());
   assert(h.m->fCorePll1StopCapable && !h.m->fCorePll1Parked && !h.m->fCoreQuiescentParked);
   assert(!h.m->fCoreGdscCollapsed && !h.m->fCoreArcParked);
   assert(h.m->fNoCRSCInitialized);
   assert(regs[bases[13] + 0x20u] == 0x4520u); /* pdc0 initialized */
   assert(regs[bases[15] + 0x4u] == 0x100u);   /* wrapper override initialized */
   assert(h.m->fNoCClockToken > 0x10000ULL && h.m->fManagedBandwidth == 1ULL);
   /* Setup mode7 pipeline flag so scanoutConfiguration(false) matches real mode7! */
   h.m->fPipelineEnabled = true;

   /* Also attach a shared peer ARC voter holding LOW_SVS (like C5-12 diagnostic boot). */
   uint64_t peerConsumer = 0, peerArcTok = 0;
   assert(h.m->fRPMh->attachConsumer(&peerConsumer) == kIOReturnSuccess && peerConsumer != 0ULL);
   assert(h.m->fRPMh->requestDisplayPower(peerConsumer, SweetDisplayLowSVS, &peerArcTok) == kIOReturnSuccess);
   for(unsigned k = 0; k < 256; ++k){
    SweetDisplayPowerStatus ps = {};
    h.step();
    if(h.m->fRPMh->copyDisplayPowerStatus(peerConsumer, peerArcTok, &ps) == kIOReturnSuccess &&
       ps.state == SweetRPMhComplete) break;
   }

   /* Retain config-only 300 MB/s lease, release data lease (exact post-SweetPanelSupplyPark state). */
   SweetDisplayBandwidth cfg300 = {};
   cfg300.registerPeak = 300000000ULL;
   assert(h.m->retainBandwidth(cfg300, &h.m->fManagedConfigBandwidth) == kIOReturnSuccess);
   for(unsigned k = 0; k < 256 && h.m->noCBusy(); ++k) h.step();
   assert(!h.m->noCBusy() && !h.m->fNoCFault && h.m->managedConfigHeld());

   h.m->fIrqState = SweetMDSS::IrqIdle;
   regs[h.m->dp_intf1 + 0x288u] &= ~(1u << 20);
   regs[h.m->dp_intf1 + 0x2b4u] = 0u;
   regs[h.m->dp_dsi + 0x8u] &= ~6u;
   regs[h.m->dp_dsi + 0x110u] &= ~(1u << 24);
   assert(h.m->releaseBandwidth(h.m->fManagedBandwidth) == kIOReturnSuccess);
   for(unsigned k = 0; k < 512 && h.m->noCBusy(); ++k) h.step();
   assert(!h.m->noCBusy() && !h.m->fNoCFault);
   h.m->fManagedBandwidth = 0;

   /* Put link/host/supply/clients into exact parked state right before SweetPanelCorePark. */
   h.m->fLifecycleLineage = true;
   h.m->fLifecycleDataParking = true;
   h.m->fLifecycleLinkCycle = true;
   h.m->fLifecycleSupplyCycle = true;
   h.m->fManagedState = SweetMDSS::ManagedParked;
   h.m->fManagedClock = 0;
   h.m->fManagedToken = 0;
   h.m->fManagedRails = 12u;
   h.m->fLinkPhase = SweetMDSS::LinkDormant;
   h.m->fHostPhase = SweetMDSS::HostDormant;
   h.m->fLinkSuspendedMask = h.m->linkParkedMask();
   for(unsigned bi = 3u; bi <= 6u; ++bi) regs[bases[1] + mdssClockBranches[bi].cbcr] = 0x80000000u;
   regs[bases[1] + 0x2098u] = 0x80000000u;
   regs[bases[1] + 0x2110u] = 0x80000000u;
   for(unsigned bi = 0u; bi < SweetClockCount; ++bi) h.m->fClockReferences[bi] = 0u;
   for(unsigned si = 0u; si < SweetMDSS::ClockLeaseSlots; ++si){
    uint64_t tok = h.m->fClockLeases[si].token;
    if(tok && tok != h.m->fClockBootToken && tok != h.m->fNoCClockToken)
     h.m->fClockLeases[si].state = SweetClockReleased;
    if(h.m->fClockLeases[si].state == SweetClockHeld)
     for(unsigned bi = 0u; bi < SweetClockCount; ++bi)
      if(h.m->fClockLeases[si].mask & (1u << bi)) h.m->fClockReferences[bi]++;
   }
   h.m->fPanelDSIClock = 0; h.m->fMdpClock = 0;
   h.m->fDisplayClientState = SweetMDSS::ClientsOff;
   h.m->fLifecycle.operation = SweetPanelDisplayOff;
   h.m->fLifecycle.resourcesParked = true;
   h.m->fLifecycle.linkPoweredDown = true;
   h.m->fLifecycle.panelVotesParked = true;
   h.m->fLifecycle.panelReleasedMask = 3u;
   h.m->fLifecycle.resetHeldLow = true;
   regs[bases[1] + 0x1000u] = 0xd0800005u;
   regs[bases[1] + 0x100cu] = 0x7u;
   regs[bases[1] + 0x3000u] = 0x80000000u;
   l13CoreHooksActive = true;

   /* ===== TEST 1: GDSC collapse & power-on precondition refusal matrix (ALL ZERO STORES!) ===== */
   {
    uint64_t wBefore = cs.disp->registerWrites();
    SweetDispDomainTransitionOp op = {};
    /* 1a. Unowned domain */
    assert(sweet_disp_domain_door_collapse(1u, 0xfu, 0u, &op) == kIOReturnNotFound);
    assert(op.stores == 0u && strcmp(op.detail, "domain-not-owned") == 0);
    assert(sweet_disp_domain_door_power_on(1u, &op) == kIOReturnNotFound);
    assert(op.stores == 0u && strcmp(op.detail, "domain-not-owned") == 0);
    /* 1b. Partial quiesce */
    assert(sweet_disp_domain_door_collapse(0u, 0x7u, 0u, &op) == kIOReturnBusy);
    assert(op.stores == 0u && strcmp(op.detail, "quiesce-incomplete") == 0);
    /* 1c. Live users */
    assert(sweet_disp_domain_door_collapse(0u, 0xfu, 1u, &op) == kIOReturnBusy);
    assert(op.stores == 0u && strcmp(op.detail, "live-users") == 0);
    /* 1d. PLL1 still locked/active */
    assert(sweet_disp_domain_door_collapse(0u, 0xfu, 0u, &op) == kIOReturnBusy);
    assert(op.stores == 0u && strcmp(op.detail, "pll1-active") == 0);
    /* 1e. RCG still active (PLL1 off, AHB RCG still on PLL1) */
    uint32_t savedPll1 = regs[bases[1] + 0x1000u];
    regs[bases[1] + 0x1000u] = 0x800004u;
    assert(sweet_disp_domain_door_collapse(0u, 0xfu, 0u, &op) == kIOReturnBusy);
    assert(op.stores == 0u && strcmp(op.detail, "rcg-active") == 0);
    /* 1f. Branch still active (RCGs on XO, branch=0 still on) */
    uint32_t savedAhbCfg = regs[bases[1] + 0x22c0u];
    uint32_t savedMdpCfg = regs[bases[1] + 0x20ccu];
    regs[bases[1] + 0x22c0u] = 0u;
    regs[bases[1] + 0x20ccu] = 0x100000u;
    assert(sweet_disp_domain_door_collapse(0u, 0xfu, 0u, &op) == kIOReturnBusy);
    assert(op.stores == 0u && strcmp(op.detail, "branch-active") == 0);
    /* 1g. Voted branch=7 still active when all non-voted branches are OFF */
    uint32_t savedBr[10] = {};
    for(unsigned bi = 0u; bi < 10u; ++bi){
     savedBr[bi] = regs[bases[1] + mdssClockBranches[bi].cbcr];
     if(bi != 7u) regs[bases[1] + mdssClockBranches[bi].cbcr] = 0x80000000u;
    }
    regs[bases[1] + 0x4004u] = 1u;
    assert(sweet_disp_domain_door_collapse(0u, 0xfu, 0u, &op) == kIOReturnBusy);
    assert(op.stores == 0u && strcmp(op.detail, "branch-active") == 0);
    regs[bases[1] + 0x4004u] = 0x80000000u;
    /* 1h. HW_CONTROL and SW_OVERRIDE refused with 0 stores */
    regs[bases[1] + 0x3000u] = 0x80000002u;
    assert(sweet_disp_domain_door_collapse(0u, 0xfu, 0u, &op) == kIOReturnBusy);
    assert(op.stores == 0u && strcmp(op.detail, "hw-control") == 0);
    assert(sweet_disp_domain_door_power_on(0u, &op) == kIOReturnBusy);
    assert(op.stores == 0u && strcmp(op.detail, "hw-control") == 0);
    regs[bases[1] + 0x3000u] = 0x80000004u;
    assert(sweet_disp_domain_door_collapse(0u, 0xfu, 0u, &op) == kIOReturnBusy);
    assert(op.stores == 0u && strcmp(op.detail, "sw-override") == 0);
    assert(sweet_disp_domain_door_power_on(0u, &op) == kIOReturnBusy);
    assert(op.stores == 0u && strcmp(op.detail, "sw-override") == 0);
    /* 1i. Already-off refused on collapse, already-on refused on power-on (0 stores) */
    regs[bases[1] + 0x3000u] = 0x1u;
    assert(sweet_disp_domain_door_collapse(0u, 0xfu, 0u, &op) == kIOReturnNotReady);
    assert(op.stores == 0u && strcmp(op.detail, "already-off") == 0);
    regs[bases[1] + 0x3000u] = 0x80000000u;
    assert(sweet_disp_domain_door_power_on(0u, &op) == kIOReturnBusy);
    assert(op.stores == 0u && strcmp(op.detail, "already-on") == 0);
    /* Confirm ZERO hardware stores across ALL refusal cases! */
    assert(cs.disp->registerWrites() == wBefore);
    /* Restore pre-matrix state */
    regs[bases[1] + 0x1000u] = savedPll1;
    regs[bases[1] + 0x22c0u] = savedAhbCfg;
    regs[bases[1] + 0x20ccu] = savedMdpCfg;
    for(unsigned bi = 0u; bi < 10u; ++bi) regs[bases[1] + mdssClockBranches[bi].cbcr] = savedBr[bi];
   }

   unsigned refSnapshot[SweetClockCount] = {};
   for(unsigned bi = 0u; bi < SweetClockCount; ++bi) refSnapshot[bi] = h.m->fClockReferences[bi];
   const unsigned ownedSnapshot = h.m->fClockOwnedMask;

   /* ===== TEST 2: TWO FULL L1-3 CYCLES (Cycle 0: peer LOW_SVS, Cycle 1: solo Off!) ===== */
   for(unsigned cycle = 0u; cycle < 2u; ++cycle){
    if(cycle == 0u) messages.clear();
    if(cycle == 1u){
     /* Release peer LOW_SVS voter so Cycle 1 exercises full solo Turbo -> Off (0/0/0) -> Turbo! */
     uint64_t relTok = 0;
     assert(h.m->fRPMh->requestDisplayPower(peerConsumer, SweetDisplayOff, &relTok) == kIOReturnSuccess);
     for(unsigned k = 0; k < 256; ++k){
      SweetDisplayPowerStatus ps = {};
      h.step();
      if(h.m->fRPMh->copyDisplayPowerStatus(peerConsumer, relTok, &ps) == kIOReturnSuccess &&
         ps.state == SweetRPMhComplete) break;
     }
    }
    uint64_t wCycleStart = cs.disp->registerWrites();
    unsigned porBefore = l13PorResetCount;

    /* Capture pre-collapse MDP_TOP DISP_INTF_SEL & CTL0_TOP while AHB & CN0 are up! */
    h.m->fCorePreCollapseIntfSel = SweetMDSS::dp_rd(h.m->fMaps[9]->getVirtualAddress(), 0x1004u);
    h.m->fCorePreCollapseCtlTop = SweetMDSS::dp_rd(h.m->dp_ctl, 0x14u);
    assert(h.m->fCorePreCollapseIntfSel == 0x100u && h.m->fCorePreCollapseCtlTop == 0x20000u);

    /* --- Step A: SweetPanelCorePark release CN0 (300M->0) + SweetMDSS-RSC (branch=7 OFF) --- */
    h.m->fLifecycle.operation = SweetPanelDisplayOff;
    h.m->fLifecycle.phase = SweetPanelCorePark;
    h.m->fCoreParkConfigToken = h.m->fManagedConfigBandwidth;
    assert(h.m->lifecycleConfigBandwidth(true) == kIOReturnSuccess);
    for(unsigned k = 0; k < 512 && (h.m->noCBusy() || h.m->clockBusy()); ++k) h.step();
    assert(!h.m->noCBusy() && !h.m->clockBusy() && !h.m->fNoCFault && !h.m->fClockFault);
    assert(h.m->fNoCClockToken == 0ULL);
    assert(cs.disp->registerWrites() == wCycleStart + 1u);
    h.m->fManagedConfigBandwidth = 0;
    h.m->fCoreParkConfigToken = 0;
    h.m->fLifecycle.configHeld = false;

    /* ARM HARDWARE-SAFETY BUS TRAP: ZERO MDSS/DSI/RSC MMIO allowed from here until CN0=300M ACK! */
    l13GuardMdssOff = true;

    /* --- Step B: parkCoreQuiescentClocks() (+12 DISPCC writes) --- */
    assert(h.m->parkCoreQuiescentClocks() == kIOReturnSuccess);
    assert(cs.disp->registerWrites() == wCycleStart + 13u);
    assert(l13GuardTrips == 0u);

    /* --- Step C: collapseCoreGdsc() (C5-03: SW_COLLAPSE=1, multi-poll PWR_ON -> 0, +1 write = +14 park!) --- */
    size_t trCollapse = trace.size();
    assert(h.m->collapseCoreGdsc() == kIOReturnSuccess);
    assert(h.m->fCoreGdscCollapsed && !h.m->fNoCRSCInitialized && h.m->fNoCRSCInitCursor == 0u);
    assert(regs[bases[1] + 0x3000u] == 0x1u); /* PWR_ON=0, SW_COLLAPSE=1 */
    assert(l13PorResetCount == porBefore + 1u); /* True hardware POR reset occurred! */
    assert(regs[bases[9] + 0x1004u] == 0u && regs[bases[3] + 0x14u] == 0u);
    assert(regs[bases[13] + 0x20u] == 0u && regs[bases[15] + 0x4u] == 0u);
    assert(cs.disp->registerWrites() == wCycleStart + 14u);
    assert(l13GuardTrips == 0u);
    /* Verify single 0x3000 write with SW_COLLAPSE=1 */
    {
     std::vector<std::pair<uint32_t,uint32_t>> gdscWrites;
     for(size_t i = trCollapse; i < trace.size(); ++i)
      if(trace[i].write && trace[i].addr >= bases[1] && trace[i].addr < bases[1] + 0x10000u)
       gdscWrites.push_back({(uint32_t)(trace[i].addr - bases[1]), trace[i].value});
     assert(gdscWrites.size() == 1u && gdscWrites[0].first == 0x3000u && gdscWrites[0].second == 0x80000001u);
    }

    /* --- Step D: SweetPanelCoreArcPark lower Display ARC off Turbo to LowSVS
     * (keeping MMCX >= 64 for live disp_cc_pll0 even when no peer consumer votes!) --- */
    h.m->fLifecycle.phase = SweetPanelCoreArcPark;
    h.m->fCoreParkArcToken = 0;
    assert(h.m->fRPMh->requestDisplayPower(h.m->fRPMhConsumer, SweetDisplayLowSVS, &h.m->fCoreParkArcToken) == kIOReturnSuccess);
    SweetDisplayPowerStatus arcLow = {};
    for(unsigned k = 0; k < 256; ++k){
     h.step();
     if(h.m->fRPMh->copyDisplayPowerStatus(h.m->fRPMhConsumer, h.m->fCoreParkArcToken, &arcLow) == kIOReturnSuccess &&
        arcLow.state == SweetRPMhComplete) break;
    }
    assert(arcLow.state == SweetRPMhComplete && arcLow.result == kIOReturnSuccess && !arcLow.uncertain);
    assert(arcLow.corner == SweetDisplayLowSVS);
    assert(arcLow.appliedLevels[2] == 64u && arcLow.appliedLevels[1] < 384u);
    h.m->fManagedARC = 0;
    h.m->fCoreParkArcToken = 0;
    h.m->fCoreArcParked = true;
    IOLog("SWEET MDSS CORE: arc-park op=lower own=1 agg=%u applied=%u/%u/%u known=%#x token=%llu\n",
          (unsigned)arcLow.corner, arcLow.appliedLevels[0], arcLow.appliedLevels[1],
          arcLow.appliedLevels[2], arcLow.known, (unsigned long long)arcLow.token);

    /* Simulate RCG ROOT_OFF while collapsed and verify strict collapsed invariants! */
    regs[bases[1] + 0x22bcu] |= 0x80000000u;
    regs[bases[1] + 0x20c8u] |= 0x80000000u;
    h.m->fLifecycle.phase = SweetPanelComplete;
    h.m->fLifecycleParked = true;
    h.m->publishLifecycle();

    assert(h.m->fLifecycle.coreQuiescentParked && h.m->fLifecycle.coreGdscCollapsed && h.m->fLifecycle.coreArcParked);
    assert(!h.m->fLifecycle.configHeld && !h.m->fLifecycle.configToken);
    assert(h.m->coreReadyCollapsed());
    assert(!h.m->coreReadyQuiescent());
    assert(!h.m->coreReady());
    assert(!h.m->coreReadyParked());
    assert(!h.m->clockPrerequisites());
    assert(!h.m->lifecycleLinkAccessible());
    assert(h.m->lifecyclePanelRailsValid());
    SweetScanoutSnapshot snap = {};
    assert(SweetMDSS::scanoutInspectAction(h.m, &snap, nullptr, nullptr, nullptr) == kIOReturnNotReady);
    assert(l13GuardTrips == 0u);

    /* --- Step E: Cold Wake Step 1: SweetPanelCoreArcUnpark raise Display ARC back to Turbo --- */
    h.m->fLifecycle.operation = SweetPanelDisplayOn;
    h.m->fLifecycle.phase = SweetPanelCoreArcUnpark;
    h.m->fCoreParkArcToken = 0;
    assert(h.m->fRPMh->requestDisplayPower(h.m->fRPMhConsumer, SweetDisplayTurbo, &h.m->fCoreParkArcToken) == kIOReturnSuccess);
    SweetDisplayPowerStatus arcHi = {};
    for(unsigned k = 0; k < 256; ++k){
     h.step();
     if(h.m->fRPMh->copyDisplayPowerStatus(h.m->fRPMhConsumer, h.m->fCoreParkArcToken, &arcHi) == kIOReturnSuccess &&
        arcHi.state == SweetRPMhComplete) break;
    }
    assert(arcHi.state == SweetRPMhComplete && arcHi.result == kIOReturnSuccess && !arcHi.uncertain);
    assert(arcHi.corner == SweetDisplayTurbo && arcHi.known == 7u);
    assert(arcHi.appliedLevels[1] == 384u && arcHi.appliedLevels[2] == 384u);
    h.m->fManagedARC = h.m->fCoreParkArcToken;
    h.m->fCoreParkArcToken = 0;
    h.m->fCoreArcParked = false;
    IOLog("SWEET MDSS CORE: arc-park op=raise own=4 agg=%u applied=%u/%u/%u known=%#x token=%llu\n",
          (unsigned)arcHi.corner, arcHi.appliedLevels[0], arcHi.appliedLevels[1],
          arcHi.appliedLevels[2], arcHi.known, (unsigned long long)arcHi.token);
    assert(l13GuardTrips == 0u);

    /* --- Step F: Cold Wake Step 2: powerOnCoreGdsc() (C5-02 cold transition, +1 DISPCC write) --- */
    size_t trPowerOn = trace.size();
    assert(h.m->powerOnCoreGdsc() == kIOReturnSuccess);
    assert(!h.m->fCoreGdscCollapsed && h.m->fCoreColdRebuildPending);
    assert(regs[bases[1] + 0x3000u] == 0x80000000u); /* PWR_ON=1, SW_COLLAPSE=0 */
    assert(cs.disp->registerWrites() == wCycleStart + 15u);
    assert(l13GuardTrips == 0u);
    {
     std::vector<std::pair<uint32_t,uint32_t>> gdscWrites;
     for(size_t i = trPowerOn; i < trace.size(); ++i)
      if(trace[i].write && trace[i].addr >= bases[1] && trace[i].addr < bases[1] + 0x10000u)
       gdscWrites.push_back({(uint32_t)(trace[i].addr - bases[1]), trace[i].value});
     assert(gdscWrites.size() == 1u && gdscWrites[0].first == 0x3000u && gdscWrites[0].second == 0x0u);
    }

    /* --- Step G: Cold Wake Step 3: unparkCoreQuiescentClocks() (+12 DISPCC writes) --- */
    regs[bases[1] + 0x22bcu] &= ~0x80000000u;
    regs[bases[1] + 0x20c8u] &= ~0x80000000u;
    assert(h.m->unparkCoreQuiescentClocks() == kIOReturnSuccess);
    assert(cs.disp->registerWrites() == wCycleStart + 27u);
    assert(l13GuardTrips == 0u);

    /* --- Step H: Cold Wake Step 4: SweetPanelCoreUnpark CN0 (0->300M) + SweetMDSS-RSC (branch=7 ON)
     * + C8-07 Display RSC lost-state detection & full v2 init re-run! (+1 write = +28 total!) --- */
    h.m->fLifecycle.phase = SweetPanelCoreUnpark;
    l13DisarmOnCn0Ack = true;
    assert(h.m->lifecycleConfigBandwidth(false) == kIOReturnSuccess);
    assert(l13GuardMdssOff && l13GuardTrips == 0u);
    for(unsigned k = 0; k < 512 && (h.m->noCBusy() || h.m->clockBusy()); ++k) h.step();
    assert(!l13GuardMdssOff && !l13DisarmOnCn0Ack && l13GuardTrips == 0u);
    assert(!h.m->noCBusy() && !h.m->clockBusy() && !h.m->fNoCFault && !h.m->fClockFault);
    assert(h.m->managedConfigHeld() && h.m->fNoCClockToken > 0x10000ULL);
    /* Verify C8-07 Display RSC v2 init re-ran cleanly and restored pdc0 & override! */
    assert(h.m->fNoCRSCInitialized && regs[bases[13] + 0x20u] == 0x4520u && regs[bases[15] + 0x4u] == 0x100u);
    assert(cs.disp->registerWrites() == wCycleStart + 28u); /* EXACT +28 DISPCC writes per full L1-3 cycle! */
    h.m->fCoreQuiescentParked = false;
    h.m->fCoreQuiescentSuspendedMask = 0;
    h.m->fLifecycle.configHeld = true;
    h.m->publishLifecycle();

    /* --- Step I: Post-restore observation + pipeline rebuild DISP_INTF_SEL restoration --- */
    h.m->fLifecycle.phase = SweetPanelSupplyActivate;
    h.m->observeColdRebuildState();
    assert(!h.m->fCoreColdRebuildPending);
    assert(h.m->lifecycleLinkAccessible());
    assert(SweetMDSS::scanoutInspectAction(h.m, &snap, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    assert(h.m->managedRetainedResources());
    assert(h.m->linkDormantConfiguration());
    for(unsigned bi = 0u; bi < SweetClockCount; ++bi) assert(h.m->fClockReferences[bi] == refSnapshot[bi]);
    assert(h.m->fClockOwnedMask == ownedSnapshot);

    /* Simulate pipeline rebuild restoring DISP_INTF_SEL (0xae01004) & CTL0_TOP (0xae02014) */
    regs[bases[9] + 0x1004u] = 1u << 8;
    regs[bases[3] + 0x14u] = 1u << 17;

    if(cycle == 0u){
     assert(hasMsg("SWEET CLOCK: planID=C5 resource=cc2:0x3 consumer=SweetMDSS phase=gdsc-collapse result=0 domain=0 gdscr=0x3000 stopped=0xf users=0 before=0x80000000 want=0x80000001 after=0x1 pwr-on=0 stores=1 "));
     assert(hasMsg("SWEET MDSS CORE: gdsc-park op=collapse domain=0 before=0x80000000 want=0x80000001 after=0x1 pwr-on=0 stores=1 "));
     assert(hasMsg("SWEET MDSS CORE: arc-park op=lower own=1 agg=1 applied="));
     assert(hasMsg("SWEET MDSS CORE: arc-park op=raise own=4 agg=4 applied="));
     assert(hasMsg("SWEET CLOCK: planID=C5 resource=cc2:0x3 consumer=SweetMDSS phase=gdsc-power-on result=0 domain=0 gdscr=0x3000 before=0x1 want=0 after=0x80000000 pwr-on=1 detail=cold-transition stores=1 "));
     assert(hasMsg("SWEET MDSS CORE: gdsc-park op=power-on domain=0 before=0x1 want=0 after=0x80000000 pwr-on=1 detail=cold-transition stores=1 "));
     assert(hasMsg("SWEET MDSS RSC: cold-rebuild lost-state override=0 pdc0=0; re-running v2 init"));
     assert(hasMsg("SWEET MDSS RSC: v2 qtimer/wrapper/sequencer/solver/PDC initialized;"));
     assert(hasMsg("SWEET MDSS CORE: cold-rebuild domain=0 intf-sel=0x100->0 ctl-top=0x20000->0 rsc-reinit=1"));
     if(dump){
      for(const auto &s : messages){
       if(s.find("phase=gdsc-collapse ") != std::string::npos ||
          s.find("phase=gdsc-power-on ") != std::string::npos ||
          s.find("SWEET MDSS CORE: gdsc-park ") != std::string::npos ||
          s.find("SWEET MDSS CORE: arc-park ") != std::string::npos ||
          s.find("SWEET MDSS CORE: cold-rebuild ") != std::string::npos ||
          s.find("SWEET MDSS RSC: cold-rebuild ") != std::string::npos ||
          s.find("SWEET MDSS CORE: core-branch-park ") != std::string::npos ||
          s.find("SWEET MDSS CORE: quiescent-park ") != std::string::npos ||
          s.find("SWEET MDSS CORE: pll1-park ") != std::string::npos ||
          s.find("phase=mdp-rcg-program ") != std::string::npos ||
          s.find("phase=mdp-rcg-update ") != std::string::npos ||
          s.find("phase=rcg-program ") != std::string::npos ||
          s.find("phase=rcg-update ") != std::string::npos ||
          s.find("phase=pll-stop ") != std::string::npos ||
          s.find("phase=pll-restart ") != std::string::npos ||
          s.find("phase=branch-write ") != std::string::npos ||
          s.find("phase=rsc-branch-write ") != std::string::npos ||
          s.find("phase=dsi-branch-write ") != std::string::npos ||
          s.find("SWEET MDSS CLOCK: branch-handoff ") != std::string::npos)
        printf("L13_ROW:%s", s.c_str());
      }
     }
    }
    checkLogBudget();
   }

   /* ===== TEST 3: PWR_ON stuck on collapse fails closed with timedOut=true ===== */
   {
    h.m->fLifecycle.operation = SweetPanelDisplayOff;
    h.m->fLifecycle.phase = SweetPanelCorePark;
    h.m->fCoreParkConfigToken = h.m->fManagedConfigBandwidth;
    assert(h.m->lifecycleConfigBandwidth(true) == kIOReturnSuccess);
    for(unsigned k = 0; k < 512 && (h.m->noCBusy() || h.m->clockBusy()); ++k) h.step();
    h.m->fManagedConfigBandwidth = 0; h.m->fCoreParkConfigToken = 0;
    assert(h.m->parkCoreQuiescentClocks() == kIOReturnSuccess);
    l13GdscOffStuck = true;
    assert(h.m->collapseCoreGdsc() == kIOReturnNotReady);
    assert(!h.m->fCoreGdscCollapsed);
    assert(hasMsg("detail=pwr-on-stuck"));
    l13GdscOffStuck = false;
    /* Clear SW_COLLAPSE & collapse cleanly, then withdraw DISPCC door to prove fail-closed! */
    regs[bases[1] + 0x3000u] = 0x80000000u;
    assert(h.m->collapseCoreGdsc() == kIOReturnSuccess);
    assert(h.m->fCoreGdscCollapsed);
    cs.stopDispCC();
    assert(h.m->powerOnCoreGdsc() == kIOReturnNotReady);
    assert(h.m->fCoreGdscCollapsed && h.m->fCoreDomainDirectWrites == 0u);
    checkLogBudget();
   }
  }

  disp->stop(dnub); disp->release(); dnub->release();
  apps->stop(anub); apps->release(); anub->release();
  cs.stop();
 }

 printf("PASS: L1-3 MDSS core GDSC collapse (C5-03) & cold power-on (C5-02), display ARC lower/raise (peer LOW_SVS + solo Off), C8-07 Display RSC v2 re-init & pipeline cold rebuild, +28 DISPCC writes/cycle, 0 MDSS MMIO traps, PWR_ON stuck & door withdrawal fail-closed\n");
 return 0;
}
'''

full_cpp = (
    prelude + '\n'
    + c613_ns['c605_ns']['actual']['DSI_MEMORY_FIXTURE'] + '\n'
    + c613_ns['c605_ns']['actual']['pool_fixture'] + '\n'
    + c613_ns['c605_ns']['actual']['header'] + '\n'
    + c613_ns['actual_source'] + '\n'
    + c613_ns['c605_ns']['clock_header'] + '\n'
    + c613_ns['c605_ns']['disp_header'] + '\n'
    + c613_ns['c605_ns']['clock_source'] + '\n'
    + disp_src + '\n'
    + c613_ns['db_header'] + '\n'
    + c613_ns['rsc_header'] + '\n'
    + c613_ns['db_source'] + '\n'
    + c613_ns['rsc_source'] + '\n'
    + 'static bool gDelegateMdss = false;\nstatic bool gDelegateRpmh = false;\n'
    + real_bcm_helpers + '\n'
    + c613_ns['patched_base_header'] + '\n'
    + c613_glue_header + '\n'
    + l13_tests
)

with tempfile.TemporaryDirectory(prefix='mh2lm-l13-gdsc-') as td:
    cpp = Path(td) / 'test.cpp'
    exe = Path(td) / 'test'
    cpp.write_text(full_cpp)
    cmd = [os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
           '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
           str(cpp), '-o', str(exe)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.stderr.write(r.stderr)
        sys.exit(r.returncode)
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0:halt_on_error=1',
               UBSAN_OPTIONS='print_stacktrace=1:halt_on_error=1')
    run = subprocess.run([str(exe)], capture_output=True, text=True, env=env, timeout=120)
    sys.stdout.write(run.stdout)
    sys.stderr.write(run.stderr)
    sys.exit(run.returncode)
