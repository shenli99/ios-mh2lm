/* C6-04: single-owner publication and router for public clock-handle bindings
 * and consumer leases issued by IOQcomClockProvider.
 *
 * The door lock is allocated once on first use and never freed so a late caller
 * arriving after the provider stops always observes a valid lock and an empty
 * owner slot rather than a freed lock or dangling provider.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "SweetClockLeaseDoor.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

static IOLock *clockLeaseDoorLock;
static const SweetClockLeaseDoor *clockLeaseDoorOwner;

static IOLock *
clock_lease_door_lock(void)
{
	IOLock *lock=__atomic_load_n(&clockLeaseDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) {
		IOLock *candidate=IOLockAlloc();
		if (!candidate) return NULL;
		if (__atomic_compare_exchange_n(&clockLeaseDoorLock,&lock,candidate,false,
		    __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
			lock=candidate;
		} else {
			IOLockFree(candidate);
		}
	}
	return lock;
}

const SweetClockLeaseDoor *
sweet_clock_lease_door(void)
{
	return __atomic_load_n(&clockLeaseDoorOwner,__ATOMIC_ACQUIRE);
}

bool
sweet_clock_lease_door_publish(const SweetClockLeaseDoor *door)
{
	if (!door || !door->name || !door->context || !door->bindGroup ||
	    !door->unbindGroup || !door->acquireLease || !door->releaseLease ||
	    !door->validateLease) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=cc2:0x7 phase=dsi-bind result=%d detail=incomplete-door\n",
		 kIOReturnBadArgument);
		return false;
	}
	IOLock *lock=clock_lease_door_lock();
	if (!lock) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=cc2:0x7 phase=dsi-bind result=%d detail=lock-absent\n",
		 kIOReturnNoMemory);
		return false;
	}
	const SweetClockLeaseDoor *held=NULL;
	bool ok=false;
	IOLockLock(lock);
	held=__atomic_load_n(&clockLeaseDoorOwner,__ATOMIC_ACQUIRE);
	if (!held) {
		__atomic_store_n(&clockLeaseDoorOwner,door,__ATOMIC_RELEASE);
		ok=true;
	}
	IOLockUnlock(lock);
	if (!ok) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=cc2:0x7 phase=dsi-bind result=%d detail=door-taken owner=%s\n",
		 kIOReturnExclusiveAccess,held->name?held->name:"unknown");
		return false;
	}
	return true;
}

void
sweet_clock_lease_door_withdraw(const SweetClockLeaseDoor *door)
{
	IOLock *lock=__atomic_load_n(&clockLeaseDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return;
	IOLockLock(lock);
	const SweetClockLeaseDoor *held=__atomic_load_n(&clockLeaseDoorOwner,__ATOMIC_ACQUIRE);
	if (held && (door==NULL || held==door)) {
		__atomic_store_n(&clockLeaseDoorOwner,NULL,__ATOMIC_RELEASE);
	}
	IOLockUnlock(lock);
}

IOReturn
sweet_clock_lease_door_bind(IOService *consumer,const char *groupName,
 uint32_t controller,const uint32_t *localIDs,unsigned count,uint32_t mask,
 SweetClockLeaseBindOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->controller=controller;
	op->mask=mask;
	op->owner="none";
	op->stage="bind";
	op->detail="provider-absent";
	IOLock *lock=clock_lease_door_lock();
	if (!lock) {
		op->detail="lock-absent";
		return kIOReturnNoMemory;
	}
	IOLockLock(lock);
	const SweetClockLeaseDoor *door=__atomic_load_n(&clockLeaseDoorOwner,__ATOMIC_ACQUIRE);
	if (!door || !door->bindGroup) {
		IOLockUnlock(lock);
		return kIOReturnNotReady;
	}
	IOReturn rc=door->bindGroup(door->context,consumer,groupName,controller,
	 localIDs,count,mask,op);
	IOLockUnlock(lock);
	return rc;
}

void
sweet_clock_lease_door_unbind(uint32_t bindingID)
{
	if (!bindingID) return;
	IOLock *lock=__atomic_load_n(&clockLeaseDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return;
	IOLockLock(lock);
	const SweetClockLeaseDoor *door=__atomic_load_n(&clockLeaseDoorOwner,__ATOMIC_ACQUIRE);
	if (door && door->unbindGroup) door->unbindGroup(door->context,bindingID);
	IOLockUnlock(lock);
}

IOReturn
sweet_clock_lease_door_acquire(uint32_t bindingID,const char *role,
 uint32_t mask,bool silent,SweetClockLeaseOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->bindingID=bindingID;
	op->mask=mask;
	op->owner="none";
	op->stage="lease";
	op->detail="provider-absent";
	IOLock *lock=clock_lease_door_lock();
	if (!lock) {
		op->detail="lock-absent";
		return kIOReturnNoMemory;
	}
	IOLockLock(lock);
	const SweetClockLeaseDoor *door=__atomic_load_n(&clockLeaseDoorOwner,__ATOMIC_ACQUIRE);
	if (!door || !door->acquireLease) {
		IOLockUnlock(lock);
		return kIOReturnNotReady;
	}
	IOReturn rc=door->acquireLease(door->context,bindingID,role,mask,silent,op);
	IOLockUnlock(lock);
	return rc;
}

IOReturn
sweet_clock_lease_door_release(uint32_t bindingID,uint64_t token,
 const char *role,bool silent,SweetClockLeaseOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->bindingID=bindingID;
	op->token=token;
	op->owner="none";
	op->stage="lease";
	op->detail="provider-absent";
	IOLock *lock=clock_lease_door_lock();
	if (!lock) {
		op->detail="lock-absent";
		return kIOReturnNoMemory;
	}
	IOLockLock(lock);
	const SweetClockLeaseDoor *door=__atomic_load_n(&clockLeaseDoorOwner,__ATOMIC_ACQUIRE);
	if (!door || !door->releaseLease) {
		IOLockUnlock(lock);
		return kIOReturnNotReady;
	}
	IOReturn rc=door->releaseLease(door->context,bindingID,token,role,silent,op);
	IOLockUnlock(lock);
	return rc;
}

IOReturn
sweet_clock_lease_door_validate(uint32_t bindingID,uint64_t token,
 uint64_t *generationOut)
{
	if (generationOut) *generationOut=0;
	if (!bindingID || !token) return kIOReturnBadArgument;
	IOLock *lock=__atomic_load_n(&clockLeaseDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return kIOReturnNotReady;
	IOLockLock(lock);
	const SweetClockLeaseDoor *door=__atomic_load_n(&clockLeaseDoorOwner,__ATOMIC_ACQUIRE);
	if (!door || !door->validateLease) {
		IOLockUnlock(lock);
		return kIOReturnNotReady;
	}
	IOReturn rc=door->validateLease(door->context,bindingID,token,generationOut);
	IOLockUnlock(lock);
	return rc;
}
#endif /* ARM64_BOARD_CONFIG_MH2LM */
