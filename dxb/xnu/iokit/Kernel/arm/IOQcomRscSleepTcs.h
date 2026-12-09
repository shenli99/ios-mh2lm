/* SM8150 Apps RSC SLEEP (slots 2..4) & WAKE (slots 5..7) TCS programmer.
 *
 * C8-03b contract:
 *  - Single-writer hardware discipline: every TCS register read and write goes
 *    exclusively through the published SweetAppsDoor (IOQcomRSCChannel). This
 *    module never maps the Apps RSC TCS array directly.
 *  - Strictly fenced to non-ACTIVE slots: SLEEP = 2..4, WAKE = 5..7. ACTIVE
 *    slots (0..1) and IRQ_ENABLE/IRQ_CLEAR are never touched.
 *  - Non-AMC solver-triggered programming only: AMC_MODE_ENABLE (bit 16) and
 *    AMC_MODE_TRIGGER (bit 24) are never written and are verified clear before
 *    and after every slot update.
 */
#ifndef IOQCOM_RSC_SLEEP_TCS_H
#define IOQCOM_RSC_SLEEP_TCS_H

#include <IOKit/IOTypes.h>

#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "SweetAppsDoor.h"

struct IOQcomRscTcsCmd {
	uint32_t addr;
	uint32_t data;
	bool wait;
};

struct IOQcomRscSleepTcsStatus {
	bool valid;
	uint32_t tcsCount;
	uint32_t ncpt;
	uint32_t sleepSlot;
	uint32_t wakeSlot;
	uint32_t sleepEnable;
	uint32_t wakeEnable;
	uint32_t sleepControl;
	uint32_t wakeControl;
	uint32_t sleepStatus;
	uint32_t wakeStatus;
	uint32_t writes;
};

class IOQcomRscSleepTcs {
public:
	enum : uint32_t {
		kTcsStride      = 0x2a0u,
		kCmdStride      = 0x14u,
		kWaitForCmpl    = 0x10u,
		kControl        = 0x14u,
		kStatus         = 0x18u,
		kCmdEnable      = 0x1cu,
		kCmdMsgId       = 0x30u,
		kCmdAddr        = 0x34u,
		kCmdData        = 0x38u,
		kAmcEnable      = 1u << 16,
		kAmcTrigger     = 1u << 24,
		kMsgIdLen       = 8u,
		kMsgIdRespReq   = 1u << 8,
		kMsgIdWrite     = 1u << 16,
		kSleepSlotFirst = 2u,
		kSleepSlotCount = 3u,
		kWakeSlotFirst  = 5u,
		kWakeSlotCount  = 3u,
		kMinTcsCount    = 8u,
		kMaxTcsCount    = 18u,
		kMinNcpt        = 3u,
		kMaxNcpt        = 16u,
	};

	static IOReturn validateDoor(const SweetAppsDoor *door,
	    uint32_t *tcsCountOut, uint32_t *ncptOut);
	static IOReturn invalidateAll(const SweetAppsDoor *door,
	    uint32_t *writesOut = NULL);
	static IOReturn programSlot(const SweetAppsDoor *door, uint32_t slot,
	    bool isWake, const IOQcomRscTcsCmd *cmds, uint32_t count,
	    uint32_t *writesOut = NULL);
	static IOReturn programSleepWake(const SweetAppsDoor *door,
	    const IOQcomRscTcsCmd *sleepCmds, uint32_t sleepCount,
	    const IOQcomRscTcsCmd *wakeCmds, uint32_t wakeCount,
	    IOQcomRscSleepTcsStatus *statusOut = NULL);
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */

#ifdef __cplusplus
extern "C" {
#endif

int sweet_rsc_verify_c8_03b(void);
int sweet_rsc_invalidate_sleep_wake(void);

#ifdef __cplusplus
}
#endif

#endif /* IOQCOM_RSC_SLEEP_TCS_H */
