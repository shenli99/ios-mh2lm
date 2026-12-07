#!/usr/bin/env python3
"""Actual warm resource chain through real scanout, IRQ and resource owners.
Usage: test-mh2lm-managed-display.py EXTRACTED_XNU
"""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)
here = Path(__file__).resolve().parent
existing = here/'test-mh2lm-display-noc.py'
ns = {'__file__': str(existing), '__name__': 'managed_fixture'}
exec(compile(existing.read_text().rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0], str(existing), 'exec'), ns)
prelude = ns['prelude'].replace('static int clockMode=1;', 'static int clockMode=1,managedMode=1;')
prelude = prelude.replace(' if(!strcmp(k,"sweetdisplayclocks"))',
    ' if(!strcmp(k,"sweetdisplaymanaged")){*(int*)v=managedMode;return true;}\n if(!strcmp(k,"sweetdisplayclocks"))')
helpers = ns['helpers']+ns['tests'].split('int main(){')[0]
actual = ns['ns']
tests = r'''
static void warmFixture(){
 nocFixtures();managedMode=1;ownMode=2;irqMode=2;powerEnabled=1;probeEnabled=0;irqMMIO=true;
 regs[0x17a00000]=0x12;regs[0x17a00004]=0x7b041d;regs[0x17a0ffe8]=0x3b;
 regs[0x17a00470]=0x80123456;regs[0x0ae00000]=0x50000001;
 regs[bases[4]+0x284]=1;regs[bases[4]+0x288]=0x180088;
 regs[bases[4]+0x2a4]=0x925;regs[bases[4]+0x2b4]=0x80000001;regs[0x0ae6e804]=0xf;
 regs[bases[2]]=regs[bases[2]+0xc]=0x9240438;
 regs[bases[2]+0x14]=0x9d200000;regs[bases[2]+0x24]=4320;
 regs[bases[2]+0x30]=0x237ff;regs[bases[2]+0x34]=0x03020001;regs[bases[2]+0x38]=0x80000000;
 regs[bases[3]+0x14]=0x20000;
 regs[bases[7]+0x20]=0x4c017e5e;regs[bases[7]+0x24]=0x60000038;
 regs[bases[7]]=0x2b0406;regs[bases[7]+0x80c]=0x84200800;regs[bases[7]+0xc0c]=2;
 regs[bases[7]+0x1008]=0x1f000;regs[bases[7]+0x1808]=1;
 regs[bases[8]]=0xe0;regs[bases[8]+0x58]=0x400;regs[0x0ae01014]=0x100;
}
static void irqTimer(SweetMDSS*m){std::lock_guard<std::recursive_mutex>l(m->fLoop->gate);SweetMDSS::irqTimerAction(m,m->fIrqTimer);}
static void realFrame(SweetMDSS*m){fakeTicks+=16666667;regs[0x0ae6e804]|=4;regs[0x0ae00010]=1;assert(sweet_mdss_irq(115));pump();}
struct Harness {
 IOService *n,*d;SweetRPMh*r;SweetMDSS*m;SweetScanoutPool*pool;
 IOWorkLoop*wl;IOInterruptEventSource*event;SweetVsyncChannel*channel;
 SweetDispBranchDoor dispDoor{};
 uint64_t dispDoorWrites=0;
 bool dispDoorActive=false;
 SweetDispPllDoor pllDoor{};
 uint64_t pllDoorWrites=0;
 bool pllDoorActive=false;
 SweetDispRcgDoor rcgDoor{};
 uint64_t rcgDoorWrites=0;
 bool rcgDoorActive=false;
 SweetDispDomainDoor domainDoor{};
 uint64_t domainDoorWrites=0;
 bool domainDoorActive=false;
 SweetClockLeaseDoor leaseDoor{};
 struct FixtureLeaseState {
  uint32_t nextBinding=1;
  uint64_t nextToken=kSweetClockLeaseTokenBase;
  struct Grp { uint32_t mask=0, count=0, holders=0; };
  std::map<uint32_t,Grp> groups;
  std::map<uint64_t,uint32_t> tokens;
 } leaseState;
 bool leaseDoorActive=false;
 static IOReturn fixtureLeaseBind(void*ctx,IOService*,const char*,uint32_t ctrl,const uint32_t*,unsigned count,uint32_t mask,SweetClockLeaseBindOp*op){
  auto*st=(FixtureLeaseState*)ctx;
  memset(op,0,sizeof *op);op->controller=ctrl;op->mask=mask;op->owner="IOQcomClockProvider-fixture";op->stage="bind";
  if((count!=kSweetClockLeaseDsiCount&&count!=kSweetClockLeaseMdpCoreCount&&count!=kSweetClockLeaseRscCount&&count!=kSweetClockLeaseCoreCoordCount)||!mask){op->detail="bad-argument";return kIOReturnBadArgument;}
  uint32_t bid=st->nextBinding++;st->groups[bid]={mask,count,0};
  op->bindingID=bid;op->handleCount=count;op->generation=2;op->firstHandleToken=16;op->detail="bound";
  return kIOReturnSuccess;
 }
 static void fixtureLeaseUnbind(void*ctx,uint32_t bid){
  auto*st=(FixtureLeaseState*)ctx;
  st->groups.erase(bid);
  for(auto it=st->tokens.begin();it!=st->tokens.end();){
   if(it->second==bid)it=st->tokens.erase(it);else ++it;
  }
 }
 static IOReturn fixtureLeaseAcquire(void*ctx,uint32_t bid,const char*,uint32_t mask,bool,SweetClockLeaseOp*op){
  auto*st=(FixtureLeaseState*)ctx;
  memset(op,0,sizeof *op);op->bindingID=bid;op->mask=mask;op->owner="IOQcomClockProvider-fixture";op->stage="lease";
  auto git=st->groups.find(bid);
  if(git==st->groups.end()||git->second.mask!=mask){op->detail="binding-not-found";return kIOReturnNotReady;}
  uint64_t tok=++st->nextToken;st->tokens[tok]=bid;git->second.holders++;
  op->token=tok;op->generation=2;op->holders=git->second.holders;op->handleCount=git->second.count;op->detail="acquired";
  return kIOReturnSuccess;
 }
 static IOReturn fixtureLeaseRelease(void*ctx,uint32_t bid,uint64_t tok,const char*,bool,SweetClockLeaseOp*op){
  auto*st=(FixtureLeaseState*)ctx;
  memset(op,0,sizeof *op);op->bindingID=bid;op->token=tok;op->owner="IOQcomClockProvider-fixture";op->stage="lease";
  auto git=st->groups.find(bid);
  auto it=st->tokens.find(tok);
  if(git==st->groups.end()||it==st->tokens.end()||it->second!=bid){op->detail="token-not-found";return kIOReturnNotFound;}
  st->tokens.erase(it);if(git->second.holders)git->second.holders--;
  op->mask=git->second.mask;op->generation=2;op->holders=git->second.holders;op->handleCount=git->second.count;op->detail="released";
  return kIOReturnSuccess;
 }
 static IOReturn fixtureLeaseValidate(void*ctx,uint32_t bid,uint64_t tok,uint64_t*gen){
  auto*st=(FixtureLeaseState*)ctx;
  auto git=st->groups.find(bid);
  auto it=st->tokens.find(tok);
  if(git==st->groups.end()||it==st->tokens.end()||it->second!=bid)return kIOReturnNotReady;
  if(gen)*gen=2;
  return kIOReturnSuccess;
 }
 static IOReturn fixtureDomainQuery(void*ctx,uint32_t domain,SweetDispDomainQuery*out){
  auto*w=(uint64_t*)ctx;
  if(!out)return kIOReturnBadArgument;
  memset(out,0,sizeof *out);
  out->domain=domain;out->owner="IOQcomDispCC-fixture";out->ownerWrites=w?*w:0;
  if(domain!=kSweetDispDomainMdssCoreGdsc){out->detail="domain-not-owned";return kIOReturnNotFound;}
  uint32_t g=readReg(bases[1],kSweetDispDomainGdscrOffset);
  out->gdscr=g;out->readable=true;
  out->powerOn=(g&kSweetDispGdscPowerOn)!=0;
  out->hwControl=(g&kSweetDispGdscHwControl)!=0;
  out->swOverride=(g&kSweetDispGdscSwOverride)!=0;
  out->swCollapse=(g&kSweetDispGdscSwCollapse)!=0;
  out->poweredOn=(g&kSweetDispGdscOnMask)==kSweetDispGdscPowerOn;
  out->detail=out->poweredOn?"powered-on":(out->hwControl?"hw-control":(out->swOverride?"sw-override":"powered-off"));
  return kIOReturnSuccess;
 }
 static IOReturn fixtureDomainHold(void*ctx,uint32_t domain,bool allowCold,SweetDispDomainOp*op){
  auto*w=(uint64_t*)ctx;
  if(!op)return kIOReturnBadArgument;
  memset(op,0,sizeof *op);
  op->domain=domain;op->allowCold=allowCold;op->owner="IOQcomDispCC-fixture";op->ownerWrites=w?*w:0;
  if(domain!=kSweetDispDomainMdssCoreGdsc){op->stage="handoff";op->detail="domain-not-owned";return kIOReturnNotFound;}
  uint32_t before=readReg(bases[1],kSweetDispDomainGdscrOffset);
  op->offset=kSweetDispDomainGdscrOffset;op->before=before;
  if(before&kSweetDispGdscHwControl){op->stage="hold";op->detail="hw-control";return kIOReturnBusy;}
  if(before&kSweetDispGdscSwOverride){op->stage="hold";op->detail="sw-override";return kIOReturnBusy;}
  if(!allowCold&&!(before&kSweetDispGdscPowerOn)){op->stage="hold";op->detail="not-powered-on";return kIOReturnNotReady;}
  uint32_t want=before&~kSweetDispGdscSwCollapse;
  writeReg(bases[1],kSweetDispDomainGdscrOffset,want);
  if(w)(*w)++;
  op->want=want;op->stores=1u;op->ownerWrites=w?*w:0;op->stage="hold";op->detail=allowCold?"cold-hold":"warm-hold";
  return kIOReturnSuccess;
 }
 static uint64_t fixtureDomainWrites(void*ctx){return ctx?*(uint64_t*)ctx:0;}
 static IOReturn fixtureRcgQuery(void*ctx,uint32_t root,SweetDispRcgQuery*out){
  auto*w=(uint64_t*)ctx;
  if(!out)return kIOReturnBadArgument;
  memset(out,0,sizeof *out);
  out->root=root;out->owner="IOQcomDispCC-fixture";out->ownerWrites=w?*w:0;
  if(root!=kSweetDispRcgAhb&&root!=kSweetDispRcgMdp){out->detail="root-not-owned";return kIOReturnNotFound;}
  const bool isMdp=(root==kSweetDispRcgMdp);
  const uint32_t cmdOff=isMdp?kSweetDispRcgMdpCmdOffset:kSweetDispRcgAhbCmdOffset;
  const uint32_t cfgOff=isMdp?kSweetDispRcgMdpCfgOffset:kSweetDispRcgAhbCfgOffset;
  out->cmd=readReg(bases[1],cmdOff);
  out->cfg=readReg(bases[1],cfgOff);
  out->sel=(out->cfg>>8)&7u;out->div=out->cfg&0x1fu;out->mode=(out->cfg>>12)&3u;
  out->readable=true;out->updatePending=(out->cmd&0xf1u)!=0;out->rootOff=(out->cmd&0x80000000u)!=0;
  if(!out->updatePending&&out->mode==0){
   if(out->sel==kSweetDispRcgSelXo){out->decodedHz=out->div?(19200000ULL*2ULL)/(out->div+1u):19200000ULL;out->rateKnown=true;}
   else if(!isMdp&&out->sel==kSweetDispRcgSelPll1Main){out->decodedHz=out->div?(600000000ULL*2ULL)/(out->div+1u):600000000ULL;out->rateKnown=true;}
   else if(isMdp&&out->sel==kSweetDispRcgSelPll0Main){out->decodedHz=out->div?(1380000000ULL*2ULL)/(out->div+1u):1380000000ULL;out->rateKnown=true;}
  }
  out->detail=out->updatePending?"update-pending":(out->rateKnown?"configured":"src-unknown");
  return kIOReturnSuccess;
 }
 static IOReturn fixtureRcgStep(void*ctx,uint32_t root,uint32_t step,uint32_t parentSel,uint64_t targetHz,SweetDispRcgOp*op){
  auto*w=(uint64_t*)ctx;
  if(!op)return kIOReturnBadArgument;
  memset(op,0,sizeof *op);
  op->root=root;op->step=step;op->targetHz=targetHz;op->owner="IOQcomDispCC-fixture";op->ownerWrites=w?*w:0;
  if(root!=kSweetDispRcgAhb&&root!=kSweetDispRcgMdp){op->stage="handoff";op->detail="root-not-owned";return kIOReturnNotFound;}
  const bool isMdp=(root==kSweetDispRcgMdp);
  const uint32_t cmdOff=isMdp?kSweetDispRcgMdpCmdOffset:kSweetDispRcgAhbCmdOffset;
  const uint32_t cfgOff=isMdp?kSweetDispRcgMdpCfgOffset:kSweetDispRcgAhbCfgOffset;
  if(step==kSweetDispRcgStepProgram){
   uint32_t cmd=readReg(bases[1],cmdOff);
   if(cmd&0xf1u){op->stage="program";op->detail="update-pending";return kIOReturnBusy;}
   uint32_t cfgBits=0,div=0;
   if(!isMdp&&parentSel==kSweetDispRcgSelPll1Main&&targetHz==75000000ULL){cfgBits=0x40fu;div=15u;}
   else if(!isMdp&&parentSel==kSweetDispRcgSelXo&&targetHz==19200000ULL){cfgBits=0u;div=0u;}
   else if(isMdp&&parentSel==kSweetDispRcgSelPll0Main&&targetHz==460000000ULL){cfgBits=0x100105u;div=5u;}
   else if(isMdp&&parentSel==kSweetDispRcgSelXo&&targetHz==19200000ULL){cfgBits=0x100000u;div=0u;}
   else{op->stage="program";op->detail="rate-unsupported";return kIOReturnBadArgument;}
   uint32_t before=readReg(bases[1],cfgOff);
   uint32_t want=(before&~kSweetDispRcgCfgMask)|cfgBits;
   writeReg(bases[1],cfgOff,want);
   if(w)(*w)++;
   op->offset=cfgOff;op->before=before;op->want=want;op->sel=parentSel;op->div=div;
   op->stores=1u;op->ownerWrites=w?*w:0;op->stage="program";op->detail="cfg-programmed";
   return kIOReturnSuccess;
  }
  if(step==kSweetDispRcgStepUpdate){
   uint32_t before=readReg(bases[1],cmdOff);
   if(before&0xe1u){op->stage="update";op->detail="update-pending";return kIOReturnBusy;}
   uint32_t want=before|1u;
   writeReg(bases[1],cmdOff,want);
   if(w)(*w)++;
   op->offset=cmdOff;op->before=before;op->want=want;
   op->stores=1u;op->ownerWrites=w?*w:0;op->stage="update";op->detail="update-issued";
   return kIOReturnSuccess;
  }
  return kIOReturnBadArgument;
 }
 static uint64_t fixtureRcgWrites(void*ctx){return ctx?*(uint64_t*)ctx:0;}
 static IOReturn fixturePllQuery(void*ctx,uint32_t pll,SweetDispPllQuery*out){
  auto*w=(uint64_t*)ctx;
  if(!out)return kIOReturnBadArgument;
  memset(out,0,sizeof *out);
  out->pll=pll;out->owner="IOQcomDispCC-fixture";out->ownerWrites=w?*w:0;
  if(pll!=kSweetDispPll0&&pll!=kSweetDispPll1){out->detail="pll-not-owned";return kIOReturnNotFound;}
  const bool isPll0=(pll==kSweetDispPll0);
  uint32_t b=isPll0?kSweetDispPll0BaseOffset:kSweetDispPll1BaseOffset;
  uint32_t wantL=isPll0?0x47u:0x1fu, wantAlpha=isPll0?0xe000u:0x4000u;
  out->mode=readReg(bases[1],b);out->lVal=readReg(bases[1],b+4);out->calVal=readReg(bases[1],b+8);
  out->userCtl=readReg(bases[1],b+0xc);out->opmode=readReg(bases[1],b+0x38);out->alphaVal=readReg(bases[1],b+0x40);
  out->readable=true;out->locked=(out->mode&0x80000000u)!=0;
  out->ready=out->locked&&!(out->mode&0x00700080u)&&(out->mode&5u)==5u&&out->opmode==1u&&(out->userCtl&1u)&&out->lVal==wantL&&out->alphaVal==wantAlpha;
  out->admissible=(!isPll0)&&!(out->mode&0xf0700081u)&&out->opmode==0u;
  out->detail=isPll0?(out->ready?"ready-readonly":"write-unverified"):(out->ready?"ready":(out->admissible?"admissible":"not-admissible"));
  return kIOReturnSuccess;
 }
 static IOReturn fixturePllStep(void*ctx,uint32_t pll,uint32_t step,uint32_t cursor,SweetDispPllOp*op){
  auto*w=(uint64_t*)ctx;
  if(!op)return kIOReturnBadArgument;
  memset(op,0,sizeof *op);
  op->pll=pll;op->step=step;op->cursor=cursor;op->owner="IOQcomDispCC-fixture";op->ownerWrites=w?*w:0;
  if(pll!=kSweetDispPll1){op->stage="handoff";op->detail="pll-not-owned";return kIOReturnNotFound;}
  uint32_t b=kSweetDispPll1BaseOffset,off=0,val=0;
  if(step==kSweetDispPllStepConfig){
   const uint32_t offsets[]={4,8,0x40,0x18,0x1c,0x20,0x10,0x14,0,0,0x38,0};
   const uint32_t values[]={0x1fu,0x44u,0x4000u,0x20485699u,0x2267u,0x24u,0x805u,0xd0u,0,0,0,0};
   off=offsets[cursor];val=values[cursor];
   if(cursor==8)val=readReg(bases[1],b)|(1u<<23);
   if(cursor==9)val=readReg(bases[1],b)&~1u;
   if(cursor==11)val=readReg(bases[1],b)|4u;
   op->stage="config";
  }else if(step==kSweetDispPllStepRun){off=0x38;val=1u;op->stage="run";}
  else if(step==kSweetDispPllStepOut){off=0xc;val=readReg(bases[1],b+0xc)|7u;op->stage="out";}
  else if(step==kSweetDispPllStepGlobal){off=0;val=readReg(bases[1],b)|1u;op->stage="global";}
  else return kIOReturnBadArgument;
  writeReg(bases[1],b+off,val);
  if(w)(*w)++;
  op->offset=b+off;op->value=val;op->stores=1u;op->ownerWrites=w?*w:0;
  if(step==kSweetDispPllStepGlobal){op->mode=readReg(bases[1],b);op->userCtl=readReg(bases[1],b+0xc);op->opmode=readReg(bases[1],b+0x38);}
  return kIOReturnSuccess;
 }
 static uint64_t fixturePllWrites(void*ctx){return ctx?*(uint64_t*)ctx:0;}
 static IOReturn fixtureDispVote(void*ctx,uint32_t branch,bool enable,SweetDispBranchOp*op){
  auto*w=(uint64_t*)ctx;
  if(!op)return kIOReturnBadArgument;
  memset(op,0,sizeof *op);
  op->branch=branch;op->enable=enable;
  op->owner="IOQcomDispCC-fixture";op->ownerWrites=w?*w:0;
  uint32_t off=sweet_disp_branch_handoff_offset(branch);
  if(!sweet_disp_branch_is_handoff(branch)||!off){op->stage="handoff";op->detail="branch-not-owned";return kIOReturnNotFound;}
  op->offset=off;
  uint32_t before=readReg(bases[1],off);
  uint32_t want=enable?(before|1u):(before&~1u);
  writeReg(bases[1],off,want);
  if(w)(*w)++;
  op->before=before;op->want=want;op->stores=1u;op->ownerWrites=w?*w:0;
  op->physicalAddress=bases[1]+off;
  op->immediate=readReg(bases[1],off);
  op->immediateValid=true;op->stage="completion";
  op->detail=(branch==kSweetDispBranchNonGdscAhb)?(enable?"voted-enable":"voted-disable"):(enable?"branch-enable":"branch-disable");
  return kIOReturnSuccess;
 }
 static IOReturn fixtureDispQuery(void*ctx,uint32_t branch,SweetDispBranchQuery*out){
  auto*w=(uint64_t*)ctx;
  if(!out)return kIOReturnBadArgument;
  memset(out,0,sizeof *out);
  out->branch=branch;out->owner="IOQcomDispCC-fixture";out->ownerWrites=w?*w:0;
  uint32_t off=sweet_disp_branch_handoff_offset(branch);
  if(!sweet_disp_branch_is_handoff(branch)||!off){out->detail="branch-not-owned";return kIOReturnNotFound;}
  uint32_t v=readReg(bases[1],off);
  out->offset=off;out->cbcr=v;out->readable=true;
  out->enabled=(v&1u)!=0;out->clockOff=(v&0x80000000u)!=0;
  out->detail="queried";
  return kIOReturnSuccess;
 }
 static uint64_t fixtureDispWrites(void*ctx){return ctx?*(uint64_t*)ctx:0;}
 Harness(){
  dispDoor.name="IOQcomDispCC-fixture";dispDoor.context=&dispDoorWrites;
  dispDoor.voteBranch=Harness::fixtureDispVote;dispDoor.writes=Harness::fixtureDispWrites;
  dispDoor.queryBranch=Harness::fixtureDispQuery;
  dispDoorActive=sweet_disp_branch_door_publish(&dispDoor);assert(dispDoorActive);
  pllDoor.name="IOQcomDispCC-fixture";pllDoor.context=&pllDoorWrites;
  pllDoor.queryPll=Harness::fixturePllQuery;pllDoor.stepPll=Harness::fixturePllStep;pllDoor.writes=Harness::fixturePllWrites;
  pllDoorActive=sweet_disp_pll_door_publish(&pllDoor);assert(pllDoorActive);
  rcgDoor.name="IOQcomDispCC-fixture";rcgDoor.context=&rcgDoorWrites;
  rcgDoor.queryRcg=Harness::fixtureRcgQuery;rcgDoor.stepRcg=Harness::fixtureRcgStep;rcgDoor.writes=Harness::fixtureRcgWrites;
  rcgDoorActive=sweet_disp_rcg_door_publish(&rcgDoor);assert(rcgDoorActive);
  domainDoor.name="IOQcomDispCC-fixture";domainDoor.context=&domainDoorWrites;
  domainDoor.queryDomain=Harness::fixtureDomainQuery;domainDoor.holdDomain=Harness::fixtureDomainHold;domainDoor.writes=Harness::fixtureDomainWrites;
  domainDoorActive=sweet_disp_domain_door_publish(&domainDoor);assert(domainDoorActive);
  leaseDoor.name="IOQcomClockProvider-fixture";leaseDoor.context=&leaseState;
  leaseDoor.bindGroup=Harness::fixtureLeaseBind;leaseDoor.unbindGroup=Harness::fixtureLeaseUnbind;
  leaseDoor.acquireLease=Harness::fixtureLeaseAcquire;leaseDoor.releaseLease=Harness::fixtureLeaseRelease;
  leaseDoor.validateLease=Harness::fixtureLeaseValidate;
  leaseDoorActive=sweet_clock_lease_door_publish(&leaseDoor);assert(leaseDoorActive);
  warmFixture();n=nub();r=make(n);d=displayNub();m=displayMake(d,r);
  assert(m->fManagedEnabled&&m->fManagedState==SweetMDSS::ManagedIdle&&!writes());
  irqTimer(m);assert(m->fIrqState==SweetMDSS::IrqProbe);assert(sweet_mdss_irq(115));fakeTicks+=50000000;irqTimer(m);
  assert(m->fIrqState==SweetMDSS::IrqArmed);
  wl=IOWorkLoop::workLoop();event=IOInterruptEventSource::interruptEventSource(d,[](OSObject*,IOInterruptEventSource*,int){});
  assert(wl->addEventSource(event)==0);channel=SweetVsyncChannel::withEvent(event);assert(m->attachVsync(channel)==0);
  realFrame(m);pool=new SweetScanoutPool;trace.clear();
 }
 void scan(){std::lock_guard<std::recursive_mutex>l(m->fLoop->gate);SweetMDSS::scanoutTimerAction(m,m->fScanoutTimer);}
 void step(bool apps=true,bool data=true){::step(m,r,apps,data);scan();}
 void begin(){assert(m->beginScanout(pool,channel)==0);step();step();assert(m->fScanoutState==SweetScanoutResources&&!pool->pinned);}
 void until(unsigned phase){for(unsigned j=0;j<2000&&m->fManagedState!=phase;++j)step();assert(m->fManagedState==phase);}
 void finish(){for(unsigned j=0;j<2000&&m->fScanoutState!=SweetScanoutSubmitted&&m->fScanoutState!=SweetScanoutFailed;++j)step();
  assert(m->fScanoutState==SweetScanoutSubmitted&&pool->pinned);
  regs[0x0ae01014]|=0x100;regs[bases[3]+0x18]=0;realFrame(m);scan();assert(m->fScanoutState==SweetScanoutActive);
 }
 ~Harness(){
  m->stop(d);auto before=trace.size();scan();assert(trace.size()==before);
  if(leaseDoorActive){sweet_clock_lease_door_withdraw(&leaseDoor);leaseDoorActive=false;}
  if(domainDoorActive){sweet_disp_domain_door_withdraw(&domainDoor);domainDoorActive=false;}
  if(rcgDoorActive){sweet_disp_rcg_door_withdraw(&rcgDoor);rcgDoorActive=false;}
  if(pllDoorActive){sweet_disp_pll_door_withdraw(&pllDoor);pllDoorActive=false;}
  if(dispDoorActive){sweet_disp_branch_door_withdraw(&dispDoor);dispDoorActive=false;}
  m->detachVsync(channel);channel->close();channel->release();wl->removeEventSource(event);event->release();wl->release();
  bool pinned=pool->pinned;m->release();queued.clear();pool->release();if(pinned)pool->release(); // simulated reboot
  dropNub(d);destroy(r,n);dropNub(n);
  assert(!live&&!liveMaps&&!rawBlocks&&subscriptions.empty());rpmhOwner=mdssClockWriter=mdssNoCWriter=0;
 }
};
static bool sourceWritten(){for(auto op:trace)if(op.write&&(op.addr==bases[2]+0x14||op.addr==bases[2]+8||op.addr==bases[2]+0x24))return true;return false;}
int main(){
 // Explicit bad combinations fail before a resource request, without objects/maps left.
 for(unsigned fault=0;fault<5;++fault){warmFixture();
  if(fault==0)managedMode=2;if(fault==1)ownMode=1;if(fault==2)irqMode=1;if(fault==3)powerEnabled=0;
  auto*d=displayNub();if(fault==4){d->properties["sweet,display-noc-abi"]->release();d->properties.erase("sweet,display-noc-abi");}
  auto*m=new SweetMDSS();assert(!m->start(d));m->release();queued.clear();dropNub(d);
  assert(!writes()&&!live&&!liveMaps&&!rawBlocks&&subscriptions.empty()&&!mdssClockWriter&&!mdssNoCWriter);
 }
 {
  Harness h;assert(h.m->managedAccessReady());h.begin();assert(!h.m->managedAccessReady()&&h.m->fIrqState==SweetMDSS::IrqIdle);
  assert(h.m->brightnessReady()==kIOReturnNotReady&&h.m->setPanelPower(false)==kIOReturnNotReady);
  uint32_t word=0x80050029;assert(h.m->dcsWrite(&word,1)==kIOReturnNotReady);
  // No ACK: repeated scheduling must never submit source or claim Ready.
  for(unsigned j=0;j<16;++j)h.step(false,false);
  assert(!sourceWritten()&&!h.pool->pinned&&h.m->fManagedState==SweetMDSS::ManagedRails);
  uint64_t vddiAck=0,secondRequest=0;
  while(h.m->fManagedState==SweetMDSS::ManagedRails){h.step();
   if(h.m->fManagedRails==1&&!vddiAck)vddiAck=fakeTicks;
   if(h.m->fManagedRail==1&&h.m->fManagedToken&&!secondRequest)secondRequest=fakeTicks;
   assert(!sourceWritten());}
  assert(secondRequest>=vddiAck+20000000ULL);
  h.finish();assert(h.m->fManagedState==SweetMDSS::ManagedReady&&h.m->fManagedRails==15);
  assert(h.r->fARC->fVotes[0]==SweetDisplayTurbo&&h.r->fBCMClient->vote(0)==300000000);
  for(unsigned i=0;i<4;++i)assert(h.r->fClients[0].votes[i].enabled);
  auto ns=nstatus(h.m,h.m->fManagedBandwidth);assert(ns.state==SweetNoCHeld);
  SweetClockLease cs{};assert(h.m->localClockStatus(h.m->fManagedClock,&cs)==0&&cs.state==SweetClockHeld);
  assert(h.m->brightnessReady()==0);
  // Actual rail address order precedes ARC, config and display-data commands.
  unsigned first[7]={};for(unsigned i=0;i<trace.size();++i){auto op=trace[i];if(!op.write)continue;
   for(unsigned r=0;r<4;++r)if(op.addr==TCS+0x34&&op.value==0x40000+0x100*r&&!first[r])first[r]=i;
   if(op.addr==TCS+0x34&&op.value==0x30000&&!first[4])first[4]=i;
   if(op.addr==TCS+0x34&&op.value==0x50000&&!first[5])first[5]=i;
   if(op.addr==DT+2*0x2a0+0x34&&!first[6])first[6]=i;
  }
  for(unsigned i=1;i<7;++i)assert(first[i]>first[i-1]);
  trace.clear();assert(h.m->setPanelPower(false)==0);assert(h.m->setPanelPower(true)==0);
  for(auto op:trace)assert(!op.write||!((op.addr>=TCS&&op.addr<TCS+0x3000)||(op.addr>=DT&&op.addr<DT+0x3000)));
  assert(h.m->fManagedState==SweetMDSS::ManagedReady); // DCS Off does not collapse an inherited domain
 }
 // Metadata rejected before even pausing inherited scanning.
 {
  Harness h;regs[DB+400+16]=0;assert(h.m->beginScanout(h.pool,h.channel)!=0&&!writes()&&!h.m->fScanoutUsed&&!h.pool->pinned);
 }
 for(unsigned fault=0;fault<8;++fault){
  Harness h;h.begin();
  if(fault==0){for(unsigned j=0;j<1200&&h.m->fManagedState!=SweetMDSS::ManagedFault;++j)h.step(false);}
  if(fault==1){while(h.m->fManagedRail<1)h.step();rpmhDrop=0x34;}
  if(fault==2){h.until(SweetMDSS::ManagedARC);rpmhDrop=0x38;}
  if(fault==3){h.until(SweetMDSS::ManagedNoC);regs[DW+4]=~0u;}
  if(fault==4){h.until(SweetMDSS::ManagedClock);regs[bases[1]+0x209c]^=1;h.finish();
   assert(h.m->fScanoutState==SweetScanoutActive);continue;}
  if(fault==5){while(h.m->fManagedRail<1)h.step();regs[bases[6]+8]=2;}
  if(fault==6){h.until(SweetMDSS::ManagedNoC);h.step();h.m->stop(h.d);}
  if(fault==7){fakeTicks+=4000000000ULL;h.scan();}
  for(unsigned j=0;j<2000&&h.m->fScanoutState!=SweetScanoutFailed;++j)h.step();
  assert(h.m->fScanoutState==SweetScanoutFailed&&h.m->fManagedState==(fault==6 ? SweetMDSS::ManagedStopped : SweetMDSS::ManagedFault)&&!sourceWritten()&&!h.pool->pinned);
  assert(!h.m->managedAccessReady()&&regs[bases[4]+0x2b4]==0&&!(regs[bases[4]+0x288]&(1u<<20)));
  if(fault>=2&&fault<=4){assert(h.m->fManagedRails==15);for(unsigned i=0;i<4;++i)assert(h.r->fClients[0].votes[i].enabled);}
  auto before=writes();h.scan();assert(writes()==before); // no repeat/rollback/implicit resume
 }
 // Provider withdrawal after successful acquisition closes the live path, keeps
 // the hardware pin/votes, and never hands its ledger to a new instance.
 {
  Harness h;h.begin();h.finish();assert(h.r->willTerminate(h.n,0));emit(gIOTerminatedNotification,h.r);pump();
  SweetScanoutStatus st{};assert(h.m->scanoutStatus(h.pool,&st)==0&&st.state==SweetScanoutFailed&&st.hardwareReachable);
  assert(h.pool->pinned&&!h.m->fRPMh&&!h.m->managedAccessReady());
 }
 puts("PASS: real managed scanout/resource chain, paused IRQ/DMA admission, ordered typed LDO/ARC/NoC/clock ACKs, timer rail delays, source pin/fresh completion, DCS retention, malformed setup/metadata, stage faults/deadline/stop/provider loss and zero objects");
}
'''
with tempfile.TemporaryDirectory(prefix='mh2lm-managed-') as temp:
    cpp = Path(temp)/'test.cpp'
    cpp.write_text(prelude+actual['DSI_MEMORY_FIXTURE']+actual['pool_fixture']+actual['header']+actual['source']+helpers+tests)
    binary = Path(temp)/'test'
    subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-pthread',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer', str(cpp), '-o', str(binary)], check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '')+':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '')+':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=45)
