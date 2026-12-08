#!/usr/bin/env python3
"""L1-2 end-to-end host test: Display core quiescent park & wake restore.

Exercises the FULL real stack under ASan/UBSan:
  IOQcomClockProvider + IOQcomDispCC + Apps IOQcomRSCChannel + Display
  IOQcomRSCChannel + SweetRPMh (IOQcomRPMhBCM CN0) + IOQcomDispBCM + SweetMDSS
  + all 5 real single-writer doors (ZERO fixture doors).

Verifies:
  1. Static invariants: IOQcomDispCC writeRegister(==10, volatile==1,
     SweetMDSSCore.inc / SweetMDSSClock.inc zero dp_wr() calls.
  2. Full screen-off park (SweetPanelCorePark):
     - Release fManagedConfigBandwidth -> SweetMDSS-RSC (branch=7 OFF + 10us
       settle + provider lease release holders=0) -> CN0 300 MB/s -> 0
       (data=0x40000000, ACK bytes/s=0).
     - Hardware-safety trap armed: ZERO reads/writes to 0xae00000 (MDSS/DSI)
       or 0xaf20000 (display RSC) allowed while CN0==0 or branch=0 is OFF!
     - parkCoreQuiescentClocks(): MDP RCG 460->19.2 MHz, AHB RCG 75->19.2 MHz,
       PLL1 3-store stop (0xd0800005->0x800004), branches {9,8,2,1,0} OFF
       (exact leaf-to-root order, CBCR_OFF verified), direct-writes=0, +13
       DISPCC writes total on park.
     - With ROOT_OFF (0x80000000) asserted on AHB & MDP RCGs:
       coreReady()==false, coreReadyParked()==false, clockPrerequisites()==false,
       dp_clocks_on()==false, coreReadyQuiescent()==true, scanoutInspectAction()
       fails closed with ZERO 0xae00000 reads.
  3. Full screen-on wake (SweetPanelCoreUnpark):
     - Hardware-safety trap STILL armed through unparkCoreQuiescentClocks(),
       beginBandwidth(lifecycleConfig=true), and NAppsRaise (CN0 0->300 MB/s)!
     - unparkCoreQuiescentClocks(): branches {0,1,2,8,9} ON (exact root-to-leaf
       order), PLL1 3-store C5-07 restart (0x800004->0xd0800005, 600 MHz),
       AHB RCG 19.2->75 MHz, MDP RCG 19.2->460 MHz, coreReady()==true.
     - CN0 0->300 MB/s (data=0x60003a98, ACK) -> SweetMDSS-RSC re-acquire
       (branch=7 ON, holders=1) -> TCS_USE_OK -> managedConfigHeld()==true,
       managedRetainedResources()==true, linkDormantConfiguration()==true,
       +13 DISPCC writes total on unpark (+26 per full cycle).
  4. Second consecutive park->unpark cycle returns fClockReferences[] and
     fClockOwnedMask bit-for-bit identical to pre-park state.
  5. Unauthorized public NoC/clock calls while dormant refused; DISPCC door
     withdrawal fails closed with ZERO direct fallback writes; all log lines
     <= 254 bytes.

Usage: test-mh2lm-core-quiescent-park.py EXTRACTED_XNU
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
supply_inc = (arm / 'SweetMDSSPanelSupply.inc').read_text()
life_inc = (arm / 'SweetMDSSLifecycle.inc').read_text()
res_inc = (arm / 'SweetMDSSResources.inc').read_text()
be_h = (arm / 'SweetDisplayBackend.h').read_text()

assert disp_cpp.count('*(volatile uint32_t *)') == 1
assert disp_cpp.count('writeRegister(') == 10
assert core_code.count('dp_wr(') == 0
assert clk_code.count('dp_wr(') == 0
assert 'SweetPanelCorePark' in be_h and 'SweetPanelCoreUnpark' in be_h
for sym in ('coreReadyQuiescent(', 'switchMdpRcgSync(', 'setCoreBranchSync(',
            'parkCoreQuiescentClocks(', 'unparkCoreQuiescentClocks('):
    assert sym in core_code, f'missing {sym} in SweetMDSSCore.inc'
assert 'lifecycleConfigBandwidth(' in res_inc
assert 'SweetPanelCorePark' in supply_inc and 'lifecycleConfigBandwidth(true)' in supply_inc
assert 'SweetPanelCoreUnpark' in life_inc and 'lifecycleConfigBandwidth(false)' in life_inc
assert 'lifecycleConfig' in noc_inc

# ---- Reuse C6-13/C6-14 full-stack E2E harness ----
here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parent))
sys.path.insert(0, str(here))
c613_script = here / 'test-mh2lm-disp-rsc-handoff.py'
c613_src = c613_script.read_text()
c613_prefix = c613_src.rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0]
c613_ns = {'__file__': str(c613_script), '__name__': 'l12_base'}
exec(compile(c613_prefix, str(c613_script), 'exec'), c613_ns)

c613_glue_header = c613_ns['c613_glue'].split('\nint main()', 1)[0]

# Use real SM8150 Command DB BCM addresses & units (identical to test-mh2lm-disp-bcm-group.py)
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

# Inject L1-2 hardware register behaviors & ZERO-MDSS-ACCESS-WHILE-PARKED trap
# into c613_ns['patched_prelude']!
prelude = c613_ns['patched_prelude']
l12_state_decl = r'''
static bool l12GuardMdssOff = false;
static bool l12CoreHooksActive = false;
static bool l12DisarmOnCn0Ack = false;
static unsigned l12GuardTrips = 0;
static uint32_t l12Pll1UnlockCountdown = 0;

static void l12CheckMdssTrap(uint64_t addr, bool isWrite){
 if(!l12GuardMdssOff) return;
 /* Allow DISPCC (0xaf00000..0xaf20000), GCC (0x100000..0x200000), Apps RSC/GIC/RPMh;
  * TRAP any MDSS/DSI/PHY/SMMU (0xae00000..0xaf00000) or Display RSC (0xaf20000..0xaf40000)! */
 if((addr >= 0x0ae00000ULL && addr < 0x0af00000ULL) ||
    (addr >= 0x0af20000ULL && addr < 0x0af40000ULL)){
  ++l12GuardTrips;
  fprintf(stderr, "FATAL L1-2 TRAP: %s to %#llx while CN0==0 or branch=0 OFF!\n",
          isWrite ? "WRITE" : "READ", (unsigned long long)addr);
  assert(false && "illegal MDSS/DSI/disp-RSC MMIO while core quiescent-parked!");
 }
}
'''
assert 'static void quiet(' in prelude
prelude = prelude.replace(
    'static void quiet(',
    l12_state_decl + '\nstatic void quiet(',
    1,
)
assert 'static uint32_t readReg(' in prelude
assert 'uint32_t v=regs[b+o];' in prelude
prelude = prelude.replace(
    'uint32_t v=regs[b+o];',
    'l12CheckMdssTrap(b+o, false);\n'
    ' if(b==bases[1]&&o==0x1000u&&l12Pll1UnlockCountdown>0){\n'
    '  --l12Pll1UnlockCountdown;\n'
    '  if(l12Pll1UnlockCountdown==0)regs[b+o]=0x800004u;\n'
    ' }\n'
    ' if(b==bases[1]&&(o==0x22bcu||o==0x20c8u)&&(regs[b+o]&1u))regs[b+o]&=~0xf1u;\n'
    ' uint32_t v=regs[b+o];',
    1,
)
assert 'messages.push_back(text);' in prelude
prelude = prelude.replace(
    'messages.push_back(text);',
    'if(l12DisarmOnCn0Ack&&std::string(text).find("CN0 ACTIVE ACK bytes/s=300000000;")!=std::string::npos){l12GuardMdssOff=false;l12DisarmOnCn0Ack=false;}messages.push_back(text);',
    1,
)
assert 'static void writeReg(uintptr_t b,uint32_t o,uint32_t v){' in prelude
prelude = prelude.replace(
    'static void writeReg(uintptr_t b,uint32_t o,uint32_t v){',
    'static void writeReg(uintptr_t b,uint32_t o,uint32_t v){\n'
    ' l12CheckMdssTrap(b+o, true);\n'
    ' if(l12CoreHooksActive && b==bases[1]){\n'
    '  if(o==0x1000u){trace.push_back({true,b+o,v});regs[b+o]=(v&~0x80000000u)|(regs[b+o]&0x80000000u);return;}\n'
    '  if(o==0x1038u&&v==0u){trace.push_back({true,b+o,v});regs[b+o]=v;l12Pll1UnlockCountdown=1u;return;}\n'
    '  if(o==0x1038u&&v==1u){trace.push_back({true,b+o,v});regs[b+o]=v;regs[bases[1]+0x1000u]=0xd0800005u;return;}\n'
    '  if(o==0x22c0u||o==0x20ccu){trace.push_back({true,b+o,v});regs[b+o]=v;regs[bases[1]+(o==0x22c0u?0x22bcu:0x20c8u)]|=0x10u;return;}\n'
    '  if(o==0x2080u||o==0x200cu||o==0x2024u||o==0x400cu||o==0x4008u){trace.push_back({true,b+o,v});regs[b+o]=(v&1u)?(v&~0x80000000u):(v|0x80000000u);return;}\n'
    ' }',
    1,
)

l12_tests = r'''
int main(){
 const bool dump = getenv("MH2LM_L12_DUMP") != nullptr;

 /* ===== TEST 1: Full-stack E2E boot -> 2x complete L1-2 park & wake cycles ===== */
 {
  resetRegs(); messages.clear(); trace.clear(); offPLLs = 2;
  l12GuardMdssOff = false; l12GuardTrips = 0; l12Pll1UnlockCountdown = 0;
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
   initNaturalRegs();
   seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
   h.begin();
   h.finish();
   assert(h.m->fScanoutState == SweetScanoutActive && h.m->coreReady());
   assert(h.m->fCorePll1StopCapable && !h.m->fCorePll1Parked && !h.m->fCoreQuiescentParked);
   assert(h.m->fNoCClockToken > 0x10000ULL && h.m->fManagedBandwidth == 1ULL);

   /* Retain config-only 300 MB/s lease (token=2), release data lease (token=1)
    * just as operation=2 ManagedParkConfig + ManagedParkNoC does. */
   SweetDisplayBandwidth cfg300 = {};
   cfg300.registerPeak = 300000000ULL;
   assert(h.m->retainBandwidth(cfg300, &h.m->fManagedConfigBandwidth) == kIOReturnSuccess);
   for(unsigned k = 0; k < 256 && h.m->noCBusy(); ++k) h.step();
   assert(!h.m->noCBusy() && !h.m->fNoCFault && h.m->managedConfigHeld());

   /* Quiesce scanout / link / panel supply to exact post-SweetPanelSupplyPark state. */
   h.m->fIrqState = SweetMDSS::IrqIdle;
   regs[h.m->dp_intf1 + 0x288u] &= ~(1u << 20);
   regs[h.m->dp_intf1 + 0x2b4u] = 0u;
   regs[h.m->dp_dsi + 0x8u] &= ~6u;
   regs[h.m->dp_dsi + 0x110u] &= ~(1u << 24);
   assert(h.m->releaseBandwidth(h.m->fManagedBandwidth) == kIOReturnSuccess);
   for(unsigned k = 0; k < 512 && h.m->noCBusy(); ++k) h.step();
   assert(!h.m->noCBusy() && !h.m->fNoCFault);
   h.m->fManagedBandwidth = 0;
   assert(h.m->fDispBCM.applied(0) == 0u && h.m->fDispBCM.applied(1) == 0u);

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
   /* Release non-boot, non-RSC clock leases so fClockReferences matches real operation=2 end. */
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
   regs[bases[1] + 0x1000u] = 0xd0800005u; /* real SM8150 PLL1 running word */
   regs[bases[1] + 0x100cu] = 0x7u;        /* real SM8150 USER_CTL observed in 0198 */
   l12CoreHooksActive = true;

   unsigned refSnapshot[SweetClockCount] = {};
   for(unsigned bi = 0u; bi < SweetClockCount; ++bi) refSnapshot[bi] = h.m->fClockReferences[bi];
   const unsigned ownedSnapshot = h.m->fClockOwnedMask;
   assert(refSnapshot[0] == 2u && refSnapshot[7] == 1u && refSnapshot[8] == 1u && refSnapshot[9] == 1u);
   assert((ownedSnapshot & (1u << 7)) != 0u);

   /* Run TWO full consecutive park -> quiescent-sleep -> unpark cycles! */
   for(unsigned cycle = 0u; cycle < 2u; ++cycle){
    if(cycle == 0u) messages.clear();
    uint64_t wCycleStart = cs.disp->registerWrites();

    /* --- Step A: SweetPanelCorePark async release of CN0 (300M->0) + SweetMDSS-RSC (branch=7 OFF) --- */
    h.m->fLifecycle.operation = SweetPanelDisplayOff;
    h.m->fLifecycle.phase = SweetPanelCorePark;
    h.m->fCoreParkConfigToken = h.m->fManagedConfigBandwidth;
    assert(h.m->lifecycleConfigBandwidth(true) == kIOReturnSuccess);
    for(unsigned k = 0; k < 512 && (h.m->noCBusy() || h.m->clockBusy()); ++k) h.step();
    assert(!h.m->noCBusy() && !h.m->clockBusy() && !h.m->fNoCFault && !h.m->fClockFault);
    SweetNoCStatus nst = {};
    assert(h.m->bandwidthStatus(h.m->fCoreParkConfigToken, &nst) == kIOReturnSuccess);
    assert(nst.state == SweetNoCReleased && nst.result == kIOReturnSuccess && !nst.uncertain);
    assert(h.m->fNoCClockToken == 0ULL);
    assert((regs[bases[1] + 0x4004u] & 1u) == 0u); /* branch=7 SW vote cleared! */
    assert((h.m->fClockOwnedMask & (1u << 7)) == 0u);
    assert(cs.disp->registerWrites() == wCycleStart + 1u); /* +1 branch=7 OFF */
    h.m->fManagedConfigBandwidth = 0;
    h.m->fCoreParkConfigToken = 0;
    h.m->fLifecycle.configHeld = false;

    /* ARM HARDWARE-SAFETY TRAP: CN0 is now 0! ZERO 0xae00000 / 0xaf20000 reads allowed! */
    l12GuardMdssOff = true;

    /* --- Step B: parkCoreQuiescentClocks() (MDP->XO, AHB->XO, PLL1 stop, branches {9,8,2,1,0} OFF) --- */
    size_t trPark = trace.size();
    assert(h.m->parkCoreQuiescentClocks() == kIOReturnSuccess);
    assert(h.m->fCoreQuiescentParked && h.m->fCorePll1Parked && h.m->fCoreQuiescentSuspendedMask == 0x387u);
    assert(cs.disp->registerWrites() == wCycleStart + 13u); /* 1(b7) + 2(MDP) + 2(AHB) + 3(PLL1) + 5(b9,8,2,1,0) */
    assert(l12GuardTrips == 0u);

    /* Verify exact DISPCC write order during parkCoreQuiescentClocks():
     * 0x20cc -> 0x20c8 -> 0x22c0 -> 0x22bc -> 0x1000 -> 0x100c -> 0x1038 ->
     * 0x4008 -> 0x400c -> 0x2024 -> 0x200c -> 0x2080 */
    std::vector<uint32_t> parkOffs;
    for(size_t i = trPark; i < trace.size(); ++i)
     if(trace[i].write && trace[i].addr >= bases[1] && trace[i].addr < bases[1] + 0x10000u)
      parkOffs.push_back((uint32_t)(trace[i].addr - bases[1]));
    const std::vector<uint32_t> wantPark = {
     0x20ccu, 0x20c8u, 0x22c0u, 0x22bcu,
     0x1000u, 0x100cu, 0x1038u,
     0x4008u, 0x400cu, 0x2024u, 0x200cu, 0x2080u
    };
    assert(parkOffs == wantPark);

    /* Simulate real SM8150 hardware asserting ROOT_OFF (bit 31) on both RCGs once all children are OFF! */
    regs[bases[1] + 0x22bcu] |= 0x80000000u;
    regs[bases[1] + 0x20c8u] |= 0x80000000u;
    h.m->fLifecycle.phase = SweetPanelComplete;
    h.m->fLifecycleParked = true;
    h.m->publishLifecycle();

    /* Verify strict parked-state invariants (still with hardware trap armed!). */
    assert(h.m->fLifecycle.coreQuiescentParked && !h.m->fLifecycle.configHeld && !h.m->fLifecycle.configToken);
    assert(!h.m->coreReady());
    assert(!h.m->coreReadyParked());
    assert(!h.m->clockPrerequisites());
    assert(!h.m->dp_clocks_on());
    assert(h.m->coreReadyQuiescent());
    assert(h.m->displayClientsValid());
    assert(h.m->lifecyclePanelRailsValid());
    /* scanoutInspectAction MUST fail closed without touching 0xae00000! */
    SweetScanoutSnapshot snap = {};
    assert(SweetMDSS::scanoutInspectAction(h.m, &snap, nullptr, nullptr, nullptr) == kIOReturnNotReady);
    /* Public NoC & clock calls while dormant/quiescent MUST be refused! */
    uint64_t rogueTok = 0;
    assert(h.m->retainBandwidth(cfg300, &rogueTok) == kIOReturnNotReady);
    assert(h.m->retainLocalClocks(SweetClockRSC, &rogueTok) == kIOReturnNotReady);
    assert(l12GuardTrips == 0u);

    /* --- Step C: Wake step 1: unparkCoreQuiescentClocks() (trap STILL armed!) --- */
    regs[bases[1] + 0x22bcu] &= ~0x80000000u; /* HW clears ROOT_OFF as branch=0 turns on */
    regs[bases[1] + 0x20c8u] &= ~0x80000000u;
    size_t trUnpark = trace.size();
    assert(h.m->unparkCoreQuiescentClocks() == kIOReturnSuccess);
    assert(!h.m->fCorePll1Parked && h.m->fCoreQuiescentParked && h.m->fCoreQuiescentSuspendedMask == 0x80u);
    assert(h.m->coreReady());
    /* Even with core clocks running, public retainLocalClocks() MUST stay refused while link is dormant outside SweetPanelCoreUnpark! */
    assert(h.m->retainLocalClocks(SweetClockRSC, &rogueTok) == kIOReturnNotReady);
    assert(cs.disp->registerWrites() == wCycleStart + 25u); /* +12 DISPCC writes */
    assert(l12GuardTrips == 0u);

    std::vector<uint32_t> unparkOffs;
    for(size_t i = trUnpark; i < trace.size(); ++i)
     if(trace[i].write && trace[i].addr >= bases[1] && trace[i].addr < bases[1] + 0x10000u)
      unparkOffs.push_back((uint32_t)(trace[i].addr - bases[1]));
    const std::vector<uint32_t> wantUnpark = {
     0x2080u, 0x200cu, 0x2024u, 0x400cu, 0x4008u,
     0x1038u, 0x100cu, 0x1000u,
     0x22c0u, 0x22bcu, 0x20ccu, 0x20c8u
    };
    assert(unparkOffs == wantUnpark);

    /* --- Step D: Wake step 2: SweetPanelCoreUnpark async CN0 (0->300M) + SweetMDSS-RSC (branch=7 ON) --- */
    h.m->fLifecycle.operation = SweetPanelDisplayOn;
    h.m->fLifecycle.phase = SweetPanelCoreUnpark;
    /* Keep trap armed through lifecycleConfigBandwidth(false) admission & NAppsRaise!
     * Trap auto-disarms ONLY on the exact real CN0 ACTIVE ACK bytes/s=300000000 row! */
    l12DisarmOnCn0Ack = true;
    assert(h.m->lifecycleConfigBandwidth(false) == kIOReturnSuccess);
    assert(l12GuardMdssOff && l12GuardTrips == 0u);
    for(unsigned k = 0; k < 512 && (h.m->noCBusy() || h.m->clockBusy()); ++k) h.step();
    assert(!l12GuardMdssOff && !l12DisarmOnCn0Ack && l12GuardTrips == 0u);
    assert(!h.m->noCBusy() && !h.m->clockBusy() && !h.m->fNoCFault && !h.m->fClockFault);
    assert(h.m->managedConfigHeld() && h.m->fNoCClockToken > 0x10000ULL);
    assert((regs[bases[1] + 0x4004u] & 1u) == 1u); /* branch=7 re-enabled! */
    assert(cs.disp->registerWrites() == wCycleStart + 26u); /* +1 branch=7 ON = +26 total! */
    h.m->fCoreQuiescentParked = false;
    h.m->fCoreQuiescentSuspendedMask = 0;
    h.m->fLifecycle.configHeld = true;
    h.m->publishLifecycle();
    assert(!h.m->fLifecycle.coreQuiescentParked && h.m->fLifecycle.configHeld && h.m->fLifecycle.configToken == h.m->fManagedConfigBandwidth && h.m->fLifecycle.configToken != 0ULL);

    /* Verify exact post-restore invariants & bit-for-bit ledger parity! */
    /* Before transitioning out of SweetPanelCoreUnpark, scanoutInspectAction stays closed;
     * once in SweetPanelSupplyActivate, lifecycleLinkAccessible() & scanoutInspectAction succeed! */
    assert(!h.m->lifecycleLinkAccessible());
    h.m->fLifecycle.phase = SweetPanelSupplyActivate;
    assert(h.m->lifecycleLinkAccessible());
    assert(SweetMDSS::scanoutInspectAction(h.m, &snap, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    assert(h.m->managedRetainedResources());
    assert(h.m->linkDormantConfiguration());
    /* With core clocks & CN0 restored but link still dormant, public retainLocalClocks() MUST stay refused! */
    assert(h.m->retainLocalClocks(SweetClockRSC, &rogueTok) == kIOReturnNotReady);
    for(unsigned bi = 0u; bi < SweetClockCount; ++bi) assert(h.m->fClockReferences[bi] == refSnapshot[bi]);
    assert(h.m->fClockOwnedMask == ownedSnapshot);

    if(cycle == 0u){
     /* Verify exact causal log rows for cycle 0 */
     assert(hasMsg("SWEET MDSS CLOCK: branch-handoff branch=7 owner=IOQcomDispCC enable=0 "));
     assert(hasMsg("SWEET CLOCK: planID=C6 resource=cc2:0x5 consumer=SweetMDSS-RSC phase=rsc-lease-release result=0 role=rsc-access "));
     assert(hasMsg("CN0 encode bytes/s=0 aggregate=0 y=0 per-unit=80000 address=0x500a8 data=0x40000000;"));
     assert(hasMsg("CN0 ACTIVE ACK bytes/s=0;"));
     assert(hasMsg("phase=mdp-rcg-program result=0 root=1 cfg-off=0x20cc before=0x100105 want=0x100000 sel=0 div=0 hz=19200000 stores=1 "));
     assert(hasMsg("phase=rcg-program result=0 root=0 cfg-off=0x22c0 before=0x40f want=0 sel=0 div=0 hz=19200000 stores=1 "));
     assert(hasMsg("phase=pll-stop result=0 stage=stop-wait detail=pll-stopped mode=0xd0800005->0x800004 op=0x1->0 usr=0x7->0 stores=3 polls=1 "));
     assert(hasMsg("SWEET MDSS CORE: core-branch-park branch=9 enable=0 "));
     assert(hasMsg("SWEET MDSS CORE: core-branch-park branch=0 enable=0 "));
     assert(hasMsg("SWEET MDSS CORE: quiescent-park op=park mdp-sel=0 mdp-hz=19200000 ahb-sel=0 ahb-hz=19200000 branches-off=0x387 pll1-mode=0x800004 direct-writes=0 "));
     assert(hasMsg("SWEET MDSS CORE: core-branch-park branch=0 enable=1 "));
     assert(hasMsg("SWEET MDSS CORE: core-branch-park branch=9 enable=1 "));
     assert(hasMsg("phase=pll-restart result=0 stage=output detail=pll-started mode=0x800004->0xd0800005 op=0x1 usr=0x7 hz=600000000 stores=3 polls=1 lock=1 out=1 "));
     assert(hasMsg("phase=mdp-rcg-program result=0 root=1 cfg-off=0x20cc before=0x100000 want=0x100105 sel=1 div=5 hz=460000000 stores=1 "));
     assert(hasMsg("SWEET MDSS CORE: quiescent-park op=unpark-clocks mdp-sel=1 mdp-hz=460000000 ahb-sel=4 ahb-hz=75000000 branches-on=0x307 pll1-mode=0xd0800005 direct-writes=0 "));
     assert(hasMsg("CN0 encode bytes/s=300000000 aggregate=300000000 y=15000 per-unit=80000 address=0x500a8 data=0x60003a98;"));
     assert(hasMsg("CN0 ACTIVE ACK bytes/s=300000000;"));
     assert(hasMsg("SWEET MDSS CLOCK: branch-handoff branch=7 owner=IOQcomDispCC enable=1 "));
     if(dump){
      for(const auto &s : messages){
       if(s.find("SWEET MDSS CORE: core-branch-park ") != std::string::npos ||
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
        printf("L12_ROW:%s", s.c_str());
      }
     }
    }
    checkLogBudget();
   }

   /* ===== TEST 2: Door withdrawal before park/unpark fails closed with ZERO direct fallback writes ===== */
   h.m->fLifecycle.operation = SweetPanelDisplayOff;
   h.m->fLifecycle.phase = SweetPanelCorePark;
   h.m->fCoreParkConfigToken = h.m->fManagedConfigBandwidth;
   assert(h.m->lifecycleConfigBandwidth(true) == kIOReturnSuccess);
   for(unsigned k = 0; k < 512 && (h.m->noCBusy() || h.m->clockBusy()); ++k) h.step();
   h.m->fManagedConfigBandwidth = 0; h.m->fCoreParkConfigToken = 0;
   assert(h.m->parkCoreQuiescentClocks() == kIOReturnSuccess);
   cs.stopDispCC();
   assert(h.m->unparkCoreQuiescentClocks() == kIOReturnNotReady);
   assert(h.m->fCoreQuiescentParked && h.m->fCorePll1Parked);
   assert(h.m->fCorePllDirectWrites[1] == 0u && h.m->fCoreRootDirectWrites[0] == 0u && h.m->fCoreRootDirectWrites[1] == 0u);
  }

  disp->stop(dnub); disp->release(); dnub->release();
  apps->stop(anub); apps->release(); anub->release();
  cs.stop();
 }

 printf("PASS: L1-2 display core quiescent park & wake restore (CN0 300M->0->300M, SweetMDSS-RSC branch=7, MDP/AHB RCG->XO, PLL1 STANDBY, branches {9,8,2,1,0} OFF/ON, 0 MDSS MMIO traps, 2 consecutive cycles, door withdrawal fail-closed)\n");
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
    + c613_ns['c605_ns']['disp_source'] + '\n'
    + c613_ns['db_header'] + '\n'
    + c613_ns['rsc_header'] + '\n'
    + c613_ns['db_source'] + '\n'
    + c613_ns['rsc_source'] + '\n'
    + 'static bool gDelegateMdss = false;\nstatic bool gDelegateRpmh = false;\n'
    + real_bcm_helpers + '\n'
    + c613_ns['patched_base_header'] + '\n'
    + c613_glue_header + '\n'
    + l12_tests
)

with tempfile.TemporaryDirectory(prefix='mh2lm-l12-quiescent-') as td:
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
