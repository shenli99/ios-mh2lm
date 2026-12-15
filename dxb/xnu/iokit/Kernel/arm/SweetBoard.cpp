/*
 * Board-owned late initialization (C++).
 *
 * Called once from bsd_init (via the single C entry sweet_board_init()),
 * after bsd_autoconf/IOBSD and inittodr, before root lookup/mount.
 * Lives in IOKit C++ so platform controllers are started and verified
 * directly via their C++ static methods with zero C-wrapper shims.
 */
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_SWEET)

#include <IOKit/IOLib.h>
#include "GenericInterruptController.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "IOQcomPDC.h"
#include "IOQcomSMMU.h"
#include "IOQcomQupClock.h"
#include "IOQcomGPIDMA.h"
#include "IOQcomRscSleepTcs.h"
#include "SweetPlatformProbe.h"
#include "../../../bsd/dev/sweet_spmi_mux.h"
#include "../../../bsd/dev/sweet_adc5_service.h"
#endif

#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

extern "C" {
void sweet_board_init(void);
void sweet_keys_init(void);
void sweet_touch_init(void);
void sweet_usb_probe(void);
void sweet_sample_start(void);
#if defined(ARM64_BOARD_CONFIG_MH2LM)
void sweet_display_probe_init(void);
#endif
#if defined(ARM64_BOARD_CONFIG_GUACAMOLE)
void sweet_gpu_init(void);
#endif
}

extern "C" void
sweet_board_init(void)
{
	static bool started;
	/* Single caller on the BSD startup thread, outside the root retry loop. */
	if (started) {
		return;
	}
	started = true;
	SWEET_LOG_DEBUG("SWEET BOARD: late init before root lookup; independent of UFS\n");

	/*
	 * Verify the GICv3 distributor IOService matched before any driver
	 * publishes an SPI.
	 */
	GenericInterruptController *gic = GenericInterruptController::controller();
	if (!gic) {
		SWEET_LOG_ERROR("SWEET BOARD: GIC controller unavailable; legacy dispatch retained\n");
	}

#if defined(ARM64_BOARD_CONFIG_MH2LM)
	/* Publish IOQcomPDC single-writer before SPMI mux claims its wake pin. */
	if (IOQcomPDC::startPlatform() != 0) {
		SWEET_LOG_ERROR("SWEET BOARD: IOQcomPDC unavailable; continuing independent devices\n");
	}
	/* Publish IOQcomSMMU single-writer (0-write arrival snapshot & ABL slot protection). */
	if (IOQcomSMMU::startPlatform() != 0) {
		SWEET_LOG_ERROR("SWEET BOARD: IOQcomSMMU unavailable; continuing independent devices\n");
	}
	/* Publish IOQcomQupClock single-writer (0 writes at start; gates QUPv3_2 clocks). */
	if (IOQcomQupClock::startPlatform() != 0) {
		SWEET_LOG_ERROR("SWEET BOARD: IOQcomQupClock unavailable; continuing independent devices\n");
	}
	/* Publish IOQcomGPIDMA single-writer (0 writes at start; HLOS GPII 1 engine). */
	if (IOQcomGPIDMA::startPlatform() != 0) {
		SWEET_LOG_ERROR("SWEET BOARD: IOQcomGPIDMA unavailable; continuing independent devices\n");
	}
	/* Publish the late nub and synchronously match its mux IOService.
	 * Consumers own only their routes; sweetkeys=0 does not suppress it. */
	if (SweetSpmiInterruptMux::startPlatform() != 0) {
		SWEET_LOG_ERROR("SWEET BOARD: shared PMIC mux unavailable; continuing independent devices\n");
	}
	if (SweetPmicAdc5::startPlatform() != 0) {
		SWEET_LOG_ERROR("SWEET BOARD: ADC5 provider unavailable; continuing independent devices\n");
	}
#endif

	sweet_keys_init();
	sweet_touch_init();
	sweet_usb_probe();
	sweet_sample_start();
#if defined(ARM64_BOARD_CONFIG_GUACAMOLE)
	sweet_gpu_init();
#endif
#if defined(ARM64_BOARD_CONFIG_MH2LM)
	sweet_display_probe_init();
	sweetPlatformProbeRun();
	(void)IOQcomRscSleepTcs::verifyC803b();
	(void)IOQcomQupClock::probeClocked();
	if (IOQcomSMMU::verifyS3S4() == 0) {
		(void)IOQcomGPIDMA::verifyG2();
	}
#endif
	SWEET_LOG_DEBUG("SWEET BOARD: device init dispatched; storage remains root-owned\n");
	/* Live SPI inventory only when debug logging is enabled (sweetlog=3). */
	if (gic && sweet_log_level_enabled(3u)) {
		gic->logEnabledSPIs("board-init");
	}
}

#endif /* ARM64_BOARD_CONFIG_SWEET */
