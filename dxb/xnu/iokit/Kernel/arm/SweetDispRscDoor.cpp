/* C6-11 / C6-13: single-owner publication, lease-gated execution router, and
 * INTID 161 platform interrupt claim router for display RSC.
 *
 * Both locks (door IOLock for thread-context operations and IRQ IOSimpleLock
 * for top-half INTID 161 dispatch) are allocated once on first use and never
 * freed, so late callers or late interrupts arriving after withdrawal always
 * observe valid locks and empty owner slots.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "SweetDispRscDoor.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

static IOLock *dispRscDoorLock;
static const SweetDispRscDoor *dispRscDoorOwner;
static uint32_t dispRscEpochCounter;

static IOSimpleLock *dispRscIrqLock;
static bool (*dispRscIrqFn)(void *);
static void *dispRscIrqCtx;

static IOLock *
disp_rsc_door_lock(void)
{
	IOLock *lock=__atomic_load_n(&dispRscDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) {
		IOLock *candidate=IOLockAlloc();
		if (!candidate) return NULL;
		if (__atomic_compare_exchange_n(&dispRscDoorLock,&lock,candidate,false,
		    __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
			lock=candidate;
		} else {
			IOLockFree(candidate);
		}
	}
	return lock;
}

static IOSimpleLock *
disp_rsc_irq_lock(void)
{
	IOSimpleLock *lock=__atomic_load_n(&dispRscIrqLock,__ATOMIC_ACQUIRE);
	if (!lock) {
		IOSimpleLock *candidate=IOSimpleLockAlloc();
		if (!candidate) return NULL;
		if (__atomic_compare_exchange_n(&dispRscIrqLock,&lock,candidate,false,
		    __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
			lock=candidate;
		} else {
			IOSimpleLockFree(candidate);
		}
	}
	return lock;
}

const SweetDispRscDoor *
sweet_disp_rsc_door(void)
{
	return __atomic_load_n(&dispRscDoorOwner,__ATOMIC_ACQUIRE);
}

bool
sweet_disp_rsc_irq_claim_legacy(void *context, bool (*handler)(void *))
{
	if (!context || !handler) return false;
	IOSimpleLock *ilock=disp_rsc_irq_lock();
	if (!ilock) return false;
	bool ok=false;
	IOInterruptState saved=IOSimpleLockLockDisableInterrupt(ilock);
	if (!dispRscIrqFn) {
		dispRscIrqFn=handler;
		dispRscIrqCtx=context;
		ok=true;
	}
	IOSimpleLockUnlockEnableInterrupt(ilock,saved);
	return ok;
}

void
sweet_disp_rsc_irq_release_legacy(void *context)
{
	IOSimpleLock *ilock=__atomic_load_n(&dispRscIrqLock,__ATOMIC_ACQUIRE);
	if (!ilock) return;
	IOInterruptState saved=IOSimpleLockLockDisableInterrupt(ilock);
	if (dispRscIrqCtx==context) {
		dispRscIrqFn=NULL;
		dispRscIrqCtx=NULL;
	}
	IOSimpleLockUnlockEnableInterrupt(ilock,saved);
}

bool
sweet_disp_rsc_door_publish(SweetDispRscDoor *door)
{
	if (!door || !door->name || !door->context || !door->observeWithLease) {
		SWEET_LOG_ERROR("SWEET DISP RSC: phase=door result=%d channel=display detail=incomplete-door\n",
		 kIOReturnBadArgument);
		return false;
	}
	if (door->executor && (!door->readReg || !door->writeReg || !door->prepareLine ||
	    !door->admitTrigger || !door->armTrigger || !door->quietLine ||
	    !door->irq || !door->install)) {
		SWEET_LOG_ERROR("SWEET DISP RSC: phase=door result=%d channel=display detail=incomplete-executor-door\n",
		 kIOReturnBadArgument);
		return false;
	}
	IOLock *lock=disp_rsc_door_lock();
	if (!lock) {
		SWEET_LOG_ERROR("SWEET DISP RSC: phase=door result=%d channel=display detail=lock-absent\n",
		 kIOReturnNoMemory);
		return false;
	}
	IOSimpleLock *ilock=door->executor ? disp_rsc_irq_lock() : NULL;
	if (door->executor && !ilock) {
		SWEET_LOG_ERROR("SWEET DISP RSC: phase=door result=%d channel=display detail=irq-lock-absent\n",
		 kIOReturnNoMemory);
		return false;
	}
	const SweetDispRscDoor *held=NULL;
	bool ok=false;
	bool irqConflict=false;
	IOLockLock(lock);
	held=__atomic_load_n(&dispRscDoorOwner,__ATOMIC_ACQUIRE);
	if (!held) {
		if (door->executor) {
			IOInterruptState saved=IOSimpleLockLockDisableInterrupt(ilock);
			if (!dispRscIrqFn) {
				dispRscIrqFn=door->irq;
				dispRscIrqCtx=door->context;
				door->epoch=__atomic_add_fetch(&dispRscEpochCounter,1u,__ATOMIC_ACQ_REL);
				__atomic_store_n(&dispRscDoorOwner,door,__ATOMIC_RELEASE);
				ok=true;
			} else {
				irqConflict=true;
			}
			IOSimpleLockUnlockEnableInterrupt(ilock,saved);
		} else {
			door->epoch=0;
			__atomic_store_n(&dispRscDoorOwner,door,__ATOMIC_RELEASE);
			ok=true;
		}
	}
	IOLockUnlock(lock);
	if (!ok) {
		if (irqConflict) {
			SWEET_LOG_WARN("SWEET DISP RSC: phase=door result=%d channel=display detail=irq-line-taken\n",
			 kIOReturnExclusiveAccess);
		} else {
			SWEET_LOG_WARN("SWEET DISP RSC: phase=door result=%d channel=display detail=door-taken owner=%s\n",
			 kIOReturnExclusiveAccess,held&&held->name?held->name:"unknown");
		}
		return false;
	}
	if (door->executor) {
		uint32_t stores=door->writes ? door->writes(door->context) : 0u;
		uint32_t irqs=door->irqs ? door->irqs(door->context) : 0u;
		SWEET_LOG_INFO("SWEET DISP DOOR: phase=publish result=0 owner=%s intid=%u mode=executor epoch=%u stores=%u irqs=%u\n",
		 door->name,kSweetDispRscDoorIntid,door->epoch,stores,irqs);
	}
	return true;
}

void
sweet_disp_rsc_door_withdraw(const SweetDispRscDoor *door)
{
	IOLock *lock=__atomic_load_n(&dispRscDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return;
	IOLockLock(lock);
	const SweetDispRscDoor *held=__atomic_load_n(&dispRscDoorOwner,__ATOMIC_ACQUIRE);
	if (held && (door==NULL || held==door)) {
		if (held->executor) {
			IOSimpleLock *ilock=__atomic_load_n(&dispRscIrqLock,__ATOMIC_ACQUIRE);
			if (ilock) {
				IOInterruptState saved=IOSimpleLockLockDisableInterrupt(ilock);
				if (dispRscIrqCtx==held->context) {
					dispRscIrqFn=NULL;
					dispRscIrqCtx=NULL;
				}
				IOSimpleLockUnlockEnableInterrupt(ilock,saved);
			}
		}
		__atomic_store_n(&dispRscDoorOwner,NULL,__ATOMIC_RELEASE);
	}
	IOLockUnlock(lock);
}

IOReturn
sweet_disp_rsc_door_observe(uint32_t bindingID, uint64_t leaseToken,
                            SweetDispRscObservation *out)
{
	if (out) {
		memset(out,0,sizeof(*out));
		out->bindingID=bindingID;
		out->leaseToken=leaseToken;
		out->owner="none";
		out->detail="no-door";
	}
	IOLock *lock=__atomic_load_n(&dispRscDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return kIOReturnNotReady;
	IOLockLock(lock);
	const SweetDispRscDoor *door=__atomic_load_n(&dispRscDoorOwner,__ATOMIC_ACQUIRE);
	IOReturn rc=kIOReturnNotReady;
	if (door && door->observeWithLease) {
		rc=door->observeWithLease(door->context,bindingID,leaseToken,out);
	}
	IOLockUnlock(lock);
	return rc;
}

IOReturn
sweet_disp_rsc_door_read(uint32_t bindingID, uint64_t leaseToken,
                         uint32_t window, uint32_t offset, uint32_t *valueOut)
{
	if (valueOut) *valueOut=~0u;
	IOLock *lock=__atomic_load_n(&dispRscDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return kIOReturnNotReady;
	IOLockLock(lock);
	const SweetDispRscDoor *door=__atomic_load_n(&dispRscDoorOwner,__ATOMIC_ACQUIRE);
	IOReturn rc=kIOReturnNotReady;
	if (door && door->executor && door->readReg) {
		rc=door->readReg(door->context,bindingID,leaseToken,window,offset,valueOut);
	}
	IOLockUnlock(lock);
	return rc;
}

IOReturn
sweet_disp_rsc_door_write(uint32_t bindingID, uint64_t leaseToken,
                          uint32_t window, uint32_t offset, uint32_t value)
{
	IOLock *lock=__atomic_load_n(&dispRscDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return kIOReturnNotReady;
	IOLockLock(lock);
	const SweetDispRscDoor *door=__atomic_load_n(&dispRscDoorOwner,__ATOMIC_ACQUIRE);
	IOReturn rc=kIOReturnNotReady;
	if (door && door->executor && door->writeReg) {
		rc=door->writeReg(door->context,bindingID,leaseToken,window,offset,value);
	}
	IOLockUnlock(lock);
	return rc;
}

IOReturn
sweet_disp_rsc_door_prepare_line(uint32_t bindingID, uint64_t leaseToken)
{
	IOLock *lock=__atomic_load_n(&dispRscDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return kIOReturnNotReady;
	IOLockLock(lock);
	const SweetDispRscDoor *door=__atomic_load_n(&dispRscDoorOwner,__ATOMIC_ACQUIRE);
	IOReturn rc=kIOReturnNotReady;
	if (door && door->executor && door->prepareLine) {
		rc=door->prepareLine(door->context,bindingID,leaseToken);
	}
	IOLockUnlock(lock);
	return rc;
}

IOReturn
sweet_disp_rsc_door_admit_trigger(uint32_t bindingID, uint64_t leaseToken)
{
	IOLock *lock=__atomic_load_n(&dispRscDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return kIOReturnNotReady;
	IOLockLock(lock);
	const SweetDispRscDoor *door=__atomic_load_n(&dispRscDoorOwner,__ATOMIC_ACQUIRE);
	IOReturn rc=kIOReturnNotReady;
	if (door && door->executor && door->admitTrigger) {
		rc=door->admitTrigger(door->context,bindingID,leaseToken);
	}
	IOLockUnlock(lock);
	return rc;
}

IOReturn
sweet_disp_rsc_door_arm_trigger(uint32_t bindingID, uint64_t leaseToken,
                                uint32_t slotBase, uint32_t controlValue)
{
	IOLock *lock=__atomic_load_n(&dispRscDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return kIOReturnNotReady;
	IOLockLock(lock);
	const SweetDispRscDoor *door=__atomic_load_n(&dispRscDoorOwner,__ATOMIC_ACQUIRE);
	IOReturn rc=kIOReturnNotReady;
	if (door && door->executor && door->armTrigger) {
		rc=door->armTrigger(door->context,bindingID,leaseToken,slotBase,controlValue);
	}
	IOLockUnlock(lock);
	return rc;
}

void
sweet_disp_rsc_door_quiet_line(void)
{
	IOLock *lock=__atomic_load_n(&dispRscDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return;
	IOLockLock(lock);
	const SweetDispRscDoor *door=__atomic_load_n(&dispRscDoorOwner,__ATOMIC_ACQUIRE);
	if (door && door->executor && door->quietLine) {
		door->quietLine(door->context);
	}
	IOLockUnlock(lock);
}

bool
sweet_disp_rsc_door_install(void *target, bool (*callback)(void *), uint32_t *epochOut)
{
	if (epochOut) *epochOut=0;
	IOLock *lock=__atomic_load_n(&dispRscDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return false;
	IOLockLock(lock);
	const SweetDispRscDoor *door=__atomic_load_n(&dispRscDoorOwner,__ATOMIC_ACQUIRE);
	bool ok=false;
	if (door && door->executor && door->install) {
		ok=door->install(door->context,target,callback);
		if (ok && epochOut) *epochOut=door->epoch;
	}
	IOLockUnlock(lock);
	return ok;
}

uint32_t
sweet_disp_rsc_door_stores(void)
{
	IOLock *lock=__atomic_load_n(&dispRscDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return 0u;
	IOLockLock(lock);
	const SweetDispRscDoor *door=__atomic_load_n(&dispRscDoorOwner,__ATOMIC_ACQUIRE);
	uint32_t v=(door && door->writes) ? door->writes(door->context) : 0u;
	IOLockUnlock(lock);
	return v;
}

uint32_t
sweet_disp_rsc_door_irqs(void)
{
	IOLock *lock=__atomic_load_n(&dispRscDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return 0u;
	IOLockLock(lock);
	const SweetDispRscDoor *door=__atomic_load_n(&dispRscDoorOwner,__ATOMIC_ACQUIRE);
	uint32_t v=(door && door->irqs) ? door->irqs(door->context) : 0u;
	IOLockUnlock(lock);
	return v;
}

uint32_t
sweet_disp_rsc_door_epoch(void)
{
	const SweetDispRscDoor *door=__atomic_load_n(&dispRscDoorOwner,__ATOMIC_ACQUIRE);
	return (door && door->executor) ? door->epoch : 0u;
}

extern "C" bool
sweet_mdss_noc_irq(unsigned int intid)
{
	if (intid!=kSweetDispRscDoorIntid) return false;
	IOSimpleLock *ilock=__atomic_load_n(&dispRscIrqLock,__ATOMIC_ACQUIRE);
	if (ilock) {
		IOInterruptState saved=IOSimpleLockLockDisableInterrupt(ilock);
		if (dispRscIrqFn) (void)dispRscIrqFn(dispRscIrqCtx);
		IOSimpleLockUnlockEnableInterrupt(ilock,saved);
	}
	return true;
}
#endif /* ARM64_BOARD_CONFIG_MH2LM */
