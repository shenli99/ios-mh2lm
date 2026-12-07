#!/usr/bin/env python3
"""C6-13 end-to-end host test: display RSC executor ownership handoff from
SweetMDSS to the display IOQcomRSCChannel instance (DRV0, 0x0af20000/0x0af21c00/
0x0af30000 + GIC 0x17a00000, INTID 161), mirroring C3-04 while preserving
strict IOQcomClockProvider lease-gating and complete apps RSC (DRV2, INTID 37)
independence.

Compiles the real SweetDispLine, SweetDispRscDoor, SweetDispRscExecutor,
IOQcomRSCChannel, SweetAppsDoor, SweetAppsLine, SweetRSCDatabase,
IOQcomClockProvider, IOQcomDispCC, SweetClockLeaseDoor, SweetDispBranchDoor,
SweetDispPllDoor, SweetDispRcgDoor, SweetDispDomainDoor, SweetRPMh, and
SweetMDSS together under ASan/UBSan.

Usage: test-mh2lm-disp-rsc-handoff.py EXTRACTED_XNU
"""
from pathlib import Path
import importlib.util
import os
import re
import struct
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

xnu = Path(sys.argv[1]).resolve()
arm = xnu / 'iokit/Kernel/arm'
root = xnu.parent.parent  # ref/ios-mh2lm

rsc_h_raw = (arm / 'IOQcomRSC.h').read_text()
rsc_cpp_raw = (arm / 'IOQcomRSC.cpp').read_text()
disp_door_h_raw = (arm / 'SweetDispRscDoor.h').read_text()
disp_door_cpp_raw = (arm / 'SweetDispRscDoor.cpp').read_text()
disp_line_h_raw = (arm / 'SweetDispLine.h').read_text()
disp_line_cpp_raw = (arm / 'SweetDispLine.cpp').read_text()
mdss_cpp_raw = (arm / 'SweetMDSS.cpp').read_text()
mdss_noc_raw = (arm / 'SweetMDSSNoC.inc').read_text()
files_arm64_raw = (xnu / 'iokit/conf/files.arm64').read_text()

# ---- Static architectural & single-owner assertions ----
assert rsc_cpp_raw.count('*(volatile uint32_t *)') == 2
assert rsc_cpp_raw.count('observed=*(volatile uint32_t *)(w.base+offset);') == 1
assert rsc_cpp_raw.count('*(volatile uint32_t *)(w.base+offset)=value;') == 1
assert '*(volatile uint32_t *)' not in disp_door_cpp_raw
assert 'iokit/Kernel/arm/SweetDispLine.cpp' in files_arm64_raw
assert 'iokit/Kernel/arm/SweetDispRscDoor.cpp' in files_arm64_raw
# Single INTID 161 platform symbol owner: SweetDispRscDoor.cpp only, removed from SweetMDSSNoC.inc
assert 'extern "C" bool\nsweet_mdss_noc_irq(unsigned int intid)' in disp_door_cpp_raw
assert 'extern "C" bool sweet_mdss_noc_irq' not in mdss_noc_raw
for sym in (
    'sweet,display-noc-delegated',
    'SWEET MDSS NOC: disp-exec=delegated maps=none',
    'SWEET MDSS NOC: phase=delegate result=0 owner=%s epoch=%u stores-here=0 irq-handlers-here=0',
    'SWEET MDSS NOC: active-exec=delegated tcs=%u commands=%u open=%u owner=IOQcomRSCChannel irq=161 epoch=%u',
    'sweet_disp_rsc_door_install(',
    'sweet_disp_rsc_door_prepare_line(',
    'sweet_disp_rsc_door_admit_trigger(',
    'sweet_disp_rsc_door_arm_trigger(',
    'sweet_disp_rsc_door_quiet_line(',
    'sweet_disp_rsc_irq_claim_legacy(',
):
    assert sym in mdss_noc_raw, f'missing {sym} in SweetMDSSNoC.inc'
for sym in (
    'SWEET DISP DOOR: phase=publish result=0 owner=%s intid=%u mode=executor epoch=%u stores=%u irqs=%u',
    'sweet_disp_rsc_door_epoch(',
    'sweet_disp_rsc_door_stores(',
    'sweet_disp_rsc_door_irqs(',
):
    assert sym in disp_door_cpp_raw, f'missing {sym} in SweetDispRscDoor.cpp'
for sym in (
    'SWEET DISP RSC: phase=executor result=0 channel=display',
    'SWEET DISP RSC: phase=line result=0 channel=display',
    'SWEET DISP RSC: phase=install result=0 channel=display',
    'SWEET DISP RSC: phase=executor-stop result=0 channel=display',
    'SweetDispLine::geometry(fGIC)',
    'SweetDispLine::program(fGIC)',
    'SweetDispLine::admit(fGIC',
    'SweetDispLine::unmask(fGIC)',
    'SweetDispLine::mask(fGIC)',
):
    assert sym in rsc_cpp_raw, f'missing {sym} in IOQcomRSC.cpp'

# ---- Verify mk-mh2lm-mdss-adt.py --display-rsc-executor derivation & guards ----
sys.path.insert(0, str(root / 'tools'))
import adt as adt_mod
spec = importlib.util.spec_from_file_location('mk_adt', root / 'tools/mk-mh2lm-mdss-adt.py')
mk_adt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk_adt)

base_root = adt_mod.Node()
base_root.props = [('name', 0, b'device-tree\0'), ('compatible', 0, b'lge,mh2lm\0')]
base_arm = adt_mod.Node()
base_arm.props = [('name', 0, b'arm-io\0'),
                  ('ranges', 0, struct.pack('<QQQ', 0, mk_adt.SOC_BASE, 0x100000000 - mk_adt.SOC_BASE))]
base_gic = adt_mod.Node()
base_gic.props = [('name', 0, b'gic\0'), ('compatible', 0, b'arm,gic-v3\0'),
                  ('AAPL,phandle', 0, struct.pack('<I', 7)),
                  ('reg', 0, struct.pack('<QQQQ', 0x16a00000, 0x10000, 0x16a60000, 0x10000))]
base_arm.children.append(base_gic)
base_root.children.append(base_arm)
base_blob = adt_mod.serialize(base_root)

try:
    mk_adt.derive(base_blob, display_noc=True, display_rsc_executor=True)
    raise AssertionError('--display-rsc-executor without --display-rsc-channel should fail')
except ValueError as exc:
    assert '--display-rsc-executor needs --display-rsc-channel' in str(exc)

derived = mk_adt.derive(
    base_blob,
    display_noc=True,
    rpmh_irq=True,
    rsc_channel=True,
    rsc_executor=True,
    display_rsc_channel=True,
    display_rsc_executor=True,
)
d_root, d_end = adt_mod.parse(derived)
assert d_end == len(derived)
d_arm = next(n for n in d_root.children if n.name == 'arm-io')
d_mdss = next(n for n in d_arm.children if n.name == 'mdss')
d_apps = next(n for n in d_arm.children if n.name == 'rsc-channel')
d_disp = next(n for n in d_arm.children if n.name == 'display-rsc-channel')
mp = dict((k, v) for k, f, v in d_mdss.props)
ap = dict((k, v) for k, f, v in d_apps.props)
dp = dict((k, v) for k, f, v in d_disp.props)
assert mp['sweet,display-noc-delegated'] == struct.pack('<I', 1)
assert dp['compatible'] == b'sweet,display-rsc-channel\0'
assert dp['sweet,rsc-executor'] == struct.pack('<I', 1)
assert dp['sweet,rsc-intid'] == struct.pack('<I', 161)
assert len(dp['reg']) == 4 * 16
expected_disp_ranges = mk_adt.NOC_WINDOWS + mk_adt.IRQ_WINDOWS[-1:]
for idx, (exp_pa, exp_sz) in enumerate(expected_disp_ranges):
    off, sz = struct.unpack_from('<QQ', dp['reg'], idx * 16)
    assert off + mk_adt.SOC_BASE == exp_pa and sz == exp_sz
assert ap['sweet,rsc-executor'] == struct.pack('<I', 1)
assert ap['sweet,rsc-intid'] == struct.pack('<I', 37)

# ---- Build full E2E ASan/UBSan test reusing C6-06 RealClockStack + SweetMDSS + IOQcomRSCChannel ----
here = Path(__file__).resolve().parent
c605_script = here / 'test-mh2lm-dispcc-mdp-lease-binding.py'
c605_ns = {'__file__': str(c605_script), '__name__': 'c613_base'}
exec(compile(c605_script.read_text().rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0],
             str(c605_script), 'exec'), c605_ns)

base_cpp_header = c605_ns['tests'].split('int main(){', 1)[0]

def strip_inc(text):
    return re.sub(r'^#include.*\n', '', text, flags=re.M)

db_header = strip_inc((arm / 'SweetRSCDatabase.h').read_text())
db_source = strip_inc((arm / 'SweetRSCDatabase.cpp').read_text())
rsc_header = strip_inc(rsc_h_raw).replace(
    'class IOQcomRSCChannel : public IOService {',
    'struct IOQcomRSCChannel : public IOService {')
rsc_source = strip_inc(rsc_cpp_raw)
rsc_source = rsc_source.replace('observed=*(volatile uint32_t *)(w.base+offset);',
                                'observed=readReg(w.base,offset);')
rsc_source = rsc_source.replace('*(volatile uint32_t *)(w.base+offset)=value;',
                                'writeReg(w.base,offset,value);')
rsc_source = re.sub(r'__asm__ volatile\("(dmb|dsb)[^"]*" ::: "memory"\);', '(void)0;', rsc_source)
assert 'volatile uint32_t *)' not in rsc_source
rsc_source = '\n#undef super\n' + rsc_source

# Also rewrite SweetAppsLine.cpp MMIO inside c605_ns['actual']['source'] so apps IOQcomRSCChannel
# executor runs on the same simulated register file!
actual_source = c605_ns['actual']['source']
actual_source = actual_source.replace('uint32_t value=*(volatile uint32_t *)(base+off);',
                                      'uint32_t value=readReg(base,off);')
actual_source = actual_source.replace('*(volatile uint32_t *)(base+off)=value;',
                                      'writeReg(base,off,value);')
actual_source = actual_source.replace('*(volatile uint64_t *)(gic+kSweetAppsGICRoute)=0;',
                                      'writeReg(gic,kSweetAppsGICRoute,0);writeReg(gic,kSweetAppsGICRoute+4,0);')

# Make pump() drain multi-hop workloop events (channel workloop -> SweetMDSS workloop)
patched_prelude = c605_ns['prelude'].replace(
    'int getResources(){return 0;}IOMemoryMap*mapDeviceMemoryWithIndex(unsigned i){',
    'virtual int getResources(){return 0;}virtual IOMemoryMap*mapDeviceMemoryWithIndex(unsigned i){',
).replace(
    'static void pump(){auto list=queued;queued.clear();for(auto*e:list)if(e->loop&&e->enabled){std::lock_guard<std::recursive_mutex> l(e->loop->gate);e->action(e->owner,e,1);}}',
    'static void pump(){for(unsigned pass=0;pass<8&&!queued.empty();++pass){auto list=queued;queued.clear();for(auto*e:list)if(e->loop&&e->enabled){std::lock_guard<std::recursive_mutex> l(e->loop->gate);e->action(e->owner,e,1);}}}',
)
assert 'virtual IOMemoryMap*mapDeviceMemoryWithIndex' in patched_prelude

# Inject optional delegation flags into Harness() right before make(n) and displayMake(d, r)
# and use real SM8150 display BCM VCDs (CN0=5, MM1=4, MM0=4, SH0=1, MC0=0, ACV=11).
patched_helpers = c605_ns['helpers'].replace(
    'const unsigned widths[]={4,32,32,16,4,0},vcds[]={0,2,1,2,0,11};',
    'const unsigned widths[]={4,32,32,16,4,0},vcds[]={5,4,4,1,0,11};',
).replace(
    'n=nub();r=make(n);d=displayNub();m=displayMake(d,r);',
    'n=nub();if(gDelegateRpmh){uint32_t _one=1;OSData*_dd=OSData::withBytes(&_one,4);n->setProperty("sweet,rpmh-executor-delegated",_dd);_dd->release();}'
    'r=make(n);d=displayNub();if(gDelegateMdss){uint32_t _one=1;OSData*_md=OSData::withBytes(&_one,4);d->setProperty("sweet,display-noc-delegated",_md);_md->release();}'
    'm=displayMake(d,r);',
)
assert 'gDelegateMdss' in patched_helpers and 'gDelegateRpmh' in patched_helpers

# Support optional delegation flags on displayNub() and nub() in Harness
patched_base_header = base_cpp_header

c613_glue = r'''

struct RscTestNub : IOService {
 struct Range { uint64_t pa; size_t len; bool present; };
 Range ranges[5] = {};
 unsigned rangeCount = 0;
 void free() override {
  for (auto &kv : properties) if (kv.second) kv.second->release();
  properties.clear();
  IOService::free();
 }
 int getResources() override { return 0; }
 IOMemoryMap *mapDeviceMemoryWithIndex(unsigned i) override {
  if (i >= rangeCount || !ranges[i].present) return nullptr;
  auto *m = new IOMemoryMap(i);
  m->customPA = ranges[i].pa; m->customSize = ranges[i].len;
  return m;
 }
};

static void setU32(IOService *s, const char *k, uint32_t v) {
 OSData *d = OSData::withBytes(&v, 4); assert(d); s->setProperty(k, d); d->release();
}
static void setStrData(IOService *s, const char *k, const char *str) {
 OSData *d = OSData::withBytes(str, (unsigned)strlen(str) + 1); assert(d); s->setProperty(k, d); d->release();
}

static RscTestNub *makeAppsRscNub(bool executor) {
 auto *n = new RscTestNub();
 n->rangeCount = executor ? 4 : 3;
 n->ranges[0] = { 0x18220000ULL, 0x100u, true };
 n->ranges[1] = { 0x18220d00ULL, 0x3000u, true };
 n->ranges[2] = { 0x0c3f000cULL, 8u, true };
 n->ranges[3] = { 0x17a00000ULL, 0x10000u, executor };
 setStrData(n, "compatible", "sweet,rsc-channel");
 setU32(n, "sweet,rsc-abi", 1);
 setU32(n, "sweet,rsc-irq-abi", 1);
 setU32(n, "sweet,rsc-intid", 37);
 if (executor) setU32(n, "sweet,rsc-executor", 1);
 return n;
}

static RscTestNub *makeDispRscNub(bool executor) {
 auto *n = new RscTestNub();
 n->rangeCount = executor ? 4 : 3;
 n->ranges[0] = { 0x0af20000ULL, 0x1c00u, true };
 n->ranges[1] = { 0x0af21c00ULL, 0x3000u, true };
 n->ranges[2] = { 0x0af30000ULL, 0x3fd4u, true };
 n->ranges[3] = { 0x17a00000ULL, 0x10000u, executor };
 setStrData(n, "compatible", "sweet,display-rsc-channel");
 setU32(n, "sweet,rsc-abi", 1);
 setU32(n, "sweet,rsc-role", 1);
 setU32(n, "sweet,rsc-drv-id", 0);
 setU32(n, "sweet,rsc-irq-abi", 1);
 setU32(n, "sweet,rsc-intid", 161);
 if (executor) setU32(n, "sweet,rsc-executor", 1);
 return n;
}

static void seedGicClean() {
 regs[0x17a0ffe8] = 0x30u;   /* GICv3 arch */
 regs[0x17a00004] = 0x1fu;   /* ITLinesNumber=31 -> 1024 IRQs (>161) */
 regs[0x17a00000] = 0x02u;   /* EnableGrp1NS, RWP=0 */
 /* INTID 37 (bit 5 of bank 1: 0x104/0x204/0x304) and INTID 161 (bit 1 of bank 5: 0x114/0x214/0x314) clean */
 regs[0x17a00104] = 0; regs[0x17a00204] = 0; regs[0x17a00304] = 0;
 regs[0x17a00114] = 0; regs[0x17a00214] = 0; regs[0x17a00314] = 0;
}

static void seedAppsRscRegs() {
 regs[0x18220000] = (2u << 16) | 0x1000u;
 regs[0x18220004] = 1u;
 regs[0x1822000cu] = (4u << 27) | (8u << 12) | 0x400u;
 regs[0x18220d00] = 0x00u;
 regs[0x18220d04] = 0x00u;
 regs[0x0c3f000c] = 0xb0000100u;
 regs[0x0c3f0010] = 0x400u;
 regs[0xb0000100u] = 1u;
 regs[0xb0000104u] = 0x0c0330dbu;
 regs[0xb0000100u + 140u] = 0u;
}

static void seedDispRscRegs() {
 regs[0x0af20000] = 0x00010700u;           /* SM8150 display DRV0 silicon id (major=1) */
 regs[0x0af2000cu] = (16u << 27) | 4u;     /* ncpt=16, tcs=4 */
 regs[0x0af20404] = 0u;                    /* seq busy */
 regs[0x0af200d0] = 0u;                    /* err status */
 regs[0x0af30000] = 0u;                    /* wrapper ctrl */
 regs[0x0af30004] = 0x120u;                /* wrapper override */
 regs[0x0af30024] = 0u;                    /* wrapper power */
 regs[0x0af21c00] = 0x0u;                  /* tcs irq enable */
 regs[0x0af21c04] = 0x0u;                  /* tcs irq status */
 for (unsigned t = 0; t < 4; ++t) {
  regs[0x0af21c00 + t * 0x2a0 + 0x18] = 1u;
  regs[0x0af21c00 + t * 0x2a0 + 0x1c] = 0u;
 }
}

static bool isDispRscAddr(uintptr_t addr) {
 return (addr >= 0x0af20000ULL && addr < 0x0af24c00ULL) ||
        (addr >= 0x0af30000ULL && addr < 0x0af33fd4ULL);
}
static unsigned countDispRscWrites() {
 unsigned n = 0;
 for (const auto &op : trace) if (op.write && isDispRscAddr(op.addr)) ++n;
 return n;
}
static unsigned countDispRscReads() {
 unsigned n = 0;
 for (const auto &op : trace) if (!op.write && isDispRscAddr(op.addr)) ++n;
 return n;
}
static long msgIdx(const std::string &needle, size_t start = 0) {
 for (size_t i = start; i < messages.size(); ++i)
  if (messages[i].find(needle) != std::string::npos) return (long)i;
 return -1;
}
static bool hasMsg(const std::string &needle) { return msgIdx(needle) >= 0; }

/* Use real Harness with gDelegateMdss / gDelegateRpmh flags (inherits full DSI/Link/Core setup). */
struct DelegateScope {
 bool oldM, oldR;
 DelegateScope(bool dm, bool dr) : oldM(gDelegateMdss), oldR(gDelegateRpmh) {
  gDelegateMdss = dm; gDelegateRpmh = dr;
 }
 ~DelegateScope() { gDelegateMdss = oldM; gDelegateRpmh = oldR; }
};

static bool dummyLegacyIrq(void *) { return true; }
static uint32_t gFakeSource = 0;
static uint32_t fakeDispSource(void *) { return gFakeSource; }

int main() {
 /* ===== TEST 1: Standalone SweetDispLine unit suite ===== */
 {
  resetRegs(); trace.clear(); seedGicClean();
  const vm_offset_t gic = 0x17a00000ULL;
  assert(!SweetDispLine::geometry(0));
  assert(SweetDispLine::geometry(gic));
  assert(SweetDispLine::claimable(gic));

  /* Geometry refusals */
  regs[0x17a0ffe8] = 0x20u; assert(!SweetDispLine::geometry(gic)); seedGicClean();
  regs[0x17a00004] = 0x04u; /* (4+1)*32=160 <= 161 */ assert(!SweetDispLine::geometry(gic)); seedGicClean();
  regs[0x17a00000] = 0x00u; /* Grp1NS disabled */ assert(!SweetDispLine::geometry(gic)); seedGicClean();

  /* Claimable refusals (already enabled / pending / active) */
  regs[0x17a00114] = 2u; assert(!SweetDispLine::claimable(gic)); seedGicClean();
  regs[0x17a00214] = 2u; assert(!SweetDispLine::claimable(gic)); seedGicClean();
  regs[0x17a00314] = 2u; assert(!SweetDispLine::claimable(gic)); seedGicClean();

  /* Program + RWP retirement + verify */
  regs[0x17a00c28] = 0x0cu; /* wrong trigger before program */
  regs[0x17a004a0] = 0x0000u; /* wrong priority before program */
  regs[0x17a06508] = 0xdeadbeefu;
  assert(SweetDispLine::program(gic) == SweetDispLine::LineReady);
  assert((regs[0x17a00094] & 2u) == 2u);
  assert((regs[0x17a00c28] & 0xcu) == 0u);
  assert((regs[0x17a004a0] & 0xff00u) == 0xa000u);
  assert(regs[0x17a06508] == 0u && regs[0x17a0650c] == 0u);
  /* RWP wait -> timeout -> clear -> ready */
  regs[0x17a00000] |= (1u << 31);
  assert(SweetDispLine::retired(gic, 100, 1000) == SweetDispLine::LineWait);
  assert(SweetDispLine::retired(gic, 1000, 1000) == SweetDispLine::LineBroken);
  regs[0x17a00000] &= ~(1u << 31);
  assert(SweetDispLine::retired(gic, 500, 1000) == SweetDispLine::LineReady);
  assert(SweetDispLine::verify(gic));

  /* Admit: active waits, pending with foreign source refuses, pending with clear source clears */
  regs[0x17a00314] = 2u;
  assert(SweetDispLine::admit(gic, 100, 1000, fakeDispSource, nullptr, nullptr) == SweetDispLine::LineWait);
  regs[0x17a00314] = 0u;
  regs[0x17a00214] = 2u; gFakeSource = 4u;
  assert(SweetDispLine::admit(gic, 100, 1000, fakeDispSource, nullptr, nullptr) == SweetDispLine::LineForeign);
  gFakeSource = 0u; bool cleared = false;
  assert(SweetDispLine::admit(gic, 100, 1000, fakeDispSource, nullptr, &cleared) == SweetDispLine::LineReady);
  assert(cleared && (regs[0x17a00214] & 2u) == 0u);

  /* Unmask / Mask */
  SweetDispLine::unmask(gic); assert((regs[0x17a00114] & 2u) == 2u);
  SweetDispLine::mask(gic);   assert((regs[0x17a00114] & 2u) == 0u);
 }

 /* ===== TEST 2: Display executor start refusals, single-owner door & epoch monotonicity ===== */
 {
  resetRegs(); messages.clear(); trace.clear(); seedGicClean(); seedDispRscRegs();
  /* Missing 4th GIC range -> refused, 0 stores, no door */
  {
   auto *n = makeDispRscNub(true); n->ranges[3].present = false;
   auto *c = new IOQcomRSCChannel();
   assert(!c->start(n));
   assert(c->channelStores() == 0u && countDispRscWrites() == 0u && !sweet_disp_rsc_door());
   assert(hasMsg("detail=window-absent"));
   c->release(); n->release();
  }
  /* Already-live INTID 161 -> refused, 0 stores, no door */
  {
   resetRegs(); messages.clear(); seedGicClean(); seedDispRscRegs();
   regs[0x17a00114] = 2u;
   auto *n = makeDispRscNub(true);
   auto *c = new IOQcomRSCChannel();
   assert(!c->start(n));
   assert(c->channelStores() == 0u && !sweet_disp_rsc_door());
   assert(hasMsg("detail=line-already-live"));
   c->release(); n->release();
  }
  /* Valid start -> epoch 1, second executor refused, legacy INTID 161 claim refused, restart bumps epoch to 2 */
  {
   resetRegs(); messages.clear(); trace.clear(); seedGicClean(); seedDispRscRegs();
   auto *n1 = makeDispRscNub(true);
   auto *c1 = new IOQcomRSCChannel();
   assert(c1->start(n1));
   assert(c1->channelIsExecutor() && c1->channelReads() == 0u && c1->channelStores() == 0u);
   assert(countDispRscReads() == 0u && countDispRscWrites() == 0u);
   const SweetDispRscDoor *d1 = sweet_disp_rsc_door();
   assert(d1 && d1->executor && d1->epoch == 1u && sweet_disp_rsc_door_epoch() == 1u);
   assert(hasMsg("SWEET DISP DOOR: phase=publish result=0 owner=IOQcomRSCChannel intid=161 mode=executor epoch=1 stores=0 irqs=0"));
   assert(hasMsg("SWEET DISP RSC: phase=executor result=0 channel=display drv=0 owner=IOQcomRSCChannel intid=161 epoch=1 windows=4 ranges=4 stores=0 writes-at-start=0 workloop=own"));
   assert(hasMsg("SWEET DISP RSC: phase=start result=0 channel=display drv=0 windows=4 ranges=4 reads=0 writes=0 irq=161 lease=required submit=not-ready executor=channel"));

   /* Second display executor refused */
   auto *n2 = makeDispRscNub(true);
   auto *c2 = new IOQcomRSCChannel();
   assert(!c2->start(n2));
   assert(c2->channelStores() == 0u && hasMsg("detail=disp-door-taken"));
   c2->release(); n2->release();

   /* Legacy INTID 161 claim refused while channel owns INTID 161 */
   int dummyCtx = 0;
   assert(!sweet_disp_rsc_irq_claim_legacy(&dummyCtx, dummyLegacyIrq));

   /* Stop withdraws door cleanly; late INTID 161 ignored; restart bumps epoch to 2 */
   c1->stop(n1);
   assert(sweet_disp_rsc_door() == nullptr && sweet_disp_rsc_door_epoch() == 0u);
   assert(sweet_mdss_noc_irq(161)); /* safe no-op after withdrawal */
   c1->release(); n1->release();

   auto *n3 = makeDispRscNub(true);
   auto *c3 = new IOQcomRSCChannel();
   assert(c3->start(n3));
   assert(sweet_disp_rsc_door_epoch() == 2u);
   c3->stop(n3); c3->release(); n3->release();
  }
 }

 /* ===== TEST 3: Full E2E delegated boot (Apps executor + Display executor + RealClockStack + SweetMDSS) ===== */
 {
  resetRegs(); messages.clear(); trace.clear(); offPLLs = 2;
  seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();

  RealClockStack cs; cs.start();

  auto *anub = makeAppsRscNub(true);
  auto *apps = new IOQcomRSCChannel();
  assert(apps->start(anub));
  assert(apps->channelIsExecutor() && apps->channelIntid() == 37u);

  auto *dnub = makeDispRscNub(true);
  auto *disp = new IOQcomRSCChannel();
  assert(disp->start(dnub));
  assert(disp->channelIsExecutor() && disp->channelIntid() == 161u);
  const uint32_t expectedEpoch = sweet_disp_rsc_door_epoch();
  assert(expectedEpoch >= 3u); /* 1 & 2 used in Test 2 -> strictly monotonic! */

  {
   DelegateScope ds(true, true);
   Harness h;
   initNaturalRegs();
   seedGicClean();
   seedAppsRscRegs();
   seedDispRscRegs();

   /* SweetMDSS must NOT map display RSC/TCS/wrapper or claim INTID 161! */
   assert(h.m->fNoCDelegated);
   assert(h.m->fMaps[13] == nullptr && h.m->fMaps[14] == nullptr && h.m->fMaps[15] == nullptr);
   assert(h.m->fNoCRSC == 0 && h.m->fNoCTCSBase == 0 && h.m->fNoCWrapper == 0);
   assert(!h.m->fNoCIRQClaimed && h.m->fNoCIRQEntries == 0u);
   assert(disp->fLoop != nullptr && disp->fLoop != h.m->fLoop);
   assert(disp->channelReads() == 0u && disp->channelStores() == 0u);

   h.begin();
   bool sawHeld = false;
   for (unsigned n = 0; n < 2000; ++n) {
    if (h.m->fNoCClockToken) {
     SweetClockLease st{};
     if (h.m->localClockStatus(h.m->fNoCClockToken, &st) == kIOReturnSuccess && st.state == SweetClockHeld) {
      sawHeld = true;
      break;
     }
    }
    assert(disp->channelReads() == 0u && disp->channelStores() == 0u);
    if (h.m->fNoCClockToken && h.m->clockBusy()) {
     fakeTicks += 100000;
     std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
     SweetMDSS::clockTimerAction(h.m, h.m->fClockTimer);
     continue;
    }
    h.step();
   }
   assert(sawHeld && h.m->fRscClockBinding > 0 && h.m->fNoCClockToken > kSweetClockLeaseTokenBase);
   assert(disp->channelReads() == 0u && disp->channelStores() == 0u);

   /* Complete full natural takeover through display IOQcomRSCChannel! */
   h.finish();
   assert(h.m->fScanoutState == SweetScanoutActive && sourceWritten());

   /* Ownership & counters verification */
   assert(h.m->fNoCInstalled && h.m->fNoCDelegatedEpoch == expectedEpoch);
   assert(h.m->fNoCIRQEntries == 0u);          /* SweetMDSS NEVER took INTID 161 */
   assert(h.m->fMaps[13] == nullptr && h.m->fMaps[14] == nullptr && h.m->fMaps[15] == nullptr);
   assert(disp->channelStores() > 0u);         /* Display channel performed ALL RSC/TCS/wrapper stores */
   assert(sweet_disp_rsc_door_stores() == disp->channelStores());
   assert(sweet_disp_rsc_door_irqs() >= 4u);   /* Display channel took ALL INTID 161 completions */
   assert(apps->channelStores() > 0u);         /* Apps channel ran independently on INTID 37 */
   assert(sweet_apps_door() && sweet_apps_door()->irqs(sweet_apps_door()->context) >= 1u);
   assert(h.r->fIRQEntries == 0u);             /* SweetRPMh also delegated to apps channel */

   /* Order & absence verification */
   long idxDoorPub   = msgIdx("SWEET DISP DOOR: phase=publish result=0 owner=IOQcomRSCChannel intid=161 mode=executor ");
   long idxDispExec  = msgIdx("SWEET DISP RSC: phase=executor result=0 channel=display drv=0 owner=IOQcomRSCChannel intid=161 ");
   long idxDispStart = msgIdx("SWEET DISP RSC: phase=start result=0 channel=display drv=0 windows=4 ranges=4 reads=0 writes=0 irq=161 lease=required submit=not-ready executor=channel");
   long idxMdssDel   = msgIdx("SWEET MDSS NOC: disp-exec=delegated maps=none;");
   long idxRscHeld   = msgIdx("SWEET MDSS CLOCK: token=65538 state=2 mask=0x381");
   long idxInstall   = msgIdx("SWEET DISP RSC: phase=install result=0 channel=display drv=0 ");
   long idxDelegate  = msgIdx("SWEET MDSS NOC: phase=delegate result=0 owner=IOQcomRSCChannel ");
   long idxDispObs   = msgIdx("SWEET DISP RSC: phase=observe result=0 channel=display drv=0 irq=161 owner=IOQcomRSCChannel ");
   long idxLine      = msgIdx("SWEET DISP RSC: phase=line result=0 channel=display drv=0 intid=161 ");
   long idxActiveOwn = msgIdx("SWEET MDSS NOC: active-exec=delegated ");
   long idxFirstComp = msgIdx("SWEET MDSS NOC IRQ: fresh ACTIVE completion ");
   long idxTcsOk     = msgIdx("SWEET MDSS RSC: TCS_USE_OK returned;");
   long idxNoCAck    = msgIdx("SWEET MDSS NOC: token=1 state=2 ACK mask=0x3e;");
   assert(idxDoorPub >= 0 && idxDispExec > idxDoorPub && idxDispStart > idxDispExec);
   assert(idxMdssDel >= 0 && idxRscHeld > idxMdssDel);
   assert(idxInstall > idxRscHeld && idxDelegate > idxInstall);
   assert(idxDispObs > idxDelegate && idxLine > idxDispObs);
   assert(idxActiveOwn > idxLine && idxFirstComp == idxActiveOwn + 1);
   assert(idxTcsOk > idxFirstComp && idxNoCAck > idxTcsOk);
   /* No legacy INTID 161 config or module ownership row allowed! */
   assert(!hasMsg("SWEET MDSS NOC IRQ: INTID161 configured"));
   assert(!hasMsg("active-exec=module"));
   assert(messages[(size_t)idxFirstComp].find("entries=0; cleanup pending") != std::string::npos);

   /* Mid-flight clock lease loss check: directly validate every display door entry rejects revoked/forged lease with 0 MMIO */
   trace.clear();
   uint32_t outv = 0;
   assert(sweet_disp_rsc_door_read(h.m->fRscClockBinding, 1ULL, kSweetDispRscWindowDrv, 0, &outv) == kIOReturnNotPermitted);
   assert(sweet_disp_rsc_door_write(h.m->fRscClockBinding, 1ULL, kSweetDispRscWindowWrapper, 0, 1) == kIOReturnNotPermitted);
   assert(sweet_disp_rsc_door_prepare_line(h.m->fRscClockBinding, 1ULL) == kIOReturnNotPermitted);
   assert(sweet_disp_rsc_door_admit_trigger(h.m->fRscClockBinding, 1ULL) == kIOReturnNotPermitted);
   assert(sweet_disp_rsc_door_arm_trigger(h.m->fRscClockBinding, 1ULL, 0x540, (1u << 16) | (1u << 24)) == kIOReturnNotPermitted);
   assert(countDispRscReads() == 0u && countDispRscWrites() == 0u);

   if (getenv("MH2LM_C613_DUMP")) {
    for (auto &line : messages) {
     if (line.find("SWEET DISP DOOR:") != std::string::npos ||
         line.find("SWEET DISP RSC:") != std::string::npos ||
         line.find("SWEET MDSS NOC:") != std::string::npos ||
         line.find("SWEET MDSS NOC IRQ:") != std::string::npos ||
         line.find("SWEET MDSS RSC: channel-observe") != std::string::npos) {
      printf("C613_ROW:%s", line.c_str());
     }
    }
   }
  }

  disp->stop(dnub); disp->release(); dnub->release();
  apps->stop(anub); apps->release(); anub->release();
  cs.stop();
 }

 /* ===== TEST 4: Handoff failure paths (read-only channel / absent channel / mid-flight withdrawal) ===== */
 /* 4a: Delegated SweetMDSS with ONLY read-only display channel -> immediate kIOReturnUnsupported, 0 writes */
 {
  resetRegs(); messages.clear(); trace.clear(); offPLLs = 2;
  seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
  RealClockStack cs; cs.start();
  auto *anub = makeAppsRscNub(true);
  auto *apps = new IOQcomRSCChannel();
  assert(apps->start(anub));
  auto *dnub = makeDispRscNub(false); /* READ-ONLY! */
  auto *disp = new IOQcomRSCChannel();
  assert(disp->start(dnub));
  assert(!disp->channelIsExecutor());

  {
   DelegateScope ds(true, true);
   Harness h;
   initNaturalRegs(); seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
   h.begin();
   for (unsigned j = 0; j < 2000 && !h.m->fNoCFault && h.m->fScanoutState != SweetScanoutFailed; ++j) h.step();
   assert(h.m->fNoCFault);
   assert(hasMsg("detail=channel-read-only"));
   assert(countDispRscWrites() == 0u && disp->channelStores() == 0u);
  }
  disp->stop(dnub); disp->release(); dnub->release();
  apps->stop(anub); apps->release(); anub->release();
  cs.stop();
 }

 /* 4b: Delegated SweetMDSS with NO display channel -> clean timeout, 0 writes, zero crash */
 {
  resetRegs(); messages.clear(); trace.clear(); offPLLs = 2;
  seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
  RealClockStack cs; cs.start();
  auto *anub = makeAppsRscNub(true);
  auto *apps = new IOQcomRSCChannel();
  assert(apps->start(anub));

  {
   DelegateScope ds(true, true);
   Harness h;
   initNaturalRegs(); seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
   h.begin();
   for (unsigned j = 0; j < 20000 && !h.m->fNoCFault && h.m->fScanoutState != SweetScanoutFailed; ++j) {
    fakeTicks += 1000000; /* 1 ms/tick -> crosses 1.5 s deadline cleanly */
    h.step();
   }
   assert(h.m->fNoCFault);
   assert(hasMsg("delegated display channel has not published yet; no fallback"));
   assert(countDispRscWrites() == 0u);
  }
  apps->stop(anub); apps->release(); anub->release();
  cs.stop();
 }

 /* 4c: Mid-flight channel stop/withdrawal + late INTID 161 drain -> zero extra MMIO, clean fault, zero leaks */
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
   /* Step until display channel is installed and first ACTIVE group is armed/executing */
   bool armed = false;
   for (unsigned j = 0; j < 2000; ++j) {
    h.step(true, false); /* hold data completion so we catch it in flight */
    if (h.m->fNoCInstalled && h.m->fNoCExecuting && !h.m->fNoCOps) {
     armed = true;
     break;
    }
   }
   assert(armed && disp->channelStores() > 0u);

   /* Withdraw the display channel mid-flight! */
   disp->stop(dnub);
   assert(sweet_disp_rsc_door() == nullptr);
   assert((regs[0x17a00114] & 2u) == 0u); /* INTID 161 masked on stop */
   trace.clear();
   /* Late INTID 161 arrives after stop: must be safely ignored with 0 MMIO */
   assert(sweet_mdss_noc_irq(161));
   pump();
   assert(countDispRscReads() == 0u && countDispRscWrites() == 0u);

   /* Next SweetMDSS timer tick detects lost door/epoch and faults cleanly with 0 display RSC writes */
   for (unsigned j = 0; j < 64 && !h.m->fNoCFault; ++j) h.step(true, true);
   assert(h.m->fNoCFault);
   assert(countDispRscWrites() == 0u);
  }

  disp->release(); dnub->release();
  apps->stop(anub); apps->release(); anub->release();
  cs.stop();
 }

 /* 4d: Mid-flight channel stop + immediate restart (epoch mismatch) -> noCAdmission catches epoch drift with 0 reads/writes */
 {
  resetRegs(); messages.clear(); trace.clear(); offPLLs = 2;
  seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
  RealClockStack cs; cs.start();
  auto *anub = makeAppsRscNub(true);
  auto *apps = new IOQcomRSCChannel();
  assert(apps->start(anub));
  auto *dnub1 = makeDispRscNub(true);
  auto *disp1 = new IOQcomRSCChannel();
  assert(disp1->start(dnub1));
  const uint32_t oldEpoch = sweet_disp_rsc_door_epoch();

  IOQcomRSCChannel *disp2 = nullptr;
  RscTestNub *dnub2 = nullptr;
  {
   DelegateScope ds(true, true);
   Harness h;
   initNaturalRegs(); seedGicClean(); seedAppsRscRegs(); seedDispRscRegs();
   h.begin();
   bool armed = false;
   for (unsigned j = 0; j < 2000; ++j) {
    h.step(true, false);
    if (h.m->fNoCInstalled && h.m->fNoCExecuting && !h.m->fNoCOps) {
     armed = true;
     break;
    }
   }
   assert(armed && h.m->fNoCDelegatedEpoch == oldEpoch);

   /* Stop old channel and immediately start a replacement channel (epoch = oldEpoch + 1). */
   disp1->stop(dnub1);
   dnub2 = makeDispRscNub(true);
   disp2 = new IOQcomRSCChannel();
   assert(disp2->start(dnub2));
   assert(sweet_disp_rsc_door_epoch() == oldEpoch + 1u);

   trace.clear();
   for (unsigned j = 0; j < 64 && !h.m->fNoCFault; ++j) h.step(true, true);
   assert(h.m->fNoCFault);
   assert(hasMsg("gate=disp-door-owner"));
   assert(countDispRscReads() == 0u && countDispRscWrites() == 0u);
  }

  disp2->stop(dnub2); disp2->release(); dnub2->release();
  disp1->release(); dnub1->release();
  apps->stop(anub); apps->release(); anub->release();
  cs.stop();
 }

 assert(!live && !liveMaps);
 printf("PASS: C6-13 display RSC executor handoff (IOQcomRSCChannel sole writer & INTID 161 owner, monotonic epoch, SweetMDSS maps=none/stores-here=0/irq-handlers-here=0, strict clock-lease gate, failure/withdrawal/late-IRQ safe, apps channel independent)\n");
 return 0;
}
'''

full_cpp = (
    patched_prelude + '\n'
    + c605_ns['actual']['DSI_MEMORY_FIXTURE'] + '\n'
    + c605_ns['actual']['pool_fixture'] + '\n'
    + c605_ns['actual']['header'] + '\n'
    + actual_source + '\n'
    + c605_ns['clock_header'] + '\n'
    + c605_ns['disp_header'] + '\n'
    + c605_ns['clock_source'] + '\n'
    + c605_ns['disp_source'] + '\n'
    + db_header + '\n'
    + rsc_header + '\n'
    + db_source + '\n'
    + rsc_source + '\n'
    + 'static bool gDelegateMdss = false;\nstatic bool gDelegateRpmh = false;\n'
    + patched_helpers + '\n'
    + patched_base_header + '\n'
    + c613_glue
)

with tempfile.TemporaryDirectory(prefix='mh2lm-c613-') as temp:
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
