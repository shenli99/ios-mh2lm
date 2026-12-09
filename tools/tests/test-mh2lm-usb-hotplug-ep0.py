#!/usr/bin/env python3
"""Host ASan/UBSan + mutation tests for 0230 SM8150 DWC3 hot-replug recovery
in dxb/xnu/bsd/dev/sweet_usb.c:
  - Per-endpoint XferRscIdx capture and DEPCMD_ENDTRANSFER (CMDIOC + ForceRM + 100us)
  - EP0 reset/disconnect recovery (SNPS §8.1.2 / SM8150 dwc3_gadget_reset_interrupt):
      * Already in EP0_SETUP with active TRB -> no spurious STARTTRANSFER (0 status 1)
      * Interrupted in EP0_DATA / EP0_STATUS -> ENDTRANSFER + SETSTALL + re-arm SETUP
      * EP0 OUT rsc==0 still issues ENDTRANSFER (SM8150 ep0.c:1254)
  - Data endpoints (EP_RX/EP_TX/EP_INT) stopped + DALEPENA masked to 0x3 on
    disconnect, bus reset, and SET_CONFIGURATION(0)
  - Full second-plug-in re-enumeration after interrupted GET_DESCRIPTOR

Usage: test-mh2lm-usb-hotplug-ep0.py EXTRACTED_XNU
"""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit(__doc__)

xnu = Path(sys.argv[1]).resolve()
usb_c_path = xnu / 'bsd/dev/sweet_usb.c'
usb_c = usb_c_path.read_text()

# ---- Static architectural invariants ----
for needle in (
    'DEPCMD_ENDTRANSFER',
    'DEPCMD_HIPRI_FORCERM',
    'DEPCMD_CMDIOC',
    'DEPCMD_GET_RSC_IDX',
    'ud_end_transfer(',
    'ud_stop_data_eps(',
    'ud_ep0_reset_to_setup(',
):
    assert needle in usb_c, f'missing expected symbol in sweet_usb.c: {needle}'
print('PASS: static 0230 DWC3 hot-replug & ENDTRANSFER invariants')

STUBS = {
    'pexpert/arm64/sweet_dev.h': r'''
#pragma once
#define SWEET_DEV_USB 1
#define SWEET_DEV_USB_QSCRATCH_PA 0x0a6f8800u
#define SWEET_DEV_USB_GCC_PA      0x00100000u
#define SWEET_DEV_USB_GDSCR       0x0f004u
#define SWEET_DEV_USB_CBCR_MASTER 0x0f010u
#define SWEET_DEV_USB_CBCR_SLEEP  0x0f014u
#define SWEET_DEV_USB_CBCR_UTMI   0x0f018u
#define SWEET_DEV_USB_CBCR_CFGNOC 0x0f01cu
#define SWEET_DEV_USB_CBCR_AGGRE  0x0f020u
#define SWEET_DEV_USB_CBCR_AUX_NAME "aux"
#define SWEET_DEV_USB_CBCR_AUX    0x0f024u
#define SWEET_DEV_USB_CBCR_CLKREF 0x0f028u
#define SWEET_DEV_USB_DWC3_PA     0x0a600000u
#define SWEET_DEV_USB_QUSB2_PA    0x088e2000u
#define SWEET_DEV_MARK_PA         0u
#define SWEET_DEV_USB_VBUS_DEFAULT 1
''',
    'sys/param.h': r'''
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
typedef uint64_t addr64_t;
typedef uint32_t ppnum_t;
typedef int kern_return_t;
typedef void *thread_t;
typedef void *pmap_t;
typedef int wait_result_t;
#define KERN_SUCCESS 0
#define THREAD_UNINT 0
#define THREAD_AWAKENED 0
#define THREAD_CONTINUE_NULL ((void(*)(void*, wait_result_t))0)
#define PAGE_MASK 0x3fffu
#define KMA_DATA 1
#define KMA_ZERO 2
#define KMA_PERMANENT 4
#define VM_KERN_MEMORY_IOKIT 0
#define TRUE 1
#define FALSE 0
#define __unused __attribute__((unused))
#define bzero(p, n) memset((p), 0, (n))
extern void *kernel_map;
extern pmap_t kernel_pmap;
static inline uint64_t ptoa_64(ppnum_t p) { return (uint64_t)p << 14; }
''',
    'sys/systm.h': r'''
#pragma once
#include <stdio.h>
#include <stdarg.h>
extern void test_log(const char *fmt, ...);
#define printf test_log
''',
    'kern/clock.h': '#pragma once\n#include <stdint.h>\n#define NSEC_PER_MSEC 1000000ULL\nstatic inline void clock_interval_to_deadline(uint32_t i, uint32_t s, uint64_t *d) { *d = (uint64_t)i * s; }\n',
    'kern/thread.h': '#pragma once\nstatic inline thread_t current_thread(void) { return (thread_t)1; }\nstatic inline kern_return_t kernel_thread_start(void (*f)(void*, wait_result_t), void *a, thread_t *t) { (void)f; (void)a; *t = (thread_t)1; return 0; }\nstatic inline void thread_deallocate(thread_t t) { (void)t; }\n',
    'kern/sched_prim.h': '#pragma once\nstatic inline int assert_wait(void *e, int i) { (void)e; (void)i; return 0; }\nstatic inline int assert_wait_deadline(void *e, int i, uint64_t d) { (void)e; (void)i; (void)d; return 0; }\nstatic inline void clear_wait(thread_t t, int r) { (void)t; (void)r; }\nstatic inline void thread_block(void (*c)(void*, wait_result_t)) { (void)c; }\nstatic inline void thread_wakeup(void *e) { (void)e; }\n',
    'machine/machine_routines.h': '#pragma once\nextern void test_delay(unsigned us);\n#define delay test_delay\n',
    'arm/caches_internal.h': '#pragma once\nstatic inline void flush_dcache64(addr64_t a, unsigned n, int phys) { (void)a;(void)n;(void)phys; }\nstatic inline void CleanPoC_DcacheRegion(vm_offset_t a, size_t n) { (void)a; (void)n; }\nstatic inline void InvalidatePoC_DcacheRegion(vm_offset_t a, size_t n) { (void)a; (void)n; }\n',
    'vm/pmap.h': '#pragma once\n',
    'vm/vm_kern.h': '#pragma once\nstatic inline kern_return_t kmem_alloc_contig(void *m, vm_offset_t *a, vm_size_t s, vm_offset_t mask, ppnum_t lo, ppnum_t hi, int f, int t) { (void)m;(void)a;(void)s;(void)mask;(void)lo;(void)hi;(void)f;(void)t; return 0; }\n',
    'pexpert/pexpert.h': '#pragma once\nstatic inline int PE_parse_boot_argn(const char *n, void *p, int l) { (void)n;(void)p;(void)l; return 0; }\n',
}

HARNESS = r'''
#include <assert.h>
#include <sys/param.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

void *kernel_map = (void *)1;
pmap_t kernel_pmap = (pmap_t)1;

static uint8_t gDmaBuf[0x4000];
static uint32_t gQscratch[0x40];
static uint32_t gDelayTotalUs = 0;
static unsigned gWarnStatus1 = 0;
static unsigned gEndXferCount[8];
static unsigned gSetStallCount = 0;
static unsigned gStartXferCount[8];
static unsigned gLastLinkState = 99;
static int gLastConfigured = -1;
static uint32_t gLastMaxMa = 0;
static unsigned gLogRows = 0;
static uint32_t gGusb2PhyCfg = 0x102540u; /* exact 0230 SM8150 value: SUSPHY(bit6) + ENBLSLPM(bit8) */
static uint32_t gPhySaved = 0;
static unsigned gPhyDepth = 0;
static unsigned gPhyBeginCalls = 0;
static unsigned gPhyEndCalls = 0;

/* Faithful SM8150 DWC3 hardware model */
static struct {
    uint32_t dcfg;
    uint32_t dctl;
    uint32_t dsts;
    uint32_t dalepena;
    uint32_t par0[8];
    uint32_t par1[8];
    uint32_t par2[8];
    uint32_t depcmd[8];
    bool     hw_active[8];
    uint8_t  hw_rsc[8];
    bool     hw_stall[8];
    bool     end_had_forcerm[8];
    bool     end_had_cmdioc[8];
    bool     end_rsc_matched[8];
} gDwc;

void test_delay(unsigned us) { gDelayTotalUs += us; }

void test_log(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    assert(n >= 0 && n <= 254);
    gLogRows++;
    if (strstr(buf, "status 1") != NULL) {
        gWarnStatus1++;
    }
}

void sweet_dwc3_notify_gadget(int running, uint32_t dsts) { (void)running; (void)dsts; }
void sweet_dwc3_notify_link(uint32_t link_state, uint32_t dsts) { gLastLinkState = link_state; (void)dsts; }
void sweet_dwc3_notify_config(int configured, uint32_t max_ma, uint32_t dsts) {
    gLastConfigured = configured;
    gLastMaxMa = max_ma;
    (void)dsts;
}
void sweet_dwc3_set_vbus_hook(void (*hook)(int)) { (void)hook; }
void sweet_dwc3_epcmd_phy_begin(void) {
    gPhyBeginCalls++;
    if (gPhyDepth == 0u) {
        gPhySaved = gGusb2PhyCfg & ((1u << 6) | (1u << 8));
        gGusb2PhyCfg &= ~((1u << 6) | (1u << 8));
    }
    gPhyDepth++;
}
void sweet_dwc3_epcmd_phy_end(void) {
    gPhyEndCalls++;
    assert(gPhyDepth > 0u);
    if (--gPhyDepth == 0u) {
        gGusb2PhyCfg |= gPhySaved;
        gPhySaved = 0u;
    }
}
vm_offset_t ml_io_map(vm_offset_t pa, vm_size_t sz) { (void)pa; (void)sz; return 0; }
kern_return_t thread_terminate(thread_t t) { (void)t; return 0; }
ppnum_t pmap_find_phys(pmap_t p, addr64_t va) { (void)p; (void)va; return 1; }
uint32_t sweet_log_copy(uint64_t *pos, char *out, uint32_t max) { (void)pos; (void)out; (void)max; return 0; }
uint64_t sweet_log_position(void) { return 0; }

/* Intercept dwc_rd / dwc_wr cleanly by overriding after rewriting source */
static uint32_t mock_dwc_rd(uint32_t off) {
    if (off == 0xc700) return gDwc.dcfg;
    if (off == 0xc704) return gDwc.dctl;
    if (off == 0xc70c) return gDwc.dsts;
    if (off == 0xc720) return gDwc.dalepena;
    if (off >= 0xc800 && off < 0xc880) {
        unsigned ep = (off - 0xc800) / 0x10;
        unsigned r  = (off - 0xc800) % 0x10;
        if (ep < 8) {
            if (r == 0x0) return gDwc.par2[ep];
            if (r == 0x4) return gDwc.par1[ep];
            if (r == 0x8) return gDwc.par0[ep];
            if (r == 0xc) return gDwc.depcmd[ep];
        }
    }
    return 0;
}

static void mock_dwc_wr(uint32_t off, uint32_t val) {
    if (off == 0xc700) { gDwc.dcfg = val; return; }
    if (off == 0xc704) { gDwc.dctl = val; return; }
    if (off == 0xc720) { gDwc.dalepena = val; return; }
    if (off >= 0xc800 && off < 0xc880) {
        unsigned ep = (off - 0xc800) / 0x10;
        unsigned r  = (off - 0xc800) % 0x10;
        if (ep < 8) {
            if (r == 0x0) { gDwc.par2[ep] = val; return; }
            if (r == 0x4) { gDwc.par1[ep] = val; return; }
            if (r == 0x8) { gDwc.par0[ep] = val; return; }
            if (r == 0xc) {
                /* Faithful SM8150 DWC_usb31 §3.2.2 erratum: issuing any DEPCMD while
                 * GUSB2PHYCFG.SUSPHY (bit 6) or ENBLSLPM (bit 8) is set hangs CMDACT=1! */
                if ((gGusb2PhyCfg & ((1u << 6) | (1u << 8))) != 0u) {
                    gDwc.depcmd[ep] = val | (1u << 10); /* CMDACT stuck -> timeout! */
                    return;
                }
                uint32_t op = val & 0xfu;
                uint32_t status = 0;
                uint32_t out_rsc = 0;
                if (op == 6u) { /* STARTTRANSFER */
                    gStartXferCount[ep]++;
                    if (gDwc.hw_active[ep]) {
                        status = 1u; /* No Resource! */
                    } else {
                        gDwc.hw_active[ep] = true;
                        /* Real SM8150: EP0 OUT uses rsc=0, other EPs use non-zero rsc */
                        gDwc.hw_rsc[ep] = (ep == 0u) ? 0u : (uint8_t)(ep + 1u);
                        out_rsc = gDwc.hw_rsc[ep];
                    }
                } else if (op == 8u) { /* ENDTRANSFER */
                    gEndXferCount[ep]++;
                    uint32_t rsc = (val >> 16) & 0x7fu;
                    gDwc.end_had_forcerm[ep] = ((val & (1u << 11)) != 0u);
                    gDwc.end_had_cmdioc[ep]  = ((val & (1u << 8)) != 0u);
                    gDwc.end_rsc_matched[ep] = (gDwc.hw_active[ep] && rsc == gDwc.hw_rsc[ep]);
                    if (!gDwc.hw_active[ep] || rsc != gDwc.hw_rsc[ep]) {
                        status = 1u;
                    } else {
                        gDwc.hw_active[ep] = false;
                        gDwc.hw_rsc[ep] = 0;
                    }
                } else if (op == 4u) { /* SETSTALL */
                    gSetStallCount++;
                    gDwc.hw_stall[ep] = true;
                } else if (op == 9u && ((val >> 16) == 2u)) { /* DEPSTARTCFG(2) */
                    /* Re-configuring data endpoints while they are still enabled/active fails */
                    if ((gDwc.dalepena & ~0x3u) != 0u ||
                        gDwc.hw_active[2] || gDwc.hw_active[3] || gDwc.hw_active[5]) {
                        status = 1u;
                    }
                }
                gDwc.depcmd[ep] = (out_rsc << 16) | (status << 12) | op; /* CMDACT cleared */
            }
        }
    }
}

#include "sweet_usb_under_test.inc"

static uint32_t dev_evt(uint32_t type) { return 1u | (type << 8); }
static uint32_t ep_evt(unsigned ep, unsigned type, unsigned status) {
    return (ep << 1) | (type << 6) | (status << 12);
}

/* Simulate host sending a SETUP packet: FAILS if EP1 still has a leaked active transfer
 * OR if EP0 has no active SETUP TRB (faithful to SM8150 DWC3 hardware!). */
static void host_send_setup(const uint8_t pkt[8]) {
    assert(gDwc.hw_active[0]);
    assert(!gDwc.hw_active[1]); /* DWC3 blocks EP0 SETUP while EP1 is wedged! */
    memcpy((void *)(ud.dma + UD_SETUP), pkt, 8);
    gDwc.hw_active[0] = false;
    ud_event(ep_evt(0, 1, 0)); /* XferComplete on EP0 */
}

static void host_complete_control_in(void) {
    assert(gDwc.hw_active[1]);
    gDwc.hw_active[1] = false;
    ud_event(ep_evt(1, 1, 0)); /* DATA XferComplete on EP1 */
    ud_event(ep_evt(0, 3, 2)); /* XferNotReady CONTROL_STATUS on EP0 */
    assert(gDwc.hw_active[0]);
    gDwc.hw_active[0] = false;
    ud_event(ep_evt(0, 1, 0)); /* STATUS XferComplete on EP0 -> re-arms SETUP */
    assert(gDwc.hw_active[0]);
}

static void host_complete_control_nodata(void) {
    ud_event(ep_evt(1, 3, 2)); /* XferNotReady CONTROL_STATUS on EP1 */
    assert(gDwc.hw_active[1]);
    gDwc.hw_active[1] = false;
    ud_event(ep_evt(1, 1, 0)); /* STATUS XferComplete on EP1 -> re-arms SETUP */
    assert(gDwc.hw_active[0]);
}

static void reset_test_env(void) {
    memset(&ud, 0, sizeof(ud));
    memset(&gDwc, 0, sizeof(gDwc));
    memset(gDmaBuf, 0, sizeof(gDmaBuf));
    memset(gQscratch, 0, sizeof(gQscratch));
    memset(gEndXferCount, 0, sizeof(gEndXferCount));
    memset(gStartXferCount, 0, sizeof(gStartXferCount));
    gDelayTotalUs = 0;
    gWarnStatus1 = 0;
    gSetStallCount = 0;
    gLastLinkState = 99;
    gLastConfigured = -1;
    gLastMaxMa = 0;
    gGusb2PhyCfg = 0x102540u;
    gPhySaved = 0u;
    gPhyDepth = 0u;
    gPhyBeginCalls = 0u;
    gPhyEndCalls = 0u;
    ud_tx_lock = 0;

    ud.dma = (vm_offset_t)gDmaBuf;
    ud.dma_pa = 0xc5c48000ULL;
    ud.qs = (vm_offset_t)gQscratch;
    ud.vbus_mode = 1;
    ud.vbus_sync_en = 1;
    gQscratch[QSCRATCH_HS_PHY_CTRL / 4] = UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL;
    gDwc.dalepena = 0x3u;
    gDwc.dsts = 0x20000u; /* HS speed=0 */
    ud_start_setup();
    assert(gDwc.hw_active[0] && ud.ep_active[0] && ud.state == EP0_SETUP);
}

int main(void) {
    const uint8_t get_dev_desc[8] = { 0x80, 0x06, 0x00, 0x01, 0x00, 0x00, 0x40, 0x00 };
    const uint8_t set_addr_5[8]   = { 0x00, 0x05, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00 };
    const uint8_t set_cfg_1[8]    = { 0x00, 0x09, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00 };
    const uint8_t set_cfg_0[8]    = { 0x00, 0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };

    /* T1: Initial boot enumeration -> ZERO ep0 cmd 0x6 status 1 warnings! */
    reset_test_env();
    unsigned startsBefore = gStartXferCount[0];
    ud_event(dev_evt(1)); /* bus reset while already in EP0_SETUP */
    assert(gStartXferCount[0] == startsBefore); /* must NOT re-issue STARTTRANSFER */
    assert(gWarnStatus1 == 0);
    ud_event(dev_evt(2)); /* connect done */
    host_send_setup(get_dev_desc);
    host_complete_control_in();
    ud_event(dev_evt(1)); /* second bus reset (normal Windows enum) */
    assert(gWarnStatus1 == 0);
    ud_event(dev_evt(2));
    host_send_setup(set_addr_5);
    host_complete_control_nodata();
    assert(((gDwc.dcfg >> 3) & 0x7fu) == 5u);
    host_send_setup(set_cfg_1);
    host_complete_control_nodata();
    assert(ud.configured && gLastConfigured == 1 && gLastMaxMa == 500u);
    assert(gDwc.dalepena == (0x3u | (1u << EP_RX) | (1u << EP_TX) | (1u << EP_INT)));
    assert(gDwc.hw_active[EP_RX] && gDwc.hw_active[EP_INT]);

    /* Simulate console log thread having an active TX transfer on EP_TX */
    assert(ud_start_trb(EP_TX, UD_TRB_TX, UD_TX, 128, TRBCTL_NORMAL) == 0);
    ud.tx_busy = true;
    assert(gDwc.hw_active[EP_TX]);

    /* T2: Unplug cable -> VBUS drop + disconnect cleanly stops all 3 data EPs & masks DALEPENA */
    ud_vbus_session(0);
    assert((gQscratch[QSCRATCH_HS_PHY_CTRL / 4] & UTMI_OTG_VBUS_VALID) == 0u);
    assert(!ud.configured);
    ud_event(dev_evt(0)); /* disconnect */
    assert(!gDwc.hw_active[EP_RX] && !gDwc.hw_active[EP_TX] && !gDwc.hw_active[EP_INT]);
    assert(gEndXferCount[EP_RX] == 1 && gDwc.end_had_forcerm[EP_RX] && gDwc.end_had_cmdioc[EP_RX] && gDwc.end_rsc_matched[EP_RX]);
    assert(gEndXferCount[EP_TX] == 1 && gDwc.end_had_forcerm[EP_TX] && gDwc.end_had_cmdioc[EP_TX] && gDwc.end_rsc_matched[EP_TX]);
    assert(gEndXferCount[EP_INT] == 1 && gDwc.end_had_forcerm[EP_INT] && gDwc.end_had_cmdioc[EP_INT] && gDwc.end_rsc_matched[EP_INT]);
    assert(gDwc.dalepena == 0x3u);
    assert(!ud.tx_busy && gLastLinkState == 0u);
    assert(gDwc.hw_active[0] && ud.state == EP0_SETUP);
    assert(gDelayTotalUs >= 300u);

    /* T3: EXACT 0227/0228/0229 hot-replug scenario:
     * Replug -> bus reset #1 -> GET_DESCRIPTOR interrupted mid-EP0_DATA (APSD!) ->
     * bus reset #2 recovers EP1 via ENDTRANSFER + SETSTALL + SETUP ->
     * second enumeration reaches configured(1) & 500 mA with ZERO warnings! */
    ud_vbus_session(1);
    assert((gQscratch[QSCRATCH_HS_PHY_CTRL / 4] & UTMI_OTG_VBUS_VALID) != 0u);
    ud_event(dev_evt(1)); /* bus reset #1 */
    ud_event(dev_evt(2)); /* connect done */
    host_send_setup(get_dev_desc);
    /* Now EP1 is active in EP0_DATA — APSD interrupts before EP1 completes! */
    assert(ud.state == EP0_DATA && gDwc.hw_active[1] && !gDwc.hw_active[0]);
    unsigned stallsBefore = gSetStallCount;
    ud_event(dev_evt(1)); /* bus reset #2 */
    assert(gEndXferCount[1] == 1 && gDwc.end_rsc_matched[1] && gDwc.end_had_cmdioc[1]);
    assert(!gDwc.hw_active[1]); /* EP1 cleanly ended! */
    assert(gSetStallCount == stallsBefore + 1); /* SETSTALL issued on EP0! */
    assert(gDwc.hw_active[0] && ud.state == EP0_SETUP); /* EP0 re-armed! */
    ud_event(dev_evt(2)); /* connect done */
    /* Host retries GET_DESCRIPTOR, SET_ADDRESS, SET_CONFIGURATION(1) -> ALL SUCCEED! */
    host_send_setup(get_dev_desc);
    host_complete_control_in();
    host_send_setup(set_addr_5);
    host_complete_control_nodata();
    host_send_setup(set_cfg_1);
    host_complete_control_nodata();
    assert(ud.configured && gLastConfigured == 1 && gLastMaxMa == 500u);
    assert(gDwc.dalepena == (0x3u | (1u << EP_RX) | (1u << EP_TX) | (1u << EP_INT)));
    assert(gWarnStatus1 == 0);

    /* T4: Interrupted EP0_STATUS on EP0 OUT (rsc == 0!) during disconnect */
    host_send_setup(get_dev_desc);
    gDwc.hw_active[1] = false;
    ud_event(ep_evt(1, 1, 0)); /* DATA done -> EP0_WAIT_STATUS3 */
    ud_event(ep_evt(0, 3, 2)); /* STATUS started on EP0 OUT with rsc=0! */
    assert(ud.state == EP0_STATUS && gDwc.hw_active[0] && ud.ep_rsc[0] == 0);
    unsigned ep0EndsBefore = gEndXferCount[0];
    ud_event(dev_evt(0)); /* cable yanked mid-STATUS on EP0 OUT */
    assert(gEndXferCount[0] == ep0EndsBefore + 1 && gDwc.end_rsc_matched[0]);
    assert(gDwc.hw_active[0] && ud.state == EP0_SETUP && !ud.configured);
    assert(gWarnStatus1 == 0);

    /* T5: Wrong-direction XferNotReady(CONTROL_DATA) during EP0_DATA recovers cleanly */
    host_send_setup(get_dev_desc);
    assert(ud.state == EP0_DATA && ud.data_in && gDwc.hw_active[1]);
    unsigned ep1EndsBefore = gEndXferCount[1];
    ud_event(ep_evt(0, 3, 1)); /* wrong direction (OUT=0 while expecting IN=1) */
    assert(gEndXferCount[1] == ep1EndsBefore + 1 && !gDwc.hw_active[1]);
    assert(gDwc.hw_active[0] && ud.state == EP0_SETUP);
    assert(gWarnStatus1 == 0);

    /* T6: SET_CONFIGURATION(0) cleanly stops data EPs and masks DALEPENA */
    host_send_setup(set_cfg_1);
    host_complete_control_nodata();
    assert(ud.configured && gDwc.hw_active[EP_RX]);
    host_send_setup(set_cfg_0);
    host_complete_control_nodata();
    assert(!ud.configured && !gDwc.hw_active[EP_RX] && gDwc.dalepena == 0x3u);
    assert(gWarnStatus1 == 0);
    assert(gPhyDepth == 0u && gPhyBeginCalls > 0u && gPhyBeginCalls == gPhyEndCalls);
    assert(gGusb2PhyCfg == 0x102540u); /* SUSPHY + ENBLSLPM restored after every DEPCMD */

    fprintf(stdout, "PASS: 0230/0231 SM8150 DWC3 hot-replug + SUSPHY/ENBLSLPM DEPCMD guard T1..T6 (%u log rows <= 254B, %u guarded DEPCMDs, 0 warnings)\n", gLogRows, gPhyBeginCalls);
    return 0;
}
'''

def prepare_usb_inc(src: str) -> str:
    import re
    # Rewrite dwc_rd/dwc_wr and inline asm barriers for host testing while keeping
    # 100% of the real control-transfer / DEPCMD / event / VBUS logic intact.
    s = src.replace('#include "sweet_log_level.h"', '#define SWEET_LOG_INFO printf\n#define SWEET_LOG_WARN printf\n#define SWEET_LOG_ERROR printf\n#define SWEET_LOG_DEBUG printf\n')
    s = re.sub(r'__asm__\s+volatile\s*\([^)]*\)\s*;', '', s)
    old_rd = '''static inline uint32_t
dwc_rd(uint32_t off)
{
\treturn usb_rd(ud.dwc, off);
}'''
    old_wr = '''static inline void
dwc_wr(uint32_t off, uint32_t v)
{
\t*(volatile uint32_t *)(ud.dwc + off) = v;
\t
}'''
    assert old_rd in s, 'missing dwc_rd anchor'
    assert old_wr in s, 'missing dwc_wr anchor'
    s = s.replace(old_rd, 'static inline uint32_t dwc_rd(uint32_t off) { return mock_dwc_rd(off); }', 1)
    s = s.replace(old_wr, 'static inline void dwc_wr(uint32_t off, uint32_t v) { mock_dwc_wr(off, v); }', 1)
    return s


def build_and_run(src: str, expect_pass=True, label='baseline'):
    with tempfile.TemporaryDirectory(prefix='mh2lm-0230-') as td:
        d = Path(td)
        inc = d / 'inc'
        for rel, content in STUBS.items():
            p = inc / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(content)
        (d / 'sweet_usb_under_test.inc').write_text(prepare_usb_inc(src))
        (d / 'main.c').write_text(HARNESS)
        bin_path = d / 'test'
        cc = os.environ.get('CC', 'clang-19')
        cmd = [
            cc, '-std=c11', '-O1', '-g', '-Wall', '-Wno-unused-function',
            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
            '-DARM64_BOARD_CONFIG_SWEET=1', '-DARM64_BOARD_CONFIG_MH2LM=1',
            '-I', str(inc), '-I', str(d),
            str(d / 'main.c'), '-o', str(bin_path),
        ]
        comp = subprocess.run(cmd, capture_output=True, text=True)
        if comp.returncode != 0:
            sys.stderr.write(comp.stdout + comp.stderr)
            raise RuntimeError(f'{label} compile failed')
        env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0', UBSAN_OPTIONS='halt_on_error=1')
        run = subprocess.run([str(bin_path)], env=env, capture_output=True, text=True)
        if expect_pass:
            if run.returncode != 0:
                sys.stderr.write(run.stdout + run.stderr)
                raise RuntimeError(f'{label} failed rc={run.returncode}')
            print(run.stdout.strip())
            return True
        if run.returncode == 0:
            raise RuntimeError(f'SURVIVED MUTATION: {label}')
        return True


build_and_run(usb_c, expect_pass=True, label='baseline')

MUTATIONS = [
    ('M1_skip_end_ep1_on_reset',
     'ud_end_transfer(active_ep, false);',
     '/* mutated: skipped ending active control EP */'),
    ('M2_always_restart_setup_on_reset',
     'ud_ep0_reset_to_setup("reset");',
     'ud_start_setup();'),
    ('M3_skip_stop_data_eps_on_disconnect',
     'ud_stop_data_eps();\n\t\t\tud_ep0_reset_to_setup("disconnect");',
     'ud_ep0_reset_to_setup("disconnect");'),
    ('M4_skip_dalepena_mask',
     'dwc_wr(DALEPENA, dwc_rd(DALEPENA) & 0x3u);',
     '/* mutated: left data EPs enabled in DALEPENA */'),
    ('M5_skip_ep0_rsc0_endtransfer',
     'if (ep != 0u && ud.ep_rsc[ep] == 0u) {',
     'if (ud.ep_rsc[ep] == 0u) {'),
    ('M6_skip_forcerm_on_data_ep',
     'if (force) {\n\t\tcmd |= DEPCMD_HIPRI_FORCERM;\n\t}',
     'if (false && force) { cmd |= DEPCMD_HIPRI_FORCERM; }'),
    ('M7_skip_stall_on_ep0_recovery',
     'ud_end_transfer(active_ep ^ 1u, false);\n\t\tud_stall();',
     'ud_end_transfer(active_ep ^ 1u, false);\n\t\tud_start_setup();'),
    ('M8_skip_epcmd_phy_begin',
     'sweet_dwc3_epcmd_phy_begin();',
     '/* mutated: skipped clearing SUSPHY/ENBLSLPM before DEPCMD */'),
    ('M9_skip_epcmd_phy_end',
     'sweet_dwc3_epcmd_phy_end();',
     '/* mutated: leaked SUSPHY/ENBLSLPM cleared after DEPCMD */'),
]

killed = 0
for name, old, new in MUTATIONS:
    assert old in usb_c, f'missing anchor {name}'
    build_and_run(usb_c.replace(old, new, 1), expect_pass=False, label=name)
    killed += 1

print(f'PASS: {killed}/{len(MUTATIONS)} 0230 mutations killed')
