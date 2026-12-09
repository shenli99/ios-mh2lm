/* SM8150 Apps RSC SLEEP/WAKE TCS hardware programmer (C8-03b). */
#include "IOQcomRscSleepTcs.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include "SweetRSCDatabase.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <string.h>

#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

namespace {

constexpr uint64_t kAppsDbLocatorPa   = 0x0c3f000cULL;
constexpr uint64_t kAppsDbLocatorLen  = 8ULL;
constexpr uint32_t kAppsDbMagic       = 0x0c0330dbu;
constexpr uint32_t kAppsDbHeaderBytes = 144u;

struct DbReaderCtx {
	const volatile uint32_t *base;
	uint32_t bytes;
};

static bool
dbReadWord(void *ctx, uint32_t offset, uint32_t *value)
{
	const DbReaderCtx *r = (const DbReaderCtx *)ctx;
	if (!r || !r->base || !value || (offset & 3u) != 0u ||
	    offset + sizeof(uint32_t) > r->bytes) {
		return false;
	}
	uint32_t v = r->base[offset >> 2];
#if defined(__aarch64__)
	__asm__ volatile("dmb oshld" ::: "memory");
#endif
	*value = v;
	return true;
}

static bool
lookupXoLvlAddress(uint32_t *addrOut, uint32_t *levelsOut)
{
	if (!addrOut) {
		return false;
	}
	*addrOut = 0u;
	if (levelsOut) {
		*levelsOut = 0u;
	}
	IOMemoryDescriptor *locDesc = IOMemoryDescriptor::withPhysicalAddress(
	    kAppsDbLocatorPa, kAppsDbLocatorLen, kIODirectionIn);
	if (!locDesc) {
		return false;
	}
	IOMemoryMap *locMap = locDesc->map(kIOMapInhibitCache);
	if (!locMap) {
		locDesc->release();
		return false;
	}
	const volatile uint32_t *loc =
	    (const volatile uint32_t *)locMap->getVirtualAddress();
	uint32_t dbPa = loc[0];
	uint32_t dbLen = loc[1];
#if defined(__aarch64__)
	__asm__ volatile("dmb oshld" ::: "memory");
#endif
	locMap->release();
	locDesc->release();

	if (dbPa == 0u || (dbPa & 3u) != 0u || dbLen < kAppsDbHeaderBytes ||
	    dbLen > 0x100000u) {
		return false;
	}
	IOMemoryDescriptor *dbDesc = IOMemoryDescriptor::withPhysicalAddress(
	    dbPa, dbLen, kIODirectionIn);
	if (!dbDesc) {
		return false;
	}
	IOMemoryMap *dbMap = dbDesc->map(kIOMapInhibitCache);
	if (!dbMap) {
		dbDesc->release();
		return false;
	}
	DbReaderCtx reader = {
		(const volatile uint32_t *)dbMap->getVirtualAddress(),
		dbLen
	};
	uint32_t magic = 0u;
	bool ok = false;
	if (dbReadWord(&reader, 4u, &magic) && magic == kAppsDbMagic) {
		SweetRSCResource res = {};
		unsigned loads = 0u;
		SweetRSCStage stage = SweetRSCStageNone;
		if (SweetRSCDatabase::lookup(&reader, dbReadWord, dbLen,
		    "xo.lvl", 0u, &res, &loads, &stage) &&
		    res.found && res.slave == SweetRSCSlaveArc &&
		    res.address != 0u && (res.address & 3u) == 0u) {
			*addrOut = res.address;
			if (levelsOut) {
				*levelsOut = res.levelCount;
			}
			ok = true;
		}
	}
	dbMap->release();
	dbDesc->release();
	return ok;
}

static bool
slotInRange(uint32_t slot, bool isWake)
{
	if (isWake) {
		return slot >= IOQcomRscSleepTcs::kWakeSlotFirst &&
		    slot < IOQcomRscSleepTcs::kWakeSlotFirst + IOQcomRscSleepTcs::kWakeSlotCount;
	}
	return slot >= IOQcomRscSleepTcs::kSleepSlotFirst &&
	    slot < IOQcomRscSleepTcs::kSleepSlotFirst + IOQcomRscSleepTcs::kSleepSlotCount;
}

static bool
slotIsIdleNonAmc(const SweetAppsDoor *door, uint32_t slot,
    uint32_t *ctrlOut, uint32_t *statusOut)
{
	uint32_t base = slot * IOQcomRscSleepTcs::kTcsStride;
	uint32_t st = door->read(door->context, base + IOQcomRscSleepTcs::kStatus);
	uint32_t ctrl = door->read(door->context, base + IOQcomRscSleepTcs::kControl);
	if (ctrlOut) {
		*ctrlOut = ctrl;
	}
	if (statusOut) {
		*statusOut = st;
	}
	if (st == 0u || st == ~0u || ctrl == ~0u) {
		return false;
	}
	if ((ctrl & (IOQcomRscSleepTcs::kAmcEnable | IOQcomRscSleepTcs::kAmcTrigger)) != 0u) {
		return false;
	}
	return true;
}

} /* namespace */

IOReturn
IOQcomRscSleepTcs::validateDoor(const SweetAppsDoor *door,
    uint32_t *tcsCountOut, uint32_t *ncptOut)
{
	if (!door || !door->read || !door->write || !door->identity) {
		return kIOReturnNotReady;
	}
	uint32_t id = 0u, solver = 0u, config = 0u;
	if (!door->identity(door->context, &id, &solver, &config)) {
		return kIOReturnNotReady;
	}
	uint32_t major = (id >> 16) & 0xffu;
	uint32_t tcsCount = (config >> 12) & 0x3fu;
	uint32_t ncpt = (config >> 27) & 0x1fu;
	if (major < 1u || major > 2u ||
	    tcsCount < kMinTcsCount || tcsCount > kMaxTcsCount ||
	    ncpt < kMinNcpt || ncpt > kMaxNcpt) {
		return kIOReturnUnsupported;
	}
	if (tcsCountOut) {
		*tcsCountOut = tcsCount;
	}
	if (ncptOut) {
		*ncptOut = ncpt;
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomRscSleepTcs::invalidateAll(const SweetAppsDoor *door, uint32_t *writesOut)
{
	if (writesOut) {
		*writesOut = 0u;
	}
	uint32_t tcsCount = 0u, ncpt = 0u;
	IOReturn kr = validateDoor(door, &tcsCount, &ncpt);
	if (kr != kIOReturnSuccess) {
		return kr;
	}
	const uint32_t firstSlot = kSleepSlotFirst;
	const uint32_t endSlot = kWakeSlotFirst + kWakeSlotCount;
	/* Pre-check all SLEEP/WAKE slots before writing anything. */
	for (uint32_t slot = firstSlot; slot < endSlot; slot++) {
		if (!slotIsIdleNonAmc(door, slot, NULL, NULL)) {
			return kIOReturnBusy;
		}
	}
	uint32_t writes = 0u;
	for (uint32_t slot = firstSlot; slot < endSlot; slot++) {
		uint32_t base = slot * kTcsStride;
		door->write(door->context, base + kCmdEnable, 0u);
		door->write(door->context, base + kWaitForCmpl, 0u);
		writes += 2u;
	}
	/* Read-back verification across every cleared slot. */
	for (uint32_t slot = firstSlot; slot < endSlot; slot++) {
		uint32_t base = slot * kTcsStride;
		uint32_t en = door->read(door->context, base + kCmdEnable);
		uint32_t wait = door->read(door->context, base + kWaitForCmpl);
		if (en != 0u || wait != 0u) {
			if (writesOut) {
				*writesOut = writes;
			}
			return kIOReturnIOError;
		}
	}
	if (writesOut) {
		*writesOut = writes;
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomRscSleepTcs::programSlot(const SweetAppsDoor *door, uint32_t slot,
    bool isWake, const IOQcomRscTcsCmd *cmds, uint32_t count,
    uint32_t *writesOut)
{
	if (writesOut) {
		*writesOut = 0u;
	}
	if (!slotInRange(slot, isWake) || !cmds || count == 0u) {
		return kIOReturnBadArgument;
	}
	uint32_t tcsCount = 0u, ncpt = 0u;
	IOReturn kr = validateDoor(door, &tcsCount, &ncpt);
	if (kr != kIOReturnSuccess) {
		return kr;
	}
	if (slot >= tcsCount || count > ncpt || count > kMaxNcpt) {
		return kIOReturnBadArgument;
	}
	for (uint32_t i = 0u; i < count; i++) {
		if (cmds[i].addr == 0u || (cmds[i].addr & 3u) != 0u) {
			return kIOReturnBadArgument;
		}
	}
	if (!slotIsIdleNonAmc(door, slot, NULL, NULL)) {
		return kIOReturnBusy;
	}

	const uint32_t base = slot * kTcsStride;
	uint32_t writes = 0u;
	/* Clear enable mask first so hardware never observes half-written entries. */
	door->write(door->context, base + kCmdEnable, 0u);
	writes++;

	uint32_t waitMask = 0u;
	uint32_t enMask = 0u;
	for (uint32_t i = 0u; i < count; i++) {
		uint32_t cmdOff = base + i * kCmdStride;
		uint32_t msgid = kMsgIdLen | kMsgIdWrite |
		    (cmds[i].wait ? kMsgIdRespReq : 0u);
		door->write(door->context, cmdOff + kCmdMsgId, msgid);
		door->write(door->context, cmdOff + kCmdAddr, cmds[i].addr);
		door->write(door->context, cmdOff + kCmdData, cmds[i].data);
		writes += 3u;
		enMask |= (1u << i);
		if (cmds[i].wait) {
			waitMask |= (1u << i);
		}
	}
	door->write(door->context, base + kWaitForCmpl, waitMask);
	door->write(door->context, base + kCmdEnable, enMask);
	writes += 2u;

	/* Verify programmed words and non-AMC idle state via readback. */
	uint32_t rbCtrl = 0u, rbSt = 0u;
	bool idleOk = slotIsIdleNonAmc(door, slot, &rbCtrl, &rbSt);
	uint32_t rbEn = door->read(door->context, base + kCmdEnable);
	uint32_t rbWait = door->read(door->context, base + kWaitForCmpl);
	uint32_t rbAddr0 = door->read(door->context, base + kCmdAddr);
	uint32_t rbData0 = door->read(door->context, base + kCmdData);
	if (!idleOk || rbEn != enMask || rbWait != waitMask ||
	    rbAddr0 != cmds[0].addr || rbData0 != cmds[0].data) {
		door->write(door->context, base + kCmdEnable, 0u);
		door->write(door->context, base + kWaitForCmpl, 0u);
		writes += 2u;
		if (writesOut) {
			*writesOut = writes;
		}
		return kIOReturnIOError;
	}
	if (writesOut) {
		*writesOut = writes;
	}
	return kIOReturnSuccess;
}

IOReturn
IOQcomRscSleepTcs::programSleepWake(const SweetAppsDoor *door,
    const IOQcomRscTcsCmd *sleepCmds, uint32_t sleepCount,
    const IOQcomRscTcsCmd *wakeCmds, uint32_t wakeCount,
    IOQcomRscSleepTcsStatus *statusOut)
{
	if (statusOut) {
		memset(statusOut, 0, sizeof(*statusOut));
	}
	uint32_t tcsCount = 0u, ncpt = 0u;
	IOReturn kr = validateDoor(door, &tcsCount, &ncpt);
	if (kr != kIOReturnSuccess) {
		return kr;
	}
	uint32_t totalWrites = 0u, w = 0u;
	kr = invalidateAll(door, &w);
	totalWrites += w;
	if (kr != kIOReturnSuccess) {
		return kr;
	}
	if (sleepCount > 0u) {
		kr = programSlot(door, kSleepSlotFirst, false, sleepCmds, sleepCount, &w);
		totalWrites += w;
		if (kr != kIOReturnSuccess) {
			uint32_t cw = 0u;
			(void)invalidateAll(door, &cw);
			return kr;
		}
	}
	if (wakeCount > 0u) {
		kr = programSlot(door, kWakeSlotFirst, true, wakeCmds, wakeCount, &w);
		totalWrites += w;
		if (kr != kIOReturnSuccess) {
			uint32_t cw = 0u;
			(void)invalidateAll(door, &cw);
			return kr;
		}
	}
	if (statusOut) {
		const uint32_t sBase = kSleepSlotFirst * kTcsStride;
		const uint32_t wBase = kWakeSlotFirst * kTcsStride;
		statusOut->valid        = true;
		statusOut->tcsCount     = tcsCount;
		statusOut->ncpt         = ncpt;
		statusOut->sleepSlot    = kSleepSlotFirst;
		statusOut->wakeSlot     = kWakeSlotFirst;
		statusOut->sleepEnable  = door->read(door->context, sBase + kCmdEnable);
		statusOut->wakeEnable   = door->read(door->context, wBase + kCmdEnable);
		statusOut->sleepControl = door->read(door->context, sBase + kControl);
		statusOut->wakeControl  = door->read(door->context, wBase + kControl);
		statusOut->sleepStatus  = door->read(door->context, sBase + kStatus);
		statusOut->wakeStatus   = door->read(door->context, wBase + kStatus);
		statusOut->writes       = totalWrites;
	}
	return kIOReturnSuccess;
}

extern "C" int
sweet_rsc_invalidate_sleep_wake(void)
{
	const SweetAppsDoor *door = sweet_apps_door();
	uint32_t writes = 0u;
	IOReturn kr = IOQcomRscSleepTcs::invalidateAll(door, &writes);
	return kr == kIOReturnSuccess ? 0 : -1;
}

extern "C" int
sweet_rsc_verify_c8_03b(void)
{
	uint32_t enable = 1u;
	(void)PE_parse_boot_argn("sweetrsctcs", &enable, sizeof(enable));
	if (enable == 0u) {
		SWEET_LOG_INFO("SWEET RSC SLEEP TCS: planID=C8-03b phase=skip reason=boot-arg-disabled writes=0\n");
		return 0;
	}
	const SweetAppsDoor *door = sweet_apps_door();
	if (!door) {
		SWEET_LOG_WARN("SWEET RSC SLEEP TCS: planID=C8-03b phase=skip reason=no-apps-door writes=0\n");
		return -1;
	}
	uint32_t xoAddr = 0u, xoLevels = 0u;
	if (!lookupXoLvlAddress(&xoAddr, &xoLevels)) {
		SWEET_LOG_WARN("SWEET RSC SLEEP TCS: planID=C8-03b phase=skip reason=xo-lookup-failed writes=0\n");
		return -1;
	}
	const IOQcomRscTcsCmd sleepCmd = { xoAddr, 0x0u, false };
	const IOQcomRscTcsCmd wakeCmd  = { xoAddr, 0x3u, false };
	IOQcomRscSleepTcsStatus st = {};
	IOReturn kr = IOQcomRscSleepTcs::programSleepWake(
	    door, &sleepCmd, 1u, &wakeCmd, 1u, &st);
	if (kr != kIOReturnSuccess) {
		SWEET_LOG_WARN("SWEET RSC SLEEP TCS: planID=C8-03b phase=program result=%d owner=%s addr=%#x\n",
		    kr, door->name ? door->name : "unknown", xoAddr);
		return -1;
	}
	SWEET_LOG_INFO("SWEET RSC SLEEP TCS: planID=C8-03b phase=program result=0 owner=%s drv=2 s-slot=%u w-slot=%u addr=%#x s-val=0x0 w-val=0x3 s-en=%#x w-en=%#x s-ctrl=%#x w-ctrl=%#x writes=%u\n",
	    door->name ? door->name : "unknown",
	    st.sleepSlot, st.wakeSlot, xoAddr,
	    st.sleepEnable, st.wakeEnable,
	    st.sleepControl, st.wakeControl, st.writes);

	uint32_t cleanWrites = 0u;
	IOReturn ckr = IOQcomRscSleepTcs::invalidateAll(door, &cleanWrites);
	uint32_t sEnAfter = door->read(door->context,
	    IOQcomRscSleepTcs::kSleepSlotFirst * IOQcomRscSleepTcs::kTcsStride + IOQcomRscSleepTcs::kCmdEnable);
	uint32_t wEnAfter = door->read(door->context,
	    IOQcomRscSleepTcs::kWakeSlotFirst * IOQcomRscSleepTcs::kTcsStride + IOQcomRscSleepTcs::kCmdEnable);
	bool cleanOk = (ckr == kIOReturnSuccess && sEnAfter == 0u && wEnAfter == 0u);
	SWEET_LOG_INFO("SWEET RSC SLEEP TCS: planID=C8-03b phase=cleanup result=%d clean=%u s-en=%#x w-en=%#x total-writes=%u\n",
	    ckr, cleanOk ? 1u : 0u, sEnAfter, wEnAfter, st.writes + cleanWrites);
	return cleanOk ? 0 : -1;
}

#else /* !ARM64_BOARD_CONFIG_MH2LM */

extern "C" int
sweet_rsc_verify_c8_03b(void)
{
	return 0;
}

extern "C" int
sweet_rsc_invalidate_sleep_wake(void)
{
	return 0;
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
