/* Late board nub -> keys IOService -> registry-discovered PMIC mux. */
#ifndef SWEET_PMIC_KEYS_H
#define SWEET_PMIC_KEYS_H

#if defined(__cplusplus) && defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOService.h>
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
	IOWorkLoop *loop = NULL;
	SweetSpmiMuxClient *connection = NULL;
	bool backendPrepared = false;
	static bool prepareBackend(void *);
	static void muxEvent(void *, unsigned);
	static IOReturn subscribeAction(OSObject *, void *, void *, void *, void *);
	void shutdown(void);
};
#endif /* __cplusplus && ARM64_BOARD_CONFIG_MH2LM */

#endif /* SWEET_PMIC_KEYS_H */
