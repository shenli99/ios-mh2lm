/*
 * Board-owned late initialization (C++).
 *
 * Called once from bsd_init (via the single C entry sweet_board_init()),
 * after bsd_autoconf/IOBSD and inittodr, before root lookup/mount.
 * All hardware controllers (PDC, SMMU, QUPv3 clock, GPI DMA, SPMI mux,
 * ADC5, PMIC keys, DWC3 USB gadget, UFS, GPU, Wi-Fi, MDSS, touch) match
 * natively from ADT via IOKit; this hook only starts optional debug
 * tooling (opt-in sweet_sample and sweetlog=3 SPI inventory).
 */
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_SWEET)

#include <IOKit/IOLib.h>
#include "GenericInterruptController.h"

#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

extern "C" {
void sweet_board_init(void);
void sweet_sample_start(void);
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

	GenericInterruptController *gic = GenericInterruptController::controller();
	if (!gic) {
		SWEET_LOG_ERROR("SWEET BOARD: GIC controller unavailable; legacy dispatch retained\n");
	}

	sweet_sample_start();

	/* Live SPI inventory only when debug logging is enabled (sweetlog=3). */
	if (gic && sweet_log_level_enabled(3u)) {
		gic->logEnabledSPIs("board-init");
	}
}

#endif /* ARM64_BOARD_CONFIG_SWEET */
