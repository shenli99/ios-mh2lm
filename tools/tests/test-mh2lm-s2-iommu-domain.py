#!/usr/bin/env python3
"""S2 host test: IOQcomIommuDomain ARMv8-A 4K Stage-1 page-table engine
(L1/L2/L3, Normal-NC/Normal-WB/Device-nGnRnE, overlap refusal, OOM atomic rollback,
empty table pruning, zero page/heap leaks, Bypass mode, context regs, 6/6 mutations).

Usage: test-mh2lm-s2-iommu-domain.py EXTRACTED_XNU
"""
from pathlib import Path
import os, re, subprocess, sys, tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

root = Path(sys.argv[1]).resolve()
dom_h = (root / 'iokit/Kernel/arm/IOQcomIommuDomain.h').read_text()
dom_cpp = (root / 'iokit/Kernel/arm/IOQcomIommuDomain.cpp').read_text()
files_arm64 = (root / 'iokit/conf/files.arm64').read_text()

assert 'iokit/Kernel/arm/IOQcomIommuDomain.cpp' in files_arm64
for banned in ('volatile uint32_t *', 'ml_io_map'):
    assert banned not in dom_cpp, f'S2 must stay pure software; found {banned!r}'

def strip_includes(txt):
    return re.sub(r'^#include .*$', '', txt, flags=re.M)

def run_test(tu_cpp, label, expect_pass=True):
    prelude = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#define ARM64_BOARD_CONFIG_MH2LM 1
using IOReturn = int;
static constexpr int kIOReturnSuccess=0, kIOReturnNotReady=1, kIOReturnNotPermitted=2,
    kIOReturnIOError=3, kIOReturnBadArgument=4, kIOReturnNoMemory=5, kIOReturnBusy=6,
    kIOReturnNotFound=7, kIOReturnUnsupported=8;
static size_t gHeapAllocs = 0, gHeapFrees = 0;
static void *IOMalloc(size_t sz) { gHeapAllocs++; return std::malloc(sz); }
static void IOFree(void *p, size_t) { if (p) { gHeapFrees++; std::free(p); } }
'''
    harness = r'''
struct FakePagePool {
    uint64_t nextPa = 0x80000000ULL;
    size_t allocs = 0, frees = 0, cleans = 0;
    int failAfter = -1;
};

static bool poolAlloc(void *ctx, uint64_t **vaOut, uint64_t *paOut, void **cookieOut) {
    auto *p = static_cast<FakePagePool *>(ctx);
    if (p->failAfter >= 0 && (int)p->allocs >= p->failAfter) return false;
    void *mem = std::aligned_alloc(4096, 4096);
    if (!mem) return false;
    p->allocs++;
    *vaOut = static_cast<uint64_t *>(mem);
    *paOut = p->nextPa;
    p->nextPa += 4096ULL;
    *cookieOut = mem;
    return true;
}
static void poolFree(void *ctx, uint64_t *, uint64_t, void *cookie) {
    auto *p = static_cast<FakePagePool *>(ctx);
    p->frees++;
    std::free(cookie);
}
static void poolClean(void *ctx, const void *, size_t) {
    static_cast<FakePagePool *>(ctx)->cleans++;
}

int main() {
    FakePagePool pool;
    IOQcomIommuPageOps ops{&pool, poolAlloc, poolFree, poolClean};

    /* T1: Stage-1 map/translate/unmap across 2MB L2 & 1GB L1 boundaries + attributes */
    {
        IOQcomIommuDomain dom;
        assert(dom.init(kIOQcomIommuDomainStage1, 0x0017u, &ops) == kIOReturnSuccess);
        assert(dom.init(kIOQcomIommuDomainStage1, 0x0017u, &ops) == kIOReturnBusy);

        /* Map QUPv3_2 IOVA window 0x100000 (16 KB Normal-NC RW) */
        assert(dom.map(0x100000ULL, 0x90000000ULL, 4 * 4096ULL,
            kIOQcomIommuProtRead | kIOQcomIommuProtWrite) == kIOReturnSuccess);
        uint64_t pa = 0, pte = 0;
        assert(dom.translate(0x102345ULL, &pa, &pte) == kIOReturnSuccess);
        assert(pa == 0x90002345ULL);
        assert((pte & kIOQcomPteApRdOnly) == 0ULL);
        assert(((pte >> kIOQcomPteAttrShift) & 7ULL) == kIOQcomIommuAttrNormalNC);
        assert((pte & kIOQcomPteAf) && (pte & kIOQcomPteNg) && (pte & kIOQcomPtePxn) && (pte & kIOQcomPteUxn));

        /* Map Device RO page across 1GB boundary */
        assert(dom.map(0x40000000ULL, 0x00c80000ULL, 4096ULL,
            kIOQcomIommuProtRead | kIOQcomIommuMemDevice) == kIOReturnSuccess);
        assert(dom.translate(0x40000040ULL, &pa, &pte) == kIOReturnSuccess);
        assert(pa == 0x00c80040ULL);
        assert((pte & kIOQcomPteApRdOnly) != 0ULL);
        assert(((pte >> kIOQcomPteAttrShift) & 7ULL) == kIOQcomIommuAttrDevice);

        /* Map Normal-WB RW page */
        assert(dom.map(0x200000ULL, 0xa0000000ULL, 4096ULL,
            kIOQcomIommuProtRead | kIOQcomIommuProtWrite | kIOQcomIommuMemCacheable) == kIOReturnSuccess);
        assert(dom.translate(0x200000ULL, &pa, &pte) == kIOReturnSuccess);
        assert(((pte >> kIOQcomPteAttrShift) & 7ULL) == kIOQcomIommuAttrNormalWB);

        /* Context bank register image check */
        IOQcomIommuContextRegs regs{};
        assert(dom.buildContextRegs(&regs) == kIOReturnSuccess);
        assert(!regs.bypass && regs.asid == 0x0017u);
        assert((regs.ttbr0 >> 48) == 0x0017u && (regs.ttbr0 & kIOQcomPteAddrMask) == dom.rootTablePa());
        assert((regs.tcr & 0x3fu) == 25u && regs.mair0 == kIOQcomIommuMair0Value && (regs.sctlr & 1u));

        /* T2: Overlap & invalid argument refusals (must not disturb existing mappings) */
        assert(dom.map(0x101000ULL, 0xb0000000ULL, 4096ULL, kIOQcomIommuProtRead) == kIOReturnBusy);
        assert(dom.map(0x0ff000ULL, 0xb0000000ULL, 8192ULL, kIOQcomIommuProtRead) == kIOReturnBusy);
        assert(dom.translate(0x0ff000ULL, &pa) == kIOReturnNotFound);
        assert(dom.map(0x300001ULL, 0xb0000000ULL, 4096ULL, kIOQcomIommuProtRead) == kIOReturnBadArgument);
        assert(dom.map(0x300000ULL, 0xb0000000ULL, 0ULL, kIOQcomIommuProtRead) == kIOReturnBadArgument);
        assert(dom.map(0x300000ULL, 0xb0000000ULL, 4096ULL, kIOQcomIommuProtWrite) == kIOReturnBadArgument);
        assert(dom.map(0x300000ULL, 0xb0000000ULL, 4096ULL,
            kIOQcomIommuProtRead | kIOQcomIommuMemDevice | kIOQcomIommuMemCacheable) == kIOReturnBadArgument);
        assert(dom.map(kIOQcomIommuMaxIova, 0xb0000000ULL, 4096ULL, kIOQcomIommuProtRead) == kIOReturnBadArgument);

        /* T3: Unmap validation + empty L3/L2 pruning */
        assert(dom.unmap(0x100000ULL, 5 * 4096ULL) == kIOReturnNotFound); /* partial unmapped refused */
        assert(dom.translate(0x100000ULL, &pa) == kIOReturnSuccess);
        assert(dom.unmap(0x40000000ULL, 4096ULL) == kIOReturnSuccess);
        IOQcomIommuDomainStats st{};
        dom.copyStats(&st);
        assert(st.l2Tables == 1u && st.l3Tables == 2u && st.mappedPages == 5u && st.tlbiGeneration == 1u);
        assert(dom.unmap(0x100000ULL, 4 * 4096ULL) == kIOReturnSuccess);
        assert(dom.unmap(0x200000ULL, 4096ULL) == kIOReturnSuccess);
        dom.copyStats(&st);
        assert(st.l2Tables == 0u && st.l3Tables == 0u && st.mappedPages == 0u && st.tlbiGeneration == 3u);

        /* T4: OOM mid-map rolls back atomically with zero leaked pages */
        size_t allocsBefore = pool.allocs;
        /* Crossing 2MB boundary needs 1 L2 + 2 L3 = 3 tables; fail on 3rd allocation */
        pool.failAfter = (int)(allocsBefore + 2);
        assert(dom.map(0x1ff000ULL, 0xc0000000ULL, 8192ULL, kIOQcomIommuProtRead) == kIOReturnNoMemory);
        pool.failAfter = -1;
        dom.copyStats(&st);
        assert(st.mappedPages == 0u && st.l2Tables == 0u && st.l3Tables == 0u);
        assert(dom.translate(0x1ff000ULL, &pa) == kIOReturnNotFound);
    }
    assert(pool.allocs == pool.frees && pool.cleans > 0u);
    assert(gHeapAllocs == gHeapFrees);

    /* T5: Explicit Bypass domain */
    {
        IOQcomIommuDomain byp;
        assert(byp.init(kIOQcomIommuDomainBypass, 0, nullptr) == kIOReturnSuccess);
        uint64_t pa = 0;
        assert(byp.translate(0x98765432ULL, &pa) == kIOReturnSuccess && pa == 0x98765432ULL);
        assert(byp.map(0x100000ULL, 0x100000ULL, 4096ULL, kIOQcomIommuProtRead) == kIOReturnUnsupported);
        IOQcomIommuContextRegs regs{};
        assert(byp.buildContextRegs(&regs) == kIOReturnSuccess && regs.bypass && (regs.sctlr & 1u) == 0u);
    }

    std::printf("PASS: S2 IOQcomIommuDomain (%s)\n", "''' + label + r'''");
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix='mh2lm-s2-dom-') as d:
        src = Path(d) / 'test.cpp'
        binp = Path(d) / 'test'
        src.write_text(prelude + strip_includes(dom_h) + '\n' + strip_includes(tu_cpp) + '\n' + harness)
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-O1', '-g',
                        '-fsanitize=address,undefined', str(src), '-o', str(binp)], check=True)
        res = subprocess.run([str(binp)], env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'),
                             capture_output=True, text=True)
        if expect_pass:
            if res.returncode != 0:
                sys.stderr.write(res.stdout + res.stderr)
                raise AssertionError(f'{label} failed rc={res.returncode}')
            print(res.stdout.strip())
        else:
            assert res.returncode != 0, f'MUTATION SURVIVED: {label}'
            print(f'KILLED mutation: {label} (rc={res.returncode})')

run_test(dom_cpp, 'baseline-T1-T5', expect_pass=True)

mutations = [
    ('M1_skip_overlap_check',
     'if (isMappedPage(iova + (p << kIOQcomIommuPageShift))) {\n\t\t\treturn kIOReturnBusy;\n\t\t}',
     'if (false) { return kIOReturnBusy; }'),
    ('M2_skip_oom_rollback',
     'for (uint64_t r = 0; r < p; ++r) {\n\t\t\t\tunmapOnePageUnchecked(iova + (r << kIOQcomIommuPageShift));\n\t\t\t}',
     '(void)p;'),
    ('M3_skip_empty_l3_prune',
     'if (l3->liveEntries == 0u) {',
     'if (false && l3->liveEntries == 0u) {'),
    ('M4_drop_rdonly_bit',
     'if ((flags & kIOQcomIommuProtWrite) == 0u) {\n\t\tpte |= kIOQcomPteApRdOnly;\n\t}',
     '(void)flags;'),
    ('M5_skip_unmap_prescan',
     'if (!isMappedPage(iova + (p << kIOQcomIommuPageShift))) {\n\t\t\treturn kIOReturnNotFound;\n\t\t}',
     'if (false) { return kIOReturnNotFound; }'),
    ('M6_wrong_t0sz',
     'out->tcr   = (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8) | 25u;',
     'out->tcr   = (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8) | 16u;'),
]
for mname, old, new in mutations:
    assert old in dom_cpp, f'missing anchor for {mname}'
    run_test(dom_cpp.replace(old, new, 1), mname, expect_pass=False)

print('ALL S2 IOQcomIommuDomain tests + 6/6 mutations PASSED')
