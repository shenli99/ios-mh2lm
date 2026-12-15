/*
 * MH2LM PMIC keys IOService (Power, Volume Up, Volume Down).
 *
 * Late board nub -> SweetPmicKeys -> registry-discovered SweetSpmiInterruptMux.
 * Key state is read through PMIC observer channels; SweetSpmiInterruptMux owns
 * interrupt configuration and acknowledgment.
 */
#ifndef SWEET_PMIC_KEYS_H
#define SWEET_PMIC_KEYS_H

#if defined(__cplusplus) && defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOService.h>
#include <kern/sched_prim.h>
#include <mach/vm_types.h>
#include "../../../bsd/dev/sweet_spmi_mux_client.h"

class SweetPmicKeys : public IOService {
	OSDeclareDefaultStructors(SweetPmicKeys);

public:
	static void startPlatform(void);
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOWorkLoop *getWorkLoop(void) const APPLE_KEXT_OVERRIDE { return loop; }

private:
	static constexpr uint16_t kNoApid    = 0xffffu;
	static constexpr uint32_t kGicdPa    = 0x17a00000u;
	static constexpr uint32_t kPmicIntid = 513u;

	IOWorkLoop         *loop = NULL;
	SweetSpmiMuxClient *connection = NULL;
	bool                backendPrepared = false;

	/* Owned observer MMIO & worker state (migrated from bsd/dev/sweet_keys.c). */
	vm_offset_t         fCore = 0;
	vm_offset_t         fObs = 0;
	vm_offset_t         fCnfg = 0;
	uint16_t            fPonApid = kNoApid;
	uint16_t            fGpioApid = kNoApid;
	uint16_t            fGpio2Apid = kNoApid;
	uint32_t            fVersion = 0;
	uint32_t            fLastStatus = 0;
	bool                fBackendStarted = false;
	int                 fSleepChan = 0;
	volatile unsigned   fIrqEvents = 0;
	volatile unsigned   fIrqFailed = 0;
	volatile unsigned   fWorkerRunning = 0;

	static vm_offset_t mapIo(vm_offset_t address, vm_size_t size);
	static void        unmapIo(vm_offset_t address, vm_size_t size);
	static uint32_t    readReg32(vm_offset_t base, uint32_t off);
	static uint16_t    gpioPpid(uint32_t rtAddr);

	uint16_t findApid(uint16_t ppid, uint32_t count) const;
	bool     readByte(uint16_t apid, uint16_t addr, uint8_t *out);
	bool     gpioInputOk(uint16_t apid, uint32_t rt,
	    uint8_t *modeOut, uint8_t *enOut, uint8_t *subtypeOut);
	void     diagPdc(void) const;
	void     diagGic(void) const;
	void     diagLine(const char *name, uint16_t apid, uint16_t rtAddr);

	void     notifyIrq(unsigned events);
	void     signalFailed(void);
	void     handleEvent(unsigned events);
	void     waitForEvent(unsigned observedEvents);
	void     workerLoop(void);

	bool     prepareHardware(void);
	bool     startWorker(void);
	void     stopWorker(void);

	static void     workerEntry(void *arg, wait_result_t result);
	static bool     prepareBackend(void *context);
	static void     muxEvent(void *context, unsigned events);
	static IOReturn subscribeAction(OSObject *owner, void *, void *, void *, void *);
	void            shutdown(void);
};
#endif /* __cplusplus && ARM64_BOARD_CONFIG_MH2LM */

#endif /* SWEET_PMIC_KEYS_H */
