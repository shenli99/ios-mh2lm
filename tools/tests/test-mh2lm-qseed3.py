#!/usr/bin/env python3
"""
Host ASan/UBSan + static-invariant + mutation test for SM8150 VIG0 QSEED3
bilinear scaling (1125x2436 -> 1080x2340) and SweetHID touch normalization.
Usage: test-mh2lm-qseed3.py EXTRACTED_XNU
"""
from pathlib import Path
import subprocess, sys, tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

root = Path(sys.argv[1]).resolve()
arm = root / "iokit/Kernel/arm"
hdr_src = (arm / "SweetMDSSQseed3.h").read_text()

# 1. Static invariants across MDSS, Framebuffer, and HID
mdss = (arm / "SweetMDSS.cpp").read_text()
pipe = (arm / "SweetMDSSPipeline.inc").read_text()
scan = (arm / "SweetMDSSScanout.inc").read_text()
life = (arm / "SweetMDSSLifecycle.inc").read_text()
fb = (arm / "SweetFramebuffer.cpp").read_text()
fbscan = (arm / "SweetFBScanout.inc").read_text()
hid = (arm / "hid/SweetHID.cpp").read_text()

for needle in ('#include "SweetMDSSQseed3.h"', 'PE_parse_boot_argn("sweetqseed"', '*(volatile uint32_t *)(sspp+0xa04)=0u;', '*(volatile uint32_t *)(sspp+0x00)=0x09240438u;'):
    assert needle in mdss, f"Missing {needle} in SweetMDSS.cpp"
for needle in ('SweetMDSS::programVIG0Geometry(bool useQseed)', 'sweetMdssComputeQseed3Bilinear', 'kSweetQseed3RegOpMode', 'programVIG0Geometry(fQseedEnabled);'):
    assert needle in pipe, f"Missing {needle} in SweetMDSSPipeline.inc"
assert 's->programVIG0Geometry(s->fQseedEnabled);' in scan
assert 'programVIG0Geometry(fQseedEnabled);' in life
for needle in ('PE_parse_boot_argn("sweetqseed"', 'CleanPoC_DcacheRegion((vm_offset_t)zva, 2436u * 4608u);', 'fQseedActive ? 0u : 22u'):
    assert needle in fb, f"Missing {needle} in SweetFramebuffer.cpp"
assert '0x09840465u' in fbscan
for needle in ('#include "../SweetMDSSQseed3.h"', 'PE_parse_boot_argn("sweetqseed"', 'sweetHidNormalizeTouch('):
    assert needle in hid, f"Missing {needle} in SweetHID.cpp"
print("PASS: QSEED3 static invariants across MDSS, Framebuffer, PanicRestore & HID")

HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "SweetMDSSQseed3.h"

int main(void) {
    /* T1: SM8150 VIG0 QSEED3 v1.0.4 (1125x2436 -> 1080x2340) */
    SweetMDSSQseed3Regs r = {};
    assert(sweetMdssComputeQseed3Bilinear(1125u, 2436u, 1080u, 2340u, 0x1004u, &r));
    assert(r.srcSize == 0x09840465u);
    assert(r.srcXY == 0u);
    assert(r.outSize == 0x09240438u);
    assert(r.phaseStepH == 0x00215555u);
    assert(r.phaseStepV == 0x00215015u);
    assert(r.preload == 0x03040304u);
    assert(!r.legacyVer1002);
    /* BIT(0) | (3<<16) | BIT(31) | BIT(14) | BIT(10) | (1<<29) = 0xa0034401 */
    assert(r.opMode == 0xa0034401u);

    /* T2: Legacy QSEED3 v1.0.2 shifts alpha filter to bit 30 and uses packed PHASE_INIT */
    SweetMDSSQseed3Regs r2 = {};
    assert(sweetMdssComputeQseed3Bilinear(1125u, 2436u, 1080u, 2340u, 0x1002u, &r2));
    assert(r2.legacyVer1002);
    assert(r2.preload == 0x03040304u);
    assert(r2.opMode == 0xc0034401u);

    /* T3: QSEED4 v3.0.0 uses v_preload=2 */
    SweetMDSSQseed3Regs r4 = {};
    assert(sweetMdssComputeQseed3Bilinear(1125u, 2436u, 1080u, 2340u, 0x3000u, &r4));
    assert(!r4.legacyVer1002);
    assert(r4.preload == 0x02040204u);
    assert(r4.opMode == 0xa0034401u);

    /* T4: Bounds and degenerate ratio rejection */
    assert(!sweetMdssComputeQseed3Bilinear(0u, 2436u, 1080u, 2340u, 0x1004u, &r));
    assert(!sweetMdssComputeQseed3Bilinear(1125u, 2436u, 0u, 2340u, 0x1004u, &r));
    assert(!sweetMdssComputeQseed3Bilinear(5000u, 2436u, 1080u, 2340u, 0x1004u, &r)); /* >4x downscale */
    assert(!sweetMdssComputeQseed3Bilinear(1125u, 2436u, 1080u, 2340u, 0x1004u, nullptr));

    /* T5: Touch normalization in QSEED3 full-screen mode (1080x2340 -> [0, 1)) */
    int32_t nx = -1, ny = -1;
    sweetHidNormalizeTouch(0, 0, 1080u, 2340u, 1125u, 2436u, 22, 48, true, &nx, &ny);
    assert(nx == 0 && ny == 0);
    sweetHidNormalizeTouch(540, 1170, 1080u, 2340u, 1125u, 2436u, 22, 48, true, &nx, &ny);
    assert(nx == 32768 && ny == 32768);
    sweetHidNormalizeTouch(1079, 2339, 1080u, 2340u, 1125u, 2436u, 22, 48, true, &nx, &ny);
    assert(nx == (int32_t)(((int64_t)1079 << 16) / 1080));
    assert(ny == (int32_t)(((int64_t)2339 << 16) / 2340));
    /* Clamping out-of-range coordinates */
    sweetHidNormalizeTouch(-10, 9999, 1080u, 2340u, 1125u, 2436u, 22, 48, true, &nx, &ny);
    assert(nx == 0 && ny == (int32_t)(((int64_t)2339 << 16) / 2340));

    /* T6: Touch normalization in legacy crop fallback mode (sweetqseed=0) */
    sweetHidNormalizeTouch(0, 0, 1080u, 2340u, 1125u, 2436u, 22, 48, false, &nx, &ny);
    assert(nx == (int32_t)(((int64_t)22 << 16) / 1125));
    assert(ny == (int32_t)(((int64_t)48 << 16) / 2436));
    sweetHidNormalizeTouch(540, 1170, 1080u, 2340u, 1125u, 2436u, 22, 48, false, &nx, &ny);
    assert(nx == (int32_t)(((int64_t)562 << 16) / 1125));
    assert(ny == (int32_t)(((int64_t)1218 << 16) / 2436));

    printf("PASS: QSEED3 bilinear registers + SweetHID touch normalization verified\n");
    return 0;
}
"""

def run_case(td: Path, hdr: str, tag: str) -> int:
    td.mkdir(parents=True, exist_ok=True)
    (td / "SweetMDSSQseed3.h").write_text(hdr)
    (td / "harness.cpp").write_text(HARNESS)
    exe = td / f"test_{tag}"
    c = subprocess.run([
        "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-I", str(td),
        str(td / "harness.cpp"), "-o", str(exe)
    ], capture_output=True, text=True)
    if c.returncode != 0:
        print(f"COMPILE FAIL ({tag}):\n{c.stderr}", file=sys.stderr)
        return 99
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
    if tag == "baseline":
        print(r.stdout.strip())
        if r.returncode != 0:
            print(r.stderr, file=sys.stderr)
    return r.returncode

with tempfile.TemporaryDirectory(prefix="qseed3-") as tmp:
    td = Path(tmp)
    assert run_case(td / "base", hdr_src, "baseline") == 0

    mutations = [
        ("M1_wrong_phase_shift", hdr_src.replace("kSweetQseed3PhaseStepShift    = 21u,", "kSweetQseed3PhaseStepShift    = 20u,")),
        ("M2_missing_non_dx_bit14", hdr_src.replace("(1u << 14) |", "0u |")),
        ("M3_missing_alpha_bit10", hdr_src.replace("(1u << 10);", "0u;")),
        ("M4_wrong_v1002_alpha_shift", hdr_src.replace("<< 30;", "<< 29;")),
        ("M5_wrong_qseed4_preload", hdr_src.replace("kSweetQseed4PreloadV          = 2u,", "kSweetQseed4PreloadV          = 3u,")),
        ("M6_skip_ratio_check", hdr_src.replace("if (srcW > dstW * 4u || srcH > dstH * 4u || dstW > srcW * 20u || dstH > srcH * 20u) {", "if (false) {")),
        ("M7_wrong_qseed_touch_div", hdr_src.replace("*nxOut = (int32_t)(((int64_t)x << 16) / (int64_t)panelW);", "*nxOut = (int32_t)(((int64_t)(x + offX) << 16) / (int64_t)logicalW);")),
    ]
    for name, mh in mutations:
        assert mh != hdr_src, f"Mutation {name} did not apply!"
        rc = run_case(td / name, mh, name)
        assert rc != 0, f"SURVIVED mutation: {name}"
        print(f"KILLED mutation: {name} (rc={rc})")

print(f"ALL QSEED3 + SweetHID tests + {len(mutations)}/{len(mutations)} mutations PASSED!")
