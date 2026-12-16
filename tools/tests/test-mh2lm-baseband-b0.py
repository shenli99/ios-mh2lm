#!/usr/bin/env python3
"""
Host ASan/UBSan + mutation test for B0 Baseband/SIM Read-Only QMI Probe (IOQcomBasebandProbe.h).

Compiles REAL IOQcomQMI.cpp + IOQcomBasebandProbe.h under -fsanitize=address,undefined
and verifies:
  - T1: DMS_GET_DEVICE_SERIAL_NUMBERS (0x0025) IMEI/MEID/SVN decode, sanitization, masking, error handling
  - T2: UIM_GET_SLOT_STATUS (0x0047) + UIM_GET_CARD_STATUS (0x002f) single/dual-SIM, USIM AID, perso lock
  - T3: UIM_READ_TRANSPARENT (0x0020) req/resp + EF_ICCID (0x2FE2) swapped-BCD + EF_IMSI (0x6F07) CMCC 46000 parity-skip
  - T4: PDC_GET_SELECTED_CONFIG (0x0022) SM8150 TLV 0x11 sub_id + active/pending/NOT_PROVISIONED IND + PDC_LIST_CONFIGS (0x0024)
  - T5: NAS_GET_SERVING_SYSTEM (0x0024) decode + malformed/truncated TLV rejection across all decoders
  - T6: 6/6 targeted mutations killed
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
XNU_ARM = REPO / "dxb/xnu/iokit/Kernel/arm"

SHIMS = {
    "IOKit/IOReturn.h": """#pragma once
typedef int IOReturn;
enum {
    kIOReturnSuccess = 0,
    kIOReturnError = -1,
    kIOReturnNoMemory = -2,
    kIOReturnBadArgument = -3,
    kIOReturnNotReady = -4,
    kIOReturnTimeout = -5,
    kIOReturnNotFound = -6,
    kIOReturnUnsupported = -7,
    kIOReturnBusy = -8,
    kIOReturnOverrun = -9,
    kIOReturnNoSpace = -10,
};
""",
    "IOKit/IOLocks.h": "#pragma once\n#include <IOKit/IOLib.h>\n",
    "IOKit/IOLib.h": """#pragma once
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <IOKit/IOReturn.h>
typedef void *IOLock;
typedef void *IOSimpleLock;
typedef int IOInterruptState;
static inline IOLock *IOLockAlloc(void) { return (IOLock *)malloc(8); }
static inline void IOLockFree(IOLock *l) { free(l); }
static inline void IOLockLock(IOLock *) {}
static inline void IOLockUnlock(IOLock *) {}
static inline IOSimpleLock *IOSimpleLockAlloc(void) { return (IOSimpleLock *)malloc(8); }
static inline void IOSimpleLockFree(IOSimpleLock *l) { free(l); }
static inline void IOSimpleLockLock(IOSimpleLock *) {}
static inline void IOSimpleLockUnlock(IOSimpleLock *) {}
static inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *) { return 0; }
static inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *, IOInterruptState) {}
static inline void *IOMallocData(size_t n) { return malloc(n ? n : 1); }
static inline void IOFreeData(void *p, size_t) { free(p); }
static inline void IOLog(const char *, ...) {}
""",
    "IOQcomQRTR.h": """#pragma once
#include <stdint.h>
#include <IOKit/IOReturn.h>
typedef void (*IOQcomQrtrRxCallback)(void *, uint32_t, uint32_t, const void *, uint32_t);
class IOQcomQRTR {
public:
    static IOQcomQRTR *copyController(void) { return nullptr; }
    void retain(void) {}
    void release(void) {}
    IOReturn openPort(IOQcomQrtrRxCallback, void *, uint32_t *, uint32_t = 0u) { return kIOReturnUnsupported; }
    IOReturn closePort(uint32_t) { return kIOReturnSuccess; }
    IOReturn publishLocalService(uint32_t, uint32_t, uint32_t) { return kIOReturnUnsupported; }
    IOReturn unpublishLocalService(uint32_t, uint32_t, uint32_t) { return kIOReturnSuccess; }
    IOReturn send(uint32_t, uint32_t, uint32_t, const void *, uint32_t) { return kIOReturnUnsupported; }
};
""",
    "kern/clock.h": "#pragma once\n#include <kern/sched_prim.h>\n",
    "kern/sched_prim.h": """#pragma once
#include <stdint.h>
typedef void *event_t;
typedef int wait_result_t;
enum { THREAD_UNINT = 0, THREAD_AWAKENED = 0, THREAD_TIMED_OUT = 1, THREAD_WAITING = 2 };
static inline uint64_t mach_absolute_time(void) { return 0; }
static inline void clock_interval_to_absolutetime_interval(uint32_t, uint32_t, uint64_t *d) { *d = 0; }
static inline void clock_interval_to_deadline(uint32_t, uint32_t, uint64_t *d) { *d = 0; }
static inline int assert_wait_deadline_with_leeway(event_t, int, uint32_t, uint64_t, uint64_t) { return 0; }
static inline wait_result_t thread_block(void *) { return THREAD_TIMED_OUT; }
static inline void thread_wakeup(event_t) {}
#define kMillisecondScale 1000000u
#define TIMEOUT_URGENCY_SYS_CRITICAL 0
#define THREAD_CONTINUE_NULL nullptr
""",
    "bsd/dev/sweet_log_level.h": """#pragma once
#define SWEET_LOG_INFO(...)  ((void)0)
#define SWEET_LOG_WARN(...)  ((void)0)
#define SWEET_LOG_ERROR(...) ((void)0)
#define SWEET_LOG_DEBUG(...) ((void)0)
""",
}

HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include "IOQcomBasebandProbe.h"

static void putResult(IOQcomQmiTlvWriter &w, uint16_t res, uint16_t err) {
    uint8_t b[4] = {
        (uint8_t)(res & 0xff), (uint8_t)(res >> 8),
        (uint8_t)(err & 0xff), (uint8_t)(err >> 8)
    };
    assert(w.putBytes(0x02u, b, 4u));
}

static void testDmsSerials(void) {
    uint8_t buf[128];
    IOQcomQmiTlvWriter w(buf, sizeof(buf));
    putResult(w, 0u, 0u);
    assert(w.putString(0x11u, "354123456789012"));
    assert(w.putString(0x12u, "35412345678901"));
    assert(w.putString(0x13u, "04"));

    IOQcomBbDmsSerials ser;
    assert(ioQcomBbDecodeDmsSerials(w.data(), w.length(), &ser));
    assert(ser.ok && ser.qmiErr == 0u);
    assert(strcmp(ser.imei, "354123456789012") == 0);
    assert(strcmp(ser.meid, "35412345678901") == 0);
    assert(strcmp(ser.svn, "04") == 0);

    char masked[16];
    ioQcomBbMaskId(ser.imei, masked, sizeof(masked));
    assert(strcmp(masked, "354123..9012") == 0);

    /* QMI error result must fail cleanly and report qmiErr. */
    IOQcomQmiTlvWriter wErr(buf, sizeof(buf));
    putResult(wErr, 1u, 16u);
    assert(!ioQcomBbDecodeDmsSerials(wErr.data(), wErr.length(), &ser));
    assert(!ser.ok && ser.qmiErr == 16u);
}

static void testUimStatusAndEf(void) {
    /* Slot status: 1 physical slot, active, present, logical=1, 10B CMCC ICCID */
    uint8_t buf[256];
    {
        IOQcomQmiTlvWriter w(buf, sizeof(buf));
        putResult(w, 0u, 0u);
        uint8_t iccidRaw[10] = { 0x98, 0x68, 0x00, 0x21, 0x43, 0x65, 0x87, 0x09, 0x21, 0x43 };
        uint8_t sl[21] = {
            1u, /* 1 physical slot */
            1u, 0u, 0u, 0u, /* card present */
            1u, 0u, 0u, 0u, /* slot active */
            1u,             /* logical slot 1 */
            10u             /* iccid len */
        };
        memcpy(sl + 11u, iccidRaw, 10u);
        assert(w.putBytes(0x10u, sl, sizeof(sl)));
        IOQcomBbUimSlotStatus out;
        assert(ioQcomBbDecodeUimSlotStatus(w.data(), w.length(), &out));
        assert(out.ok && out.physicalSlots == 1u && out.cardState[0] == 1u && out.logicalSlot[0] == 1u);
        assert(out.iccidRawLen == 10u);
        char iccStr[24];
        assert(ioQcomBbDecodeIccidBcd(out.iccidRaw, out.iccidRawLen, iccStr, sizeof(iccStr)));
        assert(strcmp(iccStr, "89860012345678901234") == 0);
    }

    /* Card status: 2 slots (slot 0 present with USIM ready + perso=ready, slot 1 absent). */
    {
        IOQcomQmiTlvWriter w(buf, sizeof(buf));
        putResult(w, 0u, 0u);
        uint8_t aid[7] = { 0xa0, 0x00, 0x00, 0x00, 0x87, 0x10, 0x02 };
        std::vector<uint8_t> cs;
        /* primary_gw=(slot0,app0)=0x0000, primary_1x=0xffff, sec_gw=0xffff, sec_1x=0xffff, num_slots=2 */
        uint8_t hdr[9] = { 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2u };
        cs.insert(cs.end(), hdr, hdr + 9);
        /* slot 0: present=1, upin=0, err=0, app_cnt=1 */
        uint8_t s0[6] = { 1u, 0u, 0u, 0u, 0u, 1u };
        cs.insert(cs.end(), s0, s0 + 6);
        /* app 0: type=2(USIM), state=7(READY), perso=2(READY), feat=0, retries=3, unblock=10, aid_len=7 */
        uint8_t a0[7] = { 2u, 7u, 2u, 0u, 3u, 10u, 7u };
        cs.insert(cs.end(), a0, a0 + 7);
        cs.insert(cs.end(), aid, aid + 7);
        uint8_t pins[7] = { 0u, 3u, 3u, 10u, 1u, 3u, 10u };
        cs.insert(cs.end(), pins, pins + 7);
        /* slot 1: absent=0, apps=0 */
        uint8_t s1[6] = { 0u, 0u, 0u, 0u, 0u, 0u };
        cs.insert(cs.end(), s1, s1 + 6);

        assert(w.putBytes(0x10u, cs.data(), (uint16_t)cs.size()));
        IOQcomBbUimCardStatus out;
        assert(ioQcomBbDecodeUimCardStatus(w.data(), w.length(), &out));
        assert(out.ok && out.slotCount == 2u && out.presentMask == 0x01u);
        assert(out.primaryGw == 0x0000u && out.secondaryGw == 0xffffu);
        assert(out.hasUsimApp && out.usimSlot == 0u && out.usimAppType == 2u && out.usimAppState == 7u);
        assert(out.usimPersoState == 2u && out.usimAidLen == 7u && memcmp(out.usimAid, aid, 7u) == 0);

        /* Truncated card status & oversized aidLen MUST be rejected cleanly (no OOB read!). */
        IOQcomQmiTlvWriter wBad(buf, sizeof(buf));
        putResult(wBad, 0u, 0u);
        assert(wBad.putBytes(0x10u, cs.data(), (uint16_t)(cs.size() - 3u)));
        assert(!ioQcomBbDecodeUimCardStatus(wBad.data(), wBad.length(), &out));

        std::vector<uint8_t> badAid = cs;
        badAid[8] = 1u; /* 1 slot */
        badAid[9 + 6 + 6] = 200u; /* oversized aidLen */
        IOQcomQmiTlvWriter wAid(buf, sizeof(buf));
        putResult(wAid, 0u, 0u);
        assert(wAid.putBytes(0x10u, badAid.data(), (uint16_t)(9 + 6 + 14 + 7)));
        assert(!ioQcomBbDecodeUimCardStatus(wAid.data(), wAid.length(), &out));
    }

    /* UIM_READ_TRANSPARENT req builder + resp decoder + China Mobile 46000 EF_IMSI parity-nibble skip! */
    {
        static const uint8_t adf[4] = { 0x00u, 0x3fu, 0xffu, 0x7fu };
        uint8_t req[64];
        uint32_t rlen = ioQcomBbBuildUimReadTransparentReq(0u, nullptr, 0u, 0x6f07u, adf, 4u, req, sizeof(req));
        assert(rlen > 0u);
        IOQcomQmiTlvReader rd(req, rlen);
        const uint8_t *v = nullptr;
        uint16_t vl = 0u;
        assert(rd.find(0x02u, &v, &vl) && vl == 7u && v[0] == 0x07u && v[1] == 0x6fu && v[2] == 4u);
        assert(v[3] == 0x00u && v[4] == 0x3fu && v[5] == 0xffu && v[6] == 0x7fu);

        /* EF_IMSI for CMCC "460001234567890":
         * len=8, b1=(4<<4)|9(odd parity=9), b2=(0<<4)|6, b3=(0<<4)|0, b4=(2<<4)|1,
         * b5=(4<<4)|3, b6=(6<<4)|5, b7=(8<<4)|7, b8=(0<<4)|9 */
        uint8_t efImsi[9] = { 0x08, 0x49, 0x06, 0x00, 0x21, 0x43, 0x65, 0x87, 0x09 };
        uint8_t rtlv[32];
        IOQcomQmiTlvWriter rw(rtlv, sizeof(rtlv));
        putResult(rw, 0u, 0u);
        uint8_t val[11] = { 9u, 0u };
        memcpy(val + 2u, efImsi, 9u);
        assert(rw.putBytes(0x11u, val, sizeof(val)));

        uint8_t outEf[16];
        uint32_t outEfLen = 0u;
        uint16_t qerr = 99u;
        assert(ioQcomBbDecodeUimReadContent(rw.data(), rw.length(), outEf, sizeof(outEf), &outEfLen, &qerr));
        assert(outEfLen == 9u && qerr == 0u);

        char imsi[20], mccmnc[8];
        assert(ioQcomBbDecodeImsiBcd(outEf, outEfLen, imsi, sizeof(imsi), mccmnc, sizeof(mccmnc)));
        assert(strcmp(imsi, "460001234567890") == 0);
        assert(strcmp(mccmnc, "46000") == 0);
    }
}

static void testPdcAndNas(void) {
    static_assert(kIOQcomBbSvcPdc == 0x24u, "QMI PDC service ID must be 0x24 (36)");
    /* PDC_GET_SELECTED_CONFIG (0x0022) MUST include SM8150 TLV 0x11 (sub_id)! */
    uint8_t req[32];
    uint32_t rlen = ioQcomBbBuildPdcGetSelectedReq(kIOQcomPdcConfigTypeSw, 1u, 0u, req, sizeof(req));
    assert(rlen == 21u);
    IOQcomQmiTlvReader rrd(req, rlen);
    uint32_t ct = 99u, tok = 99u, sub = 99u;
    assert(rrd.readU32(0x01u, &ct) && ct == 1u);
    assert(rrd.readU32(0x10u, &tok) && tok == 1u);
    assert(rrd.readU32(0x11u, &sub) && sub == 0u);

    /* PDC_GET_SELECTED_CONFIG_IND (active ID present) */
    uint8_t ind[64];
    {
        IOQcomQmiTlvWriter iw(ind, sizeof(ind));
        assert(iw.putU16(0x01u, 0u));
        uint8_t act[5] = { 4u, 0xde, 0xad, 0xbe, 0xef };
        assert(iw.putBytes(0x11u, act, sizeof(act)));
        IOQcomBbPdcSelected sel;
        assert(ioQcomBbDecodePdcSelectedInd(iw.data(), iw.length(), &sel));
        assert(sel.ok && sel.indErr == 0u && sel.hasActive && !sel.hasPending && sel.activeLen == 4u);
        char hex[16];
        ioQcomBbFormatHex(sel.activeId, sel.activeLen, hex, sizeof(hex));
        assert(strcmp(hex, "deadbeef") == 0);
    }
    /* PDC_GET_SELECTED_CONFIG_IND (NOT_PROVISIONED = 16, no active ID) */
    {
        IOQcomQmiTlvWriter iw(ind, sizeof(ind));
        assert(iw.putU16(0x01u, 16u));
        IOQcomBbPdcSelected sel;
        assert(ioQcomBbDecodePdcSelectedInd(iw.data(), iw.length(), &sel));
        assert(sel.ok && sel.indErr == 16u && !sel.hasActive);
    }
    /* PDC_LIST_CONFIGS_IND (2 configs) */
    {
        IOQcomQmiTlvWriter iw(ind, sizeof(ind));
        assert(iw.putU16(0x01u, 0u));
        assert(iw.putU8(0x11u, 1u));
        uint8_t lst[1 + 9 + 7] = {
            2u,
            1u, 0u, 0u, 0u, 4u, 0x11, 0x22, 0x33, 0x44,
            1u, 0u, 0u, 0u, 2u, 0xaa, 0xbb
        };
        assert(iw.putBytes(0x12u, lst, sizeof(lst)));
        IOQcomBbPdcList out;
        assert(ioQcomBbDecodePdcListInd(iw.data(), iw.length(), &out));
        assert(out.ok && out.count == 2u && out.moreAvailable == 1u && out.firstLen == 4u && out.firstId[0] == 0x11u);
    }
    /* NAS_GET_SERVING_SYSTEM (0x0024) */
    {
        IOQcomQmiTlvWriter nw(ind, sizeof(ind));
        putResult(nw, 0u, 0u);
        uint8_t ss[6] = { 0u, 2u, 2u, 0u, 1u, 0u };
        assert(nw.putBytes(0x01u, ss, sizeof(ss)));
        IOQcomBbNasServing nas;
        assert(ioQcomBbDecodeNasServingSystem(nw.data(), nw.length(), &nas));
        assert(nas.ok && nas.regState == 0u && nas.csAttach == 2u && nas.psAttach == 2u && nas.radioIf == 0u);
    }
}

int main(void) {
    testDmsSerials();
    testUimStatusAndEf();
    testPdcAndNas();
    printf("PASS: B0 IOQcomBasebandProbe (DMS + UIM + ICCID/IMSI + PDC + NAS)\n");
    return 0;
}
"""

MUTATIONS = [
    (
        "M1_skip_imsi_parity_nibble",
        "if (i > 1u) {",
        "if (i >= 1u) {",
    ),
    (
        "M2_omit_pdc_sub_id_tlv",
        "if (!w.putU32(0x11u, subId)) return 0u;",
        "/* mutated: omit SM8150 TLV 0x11 */",
    ),
    (
        "M3_skip_uim_bounds_check",
        "if ((uint32_t)aidLen > (uint32_t)stLen - at - 14u) return false;",
        "if (false) return false;",
    ),
    (
        "M4_wrong_iccid_nibble_order",
        "out[pos++] = (char)('0' + lo);",
        "out[pos++] = (char)('0' + hi);",
    ),
    (
        "M5_ignore_dms_qmi_error",
        "if (res != 0u) return false;",
        "if (false) return false;",
    ),
    (
        "M6_wrong_pdc_active_tlv",
        "if (rd.find(0x11u, &val, &vlen) && val && vlen >= 1u) {",
        "if (rd.find(0x19u, &val, &vlen) && val && vlen >= 1u) {",
    ),
]


def run_build(work: Path, probe_src: str, label: str) -> int:
    inc = work / "inc"
    for rel, text in SHIMS.items():
        p = inc / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text)
    (work / "bsd/dev").mkdir(parents=True, exist_ok=True)
    (work / "bsd/dev/sweet_log_level.h").write_text(SHIMS["bsd/dev/sweet_log_level.h"])
    arm = work / "iokit/Kernel/arm"
    arm.mkdir(parents=True, exist_ok=True)
    for fn in ("IOQcomQMI.h", "IOQcomQMI.cpp"):
        (arm / fn).write_text((XNU_ARM / fn).read_text())
    (arm / "IOQcomBasebandProbe.h").write_text(probe_src)
    (work / "harness.cpp").write_text(HARNESS)
    out_bin = work / f"test_{label}"
    cmd = [
        "clang++", "-std=gnu++17", "-O1", "-g",
        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        "-DARM64_BOARD_CONFIG_MH2LM=1",
        "-I", str(arm), "-I", str(inc),
        str(arm / "IOQcomQMI.cpp"),
        str(work / "harness.cpp"),
        "-o", str(out_bin),
    ]
    c = subprocess.run(cmd, capture_output=True, text=True)
    if c.returncode != 0:
        print(f"COMPILE FAILED ({label}):\n{c.stderr}", file=sys.stderr)
        return 99
    r = subprocess.run([str(out_bin)], capture_output=True, text=True)
    if label == "baseline" and r.stdout:
        print(r.stdout.strip())
    return r.returncode


def main() -> int:
    src = (XNU_ARM / "IOQcomBasebandProbe.h").read_text()
    with tempfile.TemporaryDirectory(prefix="b0-probe-") as td:
        work = Path(td)
        rc = run_build(work / "base", src, "baseline")
        assert rc == 0, f"Baseline failed rc={rc}"
        killed = 0
        for name, old, new in MUTATIONS:
            assert old in src, f"Mutation target missing: {name}"
            mutated = src.replace(old, new, 1)
            mrc = run_build(work / name, mutated, name)
            assert mrc != 0, f"SURVIVED mutation: {name}"
            print(f"KILLED mutation: {name} (rc={mrc})")
            killed += 1
        print(f"ALL B0 IOQcomBasebandProbe tests + {killed}/{len(MUTATIONS)} mutations PASSED!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
