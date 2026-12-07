/* C6-13: SM8150 display RSC completion line (INTID 161) GICD programming and
 * admission sequence, matching SweetMDSSNoC.inc's ring-proven register order.
 */
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "SweetDispLine.h"

static inline uint32_t
dispLineRead(vm_offset_t base, uint32_t off)
{
	uint32_t value = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return value;
}

static inline void
dispLineWrite(vm_offset_t base, uint32_t off, uint32_t value)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = value;
	__asm__ volatile("dsb osh" ::: "memory");
}

bool
SweetDispLine::geometry(vm_offset_t gic)
{
	if (!gic) return false;
	if ((dispLineRead(gic, kSweetDispGICArch) & 0xf0u) != 0x30u) return false;
	if (((dispLineRead(gic, kSweetDispGICType) & 31u) + 1u) * 32u <= kSweetDispRscDoorIntid) return false;
	if (!(dispLineRead(gic, kSweetDispGICCTLR) & 2u)) return false;
	return true;
}

bool
SweetDispLine::claimable(vm_offset_t gic)
{
	if (dispLineRead(gic, kSweetDispGICEnable) & kSweetDispGICBit) return false;
	if (dispLineRead(gic, kSweetDispGICPending) & kSweetDispGICBit) return false;
	if (dispLineRead(gic, kSweetDispGICActive) & kSweetDispGICBit) return false;
	return true;
}

bool
SweetDispLine::verify(vm_offset_t gic)
{
	if (!gic) return false;
	if (dispLineRead(gic, kSweetDispGICConfig) & 0xcu) return false;
	if ((dispLineRead(gic, kSweetDispGICPriority) & 0xff00u) != 0xa000u) return false;
	if (dispLineRead(gic, kSweetDispGICRoute) || dispLineRead(gic, kSweetDispGICRoute + 4u)) return false;
	return true;
}

SweetDispLine::Verdict
SweetDispLine::program(vm_offset_t gic)
{
	if (!geometry(gic)) return LineBroken;
	if (!claimable(gic)) return LineForeign;
	dispLineWrite(gic, kSweetDispGICDisable, kSweetDispGICBit);
	dispLineWrite(gic, kSweetDispGICGroup, dispLineRead(gic, kSweetDispGICGroup) | kSweetDispGICBit);
	dispLineWrite(gic, kSweetDispGICConfig, dispLineRead(gic, kSweetDispGICConfig) & ~0xcu);
	dispLineWrite(gic, kSweetDispGICPriority, (dispLineRead(gic, kSweetDispGICPriority) & ~0xff00u) | 0xa000u);
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint64_t *)(gic + kSweetDispGICRoute) = 0;
	__asm__ volatile("dsb osh" ::: "memory");
	return LineReady;
}

SweetDispLine::Verdict
SweetDispLine::retired(vm_offset_t gic, uint64_t now, uint64_t deadline)
{
	if (dispLineRead(gic, kSweetDispGICCTLR) & (1u << 31))
		return now < deadline ? LineWait : LineBroken;
	return verify(gic) ? LineReady : LineBroken;
}

void
SweetDispLine::mask(vm_offset_t gic)
{
	if (gic) dispLineWrite(gic, kSweetDispGICDisable, kSweetDispGICBit);
}

void
SweetDispLine::unmask(vm_offset_t gic)
{
	if (gic) dispLineWrite(gic, kSweetDispGICEnable, kSweetDispGICBit);
}

SweetDispLine::Verdict
SweetDispLine::admit(vm_offset_t gic, uint64_t now, uint64_t deadline,
    uint32_t (*source)(void *), void *context, bool *cleared)
{
	if (cleared) *cleared = false;
	if (!verify(gic)) return LineBroken;
	if (dispLineRead(gic, kSweetDispGICCTLR) & (1u << 31))
		return now < deadline ? LineWait : LineBroken;
	if (dispLineRead(gic, kSweetDispGICActive) & kSweetDispGICBit) return LineWait;
	if (dispLineRead(gic, kSweetDispGICPending) & kSweetDispGICBit) {
		uint32_t status = source ? source(context) : ~0u;
		if (status) return LineForeign;
		dispLineWrite(gic, kSweetDispGICClearPending, kSweetDispGICBit);
		if (cleared) *cleared = true;
		if (dispLineRead(gic, kSweetDispGICPending) & kSweetDispGICBit) return LineWait;
	}
	return LineReady;
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
