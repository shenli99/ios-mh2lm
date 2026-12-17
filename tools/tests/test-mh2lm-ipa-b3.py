#!/usr/bin/env python3
"""Host ASan/UBSan + Mutation Test Suite for B3 SM8150 IPA v4.1 + GSI v2.0 + QMI IPA/DPM/WDA."""
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import adt  # noqa: E402
import importlib.util  # noqa: E402


def load_adt_module():
    spec = importlib.util.spec_from_file_location(
        "mk_mh2lm_mdss_adt", ROOT / "tools" / "mk-mh2lm-mdss-adt.py"
    )
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def check_static_invariants(xnu_root: Path):
    arm_dir = xnu_root / "iokit" / "Kernel" / "arm"
    files_arm64 = (xnu_root / "iokit" / "conf" / "files.arm64").read_text()
    assert "IOQcomIPA.cpp" in files_arm64, "IOQcomIPA.cpp missing from files.arm64"

    kct = (xnu_root / "iokit" / "KernelConfigTables.cpp").read_text()
    assert "IOQcomIPA" in kct and "qcom,sm8150-ipa" in kct, "IOQcomIPA personality missing"

    for fname in ("IOQcomIpaRegs.h", "IOQcomIpaProtocol.h", "IOQcomIPA.h", "IOQcomIPA.cpp"):
        src = (arm_dir / fname).read_text()
        assert "IOSleep(" not in src, f"Forbidden IOSleep() in {fname}"
        assert "sysctl_register_oid(" not in src, f"Never double-register static SYSCTL_PROC in {fname}"
        # Verify no >= 256-byte local stack array declarations
        for m in re.finditer(r"\b(?:uint8_t|char|uint32_t)\s+\w+\s*\[\s*(\d+)u?\s*\]", src):
            n = int(m.group(1))
            assert n < 256, f"Large stack array [{n}] in {fname}"

    ipa_cpp = (arm_dir / "IOQcomIPA.cpp").read_text()
    # Verify MSB written before LSB in doorbells
    db_fn = re.search(r"ringChDoorbell\([^)]*\)[^{]*\{([^}]*)\}", ipa_cpp)
    assert db_fn and db_fn.group(1).index("DoorbellMsb") < db_fn.group(1).index("DoorbellLsb"), \
        "GSI CH doorbell must write MSB before LSB"
    ev_fn = re.search(r"ringEvDoorbell\([^)]*\)[^{]*\{([^}]*)\}", ipa_cpp)
    assert ev_fn and ev_fn.group(1).index("DoorbellMsb") < ev_fn.group(1).index("DoorbellLsb"), \
        "GSI EV doorbell must write MSB before LSB"

    # Verify PIL shuts down modem BEFORE ipa_fws and prepares IPA BEFORE modem boot
    pil_cpp = (arm_dir / "IOQcomPIL.cpp").read_text()
    assert "prepareBeforeModemBoot" in pil_cpp, "IOQcomPIL missing pre-modem IPA hook"
    sh_ord = re.search(r"kShutdownOrder\[[^\]]+\]\s*=\s*\{([^}]*)\}", pil_cpp)
    assert sh_ord, "kShutdownOrder missing in IOQcomPIL.cpp"
    assert sh_ord.group(1).index("SubsysModem") < sh_ord.group(1).index("SubsysIpaFws"), \
        "PIL shutdown must stop modem BEFORE ipa_fws"

    # Verify SweetRPMh allowlist rejects CN0 (CN0 must go via requestRegisterBandwidth)
    rpmh_cpp = (arm_dir / "SweetRPMh.cpp").read_text()
    bcm_blk = re.search(r"kAllowedIpaBcm\[\]\s*=\s*\{([^}]*)\}", rpmh_cpp)
    assert bcm_blk and '"IP0"' in bcm_blk.group(1) and '"CN0"' not in bcm_blk.group(1), \
        "SweetRPMh IPA BCM allowlist must include IP0 and exclude CN0"

    # Verify IOQcomIPA never uses plain IOSimpleLockLock() (must disable interrupts against gsiIrqHandler)
    assert "IOSimpleLockLock(" not in ipa_cpp, \
        "IOQcomIPA.cpp must use IOSimpleLockLockDisableInterrupt(), never plain IOSimpleLockLock()"

    # Verify GenericInterruptController::straySPI never performs console I/O in interrupt-disabled context
    gic_cpp = (arm_dir / "GenericInterruptController.cpp").read_text()
    stray_fn = re.search(r"GenericInterruptController::straySPI\(int intid\)\s*\{(.*?)\n\}", gic_cpp, re.S)
    assert stray_fn, "straySPI() missing in GenericInterruptController.cpp"
    assert "SWEET_LOG_" not in stray_fn.group(1) and "IOLog(" not in stray_fn.group(1), \
        "GenericInterruptController::straySPI() must not call SWEET_LOG/IOLog from IRQ context"

    print("PASS: B3 static architectural invariants (files.arm64, personality, 0 IOSleep, IRQ-safe locks, MSB-first DB, PIL order)")


def check_adt_invariant():
    mod = load_adt_module()
    root = adt.Node()
    root.props = [("name", 0, b"device-tree\0"), ("compatible", 0, b"D22AP\0lge,mh2lm\0")]
    arm = adt.Node()
    arm.props = [("name", 0, b"arm-io\0"),
                 ("ranges", 0, struct.pack("<QQQ", 0, mod.SOC_BASE, 0x100000000 - mod.SOC_BASE))]
    gic = adt.Node()
    gic.props = [("name", 0, b"gic\0"), ("AAPL,phandle", 0, struct.pack("<I", 0x42)),
                 ("reg", 0, struct.pack("<2Q", 0x17a00000 - mod.SOC_BASE, 0x10000))]
    arm.children.append(gic)
    root.children.append(arm)
    base_raw = adt.serialize(root)

    default_out = mod.derive(base_raw, dispcc=True)
    ipa_out = mod.derive(base_raw, dispcc=True, ipa=True)
    assert default_out != ipa_out, "--ipa must append /arm-io/ipa"

    root_def, _ = adt.parse(default_out)
    arm_def = [c for c in root_def.children if c.name == "arm-io"][0]
    assert not any(c.name == "ipa" for c in arm_def.children), "default ADT must not contain /arm-io/ipa"

    root_ipa, _ = adt.parse(ipa_out)
    arm_ipa = [c for c in root_ipa.children if c.name == "arm-io"][0]
    ipa_nodes = [c for c in arm_ipa.children if c.name == "ipa"]
    assert len(ipa_nodes) == 1, "expected exactly one /arm-io/ipa node"
    props = {k: v for k, _, v in ipa_nodes[0].props}
    assert props["compatible"] == b"qcom,sm8150-ipa\0"
    sb = mod.SOC_BASE
    regs = struct.unpack("<6Q", props["reg"])
    assert regs == (0x01e40000 - sb, 0x7000, 0x01e47000 - sb, 0x4000, 0x01e04000 - sb, 0x28000), f"bad reg: {regs}"
    assert struct.unpack("<I", props["interrupt-parent"]) == (0x42,)
    irqs = struct.unpack("<6I", props["interrupts"])
    assert irqs == (343, 0, 1, 464, 0, 4), f"bad interrupts: {irqs}"
    assert struct.unpack("<2Q", props["ipa-fw-region"]) == (0x99900000, 0x10000)
    assert struct.unpack("<2Q", props["ipa-gsi-region"]) == (0x99910000, 0x5000)
    assert struct.unpack("<2Q", props["ipa-imem-region"]) == (0x146bd000, 0x2000)
    assert struct.unpack("<2I", props["ipa-smmu-sids"]) == (0x520, 0x522)
    print("PASS: B3 ADT --ipa invariant (/arm-io/ipa LG G8X exact regions/IRQs/SIDs, default unchanged)")


HARNESS_CPP = r"""
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "IOQcomIpaRegs.h"
#include "IOQcomIpaProtocol.h"

static void test_sram_and_hw_constants(void) {
    /* T1: LG G8X addresses, GSI v1 EE=0 layout, and SRAM partition invariants. */
    assert(kIOQcomIpaFwCarvePa == 0x99900000ULL);
    assert(kIOQcomIpaFwCarveSize == 0x10000ULL);
    assert(kIOQcomIpaGsiCarvePa == 0x99910000ULL);
    assert(kIOQcomIpaImemPa == 0x146bd000ULL);
    assert(kIOQcomIpaSmmuSidAp == 0x520u && kIOQcomIpaSmmuSidUc == 0x522u);
    assert(kIOQcomIpaIntidIpa == 343u && kIOQcomIpaIntidGsi == 464u);
    assert(kIOQcomIpaSmemFilterItem == 497u && kIOQcomIpaSmemFilterSize == 0x2000u);

    /* SM8150 GSI uses gsi_reg_v1.h (EE=0 at +0x1C000..+0x1FFFF, NOT SM8250 0x0F000!). */
    assert(kIOQcomGsiRegChCntxtBase == 0x1c000u);
    assert(kIOQcomGsiRegEvCntxtBase == 0x1d000u);
    assert(kIOQcomGsiRegChDoorbellBase == 0x1e000u);
    assert(kIOQcomGsiRegEvDoorbellBase == 0x1e100u);
    assert(kIOQcomGsiRegStatus == 0x1f000u);
    assert(ioQcomGsiChDoorbellLsb(4u) == 0x1e020u);
    assert(ioQcomGsiChDoorbellMsb(4u) == 0x1e024u);
    assert(ioQcomGsiEvDoorbellLsb(3u) == 0x1e118u);
    assert(ioQcomGsiEvDoorbellMsb(3u) == 0x1e11cu);

    /* SRAM 0x2800 layout validation: exact non-overlapping coverage from 0x280..0x2800. */
    assert(ioQcomIpaValidateSramTable(0x2800u));
    assert(!ioQcomIpaValidateSramTable(0x2000u)); /* must reject too-small SRAM */
    assert(!ioQcomIpaValidateSramTable(0x5000u)); /* must reject > window */

    /* Simulate SRAM zero + canary planting and ensure uC area [0..0x280) is NEVER touched! */
    uint8_t sram[0x2800];
    memset(sram, 0xaa, sizeof(sram));
    for (uint32_t i = 0u; i < kIOQcomIpaV41SramRegionCount; ++i) {
        const IOQcomIpaSramRegion &r = kIOQcomIpaV41SramRegions[i];
        for (uint32_t c = 0u; c < (uint32_t)r.canariesBefore; ++c) {
            ioQcomIpaPutLe32(sram + r.offset - (c + 1u) * 4u, kIOQcomIpaCanaryWord);
        }
        if (r.zeroOnInit) {
            memset(sram + r.offset, 0, r.size);
        }
    }
    for (uint32_t b = 0u; b < 0x280u; ++b) {
        assert(sram[b] == 0xaa);
    }
    assert(ioQcomIpaGetLe32(sram + 0x280u) == 0xdeadbeefu);
    assert(ioQcomIpaGetLe32(sram + 0x284u) == 0xdeadbeefu);
    assert(ioQcomIpaGetLe32(sram + 0x288u) == 0u);
    assert(ioQcomIpaGetLe32(sram + 0x7c8u) == 0xdeadbeefu);
    assert(ioQcomIpaGetLe32(sram + 0x23fcu) == 0xdeadbeefu);
    /* UC_EVENT_RING [0x2400..0x2800) must NOT be zeroed (zeroOnInit=false). */
    assert(sram[0x2400u] == 0xaa);
}

static void test_gsi_tre_and_immediate_cmds(void) {
    /* T2: GSI TRE + Event encode/decode + empty table + immediate command payloads. */
    uint8_t tre[16];
    ioQcomGsiEncodeTre(tre, 0x20004000ULL, kIOQcomIpaImmCmdIpV4RoutingInit,
        kIOQcomGsiTreFlagIeot, kIOQcomGsiReTypeImmdCmd);
    assert(ioQcomIpaGetLe64(tre + 0) == 0x20004000ULL);
    assert(ioQcomIpaGetLe16(tre + 8) == 7u);
    assert(ioQcomIpaGetLe16(tre + 12) == (1u << 9));
    assert(tre[14] == 0x3u);

    uint8_t evRaw[16];
    memset(evRaw, 0, sizeof(evRaw));
    ioQcomIpaPutLe64(evRaw + 0, 0x20000010ULL);
    ioQcomIpaPutLe16(evRaw + 8, 24u);
    evRaw[11] = 1u; /* EOT */
    evRaw[15] = 4u; /* ch 4 */
    IOQcomGsiDecodedEvent ev = {};
    ioQcomGsiDecodeEvent(evRaw, &ev);
    assert(ev.xferPtr == 0x20000010ULL && ev.len == 24u && ev.code == 1u && ev.chId == 4u);

    uint8_t tbl[256];
    uint32_t tblLen = ioQcomIpaFillEmptyTableBuf(tbl, sizeof(tbl), 0x20010000ULL);
    assert(tblLen == 136u);
    assert(ioQcomIpaGetLe64(tbl + 0) == 0ULL);
    /* SM8150 filtering endpoints: ep 2 & ep 3 -> ((1<<2)|(1<<3))<<1 = 0x18! */
    assert(ioQcomIpaGetLe64(tbl + 8) == 0x18ULL);
    for (uint32_t i = 0u; i < 15u; ++i) {
        assert(ioQcomIpaGetLe64(tbl + 16u + i * 8u) == 0x20010000ULL);
    }

    uint8_t cmd24[24];
    uint32_t c24Len = ioQcomIpaEncodeTableInitCmd(cmd24, 0x20010010ULL, 0x78u,
        kIOQcomIpaMemV4RtHashOff, kIOQcomIpaMemV4RtNhashOff, 0x100u);
    assert(c24Len == 24u);
    assert(ioQcomIpaGetLe64(cmd24 + 0) == 0x20010010ULL);
    assert(ioQcomIpaGetLe64(cmd24 + 16) == 0x20010010ULL);
    uint64_t fl = ioQcomIpaGetLe64(cmd24 + 8);
    assert((fl & 0xfffULL) == 0x78ULL);
    assert(((fl >> 12) & 0xffffULL) == 0x588ULL); /* 0x488 + 0x100 */
    assert(((fl >> 28) & 0xfffULL) == 0x78ULL);
    assert(((fl >> 40) & 0xffffULL) == 0x608ULL); /* 0x508 + 0x100 */

    uint8_t cmd16[16];
    uint32_t c16Len = ioQcomIpaEncodeHdrInitLocalCmd(cmd16, 0x20020000ULL,
        kIOQcomIpaMemModemHdrSize, kIOQcomIpaMemModemHdrOff, 0x100u);
    assert(c16Len == 16u);
    assert(ioQcomIpaGetLe64(cmd16 + 0) == 0x20020000ULL);
    uint32_t hfl = ioQcomIpaGetLe32(cmd16 + 8);
    assert((hfl & 0xfffu) == 0x140u);
    assert(((hfl >> 12) & 0xffffu) == 0x788u); /* 0x688 + 0x100 */
}

static void test_qmi_ipa_init_driver_cold_and_ssr(void) {
    /* T3: QMI IPA INIT_MODEM_DRIVER (0x0021) cold boot (NO TLV 0x18!) vs SSR (TLV 0x18=1). */
    uint8_t cold[256];
    uint32_t coldLen = ioQcomIpaEncodeInitModemDriverReq(cold, sizeof(cold), 0x80u, false);
    assert(coldLen > 0u);

    const uint8_t *v = NULL;
    uint16_t len = 0u;
    assert(ioQcomIpaFindTlv(cold, coldLen, 0x10u, &v, &len) && len == 4u && ioQcomIpaGetLe32(v) == 3u);
    assert(ioQcomIpaFindTlv(cold, coldLen, 0x11u, &v, &len) && len == 8u &&
           ioQcomIpaGetLe32(v) == 0x708u && ioQcomIpaGetLe32(v + 4) == 0x847u);
    assert(ioQcomIpaFindTlv(cold, coldLen, 0x12u, &v, &len) && len == 8u &&
           ioQcomIpaGetLe32(v) == 0x588u && ioQcomIpaGetLe32(v + 4) == 7u);
    assert(ioQcomIpaFindTlv(cold, coldLen, 0x16u, &v, &len) && len == 8u &&
           ioQcomIpaGetLe32(v) == 0x1470u && ioQcomIpaGetLe32(v + 4) == 0x100cu);
    assert(ioQcomIpaFindTlv(cold, coldLen, 0x17u, &v, &len) && len == 4u && ioQcomIpaGetLe32(v) == 11u);
    /* CRITICAL: TLV 0x18 MUST be absent on cold boot! */
    assert(!ioQcomIpaFindTlv(cold, coldLen, 0x18u, &v, &len));
    /* TLV 0x1A MUST be absent on SM8150 v4.1 (zip_size == 0). */
    assert(!ioQcomIpaFindTlv(cold, coldLen, 0x1au, &v, &len));
    /* Quota + Drop stats TLVs 0x1F..0x22 must be present. */
    assert(ioQcomIpaFindTlv(cold, coldLen, 0x1fu, &v, &len) && ioQcomIpaGetLe32(v) == 0xcb0u);
    assert(ioQcomIpaFindTlv(cold, coldLen, 0x20u, &v, &len) && ioQcomIpaGetLe32(v) == 0x60u);
    assert(ioQcomIpaFindTlv(cold, coldLen, 0x21u, &v, &len) && ioQcomIpaGetLe32(v) == 0x1450u);
    assert(ioQcomIpaFindTlv(cold, coldLen, 0x22u, &v, &len) && ioQcomIpaGetLe32(v) == 0x20u);

    uint8_t ssr[256];
    uint32_t ssrLen = ioQcomIpaEncodeInitModemDriverReq(ssr, sizeof(ssr), 0u, true);
    assert(ssrLen > coldLen);
    assert(ioQcomIpaFindTlv(ssr, ssrLen, 0x18u, &v, &len) && len == 1u && v[0] == 1u);
}

static void test_qmi_ipa_server_and_offset168(void) {
    /* T4: AP QMI IPA Server (0x31:0x0101): 0x20 -> 0x22 IND sequencing, 0x35, and 0x23 offset-168! */
    IOQcomIpaQmiServerState st;
    st.reset();
    uint8_t resp[512];
    bool sendInd = false;

    /* MPSS sends INDICATION_REGISTER (0x0020) BEFORE AP finishes 0x0021. */
    uint8_t regReq[4] = { 0x10u, 1u, 0u, 1u };
    uint32_t rLen = st.handleRequest(0u, 31u, kIOQcomIpaMsgIndReg, regReq, sizeof(regReq),
        resp, sizeof(resp), &sendInd);
    uint16_t qr = 1u, qe = 1u;
    assert(rLen == 7u && ioQcomIpaParseResultTlv(resp, rLen, &qr, &qe) && qr == 0u && qe == 0u);
    assert(st.indWanted && st.indClientNode == 0u && st.indClientPort == 31u);
    assert(!sendInd && !st.shouldSendInitCompleteInd());

    /* Now AP finishes INIT_MODEM_DRIVER (0x0021) -> shouldSendInitCompleteInd becomes true! */
    st.driverInitSentOk = true;
    assert(st.shouldSendInitCompleteInd());
    st.initCompleteIndSent = true;
    assert(!st.shouldSendInitCompleteInd());

    /* Reverse order: 0x0021 finishes first, then 0x0020 arrives -> sendInd immediately true! */
    st.reset();
    st.driverInitSentOk = true;
    rLen = st.handleRequest(0u, 31u, kIOQcomIpaMsgIndReg, regReq, sizeof(regReq),
        resp, sizeof(resp), &sendInd);
    assert(rLen == 7u && sendInd);

    /* INSTALL_FILTER_RULE (0x0023) with 2 rules in TLV 0x15 (stride 173, rule_id @ offset 168!). */
    uint8_t req23[3 + 1 + 2 * 173];
    memset(req23, 0x55, sizeof(req23));
    req23[0] = 0x15u;
    ioQcomIpaPutLe16(req23 + 1, (uint16_t)(1 + 2 * 173));
    req23[3] = 2u;
    /* Plant decoy values at offset 163 to kill wrong-offset mutations! */
    ioQcomIpaPutLe32(req23 + 4 + 0 * 173 + 163, 0xbad00001u);
    ioQcomIpaPutLe32(req23 + 4 + 0 * 173 + 168, 0x11223344u);
    ioQcomIpaPutLe32(req23 + 4 + 1 * 173 + 163, 0xbad00002u);
    ioQcomIpaPutLe32(req23 + 4 + 1 * 173 + 168, 0xaabbccddu);

    rLen = st.handleRequest(0u, 31u, kIOQcomIpaMsgInstallFilterRule, req23, sizeof(req23),
        resp, sizeof(resp), NULL);
    assert(rLen > 7u);
    assert(ioQcomIpaParseResultTlv(resp, rLen, &qr, &qe) && qr == 0u && qe == 0u);
    const uint8_t *v = NULL;
    uint16_t vLen = 0u;
    assert(ioQcomIpaFindTlv(resp, rLen, 0x11u, &v, &vLen));
    assert(vLen == 9u && v[0] == 2u);
    assert(ioQcomIpaGetLe32(v + 1) == 0x11223344u);
    assert(ioQcomIpaGetLe32(v + 5) == 0xaabbccddu);
    assert(st.filterRulesEchoed == 2u);

    /* Truncated TLV 0x15 declaring 50 rules in 200 bytes must clamp safely without OOB read! */
    uint8_t trunc23[3 + 1 + 173 + 20];
    memset(trunc23, 0, sizeof(trunc23));
    trunc23[0] = 0x15u;
    ioQcomIpaPutLe16(trunc23 + 1, (uint16_t)(1 + 173 + 20));
    trunc23[3] = 50u;
    ioQcomIpaPutLe32(trunc23 + 4 + 168, 0xfeedfaceu);
    rLen = st.handleRequest(0u, 31u, kIOQcomIpaMsgInstallFilterRule, trunc23, sizeof(trunc23),
        resp, sizeof(resp), NULL);
    assert(ioQcomIpaFindTlv(resp, rLen, 0x11u, &v, &vLen) && vLen == 5u && v[0] == 1u);
    assert(ioQcomIpaGetLe32(v + 1) == 0xfeedfaceu);

    /* INIT_MODEM_DRIVER_CMPLT (0x0035) */
    uint8_t req35[4] = { 0x01u, 1u, 0u, 0u };
    rLen = st.handleRequest(0u, 31u, kIOQcomIpaMsgModemInitCmplt, req35, sizeof(req35),
        resp, sizeof(resp), NULL);
    assert(rLen == 7u && st.modemInitComplete && st.modemCmpltReqs == 1u);
}

static void test_dpm_and_wda_codecs(void) {
    /* T5: DPM Open Port (0x2F:0x0020) and WDA Set Data Format (0x1A:0x0020). */
    assert(kIOQcomIpaQmiSvcIpa == 0x31u && kIOQcomIpaQmiA5Inst == 0x0101u && kIOQcomIpaQmiQ6Inst == 0x0201u);
    assert(kIOQcomIpaQmiSvcDpm == 0x2fu);
    assert(kIOQcomIpaQmiSvcWda == 0x1au);

    uint8_t dpm[64];
    uint32_t dLen = ioQcomIpaEncodeDpmOpenPortReq(dpm, sizeof(dpm));
    assert(dLen == 20u); /* 3B TLV hdr + 17B payload */
    const uint8_t *v = NULL;
    uint16_t len = 0u;
    assert(ioQcomIpaFindTlv(dpm, dLen, 0x11u, &v, &len) && len == 17u);
    assert(v[0] == 1u);
    assert(ioQcomIpaGetLe32(v + 1)  == 4u);  /* EMBEDDED */
    assert(ioQcomIpaGetLe32(v + 5)  == 1u);  /* iface 1 */
    assert(ioQcomIpaGetLe32(v + 9)  == 2u);  /* cons_pipe = AP_MODEM_TX (2) */
    assert(ioQcomIpaGetLe32(v + 13) == 11u); /* prod_pipe = AP_MODEM_RX (11) */

    uint8_t wda[128];
    uint32_t wLen = ioQcomIpaEncodeWdaSetDataFormatReq(wda, sizeof(wda));
    assert(wLen > 0u);
    assert(ioQcomIpaFindTlv(wda, wLen, 0x11u, &v, &len) && ioQcomIpaGetLe32(v) == 2u); /* RAW_IP */
    assert(ioQcomIpaFindTlv(wda, wLen, 0x12u, &v, &len) && ioQcomIpaGetLe32(v) == 5u); /* QMAP v1 */
    assert(ioQcomIpaFindTlv(wda, wLen, 0x13u, &v, &len) && ioQcomIpaGetLe32(v) == 5u); /* QMAP v1 */
    assert(ioQcomIpaFindTlv(wda, wLen, 0x15u, &v, &len) && ioQcomIpaGetLe32(v) == 16u);
    assert(ioQcomIpaFindTlv(wda, wLen, 0x16u, &v, &len) && ioQcomIpaGetLe32(v) == 0x3800u);
    assert(ioQcomIpaFindTlv(wda, wLen, 0x17u, &v, &len) && len == 8u &&
           ioQcomIpaGetLe32(v) == 4u && ioQcomIpaGetLe32(v + 4) == 1u);
}

int main(void) {
    test_sram_and_hw_constants();
    test_gsi_tre_and_immediate_cmds();
    test_qmi_ipa_init_driver_cold_and_ssr();
    test_qmi_ipa_server_and_offset168();
    test_dpm_and_wda_codecs();
    printf("PASS: B3 IOQcomIPA host ASan/UBSan suite (SRAM, GSI v1, ImmCmds, QMI IPA/DPM/WDA)\n");
    return 0;
}
"""

MUTATIONS = [
    ("M1_wrong_lg_ipa_fw_pa", "IOQcomIpaRegs.h",
     "kIOQcomIpaFwCarvePa        = 0x99900000ULL",
     "kIOQcomIpaFwCarvePa        = 0x98700000ULL"),
    ("M2_wrong_lg_imem_pa", "IOQcomIpaRegs.h",
     "kIOQcomIpaImemPa           = 0x146bd000ULL",
     "kIOQcomIpaImemPa           = 0x146a8000ULL"),
    ("M3_wrong_gsi_sm8250_offset", "IOQcomIpaRegs.h",
     "kIOQcomGsiRegChCntxtBase         = 0x1c000u",
     "kIOQcomGsiRegChCntxtBase         = 0x0f000u"),
    ("M4_zero_uc_sram_area", "IOQcomIpaRegs.h",
     "{ kIOQcomIpaMemUcDescRamOff,     kIOQcomIpaMemUcDescRamSize,     1u, false }",
     "{ kIOQcomIpaMemUcDescRamOff,     kIOQcomIpaMemUcDescRamSize,     1u, true }"),
    ("M5_wrong_sm8150_filter_ep_mask", "IOQcomIpaRegs.h",
     "kIOQcomIpaFilteredEpMask         = (1u << kIOQcomIpaEpApModemTx) | (1u << kIOQcomIpaEpModemApTx)",
     "kIOQcomIpaFilteredEpMask         = (1u << 2) | (1u << 5) | (1u << 8)"),
    ("M6_wrong_table_init_shift", "IOQcomIpaRegs.h",
     "uint64_t flags   = sz | (hLocal << 12) | (sz << 28) | (nhLocal << 40);",
     "uint64_t flags   = sz | (hLocal << 16) | (sz << 28) | (nhLocal << 40);"),
    ("M7_wrong_qmi_dpm_svc_id", "IOQcomIpaProtocol.h",
     "kIOQcomIpaQmiSvcDpm            = 0x2fu",
     "kIOQcomIpaQmiSvcDpm            = 0x37u"),
    ("M8_wrong_qmi_wda_svc_id", "IOQcomIpaProtocol.h",
     "kIOQcomIpaQmiSvcWda            = 0x1au",
     "kIOQcomIpaQmiSvcWda            = 0x18u"),
    ("M9_send_ssr_flag_on_cold_boot", "IOQcomIpaProtocol.h",
     "if (isSsrBootup) {",
     "if (true) {"),
    ("M10_wrong_rule_id_offset_163", "IOQcomIpaProtocol.h",
     "kIOQcomIpaFilterSpecExRuleIdOff= 168u",
     "kIOQcomIpaFilterSpecExRuleIdOff= 163u"),
    ("M11_skip_truncation_clamp", "IOQcomIpaProtocol.h",
     "if (cnt > maxByLen) cnt = maxByLen;",
     "if (false) cnt = maxByLen;"),
    ("M12_wrong_dpm_ep_swap", "IOQcomIpaProtocol.h",
     "ioQcomIpaPutLe32(portList + 9u,  kIOQcomIpaEpApModemTx);",
     "ioQcomIpaPutLe32(portList + 9u,  kIOQcomIpaEpApModemRx);"),
    ("M13_wrong_wda_endpoint_pcie", "IOQcomIpaProtocol.h",
     "w.putU32Pair(0x17u, kIOQcomIpaEpTypeEmbedded, kIOQcomIpaEmbeddedIfaceId);",
     "w.putU32Pair(0x17u, 3u, 4u);"),
    ("M14_skip_init_complete_gate", "IOQcomIpaProtocol.h",
     "return indWanted && driverInitSentOk && !initCompleteIndSent;",
     "return indWanted && !initCompleteIndSent;"),
]


def compile_and_run(inc_dir: Path, work_dir: Path, label: str) -> int:
    harness = work_dir / "harness.cpp"
    harness.write_text(HARNESS_CPP)
    bin_path = work_dir / f"test_{label}"
    cmd = [
        "clang++", "-std=c++17", "-O1", "-g",
        "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        f"-I{inc_dir}", str(harness), "-o", str(bin_path),
    ]
    c = subprocess.run(cmd, capture_output=True, text=True)
    if c.returncode != 0:
        if label == "baseline":
            print(c.stderr, file=sys.stderr)
        return 99
    r = subprocess.run([str(bin_path)], capture_output=True, text=True)
    if label == "baseline":
        print(r.stdout.strip())
        if r.returncode != 0:
            print(r.stderr, file=sys.stderr)
    return r.returncode


def main():
    xnu_root = Path(sys.argv[1]) if len(sys.argv) > 1 else (ROOT / "dxb" / "xnu")
    check_static_invariants(xnu_root)
    check_adt_invariant()

    arm_dir = xnu_root / "iokit" / "Kernel" / "arm"
    with tempfile.TemporaryDirectory(prefix="b3-ipa-") as td:
        td_path = Path(td)
        rc = compile_and_run(arm_dir, td_path, "baseline")
        if rc != 0:
            sys.exit(f"FAIL: B3 baseline host test failed (rc={rc})")

        for name, fname, old, new in MUTATIONS:
            mdir = td_path / name
            mdir.mkdir()
            for hdr in ("IOQcomIpaRegs.h", "IOQcomIpaProtocol.h"):
                shutil.copy2(arm_dir / hdr, mdir / hdr)
            target = mdir / fname
            txt = target.read_text()
            assert old in txt, f"Mutation pattern not found in {fname}: {name}"
            target.write_text(txt.replace(old, new, 1))
            mrc = compile_and_run(mdir, mdir, name)
            if mrc == 0:
                sys.exit(f"FAIL: SURVIVED mutation {name}!")
            print(f"KILLED mutation: {name} (rc={mrc})")

    print(f"ALL B3 IOQcomIPA tests + {len(MUTATIONS)}/{len(MUTATIONS)} mutations PASSED!")


if __name__ == "__main__":
    main()
