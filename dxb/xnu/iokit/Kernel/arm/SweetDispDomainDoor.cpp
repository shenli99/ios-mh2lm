/* C6-07: single-writer publication and execution router for the MDSS core GDSC
 * power domain (domain=0, GDSCR 0x3000, cc2:0x3).
 *
 * The door lock is allocated once on first use and never freed so a late caller
 * arriving after the owner withdraws always observes a valid lock and an empty
 * owner slot rather than a freed lock or an unmapped window.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "SweetDispDomainDoor.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <string.h>
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

static IOLock *dispDomainDoorLock;
static const SweetDispDomainDoor *dispDomainDoorOwner;

static IOLock *
disp_domain_door_lock(void)
{
	IOLock *lock=__atomic_load_n(&dispDomainDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) {
		IOLock *candidate=IOLockAlloc();
		if (!candidate) return NULL;
		if (__atomic_compare_exchange_n(&dispDomainDoorLock,&lock,candidate,false,
		    __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
			lock=candidate;
		} else {
			IOLockFree(candidate);
		}
	}
	return lock;
}

const SweetDispDomainDoor *
sweet_disp_domain_door(void)
{
	return __atomic_load_n(&dispDomainDoorOwner,__ATOMIC_ACQUIRE);
}

bool
sweet_disp_domain_door_publish(const SweetDispDomainDoor *door)
{
	if (!door || !door->name || !door->context || !door->queryDomain || !door->holdDomain) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=cc2:0x3 phase=gdsc-handoff result=%d detail=incomplete-door\n",
		 kIOReturnBadArgument);
		return false;
	}
	IOLock *lock=disp_domain_door_lock();
	if (!lock) {
		SWEET_LOG_ERROR("SWEET CLOCK: planID=C6 resource=cc2:0x3 phase=gdsc-handoff result=%d detail=lock-absent\n",
		 kIOReturnNoMemory);
		return false;
	}
	const SweetDispDomainDoor *held=NULL;
	bool ok=false;
	IOLockLock(lock);
	held=__atomic_load_n(&dispDomainDoorOwner,__ATOMIC_ACQUIRE);
	if (!held) {
		__atomic_store_n(&dispDomainDoorOwner,door,__ATOMIC_RELEASE);
		ok=true;
	}
	IOLockUnlock(lock);
	if (!ok) {
		SWEET_LOG_WARN("SWEET CLOCK: planID=C6 resource=cc2:0x3 phase=gdsc-handoff result=%d detail=door-taken owner=%s\n",
		 kIOReturnExclusiveAccess,held->name?held->name:"unknown");
		return false;
	}
	return true;
}

void
sweet_disp_domain_door_withdraw(const SweetDispDomainDoor *door)
{
	IOLock *lock=__atomic_load_n(&dispDomainDoorLock,__ATOMIC_ACQUIRE);
	if (!lock) return;
	IOLockLock(lock);
	const SweetDispDomainDoor *held=__atomic_load_n(&dispDomainDoorOwner,__ATOMIC_ACQUIRE);
	if (held && (door==NULL || held==door)) {
		__atomic_store_n(&dispDomainDoorOwner,NULL,__ATOMIC_RELEASE);
	}
	IOLockUnlock(lock);
}

IOReturn
sweet_disp_domain_door_query(uint32_t domain,SweetDispDomainQuery *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out,0,sizeof *out);
	out->domain=domain;
	out->owner="none";
	out->detail="owner-absent";
	IOLock *lock=disp_domain_door_lock();
	if (!lock) {
		out->detail="lock-absent";
		return kIOReturnNoMemory;
	}
	IOLockLock(lock);
	const SweetDispDomainDoor *door=__atomic_load_n(&dispDomainDoorOwner,__ATOMIC_ACQUIRE);
	if (!door || !door->queryDomain) {
		IOLockUnlock(lock);
		return kIOReturnNotReady;
	}
	IOReturn rc=door->queryDomain(door->context,domain,out);
	IOLockUnlock(lock);
	return rc;
}

IOReturn
sweet_disp_domain_door_hold(uint32_t domain,bool allowCold,SweetDispDomainOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->domain=domain;
	op->allowCold=allowCold;
	op->owner="none";
	op->stage="handoff";
	op->detail="owner-absent";
	IOLock *lock=disp_domain_door_lock();
	if (!lock) {
		op->detail="lock-absent";
		return kIOReturnNoMemory;
	}
	IOLockLock(lock);
	const SweetDispDomainDoor *door=__atomic_load_n(&dispDomainDoorOwner,__ATOMIC_ACQUIRE);
	if (!door || !door->holdDomain) {
		IOLockUnlock(lock);
		return kIOReturnNotReady;
	}
	IOReturn rc=door->holdDomain(door->context,domain,allowCold,op);
	IOLockUnlock(lock);
	return rc;
}

IOReturn
sweet_disp_domain_door_collapse(uint32_t domain,uint32_t stopped,uint32_t users,
 SweetDispDomainTransitionOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->domain=domain;
	op->stopped=stopped;
	op->users=users;
	op->owner="none";
	op->stage="handoff";
	op->detail="owner-absent";
	IOLock *lock=disp_domain_door_lock();
	if (!lock) {
		op->detail="lock-absent";
		return kIOReturnNoMemory;
	}
	IOLockLock(lock);
	const SweetDispDomainDoor *door=__atomic_load_n(&dispDomainDoorOwner,__ATOMIC_ACQUIRE);
	if (!door || !door->collapseDomain) {
		IOLockUnlock(lock);
		return kIOReturnNotReady;
	}
	IOReturn rc=door->collapseDomain(door->context,domain,stopped,users,op);
	IOLockUnlock(lock);
	return rc;
}

IOReturn
sweet_disp_domain_door_power_on(uint32_t domain,SweetDispDomainTransitionOp *op)
{
	if (!op) return kIOReturnBadArgument;
	memset(op,0,sizeof *op);
	op->domain=domain;
	op->owner="none";
	op->stage="handoff";
	op->detail="owner-absent";
	IOLock *lock=disp_domain_door_lock();
	if (!lock) {
		op->detail="lock-absent";
		return kIOReturnNoMemory;
	}
	IOLockLock(lock);
	const SweetDispDomainDoor *door=__atomic_load_n(&dispDomainDoorOwner,__ATOMIC_ACQUIRE);
	if (!door || !door->powerOnDomain) {
		IOLockUnlock(lock);
		return kIOReturnNotReady;
	}
	IOReturn rc=door->powerOnDomain(door->context,domain,op);
	IOLockUnlock(lock);
	return rc;
}
#endif /* ARM64_BOARD_CONFIG_MH2LM */
