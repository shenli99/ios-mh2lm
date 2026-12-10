#!/usr/bin/env python3
"""Host ASan/UBSan + mutation test for Card U0/U1 slimmed sweet_ufs.c BSD bridge:
  - Static invariant: ZERO ml_io_map / ZERO REG_UTRLDBR / ZERO raw UFSHCI MMIO in sweet_ufs.c
  - Full vfs_init_io_attributes() ioctl chain (MNTK_SSD, features, max bytes/segs=64, align=512, qd)
  - Read-only root EROFS enforcement & ufsssd=0 A/B fallback
  - <= 254 B log line budget + 4/4 mutations killed
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

if len(sys.argv) != 2:
    sys.exit('usage: test-mh2lm-u0-ufs-diag-ssd.py XNU_TREE')

xnu = Path(sys.argv[1]).resolve()
ufs_c_src = (xnu / 'bsd/dev/sweet_ufs.c').read_text()

# Static U1 thin-bridge invariants: zero direct MMIO in sweet_ufs.c
assert 'ml_io_map' not in ufs_c_src, 'sweet_ufs.c must not map UFSHCI MMIO directly after U1'
assert 'REG_UTRLDBR' not in ufs_c_src, 'sweet_ufs.c must not touch UFSHCI registers after U1'
assert 'sweet_ufs_ctrl_activate_root' in ufs_c_src
assert 'sweet_ufs_ctrl_rw_bytes' in ufs_c_src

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
typedef int dev_t;
typedef char *caddr_t;
typedef unsigned long u_long;
typedef int kern_return_t;
typedef void *thread_t;
typedef int wait_result_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
#define __unused __attribute__((unused))
#define KERN_SUCCESS 0
#define DEV_BSIZE 512u
#define PAGE_SIZE 16384u
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define PZERO 22
#define FWRITE 0x0002
#define B_READ 0x0001
#define B_WRITE 0x0000
#define D_DISK 2
#define UID_ROOT 0
#define GID_OPERATOR 5
#define DEVFS_BLOCK 0
#define DEVFS_CHAR 1
#define makedev(maj, min) (((maj) << 24) | (min))
#define bzero(p, n) memset((p), 0, (n))
extern int test_printf(const char *fmt, ...);
#define printf test_printf
''',
    'sys/systm.h': r'''
#pragma once
#include <sys/param.h>
static inline int tsleep(void *c, int p, const char *w, int t) { (void)c; (void)p; (void)w; (void)t; return 0; }
static inline void wakeup(void *c) { (void)c; }
''',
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
    'pexpert/pexpert.h': r'''
#pragma once
#include <sys/param.h>
static inline int PE_parse_boot_argn(const char *a, void *p, int n) { (void)a; (void)p; (void)n; return 0; }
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
#include <sys/param.h>
#include <stdarg.h>
#include <stdlib.h>

static char g_logs[64][300];
static unsigned g_nlogs = 0;
static int g_rw_calls = 0;

int test_printf(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    assert(n >= 0 && n <= 254);
    if (g_nlogs < 64) {
        strncpy(g_logs[g_nlogs], buf, sizeof(g_logs[0]) - 1);
        g_logs[g_nlogs][sizeof(g_logs[0]) - 1] = '\0';
        g_nlogs++;
    }
    return n;
}

int hz = 100;
kern_return_t kernel_thread_start(thread_continue_t c, void *a, thread_t *t) { (void)c; (void)a; (void)t; return 0; }
void thread_deallocate(thread_t t) { (void)t; }
void sweet_usb_log_notify(void) {}

#include "bsd/dev/sweet_ufs.c"

int sweet_ufs_ctrl_activate_root(sweet_ufs_part_info_t *root_out, int *ssd_attrs_out) {
    memset(root_out, 0, sizeof(*root_out));
    root_out->lun = 0;
    root_out->writable = 1;
    root_out->first_block = 0x1000;
    root_out->block_count = 0x100000;
    strcpy(root_out->name, "userdata");
    if (ssd_attrs_out) *ssd_attrs_out = 1;
    return 0;
}
int sweet_ufs_ctrl_rw_bytes(uint8_t lun, uint64_t f, uint64_t n, uint64_t off, void *buf, uint32_t len, int wr) {
    (void)lun; (void)f; (void)n; (void)off; (void)buf; (void)len; (void)wr;
    g_rw_calls++;
    return 0;
}
int sweet_ufs_ctrl_read_blocks(uint8_t l, uint64_t a, uint32_t c, void *b) { (void)l; (void)a; (void)c; (void)b; return 0; }
int sweet_ufs_ctrl_write_blocks(uint8_t l, uint64_t a, uint32_t c, const void *b) { (void)l; (void)a; (void)c; (void)b; return 0; }
int sweet_ufs_ctrl_sync_cache(uint8_t l, int f) { (void)l; (void)f; return 0; }
int sweet_ufs_ctrl_get_stats(sweet_ufs_stats_t *o) { memset(o, 0, sizeof(*o)); return 0; }
uint32_t sweet_ufs_ctrl_max_transfer_bytes(void) { return 1u << 20; }
uint32_t sweet_ufs_ctrl_block_size(void) { return 4096u; }
uint32_t sweet_ufs_ctrl_command_pool_size(void) { return 32u; }

static bool has_log(const char *needle) {
    for (unsigned i = 0; i < g_nlogs; i++) if (strstr(g_logs[i], needle)) return true;
    return false;
}

int main(void) {
    dev_t dev = 0;
    assert(sweet_ufs_rootdev(&dev) == 0);
    assert(su.ready && su.root.writable == 1 && su.ssd_attrs);

    uint64_t u64 = 0;
    uint32_t u32 = 0;
    g_nlogs = 0;
    assert(sweet_ufs_ioctl(dev, DKIOCGETTHROTTLEMASK, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == 1ull);
    assert(sweet_ufs_ioctl(dev, DKIOCGETBLOCKSIZE, (caddr_t)&u32, 0, NULL, 0) == 0 && u32 == 512u);
    assert(sweet_ufs_ioctl(dev, DKIOCISVIRTUAL, (caddr_t)&u32, 0, NULL, 0) == 0 && u32 == 0u);
    assert(sweet_ufs_ioctl(dev, DKIOCISSOLIDSTATE, (caddr_t)&u32, 0, NULL, 0) == 0 && u32 == 1u);
    assert(sweet_ufs_ioctl(dev, DKIOCGETFEATURES, (caddr_t)&u32, 0, NULL, 0) == 0 && u32 == 0u);
    assert(sweet_ufs_ioctl(dev, DKIOCGETMAXBLOCKCOUNTREAD, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == (1u << 20) / 512u);
    assert(sweet_ufs_ioctl(dev, DKIOCGETMAXBLOCKCOUNTWRITE, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == (1u << 20) / 512u);
    assert(sweet_ufs_ioctl(dev, DKIOCGETMAXBYTECOUNTREAD, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == (1u << 20));
    assert(sweet_ufs_ioctl(dev, DKIOCGETMAXBYTECOUNTWRITE, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == (1u << 20));
    assert(sweet_ufs_ioctl(dev, DKIOCGETMAXSEGMENTCOUNTREAD, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == 64ull);
    assert(sweet_ufs_ioctl(dev, DKIOCGETMAXSEGMENTCOUNTWRITE, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == 64ull);
    assert(sweet_ufs_ioctl(dev, DKIOCGETMAXSEGMENTBYTECOUNTREAD, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == (1u << 20));
    assert(sweet_ufs_ioctl(dev, DKIOCGETMAXSEGMENTBYTECOUNTWRITE, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == (1u << 20));
    assert(sweet_ufs_ioctl(dev, DKIOCGETMINSEGMENTALIGNMENTBYTECOUNT, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == 512ull);
    assert(sweet_ufs_ioctl(dev, DKIOCGETCOMMANDPOOLSIZE, (caddr_t)&u32, 0, NULL, 0) == 0 && u32 == 32u);
    assert(has_log("planID=U0 phase=vfs-attrs result=0 ssd=1 features=0x0 max-bytes=1048576 max-segs=64 align=512 qd=32"));

    /* Read-only root blocks strategy writes & reports 0 write caps */
    su.root.writable = 0;
    assert(sweet_ufs_open(dev, FWRITE, 0, NULL) == EROFS);
    char io_buf[512] = {0};
    struct buf bp = { .blkno = 0, .count = 512, .resid = 0, .flags = B_WRITE, .err = 0, .data = io_buf };
    g_rw_calls = 0;
    sweet_ufs_strategy(&bp);
    assert(bp.err == EROFS && g_rw_calls == 0);
    assert(sweet_ufs_ioctl(dev, DKIOCGETMAXSEGMENTCOUNTWRITE, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == 0ull);
    su.root.writable = 1;

    /* ufsssd=0 A/B fallback */
    su.ssd_attrs = false;
    assert(sweet_ufs_ioctl(dev, DKIOCISSOLIDSTATE, (caddr_t)&u32, 0, NULL, 0) == ENOTTY);
    assert(sweet_ufs_ioctl(dev, DKIOCGETFEATURES, (caddr_t)&u32, 0, NULL, 0) == ENOTTY);
    assert(sweet_ufs_ioctl(dev, DKIOCGETCOMMANDPOOLSIZE, (caddr_t)&u32, 0, NULL, 0) == ENOTTY);
    assert(sweet_ufs_ioctl(dev, DKIOCGETMAXSEGMENTCOUNTREAD, (caddr_t)&u64, 0, NULL, 0) == 0 && u64 == 1ull);

    fprintf(stderr, "PASS: slimmed sweet_ufs.c BSD bridge + VFS MNTK_SSD ioctls + RO guard (0 raw MMIO)\n");
    return 0;
}
'''

def run_harness(src):
    with tempfile.TemporaryDirectory(prefix='mh2lm-u0-bridge-') as d:
        td = Path(d)
        for rel, text in STUBS.items():
            p = td / 'inc' / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(text)
        (td / 'bsd/dev').mkdir(parents=True, exist_ok=True)
        (td / 'bsd/dev/sweet_ufs.c').write_text(src)
        (td / 'iokit/Kernel/arm').mkdir(parents=True, exist_ok=True)
        (td / 'iokit/Kernel/arm/IOQcomUFS.h').write_text((xnu / 'iokit/Kernel/arm/IOQcomUFS.h').read_text())
        (td / 'main.c').write_text(HARNESS)
        exe = td / 'u0-bridge-bin'
        cmd = [
            os.environ.get('CC', 'cc'), '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-function',
            '-fsanitize=address,undefined', f'-I{td / "inc"}', f'-I{td}',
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

mutations = [
    ('M1-drop-dkiocissolidstate',
     ufs_c_src.replace('case DKIOCISSOLIDSTATE:\n\t\tif (!su.ssd_attrs) {\n\t\t\treturn ENOTTY;\n\t\t}\n\t\t*f = 1u;\n\t\treturn 0;',
                       'case DKIOCISSOLIDSTATE:\n\t\treturn ENOTTY;')),
    ('M2-clamp-maxsegcnt-to-1',
     ufs_c_src.replace('*o = su.ssd_attrs ? (max_xfer / PAGE_SIZE) : 1;', '*o = 1;')),
    ('M3-drop-commandpoolsize',
     ufs_c_src.replace('case DKIOCGETCOMMANDPOOLSIZE:\n\t\tif (!su.ssd_attrs) {\n\t\t\treturn ENOTTY;\n\t\t}\n\t\t*f = qd;',
                       'case DKIOCGETCOMMANDPOOLSIZE:\n\t\treturn ENOTTY;\n\t\t*f = 0u;')),
    ('M4-skip-ro-strategy-guard',
     ufs_c_src.replace('if (!rd && !su.root.writable) {', 'if (false) {')),
]
for name, mutated in mutations:
    assert mutated != ufs_c_src, f'mutation {name} had no effect'
    mrc, _ = run_harness(mutated)
    assert mrc != 0, f'mutation {name} survived!'
print(f'PASS: {len(mutations)}/{len(mutations)} mutations killed')
