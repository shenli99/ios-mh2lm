/*
 * SWEET internal UFS root device.
 *
 * The Qualcomm UFS host (UFSHCI 2.1) is left enabled with the link up by the
 * bootloader, which loaded our boot image from it. This driver reuses that
 * state: it points the transfer request list at its own memory (verifying the
 * host took it before ringing any doorbell) and issues polled SCSI commands,
 * one at a time, to LUN 0. It finds one GPT partition by name (boot-arg
 * ufsroot=, default "userdata") and exposes it as the BSD disk ufsroot0
 * (rufsroot0), with 512-byte logical sectors over the device's 4 KiB blocks.
 * Root on it with rd=ufsroot0.
 *
 * All DMA goes through one physically contiguous allocation (descriptors and
 * a 1 MiB bounce buffer); the host is not cache coherent, so caches are
 * cleaned/invalidated around each command.
 *
 * Writes are refused unless boot-arg ufsrw=1 is set. Every write is checked
 * against the partition bounds again right before it is issued, so nothing
 * outside the named partition can be written.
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
#include <kern/locks.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <libkern/libkern.h>
#include <machine/atomic.h>
#include "sweet_log_level.h"
#if defined(ARM64_BOARD_CONFIG_MH2LM)
extern int  sweet_ufshci_enable_ah8(void);
extern void sweet_ufshci_disable_ah8(const char *reason);
extern void sweet_ufshci_observe_is(uint32_t is_val);
#endif

extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
/* osfmk/arm/machine_routines.h, not exported to the BSD layer */
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
/* osfmk/arm/cpu_data.h, not exported to the BSD layer */
extern int get_preemption_level(void);
extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern int hz;
static void sweet_log_start(void);

#define REG_CAP         0x00
#define REG_IS          0x20
#define REG_IE          0x24
#define REG_HCS         0x30
#define REG_HCE         0x34
#define REG_UTRLBA      0x50
#define REG_UTRLBAU     0x54
#define REG_UTRLDBR     0x58
#define REG_UTRLCLR     0x5c
#define REG_UTRLRSR     0x60
#define REG_UIC_CMD     0x90
#define REG_UIC_ARG1    0x94
#define REG_UIC_ARG2    0x98
#define REG_UIC_ARG3    0x9c

#define HCS_DP          (1u << 0)
#define HCS_UTRLRDY     (1u << 1)
#define HCS_UCRDY       (1u << 3)
#define IS_UCCS         (1u << 10)
#define CAP_64AS        (1u << 24)              /* 64-bit DMA addressing */

#define UIC_CMD_DME_GET 0x01u
#define UIC_ARG_MIB(a)  (((uint32_t)(a) & 0xffffu) << 16)
#define UIC_TIMEOUT_NS  (50ull * NSEC_PER_MSEC)

#define UNIPRO_PA_AVAILTXDATALANES  0x1520u
#define UNIPRO_PA_AVAILRXDATALANES  0x1540u
#define UNIPRO_PA_ACTIVETXDATALANES 0x1560u
#define UNIPRO_PA_TXGEAR            0x1568u
#define UNIPRO_PA_HSSERIES          0x156au
#define UNIPRO_PA_PWRMODE           0x1571u
#define UNIPRO_PA_ACTIVERXDATALANES 0x1580u
#define UNIPRO_PA_RXGEAR            0x1583u
#define UNIPRO_PA_MAXRXHSGEAR       0x1587u

#define UFS_BLOCK       4096u
#define BOUNCE_SIZE     (1u << 20)
#define PRDT_CHUNK      (256u << 10)            /* PRDT byte count field: 18 bits */
#define PRDT_MAX        (BOUNCE_SIZE / PRDT_CHUNK)
#define CMD_TIMEOUT_NS  (5ull * NSEC_PER_SEC)
#define CMD_SPIN_NS     (50ull * NSEC_PER_USEC)
#define CMD_SLEEP_NS    (200ull * NSEC_PER_USEC)

struct utrd {
	uint32_t dw0, dw1, dw2, dw3;
	uint32_t ucdba, ucdbau;
	uint32_t resp;          /* [31:16] response UPIU offset, [15:0] length, DWORDs */
	uint32_t prdt;          /* [31:16] PRDT offset (DWORDs), [15:0] entries */
};

struct ucd {
	uint8_t cmd[512];
	uint8_t resp[512];
	struct {
		uint32_t addr_lo, addr_hi, rsvd, dbc;
	} prdt[PRDT_MAX];
};

/* Layout of the contiguous DMA allocation. */
#define DMA_UTRL        0x0000                  /* 1 KiB aligned */
#define DMA_UCD         0x1000                  /* 128 byte aligned */
#define DMA_BOUNCE      0x4000
#define DMA_SIZE        (DMA_BOUNCE + BOUNCE_SIZE)

static struct {
	vm_offset_t regs;
	vm_offset_t dma;                        /* kernel VA of the DMA allocation */
	uint64_t dma_pa;
	uint8_t lun;
	uint8_t tag;
	uint64_t first_block, nblocks;          /* partition, in 4 KiB device blocks */
	uint32_t secsize;                       /* logical sector size for the BSD layer */
	bool writable;                          /* boot-arg ufsrw=1 */
	bool cache;                             /* boot-arg ufscache=1 */
	bool wait;                              /* boot-arg ufswait=1 */
	bool ssd_attrs;                         /* boot-arg ufsssd=1 (default 1): MNTK_SSD + VFS ioctl attrs */
	bool vfs_attrs_logged;
	int bmajor, cmajor;
	dev_t bdev;
	bool ready;
	struct {
		uint64_t rd_cmds, rd_bytes, rd_us, rd_max_us;
		uint64_t wr_cmds, wr_bytes, wr_us, wr_max_us;
		uint64_t sync_cmds, sync_us, sync_max_us;
		uint64_t log_sync_cmds, log_sync_us;
		uint64_t lock_waits, lock_wait_us, lock_wait_max_us;
		uint64_t lat_hist[5]; /* <100us, <500us, <2ms, <10ms, >=10ms */
	} stats;
} su;

static LCK_GRP_DECLARE(sweet_ufs_grp, "sweet_ufs");
static LCK_MTX_DECLARE(sweet_ufs_lock, &sweet_ufs_grp);

static inline uint32_t
ufs_rd(uint32_t off)
{
	return *(volatile uint32_t *)(su.regs + off);
}

static inline void
ufs_wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(su.regs + off) = v;
}

static void
dma_sync(uint32_t off, uint32_t len)
{
	flush_dcache64((addr64_t)(su.dma_pa + off), len, TRUE);
}

static void
dma_clean(uint32_t off, uint32_t len)
{
	clean_dcache64((addr64_t)(su.dma_pa + off), len, TRUE);
}

/*
 * One SCSI command in slot 0, data (if any) to/from the bounce buffer
 * (to the device when write is set). Returns 0 or an errno.
 */
static int
ufs_scsi(const uint8_t *cdb, unsigned cdb_len, uint32_t len, bool write)
{
	struct utrd *utrd = (struct utrd *)(su.dma + DMA_UTRL);
	struct ucd *ucd = (struct ucd *)(su.dma + DMA_UCD);
	uint64_t ucd_pa = su.dma_pa + DMA_UCD, bounce_pa = su.dma_pa + DMA_BOUNCE;

	assert(len <= BOUNCE_SIZE);
	bzero(utrd, sizeof(*utrd));
	bzero(ucd, sizeof(*ucd));

	ucd->cmd[0] = 0x01;                     /* COMMAND UPIU */
	ucd->cmd[1] = len ? (write ? 0x20 : 0x40) : 0x00;      /* W: data out, R: data in */
	ucd->cmd[2] = su.lun;
	ucd->cmd[3] = ++su.tag;
	ucd->cmd[12] = (uint8_t)(len >> 24);
	ucd->cmd[13] = (uint8_t)(len >> 16);
	ucd->cmd[14] = (uint8_t)(len >> 8);
	ucd->cmd[15] = (uint8_t)len;
	memcpy(&ucd->cmd[16], cdb, cdb_len);

	/* DD: 1 = memory to device, 2 = device to memory. */
	utrd->dw0 = (1u << 28) | ((len ? (write ? 1u : 2u) : 0u) << 25) | (1u << 24);
	utrd->dw2 = 0x0f;                       /* OCS invalid until updated */
	utrd->ucdba = (uint32_t)ucd_pa;
	utrd->ucdbau = (uint32_t)(ucd_pa >> 32);
	utrd->resp = (512u / 4) << 16 | (512u / 4);
	if (len) {
		uint32_t n = 0;
		for (uint32_t done = 0; done < len; done += PRDT_CHUNK, n++) {
			uint32_t chunk = MIN(PRDT_CHUNK, len - done);
			ucd->prdt[n].addr_lo = (uint32_t)(bounce_pa + done);
			ucd->prdt[n].addr_hi = (uint32_t)((bounce_pa + done) >> 32);
			ucd->prdt[n].dbc = chunk - 1;
		}
		utrd->prdt = (1024u / 4) << 16 | n;
	}

	if (su.cache) {
		dma_clean(DMA_UTRL, sizeof(*utrd));
		dma_clean(DMA_UCD, 16 + cdb_len);
		dma_sync(DMA_UCD + offsetof(struct ucd, resp), sizeof(ucd->resp));
		if (len) {
			dma_clean(DMA_UCD + offsetof(struct ucd, prdt),
			    (utrd->prdt & 0xffff) * sizeof(ucd->prdt[0]));
		}
	} else {
		dma_sync(DMA_UTRL, sizeof(*utrd));
		dma_sync(DMA_UCD, sizeof(*ucd));
	}
	if (len) {
		if (su.cache && write) {
			dma_clean(DMA_BOUNCE, len);
		} else {
			dma_sync(DMA_BOUNCE, len);
		}
	}
	__builtin_arm_dsb(0xf);

	uint64_t cmd_t0 = mach_absolute_time();
	ufs_wr(REG_UTRLDBR, 1);
	uint64_t deadline;
	nanoseconds_to_absolutetime(CMD_TIMEOUT_NS, &deadline);
	deadline += cmd_t0;
	bool sleepable = su.wait && su.ready && ml_get_interrupts_enabled() &&
	    !ml_at_interrupt_context() && get_preemption_level() == 0;
	uint64_t spin_until = 0, sleep_interval = 0;
	if (sleepable) {
		nanoseconds_to_absolutetime(CMD_SPIN_NS, &spin_until);
		spin_until += mach_absolute_time();
		nanoseconds_to_absolutetime(CMD_SLEEP_NS, &sleep_interval);
	}
	while (ufs_rd(REG_UTRLDBR) & 1) {
		uint64_t now = mach_absolute_time();
		if (now > deadline) {
			ufs_wr(REG_UTRLCLR, ~1u);
#if defined(ARM64_BOARD_CONFIG_MH2LM)
			sweet_ufshci_disable_ah8("scsi-timeout");
#endif
			printf("SWEET UFS: command 0x%02x timed out\n", cdb[0]);
			return ETIMEDOUT;
		}
		if (sleepable && now >= spin_until) {
			uint64_t wake = now + MIN(sleep_interval, deadline - now);
			/* Keep the mutex: slot 0 and the bounce buffer are still owned. */
			if (assert_wait_deadline_with_leeway((event_t)&su.wait, THREAD_UNINT,
			    TIMEOUT_URGENCY_SYS_CRITICAL, wake, 0) == THREAD_WAITING) {
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			delay(1);
		}
	}
	__builtin_arm_dsb(0xf);
	uint32_t is_val = ufs_rd(REG_IS);
	ufs_wr(REG_IS, is_val);                  /* acknowledge completion status */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
	if (is_val & ((1u << 5) | (1u << 6))) {
		sweet_ufshci_observe_is(is_val);
	}
#endif

	dma_sync(DMA_UTRL, sizeof(*utrd));
	if (su.cache) {
		dma_sync(DMA_UCD + offsetof(struct ucd, resp), sizeof(ucd->resp));
	} else {
		dma_sync(DMA_UCD, sizeof(*ucd));
	}
	if (len && !(su.cache && write)) {
		dma_sync(DMA_BOUNCE, len);
	}

	uint32_t ocs = utrd->dw2 & 0xff;
	if (ocs || ucd->resp[0] != 0x21 || ucd->resp[6] || ucd->resp[7]) {
		printf("SWEET UFS: command 0x%02x failed: ocs 0x%x upiu 0x%x response 0x%x status 0x%x\n",
		    cdb[0], ocs, ucd->resp[0], ucd->resp[6], ucd->resp[7]);
		return EIO;
	}
	uint64_t cmd_ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - cmd_t0, &cmd_ns);
	uint64_t cmd_us = cmd_ns / 1000ull;
	if (cdb[0] == 0x28 || cdb[0] == 0x2a) {
		unsigned bucket = 4;
		if (cmd_us < 100ull) bucket = 0;
		else if (cmd_us < 500ull) bucket = 1;
		else if (cmd_us < 2000ull) bucket = 2;
		else if (cmd_us < 10000ull) bucket = 3;
		su.stats.lat_hist[bucket]++;
		if (cdb[0] == 0x28) {
			su.stats.rd_cmds++;
			su.stats.rd_bytes += len;
			su.stats.rd_us += cmd_us;
			if (cmd_us > su.stats.rd_max_us) su.stats.rd_max_us = cmd_us;
		} else {
			su.stats.wr_cmds++;
			su.stats.wr_bytes += len;
			su.stats.wr_us += cmd_us;
			if (cmd_us > su.stats.wr_max_us) su.stats.wr_max_us = cmd_us;
		}
	} else if (cdb[0] == 0x35) {
		su.stats.sync_cmds++;
		su.stats.sync_us += cmd_us;
		if (cmd_us > su.stats.sync_max_us) su.stats.sync_max_us = cmd_us;
	}
	return 0;
}

/* READ(10) of count device blocks at lba into the bounce buffer. */
static int
ufs_read_blocks(uint64_t lba, uint32_t count)
{
	if (lba > UINT32_MAX || count > BOUNCE_SIZE / UFS_BLOCK) {
		return EINVAL;
	}
	uint8_t cdb[10] = {
		0x28, 0,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0, (uint8_t)(count >> 8), (uint8_t)count, 0
	};
	return ufs_scsi(cdb, sizeof(cdb), count * UFS_BLOCK, false);
}

/*
 * WRITE(10) of count device blocks from the bounce buffer to lba. The range
 * must lie inside the partition: this is the only place data goes out.
 */
static int
ufs_write_blocks(uint64_t lba, uint32_t count)
{
	if (!su.writable || !su.nblocks || count == 0 || count > BOUNCE_SIZE / UFS_BLOCK ||
	    lba < su.first_block || lba - su.first_block >= su.nblocks ||
	    count > su.nblocks - (lba - su.first_block) || lba + count - 1 > UINT32_MAX) {
		printf("SWEET UFS: refusing write of %u blocks at 0x%llx\n", count, lba);
		return EPERM;
	}
	uint8_t cdb[10] = {
		0x2a, 0,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0, (uint8_t)(count >> 8), (uint8_t)count, 0
	};
	return ufs_scsi(cdb, sizeof(cdb), count * UFS_BLOCK, true);
}

static int
ufs_sync_cache(void)
{
	static const uint8_t cdb[10] = { 0x35 };       /* SYNCHRONIZE CACHE(10), whole LUN */
	return ufs_scsi(cdb, sizeof(cdb), 0, false);
}

static int
ufs_find_partition(const char *want)
{
	const uint8_t *b = (const uint8_t *)(su.dma + DMA_BOUNCE);
	int error = ufs_read_blocks(1, 1);
	if (error) {
		return error;
	}
	if (memcmp(b, "EFI PART", 8) != 0) {
		printf("SWEET UFS: LUN %u has no GPT\n", su.lun);
		return ENXIO;
	}
	uint64_t entry_lba;
	uint32_t nent, esz;
	memcpy(&entry_lba, b + 72, 8);
	memcpy(&nent, b + 80, 4);
	memcpy(&esz, b + 84, 4);
	if (esz != 128 || nent == 0 || nent * esz > BOUNCE_SIZE) {
		printf("SWEET UFS: unsupported GPT entries %u x %u\n", nent, esz);
		return ENXIO;
	}
	error = ufs_read_blocks(entry_lba, (nent * esz + UFS_BLOCK - 1) / UFS_BLOCK);
	if (error) {
		return error;
	}
	for (uint32_t i = 0; i < nent; i++) {
		const uint8_t *e = b + i * esz;
		char name[37];
		unsigned c;
		for (c = 0; c < 36; c++) {
			uint16_t ch = (uint16_t)(e[56 + 2 * c] | e[57 + 2 * c] << 8);
			if (ch == 0 || ch > 0x7f) {
				break;
			}
			name[c] = (char)ch;
		}
		name[c] = 0;
		if (strcmp(name, want) != 0) {
			continue;
		}
		uint64_t first, last;
		memcpy(&first, e + 32, 8);
		memcpy(&last, e + 40, 8);
		if (last < first) {
			return ENXIO;
		}
		su.first_block = first;
		su.nblocks = last - first + 1;
		return 0;
	}
	printf("SWEET UFS: no GPT partition named \"%s\"\n", want);
	return ENOENT;
}

/*
 * U0 read-only local UniPro DME_GET probe (no peer access, no mode change).
 * Must be called under sweet_ufs_lock with UTRLDBR == 0 and AH8 disabled.
 */
static int
ufs_dme_get(uint16_t attr, uint32_t *val_out)
{
	if (!val_out) {
		return EINVAL;
	}
	*val_out = 0;
	if (!(ufs_rd(REG_HCS) & HCS_UCRDY) || ufs_rd(REG_UTRLDBR) != 0) {
		return EBUSY;
	}
	ufs_wr(REG_IS, IS_UCCS);
	ufs_wr(REG_UIC_ARG1, UIC_ARG_MIB(attr));
	ufs_wr(REG_UIC_ARG2, 0);
	ufs_wr(REG_UIC_ARG3, 0);
	ufs_wr(REG_UIC_CMD, UIC_CMD_DME_GET);
	__builtin_arm_dsb(0xf);

	uint64_t deadline;
	nanoseconds_to_absolutetime(UIC_TIMEOUT_NS, &deadline);
	deadline += mach_absolute_time();
	while (!(ufs_rd(REG_IS) & IS_UCCS)) {
		if (mach_absolute_time() > deadline) {
			return ETIMEDOUT;
		}
		delay(1);
	}
	__builtin_arm_dsb(0xf);
	ufs_wr(REG_IS, IS_UCCS);
	uint32_t res = ufs_rd(REG_UIC_ARG2) & 0xffu;
	if (res != 0) {
		return EIO;
	}
	*val_out = ufs_rd(REG_UIC_ARG3);
	return 0;
}

static void
ufs_probe_unipro_link(void)
{
	uint32_t enabled = 1;
	PE_parse_boot_argn("ufsuicprobe", &enabled, sizeof(enabled));
	if (!enabled) {
		printf("SWEET UFS: planID=U0 phase=unipro-probe result=0 detail=skipped\n");
		return;
	}
	uint32_t tx_gear = 0, rx_gear = 0, max_hs = 0, series = 0;
	uint32_t act_tx = 0, act_rx = 0, avail_tx = 0, avail_rx = 0, pwrmode = 0;
	int first_err = 0, err;

	if ((err = ufs_dme_get(UNIPRO_PA_TXGEAR, &tx_gear)) && !first_err) first_err = err;
	if ((err = ufs_dme_get(UNIPRO_PA_RXGEAR, &rx_gear)) && !first_err) first_err = err;
	if ((err = ufs_dme_get(UNIPRO_PA_MAXRXHSGEAR, &max_hs)) && !first_err) first_err = err;
	if ((err = ufs_dme_get(UNIPRO_PA_HSSERIES, &series)) && !first_err) first_err = err;
	if ((err = ufs_dme_get(UNIPRO_PA_ACTIVETXDATALANES, &act_tx)) && !first_err) first_err = err;
	if ((err = ufs_dme_get(UNIPRO_PA_ACTIVERXDATALANES, &act_rx)) && !first_err) first_err = err;
	if ((err = ufs_dme_get(UNIPRO_PA_AVAILTXDATALANES, &avail_tx)) && !first_err) first_err = err;
	if ((err = ufs_dme_get(UNIPRO_PA_AVAILRXDATALANES, &avail_rx)) && !first_err) first_err = err;
	if ((err = ufs_dme_get(UNIPRO_PA_PWRMODE, &pwrmode)) && !first_err) first_err = err;

	printf("SWEET UFS: planID=U0 phase=unipro-probe result=%d tx-g=%u rx-g=%u max-hs=%u ser=%u lanes=%u/%u avail=%u/%u pwr=0x%x hcs=0x%x\n",
	    first_err, tx_gear, rx_gear, max_hs, series, act_tx, act_rx, avail_tx, avail_rx, pwrmode, ufs_rd(REG_HCS));
}

static int
ufs_take_over_host(void)
{
	uint32_t hce = ufs_rd(REG_HCE), hcs = ufs_rd(REG_HCS);
	if (!(hce & 1) || !(hcs & HCS_DP) || !(hcs & HCS_UTRLRDY)) {
		printf("SWEET UFS: host not ready (hce 0x%x hcs 0x%x)\n", hce, hcs);
		return ENXIO;
	}
	if (ufs_rd(REG_UTRLDBR)) {
		printf("SWEET UFS: requests outstanding from the bootloader\n");
		return EBUSY;
	}
	/* With RAM above 4 GiB (mkadt.py --highmem) the DMA memory can be there too. */
	if (((su.dma_pa + DMA_SIZE - 1) >> 32) && !(ufs_rd(REG_CAP) & CAP_64AS)) {
		printf("SWEET UFS: DMA memory at 0x%llx but the host has no 64-bit addressing\n",
		    su.dma_pa);
		return ENXIO;
	}
	ufs_wr(REG_IE, 0);                      /* polled operation */
	ufs_wr(REG_IS, ufs_rd(REG_IS));
	ufs_wr(REG_UTRLRSR, 0);
	uint64_t list = su.dma_pa + DMA_UTRL;
	ufs_wr(REG_UTRLBA, (uint32_t)list);
	ufs_wr(REG_UTRLBAU, (uint32_t)(list >> 32));
	ufs_wr(REG_UTRLRSR, 1);
	/* Never ring a doorbell unless the host uses our list. */
	if (ufs_rd(REG_UTRLBA) != (uint32_t)list || ufs_rd(REG_UTRLBAU) != (uint32_t)(list >> 32) ||
	    !(ufs_rd(REG_UTRLRSR) & 1)) {
		printf("SWEET UFS: host did not take our request list\n");
		return EIO;
	}
	return 0;
}

static int
sweet_ufs_open(__unused dev_t dev, int flags, __unused int devtype, __unused struct proc *p)
{
	if (!su.ready) {
		return ENXIO;
	}
	return ((flags & FWRITE) && !su.writable) ? EROFS : 0;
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
	uint64_t part_bytes = su.nblocks * UFS_BLOCK;

	bool rd = buf_flags(bp) & B_READ;

	buf_setresid(bp, count);
	if (!rd && !su.writable) {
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

	uint64_t lk_t0 = mach_absolute_time();
	lck_mtx_lock(&sweet_ufs_lock);
	uint64_t lk_ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - lk_t0, &lk_ns);
	uint64_t lk_us = lk_ns / 1000ull;
	if (lk_us >= 10ull) {
		su.stats.lock_waits++;
		su.stats.lock_wait_us += lk_us;
		if (lk_us > su.stats.lock_wait_max_us) {
			su.stats.lock_wait_max_us = lk_us;
		}
	}
	for (uint32_t done = 0; done < count;) {
		uint64_t pos = off + done;
		uint64_t lba = pos / UFS_BLOCK;
		uint32_t skip = (uint32_t)(pos % UFS_BLOCK);
		uint32_t want = MIN(count - done, BOUNCE_SIZE - skip);
		uint32_t blocks = (skip + want + UFS_BLOCK - 1) / UFS_BLOCK;
		void *bounce = (void *)(su.dma + DMA_BOUNCE);
		if (rd) {
			error = ufs_read_blocks(su.first_block + lba, blocks);
			if (!error) {
				memcpy(vaddr + done, (const char *)bounce + skip, want);
			}
		} else {
			/* Partial device blocks at either end: read, merge, write back. */
			if (skip || (want % UFS_BLOCK)) {
				error = ufs_read_blocks(su.first_block + lba, blocks);
			}
			if (!error) {
				memcpy((char *)bounce + skip, vaddr + done, want);
				error = ufs_write_blocks(su.first_block + lba, blocks);
			}
		}
		if (error) {
			break;
		}
		done += want;
		buf_setresid(bp, count - done);
	}
	lck_mtx_unlock(&sweet_ufs_lock);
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

	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*f = su.secsize;
		return 0;
	case DKIOCSETBLOCKSIZE:
		if (is_char) {
			return ENODEV;
		}
		if (*f < DEV_BSIZE || *f > UFS_BLOCK || (*f & (*f - 1))) {
			return EINVAL;
		}
		su.secsize = *f;
		return 0;
	case DKIOCGETPHYSICALBLOCKSIZE:
		*f = UFS_BLOCK;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*o = su.nblocks * UFS_BLOCK / su.secsize;
		return 0;
	case DKIOCISWRITABLE:
		*f = su.writable;
		return 0;
	case DKIOCSYNCHRONIZE:
	case DKIOCSYNCHRONIZECACHE: {
		if (!su.writable) {
			return 0;
		}
		lck_mtx_lock(&sweet_ufs_lock);
		int error = ufs_sync_cache();
		lck_mtx_unlock(&sweet_ufs_lock);
		return error;
	}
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
		*o = BOUNCE_SIZE / su.secsize;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTWRITE:
		*o = su.writable ? BOUNCE_SIZE / su.secsize : 0;
		return 0;
	case DKIOCGETMAXBYTECOUNTREAD:
		if (!su.ssd_attrs) {
			return ENOTTY;
		}
		*o = BOUNCE_SIZE;
		return 0;
	case DKIOCGETMAXBYTECOUNTWRITE:
		if (!su.ssd_attrs) {
			return ENOTTY;
		}
		*o = su.writable ? BOUNCE_SIZE : 0;
		return 0;
	case DKIOCGETMAXSEGMENTCOUNTREAD:
		*o = su.ssd_attrs ? (BOUNCE_SIZE / PAGE_SIZE) : 1;
		return 0;
	case DKIOCGETMAXSEGMENTCOUNTWRITE:
		*o = su.ssd_attrs ? (su.writable ? (BOUNCE_SIZE / PAGE_SIZE) : 0) : 1;
		return 0;
	case DKIOCGETMAXSEGMENTBYTECOUNTREAD:
		if (!su.ssd_attrs) {
			return ENOTTY;
		}
		*o = BOUNCE_SIZE;
		return 0;
	case DKIOCGETMAXSEGMENTBYTECOUNTWRITE:
		if (!su.ssd_attrs) {
			return ENOTTY;
		}
		*o = su.writable ? BOUNCE_SIZE : 0;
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
		*f = 1u;
		if (!su.vfs_attrs_logged) {
			su.vfs_attrs_logged = true;
			printf("SWEET UFS: planID=U0 phase=vfs-attrs result=0 ssd=1 features=0x0 max-bytes=%u max-segs=%u align=%u qd=1\n",
			    BOUNCE_SIZE, (unsigned)(BOUNCE_SIZE / PAGE_SIZE), su.secsize);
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
	return su.ready ? (int)MIN(su.nblocks * UFS_BLOCK / su.secsize, INT_MAX) : -1;
}

static int
sweet_ufs_read(dev_t dev, struct uio *uio, __unused int ioflag)
{
	return physio(sweet_ufs_strategy, NULL, dev, B_READ, minphys, uio, (int)su.secsize);
}

static int
sweet_ufs_write(dev_t dev, struct uio *uio, __unused int ioflag)
{
	if (!su.writable) {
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
	DTEntry node;
	uintptr_t const *reg = NULL;
	unsigned int size = 0;
	char want[64] = "userdata";
	int error;

	if (SecureDTLookupEntry(NULL, "/sweet-ufs", &node) != kSuccess ||
	    SecureDTGetProperty(node, "reg", (void const **)&reg, &size) != kSuccess ||
	    size < 2 * sizeof(uintptr_t)) {
		printf("SWEET UFS: no /sweet-ufs node in the device tree\n");
		return ENXIO;
	}
	PE_parse_boot_argn("ufsroot", want, sizeof(want));
	uint32_t rw = 0;
	PE_parse_boot_argn("ufsrw", &rw, sizeof(rw));
	uint32_t cache = 0, wait = 0, ssd = 1;
	PE_parse_boot_argn("ufscache", &cache, sizeof(cache));
	PE_parse_boot_argn("ufswait", &wait, sizeof(wait));
	PE_parse_boot_argn("ufsssd", &ssd, sizeof(ssd));
	su.cache = (cache == 1);
	su.wait = (wait == 1);
	su.ssd_attrs = (ssd != 0);
	su.vfs_attrs_logged = false;

	su.regs = ml_io_map(reg[0], reg[1]);
	if (kmem_alloc_contig(kernel_map, &su.dma, DMA_SIZE, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("SWEET UFS: no contiguous DMA memory\n");
		return ENOMEM;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)su.dma);
	if (!pn) {
		return ENOMEM;
	}
	su.dma_pa = ptoa_64(pn);
	su.lun = 0;
	su.secsize = DEV_BSIZE;

	lck_mtx_lock(&sweet_ufs_lock);
	error = ufs_take_over_host();
	if (!error) {
		ufs_probe_unipro_link();
		static const uint8_t tur[6] = { 0x00 };
		/* The first command after the bootloader may report a unit attention. */
		for (int i = 0; i < 3 && (error = ufs_scsi(tur, sizeof(tur), 0, false)); i++) {
		}
	}
	if (!error) {
		error = ufs_find_partition(want);
	}
	lck_mtx_unlock(&sweet_ufs_lock);
	if (error) {
		return error;
	}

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
	/* Only now, with the partition bounds known, can writes be allowed. */
	su.writable = (rw != 0);
	su.ready = true;
	printf("SWEET UFS: \"%s\" on LUN %u: first block 0x%llx, %llu MiB, %s, DMA at 0x%llx\n",
	    want, su.lun, su.first_block, su.nblocks * UFS_BLOCK >> 20,
	    su.writable ? "read-write" : "read-only", su.dma_pa);
	/* Persistent logging needs this partition and write bounds. */
	sweet_log_start();
#if defined(ARM64_BOARD_CONFIG_MH2LM)
	(void)sweet_ufshci_enable_ah8();
#endif
	return 0;
}

/*
 * Persistent console log ("sweetlog"). Filming the phone screen is the only
 * other way to see the console, so every character that reaches the
 * console (kernel printf and /dev/console writes of daemons, both through
 * _cnputs) is also kept in a 4 MiB ring, and once the partition is known
 * and writable a thread copies new ring blocks to the LAST 4 MiB + 4 KiB of
 * the partition every ufslogsecs seconds (default 10), far behind the HFS
 * image at its start. Device block 0 of that area is a header:
 *   "SWEETLOG" | u32 version 1 | u32 ring size | u64 total bytes written
 *   | u64 flush sequence
 * ring offset of byte n = n % ring size. Read it from a recovery with
 * tools/sweet-log-pull.sh. Disabled with boot-arg sweetlog=0.
 */
#define SWEET_LOG_SIZE          (4u << 20)
#define SWEET_LOG_BLOCKS        (1 + SWEET_LOG_SIZE / UFS_BLOCK)
#define SWEET_LOG_SECS          10u

static char sweet_log_ring[SWEET_LOG_SIZE];
static uint64_t _Atomic sweet_log_total;
static int sweet_log_chan;
static uint32_t sweet_log_secs = SWEET_LOG_SECS;

/* Boot argument 0=ERROR, 1=WARN, 2=INFO (default), 3=DEBUG. This only
 * filters Sweet driver call sites; XNU and userspace keep their own logs. */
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

/* Called for all console output, any context: never blocks. */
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

/*
 * Copy console bytes [*pos, total) (at most max) for live log streaming
 * (sweet_usb.c). A reader that fell more than the ring behind skips ahead.
 * Returns the byte count; *pos advances.
 */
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
	uint64_t base = su.first_block + su.nblocks - SWEET_LOG_BLOCKS;
	uint64_t flushed = 0, seq = 0;
	void *bounce = (void *)(su.dma + DMA_BOUNCE);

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

		lck_mtx_lock(&sweet_ufs_lock);
		while (pos < total && !error) {
			uint32_t off = (uint32_t)(pos % SWEET_LOG_SIZE);
			uint32_t blk = off / UFS_BLOCK;
			uint64_t need = ((uint64_t)off % UFS_BLOCK + (total - pos) + UFS_BLOCK - 1) / UFS_BLOCK;
			uint32_t n = (uint32_t)MIN(MIN(need, (uint64_t)(SWEET_LOG_SIZE / UFS_BLOCK - blk)),
			    (uint64_t)(BOUNCE_SIZE / UFS_BLOCK));
			memcpy(bounce, sweet_log_ring + (uint64_t)blk * UFS_BLOCK, n * UFS_BLOCK);
			error = ufs_write_blocks(base + 1 + blk, n);
			pos += (uint64_t)(blk + n) * UFS_BLOCK - off;
		}
		if (!error) {
			struct sweet_log_header h = {
				.magic = { 'S', 'W', 'E', 'E', 'T', 'L', 'O', 'G' },
				.version = 1, .size = SWEET_LOG_SIZE, .total = total, .seq = ++seq,
			};
			bzero(bounce, UFS_BLOCK);
			memcpy(bounce, &h, sizeof(h));
			error = ufs_write_blocks(base, 1);
		}
		if (!error) {
			uint64_t ls_t0 = mach_absolute_time();
			error = ufs_sync_cache();
			if (!error) {
				uint64_t ls_ns = 0;
				absolutetime_to_nanoseconds(mach_absolute_time() - ls_t0, &ls_ns);
				su.stats.log_sync_cmds++;
				su.stats.log_sync_us += ls_ns / 1000ull;
			}
		}
		bool emit_perf = (!error && (seq == 1 || seq == 3 || seq == 6 || seq == 12));
		uint64_t p_rd_c = 0, p_rd_kb = 0, p_rd_ms = 0, p_rd_max = 0;
		uint64_t p_wr_c = 0, p_wr_kb = 0, p_wr_ms = 0, p_wr_max = 0;
		uint64_t p_sy_c = 0, p_sy_ms = 0, p_ls_c = 0, p_ls_ms = 0;
		uint64_t p_lk_c = 0, p_lk_ms = 0, p_h[5] = { 0 };
		if (emit_perf) {
			p_rd_c = su.stats.rd_cmds;
			p_rd_kb = su.stats.rd_bytes >> 10;
			p_rd_ms = su.stats.rd_us / 1000ull;
			p_rd_max = su.stats.rd_max_us;
			p_wr_c = su.stats.wr_cmds;
			p_wr_kb = su.stats.wr_bytes >> 10;
			p_wr_ms = su.stats.wr_us / 1000ull;
			p_wr_max = su.stats.wr_max_us;
			p_sy_c = su.stats.sync_cmds;
			p_sy_ms = su.stats.sync_us / 1000ull;
			p_ls_c = su.stats.log_sync_cmds;
			p_ls_ms = su.stats.log_sync_us / 1000ull;
			p_lk_c = su.stats.lock_waits;
			p_lk_ms = su.stats.lock_wait_us / 1000ull;
			for (unsigned i = 0; i < 5; i++) {
				p_h[i] = su.stats.lat_hist[i];
			}
		}
		lck_mtx_unlock(&sweet_ufs_lock);
		if (error) {
			printf("SWEET LOG: write failed (%d), stopping\n", error);
			return;
		}
		if (emit_perf) {
			printf("SWEET UFS: planID=U0 phase=perf-baseline seq=%llu rd=%llu/%lluKB/%llums(max=%lluus) wr=%llu/%lluKB/%llums(max=%lluus) sy=%llu/%llums(log=%llu/%llums) lk=%llu/%llums h=%llu,%llu,%llu,%llu,%llu\n",
			    seq, p_rd_c, p_rd_kb, p_rd_ms, p_rd_max,
			    p_wr_c, p_wr_kb, p_wr_ms, p_wr_max,
			    p_sy_c, p_sy_ms, p_ls_c, p_ls_ms,
			    p_lk_c, p_lk_ms, p_h[0], p_h[1], p_h[2], p_h[3], p_h[4]);
		}
		flushed = total;
	}
}

/*
 * Boot-arg sweetlogdump=1: read the persistent ring left by the previous
 * boot and print the lines worth photographing (crashes, exit reasons,
 * failures, boot tasks). The ring is otherwise only readable through EDL or
 * a recovery, neither of which is available on this device.
 */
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
	    !su.writable || su.nblocks < 2 * SWEET_LOG_BLOCKS) {
		return;
	}
	uint64_t base = su.first_block + su.nblocks - SWEET_LOG_BLOCKS;
	uint8_t *buf = (uint8_t *)(su.dma + DMA_BOUNCE);
	char line[256];
	unsigned len = 0, shown = 0, scanned = 0;
	const uint32_t per = 16;	/* 64 KiB per READ(10) */
	printf("SWEET LOG: dumping the previous ring (block 0x%llx)\n", base + 1);
	for (uint32_t blk = 0; blk < SWEET_LOG_SIZE / UFS_BLOCK && shown < 400; blk += per) {
		lck_mtx_lock(&sweet_ufs_lock);
		int error = ufs_read_blocks(base + 1 + blk, per);
		lck_mtx_unlock(&sweet_ufs_lock);
		if (error) {
			printf("SWEET LOG: dump read failed (%d)\n", error);
			break;
		}
		for (uint32_t i = 0; i < per * UFS_BLOCK; ++i) {
			char c = (char)buf[i];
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
	if (!on || !su.writable || su.nblocks < 2 * SWEET_LOG_BLOCKS) {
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
