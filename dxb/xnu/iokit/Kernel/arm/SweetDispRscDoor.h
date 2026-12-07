/* C6-11: single-owner read-only observation door published by the display
 * IOQcomRSCChannel instance (display DRV0, 0x0af20000/0x0af21c00/0x0af30000,
 * INTID 161 described-not-armed).
 *
 * Read-only by construction: this door carries no write, trigger, or IRQ
 * callback. Any observation requires a live IOQcomClockProvider display RSC
 * access-clock lease (bindingID + token > 0x10000), which the channel itself
 * validates directly through SweetClockLeaseDoor before issuing its first
 * register load. SweetMDSS remains the sole physical writer and INTID 161
 * owner throughout C6-11.
 */
#ifndef SWEET_DISP_RSC_DOOR_H
#define SWEET_DISP_RSC_DOOR_H
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOTypes.h>
#include <IOKit/IOReturn.h>

struct SweetDispRscObservation {
	uint32_t drvId;
	uint32_t intid;
	uint32_t id;
	uint32_t config;
	uint32_t major;
	uint32_t tcsCount;
	uint32_t ncpt;
	uint32_t wrapperCtrl;
	uint32_t wrapperOverride;
	uint32_t wrapperPower;
	uint32_t seqBusy;
	uint32_t errStatus;
	uint32_t irqEnable;
	uint32_t irqStatus;
	uint32_t bindingID;
	uint64_t leaseToken;
	uint64_t leaseGeneration;
	uint32_t reads;
	uint32_t writes;
	const char *owner;
	const char *detail;
};

struct SweetDispRscDoor {
	const char *name;
	void *context;
	IOReturn (*observeWithLease)(void *context, uint32_t bindingID,
	                             uint64_t leaseToken,
	                             SweetDispRscObservation *out);
	uint32_t (*writes)(void *context);
};

bool sweet_disp_rsc_door_publish(const SweetDispRscDoor *door);
void sweet_disp_rsc_door_withdraw(const SweetDispRscDoor *door);
const SweetDispRscDoor *sweet_disp_rsc_door(void);

IOReturn sweet_disp_rsc_door_observe(uint32_t bindingID, uint64_t leaseToken,
                                     SweetDispRscObservation *out);

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* SWEET_DISP_RSC_DOOR_H */
