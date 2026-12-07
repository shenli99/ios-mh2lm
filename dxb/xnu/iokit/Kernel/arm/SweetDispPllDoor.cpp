/* C6-08: single-writer publication and execution router for disp_cc_pll1.
 *
 * The door lock is allocated once on first use and never freed so a late caller
 * arriving after the owner withdraws always observes a valid lock and an empty
 * owner slot rather than a freed lock or an unmapped window.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "SweetDispPllDoor.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

static IOLock *dispPllDoorLock;
static const SweetDispPllDoor *dispPllDoorOwner;

static IOLock *
disp_pll_door_lock(void)
{
	IOLock *lock=__atomic_load_n(&dispPllDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) {
		IOLock *candidate=IOLockAlloc();
		if (!candidate) return NULL;
		if (__atomic_compare_exchange_n(&dispPllDoorLock,&lock,candidate,false,
		    __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
			lock=candidate;
		} else {
			IOLockFree(candidate);
		}
	}
	return lock;
}

const SweetDispPllDoor *
sweet_disp_pll_door(void)
{
	return __atomic_load_n(&dispPllDoorOwner,__ATOMIC_ACQUIRE);
}

bool
sweet_disp_pll_door_publish(const SweetDispPllDoor *door)
{
	if (!door || !door->name || !door->context || !door->queryPll || !door->stepPll) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=cc2:0x4 phase=pll-handoff result=%d detail=incomplete-door\n",
		 kIOReturnBadArgument);
		return false;
	}
	IOLock *lock=disp_pll_door_lock();
	if (!lock) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=cc2:0x4 phase=pll-handoff result=%d detail=lock-absent\n",
		 kIOReturnNoMemory);
		return false;
	}
	const SweetDispPllDoor *held=NULL;
	bool ok=false;
	IOLockLock(lock);
	held=__atomic_load_n(&dispPllDoorOwner,__ATOMIC_ACQUIRE);
	if (!held) {
		__atomic_store_n(&dispPllDoorOwner,door,__ATOMIC_RELEASE);
		ok=true;
	}
	IOLockUnlock(lock);
	if (!ok) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=cc2:0x4 phase=pll-handoff result=%d detail=door-taken owner=%s\n",
		 kIOReturnExclusiveAccess,held->name?held->name:"unknown");
		return false;
	}
	return true;
}

void
sweet_disp_pll_door_withdraw(const SweetDispPllDoor *door)
{
	IOLock *lock=__atomic_load_n(&dispPllDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return;
	IOLockLock(lock);
	const SweetDispPllDoor *held=__atomic_load_n(&dispPllDoorOwner,__ATOMIC_ACQUIRE);
	if (held && (door==NULL || held==door)) {
		__atomic_store_n(&dispPllDoorOwner,NULL,__ATOMIC_RELEASE);
	}
	IOLockUnlock(lock);
}

IOReturn
sweet_disp_pll_door_query(uint32_t pll,SweetDispPllQuery *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out,0,sizeof *out);
	out->pll=pll;
	out->owner="none";
	out->detail="owner-absent";
	IOLock *lock=disp_pll_door_lock();
	if (!lock) {
		out->detail="lock-absent";
		return kIOReturnNoMemory;
	}
	IOLockLock(lock);
	const SweetDispPllDoor *door=__atomic_load_n(&dispPllDoorOwner,__ATOMIC_ACQUIRE);
	if (!door || !door->queryPll) {
		IOLockUnlock(lock);
		return kIOReturnNotReady;
	}
	IOReturn rc=door->queryPll(door->context,pll,out);
	IOLockUnlock(lock);
	return rc;
}

IOReturn
sweet_disp_pll_door_step(uint32_t pll,uint32_t step,uint32_t cursor,SweetDispPllOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->pll=pll;
	op->step=step;
	op->cursor=cursor;
	op->owner="none";
	op->stage="handoff";
	op->detail="owner-absent";
	IOLock *lock=disp_pll_door_lock();
	if (!lock) {
		op->detail="lock-absent";
		return kIOReturnNoMemory;
	}
	IOLockLock(lock);
	const SweetDispPllDoor *door=__atomic_load_n(&dispPllDoorOwner,__ATOMIC_ACQUIRE);
	if (!door || !door->stepPll) {
		IOLockUnlock(lock);
		return kIOReturnNotReady;
	}
	IOReturn rc=door->stepPll(door->context,pll,step,cursor,op);
	IOLockUnlock(lock);
	return rc;
}

bool
sweet_disp_pll_door_can_stop(void)
{
	IOLock *lock=disp_pll_door_lock();
	if (!lock) return false;
	IOLockLock(lock);
	const SweetDispPllDoor *door=__atomic_load_n(&dispPllDoorOwner,__ATOMIC_ACQUIRE);
	bool ok=(door && door->stopPll && door->startPll);
	IOLockUnlock(lock);
	return ok;
}

IOReturn
sweet_disp_pll_door_stop(uint32_t pll,SweetDispPllStopOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->pll=pll;
	op->owner="none";
	op->stage="admission";
	op->detail="owner-absent";
	IOLock *lock=disp_pll_door_lock();
	if (!lock) {
		op->detail="lock-absent";
		return kIOReturnNoMemory;
	}
	IOLockLock(lock);
	const SweetDispPllDoor *door=__atomic_load_n(&dispPllDoorOwner,__ATOMIC_ACQUIRE);
	if (!door || !door->stopPll) {
		if (door) {
			op->owner=door->name?door->name:"unknown";
			op->detail="stop-unsupported";
		}
		IOLockUnlock(lock);
		return door ? kIOReturnUnsupported : kIOReturnNotReady;
	}
	IOReturn rc=door->stopPll(door->context,pll,op);
	IOLockUnlock(lock);
	return rc;
}

IOReturn
sweet_disp_pll_door_start(uint32_t pll,SweetDispPllRestartOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->pll=pll;
	op->owner="none";
	op->stage="admission";
	op->detail="owner-absent";
	IOLock *lock=disp_pll_door_lock();
	if (!lock) {
		op->detail="lock-absent";
		return kIOReturnNoMemory;
	}
	IOLockLock(lock);
	const SweetDispPllDoor *door=__atomic_load_n(&dispPllDoorOwner,__ATOMIC_ACQUIRE);
	if (!door || !door->startPll) {
		if (door) {
			op->owner=door->name?door->name:"unknown";
			op->detail="start-unsupported";
		}
		IOLockUnlock(lock);
		return door ? kIOReturnUnsupported : kIOReturnNotReady;
	}
	IOReturn rc=door->startPll(door->context,pll,op);
	IOLockUnlock(lock);
	return rc;
}
#endif /* ARM64_BOARD_CONFIG_MH2LM */
