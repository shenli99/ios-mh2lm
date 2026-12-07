/* C6-11 / C6-13: single-owner observation and executor handoff door published
 * by the display IOQcomRSCChannel instance (display DRV0,
 * 0x0af20000/0x0af21c00/0x0af30000, INTID 161).
 *
 * In C6-11 read-only mode (executor=false), only observeWithLease is published
 * and SweetMDSS remains sole writer and INTID 161 owner.
 *
 * In C6-13 delegated executor mode (executor=true), the display
 * IOQcomRSCChannel instance becomes the sole physical writer of display
 * DRV/TCS/wrapper and the sole INTID 161 owner with a monotonic ownership
 * epoch. Every display RSC register read/write and line admission requires a
 * live IOQcomClockProvider display RSC access-clock lease (bindingID + token >
 * 0x10000) validated directly by the channel (zero reverse wait on SweetMDSS).
 */
#ifndef SWEET_DISP_RSC_DOOR_H
#define SWEET_DISP_RSC_DOOR_H
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOTypes.h>
#include <IOKit/IOReturn.h>

enum : uint32_t {
	kSweetDispRscDoorIntid     = 161u,
	kSweetDispRscWindowDrv     = 0u,
	kSweetDispRscWindowTCS     = 1u,
	kSweetDispRscWindowWrapper = 2u,
};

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
	bool executor;
	uint32_t epoch;
	IOReturn (*observeWithLease)(void *context, uint32_t bindingID,
	                             uint64_t leaseToken,
	                             SweetDispRscObservation *out);
	uint32_t (*writes)(void *context);
	/* C6-13 display executor callbacks (non-NULL iff executor == true). */
	IOReturn (*readReg)(void *context, uint32_t bindingID, uint64_t leaseToken,
	                    uint32_t window, uint32_t offset, uint32_t *valueOut);
	IOReturn (*writeReg)(void *context, uint32_t bindingID, uint64_t leaseToken,
	                     uint32_t window, uint32_t offset, uint32_t value);
	IOReturn (*prepareLine)(void *context, uint32_t bindingID, uint64_t leaseToken);
	IOReturn (*admitTrigger)(void *context, uint32_t bindingID, uint64_t leaseToken);
	IOReturn (*armTrigger)(void *context, uint32_t bindingID, uint64_t leaseToken,
	                       uint32_t slotBase, uint32_t controlValue);
	void (*quietLine)(void *context);
	bool (*irq)(void *context);
	bool (*install)(void *context, void *target, bool (*callback)(void *));
	uint32_t (*irqs)(void *context);
};

bool sweet_disp_rsc_door_publish(SweetDispRscDoor *door);
void sweet_disp_rsc_door_withdraw(const SweetDispRscDoor *door);
const SweetDispRscDoor *sweet_disp_rsc_door(void);

IOReturn sweet_disp_rsc_door_observe(uint32_t bindingID, uint64_t leaseToken,
                                     SweetDispRscObservation *out);
IOReturn sweet_disp_rsc_door_read(uint32_t bindingID, uint64_t leaseToken,
                                  uint32_t window, uint32_t offset,
                                  uint32_t *valueOut);
IOReturn sweet_disp_rsc_door_write(uint32_t bindingID, uint64_t leaseToken,
                                   uint32_t window, uint32_t offset,
                                   uint32_t value);
IOReturn sweet_disp_rsc_door_prepare_line(uint32_t bindingID, uint64_t leaseToken);
IOReturn sweet_disp_rsc_door_admit_trigger(uint32_t bindingID, uint64_t leaseToken);
IOReturn sweet_disp_rsc_door_arm_trigger(uint32_t bindingID, uint64_t leaseToken,
                                         uint32_t slotBase, uint32_t controlValue);
void sweet_disp_rsc_door_quiet_line(void);
bool sweet_disp_rsc_door_install(void *target, bool (*callback)(void *),
                                 uint32_t *epochOut = NULL);
uint32_t sweet_disp_rsc_door_stores(void);
uint32_t sweet_disp_rsc_door_irqs(void);
uint32_t sweet_disp_rsc_door_epoch(void);

/* Legacy non-delegated INTID 161 claim (used by SweetMDSS only when
 * sweet,display-noc-delegated is absent). Shares the single-owner
 * INTID 161 router slot so both sides can never claim INTID 161 together. */
bool sweet_disp_rsc_irq_claim_legacy(void *context, bool (*handler)(void *));
void sweet_disp_rsc_irq_release_legacy(void *context);

/* Platform INTID 161 claim symbol called by osfmk/arm64/sleh.c. */
extern "C" bool sweet_mdss_noc_irq(unsigned int intid);

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* SWEET_DISP_RSC_DOOR_H */
