#!/usr/bin/env python3
"""C6-11 end-to-end host test: read-only display RSC IOQcomRSCChannel instance
(DRV0, 0x0af20000/0x0af21c00/0x0af30000, INTID 161 described-not-armed),
independent from the apps RSC channel (DRV2, 0x18220000, INTID 37), with strict
IOQcomClockProvider lease-gating (zero MMIO without live lease), layout/window
refusals, zero writes, and full SweetMDSS display NoC coexistence.

Compiles the real IOQcomRSCChannel, SweetDispRscDoor, SweetAppsDoor,
SweetAppsLine, SweetRSCDatabase, IOQcomClockProvider, IOQcomDispCC,
SweetClockLeaseDoor, SweetDispBranchDoor, SweetDispPllDoor, SweetDispRcgDoor,
SweetDispDomainDoor, SweetRPMh, and SweetMDSS together under ASan/UBSan.

Usage: test-mh2lm-disp-rsc-channel.py EXTRACTED_XNU
"""
from pathlib import Path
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
mdss_cpp_raw = (arm / 'SweetMDSS.cpp').read_text()
mdss_noc_raw = (arm / 'SweetMDSSNoC.inc').read_text()
kct_raw = (xnu / 'iokit/KernelConfigTables.cpp').read_text()
files_arm64_raw = (xnu / 'iokit/conf/files.arm64').read_text()

# ---- Static architectural & ownership assertions ----
assert rsc_cpp_raw.count('*(volatile uint32_t *)') == 2
assert rsc_cpp_raw.count('observed=*(volatile uint32_t *)(w.base+offset);') == 1
assert rsc_cpp_raw.count('*(volatile uint32_t *)(w.base+offset)=value;') == 1
assert '*(volatile uint32_t *)' not in disp_door_cpp_raw
assert 'iokit/Kernel/arm/SweetDispRscDoor.cpp' in files_arm64_raw
assert "'IONameMatch'     = 'sweet,display-rsc-channel';" in kct_raw
for sym in (
    'kIOQcomRscRoleDisplay = 1u',
    'kIOQcomRscDisplayDrvId = 0u',
    'kIOQcomRscDisplayIntid = 161u',
    'observeDisplayWithLease(',
):
    assert sym in rsc_h_raw, f'missing {sym} in IOQcomRSC.h'
for sym in (
    '0x0af20000ULL',
    '0x0af21c00ULL',
    '0x0af30000ULL',
    'sweet_clock_lease_door_validate(bindingID,leaseToken,&leaseGen)',
    'detail=display-query-unsupported',
    'detail=bad-layout',
    'SWEET DISP RSC: phase=start result=0 channel=display',
    'SWEET DISP RSC: phase=identity channel=display',
    'SWEET DISP RSC: phase=observe result=0 channel=display',
):
    assert sym in rsc_cpp_raw, f'missing {sym} in IOQcomRSC.cpp'
for sym in (
    'sweet_disp_rsc_door_observe(fRscClockBinding,fNoCClockToken,&obs)',
    'SWEET MDSS RSC: channel-observe result=0 owner=%s drv=%u irq=%u',
):
    assert sym in mdss_noc_raw, f'missing {sym} in SweetMDSSNoC.inc'

# Verify mk-mh2lm-mdss-adt.py --display-rsc-channel ADT derivation & guard
sys.path.insert(0, str(root / 'tools'))
import adt as adt_mod
import importlib.util
spec = importlib.util.spec_from_file_location('mk_adt', root / 'tools/mk-mh2lm-mdss-adt.py')
mk_adt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk_adt)

# Build a minimal valid MH2LM ADT blob to test derive(..., display_rsc_channel=True)
base_root = adt_mod.Node()
base_root.props = [('name', 0, b'device-tree\0'), ('compatible', 0, b'lge,mh2lm\0')]
base_arm = adt_mod.Node()
base_arm.props = [('name', 0, b'arm-io\0'),
                  ('ranges', 0, struct.pack('<QQQ', 0, mk_adt.SOC_BASE, 0x100000000 - mk_adt.SOC_BASE))]
base_gic = adt_mod.Node()
base_gic.props = [('name', 0, b'gic\0'), ('compatible', 0, b'arm,gic-v3\0'),
                  ('AAPL,phandle', 0, struct.pack('<I', 7)),
                  ('reg', 0, struct.pack('<QQQQ', 0x16a00000, 0x10000, 0x16a60000, 0x100000))]
base_arm.children.append(base_gic)
base_root.children.append(base_arm)
base_blob = adt_mod.serialize(base_root)

try:
    mk_adt.derive(base_blob, display_rsc_channel=True)
    raise AssertionError('--display-rsc-channel without --display-noc should fail')
except ValueError as exc:
    assert '--display-rsc-channel needs --display-noc' in str(exc)

derived = mk_adt.derive(base_blob, display_noc=True, rsc_channel=True, display_rsc_channel=True)
d_root, d_end = adt_mod.parse(derived)
assert d_end == len(derived)
d_arm = next(n for n in d_root.children if n.name == 'arm-io')
d_apps = [n for n in d_arm.children if n.name == 'rsc-channel']
d_disp = [n for n in d_arm.children if n.name == 'display-rsc-channel']
assert len(d_apps) == 1 and len(d_disp) == 1
dp = dict((k, v) for k, f, v in d_disp[0].props)
assert dp['compatible'] == b'sweet,display-rsc-channel\0'
assert dp['sweet,rsc-abi'] == struct.pack('<I', 1)
assert dp['sweet,rsc-role'] == struct.pack('<I', 1)
assert dp['sweet,rsc-drv-id'] == struct.pack('<I', 0)
assert dp['sweet,rsc-irq-abi'] == struct.pack('<I', 1)
assert dp['sweet,rsc-intid'] == struct.pack('<I', 161)
assert len(dp['reg']) == 3 * 16
for idx, (exp_pa, exp_sz) in enumerate(mk_adt.NOC_WINDOWS):
    off, sz = struct.unpack_from('<QQ', dp['reg'], idx * 16)
    assert off + mk_adt.SOC_BASE == exp_pa and sz == exp_sz

# ---- Build full end-to-end ASan/UBSan test reusing C6-06 RealClockStack + SweetMDSS ----
here = Path(__file__).resolve().parent
c605_script = here / 'test-mh2lm-dispcc-mdp-lease-binding.py'
c605_ns = {'__file__': str(c605_script), '__name__': 'c611_base'}
exec(compile(c605_script.read_text().rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0],
             str(c605_script), 'exec'), c605_ns)

base_cpp_header = c605_ns['tests'].split('int main(){', 1)[0]

# Prepare IOQcomRSCChannel + SweetRSCDatabase sources for the same translation unit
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

# Add IOMemoryDescriptor + custom-window nub helpers for IOQcomRSCChannel
rsc_fixture_glue = r'''
struct RscTestNub : IOService {
 struct Range { uintptr_t pa; size_t len; bool present; };
 std::vector<Range> ranges;
 int getResources() override { return 0; }
 IOMemoryMap *mapDeviceMemoryWithIndex(unsigned i) override {
  if (i>=ranges.size() || !ranges[i].present) return nullptr;
  auto *m=new IOMemoryMap(i);
  m->customPA=ranges[i].pa;
  m->customSize=ranges[i].len;
  return m;
 }
 void free() override {
  for (auto &p : properties) p.second->release();
  properties.clear();
  IOService::free();
 }
};

static void setU32(IOService *s, const char *k, uint32_t v) {
 OSData *d=OSData::withBytes(&v,4); assert(d); s->setProperty(k,d); d->release();
}
static void setStrData(IOService *s, const char *k, const char *str) {
 OSData *d=OSData::withBytes(str,(unsigned)strlen(str)+1); assert(d); s->setProperty(k,d); d->release();
}

static RscTestNub *makeAppsRscNub() {
 auto *n=new RscTestNub;
 n->ranges={{0x18220000,0x100,true},
            {0x18220d00,0x3000,true},
            {0x0c3f000c,8,true}};
 setStrData(n,"compatible","sweet,rsc-channel");
 setU32(n,"sweet,rsc-abi",1);
 setU32(n,"sweet,rsc-irq-abi",1);
 setU32(n,"sweet,rsc-intid",37);
 return n;
}

static RscTestNub *makeDispRscNub() {
 auto *n=new RscTestNub;
 n->ranges={{0x0af20000,0x1c00,true},
            {0x0af21c00,0x3000,true},
            {0x0af30000,0x3fd4,true}};
 setStrData(n,"compatible","sweet,display-rsc-channel");
 setU32(n,"sweet,rsc-abi",1);
 setU32(n,"sweet,rsc-role",1);
 setU32(n,"sweet,rsc-drv-id",0);
 setU32(n,"sweet,rsc-irq-abi",1);
 setU32(n,"sweet,rsc-intid",161);
 return n;
}

static void seedAppsRscRegs() {
 uintptr_t dbPA=0xb0000100u;
 regs[0x18220000]=(1u<<16)|0x0700u;
 regs[0x18220004]=0x04010100u;
 regs[0x1822000cu]=(16u<<27)|(8u<<12);
 regs[0x18220d00]=0x01u;
 regs[0x18220d04]=0x00u;
 regs[0x0c3f000c]=dbPA;
 regs[0x0c3f0010]=0x400u;
 regs[dbPA]=1;
 regs[dbPA+4]=0x0c0330dbu;
 regs[dbPA+140]=0;
}

static void seedDispRscRegs() {
 regs[0x0af20000]=0x00020000u;          /* id: major 2 */
 regs[0x0af2000cu]=(16u<<27)|4u;        /* ncpt=16, tcs=4 */
 regs[0x0af20404]=0u;                   /* seqBusy=0 */
 regs[0x0af200d0]=0u;                   /* errStatus=0 */
 regs[0x0af30000]=0u;                   /* wrapper ctrl=0 */
 regs[0x0af30004]=0x120u;               /* wrapper override=0x120 (LG G8X observed) */
 regs[0x0af30024]=0u;                   /* wrapper power=0 (bit 12 clear) */
 regs[0x0af21c00]=0x01u;                /* TCS irqEnable */
 regs[0x0af21c04]=0x00u;                /* TCS irqStatus */
}

static unsigned countDispRscReads() {
 unsigned n=0;
 for (auto &op : trace)
  if (!op.write && op.addr>=0x0af20000u && op.addr<0x0af34000u) ++n;
 return n;
}

static unsigned countDispRscWrites() {
 unsigned n=0;
 for (auto &op : trace)
  if (op.write && op.addr>=0x0af20000u && op.addr<0x0af34000u) ++n;
 return n;
}

static bool hasMsg(const std::string &needle) {
 for (auto &m : messages) if (m.find(needle)!=std::string::npos) return true;
 return false;
}

static long msgIdx(const std::string &needle) {
 for (size_t i=0; i<messages.size(); ++i)
  if (messages[i].find(needle)!=std::string::npos) return (long)i;
 return -1;
}
'''

# Need IOMemoryMap::getVirtualAddress to support customPA==0 when zeroBase is tested
c611_tests = r'''
int main() {
 /* ===== TEST 1: Apps & Display IOQcomRSCChannel coexistence & identity separation ===== */
 {
  resetRegs(); messages.clear();
  seedAppsRscRegs();
  seedDispRscRegs();

  auto *anub=makeAppsRscNub();
  auto *dnub=makeDispRscNub();
  auto *apps=new IOQcomRSCChannel();
  auto *disp=new IOQcomRSCChannel();

  assert(apps->start(anub));
  assert(!apps->channelIsDisplay());
  assert(apps->channelRole()==kIOQcomRscRoleApps);
  assert(apps->channelDrvId()==2u);
  assert(apps->channelIntid()==37u);
  assert(apps->channelReads()==10u);
  assert(apps->channelStores()==0u);
  assert(countDispRscReads()==0u && countDispRscWrites()==0u);

  /* Display channel start() must perform ZERO MMIO reads and ZERO stores. */
  assert(disp->start(dnub));
  assert(disp->channelIsDisplay());
  assert(disp->channelRole()==kIOQcomRscRoleDisplay);
  assert(disp->channelDrvId()==0u);
  assert(disp->channelIntid()==161u);
  assert(disp->channelReads()==0u);
  assert(disp->channelStores()==0u);
  assert(!disp->channelIsExecutor());
  assert(!disp->channelSubmitAllowed());
  assert(countDispRscReads()==0u && countDispRscWrites()==0u);
  assert(sweet_disp_rsc_door()!=nullptr);
  assert(hasMsg("SWEET RSC: phase=start result=0 windows=4 ranges=3 reads=10"));
  assert(hasMsg("SWEET DISP RSC: phase=irq channel=display drv=0 intid=161 detail=described-not-armed"));
  assert(hasMsg("SWEET DISP RSC: phase=map channel=display drv=0 resource=display-drv result=0 length=0x1c00"));
  assert(hasMsg("SWEET DISP RSC: phase=map channel=display drv=0 resource=display-tcs result=0 length=0x3000"));
  assert(hasMsg("SWEET DISP RSC: phase=map channel=display drv=0 resource=display-wrapper result=0 length=0x3fd4"));
  assert(hasMsg("SWEET DISP RSC: phase=start result=0 channel=display drv=0 windows=3 ranges=3 reads=0 writes=0 irq=161 lease=required submit=not-ready executor=absent"));

  /* submit() on display channel refuses with NotReady, clears token, 0 writes. */
  uint64_t tok=0xdeadbeefULL;
  assert(disp->submit(7,0x50000,1,&tok)==kIOReturnNotReady && tok==0);
  assert(hasMsg("SWEET DISP RSC: phase=submit result="));
  assert(countDispRscReads()==0u && countDispRscWrites()==0u);

  /* Second display channel refused (single-owner door). */
  auto *dnub2=makeDispRscNub();
  auto *disp2=new IOQcomRSCChannel();
  assert(!disp2->start(dnub2));
  assert(disp2->channelReads()==0u && disp2->channelStores()==0u);
  assert(hasMsg("detail=disp-door-taken"));
  disp2->release(); dnub2->release();

  /* Clean stop & door withdrawal. */
  disp->stop(dnub); disp->release(); dnub->release();
  assert(sweet_disp_rsc_door()==nullptr);
  SweetDispRscObservation afterStop={};
  assert(sweet_disp_rsc_door_observe(1,65537,&afterStop)==kIOReturnNotReady);
  assert(!strcmp(afterStop.detail,"no-door") && afterStop.writes==0);

  apps->stop(anub); apps->release(); anub->release();
  assert(countDispRscReads()==0u && countDispRscWrites()==0u);
 }

 /* ===== TEST 2: Property / role / DRV-ID / IRQ / executor / query / window refusals ===== */
 {
  auto expectRefuse=[&](auto mutator, const char *needle) {
   resetRegs(); messages.clear(); seedDispRscRegs();
   auto *n=makeDispRscNub();
   mutator(n);
   auto *c=new IOQcomRSCChannel();
   assert(!c->start(n));
   assert(c->channelReads()==0u && c->channelStores()==0u);
   assert(countDispRscReads()==0u && countDispRscWrites()==0u);
   assert(!sweet_disp_rsc_door());
   if (needle) assert(hasMsg(needle));
   c->release(); n->release();
  };

  /* Bad role value */
  expectRefuse([](RscTestNub *n){ setU32(n,"sweet,rsc-role",2); }, "detail=bad-rsc-role");
  /* Bad role length */
  expectRefuse([](RscTestNub *n){
   uint16_t s=1; OSData *d=OSData::withBytes(&s,2); n->setProperty("sweet,rsc-role",d); d->release();
  }, "detail=bad-rsc-role");
  /* Compatible vs role mismatch (display compat + apps role) */
  expectRefuse([](RscTestNub *n){ setU32(n,"sweet,rsc-role",0); }, "detail=role-compatible-mismatch");
  /* Compatible vs role mismatch (apps compat + display role) */
  expectRefuse([](RscTestNub *n){ setStrData(n,"compatible","sweet,rsc-channel"); }, "detail=role-compatible-mismatch");
  /* Wrong DRV ID (apps DRV 2 supplied for display channel) */
  expectRefuse([](RscTestNub *n){ setU32(n,"sweet,rsc-drv-id",2); }, "detail=bad-rsc-drv-id");
  /* Missing DRV ID on display channel */
  expectRefuse([](RscTestNub *n){
   auto it=n->properties.find("sweet,rsc-drv-id");
   if (it!=n->properties.end()) { it->second->release(); n->properties.erase(it); }
  }, "detail=bad-rsc-drv-id");
  /* Bad ABI */
  expectRefuse([](RscTestNub *n){ setU32(n,"sweet,rsc-abi",2); }, "detail=bad-rsc-abi");
  /* Bad executor value refused on display channel */
  expectRefuse([](RscTestNub *n){ setU32(n,"sweet,rsc-executor",2); }, "detail=bad-rsc-executor");
  /* Executor opt-in without 4th GIC range refused on display channel */
  expectRefuse([](RscTestNub *n){ setU32(n,"sweet,rsc-executor",1); }, "detail=window-absent");
  /* Query opt-in refused on display channel */
  expectRefuse([](RscTestNub *n){ setU32(n,"sweet,rsc-query",1); }, "detail=display-query-unsupported");
  /* Wrong INTID (apps 37 or 160) */
  expectRefuse([](RscTestNub *n){ setU32(n,"sweet,rsc-intid",37); }, "detail=bad-rsc-intid");
  expectRefuse([](RscTestNub *n){ setU32(n,"sweet,rsc-intid",160); }, "detail=bad-rsc-intid");
  /* Window refusals across all 3 ranges: absent, wrong PA (including apps PA), short len */
  for (unsigned idx=0; idx<3; ++idx) {
   expectRefuse([idx](RscTestNub *n){ n->ranges[idx].present=false; }, "detail=window-absent");
   expectRefuse([idx](RscTestNub *n){ n->ranges[idx].pa=0x18220000; }, "detail=address-mismatch");
   expectRefuse([idx](RscTestNub *n){ n->ranges[idx].len-=1; }, "detail=length-short");
  }
 }

 /* ===== TEST 3: Strict lease-gating (ZERO MMIO without live IOQcomClockProvider lease) ===== */
 {
  resetRegs(); messages.clear(); offPLLs=2;
  seedDispRscRegs();
  RealClockStack cs; cs.start();

  auto *dnub=makeDispRscNub();
  auto *disp=new IOQcomRSCChannel();
  assert(disp->start(dnub));
  trace.clear();

  SweetDispRscObservation obs={};
  /* 3a: Zero binding & zero token -> refused, 0 MMIO reads, 0 writes */
  assert(sweet_disp_rsc_door_observe(0,0,&obs)==kIOReturnNotPermitted);
  assert(!strcmp(obs.detail,"no-lease") && countDispRscReads()==0u && countDispRscWrites()==0u);

  /* 3b: Forged local token (<= 0x10000) -> refused, 0 MMIO reads */
  assert(sweet_disp_rsc_door_observe(1,1,&obs)==kIOReturnNotPermitted);
  assert(!strcmp(obs.detail,"no-lease") && countDispRscReads()==0u && countDispRscWrites()==0u);
  assert(sweet_disp_rsc_door_observe(1,0x10000ULL,&obs)==kIOReturnNotPermitted);
  assert(!strcmp(obs.detail,"no-lease") && countDispRscReads()==0u && countDispRscWrites()==0u);

  /* 3c: Unbound / fabricated provider-range token -> refused by IOQcomClockProvider, 0 MMIO reads */
  assert(sweet_disp_rsc_door_observe(9,65599ULL,&obs)==kIOReturnNotPermitted);
  assert(!strcmp(obs.detail,"lease-invalid") && countDispRscReads()==0u && countDispRscWrites()==0u);

  /* 3d: Bind real RSC clock group, acquire lease, release it, then try stale token -> 0 MMIO reads */
  static const uint32_t rscLocals[4]={
   kSweetDispClockLocalNonGdscAhb, kSweetDispClockLocalAhb,
   kSweetDispClockLocalRsccAhb, kSweetDispClockLocalRsccVsync
  };
  SweetClockLeaseBindOp bop={};
  assert(sweet_clock_lease_door_bind(dnub,"Test-RSC",kSweetClockLeaseControllerDispCC,
         rscLocals,4,kSweetClockLeaseRscMask,&bop)==kIOReturnSuccess);
  SweetClockLeaseOp lop={};
  assert(sweet_clock_lease_door_acquire(bop.bindingID,"rsc-access",
         kSweetClockLeaseRscMask,false,&lop)==kIOReturnSuccess);
  uint64_t liveToken=lop.token;
  assert(liveToken>kSweetClockLeaseTokenBase);

  /* Release before observing -> expired token must produce 0 MMIO reads */
  SweetClockLeaseOp rop={};
  assert(sweet_clock_lease_door_release(bop.bindingID,liveToken,"rsc-access",false,&rop)==kIOReturnSuccess);
  assert(sweet_disp_rsc_door_observe(bop.bindingID,liveToken,&obs)==kIOReturnNotPermitted);
  assert(!strcmp(obs.detail,"lease-invalid") && countDispRscReads()==0u && countDispRscWrites()==0u);

  /* 3e: Acquire fresh live lease -> observation succeeds with exactly 9 reads and 0 writes */
  assert(sweet_clock_lease_door_acquire(bop.bindingID,"rsc-access",
         kSweetClockLeaseRscMask,false,&lop)==kIOReturnSuccess);
  assert(sweet_disp_rsc_door_observe(bop.bindingID,lop.token,&obs)==kIOReturnSuccess);
  assert(obs.drvId==0u && obs.intid==161u);
  assert(obs.id==0x20000u && obs.major==2u && obs.tcsCount==4u && obs.ncpt==16u);
  assert(obs.wrapperCtrl==0u && obs.wrapperOverride==0x120u && obs.wrapperPower==0u);
  assert(obs.seqBusy==0u && obs.errStatus==0u && obs.irqEnable==1u && obs.irqStatus==0u);
  assert(obs.bindingID==bop.bindingID && obs.leaseToken==lop.token && obs.leaseGeneration>0);
  assert(obs.reads==9u && obs.writes==0u);
  assert(countDispRscReads()==9u && countDispRscWrites()==0u);

  /* 3f: Wrong binding ID paired with live token -> refused, 0 additional reads */
  assert(sweet_disp_rsc_door_observe(bop.bindingID+1,lop.token,&obs)==kIOReturnNotPermitted);
  assert(!strcmp(obs.detail,"lease-invalid") && countDispRscReads()==9u && countDispRscWrites()==0u);

  /* 3g: Withdraw ClockLeaseDoor while token existed -> refused, 0 additional reads */
  uint64_t savedTok=lop.token;
  uint32_t savedBind=bop.bindingID;
  const SweetClockLeaseDoor *savedDoor=sweet_clock_lease_door();
  sweet_clock_lease_door_withdraw(savedDoor);
  assert(sweet_disp_rsc_door_observe(savedBind,savedTok,&obs)==kIOReturnNotPermitted);
  assert(!strcmp(obs.detail,"lease-invalid") && countDispRscReads()==9u && countDispRscWrites()==0u);
  /* Restore door so cs.prov cleanly releases & unbinds handles before cs.stop(). */
  assert(sweet_clock_lease_door_publish(savedDoor));
  assert(sweet_clock_lease_door_release(savedBind,savedTok,"rsc-access",false,&rop)==kIOReturnSuccess);
  sweet_clock_lease_door_unbind(savedBind);

  disp->stop(dnub); disp->release(); dnub->release();
  cs.stop();
 }

 /* ===== TEST 4: Display RSC hardware layout / wrapper / TCS refusals under valid lease ===== */
 {
  resetRegs(); messages.clear(); offPLLs=2;
  RealClockStack cs; cs.start();
  auto *dnub=makeDispRscNub();
  auto *disp=new IOQcomRSCChannel();
  assert(disp->start(dnub));

  static const uint32_t rscLocals[4]={
   kSweetDispClockLocalNonGdscAhb, kSweetDispClockLocalAhb,
   kSweetDispClockLocalRsccAhb, kSweetDispClockLocalRsccVsync
  };
  SweetClockLeaseBindOp bop={};
  assert(sweet_clock_lease_door_bind(dnub,"Layout-RSC",kSweetClockLeaseControllerDispCC,
         rscLocals,4,kSweetClockLeaseRscMask,&bop)==kIOReturnSuccess);
  SweetClockLeaseOp lop={};
  assert(sweet_clock_lease_door_acquire(bop.bindingID,"rsc-access",
         kSweetClockLeaseRscMask,false,&lop)==kIOReturnSuccess);

  auto expectObsFail=[&](auto corrupt, IOReturn wantRc, const char *wantDetail) {
   seedDispRscRegs();
   corrupt();
   trace.clear();
   SweetDispRscObservation obs={};
   IOReturn rc=sweet_disp_rsc_door_observe(bop.bindingID,lop.token,&obs);
   assert(rc==wantRc);
   assert(!strcmp(obs.detail,wantDetail));
   assert(obs.writes==0u && countDispRscWrites()==0u);
  };

  expectObsFail([]{ regs[0x0af20000]=0xffffffffu; }, kIOReturnBadArgument, "bad-layout");
  expectObsFail([]{ regs[0x0af20000]=0x00000000u; }, kIOReturnBadArgument, "bad-layout"); /* major=0 */
  expectObsFail([]{ regs[0x0af20000]=0x00030000u; }, kIOReturnBadArgument, "bad-layout"); /* major=3 */
  expectObsFail([]{ regs[0x0af2000cu]=0xffffffffu; }, kIOReturnBadArgument, "bad-layout");
  expectObsFail([]{ regs[0x0af2000cu]=(16u<<27)|3u; }, kIOReturnBadArgument, "bad-layout"); /* tcs=3 < 4 */
  expectObsFail([]{ regs[0x0af2000cu]=(16u<<27)|19u; }, kIOReturnBadArgument, "bad-layout"); /* tcs=19 > 18 */
  expectObsFail([]{ regs[0x0af2000cu]=(0u<<27)|4u; }, kIOReturnBadArgument, "bad-layout"); /* ncpt=0 */
  expectObsFail([]{ regs[0x0af2000cu]=(17u<<27)|4u; }, kIOReturnBadArgument, "bad-layout"); /* ncpt=17 > 16 */
  expectObsFail([]{ regs[0x0af20404]=0xffffffffu; }, kIOReturnIOError, "bad-drv-status");
  expectObsFail([]{ regs[0x0af200d0]=0xffffffffu; }, kIOReturnIOError, "bad-drv-status");
  expectObsFail([]{ regs[0x0af30000]=0xffffffffu; }, kIOReturnIOError, "bad-wrapper");
  expectObsFail([]{ regs[0x0af30004]=0xffffffffu; }, kIOReturnIOError, "bad-wrapper");
  expectObsFail([]{ regs[0x0af30024]=0xffffffffu; }, kIOReturnIOError, "bad-wrapper");
  expectObsFail([]{ regs[0x0af30024]=(1u<<12); }, kIOReturnIOError, "bad-wrapper"); /* power-off fault */
  expectObsFail([]{ regs[0x0af21c00]=0xffffffffu; }, kIOReturnIOError, "bad-tcs");
  expectObsFail([]{ regs[0x0af21c04]=0xffffffffu; }, kIOReturnIOError, "bad-tcs");

  SweetClockLeaseOp rop={};
  assert(sweet_clock_lease_door_release(bop.bindingID,lop.token,"rsc-access",false,&rop)==kIOReturnSuccess);
  sweet_clock_lease_door_unbind(bop.bindingID);
  disp->stop(dnub); disp->release(); dnub->release();
  cs.stop();
 }

 /* ===== TEST 5: Full E2E with real SweetMDSS + IOQcomClockProvider + IOQcomDispCC + Apps & Display RSC ===== */
 {
  resetRegs(); messages.clear(); trace.clear(); offPLLs=2;
  seedAppsRscRegs();
  seedDispRscRegs();

  RealClockStack cs; cs.start();

  auto *anub=makeAppsRscNub();
  auto *apps=new IOQcomRSCChannel();
  assert(apps->start(anub));

  auto *dnub=makeDispRscNub();
  auto *disp=new IOQcomRSCChannel();
  assert(disp->start(dnub));

  /* Start real SweetMDSS + SweetRPMh via Harness; before RSC lease Held, display channel has 0 reads. */
  {
   Harness h; initNaturalRegs();
   seedAppsRscRegs();
   seedDispRscRegs();
   assert(disp->channelReads()==0u && disp->channelStores()==0u);

   h.begin();
   bool sawHeld=false;
   for (unsigned n=0; n<2000; ++n) {
    if (h.m->fNoCClockToken) {
     SweetClockLease st{};
     if (h.m->localClockStatus(h.m->fNoCClockToken,&st)==kIOReturnSuccess && st.state==SweetClockHeld) {
      sawHeld=true;
      break;
     }
    }
    assert(disp->channelReads()==0u && disp->channelStores()==0u);
    if (h.m->fNoCClockToken && h.m->clockBusy()) {
     fakeTicks+=100000;
     std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
     SweetMDSS::clockTimerAction(h.m,h.m->fClockTimer);
     continue;
    }
    h.step();
   }
   assert(sawHeld && h.m->fRscClockBinding==2u && h.m->fNoCClockToken==65538ULL);
   assert(disp->channelReads()==0u && disp->channelStores()==0u);

   /* Complete full natural takeover: display RSC observe -> enter CLK -> TCS IRQ -> TCS_USE_OK -> NOC ACK -> ScanoutActive! */
   h.finish();
   assert(h.m->fScanoutState==SweetScanoutActive && sourceWritten());

   /* Display channel observed exactly 9 words with 0 stores, strictly after Held and before enter CLK. */
   assert(disp->channelReads()==9u && disp->channelStores()==0u);
   assert(disp->fIdentity.valid && disp->fIdentity.major==2u && disp->fIdentity.tcsCount==4u && disp->fIdentity.ncpt==16u);
   assert(disp->fIdentity.wrapperOverride==0x120u);
   assert(apps->channelReads()==10u && apps->channelStores()==0u);
   assert(apps->channelDrvId()==2u && disp->channelDrvId()==0u);
   assert(apps->channelIntid()==37u && disp->channelIntid()==161u);

   long idxAppsStart=msgIdx("SWEET RSC: phase=start result=0 ");
   long idxDispStart=msgIdx("SWEET DISP RSC: phase=start result=0 channel=display ");
   long idxRscAcquire=msgIdx("SWEET MDSS CLOCK: rsc-lease role=rsc-access op=acquire token=65538 ");
   long idxRscHeld=msgIdx("SWEET MDSS CLOCK: token=65538 state=2 mask=0x381");
   long idxDispId=msgIdx("SWEET DISP RSC: phase=identity channel=display drv=0 binding=2 token=65538 ");
   long idxDispObs=msgIdx("SWEET DISP RSC: phase=observe result=0 channel=display drv=0 irq=161 owner=SweetMDSS ");
   long idxMdssObs=msgIdx("SWEET MDSS RSC: channel-observe result=0 owner=IOQcomRSCChannel drv=0 irq=161 binding=2 token=65538 ");
   long idxEnterClk=msgIdx("SWEET MDSS RSC: enter CLK ");
   long idxNoCIrq=msgIdx("SWEET MDSS NOC IRQ: fresh ACTIVE completion ");
   long idxTcsOk=msgIdx("SWEET MDSS RSC: TCS_USE_OK returned;");
   long idxNoCAck=msgIdx("SWEET MDSS NOC: token=1 state=2 ACK mask=0x3e;");
   assert(idxAppsStart>=0 && idxDispStart>=0);
   assert(idxRscAcquire>=0 && idxRscHeld>idxRscAcquire);
   assert(idxDispStart<idxRscHeld);
   assert(idxRscHeld<idxDispId && idxDispId<idxDispObs && idxDispObs<idxMdssObs);
   assert(idxMdssObs<idxEnterClk && idxEnterClk<idxNoCIrq && idxNoCIrq<idxTcsOk && idxTcsOk<idxNoCAck);

   if (getenv("MH2LM_C611_DUMP")) {
    for (auto &line : messages) {
     if (line.find("SWEET DISP RSC:")!=std::string::npos ||
         line.find("SWEET MDSS RSC: channel-observe")!=std::string::npos) {
      printf("C611_ROW:%s", line.c_str());
     }
    }
   }
  }

  /* Clean teardown with zero leaks. */
  disp->stop(dnub); disp->release(); dnub->release();
  apps->stop(anub); apps->release(); anub->release();
  cs.stop();
 }

 assert(!live && !liveMaps);
 printf("PASS: C6-11 display RSC read-only IOQcomRSCChannel instance (DRV0, INTID 161, 0x0af20000/0x0af21c00/0x0af30000); independent from apps RSC (DRV2, INTID 37), 0 MMIO at start, strict IOQcomClockProvider lease-gating, layout/window refusals, writes=0, and full SweetMDSS NoC completion intact\n");
 return 0;
}
'''

# Make IOService::getResources and mapDeviceMemoryWithIndex virtual in prelude so RscTestNub overrides cleanly
patched_prelude = c605_ns['prelude'].replace(
    'int getResources(){return 0;}IOMemoryMap*mapDeviceMemoryWithIndex(unsigned i){',
    'virtual int getResources(){return 0;}virtual IOMemoryMap*mapDeviceMemoryWithIndex(unsigned i){',
)
assert 'virtual IOMemoryMap*mapDeviceMemoryWithIndex' in patched_prelude

full_cpp = (
    patched_prelude + '\n'
    + c605_ns['actual']['DSI_MEMORY_FIXTURE'] + '\n'
    + c605_ns['actual']['pool_fixture'] + '\n'
    + c605_ns['actual']['header'] + '\n'
    + c605_ns['actual']['source'] + '\n'
    + c605_ns['clock_header'] + '\n'
    + c605_ns['disp_header'] + '\n'
    + c605_ns['clock_source'] + '\n'
    + c605_ns['disp_source'] + '\n'
    + db_header + '\n'
    + rsc_header + '\n'
    + db_source + '\n'
    + rsc_source + '\n'
    + c605_ns['helpers'] + '\n'
    + base_cpp_header + '\n'
    + rsc_fixture_glue + '\n'
    + c611_tests
)

with tempfile.TemporaryDirectory(prefix='mh2lm-c611-') as temp:
    cpp = Path(temp) / 'test.cpp'
    cpp.write_text(full_cpp)
    binary = Path(temp) / 'test'
    # Compile with ASan/UBSan
    subprocess.run(
        [os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
         '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
         str(cpp), '-o', str(binary)],
        check=True,
    )
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '') + ':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=60)
