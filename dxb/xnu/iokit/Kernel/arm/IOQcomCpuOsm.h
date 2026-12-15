/*
 * Qualcomm SM8150 Operating State Manager (OSM) CPU & L3 Frequency Driver (P1).
 *
 * Register layout verified against Qualcomm SM8150 Linux driver
 * drivers/clk/qcom/clk-cpu-osm.c & arch/arm64/boot/dts/qcom/sm8150.dtsi:
 *   - Domain 0 (L3):    0x18321000 / 0x1400 (1 logical writer)
 *   - Domain 1 (Silver, CPUs 0..3): 0x18323000 / 0x1400 (4 cores)
 *   - Domain 2 (Gold,   CPUs 4..6): 0x18325800 / 0x1400 (3 cores)
 *   - Domain 3 (Prime,  CPU  7):    0x18327800 / 0x1400 (1 core)
 *
 * Boot-arg: sweetcpufreq=0 (off), 1 (probe-only, 0 writes),
 *           2 (default: load-aware + display-sleep-aware DVFS),
 *           3 (active-max when awake, min when display sleeps).
 */
#ifndef IOQCOM_CPU_OSM_H
#define IOQCOM_CPU_OSM_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM) || defined(SWEET_CPU_OSM_HOST_TEST)

#if !defined(SWEET_CPU_OSM_HOST_TEST)
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOMemoryDescriptor.h>
#endif

enum : uint32_t {
	kIOQcomOsmDomainL3          = 0u,
	kIOQcomOsmDomainSilver      = 1u,
	kIOQcomOsmDomainGold        = 2u,
	kIOQcomOsmDomainPrime       = 3u,
	kIOQcomOsmDomainCount       = 4u,

	/* SM8150 OSM MMIO physical bases & size (sm8150.dtsi). */
	kIOQcomOsmBaseL3            = 0x18321000u,
	kIOQcomOsmBaseSilver        = 0x18323000u,
	kIOQcomOsmBaseGold          = 0x18325800u,
	kIOQcomOsmBasePrime         = 0x18327800u,
	kIOQcomOsmRegSize           = 0x1400u,

	/* SM8150 OSM per-domain register offsets (clk-cpu-osm.c). */
	kIOQcomOsmRegEnable         = 0x000u,
	kIOQcomOsmRegCoreDcvsCtrl   = 0x0bcu,
	kIOQcomOsmRegFreqBase       = 0x110u,
	kIOQcomOsmRegVoltBase       = 0x114u,
	kIOQcomOsmLutStride         = 32u,
	kIOQcomOsmMaxRows           = 40u,
	kIOQcomOsmRegPerfDesired0   = 0x920u,
	kIOQcomOsmRegCycleCounter0  = 0x9c0u,

	kIOQcomOsmInitKhz           = 300000u,  /* src == 0 fixed 300 MHz */
	kIOQcomOsmXoKhz             = 19200u,   /* src != 0: 19.2 MHz * lval */
	kIOQcomOsmMaxValidKhz       = 3500000u,

	kIOQcomOsmModeOff           = 0u,
	kIOQcomOsmModeProbe         = 1u,
	kIOQcomOsmModeDvfs          = 2u,
	kIOQcomOsmModeMaxAwake      = 3u,

	kIOQcomOsmTickMs            = 200u,
	kIOQcomOsmIdleHoldTicks     = 3u,       /* 600 ms quiet before stepping down */
};

enum IOQcomOsmTier : uint32_t {
	kIOQcomOsmTierSleep = 0u, /* Row 0 (300 MHz) when display is off */
	kIOQcomOsmTierIdle  = 1u, /* ~45% active floor when screen on & quiet */
	kIOQcomOsmTierMid   = 2u, /* ~75% moderate load */
	kIOQcomOsmTierMax   = 3u, /* 100% peak all-core (or boost on 1-core Prime) */
};

struct IOQcomOsmLutEntry {
	uint32_t freqKhz;
	uint16_t openLoopMv;
	uint8_t  virtualCorner;
	uint8_t  coreCount; /* bits [18:16]: 1 = single-core boost entry */
};

struct IOQcomOsmDomainLut {
	uint32_t          numEntries;
	uint32_t          minIdx;
	uint32_t          idleIdx;
	uint32_t          midIdx;
	uint32_t          maxIdx;
	IOQcomOsmLutEntry entries[kIOQcomOsmMaxRows];
};

/* Pure host-testable SM8150 OSM LUT parser and DVFS target selector. */
bool     ioQcomCpuOsmParseLut(const uint32_t freqWords[kIOQcomOsmMaxRows],
                              const uint32_t voltWords[kIOQcomOsmMaxRows],
                              uint32_t clusterCores,
                              IOQcomOsmDomainLut *out);
uint32_t ioQcomCpuOsmIndexForTier(const IOQcomOsmDomainLut *lut, IOQcomOsmTier tier);
IOQcomOsmTier ioQcomCpuOsmStepTier(IOQcomOsmTier curTier, uint32_t utilPct,
                                   uint32_t *quietTicksInOut, bool displaySleeping,
                                   bool cycleCounterValid, uint32_t mode);

class IOQcomCpuOsm : public IOService
{
	OSDeclareDefaultStructors(IOQcomCpuOsm)

public:
	static IOQcomCpuOsm *copyController(void);

	bool init(OSDictionary *dictionary = NULL) override;
	bool start(IOService *provider) override;
	bool willTerminate(IOService *provider, IOOptionBits options) override;
	void stop(IOService *provider) override;
	void free(void) override;

	void onDisplaySleep(bool sleeping);

	uint32_t domainCurrentKhz(uint32_t dom) const;
	uint32_t domainTargetIdx(uint32_t dom) const;
	uint64_t totalTransitions(void) const { return fTransitions; }
	bool     domainEnabled(uint32_t dom) const {
		return dom < kIOQcomOsmDomainCount && fDom[dom].enabled;
	}
	bool     timerRunning(void) const { return fTimerArmed; }

	/* Virtual hardware hooks for deterministic ASan/UBSan + mutation host tests. */
	virtual bool     hwMapDomain(uint32_t dom, uint64_t physAddr, uint32_t size);
	virtual void     hwUnmapDomain(uint32_t dom);
	virtual uint32_t hwRead32(uint32_t dom, uint32_t off) const;
	virtual void     hwWrite32(uint32_t dom, uint32_t off, uint32_t val);
	virtual uint64_t hwCpuIdleTicks(uint32_t cpu) const;
	virtual uint64_t hwNowNs(void) const;
	virtual uint32_t hwParseModeBootArg(void) const;

protected:
	struct DomainState {
		const char         *name;
		uint64_t            physBase;
		uint32_t            firstCpu;
		uint32_t            cores;
		bool                mapped;
		bool                enabled;
		bool                perCoreDcvs;
		bool                idleValid;
		bool                idlePrimed;
		uint32_t            idleZeroTicks;
		uint32_t            probeRetries;
		uint32_t            bootIdx;
		uint32_t            curIdx;
		uint32_t            quietTicks;
		IOQcomOsmTier       tier;
		uint64_t            prevIdleTicks[4];
		IOQcomOsmDomainLut  lut;
		IOMemoryDescriptor *desc;
		IOMemoryMap        *map;
		vm_offset_t         vbase;
	};

	static void     tickAction(OSObject *owner, IOTimerEventSource *sender);
	static IOReturn sleepAction(OSObject *owner, void *arg0, void *, void *, void *);
	static IOReturn stopAction(OSObject *owner, void *, void *, void *, void *);

	bool     probeDomain(uint32_t dom, bool quietRetry = false);
	void     writeDomainIdx(uint32_t dom, uint32_t idx);
	uint32_t sampleDomainUtilPct(uint32_t dom, uint64_t deltaNs);
	void     applyAllTierLocked(IOQcomOsmTier tier, const char *reason);
	void     handleTickLocked(void);
	void     handleDisplaySleepLocked(bool sleeping);
	void     releaseResources(void);

	IOWorkLoop         *fLoop;
	IOCommandGate      *fGate;
	IOTimerEventSource *fTimer;
	bool                fGateAdded;
	bool                fTimerAdded;
	bool                fTimerArmed;
	bool                fStopping;
	bool                fDisplaySleeping;
	bool                fSuperStarted;
	uint32_t            fMode;
	uint64_t            fLastTickNs;
	uint64_t            fTransitions;
	uint64_t            fLastLogTx;
	uint32_t            fDvfsLogCount;
	uint64_t            fSleepCycles;
	DomainState         fDom[kIOQcomOsmDomainCount];
};

extern "C" void sweet_cpufreq_on_display_sleep(bool sleeping);

#endif /* ARM64_BOARD_CONFIG_MH2LM || SWEET_CPU_OSM_HOST_TEST */
#endif /* __cplusplus */

#endif /* IOQCOM_CPU_OSM_H */
