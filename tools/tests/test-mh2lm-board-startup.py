#!/usr/bin/env python3
"""Check actual board fan-out and source ownership at an extracted XNU tree.

Usage: test-mh2lm-board-startup.py EXTRACTED_XNU_DIRECTORY
Runs the real board entry with failing/disabled child adapters. Source checks
also enforce the phase and remove leaf-to-parent/leaf-to-sibling startup edges.
Not a replacement for native linking or phone startup/IRQ regression.
"""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)
r = Path(sys.argv[1]).resolve()
board = (r/'iokit/Kernel/arm/SweetBoard.cpp').read_text()
bsd = (r/'bsd/kern/bsd_init.c').read_text()
ufs = (r/'bsd/dev/sweet_ufs.c').read_text()
keys = (r/'iokit/Kernel/arm/SweetPmicKeys.cpp').read_text()
mux = (r/'iokit/Kernel/arm/SweetSpmiInterruptMux.cpp').read_text()
files_arm64 = (r/'iokit/conf/files.arm64').read_text()
assert bsd.count('sweet_board_init();') == 1
assert bsd.index('bsd_autoconf();') < bsd.index('inittodr(0);') < bsd.index('sweet_board_init();') < bsd.index('/* Mount the root file system. */')
assert 'iokit/Kernel/arm/SweetBoard.cpp' in files_arm64
for name in ['sweet_keys_init', 'sweet_touch_init', 'sweet_usb_probe',
             'sweet_sample_start', 'sweet_display_probe_init', 'sweet_gpu_init',
             'sweet_spmi_mux_start', 'sweet_adc5_init', 'sweet_board_init']:
    assert name not in ufs, 'UFS owns unrelated startup: ' + name
assert 'sweet_log_start();' in ufs
assert ufs.index('su.ready = true;') < ufs.index('sweet_log_start();')
assert 'sweet_spmi_mux_start' not in keys
registry_clients = (r/'iokit/Kernel/arm/SweetSpmiMuxClient.cpp').exists()
if registry_clients:
    client = (r/'iokit/Kernel/arm/SweetSpmiMuxClient.cpp').read_text()
    key_service = (r/'iokit/Kernel/arm/SweetPmicKeys.cpp').read_text()
    assert 'sweet_spmi_mux_start' not in keys
    assert 'SweetSpmiMuxClient::withOwner' in key_service
    assert 'mux->attachConsumer(owner, group, events' in client
    assert 'mux->detachConsumer(owner, group, this)' in client
else:
    assert 'sweet_spmi_mux_attach(SWEET_MUX_KEYS' in keys
    assert 'sweet_spmi_mux_detach(SWEET_MUX_KEYS' in keys
assert 'sweet_keys_' not in mux
assert 'keyConsumer' not in mux
if 'class SweetSpmiInterruptMux : public IOService' in mux or registry_clients:
    config = (r/'iokit/KernelConfigTables.cpp').read_text()
    for cls, compat in [
        ('IOQcomPDC', 'qcom,sm8150-pdc'),
        ('IOQcomSMMU', 'qcom,sm8150-apps-smmu'),
        ('IOQcomQupClock', 'qcom,sm8150-qup2-clock'),
        ('IOQcomGPIDMA', 'qcom,sm8150-gpi-dma2'),
        ('SweetSpmiInterruptMux', 'qcom,sm8150-spmi-mux'),
        ('SweetPmicAdc5', 'qcom,pm8150b-adc5'),
        ('SweetPmicKeys', 'qcom,pm8150-keys'),
    ]:
        assert f"'IOClass'         = {cls};" in config, f'missing IOClass {cls}'
        assert f"'{compat}'" in config, f'missing IONameMatch {compat}'
    for legacy_nub in ['IOQcomPDCDevice', 'IOQcomSMMUDevice', 'IOQcomQupClockDevice',
                       'IOQcomGPIDMADevice', 'SweetSpmiMuxDevice', 'SweetPmicAdc5Device',
                       'SweetPmicKeysDevice']:
        assert legacy_nub not in config, f'stale synthetic nub in KernelConfigTables: {legacy_nub}'
    for legacy_call in ['startPlatform(', 'startGadgetPlatform(', 'sweetPlatformProbeRun',
                        'verifyS3S4', 'verifyG2', 'verifyC803b', 'probeClocked']:
        assert legacy_call not in board, f'stale board call: {legacy_call}'
    assert not (r/'iokit/Kernel/arm/SweetPlatformProbe.cpp').exists()
    assert 'IOInterruptEventSource::interruptEventSource(this,' in mux
    assert 'static MuxBinding bindings' not in mux
    assert 'ml_io_map_unmappable(physical, size, VM_WIMG_IO)' in mux
    assert 'ml_io_map(' not in mux
body = re.sub(r'^#include .*$', '', board, flags=re.M)
prelude = r'''
#include <cassert>
#include <vector>
#include <cstring>
#include <cstdio>
#define ARM64_BOARD_CONFIG_SWEET 1
#define ARM64_BOARD_CONFIG_MH2LM 1
#define SWEET_LOG_INFO(...) ((void)0)
#define SWEET_LOG_DEBUG(...) ((void)0)
#define SWEET_LOG_ERROR(...) (++errorLogs)
static bool gicPresent = true;
static bool logLevel3 = false;
static unsigned errorLogs = 0;
static bool sweet_log_level_enabled(unsigned lvl) { return lvl == 3u && logLevel3; }
static std::vector<int> calls;
struct GenericInterruptController {
    static GenericInterruptController *controller() {
        static GenericInterruptController g;
        return gicPresent ? &g : nullptr;
    }
    void logEnabledSPIs(const char *) { calls.push_back(2); }
};
extern "C" {
void sweet_sample_start() { calls.push_back(1); }
}
'''
checks = r'''
int main(int argc, char **argv) {
    if (argc > 1) {
        if (!std::strcmp(argv[1], "no-gic")) gicPresent = false;
        if (!std::strcmp(argv[1], "debug3")) logLevel3 = true;
    }
    sweet_board_init();
    std::vector<int> expected = (gicPresent && logLevel3)
        ? std::vector<int>{1, 2}
        : std::vector<int>{1};
    assert(calls == expected);
    assert(errorLogs == (gicPresent ? 0u : 1u));
    sweet_board_init(); // root mount retries must not duplicate startup
    assert(calls.size() == expected.size());
    std::printf("PASS: board startup %s; ADT-native controllers, one-shot\n", argc > 1 ? argv[1] : "normal");
}
'''
with tempfile.TemporaryDirectory(prefix='mh2lm-board-start-') as d:
    src=Path(d)/'board.cpp'
    binary=Path(d)/'board-test'
    src.write_text(prelude+body+checks)
    subprocess.run([os.environ.get('CXX','c++'), '-std=c++17', '-O1', '-g',
                    '-fsanitize=address,undefined', str(src), '-o', str(binary)], check=True)
    for scenario in ['normal', 'no-gic', 'debug3']:
        subprocess.run([str(binary),scenario],
                       env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'), check=True)
print('PASS: BSD phase, ADT-native controller matching, UFS storage-only startup, key consumer ownership')
