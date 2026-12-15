/*
 * Minimal device-tree platform expert for Redmi Note 10 Pro (sweet).
 * Uses XNU's normal platform, power-domain and nub initialization. Hardware
 * interrupt and power-management services are supplied by separate drivers.
 */
#include <pexpert/arm64/board_config.h>

#if defined(SWEET)
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomRTC.h"
#include "IOQcomPIL.h"
#include "IOQcomICNSS.h"
extern "C" void sweet_reboot_prepare_fastboot(void);
#endif

class SweetPlatformExpert : public IODTPlatformExpert {
	OSDeclareDefaultStructors(SweetPlatformExpert);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	int haltRestart(unsigned int type) APPLE_KEXT_OVERRIDE;
	void processTopLevel(IORegistryEntry *root) APPLE_KEXT_OVERRIDE;
	const char *deleteList(void) APPLE_KEXT_OVERRIDE;
	const char *excludeList(void) APPLE_KEXT_OVERRIDE;
#if defined(ARM64_BOARD_CONFIG_MH2LM)
	long getGMTTimeOfDay(void) APPLE_KEXT_OVERRIDE;
	void setGMTTimeOfDay(long secs) APPLE_KEXT_OVERRIDE;
	void getUTCTimeOfDay(clock_sec_t *secs, clock_nsec_t *nsecs) APPLE_KEXT_OVERRIDE;
	void setUTCTimeOfDay(clock_sec_t secs, clock_nsec_t nsecs) APPLE_KEXT_OVERRIDE;
#endif
};

OSDefineMetaClassAndStructors(SweetPlatformExpert, IODTPlatformExpert);

bool
SweetPlatformExpert::start(IOService *provider)
{
	IOLog("SWEET: starting device-tree platform expert\n");
	if (!IODTPlatformExpert::start(provider)) {
		return false;
	}
	registerService();
	IOLog("SWEET: platform expert registered\n");
	return true;
}

/*
 * Shutdown and restart through PSCI 0.2+ (SMCCC 1.0 over SMC, as SweetCPU's
 * CPU_ON). Without this PE_halt_restart is NULL, haltRestart returns -1 and
 * iOS power-off / reboot requests did nothing. By the time XNU calls this,
 * reboot()/shutdown have synced and unmounted the file systems.
 * Panic restarts keep the default (hang) so the panic screen stays readable.
 */
static void
sweet_psci_system(uint64_t function)
{
	register uint64_t x0 __asm__("x0") = function;
	__asm__ volatile("smc #0" : "+r"(x0) : :
	    "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
	    "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
}

int
SweetPlatformExpert::haltRestart(unsigned int type)
{
	if (type == kPEHaltCPU || type == kPERestartCPU) {
		const bool off = (type == kPEHaltCPU);
#if defined(ARM64_BOARD_CONFIG_MH2LM)
		/* Cleanly power down WCN3990 (QDSS off -> 4-rail VRM disable -> SCM MSA
		 * revoke -> SMMU unbind) BEFORE stopping MPSS/ADSP. */
		sweet_icnss_shutdown();
		/* Cleanly stop any live DSP/Modem subsystem (SMP2P DSP_STOP -> STOP_ACK
		 * -> GLINK reset -> SCM pasShutdown -> QMP load_state=off) before PSCI. */
		sweet_pil_shutdown_all();
		if (!off) {
			sweet_reboot_prepare_fastboot();
		}
#endif
		IOLog("SWEET: PSCI SYSTEM_%s\n", off ? "OFF" : "RESET");
		IODelay(100000);        /* 100 ms for the console line to reach the panel */
		sweet_psci_system(off ? 0x84000008ULL : 0x84000009ULL);
		/* PSCI returned: the firmware refused. */
		IOLog("SWEET: PSCI SYSTEM_%s returned\n", off ? "OFF" : "RESET");
		return -1;
	}
	return IODTPlatformExpert::haltRestart(type);
}

const char *
SweetPlatformExpert::deleteList(void)
{
	return "()";
}

const char *
SweetPlatformExpert::excludeList(void)
{
	return "('chosen', 'defaults', 'cpus', 'options')";
}

void
SweetPlatformExpert::processTopLevel(IORegistryEntry *root)
{
	/*
	 * The stock implementation requires an Apple NVRAM /options node.
	 * SWEET has no NVRAM controller; publish real CPU/device nodes without
	 * inventing one. createNubs adds the topology's logical CPU/cluster IDs.
	 */
	IORegistryEntry *cpus = root->childFromPath("cpus", gIODTPlane);
	if (cpus != NULL) {
		createNubs(this, IODTFindMatchingEntries(cpus, kIODTExclusive, NULL));
		cpus->release();
	}
	createNubs(this, IODTFindMatchingEntries(root, kIODTExclusive, excludeList()));

	/*
	 * No AppleARMIO driver publishes the /arm-io children: do it here so
	 * built-in drivers (the display, AppleCLCD, and the GIC controller)
	 * can match them. The nubs hang off this platform expert:
	 * IOPlatformDevice::compareName asks its provider.
	 */
	IORegistryEntry *armio = root->childFromPath("arm-io", gIODTPlane);
	if (armio != NULL) {
		createNubs(this, IODTFindMatchingEntries(armio, kIODTExclusive, NULL));
		armio->release();
	}

#if defined(ARM64_BOARD_CONFIG_MH2LM)
	/*
	 * Override /device-tree/product artwork-display-gamut from "P3" to "sRGB"
	 * in memory (zero ADT binary diff) so CoreAnimation Metal natively requests
	 * 8-bit single-plane 'BGRA' display surfaces instead of 10-bit wide-gamut
	 * 'b3a8' (which otherwise triggered per-frame IOSurface re-allocation and
	 * 86% copy-fallbacks).
	 */
	IORegistryEntry *product = root->childFromPath("product", gIODTPlane);
	if (product != NULL) {
		OSData *srgb = OSData::withBytes("sRGB", 5);
		if (srgb != NULL) {
			product->setProperty("artwork-display-gamut", srgb);
			srgb->release();
			IOLog("SWEET: display gamut set to sRGB (zero ADT diff)\n");
		}
		product->release();
	}
#endif
}

#if defined(ARM64_BOARD_CONFIG_MH2LM)
long
SweetPlatformExpert::getGMTTimeOfDay(void)
{
	clock_sec_t secs = 0;
	clock_nsec_t nsecs = 0;
	sweet_qcom_rtc_get_utc(&secs, &nsecs);
	return (long)secs;
}

void
SweetPlatformExpert::setGMTTimeOfDay(long secs)
{
	sweet_qcom_rtc_set_utc((clock_sec_t)secs, 0);
}

void
SweetPlatformExpert::getUTCTimeOfDay(clock_sec_t *secs, clock_nsec_t *nsecs)
{
	sweet_qcom_rtc_get_utc(secs, nsecs);
}

void
SweetPlatformExpert::setUTCTimeOfDay(clock_sec_t secs, clock_nsec_t nsecs)
{
	sweet_qcom_rtc_set_utc(secs, nsecs);
}
#endif

/*
 * hw.target / hw.product come from IODTPlatformExpert: the first root
 * "compatible" string and "model" (D22AP / iPhone10,3 in the ADT), which
 * is what the iPhone userland (MobileGestalt) expects.
 */
#endif /* SWEET */
