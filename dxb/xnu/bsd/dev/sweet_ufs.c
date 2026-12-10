/*
 * SWEET / MH2LM BSD block & char disk bridge + persistent console log ("sweetlog").
 *
 * U1 unified architecture:
 *   - All UFSHCI 3.0 hardware ownership (MMIO, DMA, UTRL/UCD, UniPro UIC,
 *     multi-LUN GPT scanning, default-RO + boot-arg write whitelist + hard-RO
 *     blacklist, hardware doorbell write-gate, AH8, and telemetry) lives in
 *     IOQcomUFS (dxb/xnu/iokit/Kernel/arm/IOQcomUFS.{h,cpp}).
 *   - This file has ZERO MMIO mappings and ZERO hardware register accesses; it
 *     exposes the root partition as BSD ufsroot0 / rufsroot0 (rd=ufsroot0) and
 *     manages the 4 MiB persistent console log ring.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include <machine/atomic.h>
#include "sweet_log_level.h"
#include "../../iokit/Kernel/arm/IOQcomUFS.h"

extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern int hz;
static void sweet_log_start(void);

#define UFS_BLOCK       4096u

static struct {
	sweet_ufs_part_info_t root;
	uint32_t secsize;                       /* logical sector size for the BSD layer */
	bool ssd_attrs;                         /* boot-arg ufsssd=1 (default 1) */
	bool vfs_attrs_logged;
	int bmajor, cmajor;
	dev_t bdev;
	bool ready;
} su;

static int
sweet_ufs_open(__unused dev_t dev, int flags, __unused int devtype, __unused struct proc *p)
{
	if (!su.ready) {
		return ENXIO;
	}
	return ((flags & FWRITE) && !su.root.writable) ? EROFS : 0;
}

static int
sweet_ufs_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static void
sweet_ufs_strategy(buf_t bp)
{
	int error = 0;
	caddr_t vaddr = NULL;
	uint64_t off = (uint64_t)buf_blkno(bp) * su.secsize;
	uint32_t count = buf_count(bp);
	uint64_t part_bytes = su.root.block_count * (uint64_t)UFS_BLOCK;
	bool rd = (buf_flags(bp) & B_READ) != 0;

	buf_setresid(bp, count);
	if (!rd && !su.root.writable) {
		error = EROFS;
		goto done;
	}
	if (off > part_bytes || count > part_bytes - off) {
		error = EINVAL;
		goto done;
	}
	if (count == 0) {
		goto done;
	}
	if (buf_map(bp, &vaddr)) {
		error = EIO;
		goto done;
	}

	error = sweet_ufs_ctrl_rw_bytes(su.root.lun, su.root.first_block, su.root.block_count,
	    off, vaddr, count, rd ? 0 : 1);
	if (!error) {
		buf_setresid(bp, 0);
	}
	buf_unmap(bp);

done:
	if (error) {
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
}

static int
sweet_ufs_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag,
    __unused struct proc *p, int is_char)
{
	uint32_t *f = (uint32_t *)data;
	uint64_t *o = (uint64_t *)data;
	uint32_t max_xfer = sweet_ufs_ctrl_max_transfer_bytes();
	uint32_t blk_sz = sweet_ufs_ctrl_block_size();
	uint32_t qd = sweet_ufs_ctrl_command_pool_size();

	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*f = su.secsize;
		return 0;
	case DKIOCSETBLOCKSIZE:
		if (is_char) {
			return ENODEV;
		}
		if (*f < DEV_BSIZE || *f > blk_sz || (*f & (*f - 1))) {
			return EINVAL;
		}
		su.secsize = *f;
		return 0;
	case DKIOCGETPHYSICALBLOCKSIZE:
		*f = blk_sz;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*o = su.root.block_count * blk_sz / su.secsize;
		return 0;
	case DKIOCISWRITABLE:
		*f = su.root.writable ? 1u : 0u;
		return 0;
	case DKIOCSYNCHRONIZE:
	case DKIOCSYNCHRONIZECACHE:
		if (!su.root.writable) {
			return 0;
		}
		return sweet_ufs_ctrl_sync_cache(su.root.lun, 0);
	case DKIOCGETTHROTTLEMASK:
		if (!su.ssd_attrs) {
			return ENOTTY;
		}
		*o = 1ull;
		return 0;
	case DKIOCISVIRTUAL:
		if (!su.ssd_attrs) {
			return ENOTTY;
		}
		*f = 0u;
		return 0;
	case DKIOCISSOLIDSTATE:
		if (!su.ssd_attrs) {
			return ENOTTY;
		}
		*f = 1u;
		return 0;
	case DKIOCGETFEATURES:
		if (!su.ssd_attrs) {
			return ENOTTY;
		}
		*f = 0u;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTREAD:
		*o = max_xfer / su.secsize;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTWRITE:
		*o = su.root.writable ? (max_xfer / su.secsize) : 0;
		return 0;
	case DKIOCGETMAXBYTECOUNTREAD:
		if (!su.ssd_attrs) {
			return ENOTTY;
		}
		*o = max_xfer;
		return 0;
	case DKIOCGETMAXBYTECOUNTWRITE:
		if (!su.ssd_attrs) {
			return ENOTTY;
		}
		*o = su.root.writable ? max_xfer : 0;
		return 0;
	case DKIOCGETMAXSEGMENTCOUNTREAD:
		*o = su.ssd_attrs ? (max_xfer / PAGE_SIZE) : 1;
		return 0;
	case DKIOCGETMAXSEGMENTCOUNTWRITE:
		*o = su.ssd_attrs ? (su.root.writable ? (max_xfer / PAGE_SIZE) : 0) : 1;
		return 0;
	case DKIOCGETMAXSEGMENTBYTECOUNTREAD:
		if (!su.ssd_attrs) {
			return ENOTTY;
		}
		*o = max_xfer;
		return 0;
	case DKIOCGETMAXSEGMENTBYTECOUNTWRITE:
		if (!su.ssd_attrs) {
			return ENOTTY;
		}
		*o = su.root.writable ? max_xfer : 0;
		return 0;
	case DKIOCGETMINSEGMENTALIGNMENTBYTECOUNT:
		if (!su.ssd_attrs) {
			return ENOTTY;
		}
		*o = su.secsize;
		return 0;
	case DKIOCGETCOMMANDPOOLSIZE:
		if (!su.ssd_attrs) {
			return ENOTTY;
		}
		*f = qd;
		if (!su.vfs_attrs_logged) {
			su.vfs_attrs_logged = true;
			printf("SWEET UFS: planID=U0 phase=vfs-attrs result=0 ssd=1 features=0x0 max-bytes=%u max-segs=%u align=%u qd=%u\n",
			    max_xfer, (unsigned)(max_xfer / PAGE_SIZE), su.secsize, qd);
		}
		return 0;
	default:
		return ENOTTY;
	}
}

static int
sweet_ufs_bioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	return sweet_ufs_ioctl(dev, cmd, data, flag, p, 0);
}

static int
sweet_ufs_cioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	return sweet_ufs_ioctl(dev, cmd, data, flag, p, 1);
}

static int
sweet_ufs_psize(__unused dev_t dev)
{
	return su.ready ? (int)MIN(su.root.block_count * UFS_BLOCK / su.secsize, INT_MAX) : -1;
}

static int
sweet_ufs_read(dev_t dev, struct uio *uio, __unused int ioflag)
{
	return physio(sweet_ufs_strategy, NULL, dev, B_READ, minphys, uio, (int)su.secsize);
}

static int
sweet_ufs_write(dev_t dev, struct uio *uio, __unused int ioflag)
{
	if (!su.root.writable) {
		return EROFS;
	}
	return physio(sweet_ufs_strategy, NULL, dev, B_WRITE, minphys, uio, (int)su.secsize);
}

static const struct bdevsw sweet_ufs_bdevsw = {
	.d_open     = sweet_ufs_open,
	.d_close    = sweet_ufs_close,
	.d_strategy = sweet_ufs_strategy,
	.d_ioctl    = sweet_ufs_bioctl,
	.d_dump     = eno_dump,
	.d_psize    = sweet_ufs_psize,
	.d_type     = D_DISK,
};

static const struct cdevsw sweet_ufs_cdevsw = {
	.d_open       = sweet_ufs_open,
	.d_close      = sweet_ufs_close,
	.d_read       = sweet_ufs_read,
	.d_write      = sweet_ufs_write,
	.d_ioctl      = sweet_ufs_cioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = D_DISK,
};

static int
sweet_ufs_init(void)
{
	int ssd_flag = 1;
	int error = sweet_ufs_ctrl_activate_root(&su.root, &ssd_flag);
	if (error) {
		printf("SWEET UFS: IOQcomUFS root activation failed (%d)\n", error);
		return error;
	}
	su.secsize = DEV_BSIZE;
	su.ssd_attrs = (ssd_flag != 0);
	su.vfs_attrs_logged = false;

	su.bmajor = bdevsw_add(-1, &sweet_ufs_bdevsw);
	if (su.bmajor < 0) {
		return ENXIO;
	}
	su.cmajor = cdevsw_add_with_bdev(-1, &sweet_ufs_cdevsw, su.bmajor);
	if (su.cmajor < 0) {
		return ENXIO;
	}
	su.bdev = makedev(su.bmajor, 0);
	devfs_make_node(su.bdev, DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "ufsroot0");
	devfs_make_node(makedev(su.cmajor, 0), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "rufsroot0");

	su.ready = true;
	printf("SWEET UFS: \"%s\" on LUN %u: first block 0x%llx, %llu MiB, %s (via IOQcomUFS)\n",
	    su.root.name, su.root.lun, su.root.first_block,
	    (su.root.block_count * UFS_BLOCK) >> 20,
	    su.root.writable ? "read-write" : "read-only");
	/* Persistent logging needs this partition and write bounds. */
	sweet_log_start();
	return 0;
}

/*
 * Persistent console log ("sweetlog"): 4 MiB ring written to the last
 * 4 MiB + 4 KiB of the writable root partition every ufslogsecs seconds.
 */
#define SWEET_LOG_SIZE          (4u << 20)
#define SWEET_LOG_BLOCKS        (1 + SWEET_LOG_SIZE / UFS_BLOCK)
#define SWEET_LOG_SECS          10u

static char sweet_log_ring[SWEET_LOG_SIZE] __attribute__((aligned(4096)));
static uint8_t sweet_log_scratch_blk[UFS_BLOCK] __attribute__((aligned(4096)));
static uint64_t _Atomic sweet_log_total;
static int sweet_log_chan;
static uint32_t sweet_log_secs = SWEET_LOG_SECS;

int
sweet_log_level_enabled(unsigned level)
{
	static volatile unsigned threshold = ~0u;
	unsigned current = __atomic_load_n(&threshold, __ATOMIC_ACQUIRE);
	if (current == ~0u) {
		int requested = 2;
		(void)PE_parse_boot_argn("sweetloglevel", &requested, sizeof(requested));
		if (requested < 0 || requested > 3) {
			requested = 2;
		}
		unsigned expected = ~0u;
		(void)__atomic_compare_exchange_n(&threshold, &expected,
		    (unsigned)requested, false, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE);
		current = __atomic_load_n(&threshold, __ATOMIC_ACQUIRE);
	}
	return level <= current;
}

extern void sweet_usb_log_notify(void);
void sweet_log_append(const char *c, int size);

void
sweet_log_append(const char *c, int size)
{
	if (size <= 0) {
		return;
	}
	uint64_t at = os_atomic_add_orig(&sweet_log_total, (uint64_t)size, relaxed);
	for (int i = 0; i < size; i++) {
		sweet_log_ring[(at + (uint64_t)i) % SWEET_LOG_SIZE] = c[i];
	}
	sweet_usb_log_notify();
}

uint32_t sweet_log_copy(uint64_t *pos, char *out, uint32_t max);

uint32_t
sweet_log_copy(uint64_t *pos, char *out, uint32_t max)
{
	uint64_t total = os_atomic_load(&sweet_log_total, relaxed);
	if (total - *pos > SWEET_LOG_SIZE) {
		*pos = total - SWEET_LOG_SIZE;
	}
	uint32_t n = (uint32_t)MIN((uint64_t)max, total - *pos);
	for (uint32_t i = 0; i < n; i++) {
		out[i] = sweet_log_ring[(*pos + i) % SWEET_LOG_SIZE];
	}
	*pos += n;
	return n;
}

uint64_t sweet_log_position(void);

uint64_t
sweet_log_position(void)
{
	return os_atomic_load(&sweet_log_total, relaxed);
}

void sweet_log_flush_now(void);

void
sweet_log_flush_now(void)
{
	wakeup(&sweet_log_chan);
}

struct sweet_log_header {
	char magic[8];
	uint32_t version, size;
	uint64_t total, seq;
};

static void
sweet_log_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint64_t base = su.root.first_block + su.root.block_count - SWEET_LOG_BLOCKS;
	uint64_t flushed = 0, seq = 0;
	uint32_t max_blks = sweet_ufs_ctrl_max_transfer_bytes() / UFS_BLOCK;

	printf("SWEET LOG: console log to the last %u KiB of the partition (block 0x%llx)\n",
	    SWEET_LOG_BLOCKS * UFS_BLOCK >> 10, base);
	for (;;) {
		(void)tsleep(&sweet_log_chan, PZERO, "sweetlog", hz * (int)sweet_log_secs);
		uint64_t total = os_atomic_load(&sweet_log_total, relaxed);
		if (total == flushed) {
			continue;
		}
		uint64_t pos = total - flushed >= SWEET_LOG_SIZE ? total - SWEET_LOG_SIZE : flushed;
		int error = 0;

		while (pos < total && !error) {
			uint32_t off = (uint32_t)(pos % SWEET_LOG_SIZE);
			uint32_t blk = off / UFS_BLOCK;
			uint64_t need = ((uint64_t)off % UFS_BLOCK + (total - pos) + UFS_BLOCK - 1) / UFS_BLOCK;
			uint32_t n = (uint32_t)MIN(MIN(need, (uint64_t)(SWEET_LOG_SIZE / UFS_BLOCK - blk)),
			    (uint64_t)max_blks);
			error = sweet_ufs_ctrl_write_blocks(su.root.lun, base + 1 + blk, n,
			    sweet_log_ring + (uint64_t)blk * UFS_BLOCK);
			pos += (uint64_t)(blk + n) * UFS_BLOCK - off;
		}
		if (!error) {
			struct sweet_log_header h = {
				.magic = { 'S', 'W', 'E', 'E', 'T', 'L', 'O', 'G' },
				.version = 1, .size = SWEET_LOG_SIZE, .total = total, .seq = ++seq,
			};
			bzero(sweet_log_scratch_blk, sizeof(sweet_log_scratch_blk));
			memcpy(sweet_log_scratch_blk, &h, sizeof(h));
			error = sweet_ufs_ctrl_write_blocks(su.root.lun, base, 1, sweet_log_scratch_blk);
		}
		if (!error) {
			error = sweet_ufs_ctrl_sync_cache(su.root.lun, 1);
		}
		if (error) {
			printf("SWEET LOG: write failed (%d), stopping\n", error);
			return;
		}
		if (seq == 1 || seq == 3 || seq == 6 || seq == 12) {
			sweet_ufs_stats_t st;
			if (sweet_ufs_ctrl_get_stats(&st) == 0) {
				printf("SWEET UFS: planID=U0 phase=perf-baseline seq=%llu rd=%llu/%lluKB/%llums(max=%lluus) wr=%llu/%lluKB/%llums(max=%lluus) sy=%llu/%llums(log=%llu/%llums) lk=%llu/%llums h=%llu,%llu,%llu,%llu,%llu\n",
				    seq, st.rd_cmds, st.rd_bytes >> 10, st.rd_us / 1000ull, st.rd_max_us,
				    st.wr_cmds, st.wr_bytes >> 10, st.wr_us / 1000ull, st.wr_max_us,
				    st.sync_cmds, st.sync_us / 1000ull, st.log_sync_cmds, st.log_sync_us / 1000ull,
				    st.lock_waits, st.lock_wait_us / 1000ull,
				    st.lat_hist[0], st.lat_hist[1], st.lat_hist[2], st.lat_hist[3], st.lat_hist[4]);
				printf("SWEET UFS: planID=U2 phase=irq-stats seq=%llu irq-cmds=%llu poll-cmds=%llu irqs=%llu spur=%llu err=%llu wcomb=%u irq-act=%u\n",
				    seq, st.irq_cmds, st.poll_cmds, st.irq_hits, st.irq_spurious,
				    st.irq_errors, st.desc_wcomb, st.irq_active);
				printf("SWEET UFS: planID=U3 phase=qd-sg-stats seq=%llu qd=%u max-inflight=%u sg=%llu/%lluKB bounce=%llu slot-waits=%llu lanes=%u/%u\n",
				    seq, st.queue_depth, st.max_inflight, st.sg_cmds, st.sg_bytes >> 10,
				    st.bounce_cmds, st.slot_waits, st.link_tx_lanes, st.link_rx_lanes);
			}
		}
		flushed = total;
	}
}

static bool
sweet_log_contains(const char *hay, const char *needle)
{
	size_t n = strlen(needle);
	for (; *hay; ++hay) {
		if (strncmp(hay, needle, n) == 0) {
			return true;
		}
	}
	return false;
}

static bool
sweet_log_wanted(const char *l)
{
	static const char * const keys[] = {
		"[ERROR] ", "[WARN] ",
		"CRASH ", "exited", "Exit", "failed", "Failed", "error", "Error",
		"panic", "SpringBoard", "xpcproxy", "fairplayd", "bluetoothd",
		"watchdog", "boot task", "mount", "fsck", "keybag", "AMFI", "abort",
		"timeout", "Timeout", "not found", "No such",
	};
	for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
		if (sweet_log_contains(l, keys[i])) {
			return true;
		}
	}
	return false;
}

static void
sweet_log_dump(void)
{
	uint32_t on = 0;
	if (!PE_parse_boot_argn("sweetlogdump", &on, sizeof(on)) || !on ||
	    !su.root.writable || su.root.block_count < 2 * SWEET_LOG_BLOCKS) {
		return;
	}
	uint64_t base = su.root.first_block + su.root.block_count - SWEET_LOG_BLOCKS;
	char line[256];
	unsigned len = 0, shown = 0, scanned = 0;
	printf("SWEET LOG: dumping the previous ring (block 0x%llx)\n", base + 1);
	for (uint32_t blk = 0; blk < SWEET_LOG_SIZE / UFS_BLOCK && shown < 400; blk++) {
		int error = sweet_ufs_ctrl_read_blocks(su.root.lun, base + 1 + blk, 1, sweet_log_scratch_blk);
		if (error) {
			printf("SWEET LOG: dump read failed (%d)\n", error);
			break;
		}
		for (uint32_t i = 0; i < UFS_BLOCK; ++i) {
			char c = (char)sweet_log_scratch_blk[i];
			if (c == '\n' || len == sizeof(line) - 1) {
				line[len] = 0;
				if (len) {
					++scanned;
					if (sweet_log_wanted(line)) {
						printf("LOGDUMP %s\n", line);
						if (++shown >= 400) {
							break;
						}
					}
				}
				len = 0;
			} else if (c != '\r') {
				line[len++] = c;
			}
		}
	}
	printf("SWEET LOG: dump end, %u shown of %u lines\n", shown, scanned);
}

static void
sweet_log_start(void)
{
	uint32_t on = 1;
	thread_t thread;

	sweet_log_dump();
	PE_parse_boot_argn("sweetlog", &on, sizeof(on));
	if (!on || !su.root.writable || su.root.block_count < 2 * SWEET_LOG_BLOCKS) {
		return;
	}
	PE_parse_boot_argn("ufslogsecs", &sweet_log_secs, sizeof(sweet_log_secs));
	if (sweet_log_secs == 0 || sweet_log_secs > 60) {
		sweet_log_secs = SWEET_LOG_SECS;
	}
	if (kernel_thread_start(sweet_log_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* Root device for rd=ufsroot0 (IOFindBSDRoot). */
int sweet_ufs_rootdev(dev_t *dev);

int
sweet_ufs_rootdev(dev_t *dev)
{
	if (!su.ready) {
		int error = sweet_ufs_init();
		if (error) {
			return error;
		}
	}
	*dev = su.bdev;
	return 0;
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
