#!/usr/bin/env python3
"""C6-09b end-to-end host test: single-writer handoff of disp_cc_mdss_mdp_clk_src
(root=1, CMD_RCGR 0x20c8, CFG_RCGR 0x20cc, cc2:0x2, 460 MHz from PLL0 with
HW_CLK_CTRL_MODE) from SweetMDSSCore.inc to IOQcomDispCC via SweetDispRcgDoor.

Compiles the real IOQcomDispCC, SweetDispRcgDoor, SweetDispPllDoor,
SweetDispDomainDoor, SweetDispBranchDoor, and SweetMDSSCore together under
ASan/UBSan.

Usage: test-mh2lm-dispcc-mdp-rcg-handoff.py EXTRACTED_XNU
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

core_inc = (arm / 'SweetMDSSCore.inc').read_text()
disp_h = (arm / 'IOQcomDispCC.h').read_text()
disp_cpp = (arm / 'IOQcomDispCC.cpp').read_text()
rcg_h = (arm / 'SweetDispRcgDoor.h').read_text()

# ---- Static single-writer assertions ----
assert 'dp_wr(dp_dispcc,root' not in core_inc
assert 'dp_rd(dp_dispcc,0x20c8' not in core_inc
assert 'dp_rd(dp_dispcc,0x20cc' not in core_inc
assert 'sweet_disp_rcg_door_step(kSweetDispRcgMdp,kSweetDispRcgStepProgram,' in core_inc
assert 'sweet_disp_rcg_door_step(kSweetDispRcgMdp,kSweetDispRcgStepUpdate,' in core_inc
assert 'sweet_disp_rcg_door_query(kSweetDispRcgMdp,&' in core_inc

assert disp_cpp.count('*(volatile uint32_t *)') == 1
assert disp_cpp.count('*(volatile uint32_t *)((uintptr_t)base+offset)=value;') == 1
assert disp_cpp.count('writeRegister(') == 10
assert 'kSweetDispRcgMdp = 1u' in rcg_h
assert 'kSweetDispRcgMdpCmdOffset = 0x20c8u' in rcg_h
assert 'kSweetDispRcgMdpCfgOffset = 0x20ccu' in rcg_h
assert 'kSweetDispRcgSelPll0Main = 1u' in rcg_h
assert 'kIOQcomDispMdpSrcCfgOffset=kSweetDispRcgMdpCfgOffset,' in disp_h

# ---- Reuse RealDispCC + Harness from test-mh2lm-dispcc-rcg-handoff.py ----
here = Path(__file__).resolve().parent
c609_script = here / 'test-mh2lm-dispcc-rcg-handoff.py'
c609_ns = {'__file__': str(c609_script), '__name__': 'c609b_base'}
exec(compile(c609_script.read_text().rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0],
             str(c609_script), 'exec'), c609_ns)

base_cpp_header = c609_ns['tests'].split('int main(){', 1)[0]
c609b_prelude = c609_ns['prelude'].replace(
    '  if(o==0x22c0){\n'
    '   /* Real SM8150 hardware sets CMD_DIRTY_CFG (0x10) on CFG_RCGR write (0182 finding). */\n'
    '   trace.push_back({true,b+o,v});regs[b+o]=v;regs[b+0x22bc]|=0x10u;\n'
    '   return;\n'
    '  }\n',
    '  if(o==0x22c0){\n'
    '   /* Real SM8150 hardware sets CMD_DIRTY_CFG (0x10) on CFG_RCGR write (0182 finding). */\n'
    '   trace.push_back({true,b+o,v});regs[b+o]=v;regs[b+0x22bc]|=0x10u;\n'
    '   return;\n'
    '  }\n'
    '  if(o==0x20cc){\n'
    '   /* Real SM8150 hardware sets CMD_DIRTY_CFG (0x10) on MDP CFG_RCGR write. */\n'
    '   trace.push_back({true,b+o,v});regs[b+o]=v;regs[b+0x20c8]|=0x10u;\n'
    '   return;\n'
    '  }\n',
    1)
assert 'regs[b+0x20c8]|=0x10u;' in c609b_prelude

c609b_main = r'''
int main(){
 const bool dump=getenv("MH2LM_C609B_DUMP")&&strcmp(getenv("MH2LM_C609B_DUMP"),"1")==0;

 /* ---- 1. 0190-shaped natural boot: GDSC(1) + PLL1(15) + AHB-RCG(17/18) +
  *         MDP-RCG(19/20) + branch7(21) -> SweetScanoutActive + MH2LM_C609B_DUMP=1 ---- */
 {
  messages.clear();trace.clear();offPLLs=2;
  RealDispCC cc;cc.start();
  assert(sweet_disp_rcg_door()!=nullptr);
  assert(cc.disp->registerWrites()==0u);
  size_t pAhb=0, pMdp=0, pReg=0;
  for(size_t i=0;i<messages.size();++i){
   if(messages[i].find("SWEET CLOCK: planID=C6 resource=cc2:0x6 owner=dispcc phase=rcg-handoff result=0 root=0 cmd=0x22bc cfg=0x22c0 target-hz=75000000 writes=0")!=std::string::npos)pAhb=i+1;
   if(messages[i].find("SWEET CLOCK: planID=C6 resource=cc2:0x2 owner=dispcc phase=mdp-rcg-handoff result=0 root=1 cmd=0x20c8 cfg=0x20cc target-hz=460000000 writes=0")!=std::string::npos)pMdp=i+1;
   if(messages[i].find("SWEET CLOCK: planID=C6 resource=dispcc phase=register result=0 controller=cc2:0x0 clocks=2 writes=0")!=std::string::npos)pReg=i+1;
  }
  assert(pAhb>0&&pMdp>pAhb&&pReg>pMdp);

  {
   Harness h;
   /* Exact 0189/0190 arrival register state: PLL0 running (1380 MHz), PLL1 cold,
    * AHB RCG at 0x1, MDP RCG at 0x100107 (345 MHz from PLL0), branch=7 off. */
   regs[bases[1]+0x3000]=0xf822f000u;
   regs[bases[1]+0x1000]=0;regs[bases[1]+0x1004]=0;regs[bases[1]+0x1008]=0;
   regs[bases[1]+0x100c]=1;regs[bases[1]+0x1038]=0;regs[bases[1]+0x1040]=0;
   regs[bases[1]+0x22bc]=0;regs[bases[1]+0x22c0]=1;
   regs[bases[1]+0x20c8]=0;regs[bases[1]+0x20cc]=0x100107u;
   regs[bases[1]+0x4004]=0;regs[bases[1]+0x400c]=1;regs[bases[1]+0x4008]=1;
   dropClockWrite=bases[1]+0x4004;

   h.begin();
   for(unsigned j=0;j<4000&&!h.m->coreReady()&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)h.step();
   assert(h.m->coreReady());
   assert(cc.disp->registerWrites()==20u); /* 1 GDSC + 15 PLL1 + 2 AHB RCG + 2 MDP RCG */
   assert(ahbRcgTraceWrites()==2u&&mdpRcgTraceWrites()==2u);
   assert(h.m->fCoreRootDirectWrites[0]==0u&&h.m->fCoreRootDirectWrites[1]==0u);
   assert(regs[bases[1]+0x20cc]==0x100105u&&(regs[bases[1]+0x20c8]&0x800000f1u)==0u);

   SweetDispRcgQuery rq={};
   assert(cc.disp->queryHandoffRcg(1,&rq)==kIOReturnSuccess);
   assert(rq.readable&&!rq.updatePending&&!rq.rootOff&&rq.rateKnown);
   assert(rq.sel==1u&&rq.div==5u&&rq.mode==0u&&rq.decodedHz==460000000ULL);

   h.finish();
   assert(h.m->fScanoutState==SweetScanoutActive&&sourceWritten());
   assert(cc.disp->registerWrites()==21u); /* +1 branch=7 */
   assert(h.m->fCoreRootDirectWrites[0]==0u&&h.m->fCoreRootDirectWrites[1]==0u&&h.m->fClockDirectWrites[7]==0u);

   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x2 consumer=SweetMDSS phase=mdp-rcg-program result=0 root=1 cfg-off=0x20cc before=0x100107 want=0x100105 sel=1 div=5 hz=460000000 stores=1 writes=19"));
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x2 consumer=SweetMDSS phase=mdp-rcg-update result=0 root=1 cmd-off=0x20c8 before=0x10 want=0x11 stores=1 writes=20"));
   assert(logged("SWEET MDSS CORE: mdp-rcg-handoff root=1 owner=IOQcomDispCC cmd=0 cfg=0x100105 sel=1 div=5 hz=460000000 direct-writes=0 owner-writes=20"));
   assert(logged("SWEET CLOCK: planID=C6 resource=cc2:0x5 consumer=SweetMDSS phase=branch-write result=0 branch=7 cbcr=0x4004 enable=1 before=0 want=0x1 immediate=0 stores=1 writes=21"));

   if(dump){
    for(auto&m:messages){
     if(m.find("phase=mdp-rcg-handoff ")!=std::string::npos||
        m.find("phase=mdp-rcg-program ")!=std::string::npos||
        m.find("phase=mdp-rcg-update ")!=std::string::npos||
        m.find("SWEET MDSS CORE: mdp-rcg-handoff ")!=std::string::npos)
      fputs(m.c_str(),stderr);
    }
   }
   checkLogBudget();
   dropClockWrite=0;
   cc.stop();
  }
  offPLLs=0;
 }

 /* ---- 2. Preserves CFG bits outside 0x10371f + 460MHz/19.2MHz + HW_CLK_CTRL_MODE ---- */
 {
  messages.clear();trace.clear();offPLLs=0;
  RealDispCC cc;cc.start();
  regs[bases[1]+0x0000]=0x80000005u;regs[bases[1]+0x0004]=0x47u;
  regs[bases[1]+0x000c]=7u;regs[bases[1]+0x0038]=1u;regs[bases[1]+0x0040]=0xe000u;
  regs[bases[1]+0x20c8]=0u;regs[bases[1]+0x20cc]=0x5a000107u;

  SweetDispRcgOp op={};
  assert(cc.disp->stepHandoffRcg(1,kSweetDispRcgStepProgram,kSweetDispRcgSelPll0Main,460000000ULL,&op)==kIOReturnSuccess);
  assert(op.stores==1u&&op.before==0x5a000107u&&op.want==0x5a100105u&&regs[bases[1]+0x20cc]==0x5a100105u);
  assert(regs[bases[1]+0x20c8]==0x10u); /* SM8150 CMD_DIRTY_CFG */
  assert(cc.disp->stepHandoffRcg(1,kSweetDispRcgStepUpdate,kSweetDispRcgSelPll0Main,460000000ULL,&op)==kIOReturnSuccess);
  assert(op.stores==1u&&op.before==0x10u&&op.want==0x11u&&cc.disp->registerWrites()==2u);

  /* Switch to verified 19.2 MHz XO point: preserves 0x5a000000 and sets HW_CLK_CTRL_MODE 0x100000 */
  regs[bases[1]+0x20c8]=0u;
  assert(cc.disp->stepHandoffRcg(1,kSweetDispRcgStepProgram,kSweetDispRcgSelXo,19200000ULL,&op)==kIOReturnSuccess);
  assert(op.stores==1u&&op.want==0x5a100000u&&regs[bases[1]+0x20cc]==0x5a100000u);
  SweetDispRcgQuery q={};
  regs[bases[1]+0x20c8]=0u;
  assert(cc.disp->queryHandoffRcg(1,&q)==kIOReturnSuccess&&q.rateKnown&&q.decodedHz==19200000ULL);
  cc.stop();
 }

 /* ---- 3. Owner withdrawn mid-flight right before MDP RCG (root=1) Program,
  *         Update, and Wait -> ZERO direct MDSS fallback writes! ---- */
 for(unsigned stage=0;stage<3;++stage){
  messages.clear();trace.clear();offPLLs=0;
  RealDispCC cc;cc.start();
  {
   Harness h;
   regs[bases[1]+0x20c8]=0u;regs[bases[1]+0x20cc]=0x100107u;
   h.begin();
   unsigned targetPhase=(stage==0)?CoreRoot:((stage==1)?CoreRootUpdate:CoreRootWait);
   for(unsigned j=0;j<4000;++j){
    if(h.m->fCorePhase==targetPhase&&h.m->fCoreRoot==1u)break;
    h.step();
   }
   assert(h.m->fCorePhase==targetPhase&&h.m->fCoreRoot==1u);
   uint64_t writesBefore=cc.disp->registerWrites();
   size_t mdpTraceBefore=mdpRcgTraceWrites();
   cc.disp->withdrawRcgHandoff();
   assert(sweet_disp_rcg_door()==nullptr);
   for(unsigned j=0;j<200&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)h.step();
   assert(h.m->fCorePhase==CoreFault&&h.m->fManagedState==SweetMDSS::ManagedFault);
   assert(cc.disp->registerWrites()==writesBefore);
   assert(mdpRcgTraceWrites()==mdpTraceBefore);
   assert(h.m->fCoreRootDirectWrites[1]==0u);
   assert(!sourceWritten());
   assert(logged("SWEET MDSS CORE: mdp-rcg-handoff root=1 result="+std::to_string(kIOReturnNotReady)));
   cc.stop();
  }
 }

 /* ---- 4. Complete refusal matrix for root=1 (ALL ZERO stores) + CoreRootWait timeout ---- */
 {
  messages.clear();trace.clear();offPLLs=0;
  RealDispCC cc;cc.start();
  regs[bases[1]+0x0000]=0x80000005u;regs[bases[1]+0x0004]=0x47u;
  regs[bases[1]+0x000c]=7u;regs[bases[1]+0x0038]=1u;regs[bases[1]+0x0040]=0xe000u;
  regs[bases[1]+0x20c8]=0u;regs[bases[1]+0x20cc]=0x100107u;

  SweetDispRcgOp op={};
  SweetDispRcgQuery q={};
  /* Unowned roots refused */
  for(uint32_t badRoot:{2u,3u,99u}){
   assert(cc.disp->queryHandoffRcg(badRoot,&q)==kIOReturnNotFound&&strcmp(q.detail,"root-not-owned")==0);
   assert(cc.disp->stepHandoffRcg(badRoot,kSweetDispRcgStepProgram,1u,460000000ULL,&op)==kIOReturnNotFound&&op.stores==0);
  }
  /* Disallowed parent selectors for MDP (including AHB's sel=4!) */
  for(uint32_t badSel:{2u,3u,4u,5u,7u}){
   assert(cc.disp->stepHandoffRcg(1,kSweetDispRcgStepProgram,badSel,460000000ULL,&op)==kIOReturnBadArgument);
   assert(strcmp(op.detail,"parent-not-allowed")==0&&op.stores==0);
  }
  /* Unsupported rates */
  assert(cc.disp->stepHandoffRcg(1,kSweetDispRcgStepProgram,kSweetDispRcgSelPll0Main,300000000ULL,&op)==kIOReturnBadArgument);
  assert(strcmp(op.detail,"rate-unsupported")==0&&op.stores==0);
  assert(cc.disp->stepHandoffRcg(1,kSweetDispRcgStepProgram,kSweetDispRcgSelXo,460000000ULL,&op)==kIOReturnBadArgument);
  assert(strcmp(op.detail,"rate-unsupported")==0&&op.stores==0);
  /* Unready PLL0 (unlocked, wrong L, wrong alpha, FSM) */
  regs[bases[1]+0x0000]=0u;
  assert(cc.disp->stepHandoffRcg(1,kSweetDispRcgStepProgram,kSweetDispRcgSelPll0Main,460000000ULL,&op)==kIOReturnNotReady);
  assert(strcmp(op.detail,"parent-not-ready")==0&&op.stores==0);
  assert(cc.disp->queryHandoffRcg(1,&q)==kIOReturnSuccess&&!q.rateKnown&&strcmp(q.detail,"parent-not-ready")==0);
  regs[bases[1]+0x0000]=0x80000005u;regs[bases[1]+0x0004]=0x1fu; /* wrong L */
  assert(cc.disp->stepHandoffRcg(1,kSweetDispRcgStepProgram,kSweetDispRcgSelPll0Main,460000000ULL,&op)==kIOReturnNotReady);
  assert(strcmp(op.detail,"parent-not-ready")==0&&op.stores==0);
  regs[bases[1]+0x0004]=0x47u;regs[bases[1]+0x0040]=0x4000u; /* wrong alpha */
  assert(cc.disp->stepHandoffRcg(1,kSweetDispRcgStepProgram,kSweetDispRcgSelPll0Main,460000000ULL,&op)==kIOReturnNotReady);
  assert(strcmp(op.detail,"parent-not-ready")==0&&op.stores==0);
  regs[bases[1]+0x0040]=0xe000u;
  /* Pending update refused on Program & Update */
  regs[bases[1]+0x20c8]=0x10u;
  assert(cc.disp->stepHandoffRcg(1,kSweetDispRcgStepProgram,kSweetDispRcgSelPll0Main,460000000ULL,&op)==kIOReturnBusy);
  assert(strcmp(op.detail,"update-pending")==0&&op.stores==0);
  regs[bases[1]+0x20c8]=0x11u;
  assert(cc.disp->stepHandoffRcg(1,kSweetDispRcgStepUpdate,kSweetDispRcgSelPll0Main,460000000ULL,&op)==kIOReturnBusy);
  assert(strcmp(op.detail,"update-pending")==0&&op.stores==0);
  regs[bases[1]+0x20c8]=0u;
  /* Window absent */
  auto savedBase=cc.disp->fWindow.base;
  cc.disp->fWindow.base=nullptr;
  assert(cc.disp->queryHandoffRcg(1,&q)==kIOReturnNotReady&&strcmp(q.detail,"window-absent")==0);
  assert(cc.disp->stepHandoffRcg(1,kSweetDispRcgStepProgram,kSweetDispRcgSelPll0Main,460000000ULL,&op)==kIOReturnNotReady&&op.stores==0);
  cc.disp->fWindow.base=savedBase;
  assert(cc.disp->registerWrites()==0u&&mdpRcgTraceWrites()==0u);

  /* CoreRootWait update timeout on root=1 */
  {
   Harness h;
   h.begin();
   for(unsigned j=0;j<4000;++j){
    if(h.m->fCorePhase==CoreRootUpdate&&h.m->fCoreRoot==1u)break;
    h.step();
   }
   assert(h.m->fCorePhase==CoreRootUpdate&&h.m->fCoreRoot==1u);
   physicalUpdate=false;
   for(unsigned j=0;j<200&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)h.step();
   assert(h.m->fCorePhase==CoreFault&&h.m->fManagedState==SweetMDSS::ManagedFault);
   assert(cc.disp->registerWrites()==5u&&mdpRcgTraceWrites()==2u&&h.m->fCoreRootDirectWrites[1]==0u);
   assert(!sourceWritten());
   physicalUpdate=true;
   checkLogBudget();
   cc.stop();
  }
 }

 printf("PASS: C6-09b single-writer disp_cc_mdss_mdp_clk_src (root=1, 0x20c8/0x20cc, cc2:0x2, 460 MHz) handoff; GDSC(1)+PLL1(15)+AHB-RCG(17/18)+MDP-RCG(19/20)+branch7(21)->SweetScanoutActive with ZERO direct MDSS RCG reads/writes, CFG preservation + HW_CLK_CTRL_MODE + 19.2MHz/460MHz verified, mid-flight withdrawal zero fallback, full refusal matrix & timeout\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-c609b-') as td:
    td = Path(td)
    src = td / 'test.cpp'
    binary = td / 'test'
    src.write_text(
        c609b_prelude + '\n' +
        c609_ns['actual']['DSI_MEMORY_FIXTURE'] + '\n' +
        c609_ns['actual']['pool_fixture'] + '\n' +
        c609_ns['actual']['header'] + '\n' +
        c609_ns['actual']['source'] + '\n' +
        c609_ns['clock_header'] + '\n' +
        c609_ns['disp_header'] + '\n' +
        c609_ns['clock_source'] + '\n' +
        c609_ns['disp_source'] + '\n' +
        c609_ns['helpers'] + '\n' +
        base_cpp_header + '\n' +
        c609b_main)
    subprocess.run([
        os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-O1', '-pthread',
        '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
        str(src), '-o', str(binary)
    ], check=True)
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0', UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    subprocess.run([str(binary)], check=True, env=env, timeout=60)
