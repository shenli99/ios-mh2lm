#!/usr/bin/env python3
"""Q4 + G4 host test: sweet_touch_tcm.c hardware 400 kHz GENI I2C + GPI DMA
default transport, lockstep channel recovery, and L2-1 screen-off park/unpark.

Compiles the REAL IOQcomQUPv3.cpp + IOQcomGeniI2C.cpp + IOQcomGPIDMA.cpp +
IOQcomGpiRing.cpp together with the REAL C TouchComm worker
(bsd/dev/sweet_touch_tcm.c with ARM64_BOARD_CONFIG_MH2LM=1) under ASan/UBSan:
  - T1: Default hardware GPI DMA I2C transport (sweet_geni_i2c_open ->
        tcm_start() full IDENTIFY + APP_INFO + REPORT_CONFIG + live touch
        readout -> zero bit-bang I2C calls!)
  - T2: G4 timeout & NACK fault injection -> lockstep STOP(0,1) -> RESET(0,1)
        + CH_CNTXT reprogram + stale EV drain -> START(0,1), fCfgSent reset,
        clean recovery on very next transfer
  - T3: L2-1 + G4 2x full screen-off/screen-on cycles via ts_panel_step():
        screen-off runs 0x06 + 0x2c over hardware I2C THEN parks GPII/SMMU/
        QUPv3_2 clocks/gpio55-56 (clk=1 pin=1, clocks==0, smrs==0);
        screen-on unparks hardware I2C BEFORE 0x2d + tcm_start()
  - T4: Fail-closed when unpark openSession() fails on resume
        (SWEET_TOUCH_FAILED, IRQ masked, zero silent bit-bang fallback)
  - T5: sweettouchi2c=0 A/B opt-out -> ts_hw_i2c_active==false keeps bit-bang
        functional without opening IOQcomGeniI2C
  - T6: Console row budget <= 254 B across all emitted rows
  - 6/6 targeted mutations killed.

Usage: test-mh2lm-q4-g4-touch-geni-i2c.py EXTRACTED_XNU
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

root = Path(sys.argv[1]).resolve()
arm_dir = root / 'iokit/Kernel/arm'
tcm_path = root / 'bsd/dev/sweet_touch_tcm.c'
panel_h_path = root / 'bsd/dev/sweet_touch_panel.h'

# Reuse STUBS and hardware model from test-mh2lm-q2-q3-g3-qup-i2c.py?
# Keep this test self-contained so it can run standalone and compile both C and C++.
tcm_src = tcm_path.read_text()
for sym in (
    'sweettouchi2c',
    'sweet_geni_i2c_available(',
    'sweet_geni_i2c_open(',
    'sweet_geni_i2c_close(',
    'sweet_geni_i2c_write(',
    'sweet_geni_i2c_read(',
    'sweet_geni_i2c_recover(',
    'SWEET TOUCH I2C: planID=Q4G4 phase=transport',
    'SWEET TOUCH I2C: planID=Q4G4 phase=park',
    'SWEET TOUCH I2C: planID=Q4G4 phase=unpark',
):
    assert sym in tcm_src, f'missing {sym} in sweet_touch_tcm.c'

# Verify ts_panel_step never touches reset/power GPIOs
m_step = re.search(r'static int\ntcm_enter_deep_sleep\b.*?static void ts_panel_wait\b', tcm_src, re.S)
assert m_step
for forbidden in ('TS_PIN_RESET', 'TS_PIN_PWR_A', 'TS_PIN_PWR_B', 'ts_gpio('):
    assert forbidden not in m_step.group(0), f'forbidden {forbidden} in panel step'

# Extract STUBS dict cleanly via AST from test-mh2lm-q2-q3-g3-qup-i2c.py
import ast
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
assert isinstance(STUBS, dict), 'could not extract STUBS from test-mh2lm-q2-q3-g3-qup-i2c.py'
STUBS['sys/errno.h'] = '#pragma once\n#include <errno.h>\n'

C_WORKER_PREFIX = r'''
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#define ARM64_BOARD_CONFIG_SWEET 1
#define ARM64_BOARD_CONFIG_MH2LM 1
#define SWEET_DEV_TOUCH_TCM 1
#define SWEET_DEV_TOUCH_NORTH_PA 0x03000000
#define SWEET_DEV_FB_W 1080
#define SWEET_DEV_FB_H 2340
#define __unused __attribute__((unused))
typedef uintptr_t vm_offset_t;
typedef uintptr_t vm_size_t;
typedef void *thread_t;
typedef int wait_result_t;
typedef int kern_return_t;
#define THREAD_UNINT 0
#define THREAD_AWAKENED 1
#define THREAD_CONTINUE_NULL NULL
#define NSEC_PER_MSEC 1000000
#define KERN_SUCCESS 0
extern uint64_t tqTime(void);
extern void tqSleep(uint64_t);
extern uint32_t tqRead(uintptr_t, uint32_t);
extern void tqWrite(uintptr_t, uint32_t, uint32_t);
extern void tqLog(const char *, ...);
extern void tqHid(int, int, int, int);
extern void tqBbHit(void);
static uint64_t mach_absolute_time(void) { return tqTime(); }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *n) { *n = t; }
static void clock_interval_to_deadline(unsigned ms, uint64_t unit, uint64_t *d) { *d = tqTime() + ms * unit; }
static int assert_wait(void *e, int x) { (void)e; (void)x; return 0; }
static int assert_wait_deadline(void *e, int x, uint64_t d) { (void)e; (void)x; tqSleep(d); return 0; }
static void *current_thread(void) { return NULL; }
static void clear_wait(void *t, int x) { (void)t; (void)x; }
static void thread_block(void *p) { (void)p; }
static void thread_wakeup(void *e) { (void)e; }
static void delay(unsigned us) { tqSleep(tqTime() + us * 1000ULL); }
static int PE_parse_boot_argn(const char *k, void *v, size_t n) { (void)k; (void)v; (void)n; return 0; }
static int kernel_thread_start(void (*f)(void *, int), void *a, thread_t *t) { (void)f; (void)a; *t = NULL; return -1; }
static void thread_deallocate(thread_t t) { (void)t; }
vm_offset_t ml_io_map(vm_offset_t p, vm_size_t n) { (void)n; return p; }
kern_return_t thread_terminate(thread_t t) { (void)t; return 0; }
void sweet_hid_touch(int f, int d, int x, int y) { tqHid(f, d, x, y); }
#define SWEET_LOG_INFO  tqLog
#define SWEET_LOG_WARN  tqLog
#define SWEET_LOG_ERROR tqLog
#define SWEET_LOG_DEBUG tqLog
'''

C_WORKER_SUFFIX = r'''
void q4FixtureInit(bool hwSelected, bool hwActive) {
    ts_panel_owner = ts_panel_serial = ts_panel_frame = 0;
    ts_panel_live = ts_panel_cancel = 0;
    ts_panel_servicing = false;
    ts_panel_deadline = 0;
    ts_panel_pin_cfg = 0;
    ts_deep_sleep_mode = 1u;
    ts_deep_sleep_active = 0u;
    ts_deep_sleep_enters = 0u;
    ts_deep_sleep_exits = 0u;
    ts_hw_i2c_mode = 1u;
    ts_hw_i2c_selected = hwSelected;
    ts_hw_i2c_active = hwActive;
    ts_hw_i2c_parks = 0u;
    ts_hw_i2c_unparks = 0u;
    ts_i2c_errors = 0u;
    const uintptr_t b[] = { 0x03100000, 0x03500000, 0x03900000, 0x03d00000 };
    for (unsigned n = 0; n < 4; ++n) ts_tiles[n] = b[n];
    ts_gicd = TS_GICD_PA;
    ts_irq_ready = true;
    ts_irq_hits = ts_irq_probe_hits = 0;
    ts_irq_state = 1;
    ts_irq_empty = ts_irq_no_progress = 0;
    ts_irq_line_owned = false;
    ts_irq_line_delegated = true;
    ts_irq_mask_fn = ts_irq_unmask_fn = ts_irq_ack_fn = NULL;
    ts_irq_prepare_fn = NULL;
    ts_irq_probe_pending_fn = NULL;
    ts_irq_cfg_fn = NULL;
    memset(&tcm, 0, sizeof(tcm));
    memset(ts_now, 0, sizeof(ts_now));
    memset(ts_prev, 0, sizeof(ts_prev));
    ts_panel_publish(0, SWEET_TOUCH_RUNNING);
    ts_panel_live = 1;
}
int      q4TcmStart(void) { return tcm_start(); }
int      q4Write(const uint8_t *tx, size_t n) { return ts_i2c_write(tx, n); }
int      q4Read(uint8_t *rx, size_t n) { return ts_i2c_read(rx, n); }
unsigned q4PanelStep(void) { return ts_panel_step(); }
void     q4SetFrame(uint64_t tok, unsigned st) { ts_panel_publish(tok << 4, st); }
uint64_t q4GetFrame(void) { return __atomic_load_n(&ts_panel_frame, __ATOMIC_ACQUIRE); }
bool     q4HwActive(void) { return ts_hw_i2c_active; }
unsigned q4Parks(void) { return ts_hw_i2c_parks; }
unsigned q4Unparks(void) { return ts_hw_i2c_unparks; }
unsigned q4DeepSleepActive(void) { return __atomic_load_n(&ts_deep_sleep_active, __ATOMIC_ACQUIRE); }
unsigned q4DeepSleepEnters(void) { return ts_deep_sleep_enters; }
unsigned q4DeepSleepExits(void) { return ts_deep_sleep_exits; }
unsigned q4MaxX(void) { return tcm.max_x; }
unsigned q4MaxY(void) { return tcm.max_y; }
void     q4SetIrqCfgHook(uint32_t (*fn)(void)) { ts_irq_cfg_fn = fn; }
void     q4SetIrqMaskHook(void (*fn)(void)) { ts_irq_mask_fn = fn; }
void     q4SetIrqUnmaskHook(void (*fn)(void)) { ts_irq_unmask_fn = fn; }
void     q4SetIrqAckHook(void (*fn)(void)) { ts_irq_ack_fn = fn; }
void     q4SetIrqPrepareHook(bool (*fn)(void)) { ts_irq_prepare_fn = fn; }
'''


def build_c_worker(tcm_text: str) -> str:
    abi = panel_h_path.read_text()
    t = re.sub(r'^#include.*\n', '', tcm_text, flags=re.M)
    abi = re.sub(r'^#include.*\n', '', abi, flags=re.M)
    # Substitute only low-level MMIO & bit-bang pin helper so we can detect any
    # unexpected bit-bang traffic while keeping ts_i2c_write/ts_i2c_read 100% REAL!
    repls = {
        'ts_rd': 'return tqRead(base, off);',
        'ts_wr': 'tqWrite(base, off, v);',
        'ts_gic_rd64': 'return (uint64_t)tqRead(ts_gicd, off) | ((uint64_t)tqRead(ts_gicd, off + 4) << 32);',
        'bb_level': '(void)pin; (void)low; tqBbHit();',
    }
    for name, body in repls.items():
        m = re.search(r'\n' + name + r'\([^\n]*\)\n\{', t)
        assert m, f'missing {name}'
        brace = m.end() - 1
        end, depth = brace + 1, 1
        while depth:
            depth += (t[end] == '{') - (t[end] == '}')
            end += 1
        t = t[:brace] + '{ ' + body + ' }' + t[end:]
    return C_WORKER_PREFIX + abi + t + C_WORKER_SUFFIX


HARNESS_CPP = r'''
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include <IOKit/IOPlatformExpert.h>
#include "IOQcomQUPv3.h"
#include "IOQcomGeniI2C.h"
#include "IOQcomGPIDMA.h"
#include "bsd/dev/sweet_touch_panel.h"

extern "C" {
void     q4FixtureInit(bool hwSelected, bool hwActive);
int      q4TcmStart(void);
int      q4Write(const uint8_t *tx, size_t n);
int      q4Read(uint8_t *rx, size_t n);
unsigned q4PanelStep(void);
void     q4SetFrame(uint64_t tok, unsigned st);
uint64_t q4GetFrame(void);
bool     q4HwActive(void);
unsigned q4Parks(void);
unsigned q4Unparks(void);
unsigned q4DeepSleepActive(void);
unsigned q4DeepSleepEnters(void);
unsigned q4DeepSleepExits(void);
unsigned q4MaxX(void);
unsigned q4MaxY(void);
void     q4SetIrqCfgHook(uint32_t (*fn)(void));
void     q4SetIrqMaskHook(void (*fn)(void));
void     q4SetIrqUnmaskHook(void (*fn)(void));
void     q4SetIrqAckHook(void (*fn)(void));
void     q4SetIrqPrepareHook(bool (*fn)(void));
}

const IORegistryPlane *gIOPowerPlane = (const IORegistryPlane *)0x1;
const IORegistryPlane *gIODTPlane    = (const IORegistryPlane *)0x2;
std::vector<std::string> gLogs;
IOService *IOService::sRootDomain = nullptr;
bool IOService::sFailRegisterPowerDriver = false;
IOPlatformExpert *IOPlatformExpert::sPE = nullptr;
IOService *IOService::sPlatform = nullptr;

// ---- C worker OS/MMIO hooks ----
static uint64_t gNowNs = 1000000ULL;
static uint32_t gPadIrqCfg = 0x71u;
static uint32_t gBbHits = 0u;
extern "C" uint64_t tqTime(void) { return gNowNs; }
extern "C" void tqSleep(uint64_t d) { if (d > gNowNs) gNowNs = d; }
extern "C" uint32_t tqRead(uintptr_t base, uint32_t off) {
    if (base == 0x17a00000ULL && off == 0x100u + 4u * (240u / 32u)) return (1u << (240u % 32u));
    if (off == 0x7a008u) return gPadIrqCfg;
    if (off == 0x7a004u) return 1u; // ATTN high
    return 0u;
}
extern "C" void tqWrite(uintptr_t, uint32_t, uint32_t) {}
extern "C" void tqHid(int, int, int, int) {}
extern "C" void tqBbHit(void) { gBbHits++; }
extern "C" void tqLog(const char *fmt, ...) {
    char buf[1024];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    gLogs.emplace_back(buf);
}
static uint32_t mockIrqCfg(void) { return gPadIrqCfg; }
static void mockIrqMask(void) { gPadIrqCfg &= ~1u; }
static void mockIrqUnmask(void) { gPadIrqCfg |= 1u; }
static void mockIrqAck(void) {}
static bool mockIrqPrepare(void) { return true; }
extern "C" void sweet_log_flush_now(void) {}
extern "C" bool sweet_synaptics_tcm_is_active(void) { return false; }
extern "C" void sweet_synaptics_tcm_kick_startup(void) {}
extern "C" void flush_dcache(vm_offset_t, unsigned, int) {}

// ---- Stateful Mock SM8150 Hardware (QUPv3_2 + SE17 + GPII 1 + SMMU + S3618) ----
struct MockHw {
    uint32_t clockRef = 0;
    bool failClockAcquire = false;
    bool smmuCbBound = false;
    bool smmuSidGpiBound = false;
    bool smmuSidSeBound = false;
    uint32_t activeSmrs = 0;

    // TLMM
    struct tlmm_pin_config pinCfg[160] = {};
    bool pinHeld[160] = {};

    // MMIO register stores
    std::map<uint32_t, uint32_t> wrapRegs;
    std::map<uint32_t, uint32_t> seRegs;
    std::map<uint32_t, uint32_t> gpiiRegs;

    // GPII channel contexts (cleared by HW RESET!)
    uint32_t chState[2] = {0, 0};
    bool chCtxValid[2] = {false, false};
    uint32_t evState = 0;
    uint32_t resetChCmdCount = 0;
    uint32_t stopCmdOrder[16] = {};
    uint32_t stopCmdIdx = 0;
    uint32_t config0Seen = 0;
    uint32_t hwTxCount = 0;
    uint32_t hwRxCount = 0;

    // DMA memory
    uint8_t *evMem = nullptr;
    uint8_t *txMem = nullptr;
    uint8_t *rxMem = nullptr;
    uint8_t *dataMem = nullptr;
    uint32_t evHwIdx = 0;
    uint32_t txHwIdx = 0;
    uint32_t rxHwIdx = 0;
    uint64_t pendingRxIova = 0;
    uint32_t pendingRxLen = 0;
    uint64_t pendingRxTreIova = 0;
    bool     hasPendingRx = false;

    // Fault injection knobs
    bool injectNextNack = false;
    bool injectNextTimeoutWithStaleEv = false;
    uint32_t staleEvPosted = 0;

    // Stateful S3618 TouchComm v1 slave @ 0x20
    bool deepSleep = false;
    std::vector<uint8_t> reportCfg;
    std::deque<std::vector<uint8_t>> rxQueue;
    std::vector<uint8_t> cmdHistory;

    void init() {
        wrapRegs[kIOQcomQupWrapHwVerOff] = 0x10030000u;
        seRegs[kIOQcomGeniFwRevRoOff] = 0x00000303u;
        seRegs[kIOQcomGeniIfFifoDisableRoOff] = 1u;
        seRegs[kIOQcomGeniDmaModeEnOff] = 1u;
        seRegs[kIOQcomGeniGsiEventEnOff] = 0u;
        pinCfg[55] = { 0, TLMM_GPIO_PULL_NONE, TLMM_GPIO_DRIVE_2MA, 0, 0, 0, 0 };
        pinCfg[56] = { 0, TLMM_GPIO_PULL_NONE, TLMM_GPIO_DRIVE_2MA, 0, 0, 0, 0 };
        queueIdentify(0x10u); // unsolicited power-on report
    }

    static std::vector<uint8_t> makeTcmHdr(uint8_t code, uint16_t len) {
        return { 0xa5u, code, (uint8_t)(len & 0xffu), (uint8_t)(len >> 8) };
    }
    static std::vector<uint8_t> makeTcmBody(const std::vector<uint8_t> &pl) {
        std::vector<uint8_t> b;
        b.push_back(0xa5u);
        b.push_back(0x03u);
        b.insert(b.end(), pl.begin(), pl.end());
        b.push_back(0x5au);
        for (int i = 0; i < 4; ++i) b.push_back(0u);
        return b;
    }

    void queueIdentify(uint8_t code) {
        std::vector<uint8_t> pl(24, 0);
        pl[0] = 1u; // proto v1
        pl[1] = 1u; // app mode
        const char *part = "s3618-14.0.1";
        memcpy(&pl[2], part, strlen(part));
        uint32_t build = 3106505u;
        memcpy(&pl[18], &build, 4);
        uint16_t maxw = 1024u;
        memcpy(&pl[22], &maxw, 2);
        rxQueue.push_back(makeTcmHdr(code, (uint16_t)pl.size()));
        rxQueue.push_back(makeTcmBody(pl));
    }

    void queueAppInfo() {
        std::vector<uint8_t> pl(40, 0);
        // status=0 @ [2..3], config_size=128 @ [12..13], max_x=1079 @ [32..33], max_y=2339 @ [34..35], objects=10 @ [36..37]
        uint16_t cfgSz = 128; memcpy(&pl[12], &cfgSz, 2);
        uint16_t mx = 1079, my = 2339, objs = 10;
        memcpy(&pl[32], &mx, 2);
        memcpy(&pl[34], &my, 2);
        memcpy(&pl[36], &objs, 2);
        rxQueue.push_back(makeTcmHdr(0x01u, (uint16_t)pl.size()));
        rxQueue.push_back(makeTcmBody(pl));
    }

    void queueReportConfig() {
        // Minimal valid report config: object_index (0x06, 8 bits), x (0x08, 16), y (0x09, 16), end (0x01)
        std::vector<uint8_t> pl = {
            0x02u, 0x05u, 0x06u, 8u, 0x08u, 16u, 0x09u, 16u, 0x03u, 0x01u
        };
        rxQueue.push_back(makeTcmHdr(0x01u, (uint16_t)pl.size()));
        rxQueue.push_back(makeTcmBody(pl));
    }

    void handleSlaveWrite(const uint8_t *buf, uint32_t len) {
        assert(len >= 3u);
        uint8_t cmd = buf[0];
        cmdHistory.push_back(cmd);
        if (deepSleep && cmd != 0x2du) {
            rxQueue.push_back(makeTcmHdr(0x0bu, 0u)); // STATUS_NOT_EXECUTED_IN_DEEP_SLEEP
            return;
        }
        if (cmd == 0x02u) { // IDENTIFY
            rxQueue.clear();
            queueIdentify(0x01u);
        } else if (cmd == 0x20u) { // GET_APP_INFO
            queueAppInfo();
        } else if (cmd == 0x26u) { // SET_TOUCH_REPORT_CONFIG
            if (len > 3u) reportCfg.assign(buf + 3, buf + len);
            rxQueue.push_back(makeTcmHdr(0x01u, 0u));
        } else if (cmd == 0x25u) { // GET_TOUCH_REPORT_CONFIG
            rxQueue.push_back(makeTcmHdr(0x01u, (uint16_t)reportCfg.size()));
            rxQueue.push_back(makeTcmBody(reportCfg));
        } else if (cmd == 0x06u || cmd == 0x05u) { // DISABLE/ENABLE REPORT
            rxQueue.push_back(makeTcmHdr(0x01u, 0u));
        } else if (cmd == 0x2cu) { // ENTER_DEEP_SLEEP
            deepSleep = true;
            rxQueue.push_back(makeTcmHdr(0x01u, 0u));
        } else if (cmd == 0x2du) { // EXIT_DEEP_SLEEP
            deepSleep = false;
            rxQueue.push_back(makeTcmHdr(0x01u, 0u));
        } else {
            rxQueue.push_back(makeTcmHdr(0x01u, 0u));
        }
    }

    void handleSlaveRead(uint8_t *dst, uint32_t len) {
        memset(dst, 0, len);
        if (rxQueue.empty()) {
            // idle header [0xa5, 0x00, 0x00, 0x00]
            if (len >= 1) dst[0] = 0xa5u;
            return;
        }
        auto pkt = rxQueue.front();
        rxQueue.pop_front();
        uint32_t n = (len < pkt.size()) ? len : (uint32_t)pkt.size();
        memcpy(dst, pkt.data(), n);
    }

    void postEvent(uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
        assert(evMem != nullptr);
        IOQcomGpiTre *evRing = (IOQcomGpiTre *)evMem;
        evRing[evHwIdx].dword[0] = w0;
        evRing[evHwIdx].dword[1] = w1;
        evRing[evHwIdx].dword[2] = w2;
        evRing[evHwIdx].dword[3] = w3;
        evHwIdx = (evHwIdx + 1u) % kIOQcomGpi2EvRingElems;
        gpiiRegs[kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt4RpLo] =
            kIOQcomGpi2EvRingIova + evHwIdx * kIOQcomGpiElemBytes;
        gpiiRegs[kIOQcomGpiOffSrcIeobIrq] = 1u;
    }

    void processRxDoorbell(uint32_t wpLo) {
        assert(smmuCbBound && smmuSidGpiBound && smmuSidSeBound);
        assert(chState[1] == 2u && chCtxValid[1]);
        uint32_t wpIdx = (wpLo - kIOQcomGpi2RxRingIova) / kIOQcomGpiElemBytes;
        IOQcomGpiTre *rxRing = (IOQcomGpiTre *)rxMem;
        while (rxHwIdx != wpIdx) {
            const IOQcomGpiTre &t = rxRing[rxHwIdx];
            uint32_t type = (t.dword[3] >> 16) & 0xffu;
            assert(type == 0x10u);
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
            if (type == 0x22u) { // Config0
                config0Seen++;
            } else if (type == 0x20u) { // Go
                sawGo = true;
                op = (uint8_t)(t.dword[0] & 0xffu);
                addr = (uint8_t)((t.dword[0] >> 8) & 0xffu);
                goRxLen = t.dword[2] & 0xffffffu;
            } else if (type == 0x10u) { // DMA Write payload
                assert(sawGo && op == 1u && addr == 0x20u);
                uint32_t len = t.dword[2] & 0xffffffu;
                uint64_t iova = ((uint64_t)t.dword[1] << 32) | t.dword[0];
                assert(iova == kIOQcomGpi2DataIova);
                if (injectNextNack) {
                    injectNextNack = false;
                    postEvent(kIOQcomGeniI2cMGP1Nack, 0u, 0u, (0u << 24) | (kIOQcomGpiEvQupNotif << 16));
                    txHwIdx = (txHwIdx + 1u) % kIOQcomGpi2TxRingElems;
                    return;
                }
                if (injectNextTimeoutWithStaleEv) {
                    injectNextTimeoutWithStaleEv = false;
                    // Simulate HW timeout: do NOT post completion now; leave a
                    // delayed stale event in EV ring that must be drained on reset!
                    staleEvPosted++;
                    txHwIdx = (txHwIdx + 1u) % kIOQcomGpi2TxRingElems;
                    return;
                }
                handleSlaveWrite(dataMem, len);
                hwTxCount++;
                postEvent((uint32_t)lastTxTreIova, 0u, (2u << 24) | len,
                    (0u << 24) | (kIOQcomGpiEvXferComplete << 16));
            }
            txHwIdx = (txHwIdx + 1u) % kIOQcomGpi2TxRingElems;
        }

        if (sawGo && op == 2u) { // READ
            assert(addr == 0x20u && hasPendingRx && pendingRxIova == kIOQcomGpi2DataIova);
            assert(pendingRxLen == goRxLen);
            hasPendingRx = false;
            if (injectNextNack) {
                injectNextNack = false;
                postEvent(kIOQcomGeniI2cMGP1Nack, 0u, 0u, (0u << 24) | (kIOQcomGpiEvQupNotif << 16));
                return;
            }
            if (injectNextTimeoutWithStaleEv) {
                injectNextTimeoutWithStaleEv = false;
                staleEvPosted++;
                return;
            }
            handleSlaveRead(dataMem, goRxLen);
            hwRxCount++;
            postEvent((uint32_t)pendingRxTreIova, 0u, (2u << 24) | goRxLen,
                (1u << 24) | (kIOQcomGpiEvXferComplete << 16));
            postEvent((uint32_t)lastTxTreIova, 0u, (4u << 24) | 0u,
                (0u << 24) | (kIOQcomGpiEvXferComplete << 16));
        }
    }
};
static MockHw gHw;

// ---- Fake MMIO router ----
static constexpr uintptr_t kFakeWrapBase = 0x90010000ULL;
static constexpr uintptr_t kFakeSeBase   = 0x90020000ULL;
static constexpr uintptr_t kFakeGpiiBase = 0x90030000ULL;

uint32_t mockMmioRead32(vm_offset_t base, uint32_t off) {
    assert(gHw.clockRef > 0);
    if (base == kFakeWrapBase) return gHw.wrapRegs[off];
    if (base == kFakeSeBase)   return gHw.seRegs[off];
    if (base == kFakeGpiiBase) return gHw.gpiiRegs[off];
    assert(false);
    return 0;
}

void mockMmioWrite32(vm_offset_t base, uint32_t off, uint32_t val) {
    assert(gHw.clockRef > 0);
    if (base == kFakeSeBase) { gHw.seRegs[off] = val; return; }
    if (base == kFakeGpiiBase) {
        gHw.gpiiRegs[off] = val;
        if (off == kIOQcomGpiOffEvCmd) {
            uint32_t op = (val >> 24) & 0xffu;
            if (op == kIOQcomGpiHwOpAllocate) {
                gHw.evState = 1u;
                gHw.evHwIdx = 0u;
                gHw.gpiiRegs[kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt0Cfg] = (1u << 20);
                gHw.gpiiRegs[kIOQcomGpiOffEv0Cntxt + kIOQcomGpiOffCntxt4RpLo] = kIOQcomGpi2EvRingIova;
            } else if (op == kIOQcomGpiHwOpDealloc) {
                gHw.evState = 0u;
            }
            gHw.gpiiRegs[kIOQcomGpiOffSrcEvIrq] = 1u;
        } else if (off == kIOQcomGpiOffChCmd) {
            uint32_t op = (val >> 24) & 0xffu;
            uint32_t ch = val & 0xffu;
            assert(ch < 2u);
            if (op == kIOQcomGpiHwOpAllocate) {
                gHw.chState[ch] = 1u;
                gHw.chCtxValid[ch] = false;
            } else if (op == kIOQcomGpiHwOpStart) {
                assert(gHw.chCtxValid[ch]); // MUST have programmed CH_CNTXT before START!
                gHw.chState[ch] = 2u;
            } else if (op == kIOQcomGpiHwOpStop) {
                gHw.chState[ch] = 3u;
                if (gHw.stopCmdIdx < 16u) gHw.stopCmdOrder[gHw.stopCmdIdx++] = ch;
                // Simulate delayed stale event arriving on STOP after timeout!
                if (gHw.staleEvPosted > 0u && ch == 1u) {
                    gHw.staleEvPosted--;
                    gHw.postEvent(kIOQcomGeniI2cMGP1Nack, 0u, 0u,
                        (0u << 24) | (kIOQcomGpiEvQupNotif << 16));
                }
            } else if (op == kIOQcomGpiHwOpReset) {
                // Real GSI HW: CH_CMD_RESET clears channel context! Must reprogram before START!
                gHw.chState[ch] = 1u;
                gHw.chCtxValid[ch] = false;
                if (ch == 0u) gHw.txHwIdx = 0u;
                else { gHw.rxHwIdx = 0u; gHw.hasPendingRx = false; }
                gHw.resetChCmdCount++;
            } else if (op == kIOQcomGpiHwOpDealloc) {
                gHw.chState[ch] = 0u;
                gHw.chCtxValid[ch] = false;
            }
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
    if (pa == 0x00cc0000ULL) return kFakeWrapBase;
    if (pa == 0x00c80000ULL) return kFakeSeBase;
    if (pa == kIOQcomGpi2Gpii1Pa) return kFakeGpiiBase;
    return 0;
}
extern "C" void ml_io_unmap(vm_offset_t, vm_size_t) {}

// ---- Stubs for IOQcomQupClock, IOQcomSMMU, TLMMGPIOController ----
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
IOQcomQupClock *IOQcomQupClock::copyController(void) { if (!gClkCtrl) gClkCtrl = new IOQcomQupClock(); gClkCtrl->retain(); return gClkCtrl; }
IOReturn IOQcomQupClock::acquireClocks(uint32_t, const char *, IOQcomQup2ClkSnapshot *) {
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
IOQcomSMMU *IOQcomSMMU::copyController(void) { if (!gSmmuCtrl) gSmmuCtrl = new IOQcomSMMU(); gSmmuCtrl->retain(); return gSmmuCtrl; }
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
OSDefineMetaClassAndStructors(AGPIO, OSObject);
OSDefineMetaClassAndStructors(TLMMGPIOController, IOService);
bool TLMMGPIOController::start(IOService *) { return true; }
void TLMMGPIOController::stop(IOService *) {}
void TLMMGPIOController::free(void) { IOService::free(); }
TLMMGPIOController *TLMMGPIOController::getController(void) { return &gTlmmCtrl; }
TLMMGPIOController *TLMMGPIOController::copyController(void) { gTlmmCtrl.retain(); return &gTlmmCtrl; }
AGPIO *TLMMGPIOController::acquirePin(unsigned int pin, const char *owner) {
    if (pin >= 160u || gHw.pinHeld[pin]) return nullptr;
    gHw.pinHeld[pin] = true;
    AGPIO *h = new AGPIO();
    h->fController = this;
    h->fPin = pin;
    h->fOwner = owner;
    h->fValid = true;
    return h;
}
IOReturn AGPIO::getConfig(struct tlmm_pin_config *out) { *out = gHw.pinCfg[fPin]; return kIOReturnSuccess; }
IOReturn AGPIO::configure(unsigned int func, unsigned int pull, unsigned int drive, bool output, bool high) {
    gHw.pinCfg[fPin] = { func, pull, drive, output ? 1 : 0, high ? 1 : 0, 0, 0 };
    return kIOReturnSuccess;
}
void AGPIO::put(void) { assert(gHw.pinHeld[fPin]); gHw.pinHeld[fPin] = false; fValid = false; OSObject::release(); }
void AGPIO::free(void) { if (fValid) { gHw.pinHeld[fPin] = false; fValid = false; } OSObject::free(); }
void AGPIO::release(void) {}

// ---- Build ADT nubs + start real IOQcomGPIDMA, IOQcomQUPv3, IOQcomGeniI2C ----
static void setProp(IORegistryEntry *e, const char *k, OSObject *v) { e->setProperty(k, v); v->release(); }
static OSData *u32Data(uint32_t v) { return OSData::withBytes(&v, sizeof(v)); }
static OSData *regData(uint64_t pa, uint64_t sz) { uint64_t p[2] = { pa, sz }; return OSData::withBytes(p, sizeof(p)); }

int main() {
    gHw.init();
    IOService *rootDom = new IOService(); rootDom->init(); rootDom->setName("IOPMrootDomain");
    IOService::sRootDomain = rootDom;
    IOPlatformExpert *pe = new IOPlatformExpert(); pe->init();
    IOPlatformExpert::sPE = pe; IOService::sPlatform = pe;

    // Start real IOQcomGPIDMA
    IOService *dmaNub = new IOService(); dmaNub->init(); dmaNub->setName("gpi-dma2");
    IOQcomGPIDMA *dma = new IOQcomGPIDMA();
    assert(dma->init() && dma->start(dmaNub));

    // Build /arm-io/qupv3-2 + child se17-i2c ADT nodes
    IOService *wrapNub = new IOService(); wrapNub->init(); wrapNub->setName("qupv3-2");
    setProp(wrapNub, "compatible", OSData::withBytes("qcom,qupv3-geni-se", 19));
    setProp(wrapNub, "qcom,wrapper-id", u32Data(2u));
    setProp(wrapNub, "reg", regData(0x00cc0000ULL, 0x6000ULL));

    IORegistryEntry *se17Dt = new IORegistryEntry(); se17Dt->init(); se17Dt->setName("se17-i2c");
    setProp(se17Dt, "compatible", OSData::withBytes("qcom,i2c-geni", 14));
    setProp(se17Dt, "reg", regData(0x00c80000ULL, 0x4000ULL));
    setProp(se17Dt, "qcom,se-id", u32Data(0u));
    setProp(se17Dt, "clock-frequency", u32Data(400000u));
    setProp(se17Dt, "qcom,sda-gpio", u32Data(55u));
    setProp(se17Dt, "qcom,scl-gpio", u32Data(56u));
    setProp(se17Dt, "qcom,pin-func", u32Data(1u));
    setProp(se17Dt, "qcom,gpii", u32Data(1u));
    setProp(se17Dt, "qcom,dma-mode", OSData::withBytes("gpi", 4));
    wrapNub->addDtChild(se17Dt);

    IOQcomQUPv3 *wrap = new IOQcomQUPv3();
    assert(wrap->init() && wrap->start(wrapNub));
    assert(wrap->publishedChildCount() == 1u);

    IOQcomGeniSEDevice *seNub = new IOQcomGeniSEDevice();
    assert(seNub->initWithAdtNode(wrap, se17Dt));

    IOQcomGeniI2C *i2c = new IOQcomGeniI2C();
    assert(i2c->init() && i2c->start(seNub));

    // ---- T1: Default hardware GPI DMA I2C transport + full tcm_start() ----
    assert(sweet_geni_i2c_available(2u, 0u));
    assert(!sweet_geni_i2c_available(2u, 1u));
    assert(sweet_geni_i2c_open(2u, 0u) == 0);
    assert(gHw.clockRef == 2u && gHw.smmuCbBound && gHw.smmuSidGpiBound && gHw.smmuSidSeBound);

    q4FixtureInit(true, true);
    q4SetIrqCfgHook(mockIrqCfg);
    q4SetIrqMaskHook(mockIrqMask);
    q4SetIrqUnmaskHook(mockIrqUnmask);
    q4SetIrqAckHook(mockIrqAck);
    q4SetIrqPrepareHook(mockIrqPrepare);

    gBbHits = 0u;
    int rc = q4TcmStart();
    assert(rc == 0);
    assert(q4MaxX() == 1079u && q4MaxY() == 2339u);
    assert(gBbHits == 0u); // ZERO bit-bang hits!
    assert(gHw.hwTxCount >= 4u && gHw.hwRxCount >= 8u);
    assert(gHw.config0Seen == 1u); // Config0 sent once while session stays healthy

    // ---- T2: G4 NACK & Timeout with trailing stale EV -> lockstep recovery ----
    uint32_t prevResets = dma->resetCount();
    gHw.injectNextNack = true;
    const uint8_t idCmd[3] = { 0x02u, 0x00u, 0x00u };
    assert(q4Write(idCmd, 3u) == ENXIO);
    assert(dma->resetCount() == prevResets + 1u);
    assert(gHw.chState[0] == 2u && gHw.chState[1] == 2u);
    assert(gHw.chCtxValid[0] && gHw.chCtxValid[1]); // reprogrammed after RESET!

    // Very next write MUST re-send Config0 and succeed!
    uint32_t cfgBefore = gHw.config0Seen;
    assert(q4Write(idCmd, 3u) == 0);
    assert(gHw.config0Seen == cfgBefore + 1u);
    uint8_t hdr[4] = {};
    assert(q4Read(hdr, 4u) == 0);
    assert(hdr[0] == 0xa5u && hdr[1] == 0x01u);

    // Timeout + delayed stale EV arriving during STOP: MUST drain stale EV cleanly!
    gHw.rxQueue.clear();
    gHw.queueIdentify(0x01u);
    gHw.injectNextTimeoutWithStaleEv = true;
    assert(q4Read(hdr, 4u) == ETIMEDOUT);
    assert(dma->resetCount() == prevResets + 2u);
    assert(gHw.staleEvPosted == 0u); // stale event was posted during STOP
    assert(gHw.chCtxValid[0] && gHw.chCtxValid[1]);

    // If stale NACK EV was NOT drained, this next read would fail with ENXIO!
    assert(q4Read(hdr, 4u) == 0);
    assert(hdr[0] == 0xa5u && hdr[1] == 0x01u);

    // Explicit recoverBus() must reset fCfgSent so next write re-sends Config0
    cfgBefore = gHw.config0Seen;
    assert(sweet_geni_i2c_recover(2u, 0u) == 0);
    assert(q4Write(idCmd, 3u) == 0);
    assert(gHw.config0Seen == cfgBefore + 1u);

    IOQcomGeniI2cStats st;
    i2c->copyStats(&st);
    assert(st.nackCount == 1u && st.timeoutCount == 1u && st.recoveryCount >= 3u && st.sessionOpen);

    // ---- T3: 2x full L2-1 + G4 screen-off park & screen-on unpark cycles ----
    for (uint64_t cyc = 1; cyc <= 2; ++cyc) {
        uint64_t pauseTok = cyc * 2u - 1u;
        uint64_t resumeTok = cyc * 2u;

        // Screen off -> deep sleep (0x06 + 0x2c) over HW I2C -> park GPII/SMMU/clocks/pins
        q4SetFrame(pauseTok, SWEET_TOUCH_PAUSE_REQUESTED);
        assert(q4PanelStep() == 1u);
        assert((q4GetFrame() & 15u) == SWEET_TOUCH_QUIESCED);
        assert(q4DeepSleepActive() == 1u && gHw.deepSleep);
        assert(q4DeepSleepEnters() == cyc);
        assert(!q4HwActive());
        assert(q4Parks() == cyc);
        // Hardware must be 100% parked & silent while screen is off!
        assert(gHw.clockRef == 0u);
        assert(!gHw.smmuCbBound && !gHw.smmuSidGpiBound && !gHw.smmuSidSeBound && gHw.activeSmrs == 0u);
        assert(gHw.evState == 0u && gHw.chState[0] == 0u && gHw.chState[1] == 0u);
        assert(!gHw.pinHeld[55] && !gHw.pinHeld[56]);
        assert(gHw.pinCfg[55].func == 0u && gHw.pinCfg[56].func == 0u);

        // Screen on -> unpark HW I2C -> 0x2d exit deep sleep -> tcm_start()
        q4SetFrame(resumeTok, SWEET_TOUCH_RESUME_REQUESTED);
        assert(q4PanelStep() == 0u);
        assert((q4GetFrame() & 15u) == SWEET_TOUCH_RUNNING);
        assert(q4DeepSleepActive() == 0u && !gHw.deepSleep);
        assert(q4DeepSleepExits() == cyc);
        assert(q4HwActive());
        assert(q4Unparks() == cyc);
        assert(gHw.clockRef == 2u && gHw.smmuCbBound && gHw.smmuSidGpiBound && gHw.smmuSidSeBound);
        assert(gHw.pinHeld[55] && gHw.pinHeld[56] && gHw.pinCfg[55].func == 1u && gHw.pinCfg[56].func == 1u);
    }
    assert(gBbHits == 0u); // Still ZERO bit-bang hits across 2 full cycles!

    // ---- T4: Fail-closed when unpark openSession() fails on resume ----
    q4SetFrame(5u, SWEET_TOUCH_PAUSE_REQUESTED);
    assert(q4PanelStep() == 1u);
    assert(!q4HwActive() && gHw.clockRef == 0u);

    gHw.failClockAcquire = true;
    q4SetFrame(6u, SWEET_TOUCH_RESUME_REQUESTED);
    assert(q4PanelStep() == 2u); // fail-closed exit!
    assert((q4GetFrame() & 15u) == SWEET_TOUCH_FAILED);
    assert(!q4HwActive() && gHw.clockRef == 0u);
    assert(gBbHits == 0u); // ZERO silent fallback to bit-bang on resume!
    gHw.failClockAcquire = false;

    // ---- T5: sweettouchi2c=0 A/B fallback keeps bit-bang working ----
    q4FixtureInit(false, false);
    assert(!q4HwActive() && gHw.clockRef == 0u);
    (void)q4Write(idCmd, 3u);
    assert(gBbHits > 0u); // Bit-bang path ran cleanly when hw mode opted out
    assert(gHw.clockRef == 0u); // Never touched QUPv3_2 hardware

    // ---- T6: Console row budget <= 254 B ----
    assert(!gLogs.empty());
    for (const auto &line : gLogs) {
        assert(line.size() <= 254u);
    }

    i2c->stop(seNub); i2c->release();
    seNub->release();
    wrap->stop(wrapNub); wrap->release();
    dma->stop(dmaNub); dma->release();
    se17Dt->release();
    wrapNub->release();
    dmaNub->release();
    if (gClkCtrl) { gClkCtrl->release(); gClkCtrl = nullptr; }
    if (gSmmuCtrl) { gSmmuCtrl->release(); gSmmuCtrl = nullptr; }
    pe->release();
    rootDom->release();
    printf("PASS: Q4+G4 TouchComm hardware GENI I2C + GPI DMA recovery + L2-1 park/unpark (T1-T6)\n");
    return 0;
}
'''


def patch_mmio_cpp(src: str, fn_rd: str, fn_wr: str) -> str:
    src = re.sub(
        rf'static uint32_t\n{fn_rd}\(vm_offset_t base, uint32_t off\)\n\{{.*?\n\}}',
        f'extern uint32_t mockMmioRead32(vm_offset_t, uint32_t);\nstatic uint32_t\n{fn_rd}(vm_offset_t base, uint32_t off) {{ return mockMmioRead32(base, off); }}',
        src, count=1, flags=re.S
    )
    src = re.sub(
        rf'static void\n{fn_wr}\(vm_offset_t base, uint32_t off, uint32_t v\)\n\{{.*?\n\}}',
        f'extern void mockMmioWrite32(vm_offset_t, uint32_t, uint32_t);\nstatic void\n{fn_wr}(vm_offset_t base, uint32_t off, uint32_t v) {{ mockMmioWrite32(base, off, v); }}',
        src, count=1, flags=re.S
    )
    src = src.replace('__asm__ volatile("dsb osh" ::: "memory");', '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
    src = src.replace('__asm__ volatile("dmb oshld" ::: "memory");', '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
    src = src.replace('__asm__ volatile("dmb oshst" ::: "memory");', '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
    return src


def run_case(label: str, overrides: dict[str, str], expect_pass: bool):
    with tempfile.TemporaryDirectory(prefix='q4g4_') as td:
        td_path = Path(td)
        inc_dir = td_path / 'inc'
        for rel, content in STUBS.items():
            p = inc_dir / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(content)

        # Copy headers (real headers for SMMU/Clock/TLMM/IommuDomain + our TUs)
        arm_tmp = td_path / 'iokit/Kernel/arm'
        arm_tmp.mkdir(parents=True, exist_ok=True)
        for h in (
            'IOQcomQUPv3.h', 'IOQcomGeniI2C.h', 'IOQcomGPIDMA.h', 'IOQcomGpiRing.h',
            'IOQcomIommuDomain.h', 'IOQcomSMMU.h', 'IOQcomQupClock.h', 'TLMMGPIOController.h',
        ):
            (arm_tmp / h).write_text((arm_dir / h).read_text())

        # Also place bsd/dev/sweet_log_level.h and sweet_touch_panel.h relative to td_path
        (td_path / 'bsd/dev').mkdir(parents=True, exist_ok=True)
        (td_path / 'bsd/dev/sweet_log_level.h').write_text(STUBS['bsd/dev/sweet_log_level.h'])
        (td_path / 'bsd/dev/sweet_touch_panel.h').write_text(panel_h_path.read_text())

        # Prepare patched real C++ TUs
        qup_cpp = overrides.get('IOQcomQUPv3.cpp', (arm_dir / 'IOQcomQUPv3.cpp').read_text())
        i2c_cpp = overrides.get('IOQcomGeniI2C.cpp', (arm_dir / 'IOQcomGeniI2C.cpp').read_text())
        gpi_cpp = overrides.get('IOQcomGPIDMA.cpp', (arm_dir / 'IOQcomGPIDMA.cpp').read_text())
        ring_cpp = (arm_dir / 'IOQcomGpiRing.cpp').read_text()
        dom_cpp = (arm_dir / 'IOQcomIommuDomain.cpp').read_text()
        tcm_c = overrides.get('sweet_touch_tcm.c', tcm_src)

        qup_cpp = patch_mmio_cpp(qup_cpp, 'qupWrapRead32', 'qupWrapWrite32')
        gpi_cpp = patch_mmio_cpp(gpi_cpp, 'gpiRead32', 'gpiWrite32')

        (arm_tmp / 'IOQcomQUPv3.cpp').write_text(qup_cpp)
        (arm_tmp / 'IOQcomGeniI2C.cpp').write_text(i2c_cpp)
        (arm_tmp / 'IOQcomGPIDMA.cpp').write_text(gpi_cpp)
        (arm_tmp / 'IOQcomGpiRing.cpp').write_text(ring_cpp)
        (arm_tmp / 'IOQcomIommuDomain.cpp').write_text(dom_cpp)
        (td_path / 'worker.c').write_text(build_c_worker(tcm_c))
        (td_path / 'harness.cpp').write_text(HARNESS_CPP)

        # Compile C worker with clang + ASan/UBSan
        c_obj = td_path / 'worker.o'
        r = subprocess.run([
            'clang', '-std=gnu11', '-O1', '-g', '-fsanitize=address,undefined',
            '-fno-omit-frame-pointer', '-Wall', '-Wextra', '-Wno-unused-function',
            '-Wno-unused-parameter', '-c', str(td_path / 'worker.c'), '-o', str(c_obj)
        ], capture_output=True, text=True)
        if r.returncode != 0:
            sys.exit(f'C compile failed ({label}):\n{r.stderr}')

        # Compile C++ TUs + link
        exe = td_path / 'test_q4g4'
        r = subprocess.run([
            'clang++', '-std=gnu++17', '-O1', '-g', '-fsanitize=address,undefined',
            '-fno-omit-frame-pointer', '-DARM64_BOARD_CONFIG_MH2LM=1',
            '-I', str(inc_dir), '-I', str(arm_tmp), '-I', str(td_path),
            '-Wall', '-Wextra', '-Wno-unused-parameter',
            str(arm_tmp / 'IOQcomIommuDomain.cpp'),
            str(arm_tmp / 'IOQcomGpiRing.cpp'),
            str(arm_tmp / 'IOQcomGPIDMA.cpp'),
            str(arm_tmp / 'IOQcomQUPv3.cpp'),
            str(arm_tmp / 'IOQcomGeniI2C.cpp'),
            str(td_path / 'harness.cpp'),
            str(c_obj),
            '-o', str(exe)
        ], capture_output=True, text=True)
        if r.returncode != 0:
            sys.exit(f'C++ compile failed ({label}):\n{r.stderr}')

        run = subprocess.run([str(exe)], capture_output=True, text=True)
        if expect_pass:
            if run.returncode != 0:
                sys.exit(f'FAIL ({label}, rc={run.returncode}):\n{run.stdout}\n{run.stderr}')
            print(run.stdout.strip())
        else:
            if run.returncode == 0:
                sys.exit(f'SURVIVED mutation {label}!')
            print(f'KILLED mutation: {label} (rc={run.returncode})')


run_case('baseline-T1-T6', {}, expect_pass=True)

gpi_orig = (arm_dir / 'IOQcomGPIDMA.cpp').read_text()
i2c_orig = (arm_dir / 'IOQcomGeniI2C.cpp').read_text()

mutations = [
    ('M1_skip_reprogram_ctx_on_reset', 'IOQcomGPIDMA.cpp', gpi_orig,
     'programChannelContextLocked(ch);\n\t\t}', '/* mutated */\n\t\t}'),
    ('M2_skip_stale_ev_drain_on_reset', 'IOQcomGPIDMA.cpp', gpi_orig,
     'drainStaleEventsLocked();', '/* mutated */'),
    ('M3_skip_park_on_quiesce', 'sweet_touch_tcm.c', tcm_src,
     'sweet_geni_i2c_close(TS_GENI_WRAP_ID,TS_GENI_SE_ID,&clk_rest,&pin_rest);', '/* mutated */'),
    ('M4_skip_unpark_on_resume', 'sweet_touch_tcm.c', tcm_src,
     'int orc=sweet_geni_i2c_open(TS_GENI_WRAP_ID,TS_GENI_SE_ID);', 'int orc=0; /* mutated */'),
    ('M5_skip_hw_route_in_read', 'sweet_touch_tcm.c', tcm_src,
     'int hw_err = sweet_geni_i2c_read(', 'if (0) { int hw_err = sweet_geni_i2c_read('),
    ('M6_keep_cfg_sent_after_recovery', 'IOQcomGeniI2C.cpp', i2c_orig,
     'IOReturn rc = fDma->resetChannels();\n\tfRecoveryCount++;\n\tfCfgSent = false;',
     'IOReturn rc = fDma->resetChannels();\n\tfRecoveryCount++;'),
]

for name, fname, orig, old, new in mutations:
    assert old in orig, f'mutation target missing for {name}'
    if name == 'M5_skip_hw_route_in_read':
        # Cleanly disable hw read branch in ts_i2c_read without syntax error
        mut = orig.replace(
            'if (ts_hw_i2c_active) {\n\t\tint hw_err = sweet_geni_i2c_read(',
            'if (0 && ts_hw_i2c_active) {\n\t\tint hw_err = sweet_geni_i2c_read(',
            1
        )
        assert mut != orig
    else:
        mut = orig.replace(old, new, 1)
    run_case(name, {fname: mut}, expect_pass=False)

print('ALL Q4+G4 TouchComm GENI I2C + GPI DMA tests + 6/6 mutations PASSED')
