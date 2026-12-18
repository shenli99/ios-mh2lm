#!/usr/bin/env python3
"""
Host ASan/UBSan + static-invariant + 14-mutation test for B6 VoLTE / IMS QMI shims
(IOQcomBasebandIms.h, IOQcomBasebandQmux.h IMSRTP 0x28 CTL support, sweet_pdp_net.c IPv6 ioctls).
Usage: test-mh2lm-b6-ims.py EXTRACTED_XNU
"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import subprocess, sys, tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

root = Path(sys.argv[1]).resolve()
arm = root / "iokit/Kernel/arm"
dev = root / "bsd/dev"

ims_h  = (arm / "IOQcomBasebandIms.h").read_text()
qmux_h = (arm / "IOQcomBasebandQmux.h").read_text()
bb_h   = (arm / "IOQcomBaseband.h").read_text()
bb_cpp = (arm / "IOQcomBaseband.cpp").read_text()
pdp_h  = (dev / "sweet_pdp_net.h").read_text()
pdp_c  = (dev / "sweet_pdp_net.c").read_text()
rand_c = (root / "libkern/crypto/corecrypto_rand.c").read_text()

# 1. Static architectural invariants
for name, src in (("IOQcomBasebandIms.h", ims_h), ("sweet_pdp_net.c", pdp_c),
                  ("IOQcomBaseband.cpp", bb_cpp)):
    assert "IOSleep(" not in src, f"Forbidden IOSleep in {name}"
for needle in ("ARM64_BOARD_CONFIG_SWEET", "read_random("):
    assert needle in rand_c, f"Missing SWEET PRNG fallback in corecrypto_rand.c: {needle}"
for needle in (
    "SIOCSIFADDR_IN6",
    "SIOCAIFADDR_IN6",
    "SIOCDIFADDR_IN6",
    "ifnet_get_address_list_family",
    "sweet_pdp_net_copy_v6_addrs",
):
    assert needle in pdp_c, f"Missing IPv6 PDP invariant in sweet_pdp_net.c: {needle}"
assert "sweet_pdp_net_copy_v6_addrs" in pdp_h
for needle in (
    "ioQcomBbImsRewriteNasVops",
    "ioQcomBbImsPrepareWdsStart",
    "ioQcomBbImsHandleAudio",
    "ioQcomBbImsHandleRtp",
    "ioQcomBbDadCapture2d",
    "ioQcomBbDadBuildInd",
    "queueImsTripLocked",
    "runImsDadTimer",
    "fImsTripTimer",
    "fImsDadTimer",
):
    assert needle in (bb_h + bb_cpp), f"Missing B6 wiring in IOQcomBaseband: {needle}"
print("PASS: B6 static architectural invariants (IPv6 PDP ioctls/ifaddrs, 5ms trip, DAD timer, 0 IOSleep)")

HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "IOQcomBasebandIms.h"

static std::vector<uint8_t>
makeSdu(uint8_t type, uint16_t txn, uint16_t msg, const std::vector<uint8_t> &tlvs)
{
    std::vector<uint8_t> s(7u + tlvs.size(), 0u);
    s[0] = type;
    ioQcomQmuxWr16(s.data() + 1, txn);
    ioQcomQmuxWr16(s.data() + 3, msg);
    ioQcomQmuxWr16(s.data() + 5, (uint32_t)tlvs.size());
    if (!tlvs.empty()) memcpy(s.data() + 7, tlvs.data(), tlvs.size());
    return s;
}

static void
pushTlv(std::vector<uint8_t> &v, uint8_t t, const std::vector<uint8_t> &val)
{
    v.push_back(t);
    v.push_back((uint8_t)(val.size() & 0xffu));
    v.push_back((uint8_t)((val.size() >> 8) & 0xffu));
    v.insert(v.end(), val.begin(), val.end());
}

static std::vector<uint8_t>
makeCtlReq(uint8_t txn, uint16_t msg, const std::vector<uint8_t> &tlvs)
{
    const uint32_t sduLen = 6u + (uint32_t)tlvs.size();
    std::vector<uint8_t> f(6u + sduLen, 0u);
    f[0] = kIOQcomQmuxIfType;
    ioQcomQmuxWr16(f.data() + 1, 5u + sduLen);
    f[3] = 0u; f[4] = 0u; f[5] = 0u;
    f[6] = 0u; f[7] = txn;
    ioQcomQmuxWr16(f.data() + 8, msg);
    ioQcomQmuxWr16(f.data() + 10, (uint32_t)tlvs.size());
    if (!tlvs.empty()) memcpy(f.data() + 12, tlvs.data(), tlvs.size());
    return f;
}

int main(void)
{
    /* T1: NAS 0x004D / 0x004E LTE VoPS override (TLV 0x21 0 -> 1 only when LTE TLV 0x14/0x19 present) */
    {
        std::vector<uint8_t> tlvs;
        pushTlv(tlvs, 0x14u, { 2u, 2u, 1u, 1u });
        pushTlv(tlvs, 0x21u, { 0u });
        auto ind = makeSdu(kIOQcomQmuxTypeIndication, 1u, kIOQcomImsNasSysInfoInd, tlvs);
        assert(ioQcomBbImsRewriteNasVops(ind.data(), (uint32_t)ind.size()));
        uint32_t vlen = 0u;
        const uint8_t *v = ioQcomDataFindTlv(ind.data(), (uint32_t)ind.size(), 0x21u, &vlen);
        assert(v && vlen == 1u && v[0] == 1u);
        /* Idempotent once already 1 */
        assert(!ioQcomBbImsRewriteNasVops(ind.data(), (uint32_t)ind.size()));

        /* 0x004D response with TLV 0x19 also flips */
        std::vector<uint8_t> r_tlvs;
        pushTlv(r_tlvs, 0x02u, { 0u, 0u, 0u, 0u });
        pushTlv(r_tlvs, 0x19u, { 2u });
        pushTlv(r_tlvs, 0x21u, { 0u });
        auto rsp = makeSdu(kIOQcomQmuxTypeResponse, 2u, kIOQcomImsNasGetSysInfo, r_tlvs);
        assert(ioQcomBbImsRewriteNasVops(rsp.data(), (uint32_t)rsp.size()));

        /* Without LTE TLV 0x14 or 0x19 -> MUST NOT flip! */
        std::vector<uint8_t> no_lte;
        pushTlv(no_lte, 0x13u, { 2u });
        pushTlv(no_lte, 0x21u, { 0u });
        auto bad = makeSdu(kIOQcomQmuxTypeIndication, 3u, kIOQcomImsNasSysInfoInd, no_lte);
        assert(!ioQcomBbImsRewriteNasVops(bad.data(), (uint32_t)bad.size()));
        v = ioQcomDataFindTlv(bad.data(), (uint32_t)bad.size(), 0x21u, &vlen);
        assert(v && v[0] == 0u);

        /* Wrong message ID -> MUST NOT flip! */
        auto wrongMsg = makeSdu(kIOQcomQmuxTypeIndication, 4u, 0x0024u, tlvs);
        assert(!ioQcomBbImsRewriteNasVops(wrongMsg.data(), (uint32_t)wrongMsg.size()));
    }

    /* T2: Outbound WDS 0x0020 APN "ims" IPv4v6 (3) -> IPv6 (6) */
    {
        std::vector<uint8_t> tlvs;
        pushTlv(tlvs, 0x14u, { 'I', 'M', 'S' });
        pushTlv(tlvs, 0x19u, { 3u });
        auto req = makeSdu(kIOQcomQmuxTypeRequest, 5u, kIOQcomImsWdsStartNetwork, tlvs);
        assert(ioQcomBbImsPrepareWdsStart(req.data(), (uint32_t)req.size()));
        uint32_t flen = 0u;
        const uint8_t *fam = ioQcomDataFindTlv(req.data(), (uint32_t)req.size(), 0x19u, &flen);
        assert(fam && flen == 1u && fam[0] == 6u);
        assert(!ioQcomBbImsPrepareWdsStart(req.data(), (uint32_t)req.size()));

        /* Non-IMS APN ("ctnet") MUST stay untouched */
        std::vector<uint8_t> net;
        pushTlv(net, 0x14u, { 'c', 't', 'n', 'e', 't' });
        pushTlv(net, 0x19u, { 3u });
        auto netReq = makeSdu(kIOQcomQmuxTypeRequest, 6u, kIOQcomImsWdsStartNetwork, net);
        assert(!ioQcomBbImsPrepareWdsStart(netReq.data(), (uint32_t)netReq.size()));
        fam = ioQcomDataFindTlv(netReq.data(), (uint32_t)netReq.size(), 0x19u, &flen);
        assert(fam && fam[0] == 3u);
    }

    /* T3: AUDIO (0xe1) msg 0x0033 ARI Call Event (VoIP only, kEmergency=9 rejected!) */
    {
        for (uint8_t ev = 0u; ev <= 8u; ++ev) {
            std::vector<uint8_t> tlvs;
            pushTlv(tlvs, 0x01u, { ev, 2u, 7u });
            auto req = makeSdu(kIOQcomQmuxTypeRequest, 10u + ev, kIOQcomImsAudioCallEvent, tlvs);
            uint8_t gotEv = 99u, gotSess = 99u;
            assert(ioQcomBbImsHandleAudio(req.data(), (uint32_t)req.size(), &gotEv, &gotSess));
            assert(gotEv == ev && gotSess == 7u);
        }
        /* Emergency (type 9) MUST be rejected */
        std::vector<uint8_t> emg;
        pushTlv(emg, 0x01u, { 1u, 9u, 0u });
        auto emgReq = makeSdu(kIOQcomQmuxTypeRequest, 20u, kIOQcomImsAudioCallEvent, emg);
        assert(!ioQcomBbImsHandleAudio(emgReq.data(), (uint32_t)emgReq.size(), nullptr, nullptr));

        /* Event > 8 MUST be rejected */
        std::vector<uint8_t> badEv;
        pushTlv(badEv, 0x01u, { 9u, 2u, 0u });
        auto badReq = makeSdu(kIOQcomQmuxTypeRequest, 21u, kIOQcomImsAudioCallEvent, badEv);
        assert(!ioQcomBbImsHandleAudio(badReq.data(), (uint32_t)badReq.size(), nullptr, nullptr));
    }

    /* T4: IMSRTP (0x28) lifecycle + strict NO-indication on 0x002A/0x002B */
    {
        uint8_t lastSess = 0u;
        uint16_t err = 0xffffu;
        uint8_t ind[32] = {};
        uint32_t ilen = 0u;
        bool sendInd = false;

        /* 0x0020 INITIALIZE -> ok, no ind */
        auto initReq = makeSdu(kIOQcomQmuxTypeRequest, 1u, kIOQcomImsRtpInitialize, {});
        ioQcomBbImsHandleRtp(initReq.data(), (uint32_t)initReq.size(), &lastSess, &err, ind, sizeof(ind), &ilen, &sendInd);
        assert(err == 0u && !sendInd && ilen == 0u);

        /* 0x003D UNINITIALIZE_ALL -> ok + ind echoing app_id in TLV 0x01, status=0 in 0x02, dropped=0 in 0x10 */
        std::vector<uint8_t> uTlvs;
        pushTlv(uTlvs, 0x01u, { 0x42u });
        auto uReq = makeSdu(kIOQcomQmuxTypeRequest, 2u, kIOQcomImsRtpUninitializeAll, uTlvs);
        ioQcomBbImsHandleRtp(uReq.data(), (uint32_t)uReq.size(), &lastSess, &err, ind, sizeof(ind), &ilen, &sendInd);
        assert(err == 0u && sendInd && ilen == 15u);
        assert(ind[0] == 0x01u && ind[3] == 0x42u); /* app_id echoed in TLV 0x01, NOT 0x10! */
        assert(ind[4] == 0x02u && ind[5] == 4u && ind[7] == 0u && ind[8] == 0u);
        assert(ind[11] == 0x10u && ind[14] == 0u);  /* 0 sessions dropped */

        /* 0x0022 SESSION_INITIALIZE -> allocates sid=1, echoes app_id & cookie 0x18 -> 0x11 */
        std::vector<uint8_t> siTlvs;
        pushTlv(siTlvs, 0x01u, { 0xffu });
        pushTlv(siTlvs, 0x18u, { 0xdeu, 0xadu, 0xbeu, 0xefu });
        auto siReq = makeSdu(kIOQcomQmuxTypeRequest, 3u, kIOQcomImsRtpSessionInit, siTlvs);
        ioQcomBbImsHandleRtp(siReq.data(), (uint32_t)siReq.size(), &lastSess, &err, ind, sizeof(ind), &ilen, &sendInd);
        assert(err == 0u && sendInd && lastSess == 1u && ilen == 22u);

        /* 0x0029 CONFIGURE_RTCP_REPORTS -> ok + ind */
        std::vector<uint8_t> rtcpTlvs;
        pushTlv(rtcpTlvs, 0x01u, { 1u });
        auto rtcpReq = makeSdu(kIOQcomQmuxTypeRequest, 4u, kIOQcomImsRtpConfigRtcpReports, rtcpTlvs);
        ioQcomBbImsHandleRtp(rtcpReq.data(), (uint32_t)rtcpReq.size(), &lastSess, &err, ind, sizeof(ind), &ilen, &sendInd);
        assert(err == 0u && sendInd && ilen == 11u);

        /* 0x002A & 0x002B Link Monitors -> ok, MUST NOT send indication! */
        for (uint16_t lm : { (uint16_t)kIOQcomImsRtpConfigRtpLinkMon, (uint16_t)kIOQcomImsRtpConfigRtcpLinkMon }) {
            auto lmReq = makeSdu(kIOQcomQmuxTypeRequest, 5u, lm, rtcpTlvs);
            ioQcomBbImsHandleRtp(lmReq.data(), (uint32_t)lmReq.size(), &lastSess, &err, ind, sizeof(ind), &ilen, &sendInd);
            assert(err == 0u && !sendInd && ilen == 0u);
        }

        /* Unknown message -> NOT_SUPPORTED */
        auto unkReq = makeSdu(kIOQcomQmuxTypeRequest, 6u, 0x0099u, {});
        ioQcomBbImsHandleRtp(unkReq.data(), (uint32_t)unkReq.size(), &lastSess, &err, ind, sizeof(ind), &ilen, &sendInd);
        assert(err == kIOQcomQmuxErrNotSupported && !sendInd);
    }

    /* T5: WDS 0x5561 DAD global IPv6 filtering, 0x2E P-CSCF discriminator, 17B dedup, nonzero txn */
    {
        const uint8_t zero[16] = {};
        const uint8_t loop[16] = { 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 };
        const uint8_t ll[16]   = { 0xfe,0x80,0,0,0,0,0,0,0,0,0,0,0,0,0,1 };
        const uint8_t mc[16]   = { 0xff,0x02,0,0,0,0,0,0,0,0,0,0,0,0,0,1 };
        const uint8_t g1[16]   = { 0x24,0x0e,0x03,0x90,0,0,0,1,0,0,0,0,0,0,0,2 };
        const uint8_t g2[16]   = { 0x24,0x0e,0x03,0x90,0,0,0,1,0,0,0,0,0,0,0,3 };
        assert(!ioQcomBbV6IsGlobal(zero));
        assert(!ioQcomBbV6IsGlobal(loop));
        assert(!ioQcomBbV6IsGlobal(ll));
        assert(!ioQcomBbV6IsGlobal(mc));
        assert(ioQcomBbV6IsGlobal(g1));

        /* Internet context (TLV 0x2E len == 1) -> NOT eligible */
        IOQcomBbDadState dInet = {};
        std::vector<uint8_t> inetTlvs;
        pushTlv(inetTlvs, 0x02u, { 0u, 0u, 0u, 0u });
        std::vector<uint8_t> v25(g1, g1 + 16); v25.push_back(64u);
        pushTlv(inetTlvs, 0x25u, v25);
        pushTlv(inetTlvs, 0x2eu, { 0u });
        auto inetRsp = makeSdu(kIOQcomQmuxTypeResponse, 1u, kIOQcomImsWdsGetRuntimeSettings, inetTlvs);
        assert(!ioQcomBbDadCapture2d(&dInet, inetRsp.data(), (uint32_t)inetRsp.size()));
        assert(dInet.imsKind == 1u);

        /* IMS context (TLV 0x2E len > 1) with link-local in 0x27 and global in 0x25/0x28 */
        IOQcomBbDadState dIms = {};
        std::vector<uint8_t> imsTlvs;
        pushTlv(imsTlvs, 0x02u, { 0u, 0u, 0u, 0u });
        pushTlv(imsTlvs, 0x25u, v25);
        pushTlv(imsTlvs, 0x27u, std::vector<uint8_t>(ll, ll + 16));
        pushTlv(imsTlvs, 0x28u, std::vector<uint8_t>(g2, g2 + 16));
        pushTlv(imsTlvs, 0x2eu, { 1u, 0x24u, 0x0eu });
        auto imsRsp = makeSdu(kIOQcomQmuxTypeResponse, 2u, kIOQcomImsWdsGetRuntimeSettings, imsTlvs);
        assert(ioQcomBbDadCapture2d(&dIms, imsRsp.data(), (uint32_t)imsRsp.size()));
        assert(dIms.imsKind == 2u && dIms.candCount == 2u);
        /* Same address with different prefix (128 vs 64) is distinct */
        assert(ioQcomBbDadAddCand(&dIms, g1, 128u));
        assert(!ioQcomBbDadAddCand(&dIms, g1, 128u));
        assert(dIms.candCount == 3u);

        /* Build WDS 0x5561 indication: txn==0 coerced to 1, TLV 0x01 len 17 */
        uint8_t frame[64] = {};
        uint32_t flen = ioQcomBbDadBuildInd(7u, 0u, dIms.cand[0], frame, sizeof(frame));
        assert(flen == kIOQcomQmuxHdrLen + kIOQcomQmuxSduHdrLen + 20u);
        assert(frame[4] == kIOQcomQmuxSvcWds && frame[5] == 7u && frame[6] == kIOQcomQmuxTypeIndication);
        assert(ioQcomQmuxRd16(frame + 7) == 1u);
        assert(ioQcomQmuxRd16(frame + 9) == kIOQcomImsWdsDadCompleteInd);
        assert(frame[13] == 0x01u && ioQcomQmuxRd16(frame + 14) == 17u);
        assert(memcmp(frame + 16, g1, 16u) == 0 && frame[32] == 64u);
    }

    /* T6: QMUX bridge CTL support for IMSRTP (0x28) gated by imsRtpEnabled */
    {
        IOQcomQmuxBridge b;
        ioQcomQmuxInit(&b);
        uint8_t out[512] = {};
        std::vector<uint8_t> cidTlvs;
        pushTlv(cidTlvs, 0x01u, { (uint8_t)kIOQcomQmuxSvcImsRtp });
        auto getCid = makeCtlReq(1u, kIOQcomCtlGetClientId, cidTlvs);

        /* Disabled by default -> INVALID_SERVICE (31) */
        auto rOff = ioQcomQmuxFromHost(&b, 0u, getCid.data(), (uint32_t)getCid.size(), out, sizeof(out));
        assert(rOff.kind == kIOQcomQmuxToHost);
        assert(ioQcomQmuxRd16(out + 12 + 5) == kIOQcomQmuxErrInvalidService);

        /* Enabled -> GET_VERSION_INFO lists 0x28 and GET_CLIENT_ID succeeds as private */
        b.imsRtpEnabled = 1u;
        auto getVer = makeCtlReq(2u, kIOQcomCtlGetVersionInfo, {});
        auto rVer = ioQcomQmuxFromHost(&b, 0u, getVer.data(), (uint32_t)getVer.size(), out, sizeof(out));
        assert(rVer.kind == kIOQcomQmuxToHost);
        uint32_t vlen = 0u;
        const uint8_t *vlist = ioQcomQmuxFindTlv(out + 12u, ioQcomQmuxRd16(out + 10u), 0x01u, &vlen);
        assert(vlist && vlen >= 1u);
        bool found28 = false;
        for (uint32_t i = 0u; i < vlist[0]; ++i) {
            if (vlist[1u + 5u * i] == kIOQcomQmuxSvcImsRtp) found28 = true;
        }
        assert(found28);

        auto rOn = ioQcomQmuxFromHost(&b, 0u, getCid.data(), (uint32_t)getCid.size(), out, sizeof(out));
        assert(rOn.kind == kIOQcomQmuxToHost && ioQcomQmuxRd16(out + 12 + 5) == 0u);
        assert(rOn.service == kIOQcomQmuxSvcImsRtp && rOn.cid == 1u);

        /* Send 0x28 request -> routed to kIOQcomQmuxPrivate */
        auto rtpSdu = makeSdu(kIOQcomQmuxTypeRequest, 1u, kIOQcomImsRtpInitialize, {});
        std::vector<uint8_t> qf(6u + rtpSdu.size(), 0u);
        qf[0] = kIOQcomQmuxIfType;
        ioQcomQmuxWr16(qf.data() + 1, 5u + (uint32_t)rtpSdu.size());
        qf[3] = 0u; qf[4] = (uint8_t)kIOQcomQmuxSvcImsRtp; qf[5] = 1u;
        memcpy(qf.data() + 6, rtpSdu.data(), rtpSdu.size());
        auto rPriv = ioQcomQmuxFromHost(&b, 0u, qf.data(), (uint32_t)qf.size(), out, sizeof(out));
        assert(rPriv.kind == kIOQcomQmuxPrivate && rPriv.service == kIOQcomQmuxSvcImsRtp);
    }

    /* T7: DMS 0x0025 missing-IMEI fallback (never overwrites real IMEI; updates QMUX+SDU lengths) */
    {
        auto makeDmsFrame = [&](uint16_t msg, const std::vector<uint8_t> &tlvs) {
            auto sdu = makeSdu(kIOQcomQmuxTypeResponse, 7u, msg, tlvs);
            std::vector<uint8_t> f(6u + sdu.size(), 0u);
            f[0] = kIOQcomQmuxIfType;
            ioQcomQmuxWr16(f.data() + 1, 5u + (uint32_t)sdu.size());
            f[3] = 0x80u; f[4] = (uint8_t)kIOQcomQmuxSvcDms; f[5] = 2u;
            memcpy(f.data() + 6, sdu.data(), sdu.size());
            return f;
        };

        /* Missing TLV 0x11 (only TLV 0x02 + TLV 0x13 "13") -> patched with 15 zeros */
        std::vector<uint8_t> noImeiTlvs;
        pushTlv(noImeiTlvs, 0x02u, { 0u, 0u, 0u, 0u });
        pushTlv(noImeiTlvs, 0x13u, { '1', '3' });
        auto fNo = makeDmsFrame(kIOQcomImsDmsGetSerialNumbers, noImeiTlvs);
        uint32_t origLen = (uint32_t)fNo.size();
        std::vector<uint8_t> buf(origLen + 32u, 0u);
        memcpy(buf.data(), fNo.data(), origLen);
        uint32_t newLen = ioQcomBbImsPatchDmsDeviceIds(buf.data(), origLen, (uint32_t)buf.size(), "000000000000000");
        assert(newLen == origLen + 18u);
        assert(ioQcomQmuxRd16(buf.data() + 1) == newLen - 1u);
        assert(ioQcomDataSduValid(buf.data() + 6, newLen - 6u));
        uint32_t ilen = 0u;
        const uint8_t *iv = ioQcomDataFindTlv(buf.data() + 6, newLen - 6u, 0x11u, &ilen);
        assert(iv && ilen == 15u && memcmp(iv, "000000000000000", 15u) == 0);

        /* Existing real TLV 0x11 -> strict no-op (never overwritten!) */
        std::vector<uint8_t> realTlvs = noImeiTlvs;
        const char realImei[] = "123456789012345";
        pushTlv(realTlvs, 0x11u, std::vector<uint8_t>(realImei, realImei + 15));
        auto fReal = makeDmsFrame(kIOQcomImsDmsGetSerialNumbers, realTlvs);
        std::vector<uint8_t> bufReal(fReal.size() + 32u, 0u);
        memcpy(bufReal.data(), fReal.data(), fReal.size());
        assert(ioQcomBbImsPatchDmsDeviceIds(bufReal.data(), (uint32_t)fReal.size(),
               (uint32_t)bufReal.size(), "000000000000000") == (uint32_t)fReal.size());
        const uint8_t *rv = ioQcomDataFindTlv(bufReal.data() + 6, (uint32_t)fReal.size() - 6u, 0x11u, &ilen);
        assert(rv && ilen == 15u && memcmp(rv, realImei, 15u) == 0);

        /* Error result, wrong msg, invalid fallback, small cap -> strict no-op */
        std::vector<uint8_t> errTlvs;
        pushTlv(errTlvs, 0x02u, { 1u, 0u, 3u, 0u });
        auto fErr = makeDmsFrame(kIOQcomImsDmsGetSerialNumbers, errTlvs);
        std::vector<uint8_t> bufErr(fErr.size() + 32u, 0u);
        memcpy(bufErr.data(), fErr.data(), fErr.size());
        assert(ioQcomBbImsPatchDmsDeviceIds(bufErr.data(), (uint32_t)fErr.size(),
               (uint32_t)bufErr.size(), "000000000000000") == (uint32_t)fErr.size());
        assert(ioQcomBbImsPatchDmsDeviceIds(buf.data(), origLen, origLen + 10u, "000000000000000") == origLen);
        assert(ioQcomBbImsPatchDmsDeviceIds(buf.data(), origLen, (uint32_t)buf.size(), "00000000000000") == origLen);
        assert(ioQcomBbImsPatchDmsDeviceIds(buf.data(), origLen, (uint32_t)buf.size(), "00000000000000a") == origLen);
    }

    /* T8: DMS 0x0024 empty-MDN normalization to QMI_ERR_NOT_PROVISIONED (0x0010) */
    {
        auto makeDms24 = [](const std::vector<uint8_t> &tlvs) {
            std::vector<uint8_t> f(13u + tlvs.size(), 0u);
            f[0] = kIOQcomQmuxIfType;
            ioQcomQmuxWr16(f.data() + 1, (uint16_t)(f.size() - 1u));
            f[3] = 0x80u;
            f[4] = kIOQcomQmuxSvcDms;
            f[5] = 0x02u;
            f[6] = kIOQcomQmuxTypeResponse;
            ioQcomQmuxWr16(f.data() + 7, 0x0015u);
            ioQcomQmuxWr16(f.data() + 9, kIOQcomImsDmsGetVoiceNumber);
            ioQcomQmuxWr16(f.data() + 11, (uint16_t)tlvs.size());
            if (!tlvs.empty()) memcpy(f.data() + 13, tlvs.data(), tlvs.size());
            return f;
        };
        auto checkNotProv = [](const std::vector<uint8_t> &f, uint32_t newLen) {
            assert(newLen == 20u);
            assert(ioQcomQmuxRd16(f.data() + 1) == 19u);
            assert(ioQcomDataSduValid(f.data() + 6, 14u));
            uint32_t rlen = 0u;
            const uint8_t *res = ioQcomDataFindTlv(f.data() + 6, 14u, 0x02u, &rlen);
            assert(res && rlen == 4u && ioQcomQmuxRd16(res) == 1u && ioQcomQmuxRd16(res + 2u) == 0x0010u);
        };

        /* Empty TLV 0x01 (0 bytes) + SUCCESS -> rewritten to 20B NOT_PROVISIONED */
        std::vector<uint8_t> emptyTlvs;
        pushTlv(emptyTlvs, 0x02u, { 0u, 0u, 0u, 0u });
        pushTlv(emptyTlvs, 0x01u, {});
        auto fEmpty = makeDms24(emptyTlvs);
        bool rewrote = false;
        checkNotProv(fEmpty, ioQcomBbImsFixDmsVoiceNumber(fEmpty.data(), (uint32_t)fEmpty.size(), &rewrote));
        assert(rewrote);

        /* NUL-only TLV 0x01 + SUCCESS -> rewritten */
        std::vector<uint8_t> nulTlvs;
        pushTlv(nulTlvs, 0x02u, { 0u, 0u, 0u, 0u });
        pushTlv(nulTlvs, 0x01u, { 0u });
        auto fNul = makeDms24(nulTlvs);
        checkNotProv(fNul, ioQcomBbImsFixDmsVoiceNumber(fNul.data(), (uint32_t)fNul.size(), &rewrote));
        assert(rewrote);

        /* Missing TLV 0x01 + SUCCESS -> rewritten */
        std::vector<uint8_t> noTlv;
        pushTlv(noTlv, 0x02u, { 0u, 0u, 0u, 0u });
        auto fNoTlv = makeDms24(noTlv);
        checkNotProv(fNoTlv, ioQcomBbImsFixDmsVoiceNumber(fNoTlv.data(), (uint32_t)fNoTlv.size(), &rewrote));
        assert(rewrote);

        /* err=37 -> rewritten */
        std::vector<uint8_t> err37Tlvs;
        pushTlv(err37Tlvs, 0x02u, { 1u, 0u, 37u, 0u });
        auto fErr37 = makeDms24(err37Tlvs);
        checkNotProv(fErr37, ioQcomBbImsFixDmsVoiceNumber(fErr37.data(), (uint32_t)fErr37.size(), &rewrote));
        assert(rewrote);

        /* Real non-empty voice number -> strict pass-through (never overwritten!) */
        std::vector<uint8_t> realTlvs;
        pushTlv(realTlvs, 0x02u, { 0u, 0u, 0u, 0u });
        const char mdn[] = "18912345678";
        pushTlv(realTlvs, 0x01u, std::vector<uint8_t>(mdn, mdn + 11));
        auto fReal = makeDms24(realTlvs);
        auto fRealOrig = fReal;
        assert(ioQcomBbImsFixDmsVoiceNumber(fReal.data(), (uint32_t)fReal.size(), &rewrote) == (uint32_t)fReal.size());
        assert(!rewrote && fReal == fRealOrig);

        /* Already err=0x0010 -> no-op */
        std::vector<uint8_t> npTlvs;
        pushTlv(npTlvs, 0x02u, { 1u, 0u, 0x10u, 0u });
        auto fNp = makeDms24(npTlvs);
        assert(ioQcomBbImsFixDmsVoiceNumber(fNp.data(), (uint32_t)fNp.size(), &rewrote) == (uint32_t)fNp.size());
        assert(!rewrote);

        /* Unrelated error (err=3) -> untouched */
        std::vector<uint8_t> err3Tlvs;
        pushTlv(err3Tlvs, 0x02u, { 1u, 0u, 3u, 0u });
        auto fErr3 = makeDms24(err3Tlvs);
        auto fErr3Orig = fErr3;
        assert(ioQcomBbImsFixDmsVoiceNumber(fErr3.data(), (uint32_t)fErr3.size(), &rewrote) == (uint32_t)fErr3.size());
        assert(!rewrote && fErr3 == fErr3Orig);
    }

    /* T9: NAS 0x0074 (IND TLV 0x01) / 0x0073 (RESP TLV 0x10) SMS-over-IMS bit flip */
    {
        /* IND 0x0074 with LTE mode=8 and voice-only mask=1 -> flips to 3 (voice | sms) */
        std::vector<uint8_t> indTlvs;
        pushTlv(indTlvs, 0x01u, { 8u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u });
        auto sInd = makeSdu(kIOQcomQmuxTypeIndication, 0u, kIOQcomImsNasImsPrefInd, indTlvs);
        uint8_t mode = 0u;
        assert(ioQcomBbImsEnableSmsInNasPref(sInd.data(), (uint32_t)sInd.size(), &mode));
        assert(mode == 8u);
        uint32_t plen = 0u;
        const uint8_t *pv = ioQcomDataFindTlv(sInd.data(), (uint32_t)sInd.size(), 0x01u, &plen);
        assert(pv && plen == 9u && pv[0] == 8u && pv[1] == 3u);
        /* Idempotent once bit 1 is set */
        assert(!ioQcomBbImsEnableSmsInNasPref(sInd.data(), (uint32_t)sInd.size(), &mode));

        /* RESP 0x0073 with TLV 0x02 ok + TLV 0x10 voice-only -> flips to 3 */
        std::vector<uint8_t> respTlvs;
        pushTlv(respTlvs, 0x02u, { 0u, 0u, 0u, 0u });
        pushTlv(respTlvs, 0x10u, { 8u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u });
        auto sResp = makeSdu(kIOQcomQmuxTypeResponse, 7u, kIOQcomImsNasGetImsPref, respTlvs);
        assert(ioQcomBbImsEnableSmsInNasPref(sResp.data(), (uint32_t)sResp.size(), &mode));
        pv = ioQcomDataFindTlv(sResp.data(), (uint32_t)sResp.size(), 0x10u, &plen);
        assert(pv && plen == 9u && pv[1] == 3u);

        /* Mask=0 (IMS disabled) or mode=0 -> strict no-op */
        std::vector<uint8_t> zeroMask;
        pushTlv(zeroMask, 0x01u, { 8u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u });
        auto sZero = makeSdu(kIOQcomQmuxTypeIndication, 0u, kIOQcomImsNasImsPrefInd, zeroMask);
        assert(!ioQcomBbImsEnableSmsInNasPref(sZero.data(), (uint32_t)sZero.size(), &mode));
        std::vector<uint8_t> zeroMode;
        pushTlv(zeroMode, 0x01u, { 0u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u });
        auto sZMode = makeSdu(kIOQcomQmuxTypeIndication, 0u, kIOQcomImsNasImsPrefInd, zeroMode);
        assert(!ioQcomBbImsEnableSmsInNasPref(sZMode.data(), (uint32_t)sZMode.size(), &mode));
    }

    printf("PASS: B6 VoLTE/IMS shims (NAS VoPS+SMS, WDS ims v6, AUDIO 0xe1, IMSRTP 0x28, WDS 0x5561 DAD, DMS 0x0025/0x0024, QMUX CTL)\n");
    return 0;
}
"""

def build_and_run(td: Path, overrides: dict, tag: str) -> int:
    sarm = td / "arm"
    sarm.mkdir(parents=True, exist_ok=True)
    for fn in ("IOQcomBasebandSahara.h", "IOQcomBasebandQmux.h",
               "IOQcomBasebandData.h", "IOQcomBasebandIms.h"):
        (sarm / fn).write_text(overrides.get(fn, (arm / fn).read_text()))
    (td / "harness.cpp").write_text(HARNESS)
    exe = td / f"test_{tag}"
    c = subprocess.run([
        "clang++", "-std=gnu++17", "-O1", "-g",
        "-Wall", "-Wextra", "-Werror", "-Wimplicit-int-conversion",
        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        "-I", str(sarm),
        str(td / "harness.cpp"),
        "-o", str(exe),
    ], capture_output=True, text=True)
    if c.returncode != 0:
        print(f"COMPILE FAIL ({tag}):\n{c.stderr}", file=sys.stderr)
        return 99
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15)
    if tag == "baseline":
        print(r.stdout.strip())
        if r.returncode != 0:
            print(r.stderr, file=sys.stderr)
    return r.returncode

MUTATIONS = [
    ("vops_wrong_tlv", "IOQcomBasebandIms.h",
     "ioQcomDataFindTlv(sdu, sduLen, 0x21u, &vlen)",
     "ioQcomDataFindTlv(sdu, sduLen, 0x22u, &vlen)"),
    ("vops_skip_lte_gate", "IOQcomBasebandIms.h",
     "if (!ioQcomDataFindTlv(sdu, sduLen, 0x14u, &dummy) &&\n\t    !ioQcomDataFindTlv(sdu, sduLen, 0x19u, &dummy)) {",
     "(void)dummy;\n\tif (false) {"),
    ("vops_skip_4d_resp", "IOQcomBasebandIms.h",
     "(ctl == kIOQcomQmuxTypeResponse && msg == kIOQcomImsNasGetSysInfo)",
     "false"),
    ("wds_ims_wrong_family", "IOQcomBasebandIms.h",
     "sdu[off] = 6u;",
     "sdu[off] = 4u;"),
    ("wds_ims_skip_apn_check", "IOQcomBasebandIms.h",
     "if (!ioQcomBbImsIsApnIms(sdu, sduLen)) return false;",
     "if (false) return false;"),
    ("audio_allow_emergency", "IOQcomBasebandIms.h",
     "if (ev > kIOQcomImsAudioMaxEvent || callType != kIOQcomImsAudioTypeVoip) {",
     "(void)callType;\n\tif (ev > kIOQcomImsAudioMaxEvent) {"),
    ("audio_allow_ev9", "IOQcomBasebandIms.h",
     "kIOQcomImsAudioMaxEvent         = 8u,",
     "kIOQcomImsAudioMaxEvent         = 9u,"),
    ("rtp_send_ind_on_link_mon", "IOQcomBasebandIms.h",
     "const bool needsInd = isSession || (msg == kIOQcomImsRtpConfigRtcpReports);",
     "const bool needsInd = isSession || isLink;"),
    ("rtp_3d_wrong_app_tlv", "IOQcomBasebandIms.h",
     "w += ioQcomDataPutTlv(indTlvs + w, indCap - w, 0x01u, &app, 1u);",
     "w += ioQcomDataPutTlv(indTlvs + w, indCap - w, 0x10u, &app, 1u);"),
    ("rtp_drop_rtcp_ind", "IOQcomBasebandIms.h",
     "const bool needsInd = isSession || (msg == kIOQcomImsRtpConfigRtcpReports);",
     "const bool needsInd = isSession;"),
    ("dad_accept_link_local", "IOQcomBasebandIms.h",
     "if (addr[0] == 0xfeu && (addr[1] & 0xc0u) == 0x80u) return false;",
     "if (false) return false;"),
    ("dad_arm_internet_2e", "IOQcomBasebandIms.h",
     "return (d->imsKind != 1u) && (d->candCount > 0u);",
     "return (d->candCount > 0u);"),
    ("dad_zero_txn", "IOQcomBasebandIms.h",
     "if (txn == 0u) txn = 1u;",
     "if (false) txn = 1u;"),
    ("qmux_always_private_28", "IOQcomBasebandQmux.h",
     "(b != nullptr && b->imsRtpEnabled != 0u && service == kIOQcomQmuxSvcImsRtp)",
     "((b != nullptr || b == nullptr) && service == kIOQcomQmuxSvcImsRtp)"),
    ("dms_overwrite_existing_imei", "IOQcomBasebandIms.h",
     "if (ioQcomDataFindTlv(sdu, sduLen, 0x11u, &ilen) != nullptr) return frameLen;",
     "(void)ilen;"),
    ("dms_skip_qmux_len_update", "IOQcomBasebandIms.h",
     "ioQcomQmuxWr16(frame + 1u, (uint16_t)(newFrameLen - 1u));",
     "(void)newFrameLen;"),
    ("dms_wrong_tlv_id", "IOQcomBasebandIms.h",
     "frame[frameLen] = 0x11u;",
     "frame[frameLen] = 0x12u;"),
    ("dms_mdn_overwrite_real", "IOQcomBasebandIms.h",
     "if (vn && vlen > 0u && vn[0] != '\\0') return frameLen;",
     "(void)vn; (void)vlen;"),
    ("dms_mdn_wrong_err_code", "IOQcomBasebandIms.h",
     "ioQcomQmuxWr16(sdu + 12u, (uint16_t)kIOQcomImsQmiErrNotProvisioned);",
     "ioQcomQmuxWr16(sdu + 12u, 3u);"),
    ("dms_mdn_skip_qmux_len", "IOQcomBasebandIms.h",
     "ioQcomQmuxWr16(frame + 1u, (uint16_t)(kNewLen - 1u));",
     "(void)kNewLen;"),
    ("ims_pref_wrong_ind_tlv", "IOQcomBasebandIms.h",
     "if (ctl == kIOQcomQmuxTypeIndication && msg == kIOQcomImsNasImsPrefInd) {\n\t\ttlvId = 0x01u;",
     "if (ctl == kIOQcomQmuxTypeIndication && msg == kIOQcomImsNasImsPrefInd) {\n\t\ttlvId = 0x10u;"),
    ("ims_pref_enable_without_voice", "IOQcomBasebandIms.h",
     "if ((p[1] & 0x01u) == 0u || (p[1] & 0x02u) != 0u) return false;",
     "if ((p[1] & 0x02u) != 0u) return false;"),
    ("ims_pref_wrong_sms_bit", "IOQcomBasebandIms.h",
     "sdu[off + 1u] = (uint8_t)(sdu[off + 1u] | 0x02u);",
     "sdu[off + 1u] = (uint8_t)(sdu[off + 1u] | 0x04u);"),
]

with tempfile.TemporaryDirectory(prefix="bb-b6-") as tmp:
    td = Path(tmp)
    assert build_and_run(td / "base", {}, "baseline") == 0

    def run_mut(item):
        name, fn, old, new = item
        src = (arm / fn).read_text()
        assert old in src, f"Mutation anchor not found in {fn}: {name}"
        rc = build_and_run(td / f"m_{name}", {fn: src.replace(old, new, 1)}, name)
        return name, rc

    with ThreadPoolExecutor(max_workers=6) as ex:
        results = list(ex.map(run_mut, MUTATIONS))

    survived = [name for name, rc in results if rc == 0]
    compile_fail = [name for name, rc in results if rc == 99]
    assert not compile_fail, f"Mutations failed to compile: {compile_fail}"
    assert not survived, f"Mutations SURVIVED: {survived}"
    print(f"PASS: B6 mutation testing ({len(MUTATIONS)}/{len(MUTATIONS)} killed under ASan+UBSan)")
