/* Board-owned late initialization. Called once from bsd_init, after
 * bsd_autoconf/IOBSD and inittodr, before root lookup/mount. Do not call
 * this from a leaf driver or move GIC probing into early IOKit matching. */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <pexpert/arm64/generic_interrupt_controller.h>
#include "sweet_spmi_mux.h"
#include "sweet_log_level.h"

void sweet_board_init(void);
extern void sweet_keys_init(void);
extern void sweet_touch_init(void);
extern void sweet_usb_probe(void);
extern void sweet_sample_start(void);
#if defined(ARM64_BOARD_CONFIG_MH2LM)
extern int sweet_pdc_start(void);
extern int sweet_smmu_start(void);
extern int sweet_smmu_verify_s3_s4(void);
extern int sweet_qup2_clock_start(void);
extern int sweet_qup2_probe_clocked(void);
extern int sweet_gpi_dma_start(void);
extern int sweet_gpi_verify_g2(void);
extern void sweet_display_probe_init(void);
extern void sweet_platform_probe_run(void);
extern int sweet_rsc_verify_c8_03b(void);
extern int sweet_adc5_init(void);
#endif
#if defined(ARM64_BOARD_CONFIG_GUACAMOLE)
extern void sweet_gpu_init(void);
#endif

void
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
	 * Take the distributor before any driver publishes an SPI. Devices that
	 * have not migrated yet keep dispatching through the legacy chain in
	 * sleh_irq: the controller sits behind it, so installing it here does
	 * not disturb them.
	 */
	if (gic_install() < 0) {
		SWEET_LOG_ERROR("SWEET BOARD: GIC controller unavailable; legacy dispatch retained\n");
	}
#if defined(ARM64_BOARD_CONFIG_MH2LM)
	/* Publish IOQcomPDC single-writer before SPMI mux claims its wake pin. */
	if (sweet_pdc_start() != 0) {
		SWEET_LOG_ERROR("SWEET BOARD: IOQcomPDC unavailable; continuing independent devices\n");
	}
	/* Publish IOQcomSMMU single-writer (0-write arrival snapshot & ABL slot protection). */
	if (sweet_smmu_start() != 0) {
		SWEET_LOG_ERROR("SWEET BOARD: IOQcomSMMU unavailable; continuing independent devices\n");
	}
	/* Publish IOQcomQupClock single-writer (0 writes at start; gates QUPv3_2 clocks). */
	if (sweet_qup2_clock_start() != 0) {
		SWEET_LOG_ERROR("SWEET BOARD: IOQcomQupClock unavailable; continuing independent devices\n");
	}
	/* Publish IOQcomGPIDMA single-writer (0 writes at start; HLOS GPII 1 engine). */
	if (sweet_gpi_dma_start() != 0) {
		SWEET_LOG_ERROR("SWEET BOARD: IOQcomGPIDMA unavailable; continuing independent devices\n");
	}
	/* Publish the late nub and synchronously match its mux IOService.
	 * Consumers own only their routes; sweetkeys=0 does not suppress it. */
	if (sweet_spmi_mux_start() != 0) {
		SWEET_LOG_ERROR("SWEET BOARD: shared PMIC mux unavailable; continuing independent devices\n");
	}
	if (sweet_adc5_init() != 0) {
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
	sweet_platform_probe_run();
	(void)sweet_rsc_verify_c8_03b();
	(void)sweet_qup2_probe_clocked();
	if (sweet_smmu_verify_s3_s4() == 0) {
		(void)sweet_gpi_verify_g2();
	}
#endif
	SWEET_LOG_DEBUG("SWEET BOARD: device init dispatched; storage remains root-owned\n");
	/* Live SPI inventory only when debug logging is enabled (sweetlog=3). */
	if (sweet_log_level_enabled(3u)) {
		gic_log_enabled("board-init");
	}
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
