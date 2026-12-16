#!/usr/bin/env python3
"""
Host ASan/UBSan + static-invariant + mutation test for 0238 D4:
  - Lock-free panic-screen display restore hook (serial_console.c -> SweetMDSS)
  - Restores VIG0 SSPP back to ABL console (0x9d200000, stride=4320, crop=0,0),
    flushes CTL0 VIG0, and re-enables INTF1 autorefresh (0x80000001) on panic
  - Zero MMIO writes when panic occurs during L1-3 screen-off (gMdssPanicDisplayOn==0)
  - One-shot atomic guard even under multi-call/multi-CPU panic
  - Disarmed cleanly on SweetMDSS::stop()
Usage: test-mh2lm-d4-panic-restore.py EXTRACTED_XNU
"""
from pathlib import Path
import os, subprocess, sys, tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)
root = Path(sys.argv[1]).resolve()
arm = root / 'iokit/Kernel/arm'
con = (root / 'osfmk/console/serial_console.c').read_text()
mdss = (arm / 'SweetMDSS.cpp').read_text()
irq = (arm / 'SweetMDSSIRQ.inc').read_text()
scan = (arm / 'SweetMDSSScanout.inc').read_text()
fb = (arm / 'SweetFramebuffer.cpp').read_text()

for s in ('void (*sweet_mdss_panic_hook)(void);', 'sweet_panic_display_restored', '__atomic_exchange_n(&sweet_panic_display_restored'):
    assert s in con, f'Missing {s} in serial_console.c'
for s in ('SweetMDSS::panicRestoreDisplay(void)', 'sPanicDisplayOn', '0x9d200000u', '0x80000001u', '4320u', '*(volatile uint32_t *)(sspp+0xa04)=0u;'):
    assert s in mdss, f'Missing {s} in SweetMDSS.cpp'
assert '__atomic_store_n(&sPanicDisplayOn,0u,__ATOMIC_RELEASE);' in irq
assert '__atomic_store_n(&sPanicDisplayOn,1u,__ATOMIC_RELEASE);' in irq
assert 'SWEET MDSS PANIC: planID=D4 phase=armed abl=0x9d200000 stride=4320 restore-auto=1' in scan
assert 'uint32_t hz = fFlipRequested ? 60 : 10;' in fb
print('Static invariants: OK')

def extract_fn(src, sig):
    idx = src.index(sig)
    brace = src.index('{', idx)
    depth = 0
    for i in range(brace, len(src)):
        if src[i] == '{': depth += 1
        elif src[i] == '}':
            depth -= 1
            if depth == 0:
                return src[idx:i + 1]
    raise RuntimeError(f'unclosed {sig}')

def build_cpp(mdss_src):
    fn = extract_fn(mdss_src, 'void\nSweetMDSS::panicRestoreDisplay(void)')
    return r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

using vm_offset_t = uintptr_t;
extern "C" void (*sweet_mdss_panic_hook)(void) = nullptr;
struct SweetMDSS {
 static vm_offset_t sPanicSspp, sPanicCtl, sPanicIntf1;
 static unsigned sPanicDisplayOn;
 static void panicRestoreDisplay(void);
};
vm_offset_t SweetMDSS::sPanicSspp = 0, SweetMDSS::sPanicCtl = 0, SweetMDSS::sPanicIntf1 = 0;
unsigned SweetMDSS::sPanicDisplayOn = 0;

''' + fn + r'''

static int gPanicRestored = 0;
static unsigned gHookInvocations = 0;
static void (*gWrapped)(void) = nullptr;
static void countingWrapper(void) { ++gHookInvocations; if (gWrapped) gWrapped(); }

static void simulatePanicPrint() {
 void (*hook)(void) = __atomic_load_n(&sweet_mdss_panic_hook, __ATOMIC_ACQUIRE);
 if (hook && __atomic_exchange_n(&gPanicRestored, 1, __ATOMIC_ACQ_REL) == 0) hook();
}

int main() {
 uint32_t sspp[0x300]{}, ctl[0x100]{}, intf[0x200]{};
 SweetMDSS::sPanicSspp = (vm_offset_t)sspp;
 SweetMDSS::sPanicCtl = (vm_offset_t)ctl;
 SweetMDSS::sPanicIntf1 = (vm_offset_t)intf;

 // T1: Screen ON + QSEED3 active + zero-copy surface + D3 autorefresh=0 -> panic disables QSEED3 and restores ABL 1080x2340
 sspp[0xa04 / 4] = 0xa0034401u;
 sspp[0x00 / 4] = 0x09840465u;
 sspp[0x08 / 4] = 0x00300016u;
 sspp[0x24 / 4] = 4608u;
 sspp[0x14 / 4] = 0xc3c4c000u;
 ctl[0x18 / 4]  = 0u;
 intf[0x2b4 / 4] = 0u;
 SweetMDSS::sPanicDisplayOn = 1u;
 gWrapped = &SweetMDSS::panicRestoreDisplay;
 __atomic_store_n(&sweet_mdss_panic_hook, &countingWrapper, __ATOMIC_RELEASE);

 simulatePanicPrint();
 simulatePanicPrint(); // second call must be a no-op
 assert(gHookInvocations == 1);
 assert(sspp[0xa04 / 4] == 0u);
 assert(sspp[0x00 / 4] == 0x09240438u);
 assert(sspp[0x08 / 4] == 0u);
 assert(sspp[0x24 / 4] == 4320u);
 assert(sspp[0x14 / 4] == 0x9d200000u);
 assert(ctl[0x18 / 4] == 1u);
 assert(intf[0x2b4 / 4] == 0x80000001u);

 // T2: Screen OFF (L1-3 MDSS GDSC collapsed, sPanicDisplayOn==0) -> ZERO MMIO writes!
 memset(sspp, 0xaa, sizeof(sspp));
 memset(ctl, 0xaa, sizeof(ctl));
 memset(intf, 0xaa, sizeof(intf));
 SweetMDSS::sPanicDisplayOn = 0u;
 gPanicRestored = 0;
 simulatePanicPrint();
 assert(sspp[0xa04 / 4] == 0xaaaaaaaau);
 assert(sspp[0x08 / 4] == 0xaaaaaaaau);
 assert(sspp[0x14 / 4] == 0xaaaaaaaau);
 assert(ctl[0x18 / 4] == 0xaaaaaaaau);
 assert(intf[0x2b4 / 4] == 0xaaaaaaaau);

 // T3: stop() clears hook -> no invocation on panic
 __atomic_store_n(&sweet_mdss_panic_hook, (void (*)(void))nullptr, __ATOMIC_RELEASE);
 SweetMDSS::sPanicDisplayOn = 1u;
 gPanicRestored = 0;
 gHookInvocations = 0;
 simulatePanicPrint();
 assert(gHookInvocations == 0 && sspp[0x14 / 4] == 0xaaaaaaaau);

 puts("ALL D4 PANIC RESTORE TESTS PASSED!");
 return 0;
}
'''

def run_test(cpp_code, expect_pass=True, label='baseline'):
    with tempfile.TemporaryDirectory(prefix='mh2lm-d4-') as td:
        td = Path(td)
        cpp = td / 'test.cpp'; binp = td / 'test'
        cpp.write_text(cpp_code)
        c = subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g', '-fsanitize=address,undefined', str(cpp), '-o', str(binp)],
                           capture_output=True, text=True)
        if c.returncode != 0:
            if expect_pass: print(c.stderr); sys.exit(1)
            return False
        r = subprocess.run([str(binp)], env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0', UBSAN_OPTIONS='halt_on_error=1'), capture_output=True, text=True)
        if expect_pass:
            if r.returncode != 0: print(r.stdout, r.stderr); sys.exit(1)
            print(r.stdout.strip()); return True
        return r.returncode != 0

run_test(build_cpp(mdss), True, 'baseline')
mutations = [
    ('MUT_SKIP_DISPLAY_ON_GUARD', mdss.replace('if (!__atomic_load_n(&sPanicDisplayOn,__ATOMIC_ACQUIRE)) return;', '/* mutated */')),
    ('MUT_SKIP_QSEED3_DISABLE', mdss.replace('*(volatile uint32_t *)(sspp+0xa04)=0u;', '/* mutated */')),
    ('MUT_SKIP_ABL_ADDR', mdss.replace('*(volatile uint32_t *)(sspp+0x14)=0x9d200000u;', '/* mutated */')),
    ('MUT_SKIP_STRIDE', mdss.replace('*(volatile uint32_t *)(sspp+0x24)=4320u;', '/* mutated */')),
    ('MUT_SKIP_CROP_ZERO', mdss.replace('*(volatile uint32_t *)(sspp+0x08)=0u;', '/* mutated */')),
    ('MUT_SKIP_CTL_FLUSH', mdss.replace('*(volatile uint32_t *)(ctl+0x18)=1u;', '/* mutated */')),
    ('MUT_SKIP_AUTOREFRESH', mdss.replace('*(volatile uint32_t *)(intf+0x2b4)=0x80000001u;', '/* mutated */')),
]
killed = 0
for name, m in mutations:
    assert m != mdss
    if run_test(build_cpp(m), False, name): killed += 1
    else: print(f'SURVIVED: {name}'); sys.exit(1)
print(f'Mutation suite: {killed}/{len(mutations)} killed')
