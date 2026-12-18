#!/usr/bin/env python3
"""Host ASan+UBSan + mutation verification suite for V0 (QUPv3_0 SE4 + DW7800 + CS35L41 probe)."""

import pathlib
import subprocess
import sys
import tempfile

REPO = pathlib.Path(__file__).resolve().parents[2]
ARM_DIR = REPO / "dxb/xnu/iokit/Kernel/arm"
CODEC_H = ARM_DIR / "IOQcomDW7800Codec.h"
FIFO_H = ARM_DIR / "IOQcomGeniI2cFifo.h"
DW_CPP = ARM_DIR / "IOQcomDW7800.cpp"
DW_H = ARM_DIR / "IOQcomDW7800.h"
QCLK_H = ARM_DIR / "IOQcomQupClock.h"
QCLK_CPP = ARM_DIR / "IOQcomQupClock.cpp"
GPI_H = ARM_DIR / "IOQcomGPIDMA.h"
GPI_CPP = ARM_DIR / "IOQcomGPIDMA.cpp"
I2C_H = ARM_DIR / "IOQcomGeniI2C.h"
I2C_CPP = ARM_DIR / "IOQcomGeniI2C.cpp"
KCFG = REPO / "dxb/xnu/iokit/KernelConfigTables.cpp"
ADT_PY = REPO / "tools/mk-mh2lm-mdss-adt.py"

HARNESS_CPP = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "IOQcomDW7800Codec.h"
#include "IOQcomGeniI2cFifo.h"

int main(void) {
    /* 1. DW7800 IC_INFO validation */
    assert(ioQcomDw7800IsValidIcInfo(0xf8u) == true);
    assert(ioQcomDw7800IsValidIcInfo(0x00u) == false);
    assert(ioQcomDw7800IsValidIcInfo(0xffu) == false);
    assert(ioQcomDw7800IsValidIcInfo(0xf9u) == false);

    /* 2. LDO ceiling enforcement (stock mh2lm 2.8 V max = 0x08) */
    assert(ioQcomDw7800ClampLdoLevel(0x00u) == kDw7800Ldo2p6V);
    assert(ioQcomDw7800ClampLdoLevel(0x07u) == 0x07u);
    assert(ioQcomDw7800ClampLdoLevel(0x08u) == 0x08u);
    assert(ioQcomDw7800ClampLdoLevel(0x09u) == 0x08u);
    assert(ioQcomDw7800ClampLdoLevel(0xffu) == 0x08u);

    /* 3. Burst safety duration clamp (<= 60000 ms) */
    assert(ioQcomDw7800ClampBurstMs(0u) == 0u);
    assert(ioQcomDw7800ClampBurstMs(50u) == 50u);
    assert(ioQcomDw7800ClampBurstMs(60000u) == 60000u);
    assert(ioQcomDw7800ClampBurstMs(60001u) == 60000u);
    assert(ioQcomDw7800ClampBurstMs(0xffffffffu) == 60000u);

    /* 4. FIFO chunking (never exceed target 80 B or I2C payload 31 B) */
    assert(ioQcomDw7800ComputeFifoChunk(0u, 100u) == 31u);
    assert(ioQcomDw7800ComputeFifoChunk(0u, 17u) == 17u);
    assert(ioQcomDw7800ComputeFifoChunk(0u, 0u) == 0u);
    assert(ioQcomDw7800ComputeFifoChunk(60u, 100u) == 20u);
    assert(ioQcomDw7800ComputeFifoChunk(79u, 10u) == 1u);
    assert(ioQcomDw7800ComputeFifoChunk(80u, 10u) == 0u);
    assert(ioQcomDw7800ComputeFifoChunk(81u, 10u) == 0u);
    assert(ioQcomDw7800ComputeFifoChunk(86u, 10u) == 0u);
    assert(ioQcomDw7800ComputeFifoChunk(255u, 10u) == 0u);

    /* 5. CS35L41 32-bit big-endian register address & DEVID decoding */
    uint8_t addr[4] = { 0xaa, 0xbb, 0xcc, 0xdd };
    ioQcomCs35l41EncodeRegAddrBe32(0x00002014u, addr);
    assert(addr[0] == 0x00u && addr[1] == 0x00u && addr[2] == 0x20u && addr[3] == 0x14u);
    ioQcomCs35l41EncodeRegAddrBe32(0x01234567u, addr);
    assert(addr[0] == 0x01u && addr[1] == 0x23u && addr[2] == 0x45u && addr[3] == 0x67u);

    const uint8_t devL[4] = { 0x00u, 0x03u, 0x5au, 0x40u };
    const uint8_t devR[4] = { 0xabu, 0x03u, 0x5au, 0x41u };
    const uint8_t devBad[4] = { 0x00u, 0x03u, 0x5au, 0x42u };
    uint32_t vL = ioQcomCs35l41DecodeValBe32(devL);
    uint32_t vR = ioQcomCs35l41DecodeValBe32(devR);
    uint32_t vBad = ioQcomCs35l41DecodeValBe32(devBad);
    assert(vL == 0x00035a40u);
    assert(vR == 0xab035a41u);
    assert(ioQcomCs35l41IsValidDevid(vL) == true);
    assert(ioQcomCs35l41IsValidDevid(vR) == true);
    assert(ioQcomCs35l41IsValidDevid(vBad) == false);
    assert(ioQcomCs35l41IsValidDevid(0u) == false);

    /* 6. Bounded probe summary formatting (<= 220 B, NUL-terminated) */
    IOQcomDw7800ProbeSnapshot s;
    memset(&s, 0, sizeof(s));
    s.probed = true;
    s.busOpened = true;
    s.dwAck = true;
    s.dwIdValid = true;
    s.clkRestored = true;
    s.pinRestored = true;
    s.icInfo = 0xf8u;
    s.icVersion = 0x11u;
    s.status = 0x00u;
    s.fifoFullness = 0u;
    s.seProto = 3u;
    s.seFwVer = 2u;
    s.fifoDisable = 1u;
    s.gpio36Func = 0u;
    s.gpio36Out = 1u;
    s.gpio36High = 1u;
    s.csLeftDevid = 0x00035a40u;
    s.csRightDevid = 0x00035a41u;
    s.probeAttempts = 1u;

    char buf[220];
    size_t len = ioQcomDw7800FormatProbeSummary(&s, buf, sizeof(buf));
    assert(len > 20u && len < sizeof(buf));
    assert(buf[len] == '\0');
    assert(strstr(buf, "dw=0/0xf8(") != NULL);
    assert(strstr(buf, "ok=1") != NULL);
    assert(strstr(buf, "csL=0/0x35a40") != NULL);
    assert(strstr(buf, "csR=0/0x35a41") != NULL);
    assert(strstr(buf, "rest=1/1") != NULL);

    /* Tiny buffer truncation safety */
    char tiny[12];
    size_t tlen = ioQcomDw7800FormatProbeSummary(&s, tiny, sizeof(tiny));
    assert(tlen == 11u && tiny[11] == '\0');
    assert(ioQcomDw7800FormatProbeSummary(NULL, tiny, sizeof(tiny)) == 0u);
    assert(ioQcomDw7800FormatProbeSummary(&s, NULL, 12u) == 0u);
    assert(ioQcomDw7800FormatProbeSummary(&s, tiny, 0u) == 0u);

    /* 7. GENI FIFO I2C pure-logic register & packing verification */
    assert(ioQcomGeniEncodeSerClkCfg(2u) == 0x21u);
    assert(ioQcomGeniEncodeSclCounters(5u, 12u, 24u) == ((5u << 20) | (12u << 10) | 24u));
    assert(ioQcomGeniEncodeI2cMCmd0(kGeniI2cMCmdWrite, 0x59u, true) ==
           ((1u << 27) | (0x59u << 9) | 4u));
    assert(ioQcomGeniEncodeI2cMCmd0(kGeniI2cMCmdRead, 0x40u, false) ==
           ((2u << 27) | (0x40u << 9)));

    const uint8_t txData[5] = { 0x11, 0x22, 0x33, 0x44, 0x55 };
    uint32_t pos = 0u;
    assert(ioQcomGeniPackTxWord(txData, 5u, &pos) == 0x44332211u && pos == 4u);
    assert(ioQcomGeniPackTxWord(txData, 5u, &pos) == 0x00000055u && pos == 5u);

    uint8_t rxData[5] = { 0, 0, 0, 0, 0 };
    pos = 0u;
    ioQcomGeniUnpackRxWord(0x44332211u, rxData, 5u, &pos);
    ioQcomGeniUnpackRxWord(0xdeadbe55u, rxData, 5u, &pos);
    assert(pos == 5u && memcmp(rxData, txData, 5u) == 0);

    assert(ioQcomGeniClassifyFifoIrqErr(kGeniMIrqCmdDone) == kGeniFifoErrNone);
    assert(ioQcomGeniClassifyFifoIrqErr(kGeniMIrqCmdFailure | kGeniMIrqGp1Nack) == kGeniFifoErrNack);
    assert(ioQcomGeniClassifyFifoIrqErr(kGeniMIrqCmdFailure | kGeniMIrqGp3Proto) == kGeniFifoErrProto);
    assert(ioQcomGeniClassifyFifoIrqErr(kGeniMIrqCmdFailure | kGeniMIrqGp4Arb) == kGeniFifoErrArb);
    assert(ioQcomGeniClassifyFifoIrqErr(kGeniMIrqCmdAbort) == kGeniFifoErrOther);
    assert(ioQcomGeniDecodeTxFifoDepth(16u << 16) == 16u);
    assert(ioQcomGeniDecodeTxFifoDepth(0u) == 16u);

    printf("V0_CODEC_PASS len=%zu\n", len);
    return 0;
}
'''

MUTATIONS = [
    ("M1_wrong_ic_info", "return val == kDw7800ExpectedIcInfo;", "return val == 0xf9u;"),
    ("M2_ldo_zero_uncapped", "if (requested == 0u) return kDw7800Ldo2p6V;", "if (requested == 0u) return 0u;"),
    ("M3_ldo_overvolt_uncapped", "if (requested > kDw7800Ldo2p8VMax) return kDw7800Ldo2p8VMax;", "if (requested > 0x0fu) return 0x0fu;"),
    ("M4_burst_uncapped", "if (requestedMs > kDw7800MaxBurstMs) return kDw7800MaxBurstMs;", "if (requestedMs > 999999u) return 999999u;"),
    ("M5_fifo_overflow", "if ((uint32_t)fifoFullness >= kDw7800FifoTargetBytes) return 0u;", "if ((uint32_t)fifoFullness >= kDw7800FifoHardwareCap) return 0u;"),
    ("M6_fifo_room_wrong", "uint32_t room = kDw7800FifoTargetBytes - (uint32_t)fifoFullness;", "uint32_t room = kDw7800FifoHardwareCap - (uint32_t)fifoFullness;"),
    ("M7_i2c_payload_overflow", "if (chunk > kDw7800I2cMaxPayload) chunk = kDw7800I2cMaxPayload;", "if (chunk > 32u) chunk = 32u;"),
    ("M8_be32_addr_byte0", "out[0] = (uint8_t)((reg >> 24) & 0xffu);", "out[0] = (uint8_t)(reg & 0xffu);"),
    ("M9_be32_val_decode", "((uint32_t)in[1] << 16) |", "((uint32_t)in[2] << 16) |"),
    ("M10_cs_devid_mask", "uint32_t id = raw & kCs35l41DevidMask;", "uint32_t id = raw;"),
    ("M11_cs_devid_l41r", "return (id == kCs35l41DevidL41) || (id == kCs35l41DevidL41R);", "return (id == kCs35l41DevidL41);"),
    ("M12_null_summary_guard", "if (!s || !buf || bufLen == 0u) return 0u;", "if (!s || !buf) return 0u;"),
]

FIFO_MUTATIONS = [
    ("M13_fifo_clk_cfg", "return ((uint32_t)clkDiv << 4) | 1u;", "return ((uint32_t)clkDiv << 4);"),
    ("M14_fifo_scl_shift", "return ((uint32_t)tHigh << 20) | ((uint32_t)tLow << 10) | (uint32_t)tCycle;", "return ((uint32_t)tHigh << 16) | ((uint32_t)tLow << 10) | (uint32_t)tCycle;"),
    ("M15_fifo_mcmd_stretch", "if (stretch) params |= kGeniI2cMParamStretch;", "if (stretch) params |= 0u;"),
    ("M16_fifo_pack_shift", "word |= ((uint32_t)buf[pos] << (p * 8u));", "word |= ((uint32_t)buf[pos] << ((3u - p) * 8u));"),
    ("M17_fifo_unpack_bounds", "for (uint32_t p = 0u; p < 4u && pos < len; ++p, ++pos)", "for (uint32_t p = 0u; p < 3u && pos < len; ++p, ++pos)"),
    ("M18_fifo_err_nack", "if (mStat & kGeniMIrqGp1Nack) return kGeniFifoErrNack;", "if (mStat & kGeniMIrqGp1Nack) return kGeniFifoErrOther;"),
]


def compile_and_run(codec_text: str, fifo_text: str, tmpdir: pathlib.Path, tag: str) -> subprocess.CompletedProcess:
    (tmpdir / "IOQcomDW7800Codec.h").write_text(codec_text, encoding="utf-8")
    (tmpdir / "IOQcomGeniI2cFifo.h").write_text(fifo_text, encoding="utf-8")
    c_path = tmpdir / "harness.cpp"
    bin_path = tmpdir / f"test_{tag}"
    c_path.write_text(HARNESS_CPP, encoding="utf-8")
    cc = subprocess.run(
        ["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
         "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
         "-I", str(tmpdir), str(c_path), "-o", str(bin_path)],
        capture_output=True, text=True
    )
    if cc.returncode != 0:
        raise RuntimeError(f"compile failed ({tag}): {cc.stderr}")
    return subprocess.run([str(bin_path)], capture_output=True, text=True)


def check_static_invariants() -> None:
    dw_cpp = DW_CPP.read_text(encoding="utf-8")
    assert "IOSleep(" not in dw_cpp, "IOQcomDW7800 must not call IOSleep()"
    assert "delay(" not in dw_cpp, "IOQcomDW7800 must not call delay()"
    assert "writeBytes(" not in dw_cpp, "V0 read-only probe must not write I2C bytes"
    assert "IOWorkLoop::workLoop()" in dw_cpp, "IOQcomDW7800 must own IOWorkLoop"
    assert "IOCommandGate::commandGate" in dw_cpp, "IOQcomDW7800 must use IOCommandGate"
    assert "IOTimerEventSource::timerEventSource" in dw_cpp, "IOQcomDW7800 must use IOTimerEventSource"
    assert "registerPowerDriver(" in dw_cpp and "PMstop()" in dw_cpp, "IOQcomDW7800 must implement 2-state PM"
    assert "debug, OID_AUTO, sweet_haptics" in dw_cpp, "debug.sweet_haptics sysctl missing"

    kcfg = KCFG.read_text(encoding="utf-8")
    for match in ("qcom,sm8150-qup0-clock", "qcom,sm8150-gpi-dma0", "dongwoon,dw7800"):
        assert match in kcfg, f"KernelConfigTables missing {match}"

    qclk_h = QCLK_H.read_text(encoding="utf-8")
    assert "kIOQcomQup0GccClkPa    = 0x00117000u" in qclk_h
    assert "kIOQcomQup0OffVote0    = 0x000cu" in qclk_h
    assert "kIOQcomQup0ClkS4       = (1u << 14)" in qclk_h

    gpi_cpp = GPI_CPP.read_text(encoding="utf-8")
    assert "copyControllerForWrapper(" in gpi_cpp
    assert "kIOQcomSmmuSidQup0Gpi" in gpi_cpp
    assert "kIOQcomSmmuSidQup0Se" in gpi_cpp

    i2c_cpp = I2C_CPP.read_text(encoding="utf-8")
    assert "copyControllerForWrapper(fWrapperId)" in i2c_cpp
    assert "acquireSession(" in i2c_cpp and "releaseSession(" in i2c_cpp

    adt_py = ADT_PY.read_text(encoding="utf-8")
    for token in ("--qupv3-0", "qcom,sm8150-qup0-clock", "637, 0, 4",
                  "qupv3-0", "se4-i2c", "b'fifo\\0'", "dongwoon,dw7800", "cirrus,cs35l41"):
        assert token in adt_py, f"mk-mh2lm-mdss-adt.py missing {token}"


def main() -> int:
    check_static_invariants()
    orig_codec = CODEC_H.read_text(encoding="utf-8")
    orig_fifo = FIFO_H.read_text(encoding="utf-8")
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        res = compile_and_run(orig_codec, orig_fifo, tmp, "clean")
        if res.returncode != 0 or "V0_CODEC_PASS" not in res.stdout:
            sys.stderr.write(f"Clean test failed:\n{res.stdout}\n{res.stderr}\n")
            return 1

        killed = 0
        total = len(MUTATIONS) + len(FIFO_MUTATIONS)
        for name, old, new in MUTATIONS:
            assert old in orig_codec, f"Mutation target missing for {name}: {old}"
            mres = compile_and_run(orig_codec.replace(old, new, 1), orig_fifo, tmp, name)
            if mres.returncode == 0:
                sys.stderr.write(f"SURVIVED mutation {name}!\n")
                return 1
            killed += 1
        for name, old, new in FIFO_MUTATIONS:
            assert old in orig_fifo, f"Mutation target missing for {name}: {old}"
            mres = compile_and_run(orig_codec, orig_fifo.replace(old, new, 1), tmp, name)
            if mres.returncode == 0:
                sys.stderr.write(f"SURVIVED mutation {name}!\n")
                return 1
            killed += 1

    print(f"[PASS] V0 QUP0+GENI-FIFO+DW7800+CS35L41 ASan+UBSan + static invariants + {killed}/{total} mutations killed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
