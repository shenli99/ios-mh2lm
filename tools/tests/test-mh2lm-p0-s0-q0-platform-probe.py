#!/usr/bin/env python3
"""P0 / S0 / Q0 / G0 read-only platform hardware baseline probe host test.

Verifies:
  1. Static zero-write contract (only const volatile read, zero MMIO write
     helpers, zero secure GPII 0/2 physical offsets, wired in files.arm64
     and sweet_board.c).
  2. Full clocks-ON scenario: PDC banks/pins, apps_smmu SMR/S2CR/CBAR/targets
     (MDSS 0x800, QUPv3_2 SE 0x7a3, GPI 0x7b6, USB0 0x140, UFS 0x100),
     GCC QUPv3_2 -> wrapper 0xcc0000 + SE17 0xc80000 + HLOS GPII 1 0xc24000.
  3. Clock-gated safety: when either M_AHB or S_AHB has CLK_OFF (bit 31=1),
     0xcc0000 / 0xc80000 / 0xc24000 are NEVER mapped or read (0 SError risk).
  4. Map-failure fail-closed & balanced map/unmap with zero leaks.
  5. Every emitted console row fits strictly within the 254-byte serial budget.

Usage: test-mh2lm-p0-s0-q0-platform-probe.py EXTRACTED_XNU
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
probe_h = (arm / 'SweetPlatformProbe.h').read_text()
probe_cpp = (arm / 'SweetPlatformProbe.cpp').read_text()
board_c = (xnu / 'bsd/dev/sweet_board.c').read_text()
files_arm64 = (xnu / 'iokit/conf/files.arm64').read_text()

# ---- Static zero-write & wiring checks ----
assert 'iokit/Kernel/arm/SweetPlatformProbe.cpp' in files_arm64
assert 'sweet_platform_probe_run();' in board_c
assert '*(const volatile uint32_t *)' in probe_cpp
# Must have ZERO non-const volatile casts (no MMIO write path!)
assert '*(volatile' not in probe_cpp, 'non-const volatile cast forbidden in read-only probe'
# Must NEVER touch secure GPII 0 (0x00c20000) or GPII 2 (0x00c28000)
for forbidden in ('0x00c20000', '0xc20000', '0x00c28000', '0xc28000'):
    assert forbidden not in probe_cpp.lower(), f'forbidden secure GPII address {forbidden}'

probe_body = re.sub(r'^#include.*\n', '', probe_cpp, flags=re.M)
probe_body = re.sub(r'extern "C" vm_offset_t ml_io_map_unmappable[\s\S]*?extern "C" void ml_io_unmap.*?;', '', probe_body)
probe_body = probe_body.replace('ml_io_map_unmappable((vm_offset_t)phys, (vm_size_t)size, VM_WIMG_IO)', '0')
probe_body = probe_body.replace('ml_io_unmap(trunc_page(addr), round_page((vm_size_t)size + (addr & PAGE_MASK)));', '(void)addr;(void)size;')
probe_body = probe_body.replace('__asm__ volatile("dmb oshld" ::: "memory");', '')

harness = r'''
#define ARM64_BOARD_CONFIG_MH2LM 1
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using vm_offset_t = uintptr_t;
using vm_size_t = size_t;

static std::vector<std::string> gLogs;
static void IOLog(const char *fmt, ...) {
 char buf[1024];
 va_list ap;
 va_start(ap, fmt);
 int n = vsnprintf(buf, sizeof(buf), fmt, ap);
 va_end(ap);
 assert(n > 0 && (size_t)n < sizeof(buf));
 gLogs.emplace_back(buf);
}
#define SWEET_LOG_INFO(fmt, ...) IOLog("[INFO] " fmt, ##__VA_ARGS__)
#define SWEET_LOG_WARN(fmt, ...) IOLog("[WARN] " fmt, ##__VA_ARGS__)
#define SWEET_LOG_ERROR(fmt, ...) IOLog("[ERROR] " fmt, ##__VA_ARGS__)

''' + re.sub(r'^#include.*\n', '', probe_h, flags=re.M) + '\n' + probe_body + r'''

struct FakeBus {
 std::map<uint64_t, uint32_t> regs;
 std::map<uintptr_t, std::pair<uint64_t, uint32_t>> maps;
 uintptr_t nextVa = 0x10000000ULL;
 uint64_t failPhys = 0;
 bool touchedQup2 = false;
 bool touchedSe17 = false;
 bool touchedGpii1 = false;
 bool touchedSecureGpii = false;

 static uintptr_t mapRo(void *c, uint64_t phys, uint32_t size) {
  auto *b = static_cast<FakeBus *>(c);
  if (b->failPhys && phys == b->failPhys) return 0;
  if (phys == 0x00cc0000ULL) b->touchedQup2 = true;
  if (phys == 0x00c80000ULL) b->touchedSe17 = true;
  if (phys == 0x00c24000ULL) b->touchedGpii1 = true;
  if (phys == 0x00c20000ULL || phys == 0x00c28000ULL) b->touchedSecureGpii = true;
  uintptr_t va = b->nextVa;
  b->nextVa += 0x10000ULL;
  b->maps[va] = {phys, size};
  return va;
 }
 static void unmapRo(void *c, uintptr_t va, uint32_t size) {
  auto *b = static_cast<FakeBus *>(c);
  auto it = b->maps.find(va);
  assert(it != b->maps.end() && it->second.second == size);
  b->maps.erase(it);
 }
 static uint32_t read32(void *c, uintptr_t va, uint32_t off) {
  auto *b = static_cast<FakeBus *>(c);
  auto it = b->maps.find(va);
  assert(it != b->maps.end() && off + 4u <= it->second.second);
  uint64_t pa = it->second.first + off;
  auto rit = b->regs.find(pa);
  return rit != b->regs.end() ? rit->second : 0u;
 }
};

static bool hasLog(const std::string &needle) {
 for (auto &s : gLogs) if (s.find(needle) != std::string::npos) return true;
 return false;
}

static void checkAllLineLengths() {
 for (auto &s : gLogs) {
  size_t len = s.size();
  while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) --len;
  assert(len <= 254u);
  if (getenv("MH2LM_PROBE_DUMP")) printf("PROBE_ROW(%zuB):%s", len, s.c_str());
 }
}

int main() {
 /* ===== T1: Full clocks-ON realistic SM8150 snapshot ===== */
 {
  gLogs.clear();
  FakeBus bus;
  /* PDC: pin 1 enabled (SPMI cfg=4), pin 40 enabled (cfg=5), pins 6/7 disabled */
  bus.regs[0x0b220010ULL] = (1u << 1);
  bus.regs[0x0b220014ULL] = (1u << 8); /* pin 40 */
  bus.regs[0x0b220110ULL + 1u * 4u] = 4u;
  bus.regs[0x0b220110ULL + 6u * 4u] = 0u;
  bus.regs[0x0b220110ULL + 7u * 4u] = 0u;
  bus.regs[0x0b220110ULL + 40u * 4u] = 5u;

  /* apps_smmu: 128 SMRs, 56 CBs; MDSS 0x800->CB2, QUP2_GPI 0x7b6->bypass, USB0 0x140->CB5 */
  bus.regs[0x15000000ULL + 0x00u] = 0x00200400u;
  bus.regs[0x15000000ULL + 0x20u] = 0xf8800080u; /* num_smr=128 */
  bus.regs[0x15000000ULL + 0x24u] = 0x60000038u; /* num_cb=56 */
  bus.regs[0x15000000ULL + 0x28u] = 0x00004422u;
  bus.regs[0x15000000ULL + 0x48u] = 0u;
  /* SMR[0]: MDSS 0x800 -> type=0 CB2 */
  bus.regs[0x15000000ULL + 0x800u + 0u * 4u] = 0x80000800u;
  bus.regs[0x15000000ULL + 0xc00u + 0u * 4u] = 0x00000002u;
  /* SMR[1]: QUPv3_2 GPI 0x7b6 -> type=1 bypass */
  bus.regs[0x15000000ULL + 0x800u + 1u * 4u] = 0x800007b6u;
  bus.regs[0x15000000ULL + 0xc00u + 1u * 4u] = 0x00010000u;
  /* SMR[2]: USB0 0x140 (masked 0x0) -> type=0 CB5 */
  bus.regs[0x15000000ULL + 0x800u + 2u * 4u] = 0x80000140u;
  bus.regs[0x15000000ULL + 0xc00u + 2u * 4u] = 0x00000005u;
  bus.regs[0x15000000ULL + 0x1000u + 2u * 4u] = 0x00010000u; /* CB2 CBAR */
  bus.regs[0x15000000ULL + 0x1000u + 5u * 4u] = 0x00010000u; /* CB5 CBAR */

  /* GCC QUPv3_2 ON -> reads 0xcc0000, 0xc80000, 0xc24000 */
  bus.regs[0x0011e004ULL] = 0x00000000u; /* M_AHB ON */
  bus.regs[0x0011e008ULL] = 0x00000000u; /* S_AHB ON */
  bus.regs[0x0011e144ULL] = 0x00000000u; /* S0 ON */
  bus.regs[0x00152014ULL] = 0x00000016u;
  bus.regs[0x00cc0004ULL] = 0x20040000u; /* QUPV3_HW_VER */
  bus.regs[0x00c80040ULL] = 0x00000000u;
  bus.regs[0x00c80048ULL] = 0x00000011u;
  bus.regs[0x00c80068ULL] = 0x30020500u; /* proto=3 (I2C) */
  bus.regs[0x00c80258ULL] = 0x00000001u;
  bus.regs[0x00c80e24ULL] = 0x00000800u; /* FIFO fused off */
  bus.regs[0x00c80e28ULL] = 0x00000000u;
  bus.regs[0x00c24000ULL] = 0x10000002u; /* GPII 1 CH0 */
  bus.regs[0x00c24080ULL] = 0x1000000au; /* GPII 1 CH1 */
  bus.regs[0x00c25000ULL] = 0x10010002u; /* GPII 1 EV0 */

  /* C8-03a: Apps RSC DRV2 (8 TCS, 16 NCPT; slot 2 pre-populated for decode test) */
  bus.regs[0x18220000ULL + 0x00u] = 0x00020100u; /* DRV_ID */
  bus.regs[0x18220000ULL + 0x04u] = 0x00000001u; /* SOLVER_CONFIG */
  bus.regs[0x18220000ULL + 0x0cu] = (16u << 27) | (8u << 12); /* tcs=8, ncpt=16 */
  bus.regs[0x18220d00ULL + 0x00u] = 0x00000003u; /* TCS_IRQ_ENABLE */
  bus.regs[0x18220d00ULL + 0x04u] = 0x00000000u; /* TCS_IRQ_STATUS */
  bus.regs[0x18220d00ULL + 2u * 0x2a0u + 0x14u] = 0x00000000u; /* slot 2 ctrl */
  bus.regs[0x18220d00ULL + 2u * 0x2a0u + 0x18u] = 0x00000001u; /* slot 2 idle */
  bus.regs[0x18220d00ULL + 2u * 0x2a0u + 0x1cu] = 0x00000001u; /* slot 2 cmdEn=1 */
  bus.regs[0x18220d00ULL + 2u * 0x2a0u + 0x34u] = 0x00030010u; /* slot 2 cmd0 addr */
  bus.regs[0x18220d00ULL + 2u * 0x2a0u + 0x38u] = 0x00000003u; /* slot 2 cmd0 data */

  SweetPlatformProbeOps ops = {&bus, FakeBus::mapRo, FakeBus::unmapRo, FakeBus::read32};
  SweetPlatformProbeSummary sum{};
  sweet_platform_probe_execute(&ops, &sum);

  assert(bus.maps.empty());
  assert(!bus.touchedSecureGpii);
  assert(bus.touchedQup2 && bus.touchedSe17 && bus.touchedGpii1);
  assert(sum.pdcOk && sum.pdcEnabledCount == 2u);
  assert(sum.smmuOk && sum.smmuNumSmr == 128u && sum.smmuNumCb == 56u);
  assert(sum.smmuValidSmr == 3u && sum.smmuFreeCb == 54u);
  assert(sum.qupGccOk && sum.qupSe17Read && sum.gsiRead && sum.qupProto == 3u);
  assert(sum.rscTcsOk && sum.rscTcsCount == 8u && sum.rscNcpt == 16u && sum.rscNonEmptySlots == 1u);
  assert(sum.totalWrites == 0u && sum.totalReads > 300u);
  assert(hasLog("SWEET PDC PROBE: base=0xb220000 banks=0x2,0x100,0,0 enabled=2 writes=0"));
  assert(hasLog("SWEET SMMU PROBE: targets mdss=i0:t0:cb2 qup2-se=none qup2-gpi=i1:t1:cb0 usb0=i2:t0:cb5 ufs=none"));
  assert(hasLog("SWEET QUPV3 PROBE: wrap2 ver=0x20040000 se17=0xc80000 st=0 mclk=0x11 fw=0x30020500 proto=3 dma=0x1 hwp0=0x800 hwp1=0 writes=0"));
  assert(hasLog("SWEET GSI PROBE: gpi2=0xc00000 gpii=1 ch0=0x10000002 ch1=0x1000000a ev0=0x10010002 "));
  assert(hasLog("SWEET RSC TCS PROBE: planID=C8-03a drv=2 id=0x20100 solver=0x1 tcs=8 ncpt=16 irq-en=0x3 irq-st=0 writes=0"));
  assert(hasLog("s2:c=0,st=0x1,en=0x1,a0=0x30010,d0=0x3"));
  assert(hasLog("SWEET PLATFORM PROBE: planID=P0S0Q0G0 result=0 pdc=1 smmu=1 qupv3=1 gsi=1 "));
  checkAllLineLengths();
 }

 /* ===== T2: Clock-gated safety (M_AHB or S_AHB CLK_OFF forbids QUPv3/SE17/GSI reads) ===== */
 for (int which = 0; which < 2; ++which) {
  gLogs.clear();
  FakeBus bus;
  bus.regs[0x0011e004ULL] = (which == 0) ? 0x80000000u : 0x0u;
  bus.regs[0x0011e008ULL] = (which == 1) ? 0x80000000u : 0x0u;
  bus.regs[0x0011e144ULL] = 0x80000000u;
  SweetPlatformProbeOps ops = {&bus, FakeBus::mapRo, FakeBus::unmapRo, FakeBus::read32};
  SweetPlatformProbeSummary sum{};
  sweet_platform_probe_execute(&ops, &sum);
  assert(bus.maps.empty());
  assert(!bus.touchedQup2 && !bus.touchedSe17 && !bus.touchedGpii1 && !bus.touchedSecureGpii);
  assert(sum.qupGccOk && !sum.qupSe17Read && !sum.gsiRead && sum.totalWrites == 0u);
  assert(hasLog("SWEET QUPV3 PROBE: wrap2-clocks-off; skipped 0xcc0000/0xc80000 reads safely (writes=0)"));
  assert(hasLog("SWEET GSI PROBE: gpi2-clocks-off; skipped gpii=1 reads safely (writes=0)"));
  checkAllLineLengths();
 }

 /* ===== T3: Map failure fail-closed & balanced unmap ===== */
 {
  gLogs.clear();
  FakeBus bus;
  bus.failPhys = 0x15000000ULL;
  SweetPlatformProbeOps ops = {&bus, FakeBus::mapRo, FakeBus::unmapRo, FakeBus::read32};
  SweetPlatformProbeSummary sum{};
  sweet_platform_probe_execute(&ops, &sum);
  assert(bus.maps.empty() && sum.pdcOk && !sum.smmuOk && sum.totalWrites == 0u);
  assert(hasLog("SWEET SMMU PROBE: base=0x15000000 map-failed writes=0"));
  checkAllLineLengths();
 }

 printf("PASS: P0/S0/Q0/G0 read-only platform baseline probe (0-write contract, PDC banks/pins, apps_smmu SMR/S2CR/CBAR/target SID matching, GCC clock-gated QUPv3_2/SE17/HLOS-GPII-1 reads, secure GPII 0/2 untouched, balanced map/unmap, and <=254B console budget)\n");
 return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='mh2lm-p0s0q0-') as temp:
    cpp = Path(temp) / 'test.cpp'
    cpp.write_text(harness)
    binary = Path(temp) / 'test'
    subprocess.run([os.environ.get('CXX', 'clang++-19'), '-std=c++17', '-g',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                    str(cpp), '-o', str(binary)], check=True)
    env = dict(os.environ)
    env['ASAN_OPTIONS'] = env.get('ASAN_OPTIONS', '') + ':detect_leaks=0'
    env['UBSAN_OPTIONS'] = env.get('UBSAN_OPTIONS', '') + ':halt_on_error=1:print_stacktrace=1'
    subprocess.run([str(binary)], check=True, env=env, timeout=60)
