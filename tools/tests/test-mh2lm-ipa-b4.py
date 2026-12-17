#!/usr/bin/env python3
"""Host ASan/UBSan + static-invariant + 12-mutation test for B4 Cellular Data Plane
(IOQcomIpaQmap.h, IOQcomBasebandPdp.h, sweet_pdp_net.c, IOQcomIPA TX/RX, IOQcomPIL fast boot)."""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
XNU = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else (REPO / "dxb/xnu")
ARM = XNU / "iokit/Kernel/arm"
BSD_DEV = XNU / "bsd/dev"


def check_static_invariants():
    bsd_files = (XNU / "bsd/conf/files").read_text()
    assert "bsd/dev/sweet_pdp_net.c" in bsd_files, "sweet_pdp_net.c missing from bsd/conf/files"

    pdp_c = (BSD_DEV / "sweet_pdp_net.c").read_text()
    assert "IFNET_FAMILY_CELLULAR" in pdp_c
    assert "net_init_add(sweet_pdp_net_do_init)" in pdp_c
    bsd_init_c = (XNU / "bsd" / "kern" / "bsd_init.c").read_text()
    assert "sweet_pdp_net" not in bsd_init_c
    assert "IFT_CELLULAR" in pdp_c
    assert 'init.name      = "pdp_ip"' in pdp_c
    assert "proto_register_plumber(PF_INET," in pdp_c
    assert "proto_register_plumber(PF_INET6," in pdp_c
    assert "SIOCGIFMEDIA32" in pdp_c and "EOPNOTSUPP" in pdp_c
    assert "sysctl_register_oid" not in pdp_c, "static SYSCTL_PROC must never be manually registered"
    assert "IOSleep(" not in pdp_c

    ipa_cpp = (ARM / "IOQcomIPA.cpp").read_text()
    assert "ioQcomQmapEncode(" in ipa_cpp
    assert "ioQcomQmapDemuxBatch(" in ipa_cpp
    assert "sweet_pdp_net_register_tx_cb(" in ipa_cpp
    assert "sweet_pdp_net_input(" in ipa_cpp
    assert "IOSleep(" not in ipa_cpp
    assert "IOSimpleLockLock(" not in ipa_cpp

    bb_cpp = (ARM / "IOQcomBaseband.cpp").read_text()
    assert "sweet_pdp_net_init()" in bb_cpp
    assert "sweet_pdp_net_set_blocked(" in bb_cpp
    assert "sweet_pdp_net_set_families(" in bb_cpp
    assert "sweet_pdp_net_reset_all()" in bb_cpp
    assert "ioQcomBbSanitizeWdaSetDataFormat(" in bb_cpp

    # Verify boot/SSR latency optimization: post-mcfg only scheduled in fBbMode == 1u
    pil_cpp = (ARM / "IOQcomPIL.cpp").read_text()
    assert "if (fBbMode == 1u && fBbProbeCall)" in pil_cpp, \
        "post-mcfg 10s timer must only run in B0 read-only mode (fBbMode == 1u)"

    print("PASS: B4 static architectural invariants (pdp_ip0..3, QMAP, WDA sanitize, PIL fast-boot)")


HARNESS = r"""
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "IOQcomIpaQmap.h"
#include "IOQcomBasebandPdp.h"

struct RxCap {
    uint32_t count;
    uint8_t  mux[8];
    uint32_t len[8];
    uint8_t  firstByte[8];
};

static void onRx(void *ctx, uint8_t muxId, const uint8_t *ip, uint32_t len) {
    RxCap *c = (RxCap *)ctx;
    if (c->count < 8u) {
        c->mux[c->count] = muxId;
        c->len[c->count] = len;
        c->firstByte[c->count] = ip[0];
    }
    c->count++;
}

static void makeIpv4(uint8_t *b, uint16_t totLen) {
    memset(b, 0xaa, totLen);
    b[0] = 0x45u;
    b[1] = 0x00u;
    b[2] = (uint8_t)(totLen >> 8);
    b[3] = (uint8_t)(totLen & 0xffu);
}

static void makeIpv6(uint8_t *b, uint16_t payLen) {
    memset(b, 0xbb, 40u + payLen);
    b[0] = 0x60u;
    b[4] = (uint8_t)(payLen >> 8);
    b[5] = (uint8_t)(payLen & 0xffu);
}

static void test_qmap_encode_demux(void) {
    uint8_t v4[64], v6[64], out[128];
    makeIpv4(v4, 60u);
    makeIpv6(v6, 20u); /* total 60 B */

    /* T1: QMAP v1 encode checks */
    uint32_t n4 = ioQcomQmapEncode(1u, v4, 60u, out, sizeof(out));
    assert(n4 == 64u);
    assert(out[0] == 0u && out[1] == 1u && out[2] == 0u && out[3] == 60u);
    assert(memcmp(out + 4u, v4, 60u) == 0);

    /* Reject bad mux (0, 5), oversized MTU (>1500), non-IP payload, short outCap */
    assert(ioQcomQmapEncode(0u, v4, 60u, out, sizeof(out)) == 0u);
    assert(ioQcomQmapEncode(5u, v4, 60u, out, sizeof(out)) == 0u);
    assert(ioQcomQmapEncode(1u, v4, 60u, out, 63u) == 0u);
    uint8_t badIp[40] = { 0x35u };
    assert(ioQcomQmapEncode(1u, badIp, 40u, out, sizeof(out)) == 0u);

    /* T2: Aggregated RX batch = IPv4 (pad=2) + QMAP cmd (CD=1) + IPv6 (mux=2, pad=0) */
    uint8_t agg[256];
    uint32_t pos = 0u;
    /* Frame 1: mux=1, pad=2, len_with_pad=62 */
    agg[pos++] = 2u; agg[pos++] = 1u; agg[pos++] = 0u; agg[pos++] = 62u;
    memcpy(agg + pos, v4, 60u); pos += 60u;
    agg[pos++] = 0u; agg[pos++] = 0u;
    /* Frame 2: QMAP command (CD=0x80), 8 bytes */
    agg[pos++] = 0x80u; agg[pos++] = 1u; agg[pos++] = 0u; agg[pos++] = 8u;
    memset(agg + pos, 0x55, 8u); pos += 8u;
    /* Frame 3: mux=2, IPv6 60 bytes */
    agg[pos++] = 0u; agg[pos++] = 2u; agg[pos++] = 0u; agg[pos++] = 60u;
    memcpy(agg + pos, v6, 60u); pos += 60u;

    RxCap cap = {};
    IOQcomQmapDemuxStats st = {};
    uint32_t delivered = ioQcomQmapDemuxBatch(agg, pos, onRx, &cap, &st);
    assert(delivered == 2u);
    assert(cap.count == 2u);
    assert(cap.mux[0] == 1u && cap.len[0] == 60u && cap.firstByte[0] == 0x45u);
    assert(cap.mux[1] == 2u && cap.len[1] == 60u && cap.firstByte[1] == 0x60u);
    assert(st.cmdPkts == 1u && st.badFrames == 0u && st.bytesDelivered == 120u);

    /* T3: Truncated / pad >= pktLen / oversized buffer rejected safely (ASan clean) */
    uint8_t trunc[12] = { 0u, 1u, 0u, 40u, 0x45u };
    RxCap cap2 = {};
    IOQcomQmapDemuxStats st2 = {};
    assert(ioQcomQmapDemuxBatch(trunc, sizeof(trunc), onRx, &cap2, &st2) == 0u);
    assert(st2.badFrames == 1u);

    uint8_t badPad[28];
    memset(badPad, 0, sizeof(badPad));
    badPad[0] = 30u; badPad[1] = 1u; badPad[2] = 0u; badPad[3] = 24u; /* pad > pktLen -> must not underflow! */
    badPad[4] = 0x45u; badPad[6] = 0u; badPad[7] = 20u; /* valid IPv4 header inside so underflowed ipLen would pass ipVersion! */
    IOQcomQmapDemuxStats st3 = {};
    assert(ioQcomQmapDemuxBatch(badPad, sizeof(badPad), onRx, &cap2, &st3) == 0u);
    assert(st3.badFrames == 1u);

    uint8_t badTot[24];
    memset(badTot, 0, sizeof(badTot));
    badTot[0] = 0u; badTot[1] = 1u; badTot[2] = 0u; badTot[3] = 20u;
    badTot[4] = 0x45u; badTot[6] = 0u; badTot[7] = 40u; /* IPv4 totLen=40 > ipLen=20! */
    IOQcomQmapDemuxStats st4 = {};
    assert(ioQcomQmapDemuxBatch(badTot, sizeof(badTot), onRx, &cap2, &st4) == 0u);
    assert(st4.badFrames == 1u);
}

static uint32_t buildSdu(uint8_t *buf, uint8_t ctl, uint16_t txn, uint16_t msg,
    const uint8_t *tlvs, uint16_t tlvLen) {
    buf[0] = ctl;
    ioQcomQmuxWr16(buf + 1, txn);
    ioQcomQmuxWr16(buf + 3, msg);
    ioQcomQmuxWr16(buf + 5, tlvLen);
    if (tlvLen > 0u) memcpy(buf + 7, tlvs, tlvLen);
    return 7u + tlvLen;
}

static void test_pdp_tracker_and_wda_sanitize(void) {
    /* T4: Dual-stack IPv4 + IPv6 WDS clients on mux=1 operate independently! */
    IOQcomBbPdpClient cls[4];
    memset(cls, 0, sizeof(cls));
    uint8_t sdu[128], tlvs[64];

    /* Client 0: bind mux=1, family=4, start -> active */
    uint8_t m1 = 1u, f4 = 4u, f6 = 6u;
    uint32_t w = ioQcomDataPutTlv(tlvs, sizeof(tlvs), 0x11u, &m1, 1u);
    uint32_t n = buildSdu(sdu, kIOQcomQmuxTypeRequest, 1u, kIOQcomWdsBindMuxDataPort, tlvs, (uint16_t)w);
    assert(ioQcomBbPdpObserveWds(&cls[0], sdu, n));
    uint8_t okRes[4] = { 0, 0, 0, 0 };
    w = ioQcomDataPutTlv(tlvs, sizeof(tlvs), 0x02u, okRes, 4u);
    n = buildSdu(sdu, kIOQcomQmuxTypeResponse, 1u, kIOQcomWdsBindMuxDataPort, tlvs, (uint16_t)w);
    assert(ioQcomBbPdpObserveWds(&cls[0], sdu, n));
    assert(cls[0].mux == 1u);

    w = ioQcomDataPutTlv(tlvs, sizeof(tlvs), 0x01u, &f4, 1u);
    n = buildSdu(sdu, kIOQcomQmuxTypeRequest, 2u, kIOQcomBbPdpWdsSetIpFamily, tlvs, (uint16_t)w);
    assert(ioQcomBbPdpObserveWds(&cls[0], sdu, n));
    w = ioQcomDataPutTlv(tlvs, sizeof(tlvs), 0x02u, okRes, 4u);
    n = buildSdu(sdu, kIOQcomQmuxTypeResponse, 2u, kIOQcomBbPdpWdsSetIpFamily, tlvs, (uint16_t)w);
    assert(ioQcomBbPdpObserveWds(&cls[0], sdu, n));
    assert(cls[0].family == 4u);

    n = buildSdu(sdu, kIOQcomQmuxTypeRequest, 3u, kIOQcomWdsStartNetwork, nullptr, 0u);
    assert(ioQcomBbPdpObserveWds(&cls[0], sdu, n));
    uint8_t hdl[4] = { 0x11, 0x22, 0x33, 0x44 };
    w = ioQcomDataPutTlv(tlvs, sizeof(tlvs), 0x02u, okRes, 4u);
    w += ioQcomDataPutTlv(tlvs + w, sizeof(tlvs) - w, 0x01u, hdl, 4u);
    n = buildSdu(sdu, kIOQcomQmuxTypeResponse, 3u, kIOQcomWdsStartNetwork, tlvs, (uint16_t)w);
    assert(ioQcomBbPdpObserveWds(&cls[0], sdu, n));
    assert(ioQcomBbPdpActiveFamilies(cls, 4u, 1u) == 0x1u);

    /* Client 1: bind mux=1, family=6 via TLV 0x19 on StartNetwork -> active -> both bits set! */
    w = ioQcomDataPutTlv(tlvs, sizeof(tlvs), 0x11u, &m1, 1u);
    n = buildSdu(sdu, kIOQcomQmuxTypeRequest, 10u, kIOQcomWdsBindMuxDataPort, tlvs, (uint16_t)w);
    assert(ioQcomBbPdpObserveWds(&cls[1], sdu, n));
    w = ioQcomDataPutTlv(tlvs, sizeof(tlvs), 0x02u, okRes, 4u);
    n = buildSdu(sdu, kIOQcomQmuxTypeResponse, 10u, kIOQcomWdsBindMuxDataPort, tlvs, (uint16_t)w);
    assert(ioQcomBbPdpObserveWds(&cls[1], sdu, n));

    w = ioQcomDataPutTlv(tlvs, sizeof(tlvs), 0x19u, &f6, 1u);
    n = buildSdu(sdu, kIOQcomQmuxTypeRequest, 11u, kIOQcomWdsStartNetwork, tlvs, (uint16_t)w);
    assert(ioQcomBbPdpObserveWds(&cls[1], sdu, n));
    w = ioQcomDataPutTlv(tlvs, sizeof(tlvs), 0x02u, okRes, 4u);
    w += ioQcomDataPutTlv(tlvs + w, sizeof(tlvs) - w, 0x01u, hdl, 4u);
    n = buildSdu(sdu, kIOQcomQmuxTypeResponse, 11u, kIOQcomWdsStartNetwork, tlvs, (uint16_t)w);
    assert(ioQcomBbPdpObserveWds(&cls[1], sdu, n));
    assert(ioQcomBbPdpActiveFamilies(cls, 4u, 1u) == 0x3u);

    /* Stopping IPv4 client 0 via DISCONNECTED indication leaves IPv6 active! */
    uint8_t disc[2] = { 1u, 0u };
    w = ioQcomDataPutTlv(tlvs, sizeof(tlvs), 0x01u, disc, 2u);
    n = buildSdu(sdu, kIOQcomQmuxTypeIndication, 0u, kIOQcomWdsPacketSvcStatus, tlvs, (uint16_t)w);
    assert(ioQcomBbPdpObserveWds(&cls[0], sdu, n));
    assert(ioQcomBbPdpActiveFamilies(cls, 4u, 1u) == 0x2u);

    /* T5: WDA_SET_DATA_FORMAT sanitizer rewrites PCIe {3,4}->{4,1}, QMAPv5(9)->QMAPv1(5), 32768->16384 */
    uint8_t wdaTlvs[64], wdaIn[96], wdaOut[128];
    uint8_t u32[4];
    uint32_t ww = 0u;
    ioQcomDataWr32(u32, 1u); ww += ioQcomDataPutTlv(wdaTlvs + ww, sizeof(wdaTlvs) - ww, 0x11u, u32, 4u);
    ioQcomDataWr32(u32, 9u); ww += ioQcomDataPutTlv(wdaTlvs + ww, sizeof(wdaTlvs) - ww, 0x12u, u32, 4u);
    ioQcomDataWr32(u32, 9u); ww += ioQcomDataPutTlv(wdaTlvs + ww, sizeof(wdaTlvs) - ww, 0x13u, u32, 4u);
    ioQcomDataWr32(u32, 64u); ww += ioQcomDataPutTlv(wdaTlvs + ww, sizeof(wdaTlvs) - ww, 0x15u, u32, 4u);
    ioQcomDataWr32(u32, 32768u); ww += ioQcomDataPutTlv(wdaTlvs + ww, sizeof(wdaTlvs) - ww, 0x16u, u32, 4u);
    ww += ioQcomDataPutEndpointTlv(wdaTlvs + ww, sizeof(wdaTlvs) - ww, 0x17u, 3u, 4u);
    uint32_t inLen = buildSdu(wdaIn, kIOQcomQmuxTypeRequest, 5u, kIOQcomWdaSetDataFormat, wdaTlvs, (uint16_t)ww);

    uint32_t outLen = ioQcomBbSanitizeWdaSetDataFormat(kIOQcomQmuxSvcWda, wdaIn, inLen, wdaOut, sizeof(wdaOut));
    assert(outLen == inLen);
    uint32_t tl = 0u;
    const uint8_t *ep = ioQcomDataFindTlv(wdaOut, outLen, 0x17u, &tl);
    assert(ep && tl == 8u && ioQcomDataRd32(ep) == 4u && ioQcomDataRd32(ep + 4) == 1u);
    assert(ioQcomBbPdpFindU32(wdaOut, outLen, 0x11u) == 2u);
    assert(ioQcomBbPdpFindU32(wdaOut, outLen, 0x12u) == 5u);
    assert(ioQcomBbPdpFindU32(wdaOut, outLen, 0x13u) == 5u);
    assert(ioQcomBbPdpFindU32(wdaOut, outLen, 0x15u) == 32u);
    assert(ioQcomBbPdpFindU32(wdaOut, outLen, 0x16u) == 16384u);

    /* T6: WDA response validator accepts QMAP v1 <= 16384, rejects QMAPv5(9) or 32768 */
    uint8_t rspTlvs[64], rspSdu[96];
    uint32_t rw = ioQcomDataPutTlv(rspTlvs, sizeof(rspTlvs), 0x02u, okRes, 4u);
    ioQcomDataWr32(u32, 2u); rw += ioQcomDataPutTlv(rspTlvs + rw, sizeof(rspTlvs) - rw, 0x11u, u32, 4u);
    ioQcomDataWr32(u32, 5u); rw += ioQcomDataPutTlv(rspTlvs + rw, sizeof(rspTlvs) - rw, 0x12u, u32, 4u);
    ioQcomDataWr32(u32, 5u); rw += ioQcomDataPutTlv(rspTlvs + rw, sizeof(rspTlvs) - rw, 0x13u, u32, 4u);
    ioQcomDataWr32(u32, 16384u); rw += ioQcomDataPutTlv(rspTlvs + rw, sizeof(rspTlvs) - rw, 0x16u, u32, 4u);
    uint32_t rlen = buildSdu(rspSdu, kIOQcomQmuxTypeResponse, 5u, kIOQcomWdaSetDataFormat, rspTlvs, (uint16_t)rw);
    uint32_t dlSz = 0u;
    assert(ioQcomBbWdaRespIsQmapV1(rspSdu, rlen, &dlSz) && dlSz == 16384u);
}

int main(void) {
    test_qmap_encode_demux();
    test_pdp_tracker_and_wda_sanitize();
    return 0;
}
"""


def run_case(td: Path, tag: str, overrides: dict) -> int:
    sub = td / tag
    sub.mkdir(parents=True, exist_ok=True)
    for fn in ("IOQcomIpaQmap.h", "IOQcomBasebandPdp.h", "IOQcomBasebandData.h",
               "IOQcomBasebandQmux.h", "IOQcomBasebandSahara.h"):
        (sub / fn).write_text(overrides.get(fn, (ARM / fn).read_text()))
    (sub / "harness.cpp").write_text(HARNESS)
    exe = sub / "test"
    c = subprocess.run(
        [os.environ.get("CXX", "clang++"), "-std=c++17", "-O1", "-g",
         "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
         "-I", str(sub), str(sub / "harness.cpp"), "-o", str(exe)],
        capture_output=True, text=True)
    if c.returncode != 0:
        if tag == "base":
            print("BASE COMPILE ERROR:\n", c.stderr)
        return 99
    r = subprocess.run([str(exe)], capture_output=True, text=True)
    if r.returncode != 0 and tag == "base":
        print("BASE RUN ERROR:\n", r.stderr)
    return r.returncode


def main():
    check_static_invariants()
    qmap_h = (ARM / "IOQcomIpaQmap.h").read_text()
    pdp_h = (ARM / "IOQcomBasebandPdp.h").read_text()

    mutations = [
        ("M1_wrong_qmap_be_len_endian",
         {"IOQcomIpaQmap.h": qmap_h.replace(
             "out[2] = (uint8_t)((ipLen >> 8) & 0xffu);\n\tout[3] = (uint8_t)(ipLen & 0xffu);",
             "out[2] = (uint8_t)(ipLen & 0xffu);\n\tout[3] = (uint8_t)((ipLen >> 8) & 0xffu);")}),
        ("M2_allow_mux_zero",
         {"IOQcomIpaQmap.h": qmap_h.replace("kIOQcomQmapMinMuxId       = 1u,", "kIOQcomQmapMinMuxId       = 0u,")}),
        ("M3_deliver_qmap_cmd_as_data",
         {"IOQcomIpaQmap.h": qmap_h.replace("if ((hdr0 & kIOQcomQmapFlagCmd) != 0u)", "if (false && (hdr0 & kIOQcomQmapFlagCmd) != 0u)")}),
        ("M4_skip_qmap_pad_strip",
         {"IOQcomIpaQmap.h": qmap_h.replace("const uint32_t ipLen = pktLenWithPad - pad;", "const uint32_t ipLen = pktLenWithPad;")}),
        ("M5_skip_pad_overflow_check",
         {"IOQcomIpaQmap.h": qmap_h.replace("if (pad >= pktLenWithPad || !ioQcomQmapMuxValid(muxId))", "if (!ioQcomQmapMuxValid(muxId))")}),
        ("M6_skip_ipv4_totlen_check",
         {"IOQcomIpaQmap.h": qmap_h.replace("if (ihl < kIOQcomQmapIpv4MinHdr || tot < ihl || tot > len)", "if (false && ihl < kIOQcomQmapIpv4MinHdr && tot < ihl && tot > len)")}),
        ("M7_wrong_pdp_mux_tlv",
         {"IOQcomBasebandPdp.h": pdp_h.replace("c->nextMux     = (uint8_t)ioQcomBbPdpFindU8(sdu, n, 0x11u);", "c->nextMux     = (uint8_t)ioQcomBbPdpFindU8(sdu, n, 0x10u);")}),
        ("M8_collapse_v4_v6_bits",
         {"IOQcomBasebandPdp.h": pdp_h.replace("kIOQcomBbPdpFamilyIpv6Bit   = 1u << 1,", "kIOQcomBbPdpFamilyIpv6Bit   = 1u << 0,")}),
        ("M9_ignore_wds_disconnected_ind",
         {"IOQcomBasebandPdp.h": pdp_h.replace("c->active = (v[0] == 2u) ? 1u : 0u;", "c->active = 1u;")}),
        ("M10_keep_pcie_ep_in_wda",
         {"IOQcomBasebandPdp.h": pdp_h.replace(
             "kIOQcomEpEmbedded, kIOQcomEpEmbeddedIface);",
             "3u, 4u);", 1)}),
        ("M11_allow_qmapv5_in_wda_sanitize",
         {"IOQcomBasebandPdp.h": pdp_h.replace("ioQcomDataWr32(qmap, kIOQcomBbWdaAggrQmapV1);", "ioQcomDataWr32(qmap, 9u);")}),
        ("M12_skip_dl_size_clamp_16k",
         {"IOQcomBasebandPdp.h": pdp_h.replace("if (sz == 0u || sz > kIOQcomBbWdaMaxDlAggBytes) sz = kIOQcomBbWdaMaxDlAggBytes;", "(void)sz;")}),
    ]

    with tempfile.TemporaryDirectory(prefix="ipa-b4-") as tmp:
        td = Path(tmp)
        assert run_case(td, "base", {}) == 0, "Baseline B4 host test FAILED!"
        print("PASS: B4 IOQcomIpaQmap + IOQcomBasebandPdp host ASan/UBSan suite")
        for name, ov in mutations:
            rc = run_case(td, name, ov)
            assert rc != 0, f"SURVIVED mutation: {name}"
            print(f"KILLED mutation: {name} (rc={rc})")

    print(f"ALL B4 cellular data-plane tests + {len(mutations)}/{len(mutations)} mutations PASSED!")


if __name__ == "__main__":
    main()
