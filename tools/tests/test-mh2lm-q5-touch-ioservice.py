#!/usr/bin/env python3
"""Q5 host test: ADT-driven standard Touch IOService stack (zero raw MMIO).

Verifies:
  1) Static architectural invariants on SweetSynapticsTCM.{h,cpp}:
     - 0 ml_io_map / ml_io_map_unmappable
     - 0 raw TLMM (0x03000000, ts_tiles) or raw GICD (0x17a00000, ts_gicd)
     - 0 bit-bang code (bb_*)
     - 0 hardcoded board GPIO numbers or I2C slave address
     - Registered in iokit/conf/files.arm64 & iokit/KernelConfigTables.cpp
     - Legacy C worker (sweet_touch_tcm.c) stands down via sweet_synaptics_tcm_is_active()
  2) 3-layer ADT derivation (--qupv3-2):
     /arm-io/qupv3-2 -> se17-i2c -> synaptics-tcm (while ADT_DISPCC stays unchanged)
  3) Full ASan/UBSan/LSan tests compiling REAL:
     IOQcomIommuDomain.cpp + IOQcomGpiRing.cpp + IOQcomGPIDMA.cpp +
     IOQcomQUPv3.cpp + IOQcomGeniI2C.cpp + SweetSynapticsTCM.cpp:
     - T1: 3-layer ADT matching, 0 writes at start(), custom ADT addr/GPIOs,
           gIOPowerPlane (accepts ON, refuses OFF)
     - T2: Pure-AGPIO PEP D0 power-on, 400 kHz GPI DMA tcmStart(), pure-AGPIO
           IRQ arm + live multi-touch HID decoding + late-ATTN (isInterruptPending)
     - T3: 2x full L2-1 deep sleep (0x06/0x2c/0x2d) + Q4G4 bus park/unpark
     - T4: Fail-closed unpark failure on resume (SWEET_TOUCH_FAILED, IRQ masked)
     - T5: Boot-arg opt-out (sweettouchlegacy=1, sweettouch=0)
     - T6: Clean teardown, zero AGPIO/bus/memory leaks, console rows <= 254 B
  4) 6/6 targeted mutations killed.

Usage: test-mh2lm-q5-touch-ioservice.py EXTRACTED_XNU
"""
from pathlib import Path
import ast
import importlib.util
import re
import struct
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

root = Path(sys.argv[1]).resolve()
repo_root = Path(__file__).resolve().parents[2]
arm_dir = root / 'iokit/Kernel/arm'

# ---- 1) Static architectural invariants ----
tcm_h = (arm_dir / 'SweetSynapticsTCM.h').read_text()
tcm_cpp = (arm_dir / 'SweetSynapticsTCM.cpp').read_text()
for label, text in (('SweetSynapticsTCM.h', tcm_h), ('SweetSynapticsTCM.cpp', tcm_cpp)):
    for forbidden in (
        'ml_io_map', '0x03000000', '0x17a00000', 'ts_tiles', 'ts_gicd',
        'SWEET_DEV_TOUCH_NORTH_PA', 'bb_start', 'bb_stop', 'bb_level', 'bb_recover',
        'TS_PIN_', 'TS_ADDR',
    ):
        assert forbidden not in text, f'forbidden token {forbidden!r} found in {label}'
    for pin_lit in ('54u', '59u', '152u', '122u', '55u', '56u'):
        assert not re.search(rf'\b{pin_lit}\b', text), f'hardcoded pin literal {pin_lit} in {label}'

files_arm64 = (root / 'iokit/conf/files.arm64').read_text()
assert 'iokit/Kernel/arm/SweetSynapticsTCM.cpp' in files_arm64
kcfg = (root / 'iokit/KernelConfigTables.cpp').read_text()
for marker in (
    "'IOClass'         = SweetSynapticsTCM;",
    "'IOProviderClass' = IOQcomGeniI2CDevice;",
    "'IONameMatch'     = 'syna,tcm-i2c';",
):
    assert marker in kcfg, f'missing {marker} in KernelConfigTables.cpp'

legacy_c = (root / 'bsd/dev/sweet_touch_tcm.c').read_text()
assert 'sweet_synaptics_tcm_is_active()' in legacy_c
assert 'PE_parse_boot_argn("sweettouchlegacy"' in legacy_c
assert 'native SweetSynapticsTCM pending; sweettouchlegacy=0' in legacy_c
print('PASS: Q5 static architectural invariants (zero raw MMIO / zero hardcoded pins / legacy opt-in guard)')

# ---- 2) 3-layer ADT derivation verification ----
sys.path.insert(0, str(repo_root / 'tools'))
import adt  # type: ignore

spec = importlib.util.spec_from_file_location('mk_adt', repo_root / 'tools/mk-mh2lm-mdss-adt.py')
mk_adt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk_adt)

r = adt.Node()
r.props = [('name', 0, b'device-tree\0'), ('compatible', 0, b'lge,mh2lm\0')]
arm = adt.Node()
arm.props = [('name', 0, b'arm-io\0'), ('ranges', 0, struct.pack('<QQQ', 0, 0x01000000, 0xff000000))]
gic = adt.Node()
gic.props = [('name', 0, b'gic\0'), ('compatible', 0, b'arm,gic-v3\0'),
             ('AAPL,phandle', 0, struct.pack('<I', 1)),
             ('reg', 0, struct.pack('<QQQQ', 0x16a00000, 0x10000, 0x16a60000, 0x100000))]
arm.children.append(gic)
r.children.append(arm)
base_blob = adt.serialize(r)

disp_blob = mk_adt.derive(base_blob, dispcc=True)
disp_root, _ = adt.parse(disp_blob)
disp_arm = next(n for n in disp_root.children if n.name == 'arm-io')
assert not any(n.name == 'qupv3-2' for n in disp_arm.children)

qup_blob = mk_adt.derive(base_blob, dispcc=True, qupv3_2=True)
qup_root, qup_end = adt.parse(qup_blob)
assert qup_end == len(qup_blob)
qup_arm = next(n for n in qup_root.children if n.name == 'arm-io')
qup_node = next(n for n in qup_arm.children if n.name == 'qupv3-2')
se17_node = next(n for n in qup_node.children if n.name == 'se17-i2c')
se17_props = {k: v for k, _, v in se17_node.props}
assert struct.unpack('<I', se17_props['#address-cells'])[0] == 1
assert struct.unpack('<I', se17_props['#size-cells'])[0] == 0
tcm_node = next(n for n in se17_node.children if n.name == 'synaptics-tcm')
tprops = {k: v for k, _, v in tcm_node.props}
assert tprops['compatible'] == b'syna,tcm-i2c\0'
assert struct.unpack('<I', tprops['reg'])[0] == 0x20
assert struct.unpack('<I', tprops['reset-gpio'])[0] == 54
assert struct.unpack('<II', tprops['pwr-gpios']) == (59, 152)
assert struct.unpack('<I', tprops['irq-gpio'])[0] == 122
assert struct.unpack('<I', tprops['start-delay-s'])[0] == 0
assert struct.unpack('<I', tprops['max-contacts'])[0] == 10
assert struct.unpack('<I', tprops['sweet,tcm-abi'])[0] == 1
print('PASS: 3-layer ADT (/arm-io/qupv3-2/se17-i2c/synaptics-tcm)')

# ---- 3) Extract base STUBS from test-mh2lm-q2-q3-g3-qup-i2c.py ----
q3_text = Path(__file__).with_name('test-mh2lm-q2-q3-g3-qup-i2c.py').read_text()
q3_tree = ast.parse(q3_text)
STUBS = None
for node in q3_tree.body:
    if isinstance(node, ast.Assign) and len(node.targets) == 1 and isinstance(node.targets[0], ast.Name) and node.targets[0].id == 'STUBS':
        seg = ast.get_source_segment(q3_text, node)
        ns = {'root': root, 'xnu_root': root, 'Path': Path}
        exec(seg, ns)
        STUBS = ns['STUBS']
        break
assert isinstance(STUBS, dict)

STUBS['sys/errno.h'] = '#pragma once\n#include <errno.h>\n'
STUBS['kern/clock.h'] = '#pragma once\n#include <stdint.h>\n#define NSEC_PER_MSEC 1000000ULL\nstatic inline void clock_interval_to_deadline(uint32_t ms, uint64_t u, uint64_t *d) { *d = (uint64_t)ms * u; }\n'
STUBS['kern/sched_prim.h'] = '#pragma once\ntypedef int wait_result_t;\n#define THREAD_UNINT 0\n#define THREAD_AWAKENED 1\n#define THREAD_CONTINUE_NULL nullptr\nextern "C" void thread_wakeup(void *);\nextern "C" void thread_block(void *);\n'
STUBS['kern/thread.h'] = '#pragma once\ntypedef void *thread_t;\ntypedef int kern_return_t;\n#define THREAD_NULL nullptr\n#define KERN_SUCCESS 0\nstatic inline void *current_thread(void) { return nullptr; }\n'
STUBS['mach/mach_time.h'] = '#pragma once\n#include <stdint.h>\nextern uint64_t q5NowNs();\nstatic inline uint64_t mach_absolute_time(void) { return q5NowNs(); }\nstatic inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *n) { *n = t; }\n'
STUBS['pexpert/pexpert.h'] = '#pragma once\n#include <stddef.h>\nextern int q5ParseBootArg(const char *key, void *val, size_t sz);\nstatic inline int PE_parse_boot_argn(const char *k, void *v, size_t n) { return q5ParseBootArg(k, v, n); }\n'
STUBS['pexpert/arm64/sweet_dev.h'] = '#pragma once\n#define SWEET_DEV_FB_W 1080\n#define SWEET_DEV_FB_H 2340\n'
STUBS['IOKit/IOCommandGate.h'] = '#pragma once\nclass IOCommandGate;\n'
STUBS['IOKit/IOWorkLoop.h'] = '#pragma once\nclass IOWorkLoop;\n'
STUBS['IOKit/IOTimerEventSource.h'] = '#pragma once\nclass IOTimerEventSource;\n'
STUBS['IOKit/IOInterruptEventSource.h'] = '#pragma once\nclass IOInterruptEventSource;\nclass IONotifier;\n'

HARNESS = r'''
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#include "IOQcomIommuDomain.h"
#include "IOQcomSMMU.h"
#include "IOQcomQupClock.h"
#include "IOQcomGpiRing.h"
#include "IOQcomGPIDMA.h"
#include "IOQcomQUPv3.h"
#include "IOQcomGeniI2C.h"
#include "TLMMGPIOController.h"
#include "SweetTouchPanel.h"
#include "SweetSynapticsTCM.h"
#include <kern/thread.h>

std::vector<std::string> gLogs;
static uint64_t gFakeNowNs = 1000000000ULL;
static std::map<std::string, uint32_t> gBootArgs;
IOService *IOService::sRootDomain = nullptr;
IOService *IOService::sPlatform = nullptr;
bool IOService::sFailRegisterPowerDriver = false;
const IORegistryPlane *gIOPowerPlane = (const IORegistryPlane *)0x1;
const IORegistryPlane *gIODTPlane    = (const IORegistryPlane *)0x2;

extern "C" int sweet_log_level_enabled(int) { return 1; }
extern "C" void flush_dcache(vm_offset_t, unsigned, int) {}

uint64_t q5NowNs() { return gFakeNowNs; }
int q5ParseBootArg(const char *key, void *val, size_t sz) {
    auto it = gBootArgs.find(key);
    if (it == gBootArgs.end() || !val || sz < sizeof(uint32_t)) return 0;
    uint32_t v = it->second;
    memcpy(val, &v, sizeof(v));
    return 1;
}

extern "C" void thread_wakeup(void *) {}
extern "C" void thread_block(void *) {}
extern "C" kern_return_t thread_terminate(thread_t) { return 0; }
extern "C" void sweet_log_flush_now(void) {}
extern "C" void delay(unsigned) {}

struct HidEvent { int finger; int down; int x; int y; };
static std::vector<HidEvent> gHidEvents;
extern "C" void sweet_hid_touch(int finger, int down, int x, int y) {
    gHidEvents.push_back({ finger, down, x, y });
}

/* Mock SweetTouchPanel static hooks & backend registry */
static const SweetTouchBackendOps *gBoundOps = nullptr;
static void *gBoundCtx = nullptr;
static bool gPanelViaTlmm = true;
static uint32_t gPanelIntrCfg = 0x70u;
static bool gPanelAttnLevel = true; /* active low: true = idle high */
static bool gPanelIntrPending = false;
static uint32_t gPanelIrqPrepares = 0;
static uint32_t gPanelIrqMasks = 0;
static uint32_t gPanelIrqUnmasks = 0;
static uint32_t gPanelIrqAcks = 0;
static uint32_t gPanelCfgInputs = 0;
static uint32_t gPanelRaceFlipAfter = 0;
static uint32_t gPanelIrqChecks = 0;

bool SweetTouchPanel::bindNativeBackend(const SweetTouchBackendOps *ops, void *ctx) {
    if (!ops || !ctx || gBoundOps) return false;
    gBoundOps = ops;
    gBoundCtx = ctx;
    return true;
}
void SweetTouchPanel::unbindNativeBackend(void *ctx) {
    if (gBoundCtx == ctx) { gBoundOps = nullptr; gBoundCtx = nullptr; }
}
bool SweetTouchPanel::panelIrqViaTlmm(void) {
    gPanelIrqChecks++;
    if (gPanelRaceFlipAfter > 0u && gPanelIrqChecks >= gPanelRaceFlipAfter) {
        gPanelViaTlmm = true;
    }
    return gPanelViaTlmm;
}
bool SweetTouchPanel::panelIrqConfigureInput(void) { gPanelCfgInputs++; return gPanelViaTlmm; }
bool SweetTouchPanel::panelIrqPrepare(void) {
    if (!gPanelViaTlmm) return false;
    gPanelIrqPrepares++;
    gPanelIntrCfg = 0x70u;
    gPanelIntrPending = false;
    return true;
}
void SweetTouchPanel::panelIrqMask(void) {
    gPanelIrqMasks++;
    gPanelIntrCfg &= ~1u;
}
void SweetTouchPanel::panelIrqUnmask(void) {
    gPanelIrqUnmasks++;
    gPanelIntrPending = false;
    gPanelIntrCfg |= 1u;
}
void SweetTouchPanel::panelIrqAck(void) {
    gPanelIrqAcks++;
    gPanelIntrPending = false;
}
uint32_t SweetTouchPanel::panelIrqConfiguration(void) { return gPanelViaTlmm ? gPanelIntrCfg : ~0u; }
bool SweetTouchPanel::panelIrqLevel(void) { return gPanelAttnLevel; }
bool SweetTouchPanel::panelIrqStatusPending(void) { return gPanelIntrPending; }

/* ---- Hardware model (QUPv3 + SE17 + GPII + SMMU + TLMM + S3618) ---- */
static const uint64_t kWrapPa  = 0x00cc0000ULL;
static const uint64_t kSePa    = 0x00c80000ULL;

struct SimHw {
    uint32_t clockRef = 0;
    bool failClockAcquire = false;
    uint32_t transientClockNotReady = 0;
    uint32_t seWrites = 0;
    std::map<uint32_t, uint32_t> wrapRegs, seRegs, gpiiRegs;

    bool smmuCbBound = false;
    bool smmuSidGpiBound = false;
    bool smmuSidSeBound = false;
    uint32_t activeSmrs = 0;

    std::map<uint32_t, struct tlmm_pin_config> pinCfg;
    std::map<uint32_t, bool> pinHeld;
    std::vector<std::pair<uint32_t, uint32_t>> gpioEvents;

    uint8_t *evMem = nullptr, *txMem = nullptr, *rxMem = nullptr, *dataMem = nullptr;
    uint32_t chState[2] = { 0, 0 };
    bool chCtxValid[2] = { false, false };
    uint32_t evState = 0;
    uint32_t txHwIdx = 0, rxHwIdx = 0, evHwIdx = 0;
    bool hasPendingRx = false;
    uint64_t pendingRxIova = 0, pendingRxTreIova = 0;
    uint32_t pendingRxLen = 0;

    /* Simulated Synaptics S3618 TouchComm v1 on configurable address */
    uint8_t expectedAddr = 0x20u;
    uint32_t i2cWrongAddrNacks = 0;
    bool deepSleep = false;
    bool touchEnabled = false;
    bool sentReportCfg = false;
    std::vector<uint8_t> cfgStorage;
    std::vector<std::vector<uint8_t>> rxQueue;

    void reset(uint8_t addr) {
        clockRef = 0;
        failClockAcquire = false;
        transientClockNotReady = 0;
        seWrites = 0;
        wrapRegs.clear(); seRegs.clear(); gpiiRegs.clear();
        wrapRegs[kIOQcomQupWrapHwVerOff] = 0x10030000u;
        seRegs[kIOQcomGeniFwRevRoOff] = (kIOQcomGeniProtoI2c << 8) | 0x23u;
        seRegs[kIOQcomGeniIfFifoDisableRoOff] = 1u;
        smmuCbBound = smmuSidGpiBound = smmuSidSeBound = false;
        activeSmrs = 0;
        pinCfg.clear(); pinHeld.clear(); gpioEvents.clear();
        pinCfg[55] = { 0, TLMM_GPIO_PULL_NONE, TLMM_GPIO_DRIVE_2MA, 0, 0, 0, 0, 0 };
        pinCfg[56] = { 0, TLMM_GPIO_PULL_NONE, TLMM_GPIO_DRIVE_2MA, 0, 0, 0, 0, 0 };
        evMem = txMem = rxMem = dataMem = nullptr;
        chState[0] = chState[1] = 0;
        chCtxValid[0] = chCtxValid[1] = false;
        evState = 0;
        txHwIdx = rxHwIdx = evHwIdx = 0;
        hasPendingRx = false;
        pendingRxIova = pendingRxTreIova = 0;
        pendingRxLen = 0;
        expectedAddr = addr;
        i2cWrongAddrNacks = 0;
        deepSleep = false;
        touchEnabled = false;
        sentReportCfg = false;
        cfgStorage.assign(32, 0);
        rxQueue.clear();
        queueIdentify(0x10u);
    }

    void queuePacket(uint8_t code, const std::vector<uint8_t> &payload) {
        uint16_t len = (uint16_t)payload.size();
        rxQueue.push_back({ 0xa5u, code, (uint8_t)(len & 0xffu), (uint8_t)(len >> 8) });
        if (len > 0) {
            std::vector<uint8_t> body;
            body.push_back(0xa5u);
            body.push_back(0x03u);
            body.insert(body.end(), payload.begin(), payload.end());
            for (int i = 0; i < 5; ++i) body.push_back(0x5au);
            rxQueue.push_back(body);
        }
    }

    void queueIdentify(uint8_t code) {
        std::vector<uint8_t> pl(24, 0);
        pl[0] = 1u;
        pl[1] = 1u;
        const char *part = "s3618-14.0.1";
        memcpy(pl.data() + 2, part, strlen(part));
        uint32_t build = 3106505u;
        memcpy(pl.data() + 18, &build, 4);
        uint16_t maxW = 1024u;
        memcpy(pl.data() + 22, &maxW, 2);
        queuePacket(code, pl);
    }

    void queueAppInfo() {
        std::vector<uint8_t> pl(40, 0);
        uint16_t cfgSz = 32u, maxX = 1079u, maxY = 2339u, objs = 10u;
        memcpy(pl.data() + 12, &cfgSz, 2);
        memcpy(pl.data() + 32, &maxX, 2);
        memcpy(pl.data() + 34, &maxY, 2);
        memcpy(pl.data() + 36, &objs, 2);
        queuePacket(0x01u, pl);
    }

    void queueTouchReport(const std::vector<std::tuple<uint8_t, uint8_t, uint16_t, uint16_t>> &objs) {
        std::vector<uint8_t> pl;
        pl.push_back((uint8_t)objs.size());
        for (const auto &o : objs) {
            pl.push_back(std::get<0>(o));
            pl.push_back(std::get<1>(o));
            uint16_t x = std::get<2>(o), y = std::get<3>(o);
            pl.push_back((uint8_t)(x & 0xffu));
            pl.push_back((uint8_t)(x >> 8));
            pl.push_back((uint8_t)(y & 0xffu));
            pl.push_back((uint8_t)(y >> 8));
        }
        queuePacket(0x11u, pl);
    }

    void postEvent(uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
        assert(evMem != nullptr);
        IOQcomGpiTre *ring = (IOQcomGpiTre *)evMem;
        ring[evHwIdx].dword[0] = w0;
        ring[evHwIdx].dword[1] = w1;
        ring[evHwIdx].dword[2] = w2;
        ring[evHwIdx].dword[3] = w3;
        evHwIdx = (evHwIdx + 1u) % kIOQcomGpi2EvRingElems;
        uint64_t rp = kIOQcomGpi2EvRingIova + evHwIdx * kIOQcomGpiElemBytes;
        gpiiRegs[kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt4RpLo] = (uint32_t)rp;
        gpiiRegs[kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt5RpHi] = (uint32_t)(rp >> 32);
        gpiiRegs[kIOQcomGpiOffSrcIeobIrq] |= 1u;
    }

    void handleWrite(const uint8_t *buf, uint32_t len) {
        if (len < 3u) return;
        uint8_t cmd = buf[0];
        if (cmd == 0x02u) queueIdentify(0x01u);
        else if (cmd == 0x20u) queueAppInfo();
        else if (cmd == 0x06u) { touchEnabled = false; queuePacket(0x01u, {}); }
        else if (cmd == 0x26u) { sentReportCfg = true; cfgStorage.assign(buf + 3, buf + len); queuePacket(0x01u, {}); }
        else if (cmd == 0x25u) queuePacket(0x01u, cfgStorage);
        else if (cmd == 0x05u) { touchEnabled = true; queuePacket(0x01u, {}); }
        else if (cmd == 0x2cu) { deepSleep = true; queuePacket(0x01u, {}); }
        else if (cmd == 0x2du) { deepSleep = false; queuePacket(0x01u, {}); }
    }

    void processRxDoorbell(uint32_t wpLo) {
        assert(chState[1] == 2u && chCtxValid[1]);
        uint32_t wpIdx = (wpLo - kIOQcomGpi2RxRingIova) / kIOQcomGpiElemBytes;
        IOQcomGpiTre *rxRing = (IOQcomGpiTre *)rxMem;
        while (rxHwIdx != wpIdx) {
            const IOQcomGpiTre &t = rxRing[rxHwIdx];
            pendingRxIova = ((uint64_t)t.dword[1] << 32) | t.dword[0];
            pendingRxLen  = t.dword[2] & 0xffffffu;
            pendingRxTreIova = kIOQcomGpi2RxRingIova + rxHwIdx * kIOQcomGpiElemBytes;
            hasPendingRx = true;
            rxHwIdx = (rxHwIdx + 1u) % kIOQcomGpi2RxRingElems;
        }
    }

    void processTxDoorbell(uint32_t wpLo) {
        assert(smmuCbBound && smmuSidGpiBound && smmuSidSeBound);
        assert(chState[0] == 2u && chCtxValid[0]);
        assert(pinHeld[55] && pinHeld[56] && pinCfg[55].func == 1u && pinCfg[56].func == 1u);
        uint32_t wpIdx = (wpLo - kIOQcomGpi2TxRingIova) / kIOQcomGpiElemBytes;
        IOQcomGpiTre *txRing = (IOQcomGpiTre *)txMem;

        bool sawGo = false;
        uint8_t op = 0, addr = 0;
        uint32_t goRxLen = 0;
        uint64_t lastTxTreIova = 0;

        while (txHwIdx != wpIdx) {
            const IOQcomGpiTre &t = txRing[txHwIdx];
            lastTxTreIova = kIOQcomGpi2TxRingIova + txHwIdx * kIOQcomGpiElemBytes;
            uint32_t type = (t.dword[3] >> 16) & 0xffu;
            if (type == 0x20u) {
                sawGo = true;
                op = (uint8_t)(t.dword[0] & 0xffu);
                addr = (uint8_t)((t.dword[0] >> 8) & 0xffu);
                goRxLen = t.dword[2] & 0xffffffu;
            } else if (type == 0x10u) {
                assert(sawGo && op == 1u);
                uint32_t len = t.dword[2] & 0xffffffu;
                if (addr != expectedAddr) {
                    i2cWrongAddrNacks++;
                    postEvent(kIOQcomGeniI2cMGP1Nack, 0u, 0u, (0u << 24) | (kIOQcomGpiEvQupNotif << 16));
                    txHwIdx = (txHwIdx + 1u) % kIOQcomGpi2TxRingElems;
                    return;
                }
                handleWrite(dataMem, len);
                postEvent((uint32_t)lastTxTreIova, 0u, (2u << 24) | len,
                    (0u << 24) | (kIOQcomGpiEvXferComplete << 16));
            }
            txHwIdx = (txHwIdx + 1u) % kIOQcomGpi2TxRingElems;
        }

        if (sawGo && op == 2u) {
            assert(hasPendingRx && pendingRxIova == kIOQcomGpi2DataIova && pendingRxLen == goRxLen);
            hasPendingRx = false;
            if (addr != expectedAddr) {
                i2cWrongAddrNacks++;
                postEvent(kIOQcomGeniI2cMGP1Nack, 0u, 0u, (0u << 24) | (kIOQcomGpiEvQupNotif << 16));
                return;
            }
            memset(dataMem, 0, goRxLen);
            if (!rxQueue.empty()) {
                auto pkt = rxQueue.front();
                rxQueue.erase(rxQueue.begin());
                size_t cp = pkt.size() < goRxLen ? pkt.size() : goRxLen;
                memcpy(dataMem, pkt.data(), cp);
            } else {
                dataMem[0] = 0xa5u; dataMem[1] = 0x00u;
            }
            postEvent((uint32_t)pendingRxTreIova, 0u, (2u << 24) | goRxLen,
                (1u << 24) | (kIOQcomGpiEvXferComplete << 16));
            postEvent((uint32_t)lastTxTreIova, 0u, (4u << 24) | 0u,
                (0u << 24) | (kIOQcomGpiEvXferComplete << 16));
        }
    }
};
static SimHw gHw;

/* ---- Fake MMIO router ---- */
static constexpr uintptr_t kFakeWrapBase = 0x90010000ULL;
static constexpr uintptr_t kFakeSeBase   = 0x90020000ULL;
static constexpr uintptr_t kFakeGpiiBase = 0x90030000ULL;

extern "C" uint32_t testMmioRead32(vm_offset_t base, uint32_t off) {
    assert(gHw.clockRef > 0);
    if (base == kFakeWrapBase) return gHw.wrapRegs[off];
    if (base == kFakeSeBase)   return gHw.seRegs[off];
    if (base == kFakeGpiiBase) return gHw.gpiiRegs[off];
    assert(false);
    return 0;
}

extern "C" void testMmioWrite32(vm_offset_t base, uint32_t off, uint32_t val) {
    assert(gHw.clockRef > 0);
    if (base == kFakeSeBase) { gHw.seWrites++; gHw.seRegs[off] = val; return; }
    if (base == kFakeGpiiBase) {
        gHw.gpiiRegs[off] = val;
        if (off == kIOQcomGpiOffEvCmd) {
            uint32_t op = (val >> 24) & 0xffu;
            if (op == kIOQcomGpiHwOpAllocate) gHw.evState = 1u;
            else if (op == kIOQcomGpiHwOpReset) { gHw.evState = 1u; gHw.evHwIdx = 0u; }
            else if (op == kIOQcomGpiHwOpDealloc) gHw.evState = 0u;
            gHw.gpiiRegs[kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt0Cfg] = (gHw.evState << 20);
            gHw.gpiiRegs[kIOQcomGpiOffSrcEvIrq] = 1u;
        } else if (off == kIOQcomGpiOffChCmd) {
            uint32_t op = (val >> 24) & 0xffu;
            uint32_t ch = val & 0xffu;
            assert(ch < 2u);
            if (op == kIOQcomGpiHwOpAllocate) { gHw.chState[ch] = 1u; gHw.chCtxValid[ch] = false; }
            else if (op == kIOQcomGpiHwOpStart) { assert(gHw.chCtxValid[ch]); gHw.chState[ch] = 2u; }
            else if (op == kIOQcomGpiHwOpStop) { gHw.chState[ch] = 3u; }
            else if (op == kIOQcomGpiHwOpReset) {
                gHw.chState[ch] = 1u; gHw.chCtxValid[ch] = false;
                if (ch == 0u) gHw.txHwIdx = 0u; else { gHw.rxHwIdx = 0u; gHw.hasPendingRx = false; }
            } else if (op == kIOQcomGpiHwOpDealloc) { gHw.chState[ch] = 0u; gHw.chCtxValid[ch] = false; }
            uint32_t chOff = kIOQcomGpiOffCh0Cntxt + ch * kIOQcomGpiOffChStride;
            gHw.gpiiRegs[chOff + kIOQcomGpiOffCntxt0Cfg] = (gHw.chState[ch] << 20);
            gHw.gpiiRegs[kIOQcomGpiOffSrcChIrq] |= (1u << ch);
        } else if (off == kIOQcomGpiOffCh0Cntxt + kIOQcomGpiOffChQos) {
            gHw.chCtxValid[0] = true;
        } else if (off == kIOQcomGpiOffCh0Cntxt + kIOQcomGpiOffChStride + kIOQcomGpiOffChQos) {
            gHw.chCtxValid[1] = true;
        } else if (off == kIOQcomGpiOffSrcChIrqClr) {
            gHw.gpiiRegs[kIOQcomGpiOffSrcChIrq] &= ~val;
        } else if (off == kIOQcomGpiOffSrcEvIrqClr) {
            gHw.gpiiRegs[kIOQcomGpiOffSrcEvIrq] &= ~val;
        } else if (off == kIOQcomGpiOffSrcIeobClr) {
            gHw.gpiiRegs[kIOQcomGpiOffSrcIeobIrq] &= ~val;
        } else if (off == kIOQcomGpiOffChDbBase + 8u) {
            gHw.processRxDoorbell(val);
        } else if (off == kIOQcomGpiOffChDbBase + 0u) {
            gHw.processTxDoorbell(val);
        }
        return;
    }
    assert(false);
}

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t pa, vm_size_t, unsigned int) {
    if (pa == kWrapPa) return kFakeWrapBase;
    if (pa == kSePa)   return kFakeSeBase;
    if (pa == kIOQcomGpi2Gpii1Pa) return kFakeGpiiBase;
    return 0;
}
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t) {}

/* ---- Stubs for IOQcomQupClock, IOQcomSMMU, TLMMGPIOController ---- */
OSDefineMetaClassAndStructors(IOQcomQupClock, IOService);
bool IOQcomQupClock::init(OSDictionary *d) { return IOService::init(d); }
bool IOQcomQupClock::start(IOService *p) { return IOService::start(p); }
bool IOQcomQupClock::willTerminate(IOService *p, IOOptionBits o) { return IOService::willTerminate(p, o); }
void IOQcomQupClock::stop(IOService *p) { IOService::stop(p); }
void IOQcomQupClock::free(void) { IOService::free(); }
IOReturn IOQcomQupClock::setPowerState(unsigned long, IOService *) { return kIOPMAckImplied; }
IOReturn IOQcomQupClock::powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
IOReturn IOQcomQupClock::powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
static IOQcomQupClock *gClkCtrl = nullptr;
IOQcomQupClock *IOQcomQupClock::copyController(void) {
    if (!gClkCtrl) gClkCtrl = new IOQcomQupClock();
    gClkCtrl->retain();
    return gClkCtrl;
}
IOQcomQupClock *IOQcomQupClock::waitForController(uint64_t) {
    return copyController();
}
IOReturn IOQcomQupClock::acquireClocks(uint32_t, const char *, IOQcomQup2ClkSnapshot *) {
    if (gHw.transientClockNotReady > 0u) {
        gHw.transientClockNotReady--;
        return kIOReturnNotReady;
    }
    if (gHw.failClockAcquire) return kIOReturnIOError;
    gHw.clockRef++;
    return kIOReturnSuccess;
}
IOReturn IOQcomQupClock::releaseClocks(uint32_t, const char *, IOQcomQup2ClkSnapshot *out) {
    assert(gHw.clockRef > 0);
    gHw.clockRef--;
    if (out) { memset(out, 0, sizeof(*out)); out->vote2 = gHw.clockRef ? 0x16u : 0u; }
    return kIOReturnSuccess;
}

OSDefineMetaClassAndStructors(IOQcomSMMU, IOService);
bool IOQcomSMMU::init(OSDictionary *d) { return IOService::init(d); }
bool IOQcomSMMU::start(IOService *p) { return IOService::start(p); }
bool IOQcomSMMU::willTerminate(IOService *p, IOOptionBits o) { return IOService::willTerminate(p, o); }
void IOQcomSMMU::stop(IOService *p) { IOService::stop(p); }
void IOQcomSMMU::free(void) { IOService::free(); }
IOReturn IOQcomSMMU::setPowerState(unsigned long, IOService *) { return kIOPMAckImplied; }
IOReturn IOQcomSMMU::powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
IOReturn IOQcomSMMU::powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *) { return kIOPMAckImplied; }
static IOQcomSMMU *gSmmuCtrl = nullptr;
IOQcomSMMU *IOQcomSMMU::copyController(void) {
    if (!gSmmuCtrl) gSmmuCtrl = new IOQcomSMMU();
    gSmmuCtrl->retain();
    return gSmmuCtrl;
}
IOQcomSMMU *IOQcomSMMU::waitForController(uint64_t) {
    return copyController();
}
static bool mockAllocPage(void *, uint64_t **vaOut, uint64_t *paOut, void **cookieOut) {
    static uint64_t nextPa = 0xc5b00000ULL;
    void *p = calloc(1, 4096);
    if (!p) return false;
    *vaOut = (uint64_t *)p; *paOut = nextPa; nextPa += 4096ULL; *cookieOut = p;
    return true;
}
static void mockFreePage(void *, uint64_t *, uint64_t, void *cookie) { ::free(cookie); }
static void mockCleanRange(void *, const void *, size_t) {}
static const IOQcomIommuPageOps kMockPageOps = { nullptr, mockAllocPage, mockFreePage, mockCleanRange };
const IOQcomIommuPageOps *IOQcomSMMU::kernelPageOps(void) { return &kMockPageOps; }
IOReturn IOQcomSMMU::allocDmaBuffer(size_t sz, IOQcomSmmuDmaBuffer *out) {
    memset(out, 0, sizeof(*out));
    out->va = calloc(1, sz); out->pa = 0xc5a00000ULL; out->size = sz;
    return out->va ? kIOReturnSuccess : kIOReturnNoMemory;
}
void IOQcomSMMU::freeDmaBuffer(IOQcomSmmuDmaBuffer *buf) {
    if (buf && buf->va) ::free(buf->va);
    if (buf) memset(buf, 0, sizeof(*buf));
}
IOReturn IOQcomSMMU::allocateContextBank(const char *, uint32_t *cb, uint64_t *tok) {
    *cb = 4u; *tok = 0x1111ULL; return kIOReturnSuccess;
}
IOReturn IOQcomSMMU::releaseContextBank(uint32_t cb, uint64_t tok) {
    assert(cb == 4u && tok == 0x1111ULL && !gHw.smmuCbBound && gHw.activeSmrs == 0u);
    return kIOReturnSuccess;
}
IOReturn IOQcomSMMU::programContextBank(uint32_t cb, uint64_t tok, const IOQcomIommuContextRegs &) {
    assert(cb == 4u && tok == 0x1111ULL); gHw.smmuCbBound = true; return kIOReturnSuccess;
}
IOReturn IOQcomSMMU::unprogramContextBank(uint32_t cb, uint64_t tok) {
    assert(cb == 4u && tok == 0x1111ULL && gHw.activeSmrs == 0u); gHw.smmuCbBound = false; return kIOReturnSuccess;
}
IOReturn IOQcomSMMU::allocateSmr(uint32_t sid, uint32_t, uint32_t cb, uint64_t, const char *, uint32_t *smr, uint64_t *tok) {
    assert(cb == 4u);
    if (sid == kIOQcomSmmuSidQup2Gpi) { *smr = 6u; *tok = 0x2222ULL; gHw.activeSmrs++; return kIOReturnSuccess; }
    if (sid == kIOQcomSmmuSidQup2Se)  { *smr = 7u; *tok = 0x3333ULL; gHw.activeSmrs++; return kIOReturnSuccess; }
    return kIOReturnBadArgument;
}
IOReturn IOQcomSMMU::releaseSmr(uint32_t smr, uint64_t tok) {
    if (smr == 6u && tok == 0x2222ULL) { assert(!gHw.smmuSidGpiBound); gHw.activeSmrs--; return kIOReturnSuccess; }
    if (smr == 7u && tok == 0x3333ULL) { assert(!gHw.smmuSidSeBound); gHw.activeSmrs--; return kIOReturnSuccess; }
    return kIOReturnBadArgument;
}
IOReturn IOQcomSMMU::programSmr(uint32_t smr, uint64_t tok) {
    if (smr == 6u && tok == 0x2222ULL) { gHw.smmuSidGpiBound = true; return kIOReturnSuccess; }
    if (smr == 7u && tok == 0x3333ULL) { gHw.smmuSidSeBound = true; return kIOReturnSuccess; }
    return kIOReturnBadArgument;
}
IOReturn IOQcomSMMU::unprogramSmr(uint32_t smr, uint64_t tok) {
    if (smr == 6u && tok == 0x2222ULL) { gHw.smmuSidGpiBound = false; return kIOReturnSuccess; }
    if (smr == 7u && tok == 0x3333ULL) { gHw.smmuSidSeBound = false; return kIOReturnSuccess; }
    return kIOReturnBadArgument;
}
IOReturn IOQcomSMMU::mapDmaBuffer(IOQcomIommuDomain *, uint32_t, uint64_t, uint64_t iova, uint32_t, IOQcomSmmuDmaBuffer *b) {
    b->iova = iova; b->mapped = true;
    if (iova == kIOQcomGpi2EvRingIova) gHw.evMem = (uint8_t *)b->va;
    else if (iova == kIOQcomGpi2TxRingIova) gHw.txMem = (uint8_t *)b->va;
    else if (iova == kIOQcomGpi2RxRingIova) gHw.rxMem = (uint8_t *)b->va;
    else if (iova == kIOQcomGpi2DataIova)   gHw.dataMem = (uint8_t *)b->va;
    return kIOReturnSuccess;
}
IOReturn IOQcomSMMU::unmapDmaBuffer(IOQcomIommuDomain *, uint32_t, uint64_t, IOQcomSmmuDmaBuffer *b) {
    if (b->iova == kIOQcomGpi2EvRingIova) gHw.evMem = nullptr;
    else if (b->iova == kIOQcomGpi2TxRingIova) gHw.txMem = nullptr;
    else if (b->iova == kIOQcomGpi2RxRingIova) gHw.rxMem = nullptr;
    else if (b->iova == kIOQcomGpi2DataIova)   gHw.dataMem = nullptr;
    b->mapped = false; return kIOReturnSuccess;
}
IOReturn IOQcomSMMU::queryGlobalFault(IOQcomSmmuFaultStatus *out) { if (out) memset(out, 0, sizeof(*out)); return kIOReturnSuccess; }
IOReturn IOQcomSMMU::queryContextFault(uint32_t, IOQcomSmmuCbFaultStatus *out) { if (out) memset(out, 0, sizeof(*out)); return kIOReturnSuccess; }

static TLMMGPIOController gTlmmCtrl;
static tlmm_gpio_irq_handler gOwnedIrqHandler = nullptr;
static void *gOwnedIrqRefcon = nullptr;
static unsigned int gOwnedIrqPinNum = 0u;
OSDefineMetaClassAndStructors(AGPIO, OSObject);
OSDefineMetaClassAndStructors(TLMMGPIOController, IOService);
bool TLMMGPIOController::start(IOService *) { return true; }
void TLMMGPIOController::stop(IOService *) {}
void TLMMGPIOController::free(void) { IOService::free(); }
TLMMGPIOController *TLMMGPIOController::getController(void) { return &gTlmmCtrl; }
TLMMGPIOController *TLMMGPIOController::copyController(void) { gTlmmCtrl.retain(); return &gTlmmCtrl; }
TLMMGPIOController *TLMMGPIOController::waitForController(uint64_t) { return copyController(); }
IONotifier *TLMMGPIOController::watchController(TLMMReadyCallback cb, void *ctx) {
    if (cb) (void)cb(ctx, &gTlmmCtrl);
    return nullptr;
}
AGPIO *TLMMGPIOController::acquirePin(unsigned int pin, const char *owner) {
    if (gHw.pinHeld[pin]) return nullptr;
    gHw.pinHeld[pin] = true;
    AGPIO *a = new AGPIO;
    a->fController = this;
    a->fPin = pin;
    a->fOwner = owner;
    a->fValid = true;
    return a;
}
IOReturn AGPIO::getConfig(struct tlmm_pin_config *c) {
    if (!fValid || !c) return kIOReturnNotOpen;
    *c = gHw.pinCfg[fPin];
    if (fPin == gOwnedIrqPinNum) c->intr_cfg = gPanelIntrCfg;
    return kIOReturnSuccess;
}
IOReturn AGPIO::configure(unsigned int func, unsigned int pull, unsigned int drive, bool output, bool high) {
    if (!fValid) return kIOReturnNotOpen;
    gHw.pinCfg[fPin] = { func, pull, drive, output ? 1 : 0, high ? 1 : 0, 0, 0, gHw.pinCfg[fPin].intr_cfg };
    if (fPin == gOwnedIrqPinNum && !output) gPanelCfgInputs++;
    gHw.gpioEvents.push_back({ fPin, high ? 1u : 0u });
    return kIOReturnSuccess;
}
IOReturn AGPIO::setValue(bool high) {
    if (!fValid) return kIOReturnNotOpen;
    gHw.pinCfg[fPin].high = high ? 1u : 0u;
    gHw.gpioEvents.push_back({ fPin, high ? 2u : 0u });
    return kIOReturnSuccess;
}
bool AGPIO::getValue(void) const {
    if (!fValid) return false;
    if (fPin == gOwnedIrqPinNum) return gPanelAttnLevel;
    return gHw.pinCfg[fPin].high != 0u;
}
bool AGPIO::isInterruptPending(void) const {
    return fValid && fPin == gOwnedIrqPinNum && gPanelIntrPending;
}
IOReturn AGPIO::setInterrupt(unsigned int, tlmm_gpio_irq_handler handler, void *refcon) {
    if (!fValid || !handler) return kIOReturnBadArgument;
    gOwnedIrqHandler = handler;
    gOwnedIrqRefcon = refcon;
    gOwnedIrqPinNum = fPin;
    return kIOReturnSuccess;
}
IOReturn AGPIO::disableInterrupt(void) {
    if (fPin == gOwnedIrqPinNum) {
        gOwnedIrqHandler = nullptr;
        gOwnedIrqRefcon = nullptr;
        gPanelIntrCfg &= ~1u;
    }
    return kIOReturnSuccess;
}
IOReturn AGPIO::prepareInterrupt(void) {
    if (!fValid || fPin != gOwnedIrqPinNum) return kIOReturnNotOpen;
    gPanelIrqPrepares++;
    gPanelIntrCfg = 0x70u;
    gPanelIntrPending = false;
    return kIOReturnSuccess;
}
IOReturn AGPIO::maskInterrupt(void) {
    if (fValid && fPin == gOwnedIrqPinNum) {
        gPanelIrqMasks++;
        gPanelIntrCfg &= ~1u;
    }
    return kIOReturnSuccess;
}
IOReturn AGPIO::resumeInterrupt(void) {
    if (fValid && fPin == gOwnedIrqPinNum) {
        gPanelIrqUnmasks++;
        gPanelIntrPending = false;
        gPanelIntrCfg |= 1u;
    }
    return kIOReturnSuccess;
}
IOReturn AGPIO::ackInterrupt(void) {
    if (fValid && fPin == gOwnedIrqPinNum) {
        gPanelIrqAcks++;
        gPanelIntrPending = false;
    }
    return kIOReturnSuccess;
}
void AGPIO::put(void) {
    if (fValid) { fValid = false; gHw.pinHeld[fPin] = false; }
    OSObject::release();
}
void AGPIO::free(void) { OSObject::free(); }

static void setU32(IORegistryEntry *e, const char *k, uint32_t v) {
    OSData *d = OSData::withBytes(&v, sizeof(v));
    e->setProperty(k, d);
    d->release();
}
static void setU32Pair(IORegistryEntry *e, const char *k, uint32_t a, uint32_t b) {
    uint32_t v[2] = { a, b };
    OSData *d = OSData::withBytes(v, sizeof(v));
    e->setProperty(k, d);
    d->release();
}
static void setU64Pair(IORegistryEntry *e, const char *k, uint64_t a, uint64_t b) {
    uint64_t v[2] = { a, b };
    OSData *d = OSData::withBytes(v, sizeof(v));
    e->setProperty(k, d);
    d->release();
}
static void setStr(IORegistryEntry *e, const char *k, const char *s) {
    OSData *d = OSData::withBytes(s, (unsigned)strlen(s) + 1u);
    e->setProperty(k, d);
    d->release();
}

struct StackFixture {
    IOService *gpiProv = nullptr;
    IOQcomGPIDMA *dma = nullptr;
    IOService *qupProv = nullptr;
    IORegistryEntry *seDt = nullptr;
    IORegistryEntry *tcmDt = nullptr;
    IOQcomQUPv3 *qup = nullptr;
    IOQcomGeniI2C *i2c = nullptr;
    SweetSynapticsTCM *tcm = nullptr;

    void setup(uint8_t addr, uint32_t rst, uint32_t pwrA, uint32_t pwrB, uint32_t irq) {
        gHw.reset(addr);
        gPanelViaTlmm = true;
        gPanelIntrCfg = 0x70u;
        gPanelAttnLevel = true;
        gPanelIntrPending = false;
        gPanelIrqPrepares = gPanelIrqMasks = gPanelIrqUnmasks = gPanelIrqAcks = gPanelCfgInputs = 0;
        gHidEvents.clear();

        gpiProv = new IOService; gpiProv->init(); gpiProv->setName("gpi-dma2");
        dma = new IOQcomGPIDMA; dma->init();
        assert(dma->start(gpiProv));

        qupProv = new IOService; qupProv->init(); qupProv->setName("qupv3-2");
        setStr(qupProv, "compatible", "qcom,qupv3-geni-se");
        setU32(qupProv, "qcom,wrapper-id", 2u);
        setU64Pair(qupProv, "reg", kWrapPa, 0x6000ULL);

        seDt = new IORegistryEntry; seDt->init(); seDt->setName("se17-i2c");
        setStr(seDt, "compatible", "qcom,i2c-geni");
        setU64Pair(seDt, "reg", kSePa, 0x4000ULL);
        setU32(seDt, "qcom,se-id", 0u);
        setU32(seDt, "clock-frequency", 400000u);
        setU32(seDt, "qcom,sda-gpio", 55u);
        setU32(seDt, "qcom,scl-gpio", 56u);
        setU32(seDt, "qcom,pin-func", 1u);
        setU32(seDt, "qcom,gpii", 1u);
        setStr(seDt, "qcom,dma-mode", "gpi");

        tcmDt = new IORegistryEntry; tcmDt->init(); tcmDt->setName("synaptics-tcm");
        setStr(tcmDt, "compatible", "syna,tcm-i2c");
        setU32(tcmDt, "reg", (uint32_t)addr);
        setU32(tcmDt, "reset-gpio", rst);
        setU32Pair(tcmDt, "pwr-gpios", pwrA, pwrB);
        setU32(tcmDt, "irq-gpio", irq);
        setU32(tcmDt, "start-delay-s", 0u);
        setU32(tcmDt, "max-contacts", 10u);
        setU32(tcmDt, "sweet,tcm-abi", 1u);
        seDt->addDtChild(tcmDt);
        qupProv->addDtChild(seDt);

        qup = new IOQcomQUPv3; qup->init();
        assert(qup->start(qupProv));
        assert(qup->publishedChildCount() == 1u);
        IOQcomGeniSEDevice *seNub = qup->childAt(0);
        assert(seNub != nullptr);

        i2c = new IOQcomGeniI2C; i2c->init();
        assert(i2c->start(seNub));
        assert(i2c->publishedClientCount() == 1u);
        IOQcomGeniI2CDevice *tcmNub = i2c->clientAt(0);
        assert(tcmNub != nullptr);
        assert(tcmNub->slaveAddress() == addr);
        OSString *matchStr = OSString::withCString("syna,tcm-i2c");
        assert(tcmNub->compareName(matchStr));
        matchStr->release();

        tcm = new SweetSynapticsTCM; tcm->init();
    }

    void teardown() {
        if (tcm) { tcm->stop(i2c->clientAt(0)); tcm->release(); tcm = nullptr; }
        if (i2c) { i2c->stop(qup->childAt(0)); i2c->release(); i2c = nullptr; }
        if (qup) { qup->stop(qupProv); qup->release(); qup = nullptr; }
        if (dma) { dma->stop(gpiProv); dma->release(); dma = nullptr; }
        if (tcmDt) { tcmDt->release(); tcmDt = nullptr; }
        if (seDt) { seDt->release(); seDt = nullptr; }
        if (qupProv) { qupProv->release(); qupProv = nullptr; }
        if (gpiProv) { gpiProv->release(); gpiProv = nullptr; }
        assert(!sweet_synaptics_tcm_is_active());
        assert(gBoundOps == nullptr);
        for (const auto &kv : gHw.pinHeld) assert(!kv.second);
        assert(gHw.clockRef == 0u);
        assert(!gHw.smmuCbBound && gHw.activeSmrs == 0u);
    }
};

int main() {
    IOService::sRootDomain = new IOService();
    IOService::sRootDomain->init();
    IOService::sRootDomain->setName("IOPMrootDomain");

    /* T1 + T2: Custom ADT addr=0x24 + GPIOs 60/61/62/123 -> proves ZERO hardcoded constants! */
    {
        gBootArgs.clear();
        StackFixture fx;
        fx.setup(0x24u, 60u, 61u, 62u, 123u);
        IOQcomGeniI2CDevice *tcmNub = fx.i2c->clientAt(0);

        /* Strictly 0 writes at start(); kick startup is idempotent */
        assert(fx.tcm->start(tcmNub));
        sweet_synaptics_tcm_kick_startup();
        sweet_synaptics_tcm_kick_startup();
        assert(sweet_synaptics_tcm_is_active());
        assert(gBoundOps != nullptr);
        assert(gHw.seWrites == 0u);
        assert(gHw.clockRef == 0u);
        assert(gHw.gpioEvents.empty());

        /* Power plane checks: 2 states, accepts ON, refuses OFF */
        SweetTcmPowerPlaneState pm;
        assert(fx.tcm->copyPowerPlaneState(&pm) == kIOReturnSuccess);
        assert(pm.registryConnected && pm.powerStates == 2u && !pm.offSupported);
        assert(fx.tcm->requestPowerPlaneTransition(0, &pm) == kIOReturnUnsupported);
        assert(pm.refusedTransitions == 1u);
        assert(fx.tcm->requestPowerPlaneTransition(1, &pm) == kIOPMAckImplied);
        assert(pm.onCallbacks >= 1u);

        /* T2: Bring-up via AGPIO + parent IOQcomGeniI2CDevice (at 0x24!) with
         * transient NotReady retry simulating late clock/DMA readiness. */
        gHw.transientClockNotReady = 2u;
        assert(fx.tcm->bringUp() == kIOReturnSuccess);
        assert(gHw.transientClockNotReady == 0u);
        assert(gHw.i2cWrongAddrNacks == 0u);
        assert(gHw.pinHeld[60] && gHw.pinHeld[61] && gHw.pinHeld[62] && gHw.pinHeld[123]);
        assert(gOwnedIrqHandler != nullptr && gOwnedIrqPinNum == 123u);
        assert(gHw.pinCfg[60].high == 1u && gHw.pinCfg[61].high == 1u && gHw.pinCfg[62].high == 1u);
        assert(gPanelCfgInputs == 1u);
        assert(gPanelIrqPrepares == 1u && gPanelIrqUnmasks == 1u);
        assert((gPanelIntrCfg & 1u) == 1u);
        assert(gHw.sentReportCfg);
        assert(gHw.touchEnabled);

        SweetSynapticsTcmStats st;
        fx.tcm->copyStats(&st);
        assert(st.slaveAddr == 0x24u && st.resetGpio == 60u && st.pwrAGpio == 61u &&
               st.pwrBGpio == 62u && st.irqGpio == 123u);
        assert(st.ready && st.busOpen && st.maxX == 1079u && st.maxY == 2339u);

        /* Live multi-touch IRQ delivery directly via owned AGPIO callback (no SweetTouchPanel forwarding!) */
        gHw.queueTouchReport({ { 0, 1, 500, 1000 }, { 1, 1, 800, 1500 } });
        gPanelAttnLevel = false;
        gPanelIntrPending = true;
        gOwnedIrqHandler(123u, gOwnedIrqRefcon);
        assert((gPanelIntrCfg & 1u) == 0u); /* top half MUST mask pad */
        assert(gPanelIrqMasks == 1u);

        (void)fx.tcm->serviceIrqPass();
        gPanelAttnLevel = true;
        fx.tcm->copyStats(&st);
        assert(st.irqLate == 0u);
        assert(gHidEvents.size() == 2u);
        assert(gHidEvents[0].finger == 0 && gHidEvents[0].down == 1);
        assert(gHidEvents[1].finger == 1 && gHidEvents[1].down == 1);
        assert((gPanelIntrCfg & 1u) == 1u); /* re-armed! */

        /* Late-ATTN drain: ATTN already high, only isInterruptPending() == true! */
        gHw.queueTouchReport({});
        gPanelAttnLevel = true;
        gPanelIntrPending = true;
        gOwnedIrqHandler(123u, gOwnedIrqRefcon);
        (void)fx.tcm->serviceIrqPass();
        fx.tcm->copyStats(&st);
        assert(st.irqLate == 1u);
        assert(gHidEvents.size() == 4u);
        assert(gHidEvents[2].down == 0 && gHidEvents[3].down == 0);

        /* T3: 2x full screen-off (L2-1 deep sleep + Q4G4 park) / screen-on (unpark + exit sleep) */
        for (uint64_t cycle = 0; cycle < 2u; ++cycle) {
            gHw.queueTouchReport({ { 0, 1, 300, 600 } });
            gPanelAttnLevel = false;
            gPanelIntrPending = true;
            gBoundOps->onIrq(gBoundCtx);
            gPanelAttnLevel = true;
            (void)fx.tcm->serviceIrqPass();

            uint64_t pTok = 0;
            assert(gBoundOps->request(gBoundCtx, 0u, &pTok) == 0);
            assert(pTok == cycle * 2u + 1u);
            assert(fx.tcm->stepPanelControl() == 1u);
            struct sweet_touch_panel_status snap;
            assert(gBoundOps->snapshot(gBoundCtx, pTok, &snap) == 0);
            assert(snap.state == SWEET_TOUCH_QUIESCED && snap.available == 1u && snap.deep_sleep == 1u);
            assert(gHw.deepSleep);
            assert(gHw.clockRef == 0u);
            assert(!gHw.smmuCbBound && gHw.activeSmrs == 0u);
            assert(!gHw.pinHeld[55] && !gHw.pinHeld[56]);
            assert(gHw.pinCfg[55].func == 0u && gHw.pinCfg[56].func == 0u);
            assert((gPanelIntrCfg & 1u) == 0u);
            assert(gHidEvents.back().down == 0);

            uint64_t rTok = 0;
            assert(gBoundOps->request(gBoundCtx, 1u, &rTok) == 0);
            assert(rTok == cycle * 2u + 2u);
            assert(fx.tcm->stepPanelControl() == 0u);
            assert(gBoundOps->snapshot(gBoundCtx, rTok, &snap) == 0);
            assert(snap.state == SWEET_TOUCH_RUNNING && snap.available == 1u && snap.deep_sleep == 0u);
            assert(!gHw.deepSleep);
            assert(gHw.clockRef == 2u);
            assert(gHw.smmuCbBound && gHw.activeSmrs == 2u);
            assert((gPanelIntrCfg & 1u) == 1u);
        }

        fx.tcm->copyStats(&st);
        assert(st.deepSleepEnters == 2u && st.deepSleepExits == 2u);
        assert(st.busParks == 2u && st.busUnparks == 2u);
        assert(st.i2cErrors == 0u);

        fx.teardown();
    }

    /* T4: Fail-closed when unpark openBus() fails during resume */
    {
        gBootArgs.clear();
        StackFixture fx;
        fx.setup(0x20u, 54u, 59u, 152u, 122u);
        assert(fx.tcm->start(fx.i2c->clientAt(0)));
        assert(fx.tcm->bringUp() == kIOReturnSuccess);

        uint64_t tok = 0;
        assert(gBoundOps->request(gBoundCtx, 0u, &tok) == 0);
        assert(fx.tcm->stepPanelControl() == 1u);

        gHw.failClockAcquire = true;
        assert(gBoundOps->request(gBoundCtx, 1u, &tok) == 0);
        assert(fx.tcm->stepPanelControl() == 2u);
        struct sweet_touch_panel_status snap;
        assert(gBoundOps->snapshot(gBoundCtx, tok, &snap) == 0);
        assert(snap.state == SWEET_TOUCH_FAILED);
        assert((gPanelIntrCfg & 1u) == 0u);

        fx.teardown();
    }

    /* T5: Boot-arg opt-out (sweettouchlegacy=1 & sweettouch=0) */
    {
        gBootArgs.clear();
        gBootArgs["sweettouchlegacy"] = 1u;
        StackFixture fx;
        fx.setup(0x20u, 54u, 59u, 152u, 122u);
        assert(!fx.tcm->start(fx.i2c->clientAt(0)));
        assert(!sweet_synaptics_tcm_is_active());
        assert(gBoundOps == nullptr);
        fx.teardown();
    }
    {
        gBootArgs.clear();
        gBootArgs["sweettouch"] = 0u;
        StackFixture fx;
        fx.setup(0x20u, 54u, 59u, 152u, 122u);
        assert(!fx.tcm->start(fx.i2c->clientAt(0)));
        assert(!sweet_synaptics_tcm_is_active());
        fx.teardown();
    }

    /* T5b: Direct owned-agpio default + graceful panel-agpio fallback if legacy panel already holds gpio122 */
    {
        gBootArgs.clear();
        StackFixture fx;
        fx.setup(0x20u, 54u, 59u, 152u, 122u);
        gHw.pinHeld[122u] = true; /* Legacy panel already owns gpio122 */
        gPanelViaTlmm = true;
        assert(fx.tcm->start(fx.i2c->clientAt(0)));
        assert(fx.tcm->bringUp() == kIOReturnSuccess);
        bool sawPanel = false;
        for (const auto &s : gLogs) {
            if (s.find("irq-via=panel-agpio") != std::string::npos) sawPanel = true;
        }
        assert(sawPanel);
        gHw.pinHeld[122u] = false;
        fx.teardown();
    }

    /* Cleanup singletons so LSan reports 0 leaks */
    if (gClkCtrl)  { gClkCtrl->release();  gClkCtrl = nullptr; }
    if (gSmmuCtrl) { gSmmuCtrl->release(); gSmmuCtrl = nullptr; }
    if (IOService::sRootDomain) { IOService::sRootDomain->release(); IOService::sRootDomain = nullptr; }

    /* T6: Console row length budget <= 254 B */
    size_t longestLog = 0;
    for (const auto &s : gLogs) {
        size_t len = s.size();
        while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) len--;
        if (len > longestLog) longestLog = len;
    }
    assert(longestLog > 0 && longestLog <= 254u);
    printf("PASS: Q5 SweetSynapticsTCM IOService (T1-T6, longest_log=%zu/254)\n", longestLog);
    return 0;
}
'''


def patch_mmio(src_text: str) -> str:
    src_text = re.sub(
        r'static uint32_t\nqupWrapRead32\(vm_offset_t base, uint32_t off\)\n\{[^}]*\}',
        'extern "C" uint32_t testMmioRead32(vm_offset_t, uint32_t);\nstatic uint32_t qupWrapRead32(vm_offset_t base, uint32_t off) { return testMmioRead32(base, off); }',
        src_text,
    )
    src_text = re.sub(
        r'static void\nqupWrapWrite32\(vm_offset_t base, uint32_t off, uint32_t v\)\n\{[^}]*\}',
        'extern "C" void testMmioWrite32(vm_offset_t, uint32_t, uint32_t);\nstatic void qupWrapWrite32(vm_offset_t base, uint32_t off, uint32_t v) { testMmioWrite32(base, off, v); }',
        src_text,
    )
    src_text = re.sub(
        r'static uint32_t\ngpiRead32\(vm_offset_t base, uint32_t off\)\n\{[^}]*\}',
        'extern "C" uint32_t testMmioRead32(vm_offset_t, uint32_t);\nstatic uint32_t gpiRead32(vm_offset_t base, uint32_t off) { return testMmioRead32(base, off); }',
        src_text,
    )
    src_text = re.sub(
        r'static void\ngpiWrite32\(vm_offset_t base, uint32_t off, uint32_t v\)\n\{[^}]*\}',
        'extern "C" void testMmioWrite32(vm_offset_t, uint32_t, uint32_t);\nstatic void gpiWrite32(vm_offset_t base, uint32_t off, uint32_t v) { testMmioWrite32(base, off, v); }',
        src_text,
    )
    src_text = src_text.replace('__asm__ volatile("dmb oshld" ::: "memory");', '')
    src_text = src_text.replace('__asm__ volatile("dmb oshst" ::: "memory");', '')
    src_text = src_text.replace('__asm__ volatile("dsb osh" ::: "memory");', '')
    return src_text


def run_case(label: str, mutations: dict[str, tuple[str, str]] | None = None) -> int:
    with tempfile.TemporaryDirectory(prefix='q5tcm_') as td:
        td_path = Path(td)
        inc_dir = td_path / 'inc'
        for rel, content in STUBS.items():
            p = inc_dir / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(content)

        bsd_dev = td_path / 'bsd/dev'
        bsd_dev.mkdir(parents=True, exist_ok=True)
        for hdr in ('sweet_log_level.h', 'sweet_touch_panel.h'):
            (bsd_dev / hdr).write_text((root / 'bsd/dev' / hdr).read_text())

        tlmm_hdr = inc_dir / 'pexpert/arm64/tlmm_gpio.h'
        tlmm_hdr.parent.mkdir(parents=True, exist_ok=True)
        tlmm_hdr.write_text((root / 'pexpert/pexpert/arm64/tlmm_gpio.h').read_text())

        src_arm = td_path / 'iokit/Kernel/arm'
        src_arm.mkdir(parents=True, exist_ok=True)
        arm_files = [
            'IOQcomServiceReady.h',
            'IOQcomIommuDomain.h', 'IOQcomIommuDomain.cpp',
            'IOQcomSMMU.h', 'IOQcomQupClock.h', 'TLMMGPIOController.h',
            'IOQcomGpiRing.h', 'IOQcomGpiRing.cpp',
            'IOQcomGPIDMA.h', 'IOQcomGPIDMA.cpp',
            'IOQcomQUPv3.h', 'IOQcomQUPv3.cpp',
            'IOQcomGeniI2C.h', 'IOQcomGeniI2C.cpp',
            'SweetTouchPanel.h',
            'SweetSynapticsTCM.h', 'SweetSynapticsTCM.cpp',
        ]
        for fname in arm_files:
            txt = (arm_dir / fname).read_text()
            if fname.endswith('.cpp'):
                txt = patch_mmio(txt)
            if mutations and fname in mutations:
                old, new = mutations[fname]
                assert old in txt, f'{label}: mutation target not found in {fname}: {old!r}'
                txt = txt.replace(old, new, 1)
            (src_arm / fname).write_text(txt)

        # Add setProperty(const char *, unsigned long long, unsigned) and virtual getWorkLoop() to IOService stub
        iodev_h = inc_dir / 'IOKit/IOService.h'
        iodev_txt = iodev_h.read_text()
        iodev_txt = 'class IOWorkLoop;\nclass IONotifier;\n' + iodev_txt
        iodev_txt = iodev_txt.replace(
            'void setProperty(const char *k, OSObject *v) {',
            'void setProperty(const char *, unsigned long long, unsigned) {}\n'
            '    void setProperty(const char *k, OSObject *v) {',
        )
        iodev_txt = iodev_txt.replace(
            'virtual bool start(IOService *)',
            'virtual IOWorkLoop *getWorkLoop(void) const { return nullptr; }\n'
            '    static IONotifier *addMatchingNotification(const void *, OSDictionary *, bool (*)(void *, void *, IOService *, IONotifier *), void *, void *) { return nullptr; }\n'
            '    virtual bool start(IOService *)',
        )
        iodev_txt += '\nclass IONotifier : public OSObject { public: void remove() { release(); } };\nstatic const void *const gIOFirstPublishNotification = (const void *)1;\n'
        iodev_h.write_text(iodev_txt)

        harness_cpp = td_path / 'harness.cpp'
        harness_cpp.write_text(HARNESS)

        out_bin = td_path / 'test_q5'
        cmd = [
            'clang++', '-std=c++17', '-g', '-O1',
            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
            '-DARM64_BOARD_CONFIG_MH2LM=1',
            '-DSWEET_TCM_HOST_TEST=1',
            '-I', str(inc_dir),
            '-I', str(src_arm),
            '-I', str(bsd_dev),
            str(src_arm / 'IOQcomIommuDomain.cpp'),
            str(src_arm / 'IOQcomGpiRing.cpp'),
            str(src_arm / 'IOQcomGPIDMA.cpp'),
            str(src_arm / 'IOQcomQUPv3.cpp'),
            str(src_arm / 'IOQcomGeniI2C.cpp'),
            str(src_arm / 'SweetSynapticsTCM.cpp'),
            str(harness_cpp),
            '-o', str(out_bin),
        ]
        comp = subprocess.run(cmd, capture_output=True, text=True)
        if comp.returncode != 0:
            print(f'[{label}] compile failed:\n{comp.stderr}')
            return 99

        run = subprocess.run([str(out_bin)], capture_output=True, text=True)
        if label == 'baseline' or run.returncode == 0:
            if run.stdout:
                print(run.stdout, end='')
            if run.stderr and run.returncode != 0:
                print(run.stderr, end='')
        return run.returncode


rc = run_case('baseline')
assert rc == 0, f'baseline failed with rc={rc}'

MUTATIONS = [
    ('M1_hardcode_0x20_addr', {
        'IOQcomGeniI2C.cpp': ('fSlaveAddr  = addr;', 'fSlaveAddr  = 0x20u;'),
    }),
    ('M2_skip_bus_park_on_quiesce', {
        'SweetSynapticsTCM.cpp': (
            'if (ok && fBusOpen && fNub) {\n\t\t\tbool clkRest = false, pinRest = false;\n\t\t\t(void)fNub->closeBus(&clkRest, &pinRest);',
            'if (false && ok && fBusOpen && fNub) {\n\t\t\tbool clkRest = false, pinRest = false;\n\t\t\t(void)fNub->closeBus(&clkRest, &pinRest);',
        ),
    }),
    ('M3_skip_deep_sleep_0x2c', {
        'SweetSynapticsTCM.cpp': (
            'if (ok && fDeepSleepMode && !panelInterrupted()) {',
            'if (false && ok && fDeepSleepMode && !panelInterrupted()) {',
        ),
    }),
    ('M4_skip_irq_mask_on_handleIrq', {
        'SweetSynapticsTCM.cpp': (
            'irqMask();\n\t\t__atomic_add_fetch(&fIrqHits, 1u, __ATOMIC_RELEASE);',
            '__atomic_add_fetch(&fIrqHits, 1u, __ATOMIC_RELEASE);',
        ),
    }),
    ('M5_ignore_late_status_pending', {
        'SweetSynapticsTCM.cpp': (
            'bool pending = attn || pinStatus;',
            'bool pending = attn;',
        ),
    }),
    ('M6_leave_active_on_legacy_optout', {
        'SweetSynapticsTCM.cpp': (
            'if (!enabled || legacy) {',
            'if (!enabled || legacy) {\n\t\t__atomic_store_n(&gSynapticsTcmActive, true, __ATOMIC_RELEASE);',
        ),
    }),
]

for mname, mut in MUTATIONS:
    mrc = run_case(mname, mut)
    assert mrc != 0 and mrc != 99, f'mutation {mname} survived (rc={mrc})!'
    print(f'KILLED mutation: {mname} (rc={mrc})')

print('ALL Q5 ADT-driven Touch IOService tests + 6/6 mutations PASSED')
