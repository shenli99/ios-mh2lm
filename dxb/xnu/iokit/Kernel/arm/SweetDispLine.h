/* C6-13: the display RSC completion line (SPI129 -> GIC INTID 161), as a small
 * set of reviewed steps mirroring SweetAppsLine (C3-04, INTID 37).
 *
 * INTID 161 sits in bit 1 (value 2) of GICD bitmap word 5 (offset +0x14),
 * ICFGR word 10 (0xc28, bits 2..3), IPRIORITYR word 40 (0x4a0, bits 8..15),
 * and IROUTER161 (0x6508, 64-bit).
 *
 * Nothing here maps memory, allocates, logs, or waits: the owning channel
 * passes the GICD virtual base it mapped, the current time, and its deadline.
 */
#ifndef SWEET_DISP_LINE_H
#define SWEET_DISP_LINE_H
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOTypes.h>
#include "SweetDispRscDoor.h"

enum : uint32_t {
	kSweetDispGICBit          = 1u << 1,   /* INTID 161 % 32 == 1 -> bit 1 (2) */
	kSweetDispGICCTLR         = 0x000u,
	kSweetDispGICType         = 0x004u,
	kSweetDispGICGroup        = 0x094u,    /* 0x080 + 5 * 4 */
	kSweetDispGICEnable       = 0x114u,    /* 0x100 + 5 * 4 */
	kSweetDispGICDisable      = 0x194u,    /* 0x180 + 5 * 4 */
	kSweetDispGICPending      = 0x214u,    /* 0x200 + 5 * 4 */
	kSweetDispGICClearPending = 0x294u,    /* 0x280 + 5 * 4 */
	kSweetDispGICActive       = 0x314u,    /* 0x300 + 5 * 4 */
	kSweetDispGICPriority     = 0x4a0u,    /* 0x400 + (161 / 4) * 4 */
	kSweetDispGICConfig       = 0xc28u,    /* 0xc00 + (161 / 16) * 4 */
	kSweetDispGICRoute        = 0x6508u,   /* 0x6000 + 161 * 8 */
	kSweetDispGICArch         = 0xffe8u,
};

class SweetDispLine {
public:
	enum Verdict {
		LineReady,
		LineWait,
		LineForeign,
		LineBroken,
		LineAbsent
	};
	static bool geometry(vm_offset_t gic);
	static bool claimable(vm_offset_t gic);
	static Verdict program(vm_offset_t gic);
	static Verdict retired(vm_offset_t gic, uint64_t now, uint64_t deadline);
	static bool verify(vm_offset_t gic);
	static void mask(vm_offset_t gic);
	static void unmask(vm_offset_t gic);
	static Verdict admit(vm_offset_t gic, uint64_t now, uint64_t deadline,
	    uint32_t (*source)(void *), void *context, bool *cleared);
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* SWEET_DISP_LINE_H */
