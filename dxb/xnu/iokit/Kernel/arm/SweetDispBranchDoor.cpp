/* C6-03: single-writer publication and execution router for migrated display
 * clock branches.
 *
 * The door lock is allocated once on first use and never freed so a late caller
 * arriving after the owner withdraws always observes a valid lock and an empty
 * owner slot rather than a freed lock or an unmapped window.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "SweetDispBranchDoor.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

static IOLock *dispBranchDoorLock;
static const SweetDispBranchDoor *dispBranchDoorOwner;

static IOLock *
disp_branch_door_lock(void)
{
	IOLock *lock=__atomic_load_n(&dispBranchDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) {
		IOLock *candidate=IOLockAlloc();
		if (!candidate) return NULL;
		if (__atomic_compare_exchange_n(&dispBranchDoorLock,&lock,candidate,false,
		    __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
			lock=candidate;
		} else {
			IOLockFree(candidate);
		}
	}
	return lock;
}

const SweetDispBranchDoor *
sweet_disp_branch_door(void)
{
	return __atomic_load_n(&dispBranchDoorOwner,__ATOMIC_ACQUIRE);
}

bool
sweet_disp_branch_door_publish(const SweetDispBranchDoor *door)
{
	if (!door || !door->name || !door->context || !door->voteBranch) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=cc2:0x5 phase=branch-handoff result=%d detail=incomplete-door\n",
		 kIOReturnBadArgument);
		return false;
	}
	IOLock *lock=disp_branch_door_lock();
	if (!lock) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=cc2:0x5 phase=branch-handoff result=%d detail=lock-absent\n",
		 kIOReturnNoMemory);
		return false;
	}
	const SweetDispBranchDoor *held=NULL;
	bool ok=false;
	IOLockLock(lock);
	held=__atomic_load_n(&dispBranchDoorOwner,__ATOMIC_ACQUIRE);
	if (!held) {
		__atomic_store_n(&dispBranchDoorOwner,door,__ATOMIC_RELEASE);
		ok=true;
	}
	IOLockUnlock(lock);
	if (!ok) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=cc2:0x5 phase=branch-handoff result=%d detail=door-taken owner=%s\n",
		 kIOReturnExclusiveAccess,held->name?held->name:"unknown");
		return false;
	}
	return true;
}

void
sweet_disp_branch_door_withdraw(const SweetDispBranchDoor *door)
{
	IOLock *lock=__atomic_load_n(&dispBranchDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return;
	IOLockLock(lock);
	const SweetDispBranchDoor *held=__atomic_load_n(&dispBranchDoorOwner,__ATOMIC_ACQUIRE);
	if (held && (door==NULL || held==door)) {
		__atomic_store_n(&dispBranchDoorOwner,NULL,__ATOMIC_RELEASE);
	}
	IOLockUnlock(lock);
}

IOReturn
sweet_disp_branch_door_query(uint32_t branch,SweetDispBranchQuery *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out,0,sizeof *out);
	out->branch=branch;
	out->owner="none";
	out->detail="owner-absent";
	IOLock *lock=disp_branch_door_lock();
	if (!lock) {
		out->detail="lock-absent";
		return kIOReturnNoMemory;
	}
	IOLockLock(lock);
	const SweetDispBranchDoor *door=__atomic_load_n(&dispBranchDoorOwner,__ATOMIC_ACQUIRE);
	if (!door || !door->queryBranch) {
		IOLockUnlock(lock);
		return kIOReturnNotReady;
	}
	IOReturn rc=door->queryBranch(door->context,branch,out);
	IOLockUnlock(lock);
	return rc;
}

IOReturn
sweet_disp_branch_door_vote(uint32_t branch,bool enable,SweetDispBranchOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->branch=branch;
	op->enable=enable;
	op->owner="none";
	op->stage="handoff";
	op->detail="owner-absent";
	IOLock *lock=disp_branch_door_lock();
	if (!lock) {
		op->detail="lock-absent";
		return kIOReturnNoMemory;
	}
	IOLockLock(lock);
	const SweetDispBranchDoor *door=__atomic_load_n(&dispBranchDoorOwner,__ATOMIC_ACQUIRE);
	if (!door || !door->voteBranch) {
		IOLockUnlock(lock);
		return kIOReturnNotReady;
	}
	IOReturn rc=door->voteBranch(door->context,branch,enable,op);
	IOLockUnlock(lock);
	return rc;
}
#endif /* ARM64_BOARD_CONFIG_MH2LM */
