#!/usr/bin/env python3
"""
Host ASan/UBSan + static-invariant + 12-mutation test for B7 Baseband Driver
IOKit Standardization & Low-Power Optimization:
  1. ADT matching for IOQcomBaseband (/arm-io/baseband, baseband,n41) & symmetric lifecycle
  2. Zero hidden polling (0 sleepMsUnint, 0 IOSleep) & IOWorkLoop/IOFilterInterruptEventSource/IOTimerEventSource
  3. Standard 2-state IOKit Power Management (PIL, IPA, Baseband) & IPA BCM gating + StartDevice/StopDevice
  4. ADT data-driven IPA regions/SIDs/IOVA, PIL carveout overrides, and single IOQcomBasebandPolicy.h
Usage: test-mh2lm-b7-bb-std.py EXTRACTED_XNU
"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import subprocess, sys, tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

root = Path(sys.argv[1]).resolve()
arm = root / "iokit/Kernel/arm"

kct     = (root / "iokit/KernelConfigTables.cpp").read_text()
bb_h    = (arm / "IOQcomBaseband.h").read_text()
bb_cpp  = (arm / "IOQcomBaseband.cpp").read_text()
pol_h   = (arm / "IOQcomBasebandPolicy.h").read_text()
ipa_h   = (arm / "IOQcomIPA.h").read_text()
ipa_cpp = (arm / "IOQcomIPA.cpp").read_text()
pil_h   = (arm / "IOQcomPIL.h").read_text()
pil_cpp = (arm / "IOQcomPIL.cpp").read_text()
rpmh_h  = (arm / "SweetRPMh.h").read_text()
rpmh_cpp= (arm / "SweetRPMh.cpp").read_text()
gl_h    = (arm / "IOQcomGLINK.h").read_text()
gl_cpp  = (arm / "IOQcomGLINK.cpp").read_text()
pdp_h   = (root / "bsd/dev/sweet_pdp_net.h").read_text()
pdp_c   = (root / "bsd/dev/sweet_pdp_net.c").read_text()

# 1. Stage 1 static invariants: ADT matching, child ownership, symmetric teardown, pdp_net_detach
assert "'IOClass'         = IOQcomBaseband;" in kct, "IOQcomBaseband personality missing in KernelConfigTables.cpp"
assert "'IONameMatch'     = 'baseband,n41';" in kct, "baseband,n41 match missing in KernelConfigTables.cpp"
assert "ensurePublished" not in bb_h and "ensurePublished" not in bb_cpp, "Manual ensurePublished must be removed"
assert "ensurePublished" not in pil_cpp, "IOQcomPIL must not manually publish IOQcomBaseband"
for needle in ("IOQcomBaseband::probe(", "unpublishChildServices(", "detachBridge(", "attach(this)", "sweet_pdp_net_detach("):
    assert needle in bb_cpp, f"Missing Stage 1 lifecycle invariant in IOQcomBaseband.cpp: {needle}"
assert "sweet_pdp_net_detach" in pdp_h
for needle in ("sweet_pdp_net_detach(", "sweet_pdp_if_detached", "init.detach", "ifnet_detach(", "proto_unregister_plumber("):
    assert needle in pdp_c, f"Missing symmetric detach invariant in sweet_pdp_net.c: {needle}"

# 2. Stage 2 static invariants: zero hidden polling, IOWorkLoop/FilterInterrupt/IOTimerEventSource
for name, src in (("IOQcomBaseband.cpp", bb_cpp), ("IOQcomIPA.cpp", ipa_cpp),
                  ("IOQcomPIL.cpp", pil_cpp), ("IOQcomBasebandPolicy.h", pol_h)):
    assert "IOSleep(" not in src, f"Forbidden IOSleep() call in {name}"
assert "sleepMsUnint" not in ipa_h and "sleepMsUnint" not in ipa_cpp, "Hidden sleepMsUnint polling must be removed from IOQcomIPA"
assert "fProvider->registerInterrupt(" not in ipa_cpp, "Raw registerInterrupt must be replaced with IOFilterInterruptEventSource"
for needle in ("IOWorkLoop", "IOCommandGate", "IOFilterInterruptEventSource", "ipaIrqFilter", "gsiIrqFilter",
               "waitForExecutorReady(", "waitForSlot(", "waitForClockVote(", "waitForRegisterBandwidth("):
    assert needle in (ipa_h + ipa_cpp), f"Missing Stage 2 invariant in IOQcomIPA: {needle}"
assert "waitForRegisterBandwidth(" in rpmh_h and "waitForRegisterBandwidth(" in rpmh_cpp
assert "ensureEdgeReady(" in gl_h and "ensureEdgeReady(" in gl_cpp
assert "fImsTripCall" not in (bb_h + bb_cpp) and "fImsDadCall" not in (bb_h + bb_cpp)
for needle in ("fImsTripTimer", "fImsDadTimer", "imsTripTimerAction", "imsDadTimerAction"):
    assert needle in (bb_h + bb_cpp), f"Missing Stage 2 IOTimerEventSource invariant in IOQcomBaseband: {needle}"

# 3. Stage 3 static invariants: IOKit Power Management & low-power gating
for name, src in (("IOQcomPIL", pil_h + pil_cpp), ("IOQcomIPA", ipa_h + ipa_cpp), ("IOQcomBaseband", bb_h + bb_cpp)):
    for needle in ("PMinit()", "joinPMtree(this)", "registerPowerDriver(", "setPowerState(", "PMstop()"):
        assert needle in src, f"Missing PM invariant {needle} in {name}"
assert "fBcmSuspended" in ipa_cpp and "fModemActive" in ipa_cpp, "Missing IPA BCM low-power gating state"
assert "handleDevicePowerToggle(" in bb_cpp, "Missing AppleBaseband StartDevice/StopDevice power toggle handler"

# 4. Stage 4 static invariants: ADT data-driven regions/carveouts & single policy source of truth
assert "0x000020003000285e" not in pil_cpp, "Duplicated LTE band mask must not exist in IOQcomPIL.cpp"
assert "0x000020003000285e" not in bb_cpp, "Duplicated LTE band mask must not exist in IOQcomBaseband.cpp"
assert "0x000020003000285e" in pol_h, "Single LTE band mask default must live in IOQcomBasebandPolicy.h"
assert "pa0 != kIOQcomIpaRegBasePa" not in ipa_cpp, "IOQcomIPA must not hard-reject non-default ADT reg PAs"
for needle in ("parseAdtConfig(", "ipa-imem-region", "ipa-smmu-sids", "ipa-iova-range"):
    assert needle in ipa_cpp, f"Missing Stage 4 ADT config invariant in IOQcomIPA: {needle}"
for needle in ("parseAdtCarveouts(", "modem-region", "ipa-fw-region", "copyBoardPolicy("):
    assert needle in pil_cpp, f"Missing Stage 4 ADT/policy invariant in IOQcomPIL: {needle}"

# 5. Low-power state-machine & telemetry invariants (WCN3990, ICNSS, Battery, CPU idle, power tool)
wcn_h     = (arm / "IOQcomWcn3990.h").read_text()
wcn_cpp   = (arm / "IOQcomWcn3990.cpp").read_text()
wcn_codec = (arm / "IOQcomWcn3990Codec.cpp").read_text()
icnss_h   = (arm / "IOQcomICNSS.h").read_text()
icnss_cpp = (arm / "IOQcomICNSS.cpp").read_text()
batt_cpp  = (arm / "SweetBattery.cpp").read_text()
cpu_cpp   = (arm / "SweetCPU.cpp").read_text()

for needle in ("fWantPowerSave", "applyDeferredPs", "INACTIVITY_TIME", "dtimPeriod", "sweet_wifi"):
    assert needle in (wcn_h + wcn_cpp), f"Missing WCN3990 low-power/telemetry invariant: {needle}"
assert "ieId == 5u" in wcn_codec and "out->dtimPeriod" in wcn_codec, "Missing TIM IE 5 dtimPeriod parsing"
for needle in ("fDisplaySleeping", "fPmSystemSleeping", "dispSlp || pmSlp"):
    assert needle in (icnss_h + icnss_cpp), f"Missing ICNSS split sleep flag invariant: {needle}"
assert "sweet_batt" in batt_cpp and "sweet_cpu_idle" in cpu_cpp

# Verify sweet-power-check.py delta calculation & warning logic
import importlib.util as _ilu
_pwr_path = Path(__file__).resolve().parents[1] / "sweet-power-check.py"
_pspec = _ilu.spec_from_file_location("sweet_power_check", _pwr_path)
_pmod = _ilu.module_from_spec(_pspec)
_pspec.loader.exec_module(_pmod)
_s0 = {
    "ts": 100.0,
    "batt": {"pct": 80, "mv": 4050, "ma": -220, "mw": -891, "temp_c": 26.5, "ext": 0, "chg": 0, "full": 0, "valid_meas": 1, "valid_cur": 1, "valid_temp": 1, "seq": 10},
    "cpu": {"up_ms": 100000, "cpus": 8, "ret_ms": 1000, "d1_ms": 2000, "c4_ms": 700000, "cl_ms": 600000, "c4_ent": 5000, "cl_ent": 2000, "bcast": 1000},
    "wifi": {"sta": 5, "ps": 1, "want_ps": 1, "ps_cnt": 2, "slp": 1, "disp": 1, "pm": 0, "sleep_cnt": 2, "wake_cnt": 1, "ch": 36, "bw": 80, "rssi": -55, "dtim": 3, "tx": 100, "rx": 200, "irq": 500},
    "ipa": {"hw": 1, "qmi": 1, "uc": 1, "pc": 1, "flt_global": 0, "flt_cb": 0, "ipa_irq": 1, "gsi_irq": 50, "tx": 50, "tx_drop": 0, "rx": 40, "rx_bad": 0, "err": 0, "err_rc": 0},
    "pdp": {"att": 4, "p0": (3, 0, 10, 10, 0), "p1": (3, 0, 20, 20, 0)},
    "bb": {"reg": 1, "plmn": "460-11", "lte": "2/0/2/0", "rssi": -61, "rsrp": -90, "snr_db": 9.4},
}
_s1 = {
    "ts": 110.0,
    "batt": {"pct": 80, "mv": 4045, "ma": -180, "mw": -728, "temp_c": 26.4, "ext": 0, "chg": 0, "full": 0, "valid_meas": 1, "valid_cur": 1, "valid_temp": 1, "seq": 15},
    "cpu": {"up_ms": 110000, "cpus": 8, "ret_ms": 1400, "d1_ms": 2400, "c4_ms": 776000, "cl_ms": 672000, "c4_ent": 5200, "cl_ent": 2100, "bcast": 1050},
    "wifi": {"sta": 5, "ps": 1, "want_ps": 1, "ps_cnt": 2, "slp": 1, "disp": 1, "pm": 0, "sleep_cnt": 2, "wake_cnt": 1, "ch": 36, "bw": 80, "rssi": -55, "dtim": 3, "tx": 102, "rx": 203, "irq": 520},
    "ipa": {"hw": 1, "qmi": 1, "uc": 1, "pc": 1, "flt_global": 0, "flt_cb": 0, "ipa_irq": 1, "gsi_irq": 55, "tx": 52, "tx_drop": 0, "rx": 41, "rx_bad": 0, "err": 0, "err_rc": 0},
    "pdp": {"att": 4, "p0": (3, 0, 11, 11, 0), "p1": (3, 0, 21, 20, 0)},
    "bb": {"reg": 1, "plmn": "460-11", "lte": "2/0/2/0", "rssi": -61, "rsrp": -90, "snr_db": 9.4},
}
_d = _pmod.compute_delta(_s0, _s1)
assert _d["cpu"]["c4_pct"] == 95.0 and _d["cpu"]["cluster_c4_pct"] == 90.0
assert _d["wifi"]["d_tx"] == 2 and _d["wifi"]["d_rx"] == 3 and _d["warnings"] == []
assert "C4=95.0%" in _pmod.format_report(_d, _s1)

print("PASS: B7 static architectural invariants (ADT match, 0 polling, IOWorkLoop/FilterIRQ/IOTimer, PM, ADT policy, WCN/ICNSS PS, power-check)")

HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "IOQcomBasebandPolicy.h"

static void putLe32(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)(v & 0xffu);
    dst[1] = (uint8_t)((v >> 8) & 0xffu);
    dst[2] = (uint8_t)((v >> 16) & 0xffu);
    dst[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void putLe64(uint8_t *dst, uint64_t v) {
    putLe32(dst, (uint32_t)(v & 0xffffffffULL));
    putLe32(dst + 4, (uint32_t)(v >> 32));
}

int main(void) {
    /* T1: Defaults match MH2LM calibrated LTE bands, PS_ONLY, DATA_CENTRIC, all 4 quirks */
    IOQcomBbBoardPolicy p;
    memset(&p, 0xaa, sizeof(p));
    ioQcomBbPolicyInitDefault(&p);
    assert(p.lteBandMaskLo == 0x000020003000285eULL);
    assert(p.lteBandMaskHi == 0x0000000000000002ULL);
    assert(p.srvDomainPref == 1u);
    assert(p.usageSetting == 2u);
    assert(p.quirkFlags == kIOQcomBbQuirkDefaults);

    /* T2: ADT blob overrides work for valid blobs */
    uint8_t b16[16], d4[4], u4[4], q4[4];
    putLe64(b16 + 0, 0x0000000000000055ULL);
    putLe64(b16 + 8, 0x0000000000000004ULL);
    putLe32(d4, 2u);
    putLe32(u4, 1u);
    putLe32(q4, kIOQcomBbQuirkLteBandClamp | kIOQcomBbQuirkImsIpv6Only);
    ioQcomBbPolicyApplyAdtBlobs(&p, b16, 16u, d4, 4u, u4, 4u, q4, 4u);
    assert(p.lteBandMaskLo == 0x55ULL);
    assert(p.lteBandMaskHi == 0x04ULL);
    assert(p.srvDomainPref == 2u);
    assert(p.usageSetting == 1u);
    assert(p.quirkFlags == (kIOQcomBbQuirkLteBandClamp | kIOQcomBbQuirkImsIpv6Only));

    /* T3: Malformed/zero/out-of-range ADT blobs preserve existing policy */
    uint8_t zero16[16] = {};
    uint8_t badDom[4], badUsage[4];
    putLe32(badDom, 3u);
    putLe32(badUsage, 9u);
    ioQcomBbPolicyApplyAdtBlobs(&p, zero16, 16u, badDom, 4u, badUsage, 4u, q4, 3u);
    assert(p.lteBandMaskLo == 0x55ULL);
    assert(p.lteBandMaskHi == 0x04ULL);
    assert(p.srvDomainPref == 2u);
    assert(p.usageSetting == 1u);
    assert(p.quirkFlags == (kIOQcomBbQuirkLteBandClamp | kIOQcomBbQuirkImsIpv6Only));
    ioQcomBbPolicyApplyAdtBlobs(&p, b16, 8u, d4, 2u, u4, 2u, nullptr, 4u);
    assert(p.lteBandMaskLo == 0x55ULL);

    /* T4: Fill 32-byte extended band mask LE with zeroed upper 16 bytes */
    uint8_t ext32[32];
    memset(ext32, 0xee, sizeof(ext32));
    ioQcomBbPolicyFillBandExt32(&p, ext32);
    assert(ioQcomBbPolRd64(ext32 + 0) == 0x55ULL);
    assert(ioQcomBbPolRd64(ext32 + 8) == 0x04ULL);
    assert(ioQcomBbPolRd64(ext32 + 16) == 0ULL);
    assert(ioQcomBbPolRd64(ext32 + 24) == 0ULL);

    /* T5: NeedsSysSelClamp checks TLV 0x15, TLV 0x23 (lo/hi/w2/w3), TLV 0x18, TLV 0x1f */
    ioQcomBbPolicyInitDefault(&p);
    uint8_t ok15[8], bad15[8], ok23[32], bad23Lo[32], bad23Hi[32], bad23W2[32], bad23W3[32];
    uint8_t ok18[4], bad18[4], ok1f[4], bad1f[4];
    putLe64(ok15, p.lteBandMaskLo);
    putLe64(bad15, p.lteBandMaskLo | (1ULL << 40)); /* uncalibrated B41 */
    memset(ok23, 0, sizeof(ok23));
    putLe64(ok23 + 0, p.lteBandMaskLo);
    putLe64(ok23 + 8, p.lteBandMaskHi);
    memcpy(bad23Lo, ok23, 32u); putLe64(bad23Lo + 0, p.lteBandMaskLo | (1ULL << 0));
    memcpy(bad23Hi, ok23, 32u); putLe64(bad23Hi + 8, p.lteBandMaskHi | (1ULL << 6));
    memcpy(bad23W2, ok23, 32u); putLe64(bad23W2 + 16, 1ULL);
    memcpy(bad23W3, ok23, 32u); putLe64(bad23W3 + 24, 1ULL);
    putLe32(ok18, 1u); putLe32(bad18, 2u);
    putLe32(ok1f, 2u); putLe32(bad1f, 1u);

    assert(!ioQcomBbPolicyNeedsSysSelClamp(&p, ok15, 8u, ok23, 32u, ok18, 4u, ok1f, 4u));
    assert( ioQcomBbPolicyNeedsSysSelClamp(&p, bad15, 8u, ok23, 32u, ok18, 4u, ok1f, 4u));
    assert( ioQcomBbPolicyNeedsSysSelClamp(&p, ok15, 8u, bad23Lo, 32u, ok18, 4u, ok1f, 4u));
    assert( ioQcomBbPolicyNeedsSysSelClamp(&p, ok15, 8u, bad23Hi, 32u, ok18, 4u, ok1f, 4u));
    assert( ioQcomBbPolicyNeedsSysSelClamp(&p, ok15, 8u, bad23W2, 32u, ok18, 4u, ok1f, 4u));
    assert( ioQcomBbPolicyNeedsSysSelClamp(&p, ok15, 8u, bad23W3, 32u, ok18, 4u, ok1f, 4u));
    assert( ioQcomBbPolicyNeedsSysSelClamp(&p, ok15, 8u, ok23, 32u, bad18, 4u, ok1f, 4u));
    assert( ioQcomBbPolicyNeedsSysSelClamp(&p, ok15, 8u, ok23, 32u, ok18, 4u, bad1f, 4u));

    /* T6: Disabling kIOQcomBbQuirkLteBandClamp suppresses clamping completely */
    p.quirkFlags &= ~kIOQcomBbQuirkLteBandClamp;
    assert(!ioQcomBbPolicyNeedsSysSelClamp(&p, bad15, 8u, bad23Lo, 32u, bad18, 4u, bad1f, 4u));

    printf("PASS: B7 IOQcomBasebandPolicy host ASan/UBSan suite\n");
    return 0;
}
"""

def build_and_run(td: Path, pol_text: str, tag: str) -> int:
    td.mkdir(parents=True, exist_ok=True)
    (td / "IOQcomBasebandPolicy.h").write_text(pol_text)
    (td / "harness.cpp").write_text(HARNESS)
    exe = td / f"test_{tag}"
    c = subprocess.run([
        "clang++", "-std=gnu++17", "-O1", "-g",
        "-Wall", "-Wextra", "-Werror", "-Wimplicit-int-conversion",
        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        f"-I{td}", str(td / "harness.cpp"), "-o", str(exe),
    ], capture_output=True, text=True)
    if c.returncode != 0:
        if tag == "baseline":
            print(f"COMPILE FAIL ({tag}):\n{c.stderr}")
        return 99
    r = subprocess.run([str(exe)], capture_output=True, text=True)
    if tag == "baseline":
        print(r.stdout.strip())
        if r.returncode != 0:
            print(r.stderr)
    return r.returncode

MUTATIONS = [
    ("M1_wrong_default_band_lo",     "0x000020003000285eULL", "0x000020003000285fULL"),
    ("M2_wrong_default_band_hi",     "0x0000000000000002ULL", "0x0000000000000000ULL"),
    ("M3_wrong_default_srv_domain",  "kIOQcomBbDefaultSrvDomainPref = 1u;", "kIOQcomBbDefaultSrvDomainPref = 2u;"),
    ("M4_wrong_default_usage",       "kIOQcomBbDefaultUsageSetting  = 2u;", "kIOQcomBbDefaultUsageSetting  = 1u;"),
    ("M5_allow_zero_band_override",  "if ((lo | hi) != 0ULL) {", "if (true) {"),
    ("M6_allow_oob_domain_override", "if (dom <= 2u) {", "if (dom <= 9u) {"),
    ("M7_allow_oob_usage_override",  "if (u <= 2u) {", "if (u <= 10u) {"),
    ("M8_skip_quirk_gate",           "(p->quirkFlags & kIOQcomBbQuirkLteBandClamp) == 0u", "false"),
    ("M9_skip_tlv15_check",          "if ((bands & ~p->lteBandMaskLo) != 0ULL) return true;", "if ((bands & 0ULL) != 0ULL) return true;"),
    ("M10_skip_tlv23_hi_check",      "(hi & ~p->lteBandMaskHi) != 0ULL ||", "(hi & 0ULL) != 0ULL ||"),
    ("M11_skip_tlv23_upper_words",   "w2 != 0ULL || w3 != 0ULL", "(w2 & 0ULL) != 0ULL || (w3 & 0ULL) != 0ULL"),
    ("M12_skip_ext32_zero_upper",    "memset(ext32, 0, 32u);", "memset(ext32, 0, 16u);"),
]

with tempfile.TemporaryDirectory(prefix="b7-std-") as tmp:
    td = Path(tmp)
    assert build_and_run(td / "base", pol_h, "baseline") == 0

    def run_mut(item):
        name, old, new = item
        assert old in pol_h, f"Mutation anchor not found: {name}"
        mut = pol_h.replace(old, new, 1)
        rc = build_and_run(td / name, mut, name)
        return name, rc

    with ThreadPoolExecutor(max_workers=4) as ex:
        for name, rc in ex.map(run_mut, MUTATIONS):
            assert rc != 0, f"SURVIVED mutation: {name}"
            print(f"KILLED mutation: {name} (rc={rc})")

print(f"ALL B7 Baseband Standardization tests + {len(MUTATIONS)}/{len(MUTATIONS)} mutations PASSED!")
