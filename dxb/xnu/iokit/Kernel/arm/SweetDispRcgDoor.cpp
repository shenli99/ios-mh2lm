/* C6-09: single-writer publication and execution router for
 * disp_cc_mdss_ahb_clk_src (root=0, CMD 0x22bc, CFG 0x22c0).
 *
 * The door lock is allocated once on first use and never freed so a late caller
 * arriving after the owner withdraws always observes a valid lock and an empty
 * owner slot rather than a freed lock or an unmapped window.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "SweetDispRcgDoor.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

static IOLock *dispRcgDoorLock;
static const SweetDispRcgDoor *dispRcgDoorOwner;

static IOLock *
disp_rcg_door_lock(void)
{
	IOLock *lock=__atomic_load_n(&dispRcgDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) {
		IOLock *candidate=IOLockAlloc();
		if (!candidate) return NULL;
		if (__atomic_compare_exchange_n(&dispRcgDoorLock,&lock,candidate,false,
		    __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
			lock=candidate;
		} else {
			IOLockFree(candidate);
		}
	}
	return lock;
}

const SweetDispRcgDoor *
sweet_disp_rcg_door(void)
{
	return __atomic_load_n(&dispRcgDoorOwner,__ATOMIC_ACQUIRE);
}

bool
sweet_disp_rcg_door_publish(const SweetDispRcgDoor *door)
{
	if (!door || !door->name || !door->context || !door->queryRcg || !door->stepRcg) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=cc2:0x6 phase=rcg-handoff result=%d detail=incomplete-door\n",
		 kIOReturnBadArgument);
		return false;
	}
	IOLock *lock=disp_rcg_door_lock();
	if (!lock) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=cc2:0x6 phase=rcg-handoff result=%d detail=lock-absent\n",
		 kIOReturnNoMemory);
		return false;
	}
	const SweetDispRcgDoor *held=NULL;
	bool ok=false;
	IOLockLock(lock);
	held=__atomic_load_n(&dispRcgDoorOwner,__ATOMIC_ACQUIRE);
	if (!held) {
		__atomic_store_n(&dispRcgDoorOwner,door,__ATOMIC_RELEASE);
		ok=true;
	}
	IOLockUnlock(lock);
	if (!ok) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=cc2:0x6 phase=rcg-handoff result=%d detail=door-taken owner=%s\n",
		 kIOReturnExclusiveAccess,held->name?held->name:"unknown");
		return false;
	}
	return true;
}

void
sweet_disp_rcg_door_withdraw(const SweetDispRcgDoor *door)
{
	IOLock *lock=__atomic_load_n(&dispRcgDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return;
	IOLockLock(lock);
	const SweetDispRcgDoor *held=__atomic_load_n(&dispRcgDoorOwner,__ATOMIC_ACQUIRE);
	if (held && (door==NULL || held==door)) {
		__atomic_store_n(&dispRcgDoorOwner,NULL,__ATOMIC_RELEASE);
	}
	IOLockUnlock(lock);
}

IOReturn
sweet_disp_rcg_door_query(uint32_t root,SweetDispRcgQuery *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out,0,sizeof *out);
	out->root=root;
	out->owner="none";
	out->detail="owner-absent";
	IOLock *lock=disp_rcg_door_lock();
	if (!lock) {
		out->detail="lock-absent";
		return kIOReturnNoMemory;
	}
	IOLockLock(lock);
	const SweetDispRcgDoor *door=__atomic_load_n(&dispRcgDoorOwner,__ATOMIC_ACQUIRE);
	if (!door || !door->queryRcg) {
		IOLockUnlock(lock);
		return kIOReturnNotReady;
	}
	IOReturn rc=door->queryRcg(door->context,root,out);
	IOLockUnlock(lock);
	return rc;
}

IOReturn
sweet_disp_rcg_door_step(uint32_t root,uint32_t step,uint32_t parentSel,
                         uint64_t targetHz,SweetDispRcgOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->root=root;
	op->step=step;
	op->targetHz=targetHz;
	op->owner="none";
	op->stage="handoff";
	op->detail="owner-absent";
	IOLock *lock=disp_rcg_door_lock();
	if (!lock) {
		op->detail="lock-absent";
		return kIOReturnNoMemory;
	}
	IOLockLock(lock);
	const SweetDispRcgDoor *door=__atomic_load_n(&dispRcgDoorOwner,__ATOMIC_ACQUIRE);
	if (!door || !door->stepRcg) {
		IOLockUnlock(lock);
		return kIOReturnNotReady;
	}
	IOReturn rc=door->stepRcg(door->context,root,step,parentSel,targetHz,op);
	IOLockUnlock(lock);
	return rc;
}
#endif /* ARM64_BOARD_CONFIG_MH2LM */
