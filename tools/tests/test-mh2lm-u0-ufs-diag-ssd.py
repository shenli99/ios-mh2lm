#!/usr/bin/env python3
"""Host ASan/UBSan + mutation test for Card U0:
  - sweet_ufs.c local UniPro UIC DME_GET link probe (ufs_dme_get / ufs_probe_unipro_link)
  - sweet_ufs_ioctl full vfs_init_io_attributes() chain (MNTK_SSD, features, max bytes/segs/align, QD=1, ufsssd=0 A/B)
  - U0 performance baseline telemetry & 5-bucket latency histogram
  - <= 254 B log line budget
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit('usage: test-mh2lm-u0-ufs-diag-ssd.py XNU_TREE')

xnu = Path(sys.argv[1]).resolve()
ufs_c_path = xnu / 'bsd/dev/sweet_ufs.c'
ufs_c_src = ufs_c_path.read_text()

STUBS = {
    'sys/param.h': r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <limits.h>
#include <string.h>
#include <stdio.h>
#include <assert.h>
typedef uint64_t addr64_t;
typedef uintptr_t vm_offset_t;
typedef size_t vm_size_t;
typedef uint32_t ppnum_t;
typedef int dev_t;
typedef char *caddr_t;
typedef unsigned long u_long;
typedef int kern_return_t;
typedef void *pmap_t;
typedef void *thread_t;
typedef void *event_t;
typedef int wait_result_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
#define __unused __attribute__((unused))
#define TRUE 1
#define FALSE 0
#define KERN_SUCCESS 0
#define DEV_BSIZE 512u
#define PAGE_SIZE 16384u
#define PAGE_MASK (PAGE_SIZE - 1u)
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define PZERO 22
#define FWRITE 0x0002
#define B_READ 0x0001
#define B_WRITE 0x0000
#define D_DISK 2
#define KMA_DATA 0
#define KMA_ZERO 0
#define KMA_PERMANENT 0
#define VM_KERN_MEMORY_IOKIT 0
#define THREAD_UNINT 0
#define THREAD_WAITING 0
#define THREAD_CONTINUE_NULL ((thread_continue_t)0)
#define TIMEOUT_URGENCY_SYS_CRITICAL 0
#define NSEC_PER_USEC 1000ull
#define NSEC_PER_MSEC 1000000ull
#define NSEC_PER_SEC  1000000000ull
#define UID_ROOT 0
#define GID_OPERATOR 5
#define DEVFS_BLOCK 0
#define DEVFS_CHAR 1
#define makedev(maj, min) (((maj) << 24) | (min))
#define bzero(p, n) memset((p), 0, (n))
#define ptoa_64(p) ((uint64_t)(p) << 14)
extern int test_printf(const char *fmt, ...);
#define printf test_printf
#define __builtin_arm_dsb(x) do { (void)(x); } while (0)
''',
    'sys/systm.h': '#pragma once\n',
    'sys/buf.h': r'''
#pragma once
#include <sys/param.h>
struct buf { uint64_t blkno; uint32_t count; uint32_t resid; int flags; int err; caddr_t data; };
typedef struct buf *buf_t;
static inline uint64_t buf_blkno(buf_t bp) { return bp->blkno; }
static inline uint32_t buf_count(buf_t bp) { return bp->count; }
static inline int buf_flags(buf_t bp) { return bp->flags; }
static inline void buf_setresid(buf_t bp, uint32_t r) { bp->resid = r; }
static inline void buf_seterror(buf_t bp, int e) { bp->err = e; }
static inline void buf_biodone(buf_t bp) { (void)bp; }
static inline int buf_map(buf_t bp, caddr_t *va) { *va = bp->data; return 0; }
static inline void buf_unmap(buf_t bp) { (void)bp; }
''',
    'sys/conf.h': r'''
#pragma once
#include <sys/param.h>
struct proc;
struct uio;
struct bdevsw {
    int (*d_open)(dev_t, int, int, struct proc *);
    int (*d_close)(dev_t, int, int, struct proc *);
    void (*d_strategy)(buf_t);
    int (*d_ioctl)(dev_t, u_long, caddr_t, int, struct proc *);
    int (*d_dump)(void);
    int (*d_psize)(dev_t);
    int d_type;
};
struct cdevsw {
    int (*d_open)(dev_t, int, int, struct proc *);
    int (*d_close)(dev_t, int, int, struct proc *);
    int (*d_read)(dev_t, struct uio *, int);
    int (*d_write)(dev_t, struct uio *, int);
    int (*d_ioctl)(dev_t, u_long, caddr_t, int, struct proc *);
    int (*d_stop)(void);
    int (*d_reset)(void);
    void *d_ttys;
    int (*d_select)(void);
    int (*d_mmap)(void);
    int (*d_strategy)(void);
    int (*d_reserved_1)(void);
    int (*d_reserved_2)(void);
    int d_type;
};
static inline int eno_dump(void) { return 0; }
static inline int eno_stop(void) { return 0; }
static inline int eno_reset(void) { return 0; }
static inline int eno_select(void) { return 0; }
static inline int eno_mmap(void) { return 0; }
static inline int eno_strat(void) { return 0; }
static inline int eno_getc(void) { return 0; }
static inline int eno_putc(void) { return 0; }
static inline int bdevsw_add(int idx, const struct bdevsw *bsw) { (void)idx; (void)bsw; return 14; }
static inline int cdevsw_add_with_bdev(int idx, const struct cdevsw *csw, int bmaj) { (void)idx; (void)csw; (void)bmaj; return 14; }
static inline void minphys(buf_t bp) { (void)bp; }
static inline int physio(void (*s)(buf_t), buf_t bp, dev_t dev, int rw, void (*mp)(buf_t), struct uio *uio, int bs) {
    (void)s; (void)bp; (void)dev; (void)rw; (void)mp; (void)uio; (void)bs; return 0;
}
''',
    'sys/disk.h': r'''
#pragma once
#define DKIOCGETBLOCKSIZE                     0x1001ul
#define DKIOCSETBLOCKSIZE                     0x1002ul
#define DKIOCGETPHYSICALBLOCKSIZE             0x1003ul
#define DKIOCGETBLOCKCOUNT                    0x1004ul
#define DKIOCISWRITABLE                       0x1005ul
#define DKIOCSYNCHRONIZE                      0x1006ul
#define DKIOCSYNCHRONIZECACHE                 0x1007ul
#define DKIOCGETMAXBLOCKCOUNTREAD             0x1008ul
#define DKIOCGETMAXBLOCKCOUNTWRITE            0x1009ul
#define DKIOCGETMAXBYTECOUNTREAD              0x100aul
#define DKIOCGETMAXBYTECOUNTWRITE             0x100bul
#define DKIOCGETMAXSEGMENTCOUNTREAD           0x100cul
#define DKIOCGETMAXSEGMENTCOUNTWRITE          0x100dul
#define DKIOCGETMAXSEGMENTBYTECOUNTREAD       0x100eul
#define DKIOCGETMAXSEGMENTBYTECOUNTWRITE      0x100ful
#define DKIOCGETMINSEGMENTALIGNMENTBYTECOUNT  0x1010ul
#define DKIOCGETFEATURES                      0x1011ul
#define DKIOCGETCOMMANDPOOLSIZE               0x1012ul
#define DKIOCISSOLIDSTATE                     0x1013ul
#define DKIOCISVIRTUAL                        0x1014ul
#define DKIOCGETTHROTTLEMASK                  0x1015ul
''',
    'sys/errno.h': '#pragma once\n#include <errno.h>\n',
    'sys/proc.h': '#pragma once\nstruct proc { int dummy; };\n',
    'sys/uio.h': '#pragma once\nstruct uio { int dummy; };\n',
    'miscfs/devfs/devfs.h': r'''
#pragma once
#include <sys/param.h>
static inline void devfs_make_node(dev_t d, int t, int u, int g, int m, const char *n, ...) {
    (void)d; (void)t; (void)u; (void)g; (void)m; (void)n;
}
''',
    'kern/locks.h': r'''
#pragma once
typedef struct { int x; } lck_grp_t;
typedef struct { int x; } lck_mtx_t;
#define LCK_GRP_DECLARE(name, s) lck_grp_t name = {0}
#define LCK_MTX_DECLARE(name, g) lck_mtx_t name = {0}
static inline void lck_mtx_lock(lck_mtx_t *l) { (void)l; }
static inline void lck_mtx_unlock(lck_mtx_t *l) { (void)l; }
''',
    'kern/clock.h': r'''
#pragma once
#include <sys/param.h>
extern uint64_t mach_absolute_time(void);
static inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *res) { *res = ns; }
static inline void absolutetime_to_nanoseconds(uint64_t abs, uint64_t *ns) { *ns = abs; }
extern void delay(int usec);
''',
    'kern/sched_prim.h': r'''
#pragma once
#include <sys/param.h>
static inline int assert_wait_deadline_with_leeway(event_t e, int m, int u, uint64_t d, uint64_t l) {
    (void)e; (void)m; (void)u; (void)d; (void)l; return 0;
}
static inline void thread_block(thread_continue_t c) { (void)c; }
static inline int tsleep(void *c, int p, const char *w, int t) { (void)c; (void)p; (void)w; (void)t; return 0; }
static inline void wakeup(void *c) { (void)c; }
''',
    'machine/machine_routines.h': r'''
#pragma once
#include <sys/param.h>
static inline bool ml_get_interrupts_enabled(void) { return true; }
static inline bool ml_at_interrupt_context(void) { return false; }
''',
    'arm/caches_internal.h': r'''
#pragma once
#include <sys/param.h>
static inline void flush_dcache64(addr64_t a, unsigned l, int phys) { (void)a; (void)l; (void)phys; }
static inline void clean_dcache64(addr64_t a, unsigned l, int phys) { (void)a; (void)l; (void)phys; }
''',
    'vm/pmap.h': '#pragma once\nextern pmap_t kernel_pmap;\n',
    'vm/vm_kern.h': r'''
#pragma once
#include <sys/param.h>
extern void *kernel_map;
extern kern_return_t kmem_alloc_contig(void *m, vm_offset_t *va, vm_size_t sz, vm_offset_t mask, ppnum_t max_p, ppnum_t guard, int flags, int tag);
''',
    'pexpert/pexpert.h': r'''
#pragma once
#include <sys/param.h>
extern int PE_parse_boot_argn(const char *arg, void *ptr, int max_len);
''',
    'pexpert/device_tree.h': r'''
#pragma once
#include <sys/param.h>
typedef void *DTEntry;
#define kSuccess 0
static inline int SecureDTLookupEntry(DTEntry base, const char *path, DTEntry *out) { (void)base; (void)path; (void)out; return -1; }
static inline int SecureDTGetProperty(DTEntry n, const char *p, void const **v, unsigned int *s) { (void)n; (void)p; (void)v; (void)s; return -1; }
''',
    'libkern/libkern.h': '#pragma once\n',
    'machine/atomic.h': r'''
#pragma once
#include <stdatomic.h>
#define os_atomic_add_orig(p, v, m) atomic_fetch_add_explicit((p), (v), memory_order_relaxed)
#define os_atomic_load(p, m) atomic_load_explicit((p), memory_order_relaxed)
''',
    'sweet_log_level.h': '#pragma once\n',
}

HARNESS = r'''
#define ARM64_BOARD_CONFIG_SWEET 1
#define ARM64_BOARD_CONFIG_MH2LM 1
#include <sys/param.h>
#include <stdarg.h>
#include <stdlib.h>

/* Intercept MMIO reads/writes inside sweet_ufs.c to emulate UFSHCI hardware! */
static uint32_t g_regs[0x100 / 4];
static uint64_t g_now_ns = 1000000ull;
static uint64_t g_cmd_lat_ns = 250000ull;
static bool g_uic_timeout = false;
static uint32_t g_uic_force_err = 0;
static uint32_t g_uic_calls = 0;

struct boot_arg_kv { const char *k; uint32_t v; bool present; };
static struct boot_arg_kv g_args[8];
static unsigned g_nargs = 0;

static char g_logs[64][300];
static unsigned g_nlogs = 0;

int test_printf(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    assert(n >= 0 && n <= 254); /* strict MH2LM <= 254 B console row budget */
    if (g_nlogs < 64) {
        strncpy(g_logs[g_nlogs], buf, sizeof(g_logs[0]) - 1);
        g_logs[g_nlogs][sizeof(g_logs[0]) - 1] = '\0';
        g_nlogs++;
    }
    return n;
}

uint64_t mach_absolute_time(void) { return g_now_ns; }
void delay(int usec) { g_now_ns += (uint64_t)usec * 1000ull; }

int PE_parse_boot_argn(const char *arg, void *ptr, int max_len) {
    for (unsigned i = 0; i < g_nargs; i++) {
        if (g_args[i].present && strcmp(g_args[i].k, arg) == 0) {
            if (max_len >= (int)sizeof(uint32_t)) {
                *(uint32_t *)ptr = g_args[i].v;
            }
            return 1;
        }
    }
    return 0;
}

pmap_t kernel_pmap = NULL;
void *kernel_map = NULL;
int hz = 100;
ppnum_t pmap_find_phys(pmap_t p, addr64_t va) { (void)p; (void)va; return 1; }
vm_offset_t ml_io_map(vm_offset_t pa, vm_size_t sz) { (void)pa; (void)sz; return (vm_offset_t)g_regs; }
int get_preemption_level(void) { return 0; }
kern_return_t kernel_thread_start(thread_continue_t c, void *a, thread_t *t) { (void)c; (void)a; (void)t; return 0; }
void thread_deallocate(thread_t t) { (void)t; }
kern_return_t kmem_alloc_contig(void *m, vm_offset_t *va, vm_size_t sz, vm_offset_t mask, ppnum_t mp, ppnum_t g, int f, int t) {
    (void)m; (void)va; (void)sz; (void)mask; (void)mp; (void)g; (void)f; (void)t; return -1;
}
int sweet_ufshci_enable_ah8(void) { return 0; }
void sweet_ufshci_disable_ah8(const char *r) { (void)r; }
void sweet_ufshci_observe_is(uint32_t v) { (void)v; }
void sweet_usb_log_notify(void) {}

static uint32_t hw_read_reg(uint32_t off);
static void hw_write_reg(uint32_t off, uint32_t v);

#define ufs_rd(off) hw_read_reg(off)
#define ufs_wr(off, v) hw_write_reg((off), (v))

/* Include the real sweet_ufs.c with ufs_rd/ufs_wr redirected to our HW emulator! */
#include "sweet_ufs_patched.c"

static uint32_t lookup_pa_attr(uint16_t attr) {
    switch (attr) {
    case UNIPRO_PA_TXGEAR:            return 3u;
    case UNIPRO_PA_RXGEAR:            return 3u;
    case UNIPRO_PA_MAXRXHSGEAR:       return 4u;
    case UNIPRO_PA_HSSERIES:          return 2u; /* Rate B */
    case UNIPRO_PA_ACTIVETXDATALANES: return 2u;
    case UNIPRO_PA_ACTIVERXDATALANES: return 2u;
    case UNIPRO_PA_AVAILTXDATALANES:  return 2u;
    case UNIPRO_PA_AVAILRXDATALANES:  return 2u;
    case UNIPRO_PA_PWRMODE:           return 0x11u; /* FAST / FAST */
    default:                          return 0xdeadbeefu;
    }
}

static uint32_t hw_read_reg(uint32_t off) {
    assert(off < sizeof(g_regs));
    return g_regs[off / 4];
}

static void hw_write_reg(uint32_t off, uint32_t v) {
    assert(off < sizeof(g_regs));
    if (off == REG_IS) {
        g_regs[REG_IS / 4] &= ~v; /* W1C */
        return;
    }
    g_regs[off / 4] = v;
    if (off == REG_UIC_CMD && v == UIC_CMD_DME_GET) {
        g_uic_calls++;
        if (g_uic_timeout) {
            return; /* never set IS_UCCS */
        }
        uint16_t attr = (uint16_t)(g_regs[REG_UIC_ARG1 / 4] >> 16);
        uint32_t val = lookup_pa_attr(attr);
        if (g_uic_force_err) {
            g_regs[REG_UIC_ARG2 / 4] = g_uic_force_err;
            g_regs[REG_UIC_ARG3 / 4] = 0;
        } else if (val == 0xdeadbeefu) {
            g_regs[REG_UIC_ARG2 / 4] = 1u; /* invalid MIB attr */
            g_regs[REG_UIC_ARG3 / 4] = 0;
        } else {
            g_regs[REG_UIC_ARG2 / 4] = 0u;
            g_regs[REG_UIC_ARG3 / 4] = val;
        }
        g_regs[REG_IS / 4] |= IS_UCCS;
    } else if (off == REG_UTRLDBR && (v & 1u)) {
        /* Emulate instant SCSI completion after g_cmd_lat_ns */
        g_now_ns += g_cmd_lat_ns;
        struct utrd *utrd = (struct utrd *)(su.dma + DMA_UTRL);
        struct ucd *ucd = (struct ucd *)(su.dma + DMA_UCD);
        utrd->dw2 = 0u; /* OCS success */
        ucd->resp[0] = 0x21u; /* RESPONSE UPIU */
        ucd->resp[6] = 0u;
        ucd->resp[7] = 0u;
        g_regs[REG_UTRLDBR / 4] &= ~1u;
        g_regs[REG_IS / 4] |= 1u;
    }
}

static bool has_log_containing(const char *needle) {
    for (unsigned i = 0; i < g_nlogs; i++) {
        if (strstr(g_logs[i], needle)) return true;
    }
    return false;
}

int main(void) {
    /* Setup contiguous DMA scratch area for su */
    void *dma_mem = calloc(1, DMA_SIZE);
    assert(dma_mem != NULL);
    memset(&su, 0, sizeof(su));
    su.regs = (vm_offset_t)g_regs;
    su.dma = (vm_offset_t)dma_mem;
    su.dma_pa = 0xc5000000ull;
    su.lun = 0;
    su.first_block = 0x1000;
    su.nblocks = 0x100000;
    su.secsize = DEV_BSIZE;
    su.writable = true;
    su.ssd_attrs = true;
    su.ready = true;

    /* ---- T1: Local UniPro DME_GET link probe ---- */
    memset(g_regs, 0, sizeof(g_regs));
    g_regs[REG_HCS / 4] = HCS_DP | HCS_UTRLRDY | HCS_UCRDY | (1u << 8);
    g_regs[REG_UTRLDBR / 4] = 0;
    g_nlogs = 0;
    g_uic_calls = 0;
    ufs_probe_unipro_link();
    assert(g_uic_calls == 9u);
    assert(has_log_containing("planID=U0 phase=unipro-probe result=0 tx-g=3 rx-g=3 max-hs=4 ser=2 lanes=2/2 avail=2/2 pwr=0x11"));
    assert((g_regs[REG_IS / 4] & IS_UCCS) == 0u);

    /* ---- T2: DME_GET error paths + ufsuicprobe=0 skip ---- */
    uint32_t v = 99u;
    g_regs[REG_HCS / 4] = HCS_DP | HCS_UTRLRDY; /* UCRDY=0 */
    assert(ufs_dme_get(UNIPRO_PA_TXGEAR, &v) == EBUSY);
    g_regs[REG_HCS / 4] = HCS_DP | HCS_UTRLRDY | HCS_UCRDY;
    g_regs[REG_UTRLDBR / 4] = 1u; /* doorbell busy */
    assert(ufs_dme_get(UNIPRO_PA_TXGEAR, &v) == EBUSY);
    g_regs[REG_UTRLDBR / 4] = 0u;
    g_uic_force_err = 0x01u;
    assert(ufs_dme_get(UNIPRO_PA_TXGEAR, &v) == EIO);
    g_uic_force_err = 0u;
    g_uic_timeout = true;
    assert(ufs_dme_get(UNIPRO_PA_TXGEAR, &v) == ETIMEDOUT);
    g_uic_timeout = false;

    g_nargs = 1;
    g_args[0] = (struct boot_arg_kv){ "ufsuicprobe", 0u, true };
    g_uic_calls = 0;
    g_nlogs = 0;
    ufs_probe_unipro_link();
    assert(g_uic_calls == 0u);
    assert(has_log_containing("planID=U0 phase=unipro-probe result=0 detail=skipped"));
    g_nargs = 0;

    /* ---- T3: Full vfs_init_io_attributes() ioctl chain ---- */
    uint64_t u64 = 0;
    uint32_t u32 = 0;
    g_nlogs = 0;
    assert(sweet_ufs_ioctl(0, DKIOCGETTHROTTLEMASK, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == 1ull);
    assert(sweet_ufs_ioctl(0, DKIOCGETBLOCKSIZE, (caddr_t)&u32, 0, NULL, 0) == 0 && u32 == 512u);
    assert(sweet_ufs_ioctl(0, DKIOCISVIRTUAL, (caddr_t)&u32, 0, NULL, 0) == 0 && u32 == 0u);
    assert(sweet_ufs_ioctl(0, DKIOCISSOLIDSTATE, (caddr_t)&u32, 0, NULL, 0) == 0 && u32 == 1u);
    assert(sweet_ufs_ioctl(0, DKIOCGETFEATURES, (caddr_t)&u32, 0, NULL, 0) == 0 && u32 == 0u);
    assert(sweet_ufs_ioctl(0, DKIOCGETMAXBLOCKCOUNTREAD, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == BOUNCE_SIZE / 512u);
    assert(sweet_ufs_ioctl(0, DKIOCGETMAXBLOCKCOUNTWRITE, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == BOUNCE_SIZE / 512u);
    assert(sweet_ufs_ioctl(0, DKIOCGETMAXBYTECOUNTREAD, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == BOUNCE_SIZE);
    assert(sweet_ufs_ioctl(0, DKIOCGETMAXBYTECOUNTWRITE, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == BOUNCE_SIZE);
    assert(sweet_ufs_ioctl(0, DKIOCGETMAXSEGMENTCOUNTREAD, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == BOUNCE_SIZE / PAGE_SIZE && u64 == 64ull);
    assert(sweet_ufs_ioctl(0, DKIOCGETMAXSEGMENTCOUNTWRITE, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == 64ull);
    assert(sweet_ufs_ioctl(0, DKIOCGETMAXSEGMENTBYTECOUNTREAD, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == BOUNCE_SIZE);
    assert(sweet_ufs_ioctl(0, DKIOCGETMAXSEGMENTBYTECOUNTWRITE, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == BOUNCE_SIZE);
    assert(sweet_ufs_ioctl(0, DKIOCGETMINSEGMENTALIGNMENTBYTECOUNT, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == 512ull);
    assert(sweet_ufs_ioctl(0, DKIOCGETCOMMANDPOOLSIZE, (caddr_t)&u32, 0, NULL, 0) == 0 && u32 == 1u);
    assert(has_log_containing("planID=U0 phase=vfs-attrs result=0 ssd=1 features=0x0 max-bytes=1048576 max-segs=64 align=512 qd=1"));

    /* Read-only mode reports 0 for write caps */
    su.writable = false;
    assert(sweet_ufs_ioctl(0, DKIOCGETMAXBYTECOUNTWRITE, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == 0ull);
    assert(sweet_ufs_ioctl(0, DKIOCGETMAXSEGMENTCOUNTWRITE, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == 0ull);
    su.writable = true;

    /* ufsssd=0 A/B fallback */
    su.ssd_attrs = false;
    assert(sweet_ufs_ioctl(0, DKIOCISSOLIDSTATE, (caddr_t)&u32, 0, NULL, 0) == ENOTTY);
    assert(sweet_ufs_ioctl(0, DKIOCGETFEATURES, (caddr_t)&u32, 0, NULL, 0) == ENOTTY);
    assert(sweet_ufs_ioctl(0, DKIOCGETCOMMANDPOOLSIZE, (caddr_t)&u32, 0, NULL, 0) == ENOTTY);
    assert(sweet_ufs_ioctl(0, DKIOCGETMAXSEGMENTCOUNTREAD, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == 1ull);
    su.ssd_attrs = true;

    /* ---- T4: U0 performance baseline counters & 5-bucket latency histogram ---- */
    g_cmd_lat_ns = 50000ull;    /* 50 us -> bucket 0 */
    assert(ufs_read_blocks(su.first_block, 4) == 0);
    g_cmd_lat_ns = 300000ull;   /* 300 us -> bucket 1 */
    assert(ufs_read_blocks(su.first_block + 4, 8) == 0);
    g_cmd_lat_ns = 1500000ull;  /* 1.5 ms -> bucket 2 */
    assert(ufs_write_blocks(su.first_block, 2) == 0);
    g_cmd_lat_ns = 5000000ull;  /* 5 ms -> bucket 3 */
    assert(ufs_write_blocks(su.first_block + 2, 2) == 0);
    g_cmd_lat_ns = 15000000ull; /* 15 ms -> bucket 4 */
    assert(ufs_read_blocks(su.first_block + 16, 1) == 0);
    g_cmd_lat_ns = 2500000ull;  /* 2.5 ms sync */
    assert(ufs_sync_cache() == 0);

    assert(su.stats.rd_cmds == 3ull);
    assert(su.stats.rd_bytes == (4u + 8u + 1u) * UFS_BLOCK);
    assert(su.stats.rd_us == 50ull + 300ull + 15000ull);
    assert(su.stats.rd_max_us == 15000ull);
    assert(su.stats.wr_cmds == 2ull);
    assert(su.stats.wr_bytes == (2u + 2u) * UFS_BLOCK);
    assert(su.stats.wr_us == 1500ull + 5000ull);
    assert(su.stats.wr_max_us == 5000ull);
    assert(su.stats.sync_cmds == 1ull && su.stats.sync_us == 2500ull);
    assert(su.stats.lat_hist[0] == 1ull && su.stats.lat_hist[1] == 1ull &&
           su.stats.lat_hist[2] == 1ull && su.stats.lat_hist[3] == 1ull &&
           su.stats.lat_hist[4] == 1ull);

    /* Verify worst-case perf-baseline log line length <= 254 B */
    test_printf("SWEET UFS: planID=U0 phase=perf-baseline seq=%llu rd=%llu/%lluKB/%llums(max=%lluus) wr=%llu/%lluKB/%llums(max=%lluus) sy=%llu/%llums(log=%llu/%llums) lk=%llu/%llums h=%llu,%llu,%llu,%llu,%llu\n",
        12ull, 99999ull, 999999ull, 99999ull, 999999ull,
        99999ull, 999999ull, 99999ull, 999999ull,
        9999ull, 99999ull, 999ull, 9999ull,
        99999ull, 99999ull, 99999ull, 99999ull, 99999ull, 99999ull, 99999ull);

    free(dma_mem);
    fprintf(stderr, "PASS: U0 sweet_ufs.c UniPro DME_GET + VFS MNTK_SSD ioctls + perf telemetry T1..T4 (all rows <= 254B)\n");
    return 0;
}
'''

def run_harness(src):
    with tempfile.TemporaryDirectory(prefix='mh2lm-u0-') as d:
        td = Path(d)
        for rel, text in STUBS.items():
            p = td / 'inc' / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(text)
        # Strip inline ufs_rd/ufs_wr definitions so the harness macros redirect MMIO to g_regs[]
        patched = src.replace(
            'static inline uint32_t\nufs_rd(uint32_t off)\n{\n\treturn *(volatile uint32_t *)(su.regs + off);\n}\n\n'
            'static inline void\nufs_wr(uint32_t off, uint32_t v)\n{\n\t*(volatile uint32_t *)(su.regs + off) = v;\n}',
            '/* ufs_rd/ufs_wr redirected by host test harness */',
        )
        assert patched != src, 'failed to patch ufs_rd/ufs_wr in sweet_ufs.c'
        (td / 'sweet_ufs_patched.c').write_text(patched)
        (td / 'main.c').write_text(HARNESS)
        exe = td / 'u0-bin'
        cc = os.environ.get('CC', 'cc')
        cmd = [
            cc, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-function',
            '-fsanitize=address,undefined',
            f'-I{td / "inc"}', f'-I{td}',
            str(td / 'main.c'), '-o', str(exe),
        ]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f'compile failed:\n{r.stderr}')
        run_r = subprocess.run([str(exe)], capture_output=True, text=True)
        return run_r.returncode, run_r.stdout + run_r.stderr

rc, out = run_harness(ufs_c_src)
assert rc == 0, f'baseline failed ({rc}):\n{out}'
print(out.strip())

# ---- 6/6 Mutations Killed ----
mutations = [
    ('M1-drop-dkiocissolidstate',
     ufs_c_src.replace('case DKIOCISSOLIDSTATE:\n\t\tif (!su.ssd_attrs) {\n\t\t\treturn ENOTTY;\n\t\t}\n\t\t*f = 1u;\n\t\treturn 0;',
                       'case DKIOCISSOLIDSTATE:\n\t\treturn ENOTTY;')),
    ('M2-clamp-maxsegcnt-to-1',
     ufs_c_src.replace('*o = su.ssd_attrs ? (BOUNCE_SIZE / PAGE_SIZE) : 1;',
                       '*o = 1;')),
    ('M3-drop-commandpoolsize',
     ufs_c_src.replace('case DKIOCGETCOMMANDPOOLSIZE:\n\t\tif (!su.ssd_attrs) {\n\t\t\treturn ENOTTY;\n\t\t}\n\t\t*f = 1u;',
                       'case DKIOCGETCOMMANDPOOLSIZE:\n\t\treturn ENOTTY;\n\t\t*f = 0u;')),
    ('M4-skip-ucrdy-busy-check',
     ufs_c_src.replace('if (!(ufs_rd(REG_HCS) & HCS_UCRDY) || ufs_rd(REG_UTRLDBR) != 0) {',
                       'if (false) {')),
    ('M5-ignore-dme-res-error',
     ufs_c_src.replace('if (res != 0) {\n\t\treturn EIO;\n\t}',
                       'if ((void)res, false) {\n\t\treturn EIO;\n\t}')),
    ('M6-skip-perf-stats',
     ufs_c_src.replace('su.stats.lat_hist[bucket]++;',
                       '(void)bucket;')),
]
for name, mutated in mutations:
    assert mutated != ufs_c_src, f'mutation {name} had no effect'
    mrc, _ = run_harness(mutated)
    assert mrc != 0, f'mutation {name} survived!'
print(f'PASS: {len(mutations)}/{len(mutations)} mutations killed')
