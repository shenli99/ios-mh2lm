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
 * Mode 2 (default) is 100% event-driven via XNU sched_perfcontrol callbacks
 * (csw, state_update, work_interval_notify, deadline_passed): zero periodic
 * polling timers once all domains finish boot probe, sub-microsecond UI/RT
 * boost, L3 decoupled from Silver, and true min-OPP (300/710/825/300 MHz)
 * awake-idle floor.
 *
 * Boot-arg: sweetcpufreq=0 (off), 1 (probe-only, 0 writes),
 *           2 (default: event-driven sched_perfcontrol + display-sleep DVFS),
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
#include <IOKit/IOLocks.h>

template <typename T>
struct IOQcomSingletonSlot;
#endif

enum : uint32_t {
	kIOQcomOsmDomainL3          = 0u,
	kIOQcomOsmDomainSilver      = 1u,
	kIOQcomOsmDomainGold        = 2u,
	kIOQcomOsmDomainPrime       = 3u,
	kIOQcomOsmDomainCount       = 4u,
	kIOQcomOsmMaxCpus           = 8u,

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

	/* Event-driven hold & one-shot boot-probe retry timings. */
	kIOQcomOsmHoldMs            = 30u,      /* Hold Mid/Max across 60Hz frames */
	kIOQcomOsmWorkBoostMs       = 25u,      /* work_interval_notify frame boost */
	kIOQcomOsmProbeRetryMs      = 200u,     /* One-shot late-Prime boot probe only */
	kIOQcomOsmProbeMaxRetries   = 25u,

	/* Mirror of XNU perfcontrol_class_t (osfmk/kern/kern_types.h) for pure logic. */
	kIOQcomOsmPerfIdle          = 1u,
	kIOQcomOsmPerfKernel        = 2u,
	kIOQcomOsmPerfRealtime      = 3u,
	kIOQcomOsmPerfBackground    = 4u,
	kIOQcomOsmPerfUtility       = 5u,
	kIOQcomOsmPerfNonUi         = 6u,
	kIOQcomOsmPerfUi            = 7u,
	kIOQcomOsmPerfAboveUi       = 8u,
};

enum IOQcomOsmTier : uint32_t {
	kIOQcomOsmTierSleep = 0u, /* Row 0 (300/710/825/300 MHz): awake idle & display off */
	kIOQcomOsmTierIdle  = 1u, /* ~35% active low tier for BG/Utility/Kernel */
	kIOQcomOsmTierMid   = 2u, /* ~70% moderate tier for Non-UI work */
	kIOQcomOsmTierMax   = 3u, /* 100% peak all-core (or boost on 1-core Prime) for UI/RT */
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

/* Pure host-testable SM8150 OSM LUT parser & event-driven DVFS policy. */
bool          ioQcomCpuOsmParseLut(const uint32_t freqWords[kIOQcomOsmMaxRows],
                                   const uint32_t voltWords[kIOQcomOsmMaxRows],
                                   uint32_t clusterCores,
                                   IOQcomOsmDomainLut *out);
uint32_t      ioQcomCpuOsmIndexForTier(const IOQcomOsmDomainLut *lut, IOQcomOsmTier tier);
IOQcomOsmTier ioQcomCpuOsmTierForPerfClass(uint32_t perfClass);
IOQcomOsmTier ioQcomCpuOsmL3Tier(IOQcomOsmTier silver, IOQcomOsmTier gold, IOQcomOsmTier prime);
uint32_t      ioQcomCpuOsmDomainForCpu(uint32_t cpu);

class IOQcomCpuOsm : public IOService
{
	OSDeclareDefaultStructors(IOQcomCpuOsm)

public:
	static IOQcomCpuOsm *copyController(void);
	static IOQcomCpuOsm *perfControlInstance(void) {
		return __atomic_load_n(&sPerfCtrl, __ATOMIC_ACQUIRE);
	}

	bool init(OSDictionary *dictionary = NULL) override;
	bool start(IOService *provider) override;
	bool willTerminate(IOService *provider, IOOptionBits options) override;
	void stop(IOService *provider) override;
	void free(void) override;

	void onDisplaySleep(bool sleeping);

	/* Event-driven scheduler callout entry points (interrupt-disabled safe). */
	void onPerfCsw(uint32_t cpuId, uint64_t nowTicks, uint32_t oncoreClass);
	void onPerfStateUpdate(uint32_t cpuId, uint64_t nowTicks, uint32_t perfClass);
	void onPerfWorkInterval(uint32_t cpuId, uint64_t nowTicks);
	void onPerfDeadlinePassed(uint64_t nowTicks);

	uint32_t domainCurrentKhz(uint32_t dom) const;
	uint32_t domainTargetIdx(uint32_t dom) const;
	uint64_t totalTransitions(void) const { return __atomic_load_n(&fTransitions, __ATOMIC_RELAXED); }
	bool     domainEnabled(uint32_t dom) const {
		return dom < kIOQcomOsmDomainCount && __atomic_load_n(&fDom[dom].enabled, __ATOMIC_ACQUIRE);
	}
	bool     timerRunning(void) const { return fTimerArmed; }
	bool     perfControlActive(void) const { return fPerfRegistered; }
	uint64_t armedDeadline(void) const { return __atomic_load_n(&fArmedDeadline, __ATOMIC_RELAXED); }
	uint64_t cswCount(void) const { return __atomic_load_n(&fCswCalls, __ATOMIC_RELAXED); }
	uint64_t stateUpdateCount(void) const { return __atomic_load_n(&fStateCalls, __ATOMIC_RELAXED); }
	uint64_t workIntervalCount(void) const { return __atomic_load_n(&fWorkNotifyCalls, __ATOMIC_RELAXED); }
	uint64_t deadlineCount(void) const { return __atomic_load_n(&fDeadlineCalls, __ATOMIC_RELAXED); }

	/* Virtual hardware hooks for deterministic ASan/UBSan + mutation host tests. */
	virtual bool     hwMapDomain(uint32_t dom, uint64_t physAddr, uint32_t size);
	virtual void     hwUnmapDomain(uint32_t dom);
	virtual uint32_t hwRead32(uint32_t dom, uint32_t off) const;
	virtual void     hwWrite32(uint32_t dom, uint32_t off, uint32_t val);
	virtual uint64_t hwNowTicks(void) const;
	virtual uint64_t hwMsToTicks(uint32_t ms) const;
	virtual uint32_t hwCurrentCpu(void) const;
	virtual uint32_t hwParseModeBootArg(void) const;
	virtual bool     hwRegisterPerfControl(bool enable);
	virtual void     hwUpdateCallbackDeadline(uint64_t deadlineTicks);

protected:
	struct DomainState {
		const char         *name;
		uint64_t            physBase;
		uint32_t            firstCpu;
		uint32_t            cores;
		bool                mapped;
		bool                enabled;
		bool                perCoreDcvs;
		uint32_t            probeRetries;
		uint32_t            bootIdx;
		uint32_t            curIdx;
		uint32_t            tier; /* IOQcomOsmTier stored as uint32_t for atomics */
		uint64_t            holdUntilTicks;
		uint64_t            workBoostUntilTicks;
		IOQcomOsmDomainLut  lut;
		IOMemoryDescriptor *desc;
		IOMemoryMap        *map;
		vm_offset_t         vbase;
	};

	static void     probeTimerAction(OSObject *owner, IOTimerEventSource *sender);
	static IOReturn sleepAction(OSObject *owner, void *arg0, void *, void *, void *);
	static IOReturn stopAction(OSObject *owner, void *, void *, void *, void *);

	bool          probeDomain(uint32_t dom, bool quietRetry = false);
	void          writeDomainIdxLocked(uint32_t dom, uint32_t idx);
	IOQcomOsmTier computeClusterWantTier(uint32_t dom, uint64_t nowTicks) const;
	void          updateL3Locked(void);
	void          armDeadlineIfSooner(uint64_t deadlineTicks);
	void          refreshCallbackDeadlineLocked(uint64_t nowTicks);
	void          evaluateCluster(uint32_t dom, uint64_t nowTicks);
	void          applyAllTierLocked(IOQcomOsmTier tier, uint64_t holdUntilTicks, const char *reason);
	void          handleProbeTimerLocked(void);
	void          handleDisplaySleepLocked(bool sleeping);
	void          armProbeTimerIfNeededLocked(void);
	void          releaseResources(void);

	IOWorkLoop         *fLoop;
	IOCommandGate      *fGate;
	IOTimerEventSource *fTimer;
	IOSimpleLock       *fHwLock;
	bool                fGateAdded;
	bool                fTimerAdded;
	bool                fTimerArmed;
	bool                fPerfRegistered;
	bool                fStopping;
	bool                fDisplaySleeping;
	bool                fSuperStarted;
	uint32_t            fMode;
	uint64_t            fHoldTicks;
	uint64_t            fWorkBoostTicks;
	uint64_t            fArmedDeadline;
	uint64_t            fTransitions;
	uint64_t            fSleepCycles;
	uint64_t            fCswCalls;
	uint64_t            fStateCalls;
	uint64_t            fWorkNotifyCalls;
	uint64_t            fDeadlineCalls;
	uint32_t            fCpuClass[kIOQcomOsmMaxCpus];
	DomainState         fDom[kIOQcomOsmDomainCount];

private:
#if !defined(SWEET_CPU_OSM_HOST_TEST)
	static IOQcomSingletonSlot<IOQcomCpuOsm> sSlot;
#else
	static IOQcomCpuOsm *sTestSlot;
#endif
	static IOQcomCpuOsm *sPerfCtrl;
};

extern "C" void sweet_cpufreq_on_display_sleep(bool sleeping);

#endif /* ARM64_BOARD_CONFIG_MH2LM || SWEET_CPU_OSM_HOST_TEST */
#endif /* __cplusplus */

#endif /* IOQCOM_CPU_OSM_H */
