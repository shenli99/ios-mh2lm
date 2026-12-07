#!/usr/bin/env python3
"""C6-14 end-to-end host test: migrate the indivisible [MM1, MM0] display
BCM/VCD voting group (shared VCD 4 on SM8150) into dedicated voter client
IOQcomDispBCM while keeping MC0/SH0/ACV in SweetMDSS's compatibility layer,
display RSC execution in IOQcomRSCChannel (C6-13), and apps CN0 in
IOQcomRPMhBCM (C4-09).

Usage: test-mh2lm-disp-bcm-group.py EXTRACTED_XNU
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

disp_bcm_h = (arm / 'IOQcomDispBCM.h').read_text()
disp_bcm_cpp = (arm / 'IOQcomDispBCM.cpp').read_text()
rpmh_h = (arm / 'SweetRPMh.h').read_text()
rpmh_bcm_cpp = (arm / 'IOQcomRPMhBCM.cpp').read_text()
mdss_cpp = (arm / 'SweetMDSS.cpp').read_text()
mdss_noc = (arm / 'SweetMDSSNoC.inc').read_text()
files_arm64 = (xnu / 'iokit/conf/files.arm64').read_text()

# ---- Static architectural & boundary assertions ----
assert 'iokit/Kernel/arm/IOQcomDispBCM.cpp' in files_arm64
assert 'friend class IOQcomDispBCM;' in rpmh_h
assert 'class SweetBCMInfo {' in rpmh_h and 'struct SweetBCMInfo' not in rpmh_h
# IOQcomDispBCM must be pure semantic voter: zero MMIO, locks, timers, or I/O services.
for banned in ('*(volatile', 'IOLock', 'IOSimpleLock', 'mapDeviceMemory',
               'IOService', 'IOTimerEventSource', 'IOInterruptEventSource',
               'dp_rd', 'dp_wr', 'sweet_disp_rsc_door'):
    assert banned not in disp_bcm_h, f'banned token {banned} in IOQcomDispBCM.h'
    assert banned not in disp_bcm_cpp, f'banned token {banned} in IOQcomDispBCM.cpp'
# Apps CN0 client remains strictly untouched and isolated from display BCMs.
assert 'MM1' not in rpmh_bcm_cpp and 'MM0' not in rpmh_bcm_cpp and 'MDSS NOC' not in rpmh_bcm_cpp
for sym in (
    'IOQcomDispBCM::init(',
    'IOQcomDispBCM::plan(',
    'IOQcomDispBCM::logPlan(',
    'IOQcomDispBCM::commitGroup(',
    'IOQcomDispBCM::retireSlot(',
    'SWEET DISP BCM: group=mm-vcd owner=disp-bcm-mm vcd=%u members=2',
    'SWEET DISP BCM: token=%llu group=mm-vcd vcd=%u encode count=%u',
    'SWEET DISP BCM: token=%llu group=mm-vcd vcd=%u no-write',
    'SWEET DISP BCM: token=%llu group=mm-vcd vcd=%u commit count=%u',
):
    assert sym in disp_bcm_cpp, f'missing {sym} in IOQcomDispBCM.cpp'
for sym in (
    '#include "IOQcomDispBCM.h"',
    'IOQcomDispBCM fDispBCM;',
):
    assert sym in mdss_cpp, f'missing {sym} in SweetMDSS.cpp'
for sym in (
    'fDispBCM.init(&fNoCInfo[SweetBCMMM1],&fNoCInfo[SweetBCMMM0])',
    'fDispBCM.plan(slot,proposal.port,release,&fDispBCMPlan)',
    'fDispBCM.logPlan(lease.status.token,fDispBCMPlan)',
    'fDispBCM.commitGroup(status.token,fDispBCMPlan)',
    'fDispBCM.retireSlot(fNoCSlot,lease.vote.port,fNoCReleasing,result)',
    'detail=vcd-not-exclusive',
):
    assert sym in mdss_noc, f'missing {sym} in SweetMDSSNoC.inc'

# ---- Reuse C6-13 full-stack E2E harness (RealClockStack + Apps & Display IOQcomRSCChannel + SweetMDSS) ----
here = Path(__file__).resolve().parent
c613_script = here / 'test-mh2lm-disp-rsc-handoff.py'
c613_src = c613_script.read_text()
c613_prefix = c613_src.rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0]
c613_ns = {'__file__': str(c613_script), '__name__': 'c614_base'}
exec(compile(c613_prefix, str(c613_script), 'exec'), c613_ns)

# Extract reusable C++ glue before `int main()` from c613_glue
c613_glue_header = c613_ns['c613_glue'].split('\nint main()', 1)[0]

# Seed REAL SM8150 command DB BCM addresses & units (matching logs/sweetlog-0194-0.bin L1483..L1488)
# Note: in nocFixtures(), widths[]={4,32,32,16,4,0} and vcds[]={5,4,4,1,0,11}.
# Override addresses and units in nocFixtures() to match actual LG G8X silicon!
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

c614_tests = r'''
static SweetBCMInfo makeBcmInfo(uint32_t addr, uint32_t unit, unsigned width, unsigned vcd, unsigned enableMask = 0) {
 SweetBCMInfo info;
 info.address = addr;
 info.unit = unit;
 info.width = width;
 info.vcd = vcd;
 info.enableMask = enableMask;
 return info;
}

int main() {
 /* ===== TEST 1: Standalone IOQcomDispBCM unit & contract suite ===== */
 {
  messages.clear();
  IOQcomDispBCM bcm;
  assert(!bcm.bound() && !bcm.owned());
  SweetBandwidth p0[2] = {{100000000ULL, 200000000ULL}, {100000000ULL, 200000000ULL}};
  SweetDispBCMPlan pl = {};
  /* Unbound refusal -> NotReady, zero state change */
  assert(bcm.plan(0, p0, false, &pl) == kIOReturnNotReady);
  assert(!bcm.bound() && !bcm.owned());

  /* Metadata bind refusals (null, zero addr, same addr, zero unit, zero width, enableMask!=0, vcd mismatch) */
  auto goodMM1 = makeBcmInfo(0x50088u, 1670000u, 32u, 4u, 0u);
  auto goodMM0 = makeBcmInfo(0x50084u, 1670000u, 64u, 4u, 0u);
  assert(!bcm.init(nullptr, &goodMM0));
  assert(!bcm.init(&goodMM1, nullptr));
  auto badAddr = goodMM1; badAddr.address = 0; assert(!bcm.init(&badAddr, &goodMM0));
  assert(!bcm.init(&goodMM1, &goodMM1)); /* duplicate address */
  auto badUnit = goodMM0; badUnit.unit = 0; assert(!bcm.init(&goodMM1, &badUnit));
  auto badWidth = goodMM1; badWidth.width = 0; assert(!bcm.init(&badWidth, &goodMM0));
  auto badMask = goodMM0; badMask.enableMask = 8; assert(!bcm.init(&goodMM1, &badMask));
  auto badVcd = goodMM0; badVcd.vcd = 5; assert(!bcm.init(&goodMM1, &badVcd));
  assert(!bcm.bound());

  /* Valid SM8150 bind (MM1=0x50088, MM0=0x50084, shared VCD=4) */
  messages.clear();
  assert(bcm.init(&goodMM1, &goodMM0));
  assert(bcm.bound() && !bcm.owned() && bcm.vcd() == 4u);
  assert(bcm.address(0) == 0x50088u && bcm.address(1) == 0x50084u);
  assert(hasMsg("SWEET DISP BCM: group=mm-vcd owner=disp-bcm-mm vcd=4 members=2 mm1=0x50088/u=1670000 mm0=0x50084/u=1670000;"));

  /* Plan refusals: bad slot, avg > peak, port overflow, sum overflow, scale > 14-bit */
  assert(bcm.plan(4, p0, false, &pl) == kIOReturnBadArgument);
  assert(bcm.plan(0, nullptr, false, &pl) == kIOReturnBadArgument);
  SweetBandwidth badAvg[2] = {{200ULL, 100ULL}, {0, 0}};
  assert(bcm.plan(0, badAvg, false, &pl) == kIOReturnBadArgument);
  SweetBandwidth huge[2] = {{1ULL << 62, 1ULL << 62}, {1ULL << 62, 1ULL << 62}};
  assert(bcm.plan(0, huge, false, &pl) == kIOReturnBadArgument); /* scale overflow */
  SweetBandwidth sumOv[2] = {{~0ULL - 10ULL, ~0ULL}, {20ULL, 20ULL}};
  assert(bcm.plan(0, sumOv, false, &pl) == kIOReturnBadArgument); /* sum overflow */
  assert(!bcm.owned() && !bcm.slotActive(0));

  /* Exact SM8150 scaling & atomic VCD command ordering check */
  /* Real LG G8X boot bandwidth: port[0] = port[1] = {0, 204622387200ULL/..}: verify exact formula! */
  SweetBandwidth bootPorts[2] = {{0ULL, 204622387200ULL / 1000ULL}, {0ULL, 204622387200ULL / 1000ULL}};
  /* Compute independently using SweetBCMInfo::scale(rate, busWidth, ports) =
   * ceil((rate * info.width) / (busWidth * ports * info.unit)):
   * MM1 (width=32, busWidth=32, ports=1): ceil(204622387 * 32 / (32 * 1 * 1670000)) = 123
   * MM0 (width=64, busWidth=32, peak ports=1): ceil(204622387 * 64 / (32 * 1 * 1670000)) = 246 */
  assert(bcm.plan(0, bootPorts, false, &pl) == kIOReturnSuccess);
  assert(pl.count == 2u && pl.waitMask == 2u && pl.enableMask == 3u);
  assert(pl.cmd[0].resource == SweetBCMMM1 && pl.cmd[0].vcd == 4u && pl.cmd[0].address == 0x50088u);
  assert(pl.cmd[0].message == 0x10008u && !pl.cmd[0].commit && (pl.cmd[0].data & (1u << 30)) == 0u);
  assert(pl.cmd[0].rawWord == ((1u << 29) | 123u) && pl.cmd[0].data == pl.cmd[0].rawWord);
  assert(pl.cmd[1].resource == SweetBCMMM0 && pl.cmd[1].vcd == 4u && pl.cmd[1].address == 0x50084u);
  assert(pl.cmd[1].message == 0x10108u && pl.cmd[1].commit && (pl.cmd[1].data & (1u << 30)) != 0u);
  assert(pl.cmd[1].rawWord == ((1u << 29) | 246u) && pl.cmd[1].data == (pl.cmd[1].rawWord | (1u << 30)));
  /* Pure plan(): ledger MUST NOT move before commitGroup/retireSlot! */
  assert(!bcm.owned() && bcm.applied(0) == 0u && bcm.applied(1) == 0u && !bcm.slotActive(0));

  /* Failed retireSlot MUST NOT move slot ledger */
  bcm.retireSlot(0, bootPorts, false, kIOReturnTimeout);
  assert(!bcm.slotActive(0));

  /* Commit on ACK & succeed retireSlot */
  bcm.logPlan(1, pl);
  bcm.commitGroup(1, pl);
  bcm.retireSlot(0, bootPorts, false, kIOReturnSuccess);
  assert(bcm.owned() && bcm.applied(0) == pl.rawWord[0] && bcm.applied(1) == pl.rawWord[1] && bcm.slotActive(0));

  /* Second slot with config-only {0, 0} -> unchanged aggregate -> count=0 (no-write!) */
  SweetBandwidth zeroPorts[2] = {{0, 0}, {0, 0}};
  SweetDispBCMPlan pl2 = {};
  assert(bcm.plan(1, zeroPorts, false, &pl2) == kIOReturnSuccess);
  assert(pl2.count == 0u && pl2.waitMask == 0u && pl2.enableMask == 0u);
  bcm.logPlan(2, pl2);
  assert(hasMsg("SWEET DISP BCM: token=2 group=mm-vcd vcd=4 no-write "));
  bcm.retireSlot(1, zeroPorts, false, kIOReturnSuccess);

  /* Asymmetric single-port change (MM0 sum stays identical, MM1 max changes!) -> STILL emits atomic 2-member group! */
  SweetBandwidth asym[2] = {{160320000ULL, 204622387ULL}, {0ULL, 0ULL}}; /* port0 avg=160.32M -> x_mm1=3, sum_avg=160.32M -> x_mm0=2 */
  SweetBandwidth sym[2]  = {{80160000ULL,  204622387ULL}, {80160000ULL, 204622387ULL}}; /* port avg=80.16M -> x_mm1=2, sum_avg=160.32M -> x_mm0=2 (UNCHANGED!) */
  SweetDispBCMPlan pa = {}, ps = {};
  assert(bcm.plan(0, sym, false, &ps) == kIOReturnSuccess && ps.count == 2u);
  bcm.commitGroup(3, ps); bcm.retireSlot(0, sym, false, kIOReturnSuccess);
  assert(bcm.plan(0, asym, false, &pa) == kIOReturnSuccess);
  assert(pa.rawWord[1] == bcm.applied(1)); /* MM0 unchanged */
  assert(pa.rawWord[0] != bcm.applied(0)); /* MM1 changed */
  assert(pa.count == 2u && pa.cmd[0].commit == false && pa.cmd[1].commit == true); /* NEVER splits VCD! */
  bcm.commitGroup(4, pa); bcm.retireSlot(0, asym, false, kIOReturnSuccess);

  /* Release slot 0 -> lowers both MM1 & MM0 to 0 with COMMIT on MM0 (0x40000000)! */
  SweetDispBCMPlan prel = {};
  assert(bcm.plan(0, zeroPorts, true, &prel) == kIOReturnSuccess);
  assert(prel.count == 2u && prel.cmd[0].data == 0u && prel.cmd[1].data == (1u << 30));
  bcm.commitGroup(1, prel); bcm.retireSlot(0, zeroPorts, true, kIOReturnSuccess);
  assert(bcm.owned() && bcm.applied(0) == 0u && bcm.applied(1) == 0u && !bcm.slotActive(0));
 }

 /* ===== TEST 2: Full E2E delegated boot + config-only no-write + release + reacquire ===== */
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
   initNaturalRegs();
   seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
   h.begin();
   h.finish();
   assert(h.m->fScanoutState == SweetScanoutActive && sourceWritten());

   /* Single-ledger verification: IOQcomDispBCM owns MM1+MM0 exclusively;
    * SweetMDSS legacy fNoCApplied/fNoCOwned NEVER touched for MM1/MM0, while MC0/SH0/ACV stay in compat layer! */
   assert(h.m->fDispBCMActive && h.m->fDispBCM.bound() && h.m->fDispBCM.owned());
   assert(h.m->fDispBCM.vcd() == 4u && h.m->fDispBCM.applied(0) != 0u && h.m->fDispBCM.applied(1) != 0u);
   assert(h.m->fNoCApplied[SweetBCMMM1] == 0u && h.m->fNoCApplied[SweetBCMMM0] == 0u);
   assert((h.m->fNoCOwned & ((1u << SweetBCMMM1) | (1u << SweetBCMMM0))) == 0u);
   assert((h.m->fNoCOwned & ((1u << SweetBCMSH0) | (1u << SweetBCMMC0) | (1u << SweetBCMACV))) ==
          ((1u << SweetBCMSH0) | (1u << SweetBCMMC0) | (1u << SweetBCMACV)));
   /* Display channel executed ALL display RSC writes & INTID 161 completions; apps CN0 independent. */
   assert(h.m->fNoCIRQEntries == 0u && disp->channelStores() > 0u && sweet_disp_rsc_door_irqs() >= 4u);
   assert(apps->channelStores() > 0u && hasMsg("SWEET RPMH BCM: name=CN0 owner=bcm-cn0"));

   /* Verify exact MMIO write order on display TCS for [MM1 (0x50088, no commit), MM0 (0x50084, commit)] */
   long idxMM1Msg = -1, idxMM1Addr = -1, idxMM1Data = -1;
   long idxMM0Msg = -1, idxMM0Addr = -1, idxMM0Data = -1;
   long idxWait2 = -1, idxEnable3 = -1;
   const uint32_t wantMM1 = h.m->fDispBCM.applied(0);
   const uint32_t wantMM0 = h.m->fDispBCM.applied(1) | (1u << 30);
   const uint64_t tcsBase = 0x0af21c00ULL + (uint64_t)h.m->fNoCTCS * 0x2a0ULL;
   for (size_t i = 0; i < trace.size(); ++i) {
    if (!trace[i].write) continue;
    if (trace[i].addr == tcsBase + 0x30ULL && trace[i].value == 0x10008u && idxMM1Msg < 0) idxMM1Msg = (long)i;
    if (trace[i].addr == tcsBase + 0x34ULL && trace[i].value == 0x50088u && idxMM1Msg >= 0 && idxMM1Addr < 0) idxMM1Addr = (long)i;
    if (trace[i].addr == tcsBase + 0x38ULL && trace[i].value == wantMM1 && idxMM1Addr >= 0 && idxMM1Data < 0) idxMM1Data = (long)i;
    if (trace[i].addr == tcsBase + 0x44ULL && trace[i].value == 0x10108u && idxMM1Data >= 0 && idxMM0Msg < 0) idxMM0Msg = (long)i;
    if (trace[i].addr == tcsBase + 0x48ULL && trace[i].value == 0x50084u && idxMM0Msg >= 0 && idxMM0Addr < 0) idxMM0Addr = (long)i;
    if (trace[i].addr == tcsBase + 0x4cULL && trace[i].value == wantMM0 && idxMM0Addr >= 0 && idxMM0Data < 0) idxMM0Data = (long)i;
    if (trace[i].addr == tcsBase + 0x10ULL && trace[i].value == 2u && idxMM0Data >= 0 && idxWait2 < 0) idxWait2 = (long)i;
    if (trace[i].addr == tcsBase + 0x1cULL && trace[i].value == 3u && idxWait2 >= 0 && idxEnable3 < 0) idxEnable3 = (long)i;
   }
   assert(idxMM1Msg >= 0 && idxMM1Addr > idxMM1Msg && idxMM1Data > idxMM1Addr &&
          idxMM0Msg > idxMM1Data && idxMM0Addr > idxMM0Msg && idxMM0Data > idxMM0Addr &&
          idxWait2 > idxMM0Data && idxEnable3 > idxWait2);

   /* Verify log causal ordering for boot token=1 */
   long idxBind   = msgIdx("SWEET DISP BCM: group=mm-vcd owner=disp-bcm-mm vcd=4 members=2 mm1=0x50088/u=1670000 mm0=0x50084/u=1670000;");
   long idxEnc1   = msgIdx("SWEET DISP BCM: token=1 group=mm-vcd vcd=4 encode count=2 mm1=0x50088:");
   long idxComp2  = msgIdx("SWEET MDSS NOC IRQ: fresh ACTIVE completion tcs=" + std::to_string(h.m->fNoCTCS) + " commands=2 entries=0; cleanup pending");
   long idxComm1  = msgIdx("SWEET DISP BCM: token=1 group=mm-vcd vcd=4 commit count=2 ");
   long idxAck1   = msgIdx("SWEET MDSS NOC: token=1 state=2 ACK mask=0x3e;");
   assert(idxBind >= 0 && idxEnc1 > idxBind && idxComp2 > idxEnc1 && idxComm1 > idxComp2 && idxAck1 > idxComm1);

   /* Retain config-only lease (token=2): unchanged [MM1, MM0] -> no-write, 0 TCS commands! */
   SweetDisplayBandwidth cfgOnly = {};
   cfgOnly.registerPeak = 76800000ULL;
   uint64_t cfgTok = 0;
   assert(h.m->retainBandwidth(cfgOnly, &cfgTok) == kIOReturnSuccess && cfgTok == 2ULL);
   uint32_t irqsBeforeCfg = sweet_disp_rsc_door_irqs();
   for (unsigned k = 0; k < 256 && h.m->noCBusy(); ++k) h.step();
   assert(!h.m->noCBusy() && !h.m->fNoCFault);
   assert(sweet_disp_rsc_door_irqs() == irqsBeforeCfg); /* ZERO TCS flights for no-write! */
   assert(hasMsg("SWEET DISP BCM: token=2 group=mm-vcd vcd=4 no-write "));
   assert(hasMsg("SWEET MDSS NOC: token=2 state=2 ACK mask=0;"));

   /* Release data lease (token=1): quiesce scanout IRQ/TE/autorefresh/DSI-busy so clockCanGate() admits release,
    * lowering [MM1, MM0] to (0, 0x40000000) through display RSC channel! */
   h.m->fIrqState = SweetMDSS::IrqIdle;
   regs[h.m->dp_intf1 + 0x288] &= ~(1u << 20);
   regs[h.m->dp_intf1 + 0x2b4] = 0;
   regs[h.m->dp_dsi + 8] &= ~6u;
   uint64_t dataTok = h.m->fManagedBandwidth;
   assert(dataTok == 1ULL);
   assert(h.m->releaseBandwidth(dataTok) == kIOReturnSuccess);
   for (unsigned k = 0; k < 512 && h.m->noCBusy(); ++k) h.step();
   assert(!h.m->noCBusy() && !h.m->fNoCFault);
   assert(h.m->fDispBCM.owned() && h.m->fDispBCM.applied(0) == 0u && h.m->fDispBCM.applied(1) == 0u);
   assert(hasMsg("SWEET DISP BCM: token=1 group=mm-vcd vcd=4 encode count=2 mm1=0x50088:0 mm0=0x50084:0x40000000 wait=0x2 enable=0x3;"));
   assert(hasMsg("SWEET DISP BCM: token=1 group=mm-vcd vcd=4 commit count=2 mm1=0 mm0=0 owned=1;"));

   /* Re-acquire data lease (token=3): raises CN0 back to 300 MB/s and raises [MM1, MM0] back cleanly! */
   uint64_t dataTok3 = 0;
   SweetDisplayBandwidth bw3 = demand();
   bw3.registerPeak = 300000000ULL;
   assert(h.m->retainBandwidth(bw3, &dataTok3) == kIOReturnSuccess && dataTok3 == 3ULL);
   for (unsigned k = 0; k < 512 && h.m->noCBusy(); ++k) h.step();
   assert(!h.m->noCBusy() && !h.m->fNoCFault);
   assert(h.m->fDispBCM.applied(0) != 0u && h.m->fDispBCM.applied(1) != 0u);
   assert(hasMsg("SWEET DISP BCM: token=3 group=mm-vcd vcd=4 encode count=2 "));
   assert(hasMsg("SWEET DISP BCM: token=3 group=mm-vcd vcd=4 commit count=2 "));

   if (getenv("MH2LM_C614_DUMP")) {
    for (auto &line : messages) {
     if (line.find("SWEET DISP BCM:") != std::string::npos) {
      printf("C614_ROW:%s", line.c_str());
     }
    }
   }
  }

  disp->stop(dnub); disp->release(); dnub->release();
  apps->stop(anub); apps->release(); anub->release();
  cs.stop();
 }

 /* ===== TEST 3: Delegated non-exclusive VCD refusal (zero fallback, zero display RSC writes) ===== */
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
   /* Corrupt SH0's VCD inside Command DB aux word to collide with MM1/MM0 VCD 4 -> non-exclusive! */
   regs[DB + 564 + 8 * 3] = 64u | (4u << 16);
   h.begin();
   for (unsigned j = 0; j < 2000 && h.m->fScanoutState != SweetScanoutFailed; ++j) h.step();
   assert(h.m->fScanoutState == SweetScanoutFailed);
   assert(!h.m->fDispBCM.bound() && !h.m->fDispBCMActive);
   assert(hasMsg("SWEET DISP BCM: group=mm-vcd phase=bind detail=vcd-not-exclusive"));
   assert(countDispRscWrites() == 0u && disp->channelStores() == 0u);
  }

  disp->stop(dnub); disp->release(); dnub->release();
  apps->stop(anub); apps->release(); anub->release();
  cs.stop();
 }

 /* ===== TEST 4: Failed mid-flight transaction never commits IOQcomDispBCM ledger ===== */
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
   /* Wait until MM1+MM0 group is armed in flight, then withdraw display channel before ACK! */
   bool mmInFlight = false;
   for (unsigned j = 0; j < 2000; ++j) {
    h.step(true, true);
    if (h.m->fNoCPhase == NData && h.m->fNoCCursor < h.m->fNoCCount &&
        h.m->fNoCOrder[h.m->fNoCCursor] == SweetBCMMM1 && h.m->fNoCExecuting && !h.m->fNoCOps) {
     mmInFlight = true;
     break;
    }
   }
   assert(mmInFlight && !h.m->fDispBCM.owned());
   disp->stop(dnub);
   for (unsigned j = 0; j < 64 && !h.m->fNoCFault; ++j) h.step(true, true);
   assert(h.m->fNoCFault);
   /* Unacknowledged [MM1, MM0] flight MUST NOT advance IOQcomDispBCM's ledger! */
   assert(!h.m->fDispBCM.owned() && h.m->fDispBCM.applied(0) == 0u && h.m->fDispBCM.applied(1) == 0u && !h.m->fDispBCM.slotActive(0));
  }

  disp->release(); dnub->release();
  apps->stop(anub); apps->release(); anub->release();
  cs.stop();
 }

 assert(!live && !liveMaps);
 printf("PASS: C6-14 indivisible [MM1, MM0] display BCM/VCD group voter client (IOQcomDispBCM single ledger, atomic 2-member VCD commit on MM0, no-write shortcut, release/reacquire, non-exclusive VCD refusal, failed-flight non-commit, MC0/SH0/ACV compat preserved, apps CN0 independent)\n");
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
    + c614_tests
)

with tempfile.TemporaryDirectory(prefix='mh2lm-c614-') as temp:
    cpp = Path(temp) / 'test.cpp'
    cpp.write_text(full_cpp)
    binary = Path(temp) / 'test'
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
