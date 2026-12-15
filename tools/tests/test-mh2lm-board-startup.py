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
board = (r/'bsd/dev/sweet_board.c').read_text()
bsd = (r/'bsd/kern/bsd_init.c').read_text()
ufs = (r/'bsd/dev/sweet_ufs.c').read_text()
keys = (r/'bsd/dev/sweet_keys.c').read_text()
mux = (r/'iokit/Kernel/arm/SweetSpmiInterruptMux.cpp').read_text()
files = (r/'bsd/conf/files').read_text()
assert bsd.count('sweet_board_init();') == 1
assert bsd.index('bsd_autoconf();') < bsd.index('inittodr(0);') < bsd.index('sweet_board_init();') < bsd.index('/* Mount the root file system. */')
assert 'bsd/dev/sweet_board.c' in files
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
    assert 'sweet_spmi_mux' not in keys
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
    assert "'IOProviderClass' = SweetSpmiMuxDevice;" in config
    assert "'IOClass'         = SweetSpmiInterruptMux;" in config
    assert 'nub->attach(platform)' in mux
    assert 'nub->registerService(kIOServiceSynchronous)' in mux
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
#define SWEET_LOG_ERROR(...) ((void)0)
#define SWEET_LOG_LVL_DEBUG 4
static bool sweet_log_level_enabled(int) { return false; }
static std::vector<int> calls;
static bool pdcFail, smmuFail, qupClkFail, gpiDmaFail, muxFail, keysDisabled, keyFail, adcFail;
/* GIC controller entry points the board calls before the children. */
int gic_install() { return 0; }
void gic_log_enabled(const char *) {}
int sweet_pdc_start() { calls.push_back(0); return pdcFail ? -1 : 0; }
int sweet_smmu_start() { calls.push_back(9); return smmuFail ? -1 : 0; }
int sweet_smmu_verify_s3_s4() { calls.push_back(12); return smmuFail ? -1 : 0; }
int sweet_qup2_clock_start() { calls.push_back(10); return qupClkFail ? -1 : 0; }
int sweet_qup2_probe_clocked() { calls.push_back(11); return qupClkFail ? -1 : 0; }
int sweet_gpi_dma_start() { calls.push_back(13); return gpiDmaFail ? -1 : 0; }
int sweet_gpi_verify_g2() { calls.push_back(14); return gpiDmaFail ? -1 : 0; }
int sweet_spmi_mux_start() { calls.push_back(1); return muxFail ? -1 : 0; }
int sweet_adc5_init() { calls.push_back(7); return adcFail ? -1 : 0; }
void sweet_keys_init() {
    calls.push_back(2);
    if (keysDisabled || keyFail) return;
}
void sweet_touch_init() { calls.push_back(3); }
void sweet_usb_probe() { calls.push_back(4); }
void sweet_sample_start() { calls.push_back(5); }
void sweet_display_probe_init() { calls.push_back(6); }
void sweet_platform_probe_run() { calls.push_back(8); }
int sweet_rsc_verify_c8_03b() { calls.push_back(15); return 0; }
'''
checks = r'''
int main(int argc, char **argv) {
    if (argc>1) {
        pdcFail=!std::strcmp(argv[1],"pdc-fail");
        smmuFail=!std::strcmp(argv[1],"smmu-fail");
        qupClkFail=!std::strcmp(argv[1],"qupclk-fail");
        gpiDmaFail=!std::strcmp(argv[1],"gpidma-fail");
        muxFail=!std::strcmp(argv[1],"mux-fail");
        adcFail=!std::strcmp(argv[1],"adc-fail");
        keysDisabled=!std::strcmp(argv[1],"keys-disabled");
        keyFail=!std::strcmp(argv[1],"keys-fail");
    }
    sweet_board_init();
    std::vector<int> expected = smmuFail
        ? std::vector<int>{0,9,10,13,1,7,2,3,4,5,6,8,15,11,12}
        : std::vector<int>{0,9,10,13,1,7,2,3,4,5,6,8,15,11,12,14};
    assert(calls == expected);
    sweet_board_init(); // root mount retries must not duplicate drivers
    assert(calls.size() == expected.size());
    std::printf("PASS: board startup %s; independent fan-out, one-shot\n",argc>1?argv[1]:"normal");
}
'''
with tempfile.TemporaryDirectory(prefix='mh2lm-board-start-') as d:
    src=Path(d)/'board.cpp'
    binary=Path(d)/'board-test'
    src.write_text(prelude+body+checks)
    subprocess.run([os.environ.get('CXX','c++'), '-std=c++17', '-O1', '-g',
                    '-fsanitize=address,undefined', str(src), '-o', str(binary)], check=True)
    for scenario in ['normal','pdc-fail','smmu-fail','qupclk-fail','gpidma-fail','keys-disabled','keys-fail','mux-fail','adc-fail']:
        subprocess.run([str(binary),scenario],
                       env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'), check=True)
print('PASS: BSD phase, UFS storage-only startup, key consumer ownership')
