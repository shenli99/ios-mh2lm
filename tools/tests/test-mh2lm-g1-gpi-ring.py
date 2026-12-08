#!/usr/bin/env python3
"""G1 host test: IOQcomGpiRing GSI/GPI DMA TRE/EV ring engine and channel FSM
(DMA Buffer/Immediate/I2C Config0/I2C Go bit-exact encoding, wrap-around, full-ring
atomic refusal, corrupted RP rejection, ERE decoding + STALE scrub, FSM transitions,
6/6 mutations killed).

Usage: test-mh2lm-g1-gpi-ring.py EXTRACTED_XNU
"""
from pathlib import Path
import os, re, subprocess, sys, tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

root = Path(sys.argv[1]).resolve()
ring_h = (root / 'iokit/Kernel/arm/IOQcomGpiRing.h').read_text()
ring_cpp = (root / 'iokit/Kernel/arm/IOQcomGpiRing.cpp').read_text()
files_arm64 = (root / 'iokit/conf/files.arm64').read_text()

assert 'iokit/Kernel/arm/IOQcomGpiRing.cpp' in files_arm64
for banned in ('volatile uint32_t *', 'ml_io_map'):
    assert banned not in ring_cpp, f'G1 must stay pure software; found {banned!r}'

def strip_includes(txt):
    return re.sub(r'^#include .*$', '', txt, flags=re.M)

def run_test(tu_cpp, label, expect_pass=True):
    prelude = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#define ARM64_BOARD_CONFIG_MH2LM 1
using IOReturn = int;
static constexpr int kIOReturnSuccess=0, kIOReturnNotReady=1, kIOReturnNotPermitted=2,
    kIOReturnIOError=3, kIOReturnBadArgument=4, kIOReturnNoMemory=5, kIOReturnBusy=6,
    kIOReturnNotFound=7, kIOReturnUnsupported=8, kIOReturnNoResources=9;
'''
    harness = r'''
int main() {
    /* T1: Bit-exact vendor msm_gpi.h TRE encoders */
    IOQcomGpiTre tre{};
    IOQcomGpiTreFlags fCfg{false, false, false, false, true};
    IOQcomGpiI2cConfig0 cfg{0x3, 0x1e, 0x0a, 0x10, 0x0, 0x0, 0, 1};
    assert(ioQcomGpiEncodeI2cConfig0(cfg, fCfg, &tre) == kIOReturnSuccess);
    assert(tre.dword[0] == ((0x3u << 24) | (0x1eu << 16) | (0x0au << 8) | 0x10u));
    assert(tre.dword[2] == 1u);
    assert(tre.dword[3] == ((0x2u << 20) | (0x2u << 16) | 1u));

    IOQcomGpiTreFlags fGo{true, false, true, false, true};
    IOQcomGpiI2cGo go{0x04, 0x20, kIOQcomGpiI2cOpWriteThenRead, 32};
    assert(ioQcomGpiEncodeI2cGo(go, fGo, &tre) == kIOReturnSuccess);
    assert(tre.dword[0] == ((0x04u << 24) | (0x20u << 8) | 3u));
    assert(tre.dword[2] == 32u);
    assert(tre.dword[3] == ((0x2u << 20) | (1u << 11) | (1u << 9) | 1u));

    IOQcomGpiTreFlags fDma{false, false, true, false, false};
    assert(ioQcomGpiEncodeDmaBuffer(0x0000000100104000ULL, 64, fDma, &tre) == kIOReturnSuccess);
    assert(tre.dword[0] == 0x00104000u && tre.dword[1] == 0x1u && tre.dword[2] == 64u);
    assert(tre.dword[3] == ((0x1u << 20) | (1u << 9)));
    assert(ioQcomGpiEncodeDmaBuffer(0x100000ULL, 0, fDma, &tre) == kIOReturnBadArgument);
    assert(ioQcomGpiEncodeDmaBuffer(0x100000ULL, 0x1000000u, fDma, &tre) == kIOReturnBadArgument);

    const uint8_t cmd[2] = { 0x02, 0x00 }; /* TCM IDENTIFY */
    assert(ioQcomGpiEncodeDmaImmediate(cmd, 2, fDma, &tre) == kIOReturnSuccess);
    assert(tre.dword[0] == 0x00000002u && tre.dword[1] == 0u && tre.dword[2] == 2u);
    assert(tre.dword[3] == ((0x1u << 20) | (0x1u << 16) | (1u << 9)));
    assert(ioQcomGpiEncodeDmaImmediate(cmd, 9, fDma, &tre) == kIOReturnBadArgument);

    /* T2: TRE ring alignment, full sentinel, atomic batch, wrap-around, RP validation */
    IOQcomGpiTre backing[8];
    IOQcomGpiTreRing ring;
    /* Unaligned base (8 * 16 = 128 B alignment required) & non-pow2 rejected */
    assert(ring.init(backing, 0x100010ULL, 8) == kIOReturnBadArgument);
    assert(ring.init(backing, 0x100000ULL, 6) == kIOReturnBadArgument);
    assert(ring.init(backing, 0x100000ULL, 8) == kIOReturnSuccess);
    assert(ring.usableCapacity() == 7u && ring.freeSlots() == 7u);

    IOQcomGpiTre batch3[3] = { tre, tre, tre };
    uint64_t newWp = 0;
    assert(ring.enqueueBatch(batch3, 3, &newWp) == kIOReturnSuccess);
    assert(newWp == 0x100030ULL && ring.usedSlots() == 3u && ring.freeSlots() == 4u);
    assert(ring.enqueueBatch(batch3, 3, &newWp) == kIOReturnSuccess);
    assert(ring.usedSlots() == 6u && ring.freeSlots() == 1u);

    /* Atomic full-ring refusal: batch of 3 must fail without modifying WP */
    assert(ring.enqueueBatch(batch3, 3, &newWp) == kIOReturnNoResources);
    assert(ring.usedSlots() == 6u && ring.wpIova() == 0x100060ULL);

    /* Corrupted / out-of-window RP advance rejected */
    uint32_t done = 0;
    assert(ring.advanceReadPointer(0x100070ULL, &done) == kIOReturnIOError); /* past WP */
    assert(ring.advanceReadPointer(0x100004ULL, &done) == kIOReturnIOError); /* unaligned */
    assert(ring.advanceReadPointer(0x200000ULL, &done) == kIOReturnIOError); /* out of ring */

    /* Complete 5 entries and wrap WP around 0 */
    assert(ring.advanceReadPointer(0x100050ULL, &done) == kIOReturnSuccess && done == 5u);
    assert(ring.usedSlots() == 1u && ring.freeSlots() == 6u);
    assert(ring.enqueueBatch(batch3, 3, &newWp) == kIOReturnSuccess);
    assert(newWp == 0x100010ULL && ring.usedSlots() == 4u); /* wrapped 6->7->0->1 */
    assert(ring.advanceReadPointer(0x100010ULL, &done) == kIOReturnSuccess && done == 4u);
    assert(ring.usedSlots() == 0u);

    /* T3: Event ring decode + STALE scrub + doorbell IOVA wrap */
    IOQcomGpiTre evBuf[8];
    IOQcomGpiEventRing evRing;
    assert(evRing.init(evBuf, 0x101000ULL, 8) == kIOReturnSuccess);
    assert(evRing.doorbellIova() == 0x101070ULL);

    /* Seed 2 events: XFER_COMPLETE (0x22) and QUP_NOTIF (0x31) */
    evBuf[0].dword[0] = 0x00100020u;
    evBuf[0].dword[1] = 0x0u;
    evBuf[0].dword[2] = (0x01u << 24) | 64u;
    evBuf[0].dword[3] = (0x01u << 24) | ((uint32_t)kIOQcomGpiEvXferComplete << 16) | 0x0000u;

    evBuf[1].dword[0] = 0x00000042u;
    evBuf[1].dword[1] = 0x00001234u;
    evBuf[1].dword[2] = 0x00000020u;
    evBuf[1].dword[3] = (0x00u << 24) | ((uint32_t)kIOQcomGpiEvQupNotif << 16);

    IOQcomGpiDecodedEvent decoded[4];
    uint32_t cnt = 0;
    assert(evRing.consumeUntil(0x101020ULL, decoded, 4, &cnt) == kIOReturnSuccess && cnt == 2u);
    assert(decoded[0].type == kIOQcomGpiEvXferComplete && decoded[0].trePtr == 0x100020ULL && decoded[0].length == 64u);
    assert(decoded[1].type == kIOQcomGpiEvQupNotif && decoded[1].qupStatus == 0x42u && decoded[1].length == 32u);
    /* Consumed slots must be scrubbed to STALE (0xff) */
    assert(((evBuf[0].dword[3] >> 16) & 0xffu) == kIOQcomGpiEvStale);
    assert(evRing.doorbellIova() == 0x101010ULL);

    /* T4: Channel FSM transitions and error recovery */
    IOQcomGpiChannelFsm fsm;
    assert(fsm.state() == kIOQcomGpiChNotAllocated && !fsm.canSubmit());
    assert(fsm.applyCommand(kIOQcomGpiCmdStart) == kIOReturnNotPermitted);
    assert(fsm.applyCommand(kIOQcomGpiCmdAllocate) == kIOReturnSuccess && fsm.state() == kIOQcomGpiChAllocated);
    assert(fsm.applyCommand(kIOQcomGpiCmdAllocate) == kIOReturnNotPermitted);
    assert(fsm.applyCommand(kIOQcomGpiCmdStart) == kIOReturnSuccess && fsm.canSubmit());
    assert(fsm.applyCommand(kIOQcomGpiCmdDealloc) == kIOReturnNotPermitted);
    assert(fsm.applyCommand(kIOQcomGpiCmdStop) == kIOReturnSuccess && fsm.state() == kIOQcomGpiChStopInProc);
    assert(!fsm.canSubmit());
    assert(fsm.completeStop() == kIOReturnSuccess && fsm.state() == kIOQcomGpiChStopped);
    assert(fsm.applyCommand(kIOQcomGpiCmdStart) == kIOReturnSuccess && fsm.canSubmit());
    fsm.onHardwareError();
    assert(fsm.state() == kIOQcomGpiChError && !fsm.canSubmit() && fsm.errorCount() == 1u);
    assert(fsm.applyCommand(kIOQcomGpiCmdStart) == kIOReturnNotPermitted);
    assert(fsm.applyCommand(kIOQcomGpiCmdReset) == kIOReturnSuccess && fsm.state() == kIOQcomGpiChAllocated);
    assert(fsm.applyCommand(kIOQcomGpiCmdDealloc) == kIOReturnSuccess && fsm.state() == kIOQcomGpiChNotAllocated);

    std::printf("PASS: G1 IOQcomGpiRing (%s)\n", "''' + label + r'''");
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix='mh2lm-g1-ring-') as d:
        src = Path(d) / 'test.cpp'
        binp = Path(d) / 'test'
        src.write_text(prelude + strip_includes(ring_h) + '\n' + strip_includes(tu_cpp) + '\n' + harness)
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

run_test(ring_cpp, 'baseline-T1-T4', expect_pass=True)

mutations = [
    ('M1_drop_alignment_check',
     'if ((baseIova & (ringBytes - 1ULL)) != 0ULL) {\n\t\treturn kIOReturnBadArgument;\n\t}',
     '(void)ringBytes;'),
    ('M2_drop_full_sentinel',
     'return (fCapacity - 1u) - usedSlots();',
     'return fCapacity - usedSlots();'),
    ('M3_skip_rp_bounds',
     'if (advance > inFlight) {\n\t\treturn kIOReturnIOError;\n\t}',
     '(void)inFlight;'),
    ('M4_skip_stale_scrub',
     'fStorage[fRp].dword[3] = ((uint32_t)kIOQcomGpiEvStale << 16);',
     ';'),
    ('M5_allow_start_unallocated',
     'if (fState != kIOQcomGpiChAllocated && fState != kIOQcomGpiChStopped)',
     'if (false)'),
    ('M6_wrong_i2c_go_type',
     'out->dword[3] = encodeDword3(kIOQcomGpiTreI2cGo, flags);',
     'out->dword[3] = encodeDword3(kIOQcomGpiTreI2cConfig0, flags);'),
]
for mname, old, new in mutations:
    assert old in ring_cpp, f'missing anchor for {mname}'
    run_test(ring_cpp.replace(old, new, 1), mname, expect_pass=False)

print('ALL G1 IOQcomGpiRing tests + 6/6 mutations PASSED')
