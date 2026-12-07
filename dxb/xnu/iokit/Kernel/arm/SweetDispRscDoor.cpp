/* C6-11: single-owner publication and read-only observation router for the
 * display IOQcomRSCChannel instance (display DRV0, INTID 161).
 *
 * The door lock is allocated once on first use and never freed so a late caller
 * arriving after the channel withdraws always observes a valid lock and an
 * empty owner slot rather than a freed lock or an unmapped window.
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

const SweetDispRscDoor *
sweet_disp_rsc_door(void)
{
	return __atomic_load_n(&dispRscDoorOwner,__ATOMIC_ACQUIRE);
}

bool
sweet_disp_rsc_door_publish(const SweetDispRscDoor *door)
{
	if (!door || !door->name || !door->context || !door->observeWithLease) {
		SWEET_LOG_ERROR("SWEET DISP RSC: phase=door result=%d channel=display detail=incomplete-door\n",
		 kIOReturnBadArgument);
		return false;
	}
	IOLock *lock=disp_rsc_door_lock();
	if (!lock) {
		SWEET_LOG_ERROR("SWEET DISP RSC: phase=door result=%d channel=display detail=lock-absent\n",
		 kIOReturnNoMemory);
		return false;
	}
	const SweetDispRscDoor *held=NULL;
	bool ok=false;
	IOLockLock(lock);
	held=__atomic_load_n(&dispRscDoorOwner,__ATOMIC_ACQUIRE);
	if (!held) {
		__atomic_store_n(&dispRscDoorOwner,door,__ATOMIC_RELEASE);
		ok=true;
	}
	IOLockUnlock(lock);
	if (!ok) {
		SWEET_LOG_WARN("SWEET DISP RSC: phase=door result=%d channel=display detail=door-taken owner=%s\n",
		 kIOReturnExclusiveAccess,held->name?held->name:"unknown");
		return false;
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
#endif /* ARM64_BOARD_CONFIG_MH2LM */
