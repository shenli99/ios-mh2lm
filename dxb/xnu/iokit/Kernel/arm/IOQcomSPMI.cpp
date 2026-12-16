/*
 * Qualcomm SM8150 SPMI PMIC-arb v5 Transport, Charger/ADC5/FG Protocol &
 * Reboot-to-Fastboot Hook (C++).
 *
 * Folded from bsd/dev/sweet_spmi.c into iokit/Kernel/arm/IOQcomSPMI.cpp so
 * all arbiter/ADC5/FG/reboot state lives inside SweetSpmiArbiter with zero
 * file-scope mutable globals.
 *
 * Safety & protocol guarantees preserved verbatim:
 *   - Observer API remains read-only; keys and mux IRQ writes share its lock.
 *   - MH2LM charger table permits bounded, verified configuration RMW only.
 *   - Disjoint APIDs do not exempt commands from controller serialization.
 *   - PM8150B Gen4 FG DMA errors (MEM_IF_DMA_STS bits [2:1] = 0x6) are cleared
 *     via verified CLEAR_LOG (0x4371 bit 0 low->high->low) both at startup and
 *     on transient runtime contention (matching LG G8X fg_clear_dma_errors_if_any),
 *     failing closed (fFgFailed = true) if clear verification fails or 3
 *     consecutive sessions hit DMA errors without a clean read.
 */
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_SWEET)

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

extern "C" {
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <machine/machine_routines.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <kern/clock.h>
#include <pexpert/arm64/sweet_dev.h>
#include "../../../bsd/dev/sweet_spmi.h"
#include "../../../bsd/dev/sweet_adc5.h"
#include "../../../bsd/dev/sweet_charger.h"
vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
void ml_io_unmap(vm_offset_t, vm_size_t);
}

#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

namespace {

constexpr uint32_t kSpCorePa          = SWEET_DEV_SPMI_CORE_PA;
constexpr uint32_t kSpChnlsPa         = SWEET_DEV_SPMI_CHNLS_PA;
constexpr uint32_t kSpObsPa           = SWEET_DEV_SPMI_OBS_PA;
constexpr uint32_t kSpIntrPa          = SWEET_DEV_SPMI_INTR_PA;
constexpr uint32_t kSpCfgPa           = SWEET_DEV_SPMI_CFG_PA;
constexpr uint16_t kSpNoApid          = 0xffffu;
constexpr uint32_t kSpApidMapOff      = 0x900u;
constexpr uint32_t kSpOwnershipOff    = 0x700u;
constexpr uint32_t kSpChnlsApidStride = 0x10000u;
constexpr uint32_t kSpAccEnableOff    = 0x100u;
constexpr uint32_t kSpIrqStatusOff    = 0x104u;
constexpr uint32_t kSpIrqOwnerBit     = 0x01000000u;
constexpr unsigned kSpFgMaxConsecErr  = 3u;

#if defined(ARM64_BOARD_CONFIG_MH2LM)
struct SpChargerRegister {
	uint16_t addr;
	uint8_t  writeMask;
};

constexpr SpChargerRegister kChargerRegisters[] = {
	{0x1006, 0}, {0x1007, 0}, {0x100b, 0}, {0x100d, 0},
	{0x1042, 0x01}, {0x1043, 0x01}, {0x1051, 0},
	{0x1061, 0xff}, {0x1067, 0}, {0x1068, 0}, {0x1069, 0}, {0x106a, 0},
	{0x106b, 0}, {0x106c, 0}, {0x1070, 0xff}, {0x1072, 0},
	{0x107d, 0}, {0x107e, 0}, {0x107f, 0}, {0x1090, 0},
	{0x1107, 0}, {0x1108, 0}, {0x110b, 0},
	{0x1307, 0}, {0x1308, 0}, {0x1310, 0},
	{0x1340, 0x01}, {0x1342, 0x01}, {0x1362, 0}, {0x1365, 0x10},
	{0x1366, 0x07}, {0x1370, 0xff}, {0x1380, 0x9c},
	/* Only these Type-C status bytes; no peripheral-wide permission. */
	{0x1506, 0}, {0x1507, 0}, {0x1509, 0}, {0x150b, 0}, {0x150d, 0},
	{0x1610, 0}, {0x1648, 0x18}, {0x1651, 0xc2}, {0x1653, 0xff}, {0x1661, 0}, {0x1690, 0}
};

constexpr unsigned kAdc5SavedAddr[6] = {0x3142, 0x3143, 0x3144, 0x3145, 0x3146, 0x3744};
constexpr unsigned kAdc5SavedMask[6] = {0x7c, 0x07, 0xff, 0x0f, 0x80, 0xff};

struct SpFgSession {
	unsigned    addr;
	const char *operation;
	int         error;
};
#endif /* ARM64_BOARD_CONFIG_MH2LM */

class SweetSpmiArbiter {
public:
	static SweetSpmiArbiter &shared(void) { return sInstance; }

	int  init(void);
	int  read(unsigned sid, unsigned addr, uint8_t *out);
	void irqLock(void);
	void irqAckLock(void);
	void irqUnlock(void);
	int  rwPoisonedLocked(unsigned apid) const;
	void rwPoisonLocked(unsigned apid);
	void irqDiag(void);
	void irqDiagSource(unsigned sid, unsigned peripheral, const char *name);
	void irqDiagSourceParts(unsigned sid, unsigned peripheral, const char *name, unsigned parts);

#if defined(ARM64_BOARD_CONFIG_MH2LM)
	int  chargerGetRoute(unsigned sid, unsigned addr, struct sweet_spmi_charger_route *out);
	int  chargerRead(unsigned sid, unsigned addr, uint8_t *out);
	int  chargerUpdate(unsigned sid, unsigned addr, unsigned mask, unsigned value, uint8_t *verified);
	int  chargerPetWatchdog(void);
	int  batteryIrqRead(unsigned peripheral, unsigned offset, uint8_t *out);
	int  adc5Inspect(struct sweet_adc5_preflight *out);
	int  adc5IrqRead(unsigned offset, uint8_t *out);
	int  adc5CaptureFault(struct sweet_adc5_fault *out);
	int  adc5Begin(struct sweet_adc5_session *session, enum sweet_adc5_channel channel);
	int  adc5Advance(struct sweet_adc5_session *session, enum sweet_adc5_cause cause,
	         struct sweet_adc5_measurement *out);
	int  adc5Abort(struct sweet_adc5_session *session);
	int  watchdogCaptureFault(struct sweet_watchdog_fault *out);
	int  fgRead(unsigned field, uint16_t *out);
	int  fgReadProfile(struct sweet_fg_profile *out);
	int  handleRebootModeSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req);
	void prepareFastbootReboot(void);
#endif

private:
	static SweetSpmiArbiter sInstance;

	vm_offset_t fCore = 0;
	vm_offset_t fObs = 0;
	vm_offset_t fCfg = 0;
	IOLock     *fLock = NULL;
	unsigned    fAckWaiters = 0;
	unsigned    fCount = 0;
	bool        fAttempted = false;
	bool        fReady = false;
	bool        fPoisoned[512] = {};
	bool        fRwPoisoned[512] = {};

#if defined(ARM64_BOARD_CONFIG_MH2LM)
	struct sweet_adc5_session *fAdc5Owner = NULL;
	bool        fAdc5Failed = false;

	IOLock     *fFgLock = NULL;
	bool        fFgFailed = false;
	bool        fFgDmaPrepared = false;
	unsigned    fFgDmaRecoveries = 0;
	unsigned    fFgConsecDmaErr = 0;
	bool        fFgRouteReported = false;
	int         fFgLastError[5] = {};
	unsigned    fFgLastAddr[5] = {};
	const char *fFgLastOperation[5] = {};

	volatile int fRebootFastboot = 0;
#endif

	static uint32_t rd32(vm_offset_t base, unsigned off)
	{
		uint32_t value = *(volatile uint32_t *)(base + off);
		__asm__ volatile("dmb oshld" ::: "memory");
		return value;
	}

	static void wr32(vm_offset_t base, unsigned off, uint32_t value)
	{
		__asm__ volatile("dmb oshst" ::: "memory");
		*(volatile uint32_t *)(base + off) = value;
		__asm__ volatile("dsb osh" ::: "memory");
	}

	static uint64_t nowNs(void)
	{
		uint64_t ticks = 0, ns = 0;
		clock_get_uptime(&ticks);
		absolutetime_to_nanoseconds(ticks, &ns);
		return ns;
	}

	IOLock  *getLock(void);
	int      initializeLocked(void);
	uint16_t findApid(unsigned ppid) const;
	void     irqDiagPeripheral(unsigned sid, unsigned peripheral, const char *name, unsigned parts) const;

#if defined(ARM64_BOARD_CONFIG_MH2LM)
	static const SpChargerRegister *findChargerRegister(unsigned sid, unsigned addr);
	int  chargerRouteLocked(unsigned sid, unsigned addr, struct sweet_spmi_charger_route *out) const;
	int  chargerWait(vm_offset_t lane) const;
	int  chargerReadLocked(unsigned apid, unsigned addr, uint8_t *out);
	int  observerReadLocked(unsigned sid, unsigned addr, uint8_t *out);
	int  updateOwnedLocked(unsigned sid, unsigned addr, unsigned mask, unsigned value, uint8_t *verified);
	int  updateOwned(unsigned sid, unsigned addr, unsigned mask, unsigned value, uint8_t *verified);

	void adc5RouteLocked(unsigned peripheral, struct sweet_adc5_route *out) const;
	int  adc5ReadLocked(unsigned addr, uint8_t *out);
	int  adc5CaptureFaultLocked(struct sweet_adc5_fault *out, uint64_t entered);
	void adc5SaveFaultLocked(struct sweet_adc5_session *session);
	int  adc5SetLocked(struct sweet_adc5_session *session, unsigned index, unsigned value);
	int  adc5TriggerLocked(struct sweet_adc5_session *session);
	int  adc5RestoreLocked(struct sweet_adc5_session *session);
	int  adc5LaunchLocked(struct sweet_adc5_session *session, bool ground);

	static int fgRecord(SpFgSession *session, unsigned addr, const char *operation, int result);
	void fgRouteDiagnostics(void);
	int  fgByte(SpFgSession *session, unsigned addr, uint8_t *out);
	int  fgUpdate(SpFgSession *session, unsigned addr, unsigned mask, unsigned value);
	int  fgRequireWriter(SpFgSession *session, unsigned addr);
	int  fgDmaCommandLocked(unsigned apid, vm_offset_t channel, uint8_t value);
	int  fgPrepareDma(SpFgSession *session);
	int  fgRelease(SpFgSession *session);
	int  fgReadFixed(unsigned field, uint16_t *out, struct sweet_fg_profile *profile);
#endif
};

SweetSpmiArbiter SweetSpmiArbiter::sInstance;

uint16_t
SweetSpmiArbiter::findApid(unsigned ppid) const
{
	uint16_t found = kSpNoApid;
	for (unsigned i = 0; i < fCount; ++i) {
		uint32_t map = rd32(fCore, kSpApidMapOff + 4u * i);
		if (!map || ((map >> 8) & 0xfffu) != ppid) {
			continue;
		}
		unsigned owner = rd32(fCfg, kSpOwnershipOff + 4u * i) & 7u;
		if (found == kSpNoApid || owner == 0u) {
			found = (uint16_t)i;
		}
	}
	return found;
}

void
SweetSpmiArbiter::irqDiagPeripheral(unsigned sid, unsigned peripheral, const char *name,
    unsigned parts) const
{
	unsigned ppid = (sid << 8) | peripheral;
	bool found = false;
	vm_offset_t intr = 0;
	if ((parts & SWEET_SPMI_IRQ_DIAG_ROUTE_OWNER) != 0u) {
		intr = ml_io_map(kSpIntrPa, 0x1000u);
		if (!intr) {
			SWEET_LOG_WARN("SWEET SPMI IRQ: %s ppid=%#x intr mapping failed\n", name, ppid);
			return;
		}
	}
	for (unsigned apid = 0; apid < fCount; ++apid) {
		uint32_t map = rd32(fCore, kSpApidMapOff + 4u * apid);
		if (!map || ((map >> 8) & 0xfffu) != ppid) {
			continue;
		}
		found = true;
		unsigned owner = rd32(fCfg, kSpOwnershipOff + 4u * apid) & 7u;
		unsigned ownerWord = apid >> 5;
		unsigned ownerBit = apid & 31u;
		uint32_t ownerMask = 0, enable = 0, status = 0;
		if ((parts & SWEET_SPMI_IRQ_DIAG_ROUTE_OWNER) != 0u) {
			ownerMask = rd32(intr, 4u * ownerWord);
		}
		if ((parts & (SWEET_SPMI_IRQ_DIAG_ROUTE_CHANNEL |
		    SWEET_SPMI_IRQ_DIAG_ROUTE_ENABLE |
		    SWEET_SPMI_IRQ_DIAG_ROUTE_STATUS)) != 0u &&
		    (owner != 0u || (map & kSpIrqOwnerBit) == 0u)) {
			SWEET_LOG_INFO("SWEET SPMI IRQ: %s ppid=%#x apid=%u channel skipped owner=%u irq-owner=%u (EE0 IRQ owner required)\n",
			    name, ppid, apid, owner, (map & kSpIrqOwnerBit) ? 1 : 0);
			continue;
		}
		if ((parts & (SWEET_SPMI_IRQ_DIAG_ROUTE_CHANNEL |
		    SWEET_SPMI_IRQ_DIAG_ROUTE_ENABLE |
		    SWEET_SPMI_IRQ_DIAG_ROUTE_STATUS)) != 0u) {
			vm_offset_t chnls = ml_io_map(
			    kSpChnlsPa + kSpChnlsApidStride * apid, 0x1000u);
			if (!chnls) {
				SWEET_LOG_WARN("SWEET SPMI IRQ: %s ppid=%#x apid=%u chnls mapping failed\n",
				    name, ppid, apid);
				continue;
			}
			if ((parts & SWEET_SPMI_IRQ_DIAG_ROUTE_ENABLE) != 0u) {
				enable = rd32(chnls, kSpAccEnableOff);
			}
			if ((parts & SWEET_SPMI_IRQ_DIAG_ROUTE_STATUS) != 0u) {
				status = rd32(chnls, kSpIrqStatusOff);
			}
		}
		SWEET_LOG_INFO("SWEET SPMI IRQ: %s route-parts=%#x ppid=%#x apid=%u map=%#x owner=%u "
		    "irq-owner=%u owner-word=%u owner-mask=%#x owner-bit=%u active=%u "
		    "acc-enable=%#x irq-status=%#x\n", name, parts, ppid, apid, map, owner,
		    (map & kSpIrqOwnerBit) ? 1 : 0, ownerWord, ownerMask, ownerBit,
		    (ownerMask >> ownerBit) & 1u, enable, status);
	}
	if (!found) {
		SWEET_LOG_WARN("SWEET SPMI IRQ: %s ppid=%#x has no APID mapping\n", name, ppid);
	}
}

void
SweetSpmiArbiter::irqDiag(void)
{
	if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE)) {
		SWEET_LOG_WARN("SWEET SPMI IRQ: skipped; arbiter is not ready\n");
		return;
	}
	irqLock();
	SWEET_LOG_INFO("SWEET SPMI IRQ: PMIC-arb v5 read-only preflight; no GIC handler, no enable, no clear\n");
	irqDiagPeripheral(2u, 0x13u, "usbin", SWEET_SPMI_IRQ_DIAG_ROUTE_ALL);
	irqDiagPeripheral(2u, 0x10u, "chgr", SWEET_SPMI_IRQ_DIAG_ROUTE_ALL);
	irqUnlock();
}

void
SweetSpmiArbiter::irqDiagSource(unsigned sid, unsigned peripheral, const char *name)
{
	irqDiagSourceParts(sid, peripheral, name, SWEET_SPMI_IRQ_DIAG_ROUTE_ALL);
}

void
SweetSpmiArbiter::irqDiagSourceParts(unsigned sid, unsigned peripheral,
    const char *name, unsigned parts)
{
	parts &= SWEET_SPMI_IRQ_DIAG_ROUTE_ALL;
	if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE)) {
		SWEET_LOG_WARN("SWEET SPMI IRQ: %s skipped; arbiter is not ready\n",
		    name ? name : "source");
		return;
	}
	if (sid > 15u || peripheral > 0xffu) {
		SWEET_LOG_WARN("SWEET SPMI IRQ: %s invalid sid=%u peripheral=%#x\n",
		    name ? name : "source", sid, peripheral);
		return;
	}
	if (!parts) {
		SWEET_LOG_INFO("SWEET SPMI IRQ: %s requested no route parts\n",
		    name ? name : "source");
		return;
	}
	irqLock();
	SWEET_LOG_INFO("SWEET SPMI IRQ: %s read-only route parts=%#x; no GIC handler, no enable, no clear\n",
	    name ? name : "source", parts);
	irqDiagPeripheral(sid, peripheral, name ? name : "source", parts);
	irqUnlock();
}

IOLock *
SweetSpmiArbiter::getLock(void)
{
	IOLock *lock = __atomic_load_n(&fLock, __ATOMIC_ACQUIRE);
	if (!lock) {
		IOLock *candidate = IOLockAlloc();
		if (!candidate) {
			return NULL;
		}
		IOLock *expected = NULL;
		if (__atomic_compare_exchange_n(&fLock, &expected, candidate, false,
		    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			lock = candidate;
		} else {
			IOLockFree(candidate);
			lock = expected;
		}
	}
	return lock;
}

int
SweetSpmiArbiter::initializeLocked(void)
{
	if (fAttempted) {
		return fReady ? 0 : -1;
	}
	fAttempted = true;
	fCore = ml_io_map(kSpCorePa, 0x2000u);
	fCfg = ml_io_map(kSpCfgPa, 0x1000u);
	fObs = ml_io_map(kSpObsPa, 0x10000u); /* EE 0, 512 * 0x80 */
	if (!fCore || !fCfg || !fObs) {
		SWEET_LOG_ERROR("SWEET BATTERY: SPMI mapping failed\n");
		return -1;
	}
	uint32_t arbVersion = rd32(fCore, 0u);
	fCount = rd32(fCore, 4u) & 0x7ffu;
	if (arbVersion < 0x50000000u || arbVersion >= 0x70000000u ||
	    !fCount || fCount > 512u) {
		SWEET_LOG_ERROR("SWEET BATTERY: unsupported SPMI arb=%#x APIDs=%u\n",
		    arbVersion, fCount);
		return -1;
	}
	__atomic_store_n(&fReady, true, __ATOMIC_RELEASE);
	SWEET_LOG_INFO("SWEET BATTERY: SPMI arb=%#x APIDs=%u, observer reads only\n",
	    arbVersion, fCount);
	return 0;
}

int
SweetSpmiArbiter::init(void)
{
	IOLock *lock = getLock();
	if (!lock) {
		return -1;
	}
	IOLockLock(lock);
	int result = initializeLocked();
	IOLockUnlock(lock);
	return result;
}

void
SweetSpmiArbiter::irqLock(void)
{
	IOLockLock(fLock);
	while (__atomic_load_n(&fAckWaiters, __ATOMIC_ACQUIRE)) {
		IOLockSleep(fLock, &fAckWaiters, THREAD_UNINT);
	}
}

void
SweetSpmiArbiter::irqAckLock(void)
{
	__atomic_add_fetch(&fAckWaiters, 1u, __ATOMIC_ACQ_REL);
	IOLockLock(fLock);
	__atomic_sub_fetch(&fAckWaiters, 1u, __ATOMIC_ACQ_REL);
}

void
SweetSpmiArbiter::irqUnlock(void)
{
	if (!__atomic_load_n(&fAckWaiters, __ATOMIC_ACQUIRE)) {
		IOLockWakeup(fLock, &fAckWaiters, false);
	}
	IOLockUnlock(fLock);
}

int
SweetSpmiArbiter::rwPoisonedLocked(unsigned apid) const
{
	return apid >= fCount || apid >= 512u || fRwPoisoned[apid];
}

void
SweetSpmiArbiter::rwPoisonLocked(unsigned apid)
{
	if (apid < fCount && apid < 512u) {
		fRwPoisoned[apid] = true;
	}
}

#if defined(ARM64_BOARD_CONFIG_MH2LM)

const SpChargerRegister *
SweetSpmiArbiter::findChargerRegister(unsigned sid, unsigned addr)
{
	if (sid != 2u || addr > 0xffffu) {
		return NULL;
	}
	for (unsigned i = 0; i < sizeof(kChargerRegisters) / sizeof(kChargerRegisters[0]); ++i) {
		if (kChargerRegisters[i].addr == addr) {
			return &kChargerRegisters[i];
		}
	}
	return NULL;
}

int
SweetSpmiArbiter::chargerRouteLocked(unsigned sid, unsigned addr,
    struct sweet_spmi_charger_route *out) const
{
	uint32_t version = rd32(fCore, 0u);
	if (version < 0x50000000u || version >= 0x60000000u) {
		return SWEET_SPMI_UNSUPPORTED;
	}
	uint16_t found = kSpNoApid;
	uint8_t irqOwner = 0;
	unsigned ppid = (sid << 8) | (addr >> 8);
	for (unsigned apid = 0; apid < fCount; ++apid) {
		uint32_t map = rd32(fCore, kSpApidMapOff + 4u * apid);
		if (!map || ((map >> 8) & 0xfffu) != ppid ||
		    (rd32(fCfg, kSpOwnershipOff + 4u * apid) & 7u) != 0u) {
			continue;
		}
		if (found != kSpNoApid) {
			return SWEET_SPMI_AMBIGUOUS;
		}
		found = (uint16_t)apid;
		irqOwner = (map & kSpIrqOwnerBit) != 0u ? 1u : 0u;
	}
	if (found == kSpNoApid) {
		return SWEET_SPMI_NO_OWNER;
	}
	out->apid = found;
	out->write_ee = 0u;
	out->irq_owner = irqOwner;
	return SWEET_SPMI_OK;
}

int
SweetSpmiArbiter::chargerWait(vm_offset_t lane) const
{
	for (unsigned i = 0; i < 1000u; ++i) {
		uint32_t status = rd32(lane, 0x08u);
		if (status & 1u) {
			if (status & 4u) { return SWEET_SPMI_DENIED; }
			if (status & 8u) { return SWEET_SPMI_DROPPED; }
			if (status & 2u) { return SWEET_SPMI_IO; }
			return SWEET_SPMI_OK;
		}
		delay(1);
	}
	return SWEET_SPMI_TIMEOUT;
}

int
SweetSpmiArbiter::chargerReadLocked(unsigned apid, unsigned addr, uint8_t *out)
{
	if (fPoisoned[apid]) {
		return SWEET_SPMI_POISONED;
	}
	vm_offset_t lane = fObs + 0x80u * apid;
	wr32(lane, 0u, (1u << 27) | ((addr & 0xffu) << 4));
	int result = chargerWait(lane);
	if (result == SWEET_SPMI_TIMEOUT) {
		fPoisoned[apid] = true;
		SWEET_LOG_ERROR("SWEET CHARGER IO: observer timeout addr=%#x apid=%u; lane poisoned\n",
		    addr, apid);
	}
	if (result == SWEET_SPMI_OK) {
		*out = (uint8_t)rd32(lane, 0x18u);
	}
	return result;
}

int
SweetSpmiArbiter::chargerGetRoute(unsigned sid, unsigned addr,
    struct sweet_spmi_charger_route *out)
{
	if (!out || !findChargerRegister(sid, addr)) {
		return SWEET_SPMI_INVALID;
	}
	if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE)) {
		return SWEET_SPMI_NOT_READY;
	}
	irqLock();
	int result = chargerRouteLocked(sid, addr, out);
	irqUnlock();
	return result;
}

int
SweetSpmiArbiter::chargerRead(unsigned sid, unsigned addr, uint8_t *out)
{
	if (!out || !findChargerRegister(sid, addr)) {
		return SWEET_SPMI_INVALID;
	}
	if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE)) {
		return SWEET_SPMI_NOT_READY;
	}
	struct sweet_spmi_charger_route route = {};
	irqLock();
	int result = chargerRouteLocked(sid, addr, &route);
	if (result == SWEET_SPMI_OK) {
		result = chargerReadLocked(route.apid, addr, out);
	}
	irqUnlock();
	return result;
}

void
SweetSpmiArbiter::adc5RouteLocked(unsigned peripheral, struct sweet_adc5_route *out) const
{
	out->observer_apid = findApid(0x200u | peripheral);
	out->writer_apid = out->irq_apid = kSpNoApid;
	out->irq_error = SWEET_SPMI_NO_OWNER;
	for (unsigned apid = 0; apid < fCount; ++apid) {
		uint32_t map = rd32(fCore, kSpApidMapOff + 4u * apid);
		if (!map || ((map >> 8) & 0xfffu) != (0x200u | peripheral) ||
		    !(map & kSpIrqOwnerBit) ||
		    (rd32(fCfg, kSpOwnershipOff + 4u * apid) & 7u) != 0u) {
			continue;
		}
		if (out->irq_apid != kSpNoApid) {
			out->irq_error = SWEET_SPMI_AMBIGUOUS;
			break;
		}
		out->irq_apid = (uint16_t)apid;
		out->irq_error = SWEET_SPMI_OK;
	}
	struct sweet_spmi_charger_route route = {};
	out->writer_error = chargerRouteLocked(2u, peripheral << 8, &route);
	if (!out->writer_error) {
		out->writer_apid = route.apid;
		out->writer_ee = route.write_ee;
		out->irq_owner = route.irq_owner;
		if (rwPoisonedLocked(route.apid)) {
			out->writer_error = SWEET_SPMI_POISONED;
		}
	}
}

int
SweetSpmiArbiter::adc5Inspect(struct sweet_adc5_preflight *out)
{
	if (!out) { return SWEET_SPMI_INVALID; }
	if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE)) { return SWEET_SPMI_NOT_READY; }
	irqLock();
	uint32_t version = rd32(fCore, 0u);
	if (version < 0x50000000u || version >= 0x60000000u) {
		irqUnlock();
		return SWEET_SPMI_UNSUPPORTED;
	}
	struct sweet_adc5_preflight next = {};
	adc5RouteLocked(0x31u, &next.user);
	adc5RouteLocked(0x37u, &next.calibration);
	static const unsigned addresses[SWEET_ADC5_FIELD_COUNT] = {
		0x3104, 0x3105, 0x3108, 0x3109, 0x3142, 0x3143, 0x3144,
		0x3145, 0x3146, 0x3147, 0x3150, 0x3151, 0x3744
	};
	for (unsigned i = 0; i < SWEET_ADC5_FIELD_COUNT; ++i) {
		unsigned apid = (i == SWEET_ADC5_CAL_DELAY) ? next.calibration.observer_apid : next.user.observer_apid;
		int rc = (apid == kSpNoApid) ? SWEET_SPMI_NO_OWNER :
		    chargerReadLocked(apid, addresses[i], &next.raw[i]);
		next.errors[i] = rc;
		if (!rc) { next.valid |= 1u << i; }
	}
	*out = next;
	irqUnlock();
	return SWEET_SPMI_OK;
}

int
SweetSpmiArbiter::updateOwnedLocked(unsigned sid, unsigned addr, unsigned mask,
    unsigned value, uint8_t *verified)
{
	struct sweet_spmi_charger_route route = {};
	uint8_t old = 0, actual = 0;
	vm_offset_t channel = 0;
	int result = chargerRouteLocked(sid, addr, &route);
	if (result == SWEET_SPMI_OK && rwPoisonedLocked(route.apid)) {
		result = SWEET_SPMI_POISONED;
	}
	if (result == SWEET_SPMI_OK) {
		result = chargerReadLocked(route.apid, addr, &old);
	}
	uint8_t next = (uint8_t)((old & ~mask) | value);
	if (result == SWEET_SPMI_OK && old != next) {
		channel = ml_io_map_unmappable(
		    kSpChnlsPa + kSpChnlsApidStride * route.apid, 0x1000u, VM_WIMG_IO);
		if (!channel) {
			result = SWEET_SPMI_MAP_FAILED;
		} else {
			wr32(channel, 0x10u, next);
			wr32(channel, 0u, (addr & 0xffu) << 4); /* EXT_WRITEL, BC=0 */
			result = chargerWait(channel);
			if (result == SWEET_SPMI_TIMEOUT) {
				rwPoisonLocked(route.apid);
			}
		}
		if (result == SWEET_SPMI_OK) {
			result = chargerReadLocked(route.apid, addr, &actual);
			if (result == SWEET_SPMI_OK && ((actual ^ next) & mask)) {
				result = SWEET_SPMI_VERIFY;
			}
		}
	} else {
		actual = old;
	}
	if (channel) {
		ml_io_unmap(trunc_page(channel), round_page(0x1000u + (channel & PAGE_MASK)));
	}
	if (result == SWEET_SPMI_OK) {
		*verified = actual;
	}
	if (result != SWEET_SPMI_OK) {
		SWEET_LOG_ERROR("SWEET CHARGER IO: update addr=%#x mask=%#x value=%#x error=%d; hardware state unconfirmed\n",
		    addr, mask, value, result);
	}
	return result;
}

int
SweetSpmiArbiter::updateOwned(unsigned sid, unsigned addr, unsigned mask,
    unsigned value, uint8_t *verified)
{
	if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE)) { return SWEET_SPMI_NOT_READY; }
	irqLock();
	int rc = updateOwnedLocked(sid, addr, mask, value, verified);
	irqUnlock();
	return rc;
}

int
SweetSpmiArbiter::chargerUpdate(unsigned sid, unsigned addr, unsigned mask,
    unsigned value, uint8_t *verified)
{
	const SpChargerRegister *reg = findChargerRegister(sid, addr);
	if (!verified || !reg || !mask || (mask & ~reg->writeMask) ||
	    (value & ~mask)) {
		return SWEET_SPMI_INVALID;
	}
	return updateOwned(sid, addr, mask, value, verified);
}

int
SweetSpmiArbiter::chargerPetWatchdog(void)
{
	if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE)) { return SWEET_SPMI_NOT_READY; }
	irqLock();
	struct sweet_spmi_charger_route route = {};
	int rc = chargerRouteLocked(2u, 0x1643u, &route);
	if (!rc && rwPoisonedLocked(route.apid)) { rc = SWEET_SPMI_POISONED; }
	vm_offset_t channel = 0;
	if (!rc) {
		channel = ml_io_map_unmappable(kSpChnlsPa + kSpChnlsApidStride * route.apid, 0x1000u, VM_WIMG_IO);
		if (!channel) { rc = SWEET_SPMI_MAP_FAILED; }
	}
	if (!rc) {
		wr32(channel, 0x10u, 1u);
		wr32(channel, 0u, 0x43u << 4);
		rc = chargerWait(channel);
		if (rc == SWEET_SPMI_TIMEOUT) { rwPoisonLocked(route.apid); }
	}
	if (channel) {
		ml_io_unmap(trunc_page(channel), round_page(0x1000u + (channel & PAGE_MASK)));
	}
	irqUnlock();
	return rc;
}

int
SweetSpmiArbiter::observerReadLocked(unsigned sid, unsigned addr, uint8_t *out)
{
	if (!out || sid > 15u || addr > 0xffffu) { return SWEET_SPMI_INVALID; }
	unsigned apid = findApid((sid << 8) | (addr >> 8));
	return (apid == kSpNoApid) ? SWEET_SPMI_NO_OWNER : chargerReadLocked(apid, addr, out);
}

int
SweetSpmiArbiter::adc5ReadLocked(unsigned addr, uint8_t *out)
{
	return observerReadLocked(2u, addr, out);
}

int
SweetSpmiArbiter::batteryIrqRead(unsigned peripheral, unsigned offset, uint8_t *out)
{
	if (!out || (peripheral != 0x10u && peripheral != 0x13u &&
	    peripheral != 0x15u && peripheral != 0x16u && peripheral != 0x40u && peripheral != 0x42u) ||
	    (offset != 0x11u && offset != 0x12u && offset != 0x13u && offset != 0x15u)) {
		return SWEET_SPMI_INVALID;
	}
	if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE)) { return SWEET_SPMI_NOT_READY; }
	irqLock();
	int rc = observerReadLocked(2u, (peripheral << 8) | offset, out);
	irqUnlock();
	return rc;
}

int
SweetSpmiArbiter::adc5IrqRead(unsigned offset, uint8_t *out)
{
	if (!out || (offset != 0x11u && offset != 0x12u && offset != 0x13u && offset != 0x15u)) {
		return SWEET_SPMI_INVALID;
	}
	if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE)) { return SWEET_SPMI_NOT_READY; }
	irqLock();
	int rc = adc5ReadLocked(0x3100u | offset, out);
	irqUnlock();
	return rc;
}

int
SweetSpmiArbiter::adc5CaptureFaultLocked(struct sweet_adc5_fault *out, uint64_t entered)
{
	uint32_t version = rd32(fCore, 0u);
	if (version < 0x50000000u || version >= 0x60000000u) { return SWEET_SPMI_UNSUPPORTED; }
	struct sweet_adc5_fault next = {};
	next.entered_ns = entered;
	next.locked_ns = nowNs();
	static const unsigned regs[SWEET_ADC5_FAULT_FIELDS] = {
		0x3108, 0x3109, 0x3144, 0x3146, 0x3147, 0x3110, 0x3111, 0x3115, 0x3118, 0x3744
	};
	for (unsigned i = 0; i < SWEET_ADC5_FAULT_FIELDS; ++i) {
		next.errors[i] = observerReadLocked(2u, regs[i], &next.raw[i]);
	}
	next.completed_ns = nowNs();
	*out = next;
	return 0;
}

int
SweetSpmiArbiter::adc5CaptureFault(struct sweet_adc5_fault *out)
{
	if (!out) { return SWEET_SPMI_INVALID; }
	if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE)) { return SWEET_SPMI_NOT_READY; }
	struct sweet_adc5_fault next = {};
	next.entered_ns = nowNs();
	static const unsigned regs[SWEET_ADC5_FAULT_FIELDS] = {
		0x3108, 0x3109, 0x3144, 0x3146, 0x3147, 0x3110, 0x3111, 0x3115, 0x3118, 0x3744
	};
	for (unsigned i = 0; i < SWEET_ADC5_FAULT_FIELDS; ++i) {
		irqLock();
		if (!i) { next.locked_ns = nowNs(); }
		uint32_t version = rd32(fCore, 0u);
		if (version < 0x50000000u || version >= 0x60000000u) {
			irqUnlock();
			return SWEET_SPMI_UNSUPPORTED;
		}
		next.errors[i] = observerReadLocked(2u, regs[i], &next.raw[i]);
		irqUnlock();
	}
	next.completed_ns = nowNs();
	*out = next;
	return 0;
}

void
SweetSpmiArbiter::adc5SaveFaultLocked(struct sweet_adc5_session *session)
{
	session->fault_error = adc5CaptureFaultLocked(&session->fault, nowNs());
	session->fault_saved = 1;
}

int
SweetSpmiArbiter::watchdogCaptureFault(struct sweet_watchdog_fault *out)
{
	if (!out) { return SWEET_SPMI_INVALID; }
	if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE)) { return SWEET_SPMI_NOT_READY; }
	struct sweet_watchdog_fault next = {};
	next.entered_ns = nowNs();
	static const unsigned regs[SWEET_WDOG_FAULT_FIELDS] = {
		0x1610, 0x1611, 0x1615, 0x1618, 0x1651, 0x1653, 0x1648
	};
	for (unsigned i = 0; i < SWEET_WDOG_FAULT_FIELDS; ++i) {
		irqLock();
		if (!i) { next.locked_ns = nowNs(); }
		uint32_t version = rd32(fCore, 0u);
		if (version < 0x50000000u || version >= 0x60000000u) {
			irqUnlock();
			return SWEET_SPMI_UNSUPPORTED;
		}
		next.errors[i] = observerReadLocked(2u, regs[i], &next.raw[i]);
		irqUnlock();
	}
	next.completed_ns = nowNs();
	*out = next;
	return 0;
}

int
SweetSpmiArbiter::adc5SetLocked(struct sweet_adc5_session *session, unsigned index, unsigned value)
{
	if (nowNs() >= session->deadline_ns) { return SWEET_ADC5_EXPIRED; }
	uint8_t actual = 0;
	session->touched |= 1u << index;
	return updateOwnedLocked(2u, kAdc5SavedAddr[index], kAdc5SavedMask[index], value, &actual);
}

int
SweetSpmiArbiter::adc5TriggerLocked(struct sweet_adc5_session *session)
{
	if (nowNs() >= session->deadline_ns) { return SWEET_ADC5_EXPIRED; }
	session->trigger_enter_ns = nowNs();
	session->trigger_done_ns = 0;
	struct sweet_spmi_charger_route route = {};
	int rc = chargerRouteLocked(2u, 0x3147u, &route);
	if (!rc && rwPoisonedLocked(route.apid)) { rc = SWEET_SPMI_POISONED; }
	if (rc) { return rc; }
	vm_offset_t channel = ml_io_map_unmappable(
	    kSpChnlsPa + kSpChnlsApidStride * route.apid, 0x1000u, VM_WIMG_IO);
	if (!channel) { return SWEET_SPMI_MAP_FAILED; }
	wr32(channel, 0x10u, 0x80u);
	wr32(channel, 0u, 0x47u << 4);
	rc = chargerWait(channel);
	session->trigger_done_ns = nowNs();
	if (rc == SWEET_SPMI_TIMEOUT) { rwPoisonLocked(route.apid); }
	ml_io_unmap(trunc_page(channel), round_page(0x1000u + (channel & PAGE_MASK)));
	return rc;
}

int
SweetSpmiArbiter::adc5RestoreLocked(struct sweet_adc5_session *session)
{
	int error = 0, rc = 0;
	uint8_t actual = 0, status = 0;
	if (session->touched) {
		rc = updateOwnedLocked(2u, 0x3146u, 0x80u, 0u, &actual);
		if (rc) { error = rc; }
		rc = adc5ReadLocked(0x3108u, &status);
		if (!rc && (status & 2u)) { rc = SWEET_SPMI_BUSY; }
		if (rc && !error) { error = rc; }
		if (!rc) {
			for (unsigned i = 0; i < 4u; ++i) {
				if (!(session->touched & (1u << i))) { continue; }
				rc = updateOwnedLocked(2u, kAdc5SavedAddr[i], kAdc5SavedMask[i],
				    session->saved[i] & kAdc5SavedMask[i], &actual);
				if (rc && !error) { error = rc; }
			}
		}
		if (session->touched & (1u << 5)) {
			rc = updateOwnedLocked(2u, 0x3744u, 0xffu, session->saved[5], &actual);
			if (rc && !error) { error = rc; }
		}
	}
	session->restore_error = error;
	session->active = 0;
	fAdc5Owner = NULL;
	if (error) {
		fAdc5Failed = true;
		SWEET_LOG_ERROR("SWEET ADC5 IO: restore error=%d status=%#x; ADC unavailable until reboot\n", error, status);
	}
	return error;
}

int
SweetSpmiArbiter::adc5LaunchLocked(struct sweet_adc5_session *session, bool ground)
{
	int rc;
	session->deadline_ns = nowNs() + 100000000ULL;
	if (ground) {
		rc = adc5SetLocked(session, 2u, 0u);
		if (!rc) { rc = adc5SetLocked(session, 4u, 0x80u); }
		if (!rc) { rc = adc5TriggerLocked(session); }
		if (!rc) { rc = adc5SetLocked(session, 0u, 0x28u); }
		if (!rc) { rc = adc5SetLocked(session, 2u, 0x08u); }
		session->phase = SWEET_ADC5_GROUND;
	} else {
		rc = adc5SetLocked(session, 0u, 0x28u);
		if (!rc) { rc = adc5SetLocked(session, 1u, 0u); }
		if (!rc) { rc = adc5SetLocked(session, 2u, 0x4bu); }
		if (!rc) { rc = adc5SetLocked(session, 3u, 0u); }
		if (!rc) { rc = adc5SetLocked(session, 4u, 0x80u); }
		if (!rc) { rc = adc5TriggerLocked(session); }
		session->phase = SWEET_ADC5_RESULT;
	}
	return rc;
}

int
SweetSpmiArbiter::adc5Begin(struct sweet_adc5_session *session, enum sweet_adc5_channel channel)
{
	if (!session || (channel != SWEET_ADC5_BAT_ID && channel != SWEET_ADC5_USBIN)) {
		return SWEET_SPMI_INVALID;
	}
	if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE)) { return SWEET_SPMI_NOT_READY; }
	irqLock();
	int rc = SWEET_SPMI_OK;
	if (fAdc5Failed) { rc = SWEET_SPMI_POISONED; }
	else if (fAdc5Owner) { rc = SWEET_SPMI_BUSY; }
	struct sweet_adc5_session next = {};
	uint8_t type = 0, subtype = 0, pmic = 0, revision = 0, request = 0, status = 0;
	struct sweet_spmi_charger_route route = {};
	if (!rc) { rc = chargerRouteLocked(2u, 0x3142u, &route); }
	if (!rc && rwPoisonedLocked(route.apid)) { rc = SWEET_SPMI_POISONED; }
	if (!rc) { rc = chargerRouteLocked(2u, 0x3744u, &route); }
	if (!rc && rwPoisonedLocked(route.apid)) { rc = SWEET_SPMI_POISONED; }
	if (!rc) { rc = adc5ReadLocked(0x3104u, &type); }
	if (!rc) { rc = adc5ReadLocked(0x3105u, &subtype); }
	if (!rc) { rc = adc5ReadLocked(0x0105u, &pmic); }
	if (!rc) { rc = adc5ReadLocked(0x0103u, &revision); }
	if (!rc && (type != 8u || subtype != 0x28u || pmic != 0x20u || revision != 2u)) {
		rc = SWEET_SPMI_UNSUPPORTED;
	}
	if (!rc) { rc = adc5ReadLocked(0x3108u, &status); }
	if (!rc) { rc = adc5ReadLocked(0x3147u, &request); }
	for (unsigned i = 0; !rc && i < 6u; ++i) {
		rc = adc5ReadLocked(kAdc5SavedAddr[i], &next.saved[i]);
	}
	if (!rc && ((status & 2u) || (request & 0x80u) || (next.saved[4] & 0x80u))) {
		rc = SWEET_SPMI_BUSY;
	}
	if (!rc) {
		next.channel = channel;
		next.active = 1;
		next.started_ns = nowNs();
		next.deadline_ns = next.started_ns + 100000000ULL;
		*session = next;
		fAdc5Owner = session;
		if (channel == SWEET_ADC5_USBIN) {
			rc = adc5SetLocked(session, 5u, 0x73u);
			session->settle_until_ns = nowNs() + 20000000ULL;
			session->phase = SWEET_ADC5_WAIT_SETTLE;
		} else {
			rc = adc5LaunchLocked(session, false);
		}
		if (rc) {
			adc5SaveFaultLocked(session);
			(void)adc5RestoreLocked(session);
		}
	}
	irqUnlock();
	return rc;
}

int
SweetSpmiArbiter::adc5Advance(struct sweet_adc5_session *session, enum sweet_adc5_cause cause,
    struct sweet_adc5_measurement *out)
{
	if (!session || !out) { return SWEET_SPMI_INVALID; }
	if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE)) { return SWEET_SPMI_NOT_READY; }
	uint64_t entered = nowNs();
	irqLock();
	int rc = SWEET_SPMI_OK;
	if (fAdc5Owner != session || !session->active) {
		irqUnlock();
		return SWEET_SPMI_INVALID;
	}
	session->advance_enter_ns = entered;
	session->advance_locked_ns = nowNs();
	session->diagnostic_phase = session->phase;
	session->diagnostic_deadline_ns = session->deadline_ns;
	uint64_t now = nowNs();
	if (now >= session->deadline_ns) { rc = SWEET_ADC5_EXPIRED; }
	if (!rc && session->phase == SWEET_ADC5_WAIT_SETTLE) {
		if (cause != SWEET_ADC5_SETTLED || now < session->settle_until_ns) {
			irqUnlock();
			return SWEET_SPMI_BUSY;
		}
		rc = adc5LaunchLocked(session, true);
		if (!rc) {
			irqUnlock();
			return SWEET_ADC5_MORE;
		}
	} else if (!rc) {
		if (cause != SWEET_ADC5_EOC) {
			irqUnlock();
			return SWEET_SPMI_INVALID;
		}
		uint8_t status = 0, channel = 0;
		rc = adc5ReadLocked(0x3108u, &status);
		if (!rc && (status & 3u) != 1u) { rc = SWEET_SPMI_VERIFY; }
		if (!rc) { rc = adc5ReadLocked(0x3144u, &channel); }
		if (!rc && channel != (session->channel == SWEET_ADC5_BAT_ID ? 0x4bu : 0x08u)) {
			rc = SWEET_SPMI_VERIFY;
		}
		if (!rc && session->phase == SWEET_ADC5_GROUND) {
			++session->eoc_count;
			session->deadline_ns = nowNs() + 100000000ULL;
			rc = adc5TriggerLocked(session);
			session->phase = SWEET_ADC5_RESULT;
			if (!rc) {
				irqUnlock();
				return SWEET_ADC5_MORE;
			}
		} else if (!rc && session->phase == SWEET_ADC5_RESULT) {
			uint8_t lo = 0, hi = 0;
			rc = adc5ReadLocked(0x3150u, &lo);
			if (!rc) { rc = adc5ReadLocked(0x3151u, &hi); }
			unsigned raw = lo | ((unsigned)hi << 8);
			if (!rc && raw >= 0x8000u) { rc = SWEET_SPMI_VERIFY; }
			struct sweet_adc5_measurement result = {};
			if (!rc) {
				++session->eoc_count;
				result.raw = (uint16_t)raw;
				result.channel = session->channel;
				result.microvolts = (unsigned)(((uint64_t)raw * 1875000u) / 0x70e4u);
				if (session->channel == SWEET_ADC5_USBIN) { result.microvolts *= 16u; }
				result.started_ns = session->started_ns;
				result.completed_ns = nowNs();
				result.eoc_count = session->eoc_count;
			}
			if (rc) { adc5SaveFaultLocked(session); }
			int restore = adc5RestoreLocked(session);
			if (!rc) { rc = restore; }
			if (!rc) {
				session->phase = SWEET_ADC5_DONE;
				*out = result;
			} else {
				session->phase = SWEET_ADC5_FAILED;
			}
			irqUnlock();
			return rc;
		} else if (!rc) {
			rc = SWEET_SPMI_INVALID;
		}
	}
	if (rc) {
		adc5SaveFaultLocked(session);
		(void)adc5RestoreLocked(session);
		session->phase = SWEET_ADC5_FAILED;
	}
	irqUnlock();
	return rc;
}

int
SweetSpmiArbiter::adc5Abort(struct sweet_adc5_session *session)
{
	if (!session || !__atomic_load_n(&fReady, __ATOMIC_ACQUIRE)) { return SWEET_SPMI_INVALID; }
	irqLock();
	int rc = SWEET_SPMI_OK;
	if (fAdc5Owner == session && session->active) {
		rc = adc5RestoreLocked(session);
		session->phase = SWEET_ADC5_FAILED;
	}
	irqUnlock();
	return rc;
}

int
SweetSpmiArbiter::fgRecord(SpFgSession *session, unsigned addr,
    const char *operation, int result)
{
	if (result && !session->error) {
		session->addr = addr;
		session->operation = operation;
		session->error = result;
	}
	return result;
}

void
SweetSpmiArbiter::fgRouteDiagnostics(void)
{
	if (fFgRouteReported) { return; }
	fFgRouteReported = true;
	static const unsigned peripherals[] = {0x01, 0x41, 0x42, 0x43, 0x45, 0x46, 0x47, 0x48};
	irqLock();
	for (unsigned n = 0; n < sizeof(peripherals) / sizeof(peripherals[0]); ++n) {
		unsigned ppid = 0x200u | peripherals[n];
		unsigned matches = 0;
		uint16_t selected = findApid(ppid);
		for (unsigned apid = 0; apid < fCount; ++apid) {
			uint32_t map = rd32(fCore, kSpApidMapOff + 4u * apid);
			if (!map || ((map >> 8) & 0xfffu) != ppid) { continue; }
			++matches;
			unsigned owner = rd32(fCfg, kSpOwnershipOff + 4u * apid) & 7u;
			SWEET_LOG_INFO("SWEET FG ROUTE: v2 ppid=%#x apid=%u write-ee=%u irq-owner=%u observer-selected=%u\n",
			    ppid, apid, owner, (map & kSpIrqOwnerBit) != 0u, apid == selected);
		}
		if (!matches) {
			SWEET_LOG_WARN("SWEET FG ROUTE: v2 ppid=%#x has no mapping\n", ppid);
		}
	}
	irqUnlock();
}

int
SweetSpmiArbiter::fgByte(SpFgSession *session, unsigned addr, uint8_t *out)
{
	irqLock();
	uint32_t version = rd32(fCore, 0u);
	int result = SWEET_SPMI_UNSUPPORTED;
	if (version >= 0x50000000u && version < 0x60000000u) {
		uint16_t apid = findApid(0x200u | (addr >> 8));
		result = (apid == kSpNoApid) ? SWEET_SPMI_NO_OWNER :
		    chargerReadLocked(apid, addr, out);
	}
	irqUnlock();
	return fgRecord(session, addr, "observer-read", result);
}

int
SweetSpmiArbiter::fgUpdate(SpFgSession *session, unsigned addr,
    unsigned mask, unsigned value)
{
	uint8_t verified = 0;
	return fgRecord(session, addr, "protocol-update",
	    updateOwned(2u, addr, mask, value, &verified));
}

int
SweetSpmiArbiter::fgRequireWriter(SpFgSession *session, unsigned addr)
{
	struct sweet_spmi_charger_route route = {};
	irqLock();
	int result = chargerRouteLocked(2u, addr, &route);
	if (!result && rwPoisonedLocked(route.apid)) {
		result = SWEET_SPMI_POISONED;
	}
	irqUnlock();
	return fgRecord(session, addr, "writer-preflight", result);
}

int
SweetSpmiArbiter::fgDmaCommandLocked(unsigned apid, vm_offset_t channel, uint8_t value)
{
	if (rwPoisonedLocked(apid)) { return SWEET_SPMI_POISONED; }
	wr32(channel, 0x10u, value);
	wr32(channel, 0u, 0x71u << 4);
	int result = chargerWait(channel);
	if (result == SWEET_SPMI_TIMEOUT) { rwPoisonLocked(apid); }
	return result;
}

int
SweetSpmiArbiter::fgPrepareDma(SpFgSession *session)
{
	struct sweet_spmi_charger_route route = {};
	uint8_t arb = 0, cfg = 0, before = 0, after = 0, ctl = 0, actual = 0;
	bool afterValid = false, actualValid = false;
	vm_offset_t channel = 0;
	irqLock();
	int result = chargerRouteLocked(2u, 0x4371u, &route);
	if (!result && rwPoisonedLocked(route.apid)) { result = SWEET_SPMI_POISONED; }
	fgRecord(session, 0x4371u, "dma-writer", result);
	if (!result) {
		result = fgRecord(session, 0x4340u, "dma-pre-read",
		    chargerReadLocked(route.apid, 0x4340u, &arb));
	}
	if (!result) {
		result = fgRecord(session, 0x4350u, "dma-pre-read",
		    chargerReadLocked(route.apid, 0x4350u, &cfg));
	}
	if (!result && ((arb & 1u) || (cfg & 0xa0u))) {
		result = fgRecord(session, (arb & 1u) ? 0x4340u : 0x4350u,
		    "dma-pre-busy", SWEET_SPMI_BUSY);
	}
	if (!result) {
		result = fgRecord(session, 0x4370u, "dma-pre-read",
		    chargerReadLocked(route.apid, 0x4370u, &before));
	}
	if (!result) {
		result = fgRecord(session, 0x4371u, "dma-pre-read",
		    chargerReadLocked(route.apid, 0x4371u, &ctl));
	}
	const bool needsClear = (!result && ((before & 6u) || (ctl & 1u)));
	if (!result && (!fFgDmaPrepared || needsClear)) {
		if (!fFgDmaPrepared || fFgDmaRecoveries < 8u || (fFgDmaRecoveries % 32u) == 0u) {
			SWEET_LOG_INFO("SWEET FG DMA: v3 phase=pre sts=%#x ctl=%#x arb=%#x cfg=%#x initialized=%u recoveries=%u\n",
			    before, ctl, arb, cfg, fFgDmaPrepared ? 1u : 0u, fFgDmaRecoveries);
		}
	}
	/*
	 * PM8150B Gen4 FG DMA_STS bits [2:1] (DMA_WRITE_ERROR | DMA_READ_ERROR)
	 * can assert transiently both at boot and at runtime (matching LG G8X
	 * fg-memif.c:fg_clear_dma_errors_if_any). Clear via verified CLEAR_LOG
	 * (low->high->low on 0x4371 bit 0) and confirm 0x4370 clears; fail closed
	 * only if clear verification fails or kSpFgMaxConsecErr consecutive
	 * sessions hit DMA errors without a clean read.
	 */
	if (needsClear) {
		if (fFgDmaPrepared && ++fFgConsecDmaErr > kSpFgMaxConsecErr) {
			fFgFailed = true;
			result = fgRecord(session, 0x4370u, "dma-consec-errors", SWEET_SPMI_IO);
			SWEET_LOG_ERROR("SWEET FG DMA: v3 %u consecutive DMA errors (sts=%#x); session disabled\n",
			    fFgConsecDmaErr, before);
		} else {
			++fFgDmaRecoveries;
			channel = ml_io_map_unmappable(
			    kSpChnlsPa + kSpChnlsApidStride * route.apid, 0x1000u, VM_WIMG_IO);
			if (!channel) {
				result = fgRecord(session, 0x4371u, "dma-clear-map", SWEET_SPMI_MAP_FAILED);
			}
			uint8_t base = (uint8_t)(ctl & ~1u);
			bool highAttempted = false, lowConfirmed = false;
			for (unsigned step = 0; !result && step < 3u; ++step) {
				uint8_t value = (uint8_t)(base | (step == 1u ? 1u : 0u));
				actualValid = false;
				if (step == 1u) { highAttempted = true; }
				result = fgRecord(session, 0x4371u, "dma-clear-command",
				    fgDmaCommandLocked(route.apid, channel, value));
				if (!result) {
					result = fgRecord(session, 0x4371u, "dma-clear-readback",
					    chargerReadLocked(route.apid, 0x4371u, &actual));
				}
				actualValid = !result;
				if (!result && ((actual & ~1u) != base || (step != 1u && (actual & 1u)))) {
					result = fgRecord(session, 0x4371u, "dma-clear-verify", SWEET_SPMI_VERIFY);
				}
				if (!result && step == 2u) { lowConfirmed = true; }
			}
			if (highAttempted && !lowConfirmed && !rwPoisonedLocked(route.apid)) {
				int cleanup = fgDmaCommandLocked(route.apid, channel, base);
				if (!cleanup) { cleanup = chargerReadLocked(route.apid, 0x4371u, &actual); }
				actualValid = !cleanup;
				lowConfirmed = !cleanup && actual == base;
				if (!lowConfirmed) {
					SWEET_LOG_ERROR("SWEET FG DMA: v3 clear deassert unconfirmed error=%d ctl=%#x; session disabled\n",
					    cleanup, actual);
				}
			}
			if (highAttempted && !lowConfirmed && rwPoisonedLocked(route.apid)) {
				SWEET_LOG_ERROR("SWEET FG DMA: v3 clear deassert unconfirmed; RW lane poisoned, no further writes\n");
			}
			if (channel) {
				ml_io_unmap(trunc_page(channel), round_page(0x1000u + (channel & PAGE_MASK)));
			}
			for (unsigned n = 0; !result && n < 5u; ++n) {
				result = fgRecord(session, 0x4370u, "dma-clear-status-read",
				    chargerReadLocked(route.apid, 0x4370u, &after));
				afterValid = !result;
				if (result || !(after & 6u)) { break; }
				if (n != 4u) { delay(10); }
			}
			if (!result && (after & 6u)) {
				result = fgRecord(session, 0x4370u, "dma-clear-status", SWEET_SPMI_IO);
			}
			if (result) { fFgFailed = true; }
			if (result || fFgDmaRecoveries <= 8u || (fFgDmaRecoveries % 32u) == 0u) {
				SWEET_LOG_INFO("SWEET FG DMA: v3 phase=recovery before=%#x after=%#x after-ok=%u ctl=%#x ctl-ok=%u low-confirmed=%u count=%u error=%d\n",
				    before, after, afterValid ? 1u : 0u, actual, actualValid ? 1u : 0u,
				    lowConfirmed ? 1u : 0u, fFgDmaRecoveries, result);
			}
			if (result) {
				SWEET_LOG_ERROR("SWEET FG DMA: v3 recovery failed error=%d; session disabled until reboot\n", result);
			}
		}
	}
	if (!result) { fFgDmaPrepared = true; }
	irqUnlock();
	return result;
}

int
SweetSpmiArbiter::fgRelease(SpFgSession *session)
{
	int first = fgUpdate(session, 0x4350u, 0xa0u, 0u);
	int second = fgUpdate(session, 0x4340u, 0x01u, 0u);
	if (first || second) {
		fFgFailed = true;
		SWEET_LOG_ERROR("SWEET FG SRAM: release failed intf=%d arb=%d; session disabled until reboot\n",
		    first, second);
	}
	return first ? first : second;
}

int
SweetSpmiArbiter::fgReadFixed(unsigned field, uint16_t *out, struct sweet_fg_profile *profile)
{
	if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE)) { return SWEET_SPMI_NOT_READY; }
	IOLock *lock = __atomic_load_n(&fFgLock, __ATOMIC_ACQUIRE);
	if (!lock) {
		IOLock *candidate = IOLockAlloc(), *expected = NULL;
		if (!candidate) { return SWEET_SPMI_NOT_READY; }
		if (__atomic_compare_exchange_n(&fFgLock, &expected, candidate, false,
		    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			lock = candidate;
		} else {
			IOLockFree(candidate);
			lock = expected;
		}
	}
	IOLockLock(lock);
	struct sweet_fg_profile next = {};
	if (profile) { next.started_ns = nowNs(); }
	SpFgSession session = {0u, "session-disabled", 0};
	fgRouteDiagnostics();
	int result = fFgFailed ? SWEET_SPMI_POISONED : SWEET_SPMI_OK;
	uint8_t revision = 0, subtype = 0, memtype = 0, cfg = 0, arb = 0, dma = 0;
	uint8_t lo = 0, hi = 0, peek = 0, active = 0;
	bool requested = false, peekChanged = false;
	unsigned word = 0, addr = 0;
	if (!result) { result = fgByte(&session, 0x0105u, &subtype); }
	if (!result) { result = fgByte(&session, 0x0103u, &revision); }
	if (!result) { result = fgByte(&session, 0x4305u, &memtype); }
	if (!result && (subtype != 0x20u || (revision != 1u && revision != 2u) || memtype != 0x0du)) {
		result = fgRecord(&session, subtype != 0x20u ? 0x0105u :
		    (revision != 1u && revision != 2u) ? 0x0103u : 0x4305u,
		    "identity-layout", SWEET_SPMI_UNSUPPORTED);
	}
	if (!result) { result = fgByte(&session, 0x4340u, &arb); }
	if (!result) { result = fgByte(&session, 0x4350u, &cfg); }
	if (!result && ((arb & 1u) || (cfg & 0xa0u))) {
		result = fgRecord(&session, (arb & 1u) ? 0x4340u : 0x4350u,
		    "session-busy", SWEET_SPMI_BUSY);
	}
	if (!result) { result = fgRequireWriter(&session, 0x4340u); }
	if (!result) { result = fgRequireWriter(&session, 0x4350u); }
	if (!result) { result = fgRequireWriter(&session, 0x4371u); }
	if (!result && revision == 1u) { result = fgRequireWriter(&session, 0x41eeu); }
	if (!result) { result = fgPrepareDma(&session); }
	if (!result && revision == 1u) {
		result = fgByte(&session, 0x41eeu, &peek);
		if (!result) {
			peekChanged = true;
			result = fgUpdate(&session, 0x41eeu, 0xffu, 0xacu);
		}
		for (unsigned n = 0; !result && n < 35u; ++n) {
			result = fgByte(&session, 0x41efu, &active);
			if (result || !(active & 8u)) { break; }
			IOSleep(10);
		}
		if (!result && (active & 8u)) {
			result = fgRecord(&session, 0x41efu, "alg-wait", SWEET_SPMI_TIMEOUT);
		}
		if (!result) { IOSleep(1); }
	}
	if (!result) {
		requested = true;
		result = fgUpdate(&session, 0x4340u, 0x01u, 0x01u);
	}
	if (!result) { result = fgUpdate(&session, 0x4350u, 0xa0u, 0x80u); }
	if (!result) { delay(40); }
	bool granted = false;
	for (unsigned n = 0; !result && n < 50u; ++n) {
		result = fgByte(&session, 0x4310u, &active);
		if (result) { break; }
		if (active & 8u) { granted = true; break; }
		IOSleep(10);
	}
	if (!result && !granted) {
		result = fgRecord(&session, 0x4310u, "grant-wait", SWEET_SPMI_TIMEOUT);
	}
	if (!result && revision == 1u) { IOSleep(1); }
	uint8_t dmaCfg = 0;
	bool dmaChanged = false;
	if (!result) { result = fgByte(&session, 0x4371u, &dmaCfg); }
	if (!result && !(dmaCfg & 2u)) {
		dmaChanged = true;
		result = fgUpdate(&session, 0x4371u, 2u, 2u);
	}
	if (profile) {
		for (unsigned i = 0; !result && i < SWEET_FG_PROFILE_PREFIX_SIZE; ++i) {
			result = fgByte(&session, 0x4522u + i, &next.prefix[i]);
		}
		if (!result) { result = fgByte(&session, 0x4750u, &next.integrity); }
		if (!result) { result = fgByte(&session, 0x46eau, &lo); }
		if (!result) { result = fgByte(&session, 0x46ebu, &hi); }
		next.nominal_mah = (uint16_t)(lo | ((unsigned)hi << 8));
	} else {
		if (field == SWEET_FG_TEMPERATURE) { word = 328u; }
		else if (field == SWEET_FG_NOMINAL_CAPACITY) { word = 271u; }
		else if (field == SWEET_FG_PROFILE_INTEGRITY) { word = 299u; }
		else { word = (revision == 1u) ? 285u : 287u; }
		if (word >= 300u) { addr = 0x4820u + (word - 300u) * 2u; }
		else if (word >= 275u) { addr = 0x4720u + (word - 275u) * 2u; }
		else { addr = 0x4620u + (word - 170u) * 2u; }
		if (!result) { result = fgByte(&session, addr, &lo); }
		if (!result && field != SWEET_FG_PROFILE_INTEGRITY) {
			result = fgByte(&session, addr + 1u, &hi);
		}
	}
	if (!result) { result = fgByte(&session, 0x4370u, &dma); }
	if (!result && (dma & 6u)) {
		++fFgConsecDmaErr;
		SWEET_LOG_WARN("SWEET FG DMA: v3 phase=post sts=%#x field=%u consec=%u; sample rejected\n",
		    dma, field, fFgConsecDmaErr);
		if (fFgConsecDmaErr >= kSpFgMaxConsecErr) {
			fFgFailed = true;
		}
		result = fgRecord(&session, 0x4370u, "dma-post-status", SWEET_SPMI_IO);
	}
	if (dmaChanged) {
		int cleanup = fgUpdate(&session, 0x4371u, 2u, dmaCfg & 2u);
		if (cleanup) { fFgFailed = true; result = cleanup; }
	}
	if (requested) {
		int cleanup = fgRelease(&session);
		if (cleanup) { result = cleanup; }
	}
	if (peekChanged) {
		int cleanup = fgUpdate(&session, 0x41eeu, 0xffu, peek);
		if (cleanup) { fFgFailed = true; result = cleanup; }
	}
	if (!result) {
		fFgConsecDmaErr = 0u;
		if (profile) {
			next.completed_ns = nowNs();
			*profile = next;
		} else {
			*out = (uint16_t)(lo | ((unsigned)hi << 8));
		}
	}
	if (!fFgLastOperation[field] || fFgLastError[field] != result ||
	    (result && (fFgLastAddr[field] != session.addr ||
	    strcmp(fFgLastOperation[field], session.operation) != 0))) {
		if (result) {
			SWEET_LOG_WARN("SWEET FG ACCESS: v2 field=%u op=%s sid=2 addr=%#x ppid=%#x error=%d final-error=%d; value=unknown\n",
			    field, session.operation, session.addr, 0x200u | (session.addr >> 8),
			    session.error ? session.error : result, result);
		} else if (profile) {
			SWEET_LOG_INFO("SWEET FG PROFILE: v1 fixed prefix24; same-session integrity=%#x nominal=%u recovered=%u\n",
			    next.integrity, next.nominal_mah, fFgLastError[field] != 0);
		} else {
			SWEET_LOG_INFO("SWEET FG ACCESS: v2 field=%u rev=%u memtype=%#x raw=%#x recovered=%u\n",
			    field, revision, memtype, *out, fFgLastError[field] != 0);
		}
	}
	fFgLastError[field] = result;
	fFgLastAddr[field] = session.addr;
	fFgLastOperation[field] = session.operation;
	IOLockUnlock(lock);
	return result;
}

int
SweetSpmiArbiter::fgRead(unsigned field, uint16_t *out)
{
	if (!out || field > SWEET_FG_LEARNED_CAPACITY) { return SWEET_SPMI_INVALID; }
	return fgReadFixed(field, out, NULL);
}

int
SweetSpmiArbiter::fgReadProfile(struct sweet_fg_profile *out)
{
	if (!out) { return SWEET_SPMI_INVALID; }
	return fgReadFixed(4u, NULL, out);
}

int
SweetSpmiArbiter::handleRebootModeSysctl(struct sysctl_oid *oidp, void *arg1 __unused,
    int arg2 __unused, struct sysctl_req *req)
{
	char buf[32];
	const char *cur = __atomic_load_n(&fRebootFastboot, __ATOMIC_ACQUIRE) ? "fastboot" : "normal";
	strlcpy(buf, cur, sizeof(buf));
	int err = sysctl_handle_string(oidp, buf, sizeof(buf), req);
	if (err != 0 || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	if (strcmp(buf, "fastboot") == 0 || strcmp(buf, "bootloader") == 0) {
		struct sweet_spmi_charger_route route = {};
		int rrc = SWEET_SPMI_NOT_READY;
		if (__atomic_load_n(&fReady, __ATOMIC_ACQUIRE)) {
			irqLock();
			rrc = chargerRouteLocked(0u, 0x088Fu, &route);
			irqUnlock();
		}
		__atomic_store_n(&fRebootFastboot, 1, __ATOMIC_RELEASE);
		SWEET_LOG_INFO("SWEET REBOOT: armed mode=fastboot pon_route_rc=%d apid=%u ee=%u\n",
		    rrc, (unsigned)route.apid, (unsigned)route.write_ee);
		return 0;
	}
	if (strcmp(buf, "normal") == 0 || buf[0] == '\0') {
		__atomic_store_n(&fRebootFastboot, 0, __ATOMIC_RELEASE);
		SWEET_LOG_INFO("SWEET REBOOT: armed mode=normal\n");
		return 0;
	}
	return EINVAL;
}

void
SweetSpmiArbiter::prepareFastbootReboot(void)
{
	if (!__atomic_load_n(&fRebootFastboot, __ATOMIC_ACQUIRE)) {
		return;
	}
	uint8_t verified = 0;
	int ponRc = updateOwned(0u, 0x088Fu, 0xFEu, (0x02u << 1), &verified);
	/* SM8150 IMEM restart_reason @ 0x146bf65c = 0x77665500 (msm-poweroff.c) */
	vm_offset_t imem = ml_io_map_unmappable(0x146bf000ULL, 0x1000u, VM_WIMG_IO);
	int imemOk = 0;
	if (imem != 0) {
		__asm__ volatile("dmb oshst" ::: "memory");
		*(volatile uint32_t *)(imem + 0x65cu) = 0x77665500u;
		__asm__ volatile("dsb sy" ::: "memory");
		imemOk = (*(volatile uint32_t *)(imem + 0x65cu) == 0x77665500u) ? 1 : 0;
		ml_io_unmap(trunc_page(imem), round_page(0x1000u + (imem & PAGE_MASK)));
	}
	SWEET_LOG_INFO("SWEET REBOOT: fastboot prepared pon_rc=%d pon_val=%#x imem_ok=%d\n",
	    ponRc, (unsigned)verified, imemOk);
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */

int
SweetSpmiArbiter::read(unsigned sid, unsigned addr, uint8_t *out)
{
	unsigned peripheral = addr >> 8;
	if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) || !out || sid > 15u || addr > 0xffffu ||
	    (!(sid == 2u && peripheral == 0x01u) &&
	    !(sid == 0u && peripheral == 0x60u) &&
	    peripheral != 0x10u && peripheral != 0x11u && peripheral != 0x12u &&
	    peripheral != 0x13u && peripheral != 0x16u && peripheral != 0x40u &&
	    peripheral != 0x41u && peripheral != 0x42u && peripheral != 0x43u &&
	    peripheral != 0x48u)) {
		return -1;
	}
	irqLock();
	uint16_t apid = findApid((sid << 8) | peripheral);
	if (apid == kSpNoApid || fPoisoned[apid]) {
		irqUnlock();
		return -1;
	}
	unsigned off = 0x80u * apid;
	uint32_t cmd = (1u << 27) | ((addr & 0xffu) << 4);
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(fObs + off) = cmd; /* EXT_READL, BC=0 */
	__asm__ volatile("dsb osh" ::: "memory");
	for (unsigned i = 0; i < 1000u; ++i) {
		uint32_t status = rd32(fObs, off + 0x08u);
		if (status & 1u) {
			if (status & 0x0eu) {
				irqUnlock();
				return -1;
			}
			*out = (uint8_t)rd32(fObs, off + 0x18u);
			irqUnlock();
			return 0;
		}
		delay(1);
	}
	fPoisoned[apid] = true;
	SWEET_LOG_ERROR("SWEET BATTERY: SPMI timeout sid=%u addr=%#x APID=%u disabled\n",
	    sid, addr, apid);
	irqUnlock();
	return -1;
}

} // namespace

#if defined(ARM64_BOARD_CONFIG_MH2LM)
static int
sysctl_sweet_reboot_mode SYSCTL_HANDLER_ARGS
{
	return SweetSpmiArbiter::shared().handleRebootModeSysctl(oidp, arg1, arg2, req);
}

SYSCTL_PROC(_debug, OID_AUTO, sweet_reboot_mode,
    CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_reboot_mode, "A",
    "MH2LM reboot target mode (normal or fastboot)");
#endif

/* Public C-ABI entrypoints matching sweet_spmi.h / sweet_adc5.h / sweet_charger.h */
extern "C" {

int sweet_spmi_init(void) { return SweetSpmiArbiter::shared().init(); }
int sweet_spmi_read(unsigned sid, unsigned addr, uint8_t *out) { return SweetSpmiArbiter::shared().read(sid, addr, out); }
void sweet_spmi_irq_lock(void) { SweetSpmiArbiter::shared().irqLock(); }
void sweet_spmi_irq_ack_lock(void) { SweetSpmiArbiter::shared().irqAckLock(); }
void sweet_spmi_irq_unlock(void) { SweetSpmiArbiter::shared().irqUnlock(); }
int sweet_spmi_rw_poisoned_locked(unsigned apid) { return SweetSpmiArbiter::shared().rwPoisonedLocked(apid); }
void sweet_spmi_rw_poison_locked(unsigned apid) { SweetSpmiArbiter::shared().rwPoisonLocked(apid); }
void sweet_spmi_irq_diag(void) { SweetSpmiArbiter::shared().irqDiag(); }
void sweet_spmi_irq_diag_source(unsigned sid, unsigned peripheral, const char *name) {
	SweetSpmiArbiter::shared().irqDiagSource(sid, peripheral, name);
}
void sweet_spmi_irq_diag_source_parts(unsigned sid, unsigned peripheral, const char *name, unsigned parts) {
	SweetSpmiArbiter::shared().irqDiagSourceParts(sid, peripheral, name, parts);
}

#if defined(ARM64_BOARD_CONFIG_MH2LM)
int sweet_spmi_charger_get_route(unsigned sid, unsigned addr, struct sweet_spmi_charger_route *out) {
	return SweetSpmiArbiter::shared().chargerGetRoute(sid, addr, out);
}
int sweet_spmi_charger_read(unsigned sid, unsigned addr, uint8_t *out) {
	return SweetSpmiArbiter::shared().chargerRead(sid, addr, out);
}
int sweet_spmi_charger_update(unsigned sid, unsigned addr, unsigned mask, unsigned value, uint8_t *verified) {
	return SweetSpmiArbiter::shared().chargerUpdate(sid, addr, mask, value, verified);
}
int sweet_spmi_charger_pet_watchdog(void) {
	return SweetSpmiArbiter::shared().chargerPetWatchdog();
}
int sweet_spmi_battery_irq_read(unsigned peripheral, unsigned offset, uint8_t *out) {
	return SweetSpmiArbiter::shared().batteryIrqRead(peripheral, offset, out);
}
int sweet_spmi_adc5_inspect(struct sweet_adc5_preflight *out) {
	return SweetSpmiArbiter::shared().adc5Inspect(out);
}
int sweet_spmi_adc5_irq_read(unsigned offset, uint8_t *out) {
	return SweetSpmiArbiter::shared().adc5IrqRead(offset, out);
}
int sweet_spmi_adc5_capture_fault(struct sweet_adc5_fault *out) {
	return SweetSpmiArbiter::shared().adc5CaptureFault(out);
}
int sweet_spmi_adc5_begin(struct sweet_adc5_session *session, enum sweet_adc5_channel channel) {
	return SweetSpmiArbiter::shared().adc5Begin(session, channel);
}
int sweet_spmi_adc5_advance(struct sweet_adc5_session *session, enum sweet_adc5_cause cause,
    struct sweet_adc5_measurement *out) {
	return SweetSpmiArbiter::shared().adc5Advance(session, cause, out);
}
int sweet_spmi_adc5_abort(struct sweet_adc5_session *session) {
	return SweetSpmiArbiter::shared().adc5Abort(session);
}
int sweet_spmi_watchdog_capture_fault(struct sweet_watchdog_fault *out) {
	return SweetSpmiArbiter::shared().watchdogCaptureFault(out);
}
int sweet_spmi_fg_read(unsigned field, uint16_t *out) {
	return SweetSpmiArbiter::shared().fgRead(field, out);
}
int sweet_spmi_fg_read_profile(struct sweet_fg_profile *out) {
	return SweetSpmiArbiter::shared().fgReadProfile(out);
}
void sweet_reboot_prepare_fastboot(void) {
	SweetSpmiArbiter::shared().prepareFastbootReboot();
}
#endif

} /* extern "C" */

#endif /* ARM64_BOARD_CONFIG_SWEET */
