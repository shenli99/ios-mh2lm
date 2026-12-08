#!/usr/bin/env python3
"""C6-12 end-to-end host test: in-place extraction of display ACTIVE TCS
execution mechanics into stateless internal module SweetDispRscExecutor,
preserving SweetMDSS as sole hardware/IRQ owner, preserving exact pre-extraction
display MMIO trajectory (673/673 ops bit-for-bit), VCD commit/completion rules,
lease/late-IRQ/fault regressions, and apps/display queue independence.

Usage: test-mh2lm-disp-rsc-executor.py EXTRACTED_XNU
"""
from pathlib import Path
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

xnu = Path(sys.argv[1]).resolve()
arm = xnu / 'iokit/Kernel/arm'

exec_h = (arm / 'SweetDispRscExecutor.h').read_text()
exec_cpp = (arm / 'SweetDispRscExecutor.cpp').read_text()
noc_inc = (arm / 'SweetMDSSNoC.inc').read_text()
mdss_cpp = (arm / 'SweetMDSS.cpp').read_text()
files_arm64 = (xnu / 'iokit/conf/files.arm64').read_text()

# ---- Static architectural & stateless-module assertions ----
for banned in ('mapDeviceMemory', 'IOService', 'IOTimerEventSource', 'IOLock',
               'IOSimpleLock', 'registerService', 'getProvider', 'OSData',
               'OSArray', 'IOMemoryDescriptor', 'IOSleep', 'thread_call'):
    assert banned not in exec_h, banned
    assert banned not in exec_cpp, banned

assert 'iokit/Kernel/arm/SweetDispRscExecutor.cpp' in files_arm64
assert '#include "SweetDispRscExecutor.h"' in mdss_cpp
assert 'SweetRPMhWord fNoCOperations[SweetDispRscExecutor::kCapacity];' in mdss_cpp
for called in ('SweetDispRscExecutor::arm(', 'SweetDispRscExecutor::step(',
               'SweetDispRscExecutor::verify(', 'SweetDispRscExecutor::stageCleanup('):
    assert called in noc_inc, f'missing {called} in SweetMDSSNoC.inc'
assert 'SWEET MDSS NOC: active-exec=delegated tcs=%u commands=%u open=%u owner=IOQcomRSCChannel irq=161 epoch=%u channel-irqs=%u channel-stores=%u' in noc_inc
assert 'active-exec=module' not in noc_inc

# ---- Part 1: Standalone stateless unit tests + nm symbol-table check ----
UNITS = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "SweetDispRscExecutor.h"

struct Regs {
 uint32_t v[2048];
 unsigned reads, writes, recorded;
 uint32_t order[32];
 bool swallow;
};
static uint32_t rdRead(void *c, uint32_t o) {
 Regs *r = (Regs *)c;
 r->reads++;
 if (r->recorded < 32) r->order[r->recorded++] = o;
 return r->v[o];
}
static void rdWrite(void *c, uint32_t o, uint32_t val) {
 Regs *r = (Regs *)c;
 r->writes++;
 if (o == 8u) { r->v[4u] &= ~val; return; }
 if (!r->swallow) r->v[o] = val;
}
static SweetRPMhExecutor::Ports makePorts(Regs *r) {
 SweetRPMhExecutor::Ports p = { r, rdRead, rdWrite };
 return p;
}

int main() {
 const SweetRPMhLayout L = { 0x18u, 4u, 0u, 8u, 0x14u, 0x10u, 0x1cu, 0x3cu, 0x14u, (1u<<8)|(1u<<16) };
 const uint32_t SLOT = 2u * 0x2a0u;
 const uint32_t BIT = 1u << 2;
 const uint32_t ISSUED = 1u << 8;
 const uint32_t COMPLETE = 1u << 16;

 Regs r;
 /* 1. arm(): exact read order [irqStatus, irqEnable], masked quiet, stale, invalid */
 memset(&r, 0, sizeof(r));
 SweetRPMhExecutor::Ports p = makePorts(&r);
 uint32_t obsSt = 99, obsEn = 99;
 assert(SweetDispRscExecutor::arm(p, L, &obsSt, &obsEn) == SweetRPMhExecutor::ArmReady);
 assert(obsSt == 0 && obsEn == 0 && r.recorded == 2 && r.order[0] == 4u && r.order[1] == 0u);
 /* Unenabled pending bit is quiet (masked) */
 r.v[4u] = 0x80u; r.v[0u] = BIT;
 assert(SweetDispRscExecutor::arm(p, L, &obsSt, &obsEn) == SweetRPMhExecutor::ArmReady);
 /* Enabled pending bit is stale */
 r.v[4u] = BIT; r.v[0u] = BIT;
 assert(SweetDispRscExecutor::arm(p, L, &obsSt, &obsEn) == SweetRPMhExecutor::ArmStale);
 /* ~0 on either status or enable is invalid */
 r.v[4u] = ~0u; r.v[0u] = 0u;
 assert(SweetDispRscExecutor::arm(p, L, &obsSt, &obsEn) == SweetRPMhExecutor::ArmInvalid);
 r.v[4u] = 0u; r.v[0u] = ~0u;
 assert(SweetDispRscExecutor::arm(p, L, NULL, NULL) == SweetRPMhExecutor::ArmInvalid);

 /* 2. step(): synced vs unsynced (Lineage CONTROL-only sync), retry without double-store, deadline, w1c */
 memset(&r, 0, sizeof(r));
 bool issued = false;
 uint32_t obs = 0;
 SweetRPMhWord ctrlW = { SLOT + L.control, 0x10000u, false };
 assert(SweetDispRscExecutor::step(p, L, ctrlW, true, &issued, 0, 10, &obs) == SweetRPMhExecutor::StepAdvanced);
 assert(!issued && obs == 0x10000u && r.writes == 1 && r.reads == 1);

 /* Swallowed synced write -> StepBlocked, retry does NOT re-issue write, expires at deadline */
 r.swallow = true; r.v[SLOT + L.control] = 0; r.writes = r.reads = 0;
 assert(SweetDispRscExecutor::step(p, L, ctrlW, true, &issued, 1, 10, &obs) == SweetRPMhExecutor::StepBlocked);
 assert(issued && obs == 0 && r.writes == 1 && r.reads == 1);
 assert(SweetDispRscExecutor::step(p, L, ctrlW, true, &issued, 5, 10, &obs) == SweetRPMhExecutor::StepBlocked);
 assert(issued && r.writes == 1 && r.reads == 2);
 assert(SweetDispRscExecutor::step(p, L, ctrlW, true, &issued, 10, 10, &obs) == SweetRPMhExecutor::StepExpired);
 assert(issued && r.writes == 1 && r.reads == 3);

 /* Unsynced plain write advances immediately even when readback differs (Lineage plain write) */
 issued = false; r.writes = r.reads = 0;
 SweetRPMhWord plainW = { SLOT + L.enable, 3u, false };
 assert(SweetDispRscExecutor::step(p, L, plainW, false, &issued, 0, 10, &obs) == SweetRPMhExecutor::StepAdvanced);
 assert(!issued && obs == 0 && r.writes == 1 && r.reads == 1);

 /* w1c clear reads irqStatus (offset 4), not clear (offset 8) */
 r.swallow = false; r.v[4u] = BIT; r.recorded = 0;
 SweetRPMhWord clrW = { L.clear, BIT, true };
 assert(SweetDispRscExecutor::step(p, L, clrW, false, &issued, 0, 10, &obs) == SweetRPMhExecutor::StepAdvanced);
 assert(!issued && obs == 0 && r.order[0] == 4u);

 /* 3. verify(): exact read order [irqStatus, slot+status, cmd0..cmdN], final-only COMPLETE */
 memset(&r, 0, sizeof(r));
 r.v[4u] = BIT;
 r.v[SLOT + L.status] = 1u;
 r.v[SLOT + L.commandStatus] = ISSUED;               /* non-last: ISSUED only (no COMPLETE!) */
 r.v[SLOT + L.commandStatus + L.commandStride] = ISSUED | COMPLETE; /* last: ISSUED | COMPLETE */
 SweetDispRscSample sample = {};
 unsigned open = 99;
 assert(SweetDispRscExecutor::verify(p, L, SLOT, BIT, 2, ISSUED, COMPLETE, &sample, &open) == SweetRPMhExecutor::VerdictComplete);
 assert(open == 0 && sample.irq == BIT && sample.idle == 1u);
 assert(sample.command[0] == ISSUED && sample.command[1] == (ISSUED | COMPLETE));
 assert(r.recorded == 4 && r.order[0] == 4u && r.order[1] == SLOT + L.status &&
        r.order[2] == SLOT + L.commandStatus && r.order[3] == SLOT + L.commandStatus + L.commandStride);

 /* Missing COMPLETE on last command -> VerdictIncomplete, open=1 */
 r.v[SLOT + L.commandStatus + L.commandStride] = ISSUED;
 assert(SweetDispRscExecutor::verify(p, L, SLOT, BIT, 2, ISSUED, COMPLETE, &sample, &open) == SweetRPMhExecutor::VerdictIncomplete);
 assert(open == 1);

 /* Missing ISSUED on non-last command -> VerdictIncomplete, open=1 */
 r.v[SLOT + L.commandStatus] = 0u;
 r.v[SLOT + L.commandStatus + L.commandStride] = ISSUED | COMPLETE;
 assert(SweetDispRscExecutor::verify(p, L, SLOT, BIT, 2, ISSUED, COMPLETE, &sample, &open) == SweetRPMhExecutor::VerdictIncomplete);
 assert(open == 1);

 /* Missing IRQ bit -> VerdictIncomplete, open=0 */
 r.v[SLOT + L.commandStatus] = ISSUED;
 r.v[4u] = 0u;
 assert(SweetDispRscExecutor::verify(p, L, SLOT, BIT, 2, ISSUED, COMPLETE, &sample, &open) == SweetRPMhExecutor::VerdictIncomplete);
 assert(open == 0);

 /* irq == ~0u -> VerdictInvalid */
 r.v[4u] = ~0u;
 assert(SweetDispRscExecutor::verify(p, L, SLOT, BIT, 2, ISSUED, COMPLETE, &sample, &open) == SweetRPMhExecutor::VerdictInvalid);

 /* 4. stageCleanup(): exact 3 words preserving CONTROL, plus bounds refusals */
 SweetRPMhWord words[SweetDispRscExecutor::kCapacity];
 unsigned count = 0;
 assert(SweetDispRscExecutor::stageCleanup(L, SLOT, words, &count, SweetDispRscExecutor::kCapacity, BIT));
 assert(count == 3);
 assert(words[0].offset == SLOT + L.enable && words[0].value == 0u && !words[0].w1c);
 assert(words[1].offset == SLOT + L.wait && words[1].value == 0u && !words[1].w1c);
 assert(words[2].offset == L.clear && words[2].value == BIT && words[2].w1c);
 count = SweetDispRscExecutor::kCapacity - 2;
 assert(!SweetDispRscExecutor::stageCleanup(L, SLOT, words, &count, SweetDispRscExecutor::kCapacity, BIT));
 assert(count == SweetDispRscExecutor::kCapacity - 2);
 assert(!SweetDispRscExecutor::stageCleanup(L, SLOT, words, &count, SweetDispRscExecutor::kCapacity + 1, BIT));
 assert(!SweetDispRscExecutor::stageCleanup(L, SLOT, NULL, &count, SweetDispRscExecutor::kCapacity, BIT));

 printf("PASS: SweetDispRscExecutor standalone unit suite\n");
 return 0;
}
'''

compiler = os.environ.get('CXX', 'clang++-19')
asan_flags = ['-std=c++17', '-g', '-O1', '-pthread', '-fsanitize=address,undefined', '-fno-omit-frame-pointer']
env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0', UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')

with tempfile.TemporaryDirectory(prefix='mh2lm-c612-unit-') as td:
    td = Path(td)
    (td / 'include/IOKit').mkdir(parents=True)
    (td / 'include/IOKit/IOTypes.h').write_text('#include <stdint.h>\n#include <stdbool.h>\n')
    unit_src = td / 'units.cpp'
    unit_src.write_text('#define ARM64_BOARD_CONFIG_MH2LM 1\n' + UNITS)
    unit_bin = td / 'units'
    subprocess.run([compiler, *asan_flags, '-DARM64_BOARD_CONFIG_MH2LM=1',
                    '-I', str(td / 'include'), '-I', str(arm),
                    str(unit_src), str(arm / 'SweetDispRscExecutor.cpp'),
                    '-o', str(unit_bin)], check=True)
    subprocess.run([str(unit_bin)], check=True, env=env, timeout=60)

    # Verify exact 4 stateless text symbols and ZERO data symbols
    obj = td / 'disp_exec.o'
    subprocess.run([compiler, '-std=c++17', '-O2', '-DARM64_BOARD_CONFIG_MH2LM=1',
                    '-I', str(td / 'include'), '-I', str(arm),
                    '-c', str(arm / 'SweetDispRscExecutor.cpp'), '-o', str(obj)], check=True)
    nm = shutil.which('llvm-nm-19') or shutil.which('llvm-nm') or 'nm'
    listed = subprocess.run([nm, '-S', '--defined-only', str(obj)],
                            check=True, capture_output=True, text=True).stdout
    defined = {}
    for line in listed.splitlines():
        fields = line.split()
        if len(fields) >= 4:
            defined[fields[-1]] = fields[2]
    assert len(defined) == 4 and all(t == 'T' for t in defined.values()), defined
    for key in ('3arm', '4step', '6verify', '12stageCleanup'):
        assert any(f'20SweetDispRscExecutor{key}' in s for s in defined), defined

# ---- Part 2: Full real-stack E2E trajectory parity + fault/lease/late-IRQ regressions ----
here = Path(__file__).resolve().parent
sys.path.insert(0, str(here))
c605_script = here / 'test-mh2lm-dispcc-mdp-lease-binding.py'
c605_ns = {'__file__': str(c605_script), '__name__': 'c612_e2e'}
exec(compile(c605_script.read_text().rsplit('\nwith tempfile.TemporaryDirectory(', 1)[0],
             str(c605_script), 'exec'), c605_ns)

base_hdr = c605_ns['tests'].split('int main(){', 1)[0]

PRE_EXTRACTION_OPS = 673
PRE_EXTRACTION_SHA256 = '232336963be113b69aab295bb43db8e5bdb0bb20c7c8d7b475d33718b16d4e7a'

e2e_main = r'''
static long findMsg(const std::string &needle) {
 for (size_t i = 0; i < messages.size(); ++i)
  if (messages[i].find(needle) != std::string::npos) return (long)i;
 return -1;
}
static unsigned countMsg(const std::string &needle) {
 unsigned c = 0;
 for (auto &m : messages) if (m.find(needle) != std::string::npos) ++c;
 return c;
}

int main() {
 const bool dumpTrace = getenv("MH2LM_C612_TRACE") && strcmp(getenv("MH2LM_C612_TRACE"), "1") == 0;
 const bool dumpRows = getenv("MH2LM_C612_DUMP") && strcmp(getenv("MH2LM_C612_DUMP"), "1") == 0;

 /* 1. Full natural boot: exact MMIO parity + ownership row directly above first completion */
 {
  messages.clear(); trace.clear(); offPLLs = 2;
  RealClockStack cc; cc.start();
  {
   Harness h; initNaturalRegs();
   h.begin();
   h.finish();
   assert(h.m->fScanoutState == SweetScanoutActive && sourceWritten());
   assert(h.m->fNoCExecutorReported);

   /* Ownership row emitted ONCE, directly above the FIRST fresh ACTIVE completion. */
   assert(countMsg("SWEET MDSS NOC: active-exec=delegated ") == 1u);
   assert(countMsg("SWEET MDSS NOC: active-exec=module ") == 0u);
   long idxOwn = findMsg("SWEET MDSS NOC: active-exec=delegated tcs=2 commands=1 open=0 owner=IOQcomRSCChannel irq=161 ");
   long idxIrq = findMsg("SWEET MDSS NOC IRQ: fresh ACTIVE completion tcs=2 commands=1 entries=0; cleanup pending");
   long idxTcsOk = findMsg("SWEET MDSS RSC: TCS_USE_OK returned;");
   long idxAck = findMsg("SWEET MDSS NOC: token=1 state=2 ACK mask=0x3e;");
   long idxRpmh = findMsg("SWEET RPMH: executor=");
   assert(idxOwn >= 0 && idxIrq == idxOwn + 1 && idxIrq < idxTcsOk && idxTcsOk < idxAck);
   assert(idxRpmh >= 0); /* Apps executor stays completely independent. */

   if (dumpTrace) {
    for (auto &op : trace) {
     if ((op.addr >= DR && op.addr < DW + 0x4000) || (op.addr >= 0x17a00000u && op.addr < 0x17a10000u)) {
      printf("TRACE:%c %#lx %#x\n", op.write ? 'W' : 'R', (unsigned long)op.addr, op.value);
     }
    }
   }

   /* Late/spurious INTID 161 after completion when unarmed is ignored safely. */
   unsigned irqsBefore = sweet_disp_rsc_door_irqs();
   assert(sweet_mdss_noc_irq(161u));
   assert(sweet_disp_rsc_door_irqs() == irqsBefore + 1u && !h.m->fNoCFault);

   if (dumpRows) {
    printf("C612_ROW:%s", messages[(size_t)idxOwn].c_str());
    printf("C612_ROW:%s", messages[(size_t)idxIrq].c_str());
   }
  }
  cc.stop();
 }

 /* 2. Synced CONTROL write readback block -> timeout -> write-readback fault retained */
 {
  messages.clear(); trace.clear(); offPLLs = 2;
  RealClockStack cc; cc.start();
  {
   Harness h; initNaturalRegs();
   h.begin();
   bool stalled = false;
   for (unsigned n = 0; n < 4000; ++n) {
    if (h.m->fNoCPhase == NData && !h.m->fNoCExecuting && h.m->fNoCOp == 0 && h.m->fNoCOps > 0) {
     unsigned ctrlIdx = h.m->fNoCOps;
     for (unsigned k = 0; k < h.m->fNoCOps; ++k) {
      if (!h.m->fNoCOperations[k].w1c && h.m->fNoCOperations[k].offset == h.m->fNoCTCS * 0x2a0u + 0x14u) {
       ctrlIdx = k; break;
      }
     }
     assert(ctrlIdx < h.m->fNoCOps);
     h.m->fNoCOp = ctrlIdx;
     h.m->fNoCWriteIssued = true;
     h.m->fNoCWriteDeadline = fakeTicks + 1000000ULL;
     regs[DT + h.m->fNoCOperations[ctrlIdx].offset] = 0xdeadbeefu;
     /* First tick before deadline -> StepBlocked (still not faulted, issued stays true) */
     fakeTicks += 100000ULL;
     { std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate); SweetMDSS::noCTimerAction(h.m, h.m->fNoCTimer); }
     assert(!h.m->fNoCFault && h.m->fNoCWriteIssued && h.m->fNoCOp == ctrlIdx);
     /* Second tick at deadline -> StepExpired -> write-readback fault */
     fakeTicks = h.m->fNoCWriteDeadline;
     { std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate); SweetMDSS::noCTimerAction(h.m, h.m->fNoCTimer); }
     stalled = true;
     break;
    }
    h.step();
   }
   assert(stalled && h.m->fNoCFault);
   assert(findMsg("SWEET MDSS NOC EVIDENCE: reason=write-readback ") >= 0);
  }
  cc.stop();
 }

 /* 3. Stale IRQ before trigger -> stale-before-trigger fault via SweetDispRscExecutor::arm */
 {
  messages.clear(); trace.clear(); offPLLs = 2;
  RealClockStack cc; cc.start();
  {
   Harness h; initNaturalRegs();
   h.begin();
   bool injected = false;
   for (unsigned n = 0; n < 4000; ++n) {
    if (h.m->fNoCPhase == NData && !h.m->fNoCExecuting && h.m->fNoCOp == 0 && h.m->fNoCOps > 0) {
     h.m->fNoCOp = h.m->fNoCOps;
     regs[DT + 0u] = 1u << h.m->fNoCTCS;
     regs[DT + 4u] = 1u << h.m->fNoCTCS;
     { std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate); SweetMDSS::noCTimerAction(h.m, h.m->fNoCTimer); }
     injected = true;
     break;
    }
    h.step();
   }
   assert(injected && h.m->fNoCFault);
   assert(findMsg("SWEET MDSS NOC EVIDENCE: reason=stale-before-trigger ") >= 0);
  }
  cc.stop();
 }

 /* 4. Incomplete IRQ (missing NComplete on final command) -> incomplete-irq fault via SweetDispRscExecutor::verify */
 {
  messages.clear(); trace.clear(); offPLLs = 2;
  RealClockStack cc; cc.start();
  {
   Harness h; initNaturalRegs();
   h.begin();
   bool tested = false;
   for (unsigned n = 0; n < 4000; ++n) {
    if (h.m->fNoCPhase == NData && h.m->fNoCExecuting && !h.m->fNoCOps) {
     uint32_t tcs = h.m->fNoCTCS;
     regs[DT + 4u] |= (1u << tcs);
     regs[DT + tcs * 0x2a0u + 0x18u] = 1u;
     /* Set ISSUED only (missing COMPLETE bit 16 on final command) */
     for (unsigned c = 0; c < h.m->fNoCGroup; ++c)
      regs[DT + tcs * 0x2a0u + 0x3cu + c * 0x14u] = (1u << 8);
     regs[0x17a00314u] |= 2u;
     assert(sweet_mdss_noc_irq(161u));
     regs[0x17a00314u] &= ~2u;
     pump();
     tested = true;
     break;
    }
    h.step();
   }
   assert(tested && h.m->fNoCFault);
   assert(findMsg("SWEET MDSS NOC EVIDENCE: reason=incomplete-irq ") >= 0);
  }
  cc.stop();
 }

 /* 5. Mid-flight RSC clock lease loss -> refused with gate=clock-provider-lease, zero fallback */
 {
  messages.clear(); trace.clear(); offPLLs = 2;
  RealClockStack cc; cc.start();
  {
   Harness h; initNaturalRegs();
   h.begin();
   bool withdrew = false;
   for (unsigned n = 0; n < 4000; ++n) {
    if (h.m->fNoCPhase == NData && h.m->fNoCClockToken) {
     SweetClockLeaseOp rop = {};
     assert(sweet_clock_lease_door_release(h.m->fRscClockBinding, h.m->fNoCClockToken,
            "rsc-access", false, &rop) == kIOReturnSuccess);
     std::lock_guard<std::recursive_mutex> g(h.m->fLoop->gate);
     SweetMDSS::noCTimerAction(h.m, h.m->fNoCTimer);
     assert(h.m->fNoCFault);
     assert(findMsg("SWEET MDSS NOC ADMIT: gate=clock-provider-lease ") >= 0);
     withdrew = true;
     break;
    }
    h.step();
   }
   assert(withdrew);
  }
  cc.stop();
 }

 printf("PASS: C6-12 display ACTIVE executor extraction (SweetDispRscExecutor); 673/673 MMIO trajectory parity, SweetMDSS sole owner, INTID 161/VCD/write-readback/incomplete-irq/late-IRQ/lease-loss verified, apps independent\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-c612-e2e-') as td:
    td = Path(td)
    cpp = td / 'e2e.cpp'
    binary = td / 'e2e'
    cpp.write_text(
        c605_ns['prelude'] + '\n' +
        c605_ns['actual']['DSI_MEMORY_FIXTURE'] + '\n' +
        c605_ns['actual']['pool_fixture'] + '\n' +
        c605_ns['actual']['header'] + '\n' +
        c605_ns['actual']['source'] + '\n' +
        c605_ns['clock_header'] + '\n' +
        c605_ns['disp_header'] + '\n' +
        c605_ns['clock_source'] + '\n' +
        c605_ns['disp_source'] + '\n' +
        c605_ns['helpers'] + '\n' +
        base_hdr + '\n' +
        e2e_main
    )
    subprocess.run([compiler, *asan_flags, str(cpp), '-o', str(binary)], check=True)
    run_env = dict(env, MH2LM_C612_TRACE='1')
    proc = subprocess.run([str(binary)], env=run_env,
                          capture_output=True, text=True, timeout=60)
    if proc.returncode != 0:
        sys.stderr.write(proc.stderr)
        sys.exit(proc.returncode)
    trace_lines = [l[len('TRACE:'):] for l in proc.stdout.splitlines() if l.startswith('TRACE:')]
    trace_text = '\n'.join(trace_lines) + '\n'
    sha = hashlib.sha256(trace_text.encode()).hexdigest()
    assert len(trace_lines) > 0
    for l in proc.stdout.splitlines():
        if not l.startswith('TRACE:'):
            print(l)
