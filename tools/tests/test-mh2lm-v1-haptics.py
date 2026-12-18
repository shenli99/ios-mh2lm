#!/usr/bin/env python3
"""Host ASan+UBSan + mutation verification suite for V1 DW7800 waveform/pattern/decimation engine."""

import pathlib
import subprocess
import sys
import tempfile

REPO = pathlib.Path(__file__).resolve().parents[2]
ARM_DIR = REPO / "dxb/xnu/iokit/Kernel/arm"
CODEC_H = ARM_DIR / "IOQcomDW7800Codec.h"
DW_CPP = ARM_DIR / "IOQcomDW7800.cpp"

HARNESS_CPP = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "IOQcomDW7800Codec.h"

int main(void) {
    /* 1. Amplitude & ms->samples conversions */
    assert(ioQcomDw7800ClampAmplitude(0u) == 0u);
    assert(ioQcomDw7800ClampAmplitude(94u) == 94u);
    assert(ioQcomDw7800ClampAmplitude(127u) == 127u);
    assert(ioQcomDw7800ClampAmplitude(200u) == 127u);
    assert(ioQcomDw7800MsToSamples(10u) == 80u);
    assert(ioQcomDw7800MsToSamples(100u) == 800u);
    assert(ioQcomDw7800MsToSamples(999999u) == 60000u * 8u);

    /* 2. Sine synthesis: 150 Hz peak, envelope attack/release, zero at boundaries */
    int8_t peak = ioQcomDw7800SynthSample(13u + 53u, 400u, 127u);
    assert(peak == 127);
    int8_t trough = ioQcomDw7800SynthSample(40u + 53u, 400u, 127u);
    assert(trough == -127);
    int8_t halfPeak = ioQcomDw7800SynthSample(13u + 53u, 400u, 64u);
    assert(halfPeak == 64);
    /* Ramp-in attenuates early samples and release ends cleanly at 0 */
    int8_t early = ioQcomDw7800SynthSample(1u, 400u, 127u);
    assert(early >= 0 && early < 10);
    int8_t last = ioQcomDw7800SynthSample(399u, 400u, 127u);
    assert(last == 0);
    assert(ioQcomDw7800SynthSample(400u, 400u, 127u) == 0);
    assert(ioQcomDw7800SynthSample(13u, 400u, 0u) == 0);

    /* 3. Single pulse pattern: exact sample count & clean stop */
    IOQcomDw7800Pattern p;
    assert(ioQcomDw7800PatternInitPulse(&p, 0u, 94u) == false);
    assert(ioQcomDw7800PatternInitPulse(&p, 50u, 94u) == true);
    uint8_t chunk[31];
    uint32_t total = 0u;
    int maxAbs = 0;
    bool safety = false;
    while (p.active) {
        uint32_t got = ioQcomDw7800PatternFill(&p, chunk, sizeof(chunk), &safety);
        assert(!safety);
        for (uint32_t i = 0u; i < got; ++i) {
            int v = abs((int)(int8_t)chunk[i]);
            if (v > maxAbs) maxAbs = v;
        }
        total += got;
    }
    assert(total == 400u); /* 50 ms * 8 samples/ms */
    assert(maxAbs >= 90 && maxAbs <= 94);
    assert(ioQcomDw7800PatternFill(&p, chunk, sizeof(chunk), &safety) == 0u);

    /* 4. Multi-segment FigVibrator pattern: ON 10ms, OFF 10ms, ON 10ms */
    ioQcomDw7800PatternReset(&p);
    p.segs[0] = { true, 10u };
    p.segs[1] = { false, 10u };
    p.segs[2] = { true, 10u };
    p.segCount = 3u;
    p.segSamplesTotal = ioQcomDw7800MsToSamples(10u);
    p.amplitude = 100u;
    p.active = true;
    uint8_t all[300];
    uint32_t gotAll = ioQcomDw7800PatternFill(&p, all, sizeof(all), &safety);
    assert(gotAll == 240u && !p.active && !safety);
    /* Middle pause segment [80..160) must be strictly zero! */
    for (uint32_t i = 80u; i < 160u; ++i) assert(all[i] == 0u);
    /* First and third active segments must have non-zero energy */
    int sum1 = 0, sum3 = 0;
    for (uint32_t i = 0u; i < 80u; ++i) sum1 += abs((int)(int8_t)all[i]);
    for (uint32_t i = 160u; i < 240u; ++i) sum3 += abs((int)(int8_t)all[i]);
    assert(sum1 > 500 && sum3 > 500);

    /* 5. Repeat pattern MUST hit hard safety cap (kDw7800MaxBurstMs) */
    ioQcomDw7800PatternReset(&p);
    p.segs[0] = { true, 5u };
    p.segCount = 1u;
    p.segSamplesTotal = ioQcomDw7800MsToSamples(5u);
    p.maxTotalSamples = 120u; /* cap at 15 ms (3 repeats) */
    p.repeat = true;
    p.active = true;
    uint8_t repBuf[200];
    uint32_t repGot = ioQcomDw7800PatternFill(&p, repBuf, sizeof(repBuf), &safety);
    assert(repGot == 120u && !p.active && safety == true);

    /* 6. All-zero repeat segments must terminate cleanly without infinite loop */
    ioQcomDw7800PatternReset(&p);
    p.segs[0] = { true, 0u };
    p.segCount = 1u;
    p.segSamplesTotal = 0u;
    p.repeat = true;
    p.active = true;
    assert(ioQcomDw7800PatternFill(&p, chunk, sizeof(chunk), &safety) == 0u);
    assert(!p.active);

    /* 7. 48 kHz S16LE -> 8 kHz S8 6:1 boxcar decimation & saturation */
    int16_t pcm[18] = {
        32767, 32767, 32767, 32767, 32767, 32767,
        -32768, -32768, -32768, -32768, -32768, -32768,
        16384, 16384, 16384, 16384, 16384, 16384
    };
    uint8_t dec[4] = { 0, 0, 0, 0 };
    uint32_t d = ioQcomDw7800Decimate48kTo8k(pcm, 18u, dec, 4u);
    assert(d == 3u);
    assert((int8_t)dec[0] == 127);
    assert((int8_t)dec[1] == -127); /* clamped from -128 to -127 */
    assert((int8_t)dec[2] == 64);
    assert(ioQcomDw7800Decimate48kTo8k(pcm, 5u, dec, 4u) == 0u);
    assert(ioQcomDw7800Decimate48kTo8k(pcm, 18u, dec, 2u) == 2u);

    printf("V1_HAPTICS_PASS\n");
    return 0;
}
'''

MUTATIONS = [
    ("M1_amp_uncapped", "if (requested > kDw7800MaxAmplitude) return (uint8_t)kDw7800MaxAmplitude;", "if (requested > 255u) return 255u;"),
    ("M2_ms_to_samples_scale", "return clamped * (kDw7800SampleRateHz / 1000u);", "return clamped * 4u;"),
    ("M3_pulse_active_flag", "p->active = (p->segSamplesTotal > 0u);", "p->active = false;"),
    ("M4_synth_period_mod", "int32_t raw = (int32_t)kDw7800Sine53[sampleIdx % kDw7800SinePeriod];", "int32_t raw = (int32_t)kDw7800Sine53[0];"),
    ("M5_synth_amp_scale", "int32_t scaled = (raw * (int32_t)amplitude) / (int32_t)kDw7800MaxAmplitude;", "int32_t scaled = raw;"),
    ("M6_synth_attack_skip", "if (sampleIdx < ramp) {", "if (sampleIdx < 0u) {"),
    ("M7_synth_release_skip", "else if (sampleIdx + ramp >= segTotal) {", "else if (sampleIdx > segTotal) {"),
    ("M8_pattern_safety_cap_skip", "if (p->totalSamplesDone >= p->maxTotalSamples) {", "if (false && p->totalSamplesDone >= p->maxTotalSamples) {"),
    ("M9_pattern_pause_nonzero", "int8_t s = p->segs[p->curSeg].active", "int8_t s = true"),
    ("M10_pattern_repeat_broken", "if (p->repeat) {\n\t\t\t\t\tp->curSeg = 0u;", "if (false && p->repeat) {\n\t\t\t\t\tp->curSeg = 0u;"),
    ("M11_decimate_ratio_wrong", "uint32_t outFrames = frames48k / 6u;", "uint32_t outFrames = frames48k / 4u;"),
    ("M12_decimate_neg_clamp", "if (s8 < -(int32_t)kDw7800MaxAmplitude) s8 = -(int32_t)kDw7800MaxAmplitude;", "if (s8 < -128) s8 = -128;"),
]


def compile_and_run(codec_text: str, tmpdir: pathlib.Path, tag: str) -> subprocess.CompletedProcess:
    (tmpdir / "IOQcomDW7800Codec.h").write_text(codec_text, encoding="utf-8")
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


def check_v1_invariants() -> None:
    dw_cpp = DW_CPP.read_text(encoding="utf-8")
    assert "IOSleep(" not in dw_cpp, "V1 IOQcomDW7800 must not call IOSleep()"
    assert "delay(" not in dw_cpp, "V1 IOQcomDW7800 must not call delay()"
    for tok in (
        "class SweetVibratorService",
        'setName("vibrator")',
        '"hertz_millisecs"',
        "class AppleSPUHapticsAudioDriver",
        '"Button Haptics Asset Interface"',
        "sweet_haptics_pulse",
        "ioQcomDw7800ClampLdoLevel",
        "stopVibration(true)",
        "detachChildServices()",
    ):
        assert tok in dw_cpp, f"IOQcomDW7800.cpp missing {tok}"


def main() -> int:
    check_v1_invariants()
    orig = CODEC_H.read_text(encoding="utf-8")
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        res = compile_and_run(orig, tmp, "clean")
        if res.returncode != 0 or "V1_HAPTICS_PASS" not in res.stdout:
            sys.stderr.write(f"Clean test failed:\n{res.stdout}\n{res.stderr}\n")
            return 1

        killed = 0
        for name, old, new in MUTATIONS:
            assert old in orig, f"Mutation target missing for {name}: {old}"
            mres = compile_and_run(orig.replace(old, new, 1), tmp, name)
            if mres.returncode == 0:
                sys.stderr.write(f"SURVIVED mutation {name}!\n")
                return 1
            killed += 1

    print(f"[PASS] V1 DW7800 waveform/pattern/decimation ASan+UBSan + static invariants + {killed}/{len(MUTATIONS)} mutations killed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
