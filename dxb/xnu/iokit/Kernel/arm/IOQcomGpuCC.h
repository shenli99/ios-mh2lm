/*
 * Qualcomm SM8150 Single-Writer GPU Clock & CX GDSC Controller (IOQcomGpuCC) — G1.
 *
 * ADT-matched singleton (/arm-io/gpucc, "qcom,sm8150-gpucc"):
 *   - Window 0: GPUCC         0x02c90000 / 0x9000
 *   - Window 1: GCC GPU       0x00171000 / 0x1000 (CFG_AHB +0x04, MEMNOC +0x0c, SNOC_DVM +0x18, DDRSS +0x154)
 *   - Window 2: GCC GPLL0     0x00152000 / 0x1000 (ENA_VOTE_1 +0x04 bits 15/16 — disjoint from QUP2 +0x14!)
 *   - Window 3: GCC IREF      0x0018c000 / 0x1000 (GPU_IREF +0x10 — disjoint from USB +0x08!)
 *   - Strictly 0 MMIO writes at start(); powers CX/GMU clocks on explicit powerOnCx()
 *     using single-writer SweetRPMh (cx.lvl >= LOW_SVS=64) and IOQcomQMP ("{class: clock, res: gpu_noc_wa}").
 *   - Respects SM8150 sm8150-gdsc.dtsi `qcom,skip-disable` on gpu_cx_gdsc (never forces
 *     SW_COLLAPSE=1 directly on normal disable; withdraws clocks + cx.lvl so AOP/PSCI-2b sleeps cleanly).
 */
#ifndef IOQCOM_GPUCC_H
#define IOQCOM_GPUCC_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>

class IOMemoryMap;
class SweetRPMh;

enum : uint32_t {
	kIOQcomGpuCcAbiVersion        = 1u,

	/* ADT reg[] indices */
	kIOQcomGpuCcRegGpucc          = 0u,
	kIOQcomGpuCcRegGccGpu         = 1u,
	kIOQcomGpuCcRegGccGpll0       = 2u,
	kIOQcomGpuCcRegGccIref        = 3u,
	kIOQcomGpuCcRegCount          = 4u,

	kIOQcomGpuCcPaGpucc           = 0x02c90000u,
	kIOQcomGpuCcSizeGpucc         = 0x00009000u,
	kIOQcomGpuCcPaGccGpu          = 0x00171000u,
	kIOQcomGpuCcPaGccGpll0        = 0x00152000u,
	kIOQcomGpuCcPaGccIref         = 0x0018c000u,
	kIOQcomGpuCcSizePage          = 0x00001000u,

	/* GPUCC offsets (gpucc-sm8150.c / sm8150-gdsc.dtsi) */
	kIOQcomGpuCcCxoAonCbcr        = 0x1004u,
	kIOQcomGpuCcGxBcr             = 0x1008u,
	kIOQcomGpuCcGxGdscr           = 0x100cu,
	kIOQcomGpuCcGxGmuCbcr         = 0x1064u,
	kIOQcomGpuCcCxBcr             = 0x1068u,
	kIOQcomGpuCcCxGdscr           = 0x106cu,
	kIOQcomGpuCcAhbCbcr           = 0x1078u,
	kIOQcomGpuCcCxSnocDvmCbcr     = 0x108cu,
	kIOQcomGpuCcSleepCbcr         = 0x1090u,
	kIOQcomGpuCcCxGmuCbcr         = 0x1098u,
	kIOQcomGpuCcCxoCbcr           = 0x109cu,
	kIOQcomGpuCcGmuCmdRcgr        = 0x1120u,
	kIOQcomGpuCcGmuCfgRcgr        = 0x1124u,
	kIOQcomGpuCcCxHwCtrl          = 0x1540u,

	/* GCC GPU offsets within respective 4K pages (gcc-sm8150.c) */
	kIOQcomGccGpuCfgAhbOff        = 0x004u, /* 0x71004 */
	kIOQcomGccGpuMemnocOff        = 0x00cu, /* 0x7100c */
	kIOQcomGccGpuSnocDvmOff       = 0x018u, /* 0x71018 */
	kIOQcomGccGpuMiscOff          = 0x028u, /* 0x71028 */
	kIOQcomGccDdrssGpuAxiOff      = 0x154u, /* 0x71154 */
	kIOQcomGccGpll0VoteOff        = 0x004u, /* 0x52004 */
	kIOQcomGccGpuGpll0Bit         = (1u << 15),
	kIOQcomGccGpuGpll0DivBit      = (1u << 16),
	kIOQcomGccGpuIrefOff          = 0x010u, /* 0x8c010 */

	/* Register bitmasks */
	kIOQcomClkEnableBit           = (1u << 0),
	kIOQcomClkOffBit              = (1u << 31),
	kIOQcomClkNocFsmMask          = (0x7u << 28),
	kIOQcomClkNocFsmOn            = (0x2u << 28),
	kIOQcomGdscSwCollapseBit      = (1u << 0),
	kIOQcomGdscHwCtrlBit          = (1u << 1),
	kIOQcomGdscSwOverrideBit      = (1u << 2),
	kIOQcomGdscClkDisWaitMask     = (0xfu << 12),
	kIOQcomGdscClkDisWaitVal8     = (0x8u << 12),
	kIOQcomGdscPwrOnBit           = (1u << 31),
	kIOQcomRcgrUpdateBit          = (1u << 0),

	/* gpu_cc_gmu_clk_src CFG_RCGR:
	 *   200 MHz = P_GPLL0_OUT_MAIN_DIV (src=6) / 1.5 (hid_div=2) -> 0x602
	 *   19.2 MHz = P_BI_TCXO (src=0) / 1 (hid_div=1)             -> 0x001 */
	kIOQcomGpuCcGmuCfg200Mhz      = (6u << 8) | 2u,
	kIOQcomGpuCcGmuCfgXo          = 0x00000001u,

	/* RPMh CX floor required for gpu_cx_gdsc + 200 MHz GMU (RPMH_REGULATOR_LEVEL_LOW_SVS) */
	kIOQcomGpuCcCxFloorLowSvs     = 64u,
	kIOQcomGpuCcQmpPktBytes       = 96u,
};

struct IOQcomGpuCcSnapshot {
	bool     ready;
	bool     cxPowered;
	bool     qmpWaSent;
	uint32_t cxGdscrBefore;
	uint32_t cxGdscrAfter;
	uint32_t cxHwCtrl;
	uint32_t gmuCfgRcgr;
	uint32_t gmuCbcr;
	uint32_t memnocCbcr;
	uint32_t snocDvmCbcr;
	uint32_t writes;
};

template <typename T>
struct IOQcomSingletonSlot;

class IOQcomGpuCC : public IOService
{
	OSDeclareDefaultStructors(IOQcomGpuCC)

public:
	static IOQcomGpuCC *copyController(void);
	static IOQcomGpuCC *waitForController(uint64_t timeoutNs = 10000000000ULL);

	bool init(OSDictionary *dictionary = NULL) override;
	bool start(IOService *provider) override;
	bool willTerminate(IOService *provider, IOOptionBits options) override;
	void stop(IOService *provider) override;
	void free(void) override;

	/* Single-writer CX power domain + GCC/GPUCC GMU 200 MHz clock bring-up & teardown. */
	IOReturn powerOnCx(void);
	IOReturn powerOffCx(void);
	/* G2 hang recovery: collapse gpu_gx_gdsc (0x100c) ONLY while GMU CM3 is held in reset. */
	IOReturn powerOffGxForRecovery(void);
	/* G2 hang recovery: disable clocks & bypass qcom,skip-disable to collapse gpu_cx_gdsc (0x106c). */
	IOReturn powerOffCxForRecovery(void);
	IOReturn copySnapshot(IOQcomGpuCcSnapshot *out);

	/* Virtual platform hooks for deterministic host ASan/UBSan + mutation tests. */
	virtual IOReturn hwMapWindows(void);
	virtual void     hwUnmapWindows(void);
	virtual uint32_t hwRead32(uint32_t winIdx, uint32_t off) const;
	virtual void     hwWrite32(uint32_t winIdx, uint32_t off, uint32_t val);
	virtual void     hwDelayUs(uint32_t us);
	virtual IOReturn hwSetCxFloor(uint32_t minRawLevel);
	virtual IOReturn hwSendQmpGpuNocWa(void);

protected:
	bool     parseAdtProperties(IOService *provider);
	IOReturn enableBranchLocked(uint32_t winIdx, uint32_t off, bool haltCheck, uint32_t delayUs = 0u);
	void     disableBranchLocked(uint32_t winIdx, uint32_t off);
	IOReturn setGmuRcgLocked(uint32_t cfgVal);
	IOReturn powerOffCxLocked(bool collapseCxGdsc = false);
	void     releaseResources(void);

	IOLock      *fLock;
	IOService   *fProvider;
	SweetRPMh   *fRpmh;
	uint64_t     fRpmhClient;
	IOMemoryMap *fMaps[kIOQcomGpuCcRegCount];
	vm_offset_t  fVirt[kIOQcomGpuCcRegCount];
	uint64_t     fRegBase[kIOQcomGpuCcRegCount];
	uint64_t     fRegSize[kIOQcomGpuCcRegCount];

	bool     fReady;
	bool     fStopping;
	bool     fSuperStarted;
	bool     fMapped;
	bool     fCxPowered;
	bool     fCxFloorVoted;
	bool     fQmpWaSent;
	uint32_t fCxGdscrBefore;
	uint32_t fCxGdscrAfter;
	uint32_t fCxHwCtrl;
	uint32_t fGmuCfgRcgr;
	uint32_t fGmuCbcr;
	uint32_t fMemnocCbcr;
	uint32_t fSnocDvmCbcr;
	uint32_t fWrites;

private:
	static IOQcomSingletonSlot<IOQcomGpuCC> sSlot;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#endif /* IOQCOM_GPUCC_H */
