/*
 * A55 SMP bring-up for sweet using XNU's legacy IOCPU interface and PSCI.
 * The architected timer and SGI1 already enter through pe_fiq/sleh_irq.
 * CPU_OFF, suspend and the A76 cores still require separate platform work.
 */
#include <pexpert/arm64/board_config.h>

#if defined(SWEET)
#include <IOKit/IOCPU.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <arm64/proc_reg.h>
#include <machine/atomic.h>
#include <kern/clock.h>
#include <kern/processor.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include "GenericInterruptController.h"
#include <sys/sysctl.h>
#endif

extern "C" void sweet_secondary_entry(void);
extern "C" boolean_t sweet_cpu_signal_is_enabled(unsigned int cpu);
#if defined(ARM64_BOARD_CONFIG_MH2LM)
extern "C" boolean_t sweet_cpu_c4_timer_clear(void);
extern "C" uint64_t sweet_cpu_c4_next_deadline(void);
extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern "C" void ml_io_unmap(vm_offset_t addr, vm_size_t size);
#endif

class SweetCPU;

/* SMCCC 1.0: x0 is the signed PSCI result; do not assume x1-x17 survive. */
static int32_t
sweet_psci_call(uint64_t fid, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = fid;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;
	__asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : :
	    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
	    "x14", "x15", "x16", "x17", "cc", "memory");
	return (int32_t)x0;
}

static int32_t
sweet_psci_cpu_on(uint64_t target, uint64_t entry, uint64_t context)
{
	return sweet_psci_call(0xC4000003ULL, target, entry, context);
}

#if defined(ARM64_BOARD_CONFIG_MH2LM)
/* PSCI-1/1b retention + PSCI-2a/2b C4 rail-pc & Cluster D1+C4 power-collapse idle path
 * with always-on MMIO QTimer Frame 0 (0x17c21000 / GIC SPI 8 = INTID 40) broadcast wakeup. */
constexpr uint64_t kPsciCpuSuspend64       = 0xC4000001ULL;
constexpr uint32_t kPsciStateC1Retention   = 0x00000001u;
constexpr uint32_t kPsciStateD1Retention   = 0x01000011u;
constexpr uint32_t kPsciStateC4RailPc      = 0x40000004u;
constexpr uint32_t kPsciStateClusterD1C4   = 0x41000014u;
constexpr uint32_t kPsciPowerStateResetBit = 1u << 30;
constexpr uint32_t kPsciC4DefaultMask      = 0xFEu; /* PSCI-2a fallback: non-boot CPUs 1..7 */
constexpr uint32_t kPsciC4AllCpuMask       = 0xFFu; /* PSCI-2b broadcast: all 8 CPUs incl. cpu 0 */

constexpr uint64_t kQtimerCntCtlPa              = 0x17c20000ULL;
constexpr uint64_t kQtimerFrame0Pa              = 0x17c21000ULL;
constexpr uint32_t kQtimerMapSize               = 0x1000u;
constexpr uint32_t kQtimerOffCntfrq             = 0x10u;
constexpr uint32_t kQtimerOffCntpCvalLo         = 0x20u;
constexpr uint32_t kQtimerOffCntpCvalHi         = 0x24u;
constexpr uint32_t kQtimerOffCntpCtl            = 0x2cu;
constexpr uint32_t kQtimerCtlEnable             = 0x1u;
constexpr uint32_t kQtimerBcastIntid            = 40u; /* SM8150 GIC_SPI 8 (32 + 8), LEVEL_HIGH */
constexpr uint64_t kQtimerExpectedFreq          = 19200000ULL;
constexpr uint64_t kPsciC4MinResidencyTicks     = 96000ULL;  /* 5 ms at 19.2 MHz */
constexpr uint64_t kPsciClusterC4MinResTicks    = 230400ULL; /* 12 ms at 19.2 MHz */
constexpr uint64_t kQtimerMinArmTicks           = 192ULL;    /* 10 us strictly-future floor */
constexpr uint64_t kQtimerSelftestTicks         = 38400ULL;  /* 2 ms boot self-test */

struct SweetPsciCpuStats {
	uint64_t entries;
	uint64_t ok;
	uint64_t errs;
	uint64_t resTicks;
	uint64_t d1Entries;
	uint64_t d1Ok;
	uint64_t d1Denied;
	uint64_t d1Errs;
	uint64_t d1ResTicks;
	uint64_t c4Entries;
	uint64_t c4WarmResumes;
	uint64_t c4EarlyReturns;
	uint64_t c4Denied;
	uint64_t c4Errs;
	uint64_t c4ResTicks;
	uint64_t c4TimedEntries;
	uint64_t c4ClusterEntries;
	uint64_t c4ClusterWarm;
	uint64_t c4ClusterEarly;
	uint64_t c4ClusterDenied;
	uint64_t c4ClusterErrs;
	uint64_t c4ClusterResTicks;
	uint64_t c4EnterTicks;
	uint32_t c4InFlight; /* 0 = none, 1 = CPU-only 0x40000004, 2 = Cluster D1+C4 0x41000014 */
	uint32_t c1InFlight; /* 0 = none, 1 = C1/D1 retention in flight */
	uint64_t c1EnterTicks;
} __attribute__((aligned(64)));

constexpr int32_t kPsciRetDenied = -3;

static SweetPsciCpuStats gPsciCpuStats[MAX_CPUS];
static uint32_t gPsciIdleActive;
static uint32_t gPsciIdleFallback;
static uint32_t gPsciIdleMode;
static uint32_t gPsciIdleState;
static int32_t  gPsciLastErr;
static uint32_t gPsciIdleCount;
static uint32_t gPsciTargetCpus;
static uint32_t gPsciD1Active;
static uint32_t gPsciD1Fallback;
static int32_t  gPsciD1LastErr;
static uint32_t gPsciC4Active;
static uint32_t gPsciC4Fallback;
static uint32_t gPsciC4Mode;
static uint32_t gPsciC4Mask;
static int32_t  gPsciC4LastErr;
static uint64_t gPsciC4EntryPa;
static uint32_t gPsciC4ClusterActive;
static uint32_t gPsciC4ClusterFallback;
static int32_t  gPsciC4ClusterLastErr;
static uint32_t gQtimerBcastActive;
static vm_offset_t gQtimerFrame0Base;
static IOSimpleLock *gBcastLock;
static IOService *gQtimerIrqNub;
static uint64_t gBcastDeadlines[MAX_CPUS];
static bool     gQtimerArmed;
static uint64_t gQtimerArmedCval;
static uint32_t gQtimerSelftestDone;
static uint64_t gQtimerSelftestIrqTicks;
static uint64_t gBcastIrqs;
static uint64_t gBcastArms;
static uint64_t gBcastPrograms;
static uint64_t gBcastSgis;
static uint64_t gBcastCancels;
static thread_call_t gPsciStatsCall15;
static thread_call_t gPsciStatsCall60;

static uint64_t sweet_qtimer_read_cntpct(vm_offset_t frameBase);

static void
sweet_send_sgi1_to_cpu(unsigned int logical)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	if (!topology || logical >= topology->num_cpus) {
		return;
	}
	uint64_t mpidr = topology->cpus[logical].phys_id;
	unsigned int aff0 = (unsigned int)(mpidr & 0xffu);
	if (aff0 >= 16u) {
		return;
	}
	uint64_t sgi = (((mpidr >> 32) & 0xffULL) << 48) |
	    (((mpidr >> 16) & 0xffULL) << 32) |
	    (((mpidr >> 8) & 0xffULL) << 16) |
	    ((uint64_t)SWEET_IPI_SGI << 24) | (1ULL << aff0);
	__builtin_arm_dsb(DSB_ISHST);
	__builtin_arm_wsr64("ICC_SGI1R_EL1", sgi);
	__builtin_arm_isb(ISB_SY);
}

static inline void
sweet_qtimer_disarm_locked(void)
{
	if (gQtimerFrame0Base != 0) {
		*(volatile uint32_t *)(gQtimerFrame0Base + kQtimerOffCntpCtl) = 0u;
		__builtin_arm_dsb(DSB_SY);
	}
	gQtimerArmed = false;
	gQtimerArmedCval = UINT64_MAX;
}

static inline void
sweet_qtimer_program_locked(uint64_t cval)
{
	if (gQtimerFrame0Base == 0) {
		return;
	}
	/* ARM Generic Timer 64-bit CVAL sequence: disable/mask before updating LO/HI
	 * so a split write never spurs a false compare match. */
	*(volatile uint32_t *)(gQtimerFrame0Base + kQtimerOffCntpCtl) = 0u;
	*(volatile uint32_t *)(gQtimerFrame0Base + kQtimerOffCntpCvalLo) = (uint32_t)(cval & 0xFFFFFFFFULL);
	*(volatile uint32_t *)(gQtimerFrame0Base + kQtimerOffCntpCvalHi) = (uint32_t)(cval >> 32);
	__builtin_arm_dsb(DSB_SY);
	*(volatile uint32_t *)(gQtimerFrame0Base + kQtimerOffCntpCtl) = kQtimerCtlEnable;
	__builtin_arm_dsb(DSB_SY);
	gQtimerArmed = true;
	gQtimerArmedCval = cval;
	__atomic_add_fetch(&gBcastPrograms, 1ULL, __ATOMIC_RELAXED);
}

static bool
sweet_qtimer_bcast_arm(unsigned int cpu, uint64_t deadlineAbs, uint64_t nowAbs)
{
	if (cpu >= MAX_CPUS || !gBcastLock || gQtimerFrame0Base == 0 ||
	    __atomic_load_n(&gQtimerBcastActive, __ATOMIC_ACQUIRE) == 0u) {
		return false;
	}
	if (deadlineAbs <= nowAbs) {
		return false;
	}
	uint64_t delta = deadlineAbs - nowAbs;
	if (delta < kPsciC4MinResidencyTicks) {
		return false;
	}

	IOInterruptState istate = IOSimpleLockLockDisableInterrupt(gBcastLock);
	if (__atomic_load_n(&gQtimerBcastActive, __ATOMIC_RELAXED) == 0u || gQtimerFrame0Base == 0) {
		IOSimpleLockUnlockEnableInterrupt(gBcastLock, istate);
		return false;
	}
	uint64_t qnow = sweet_qtimer_read_cntpct(gQtimerFrame0Base);
	uint64_t qtarget = (delta >= (UINT64_MAX - qnow)) ? (UINT64_MAX - 1ULL) : (qnow + delta);
	gBcastDeadlines[cpu] = qtarget;

	uint64_t nextMin = UINT64_MAX;
	for (unsigned int i = 0u; i < MAX_CPUS; i++) {
		if (gBcastDeadlines[i] < nextMin) {
			nextMin = gBcastDeadlines[i];
		}
	}
	if (nextMin != UINT64_MAX && (!gQtimerArmed || nextMin < gQtimerArmedCval)) {
		sweet_qtimer_program_locked(nextMin);
	}
	__atomic_add_fetch(&gBcastArms, 1ULL, __ATOMIC_RELAXED);
	IOSimpleLockUnlockEnableInterrupt(gBcastLock, istate);
	return true;
}

static void
sweet_qtimer_bcast_service(int cancelCpu)
{
	if (!gBcastLock || gQtimerFrame0Base == 0) {
		return;
	}
	unsigned int selfCpu = (unsigned int)cpu_number();
	uint32_t wakeMask = 0u;

	IOInterruptState istate = IOSimpleLockLockDisableInterrupt(gBcastLock);
	if (cancelCpu >= 0 && cancelCpu < MAX_CPUS && gBcastDeadlines[cancelCpu] != UINT64_MAX) {
		gBcastDeadlines[cancelCpu] = UINT64_MAX;
		__atomic_add_fetch(&gBcastCancels, 1ULL, __ATOMIC_RELAXED);
	}
	uint64_t qnow = sweet_qtimer_read_cntpct(gQtimerFrame0Base);
	uint64_t nextMin = UINT64_MAX;
	for (unsigned int i = 0u; i < MAX_CPUS; i++) {
		uint64_t dl = gBcastDeadlines[i];
		if (dl == UINT64_MAX) {
			continue;
		}
		if (dl <= qnow) {
			gBcastDeadlines[i] = UINT64_MAX;
			if (i != selfCpu) {
				wakeMask |= (1u << i);
			}
		} else if (dl < nextMin) {
			nextMin = dl;
		}
	}
	if (nextMin != UINT64_MAX) {
		if (cancelCpu < 0 || !gQtimerArmed || nextMin != gQtimerArmedCval) {
			uint64_t qafter = sweet_qtimer_read_cntpct(gQtimerFrame0Base);
			if (nextMin <= qafter) {
				nextMin = qafter + kQtimerMinArmTicks;
			}
			sweet_qtimer_program_locked(nextMin);
		}
	} else {
		if (cancelCpu < 0 || gQtimerArmed) {
			sweet_qtimer_disarm_locked();
		}
	}
	IOSimpleLockUnlockEnableInterrupt(gBcastLock, istate);

	for (unsigned int i = 0u; wakeMask != 0u && i < MAX_CPUS; i++) {
		if ((wakeMask & (1u << i)) != 0u) {
			wakeMask &= ~(1u << i);
			sweet_send_sgi1_to_cpu(i);
			__atomic_add_fetch(&gBcastSgis, 1ULL, __ATOMIC_RELAXED);
		}
	}
}

static void
sweet_qtimer_bcast_irq_handler(OSObject *target __unused, void *refCon __unused,
    IOService *nub __unused, int source __unused)
{
	__atomic_add_fetch(&gBcastIrqs, 1ULL, __ATOMIC_RELAXED);
	if (__atomic_load_n(&gQtimerSelftestDone, __ATOMIC_RELAXED) == 0u && gQtimerFrame0Base != 0) {
		__atomic_store_n(&gQtimerSelftestIrqTicks,
		    sweet_qtimer_read_cntpct(gQtimerFrame0Base), __ATOMIC_RELAXED);
		__atomic_store_n(&gQtimerSelftestDone, 1u, __ATOMIC_RELEASE);
	}
	sweet_qtimer_bcast_service(-1);
}

static uint32_t
sweet_psci_retention_state_for_mode(uint32_t mode)
{
	switch (mode) {
	case 1u:
		return kPsciStateC1Retention;
	case 2u:
		return kPsciStateD1Retention;
	default:
		return 0u;
	}
}

static bool
sweet_psci_c4_eligible(unsigned int cpu, bool timerClear)
{
	if (!timerClear) {
		return false;
	}
	if (__atomic_load_n(&gPsciC4Active, __ATOMIC_ACQUIRE) == 0u) {
		return false;
	}
	if (__atomic_load_n(&gPsciC4EntryPa, __ATOMIC_RELAXED) == 0ULL) {
		return false;
	}
	if (cpu >= MAX_CPUS) {
		return false;
	}
	uint32_t mask = __atomic_load_n(&gPsciC4Mask, __ATOMIC_ACQUIRE);
	if (__atomic_load_n(&gQtimerBcastActive, __ATOMIC_ACQUIRE) == 0u) {
		mask &= ~1u;
	}
	return ((1u << cpu) & mask) != 0u;
}

extern "C" void sweet_cpu_psci_resume_from_reset(void);
extern "C" void
sweet_cpu_psci_resume_from_reset(void)
{
	unsigned int cpu = (unsigned int)cpu_number();
	if (cpu >= MAX_CPUS) {
		return;
	}
	SweetPsciCpuStats &st = gPsciCpuStats[cpu];
	uint32_t wasInFlight = __atomic_exchange_n(&st.c4InFlight, 0u, __ATOMIC_ACQ_REL);
	if (wasInFlight == 0u) {
		return;
	}
	if (__atomic_load_n(&gQtimerBcastActive, __ATOMIC_ACQUIRE) != 0u) {
		sweet_qtimer_bcast_service((int)cpu);
	}
	__atomic_sub_fetch(&gPsciIdleCount, 1u, __ATOMIC_RELEASE);
	uint64_t t1 = __builtin_arm_rsr64("CNTVCT_EL0");
	uint64_t t0 = __atomic_load_n(&st.c4EnterTicks, __ATOMIC_RELAXED);
	uint64_t dt = (t1 >= t0) ? (t1 - t0) : 0ULL;
	__atomic_add_fetch(&st.entries, 1ULL, __ATOMIC_RELAXED);
	__atomic_add_fetch(&st.ok, 1ULL, __ATOMIC_RELAXED);
	__atomic_add_fetch(&st.resTicks, dt, __ATOMIC_RELAXED);
	__atomic_add_fetch(&st.c4Entries, 1ULL, __ATOMIC_RELAXED);
	__atomic_add_fetch(&st.c4WarmResumes, 1ULL, __ATOMIC_RELAXED);
	__atomic_add_fetch(&st.c4ResTicks, dt, __ATOMIC_RELAXED);
	if (wasInFlight == 2u) {
		__atomic_add_fetch(&st.c4ClusterEntries, 1ULL, __ATOMIC_RELAXED);
		__atomic_add_fetch(&st.c4ClusterWarm, 1ULL, __ATOMIC_RELAXED);
		__atomic_add_fetch(&st.c4ClusterResTicks, dt, __ATOMIC_RELAXED);
	}
}

extern "C" uint64_t sweet_cpu_idle_ticks(unsigned int cpu);
extern "C" uint64_t
sweet_cpu_idle_ticks(unsigned int cpu)
{
	if (cpu >= MAX_CPUS) {
		return 0ULL;
	}
	const SweetPsciCpuStats &st = gPsciCpuStats[cpu];
	uint64_t total = __atomic_load_n(&st.resTicks, __ATOMIC_ACQUIRE);
	if (__atomic_load_n(&st.c4InFlight, __ATOMIC_ACQUIRE) != 0u) {
		uint64_t t0 = __atomic_load_n(&st.c4EnterTicks, __ATOMIC_RELAXED);
		uint64_t now = __builtin_arm_rsr64("CNTVCT_EL0");
		if (now > t0) {
			total += (now - t0);
		}
	} else if (__atomic_load_n(&st.c1InFlight, __ATOMIC_ACQUIRE) != 0u) {
		uint64_t t0 = __atomic_load_n(&st.c1EnterTicks, __ATOMIC_RELAXED);
		uint64_t now = __builtin_arm_rsr64("CNTVCT_EL0");
		if (now > t0) {
			total += (now - t0);
		}
	}
	return total;
}

extern "C" void sweet_cpu_psci_idle(void);
extern "C" void
sweet_cpu_psci_idle(void)
{
	if (!__atomic_load_n(&gPsciIdleActive, __ATOMIC_ACQUIRE)) {
		__builtin_arm_wfi();
		return;
	}
	uint32_t baseState = __atomic_load_n(&gPsciIdleState, __ATOMIC_RELAXED);
	/* Hard safety fence: retention baseState must never carry StateType=1 reset bit. */
	if (baseState == 0u || (baseState & kPsciPowerStateResetBit) != 0u) {
		__builtin_arm_wfi();
		return;
	}
	uint32_t nowIdle = __atomic_add_fetch(&gPsciIdleCount, 1u, __ATOMIC_ACQ_REL);
	unsigned int cpu = (unsigned int)cpu_number();
	uint32_t target = __atomic_load_n(&gPsciTargetCpus, __ATOMIC_RELAXED);

	/* PSCI-2a/2b: C4 rail-pc (0x40000004) and Cluster D1+C4 (0x41000014).
	 * Without broadcast, only non-boot CPUs with zero pending timers enter C4.
	 * With QTimer Frame 0 broadcast active, all 8 CPUs (including cpu 0) and
	 * timed cores with >= 5 ms residency enter C4; when all CPUs are idle and
	 * residency >= 12 ms, the last CPU requests Cluster D1+C4 (0x41000014). */
	bool bcastActive = (__atomic_load_n(&gQtimerBcastActive, __ATOMIC_ACQUIRE) != 0u);
	bool tryC4 = false;
	bool timedC4 = false;
	bool armedBcast = false;
	bool tryClusterC4 = false;
	uint64_t nextDeadline = UINT64_MAX;
	uint64_t nowAbs = 0ULL;

	if (bcastActive) {
		nextDeadline = sweet_cpu_c4_next_deadline();
		if (nextDeadline == UINT64_MAX) {
			tryC4 = sweet_psci_c4_eligible(cpu, true);
		} else if (nextDeadline != 0ULL && sweet_psci_c4_eligible(cpu, true)) {
			nowAbs = mach_absolute_time();
			if (nextDeadline > nowAbs && (nextDeadline - nowAbs) >= kPsciC4MinResidencyTicks) {
				armedBcast = sweet_qtimer_bcast_arm(cpu, nextDeadline, nowAbs);
				if (armedBcast) {
					tryC4 = true;
					timedC4 = true;
				}
			}
		}
		if (tryC4 &&
		    __atomic_load_n(&gPsciC4ClusterActive, __ATOMIC_ACQUIRE) != 0u &&
		    target != 0u && nowIdle >= target &&
		    (nextDeadline == UINT64_MAX ||
		     (nextDeadline > nowAbs && (nextDeadline - nowAbs) >= kPsciClusterC4MinResTicks))) {
			tryClusterC4 = true;
		}
	} else {
		tryC4 = sweet_psci_c4_eligible(cpu, sweet_cpu_c4_timer_clear() != FALSE);
	}

	if (tryC4) {
		uint64_t entryPa = __atomic_load_n(&gPsciC4EntryPa, __ATOMIC_RELAXED);
		uint32_t c4State = tryClusterC4 ? kPsciStateClusterD1C4 : kPsciStateC4RailPc;
		SweetPsciCpuStats &st = gPsciCpuStats[cpu];
		if (timedC4) {
			__atomic_add_fetch(&st.c4TimedEntries, 1ULL, __ATOMIC_RELAXED);
		}
		uint64_t t0 = __builtin_arm_rsr64("CNTVCT_EL0");
		__atomic_store_n(&st.c4EnterTicks, t0, __ATOMIC_RELAXED);
		__atomic_store_n(&st.c4InFlight, tryClusterC4 ? 2u : 1u, __ATOMIC_RELEASE);
		__builtin_arm_dsb(DSB_SY);
		int32_t rc = sweet_psci_call(kPsciCpuSuspend64, c4State, entryPa, (uint64_t)cpu);
		/* Returned directly without CPU reset: either early wakeup (rc == 0) or error. */
		__atomic_store_n(&st.c4InFlight, 0u, __ATOMIC_RELEASE);
		if (armedBcast) {
			sweet_qtimer_bcast_service((int)cpu);
		}
		if (rc == 0) {
			uint64_t t1 = __builtin_arm_rsr64("CNTVCT_EL0");
			uint64_t dt = (t1 >= t0) ? (t1 - t0) : 0ULL;
			__atomic_sub_fetch(&gPsciIdleCount, 1u, __ATOMIC_RELEASE);
			__atomic_add_fetch(&st.entries, 1ULL, __ATOMIC_RELAXED);
			__atomic_add_fetch(&st.ok, 1ULL, __ATOMIC_RELAXED);
			__atomic_add_fetch(&st.resTicks, dt, __ATOMIC_RELAXED);
			__atomic_add_fetch(&st.c4Entries, 1ULL, __ATOMIC_RELAXED);
			__atomic_add_fetch(&st.c4EarlyReturns, 1ULL, __ATOMIC_RELAXED);
			__atomic_add_fetch(&st.c4ResTicks, dt, __ATOMIC_RELAXED);
			if (tryClusterC4) {
				__atomic_add_fetch(&st.c4ClusterEntries, 1ULL, __ATOMIC_RELAXED);
				__atomic_add_fetch(&st.c4ClusterEarly, 1ULL, __ATOMIC_RELAXED);
				__atomic_add_fetch(&st.c4ClusterResTicks, dt, __ATOMIC_RELAXED);
			}
			return;
		}
		__atomic_add_fetch(&st.c4Entries, 1ULL, __ATOMIC_RELAXED);
		if (tryClusterC4) {
			__atomic_add_fetch(&st.c4ClusterEntries, 1ULL, __ATOMIC_RELAXED);
			if (rc == kPsciRetDenied) {
				__atomic_add_fetch(&st.c4Denied, 1ULL, __ATOMIC_RELAXED);
				__atomic_add_fetch(&st.c4ClusterDenied, 1ULL, __ATOMIC_RELAXED);
			} else {
				__atomic_add_fetch(&st.c4ClusterErrs, 1ULL, __ATOMIC_RELAXED);
				__atomic_store_n(&gPsciC4ClusterLastErr, rc, __ATOMIC_RELAXED);
				__atomic_store_n(&gPsciC4ClusterFallback, 1u, __ATOMIC_RELEASE);
				__atomic_store_n(&gPsciC4ClusterActive, 0u, __ATOMIC_RELEASE);
			}
		} else if (rc == kPsciRetDenied) {
			__atomic_add_fetch(&st.c4Denied, 1ULL, __ATOMIC_RELAXED);
		} else {
			__atomic_add_fetch(&st.c4Errs, 1ULL, __ATOMIC_RELAXED);
			__atomic_store_n(&gPsciC4LastErr, rc, __ATOMIC_RELAXED);
			__atomic_store_n(&gPsciC4Fallback, 1u, __ATOMIC_RELEASE);
			__atomic_store_n(&gPsciC4Active, 0u, __ATOMIC_RELEASE);
		}
	}

	bool tryD1 = (!tryC4 && __atomic_load_n(&gPsciD1Active, __ATOMIC_ACQUIRE) != 0u &&
	    target != 0u && nowIdle >= target);
	uint32_t state = tryD1 ? kPsciStateD1Retention : baseState;
	if ((state & kPsciPowerStateResetBit) != 0u) {
		__atomic_sub_fetch(&gPsciIdleCount, 1u, __ATOMIC_RELEASE);
		__builtin_arm_wfi();
		return;
	}
	uint64_t t0 = __builtin_arm_rsr64("CNTVCT_EL0");
	if (cpu < MAX_CPUS) {
		__atomic_store_n(&gPsciCpuStats[cpu].c1EnterTicks, t0, __ATOMIC_RELAXED);
		__atomic_store_n(&gPsciCpuStats[cpu].c1InFlight, 1u, __ATOMIC_RELEASE);
	}
	int32_t rc = sweet_psci_call(kPsciCpuSuspend64, state, 0ULL, 0ULL);
	if (cpu < MAX_CPUS) {
		__atomic_store_n(&gPsciCpuStats[cpu].c1InFlight, 0u, __ATOMIC_RELEASE);
	}
	uint64_t t1 = __builtin_arm_rsr64("CNTVCT_EL0");

	/* Two-tier fail-safe:
	 *  - PSCI_RET_DENIED (-3) on D1 is the benign ARM PSCI 1.1 cluster race when
	 *    another CPU exits EL3 concurrently: count it and fall back to C1 for this
	 *    single idle entry while keeping D1 active.
	 *  - Any other non-zero D1 error latches D1 off permanently and falls back to C1. */
	if (tryD1 && rc != 0) {
		if (cpu < MAX_CPUS) {
			__atomic_add_fetch(&gPsciCpuStats[cpu].d1Entries, 1ULL, __ATOMIC_RELAXED);
			if (rc == kPsciRetDenied) {
				__atomic_add_fetch(&gPsciCpuStats[cpu].d1Denied, 1ULL, __ATOMIC_RELAXED);
			} else {
				__atomic_add_fetch(&gPsciCpuStats[cpu].d1Errs, 1ULL, __ATOMIC_RELAXED);
			}
		}
		if (rc != kPsciRetDenied) {
			__atomic_store_n(&gPsciD1LastErr, rc, __ATOMIC_RELAXED);
			__atomic_store_n(&gPsciD1Fallback, 1u, __ATOMIC_RELEASE);
			__atomic_store_n(&gPsciD1Active, 0u, __ATOMIC_RELEASE);
		}
		tryD1 = false;
		t0 = __builtin_arm_rsr64("CNTVCT_EL0");
		rc = sweet_psci_call(kPsciCpuSuspend64, baseState, 0ULL, 0ULL);
		t1 = __builtin_arm_rsr64("CNTVCT_EL0");
	}
	__atomic_sub_fetch(&gPsciIdleCount, 1u, __ATOMIC_RELEASE);

	if (cpu < MAX_CPUS) {
		SweetPsciCpuStats &st = gPsciCpuStats[cpu];
		__atomic_add_fetch(&st.entries, 1ULL, __ATOMIC_RELAXED);
		if (rc == 0) {
			uint64_t dt = (t1 >= t0) ? (t1 - t0) : 0ULL;
			__atomic_add_fetch(&st.ok, 1ULL, __ATOMIC_RELAXED);
			__atomic_add_fetch(&st.resTicks, dt, __ATOMIC_RELAXED);
			if (tryD1) {
				__atomic_add_fetch(&st.d1Entries, 1ULL, __ATOMIC_RELAXED);
				__atomic_add_fetch(&st.d1Ok, 1ULL, __ATOMIC_RELAXED);
				__atomic_add_fetch(&st.d1ResTicks, dt, __ATOMIC_RELAXED);
			}
			return;
		}
		__atomic_add_fetch(&st.errs, 1ULL, __ATOMIC_RELAXED);
	} else if (rc == 0) {
		return;
	}
	/* Fail-safe latch: first non-zero C1 PSCI error immediately disables PSCI idle globally. */
	__atomic_store_n(&gPsciLastErr, rc, __ATOMIC_RELAXED);
	__atomic_store_n(&gPsciIdleFallback, 1u, __ATOMIC_RELEASE);
	__atomic_store_n(&gPsciIdleActive, 0u, __ATOMIC_RELEASE);
	__builtin_arm_wfi();
}

extern "C" void sweet_cpu_psci_log_stats(const char *reason);
extern "C" void
sweet_cpu_psci_log_stats(const char *reason)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint32_t ncpus = topology ? topology->num_cpus : MAX_CPUS;
	if (ncpus > MAX_CPUS) {
		ncpus = MAX_CPUS;
	}
	uint64_t entries = 0ULL, ok = 0ULL, errs = 0ULL, ticks = 0ULL;
	uint64_t d1Entries = 0ULL, d1Ok = 0ULL, d1Denied = 0ULL, d1Errs = 0ULL, d1Ticks = 0ULL;
	uint64_t c4Entries = 0ULL, c4Warm = 0ULL, c4Early = 0ULL, c4Denied = 0ULL, c4Errs = 0ULL, c4Ticks = 0ULL;
	uint64_t c4Timed = 0ULL, clEnt = 0ULL, clWarm = 0ULL, clEarly = 0ULL, clDen = 0ULL, clErr = 0ULL, clTicks = 0ULL;
	uint32_t usedCpus = 0u, c4Cpus = 0u;
	for (uint32_t i = 0u; i < ncpus; i++) {
		uint64_t e = __atomic_load_n(&gPsciCpuStats[i].entries, __ATOMIC_RELAXED);
		uint64_t c4e = __atomic_load_n(&gPsciCpuStats[i].c4Entries, __ATOMIC_RELAXED);
		entries   += e;
		ok        += __atomic_load_n(&gPsciCpuStats[i].ok, __ATOMIC_RELAXED);
		errs      += __atomic_load_n(&gPsciCpuStats[i].errs, __ATOMIC_RELAXED);
		ticks     += __atomic_load_n(&gPsciCpuStats[i].resTicks, __ATOMIC_RELAXED);
		d1Entries += __atomic_load_n(&gPsciCpuStats[i].d1Entries, __ATOMIC_RELAXED);
		d1Ok      += __atomic_load_n(&gPsciCpuStats[i].d1Ok, __ATOMIC_RELAXED);
		d1Denied  += __atomic_load_n(&gPsciCpuStats[i].d1Denied, __ATOMIC_RELAXED);
		d1Errs    += __atomic_load_n(&gPsciCpuStats[i].d1Errs, __ATOMIC_RELAXED);
		d1Ticks   += __atomic_load_n(&gPsciCpuStats[i].d1ResTicks, __ATOMIC_RELAXED);
		c4Entries += c4e;
		c4Warm    += __atomic_load_n(&gPsciCpuStats[i].c4WarmResumes, __ATOMIC_RELAXED);
		c4Early   += __atomic_load_n(&gPsciCpuStats[i].c4EarlyReturns, __ATOMIC_RELAXED);
		c4Denied  += __atomic_load_n(&gPsciCpuStats[i].c4Denied, __ATOMIC_RELAXED);
		c4Errs    += __atomic_load_n(&gPsciCpuStats[i].c4Errs, __ATOMIC_RELAXED);
		c4Ticks   += __atomic_load_n(&gPsciCpuStats[i].c4ResTicks, __ATOMIC_RELAXED);
		c4Timed   += __atomic_load_n(&gPsciCpuStats[i].c4TimedEntries, __ATOMIC_RELAXED);
		clEnt     += __atomic_load_n(&gPsciCpuStats[i].c4ClusterEntries, __ATOMIC_RELAXED);
		clWarm    += __atomic_load_n(&gPsciCpuStats[i].c4ClusterWarm, __ATOMIC_RELAXED);
		clEarly   += __atomic_load_n(&gPsciCpuStats[i].c4ClusterEarly, __ATOMIC_RELAXED);
		clDen     += __atomic_load_n(&gPsciCpuStats[i].c4ClusterDenied, __ATOMIC_RELAXED);
		clErr     += __atomic_load_n(&gPsciCpuStats[i].c4ClusterErrs, __ATOMIC_RELAXED);
		clTicks   += __atomic_load_n(&gPsciCpuStats[i].c4ClusterResTicks, __ATOMIC_RELAXED);
		if (e > 0ULL) {
			usedCpus++;
		}
		if (c4e > 0ULL) {
			c4Cpus++;
		}
	}
	uint64_t cpu0Warm = __atomic_load_n(&gPsciCpuStats[0].c4WarmResumes, __ATOMIC_RELAXED);
	uint64_t freq = __builtin_arm_rsr64("CNTFRQ_EL0");
	uint64_t ticksPerMs = (freq >= 1000ULL) ? (freq / 1000ULL) : 0ULL;
	uint64_t resMs = ticksPerMs ? (ticks / ticksPerMs) : 0ULL;
	uint64_t d1Ms = ticksPerMs ? (d1Ticks / ticksPerMs) : 0ULL;
	uint64_t c4Ms = ticksPerMs ? (c4Ticks / ticksPerMs) : 0ULL;
	uint64_t clMs = ticksPerMs ? (clTicks / ticksPerMs) : 0ULL;
	const char *why = reason ? reason : "periodic";
	IOLog("SWEET CPU PSCI: planID=PSCI-1 phase=stats reason=%s mode=%u state=%#x active=%u fallback=%u entries=%llu ok=%llu err=%llu last-rc=%d res-ms=%llu cpus=%u/%u\n",
	    why,
	    __atomic_load_n(&gPsciIdleMode, __ATOMIC_RELAXED),
	    __atomic_load_n(&gPsciIdleState, __ATOMIC_RELAXED),
	    __atomic_load_n(&gPsciIdleActive, __ATOMIC_ACQUIRE),
	    __atomic_load_n(&gPsciIdleFallback, __ATOMIC_ACQUIRE),
	    (unsigned long long)entries, (unsigned long long)ok,
	    (unsigned long long)errs,
	    __atomic_load_n(&gPsciLastErr, __ATOMIC_RELAXED),
	    (unsigned long long)resMs, usedCpus, ncpus);
	IOLog("SWEET CPU PSCI: planID=PSCI-1b phase=cluster reason=%s d1-active=%u d1-fb=%u d1-entries=%llu d1-ok=%llu d1-denied=%llu d1-err=%llu d1-rc=%d d1-ms=%llu target=%u\n",
	    why,
	    __atomic_load_n(&gPsciD1Active, __ATOMIC_ACQUIRE),
	    __atomic_load_n(&gPsciD1Fallback, __ATOMIC_ACQUIRE),
	    (unsigned long long)d1Entries, (unsigned long long)d1Ok,
	    (unsigned long long)d1Denied,
	    (unsigned long long)d1Errs,
	    __atomic_load_n(&gPsciD1LastErr, __ATOMIC_RELAXED),
	    (unsigned long long)d1Ms,
	    __atomic_load_n(&gPsciTargetCpus, __ATOMIC_RELAXED));
	IOLog("SWEET CPU PSCI: planID=PSCI-2 phase=c4 reason=%s active=%u fb=%u entries=%llu warm=%llu early=%llu denied=%llu err=%llu rc=%d ms=%llu cpus=%u mask=%#x\n",
	    why,
	    __atomic_load_n(&gPsciC4Active, __ATOMIC_ACQUIRE),
	    __atomic_load_n(&gPsciC4Fallback, __ATOMIC_ACQUIRE),
	    (unsigned long long)c4Entries, (unsigned long long)c4Warm,
	    (unsigned long long)c4Early, (unsigned long long)c4Denied,
	    (unsigned long long)c4Errs,
	    __atomic_load_n(&gPsciC4LastErr, __ATOMIC_RELAXED),
	    (unsigned long long)c4Ms, c4Cpus,
	    __atomic_load_n(&gPsciC4Mask, __ATOMIC_ACQUIRE));
	IOLog("SWEET CPU PSCI: planID=PSCI-2b phase=bcast reason=%s bcast=%u timed=%llu irqs=%llu arms=%llu sgis=%llu cl-act=%u cl-fb=%u cl-ent=%llu cl-warm=%llu cl-early=%llu cl-den=%llu cl-err=%llu cl-rc=%d cl-ms=%llu cpu0=%llu\n",
	    why,
	    __atomic_load_n(&gQtimerBcastActive, __ATOMIC_ACQUIRE),
	    (unsigned long long)c4Timed,
	    (unsigned long long)__atomic_load_n(&gBcastIrqs, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gBcastArms, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gBcastSgis, __ATOMIC_RELAXED),
	    __atomic_load_n(&gPsciC4ClusterActive, __ATOMIC_ACQUIRE),
	    __atomic_load_n(&gPsciC4ClusterFallback, __ATOMIC_ACQUIRE),
	    (unsigned long long)clEnt, (unsigned long long)clWarm,
	    (unsigned long long)clEarly, (unsigned long long)clDen,
	    (unsigned long long)clErr,
	    __atomic_load_n(&gPsciC4ClusterLastErr, __ATOMIC_RELAXED),
	    (unsigned long long)clMs, (unsigned long long)cpu0Warm);
	if (gic_installed()) {
		gic_log_cpu_hits(why);
	}
}

static int
sysctl_sweet_cpu_idle_handler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	(void)oidp; (void)arg1; (void)arg2;
	char buf[220];
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint32_t ncpus = topology ? topology->num_cpus : MAX_CPUS;
	if (ncpus > MAX_CPUS) {
		ncpus = MAX_CPUS;
	}
	uint64_t retTicks = 0ULL, d1Ticks = 0ULL, c4Ticks = 0ULL, clTicks = 0ULL;
	uint64_t c4Ent = 0ULL, clEnt = 0ULL;
	for (uint32_t i = 0u; i < ncpus; ++i) {
		retTicks += __atomic_load_n(&gPsciCpuStats[i].resTicks, __ATOMIC_RELAXED);
		d1Ticks  += __atomic_load_n(&gPsciCpuStats[i].d1ResTicks, __ATOMIC_RELAXED);
		c4Ticks  += __atomic_load_n(&gPsciCpuStats[i].c4ResTicks, __ATOMIC_RELAXED);
		clTicks  += __atomic_load_n(&gPsciCpuStats[i].c4ClusterResTicks, __ATOMIC_RELAXED);
		c4Ent    += __atomic_load_n(&gPsciCpuStats[i].c4Entries, __ATOMIC_RELAXED);
		clEnt    += __atomic_load_n(&gPsciCpuStats[i].c4ClusterEntries, __ATOMIC_RELAXED);
	}
	uint64_t freq = __builtin_arm_rsr64("CNTFRQ_EL0");
	uint64_t ticksPerMs = (freq >= 1000ULL) ? (freq / 1000ULL) : 1ULL;
	uint64_t nowNs = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
	int n = snprintf(buf, sizeof(buf),
	    "up_ms=%llu cpus=%u ret_ms=%llu d1_ms=%llu c4_ms=%llu cl_ms=%llu c4_ent=%llu cl_ent=%llu bcast=%llu\n",
	    (unsigned long long)(nowNs / 1000000ULL), ncpus,
	    (unsigned long long)(retTicks / ticksPerMs),
	    (unsigned long long)(d1Ticks / ticksPerMs),
	    (unsigned long long)(c4Ticks / ticksPerMs),
	    (unsigned long long)(clTicks / ticksPerMs),
	    (unsigned long long)c4Ent,
	    (unsigned long long)clEnt,
	    (unsigned long long)__atomic_load_n(&gBcastIrqs, __ATOMIC_RELAXED));
	if (n < 0) n = 0;
	if ((size_t)n >= sizeof(buf)) n = (int)(sizeof(buf) - 1u);
	return SYSCTL_OUT(req, buf, (size_t)n);
}

SYSCTL_PROC(_debug, OID_AUTO, sweet_cpu_idle, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_cpu_idle_handler, "A", "MH2LM PSCI CPU C4 and Cluster D1+C4 idle telemetry");

static uint64_t
sweet_qtimer_read_cntpct(vm_offset_t frameBase)
{
	volatile const uint32_t *lo = (volatile const uint32_t *)(frameBase + 0x00u);
	volatile const uint32_t *hi = (volatile const uint32_t *)(frameBase + 0x04u);
	uint32_t hi1 = 0u, hi2 = 0u, loVal = 0u;
	for (unsigned int i = 0u; i < 8u; i++) {
		hi1 = *hi;
		loVal = *lo;
		hi2 = *hi;
		if (hi1 == hi2) {
			break;
		}
	}
	return (((uint64_t)hi1) << 32) | (uint64_t)loVal;
}

/* Read-only QTimer probe + PSCI-2b live 2 ms SPI 8 (INTID 40) broadcast self-test.
 * Only after the live interrupt fires and cleanly deasserts does PSCI-2b activate
 * timed-core C4, cpu 0 C4 (mask=0xff), and Cluster D1+C4 (0x41000014). */
static void
sweet_psci_init_qtimer_broadcast(uint32_t reqC4Mask)
{
	vm_offset_t ctlMap = ml_io_map_unmappable((vm_offset_t)kQtimerCntCtlPa, kQtimerMapSize, VM_WIMG_IO);
	if (!ctlMap) {
		IOLog("SWEET CPU QTIMER: planID=PSCI-2 phase=qtimer map=fail writes=0\n");
		return;
	}
	uint32_t tidr = *(volatile const uint32_t *)(ctlMap + 0x08u);
	uint32_t acr0 = *(volatile const uint32_t *)(ctlMap + 0x40u);
	ml_io_unmap(trunc_page(ctlMap), round_page(kQtimerMapSize + (ctlMap & PAGE_MASK)));

	uint32_t frq = 0u, ctl = 0u;
	uint64_t pct0 = 0ULL, delta = 0ULL;
	vm_offset_t f0Map = 0;
	if (tidr != 0u && (acr0 & 0x5u) == 0x5u) {
		f0Map = ml_io_map_unmappable((vm_offset_t)kQtimerFrame0Pa, kQtimerMapSize, VM_WIMG_IO);
		if (f0Map) {
			frq = *(volatile const uint32_t *)(f0Map + kQtimerOffCntfrq);
			ctl = *(volatile const uint32_t *)(f0Map + kQtimerOffCntpCtl);
			pct0 = sweet_qtimer_read_cntpct(f0Map);
			for (unsigned int spin = 0u; spin < 64u; spin++) {
				__asm__ volatile("yield" ::: "memory");
			}
			uint64_t pct1 = sweet_qtimer_read_cntpct(f0Map);
			delta = (pct1 >= pct0) ? (pct1 - pct0) : 0ULL;
		}
	}
	IOLog("SWEET CPU QTIMER: planID=PSCI-2 phase=qtimer tidr=%#x acr0=%#x frq=%u ctl=%#x pct=%#llx delta=%llu writes=0\n",
	    tidr, acr0, frq, ctl, (unsigned long long)pct0, (unsigned long long)delta);

	uint32_t reqBcast = 1u;
	(void)PE_parse_boot_argn("sweetpscic4bcast", &reqBcast, sizeof(reqBcast));
	uint32_t reqCpu0 = 1u;
	(void)PE_parse_boot_argn("sweetpscic4cpu0", &reqCpu0, sizeof(reqCpu0));
	uint32_t reqCluster = 1u;
	(void)PE_parse_boot_argn("sweetpscic4cluster", &reqCluster, sizeof(reqCluster));

	bool hwOk = (f0Map != 0 && frq == (uint32_t)kQtimerExpectedFreq && delta > 0ULL &&
	    __atomic_load_n(&gPsciC4Active, __ATOMIC_ACQUIRE) != 0u);
	if (reqBcast == 0u || !hwOk) {
		if (f0Map != 0) {
			ml_io_unmap(trunc_page(f0Map), round_page(kQtimerMapSize + (f0Map & PAGE_MASK)));
		}
		IOLog("SWEET CPU QTIMER: planID=PSCI-2b phase=bcast-init intid=%u frq=%u selftest=skip irqs=0 lat-us=0 mask=%#x cluster=0 active=0\n",
		    kQtimerBcastIntid, frq, __atomic_load_n(&gPsciC4Mask, __ATOMIC_ACQUIRE));
		return;
	}

	GenericInterruptController *gic = GenericInterruptController::controller();
	if (!gic || gic->adtPhandle() == 0u) {
		ml_io_unmap(trunc_page(f0Map), round_page(kQtimerMapSize + (f0Map & PAGE_MASK)));
		IOLog("SWEET CPU QTIMER: planID=PSCI-2b phase=bcast-init intid=%u frq=%u selftest=nogic irqs=0 lat-us=0 mask=%#x cluster=0 active=0\n",
		    kQtimerBcastIntid, frq, __atomic_load_n(&gPsciC4Mask, __ATOMIC_ACQUIRE));
		return;
	}

	IOSimpleLock *lock = IOSimpleLockAlloc();
	IOService *nub = OSTypeAlloc(IOService);
	if (!lock || !nub || !nub->init()) {
		if (lock) IOSimpleLockFree(lock);
		if (nub) nub->release();
		ml_io_unmap(trunc_page(f0Map), round_page(kQtimerMapSize + (f0Map & PAGE_MASK)));
		IOLog("SWEET CPU QTIMER: planID=PSCI-2b phase=bcast-init intid=%u frq=%u selftest=nomem irqs=0 lat-us=0 mask=%#x cluster=0 active=0\n",
		    kQtimerBcastIntid, frq, __atomic_load_n(&gPsciC4Mask, __ATOMIC_ACQUIRE));
		return;
	}

	char ctrlNameBuf[48];
	snprintf(ctrlNameBuf, sizeof(ctrlNameBuf), "IOInterruptController%08X", gic->adtPhandle());
	const OSSymbol *ctrlSym = OSSymbol::withCString(ctrlNameBuf);
	uint32_t specCells[3] = { kQtimerBcastIntid, GIC_ADT_TYPE_SPI, GIC_ADT_FLAG_LEVEL_HIGH };
	OSData *specData = OSData::withBytes(specCells, sizeof(specCells));
	OSArray *ctrlArr = OSArray::withCapacity(1);
	OSArray *specArr = OSArray::withCapacity(1);
	bool propsOk = (ctrlSym && specData && ctrlArr && specArr &&
	    ctrlArr->setObject(ctrlSym) && specArr->setObject(specData) &&
	    nub->setProperty(gIOInterruptControllersKey, ctrlArr) &&
	    nub->setProperty(gIOInterruptSpecifiersKey, specArr));
	OSSafeReleaseNULL(ctrlSym);
	OSSafeReleaseNULL(specData);
	OSSafeReleaseNULL(ctrlArr);
	OSSafeReleaseNULL(specArr);

	if (!propsOk) {
		IOSimpleLockFree(lock);
		nub->release();
		ml_io_unmap(trunc_page(f0Map), round_page(kQtimerMapSize + (f0Map & PAGE_MASK)));
		IOLog("SWEET CPU QTIMER: planID=PSCI-2b phase=bcast-init intid=%u frq=%u selftest=noprop irqs=0 lat-us=0 mask=%#x cluster=0 active=0\n",
		    kQtimerBcastIntid, frq, __atomic_load_n(&gPsciC4Mask, __ATOMIC_ACQUIRE));
		return;
	}

	for (unsigned int i = 0u; i < MAX_CPUS; i++) {
		gBcastDeadlines[i] = UINT64_MAX;
	}
	gQtimerArmed = false;
	gQtimerArmedCval = UINT64_MAX;
	__atomic_store_n(&gQtimerSelftestDone, 0u, __ATOMIC_RELEASE);
	gBcastLock = lock;
	gQtimerFrame0Base = f0Map;
	gQtimerIrqNub = nub;

	IOReturn regRc = nub->registerInterrupt(0, NULL, sweet_qtimer_bcast_irq_handler, NULL);
	IOReturn enRc = (regRc == kIOReturnSuccess) ? nub->enableInterrupt(0) : regRc;
	if (enRc != kIOReturnSuccess) {
		if (regRc == kIOReturnSuccess) {
			(void)nub->unregisterInterrupt(0);
		}
		gQtimerIrqNub = NULL;
		gQtimerFrame0Base = 0;
		gBcastLock = NULL;
		IOSimpleLockFree(lock);
		nub->release();
		ml_io_unmap(trunc_page(f0Map), round_page(kQtimerMapSize + (f0Map & PAGE_MASK)));
		IOLog("SWEET CPU QTIMER: planID=PSCI-2b phase=bcast-init intid=%u frq=%u selftest=irqerr(%#x) irqs=0 lat-us=0 mask=%#x cluster=0 active=0\n",
		    kQtimerBcastIntid, frq, (unsigned int)enRc, __atomic_load_n(&gPsciC4Mask, __ATOMIC_ACQUIRE));
		return;
	}

	/* Live 2 ms hardware self-test: prove QTimer CNTP_CVAL -> GIC SPI 8 -> ISR -> clean disarm. */
	IOInterruptState istate = IOSimpleLockLockDisableInterrupt(gBcastLock);
	uint64_t tStart = sweet_qtimer_read_cntpct(gQtimerFrame0Base);
	uint64_t tTarget = tStart + kQtimerSelftestTicks;
	sweet_qtimer_program_locked(tTarget);
	IOSimpleLockUnlockEnableInterrupt(gBcastLock, istate);

	for (unsigned int waitMs = 0u; waitMs < 50u; waitMs++) {
		if (__atomic_load_n(&gQtimerSelftestDone, __ATOMIC_ACQUIRE) != 0u) {
			break;
		}
		IOSleep(1);
	}

	uint64_t irqs = __atomic_load_n(&gBcastIrqs, __ATOMIC_ACQUIRE);
	if (__atomic_load_n(&gQtimerSelftestDone, __ATOMIC_ACQUIRE) != 0u && irqs >= 1ULL) {
		uint64_t tIrq = __atomic_load_n(&gQtimerSelftestIrqTicks, __ATOMIC_RELAXED);
		uint64_t latTicks = (tIrq > tTarget) ? (tIrq - tTarget) : 0ULL;
		uint64_t latUs = (latTicks * 1000000ULL) / kQtimerExpectedFreq;
		uint32_t newMask = __atomic_load_n(&gPsciC4Mask, __ATOMIC_ACQUIRE);
		if (reqCpu0 != 0u && (reqC4Mask & 1u) != 0u) {
			newMask |= 1u;
		}
		__atomic_store_n(&gPsciC4Mask, newMask, __ATOMIC_RELEASE);
		uint32_t clusterEn = (reqCluster != 0u) ? 1u : 0u;
		__atomic_store_n(&gPsciC4ClusterActive, clusterEn, __ATOMIC_RELEASE);
		__atomic_store_n(&gQtimerBcastActive, 1u, __ATOMIC_RELEASE);
		IOLog("SWEET CPU QTIMER: planID=PSCI-2b phase=bcast-init intid=%u frq=%u selftest=ok irqs=%llu lat-us=%llu mask=%#x cluster=%u active=1\n",
		    kQtimerBcastIntid, frq, (unsigned long long)irqs, (unsigned long long)latUs, newMask, clusterEn);
	} else {
		IOInterruptState fstate = IOSimpleLockLockDisableInterrupt(gBcastLock);
		sweet_qtimer_disarm_locked();
		IOSimpleLockUnlockEnableInterrupt(gBcastLock, fstate);
		(void)nub->disableInterrupt(0);
		(void)nub->unregisterInterrupt(0);
		gQtimerIrqNub = NULL;
		gQtimerFrame0Base = 0;
		gBcastLock = NULL;
		IOSimpleLockFree(lock);
		nub->release();
		ml_io_unmap(trunc_page(f0Map), round_page(kQtimerMapSize + (f0Map & PAGE_MASK)));
		IOLog("SWEET CPU QTIMER: planID=PSCI-2b phase=bcast-init intid=%u frq=%u selftest=fail irqs=%llu lat-us=0 mask=%#x cluster=0 active=0\n",
		    kQtimerBcastIntid, frq, (unsigned long long)irqs, __atomic_load_n(&gPsciC4Mask, __ATOMIC_ACQUIRE));
	}
}

static void
sweet_psci_stats_callback(thread_call_param_t p0, thread_call_param_t p1 __unused)
{
	sweet_cpu_psci_log_stats((const char *)p0);
}

/* PSCI-0: strictly read-only SMCCC PSCI capability discovery (0 state transitions),
 * followed by PSCI-1/PSCI-1b retention-only CPU_SUSPEND idle activation. */
static void
sweet_psci_probe_capabilities(void)
{
	constexpr uint64_t kPsciVersion       = 0x84000000ULL;
	constexpr uint64_t kPsciFeatures      = 0x8400000AULL;
	constexpr uint64_t kPsciCpuOff        = 0x84000002ULL;
	constexpr uint64_t kPsciSysSuspend64  = 0xC400000EULL;
	constexpr uint64_t kPsciStatRes64     = 0xC4000010ULL;
	constexpr uint64_t kPsciStatCnt64     = 0xC4000011ULL;

	uint32_t ver = (uint32_t)sweet_psci_call(kPsciVersion, 0, 0, 0);
	uint32_t major = (ver >> 16) & 0xffffu;
	uint32_t minor = ver & 0xffffu;
	int32_t suspFeat    = -1;
	int32_t sysSuspFeat = -1;
	int32_t cpuOffFeat  = -1;
	int32_t statResFeat = -1;
	int32_t statCntFeat = -1;
	if (major >= 1u) {
		suspFeat    = sweet_psci_call(kPsciFeatures, kPsciCpuSuspend64, 0, 0);
		sysSuspFeat = sweet_psci_call(kPsciFeatures, kPsciSysSuspend64, 0, 0);
		cpuOffFeat  = sweet_psci_call(kPsciFeatures, kPsciCpuOff, 0, 0);
		statResFeat = sweet_psci_call(kPsciFeatures, kPsciStatRes64, 0, 0);
		statCntFeat = sweet_psci_call(kPsciFeatures, kPsciStatCnt64, 0, 0);
	}
	uint32_t extFmt = (suspFeat >= 0 && ((suspFeat >> 1) & 1)) ? 1u : 0u;
	uint32_t osiMod = (suspFeat >= 0 && (suspFeat & 1)) ? 1u : 0u;
	IOLog("SWEET CPU PSCI: planID=PSCI-0 ver=%u.%u (%#x) cpu-susp=%#x ext=%u osi=%u sys-susp=%#x cpu-off=%#x stat-res=%#x stat-cnt=%#x writes=0\n",
	    major, minor, ver, (uint32_t)suspFeat, extFmt, osiMod,
	    (uint32_t)sysSuspFeat, (uint32_t)cpuOffFeat,
	    (uint32_t)statResFeat, (uint32_t)statCntFeat);

	const ml_topology_info_t *topology = ml_get_topology_info();
	uint32_t ncpus = (topology && topology->num_cpus > 0u && topology->num_cpus <= MAX_CPUS)
	    ? topology->num_cpus : MAX_CPUS;
	uint32_t reqMode = 2u;
	(void)PE_parse_boot_argn("sweetpsciidle", &reqMode, sizeof(reqMode));
	uint32_t state = (major >= 1u && suspFeat >= 0 && extFmt == 1u)
	    ? sweet_psci_retention_state_for_mode(reqMode)
	    : 0u;
	__atomic_store_n(&gPsciIdleMode, reqMode, __ATOMIC_RELAXED);
	__atomic_store_n(&gPsciTargetCpus, ncpus, __ATOMIC_RELAXED);
	if (state != 0u && (state & kPsciPowerStateResetBit) == 0u) {
		__atomic_store_n(&gPsciIdleState, kPsciStateC1Retention, __ATOMIC_RELAXED);
		if (reqMode == 2u) {
			__atomic_store_n(&gPsciD1Active, 1u, __ATOMIC_RELEASE);
		}
		__atomic_store_n(&gPsciIdleActive, 1u, __ATOMIC_RELEASE);
		IOLog("SWEET CPU PSCI: planID=PSCI-1 phase=enable mode=%u state=%#x active=1\n",
		    reqMode, state);
		gPsciStatsCall15 = thread_call_allocate_with_options(
		    sweet_psci_stats_callback, (thread_call_param_t)"boot-15s",
		    THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
		if (gPsciStatsCall15) {
			uint64_t dl15 = 0ULL;
			nanoseconds_to_deadline(15ULL * NSEC_PER_SEC, &dl15);
			thread_call_enter_delayed(gPsciStatsCall15, dl15);
		}
		gPsciStatsCall60 = thread_call_allocate_with_options(
		    sweet_psci_stats_callback, (thread_call_param_t)"boot-60s",
		    THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
		if (gPsciStatsCall60) {
			uint64_t dl60 = 0ULL;
			nanoseconds_to_deadline(60ULL * NSEC_PER_SEC, &dl60);
			thread_call_enter_delayed(gPsciStatsCall60, dl60);
		}
	} else {
		__atomic_store_n(&gPsciIdleState, 0u, __ATOMIC_RELAXED);
		IOLog("SWEET CPU PSCI: planID=PSCI-1 phase=enable mode=%u state=%#x active=0\n",
		    reqMode, state);
	}

	uint32_t reqC4 = 1u;
	(void)PE_parse_boot_argn("sweetpscic4", &reqC4, sizeof(reqC4));
	uint32_t reqC4Mask = kPsciC4AllCpuMask;
	(void)PE_parse_boot_argn("sweetpscic4mask", &reqC4Mask, sizeof(reqC4Mask));
	uint32_t validCpuMask = (ncpus >= 32u) ? 0xFFFFFFFFu : ((1u << ncpus) - 1u);
	uint32_t c4Mask = reqC4Mask & validCpuMask & ~1u;
	uint64_t entryPa = (uint64_t)ml_static_vtop((vm_offset_t)&sweet_secondary_entry);
	__atomic_store_n(&gPsciC4Mode, reqC4, __ATOMIC_RELAXED);
	__atomic_store_n(&gPsciC4Mask, c4Mask, __ATOMIC_RELAXED);
	__atomic_store_n(&gPsciC4EntryPa, entryPa, __ATOMIC_RELAXED);
	uint32_t c4Enable = (__atomic_load_n(&gPsciIdleActive, __ATOMIC_ACQUIRE) != 0u &&
	    reqC4 != 0u && entryPa != 0ULL && c4Mask != 0u) ? 1u : 0u;
	__atomic_store_n(&gPsciC4Active, c4Enable, __ATOMIC_RELEASE);
	IOLog("SWEET CPU PSCI: planID=PSCI-2 phase=enable mode=%u state=%#x mask=%#x entry=%#llx active=%u\n",
	    reqC4, kPsciStateC4RailPc, c4Mask, (unsigned long long)entryPa, c4Enable);
	sweet_psci_init_qtimer_broadcast(reqC4Mask & validCpuMask);
}
#endif

class SweetCPU : public IOCPU {
	OSDeclareDefaultStructors(SweetCPU);
	const OSSymbol *cpuName = NULL;
	uint32_t initialized = 0; /* release/acquire publication after initCPU sends SGI */

public:
	static void startAll(void *arg, wait_result_t result);
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	void initCPU(bool boot) APPLE_KEXT_OVERRIDE;
	void quiesceCPU(void) APPLE_KEXT_OVERRIDE;
	kern_return_t startCPU(vm_offset_t start_paddr, vm_offset_t arg_paddr) APPLE_KEXT_OVERRIDE;
	void haltCPU(void) APPLE_KEXT_OVERRIDE;
	void signalCPU(IOCPU *target) APPLE_KEXT_OVERRIDE;
	const OSSymbol *getCPUName(void) APPLE_KEXT_OVERRIDE;

private:
	static SweetCPU *sCpus[MAX_CPUS];
	static uint32_t  sRegistered;
};

OSDefineMetaClassAndStructors(SweetCPU, IOCPU);

SweetCPU *SweetCPU::sCpus[MAX_CPUS];
uint32_t  SweetCPU::sRegistered;

bool
SweetCPU::start(IOService *provider)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	OSNumber *logical = OSDynamicCast(OSNumber, provider->getProperty("logical-cpu-id"));
	OSData *reg = OSDynamicCast(OSData, provider->getProperty("reg"));

	if (logical == NULL || reg == NULL || reg->getLength() != sizeof(uint32_t) ||
	    logical->unsigned32BitValue() >= topology->num_cpus) {
		return false;
	}
	const ml_topology_cpu_t *cpu = &topology->cpus[logical->unsigned32BitValue()];
	if (*(const uint32_t *)reg->getBytesNoCopy() != cpu->phys_id) {
		return false;
	}
	/* MPIDR Aff1 = core: 0x000-0x500 A55, 0x600/0x700 A76 */
	if (cpu->phys_id > 0x700 || (cpu->phys_id & 0xff) != 0 ||
	    topology->num_cpus > SWEET_SMP_MAX_CPUS) {
		panic("SWEET CPU: invalid topology cpu=%u mpidr=0x%x count=%u",
		    cpu->cpu_id, cpu->phys_id, topology->num_cpus);
	}
	if (!IOCPU::start(provider)) {
		return false;
	}
	cpuName = OSSymbol::withCStringNoCopy("Kryo 470");
	if (cpuName == NULL) {
		return false;
	}
	setCPUNumber(cpu->cpu_id);

	ml_processor_info_t info = {};
	info.cpu_id = reinterpret_cast<cpu_id_t>(this);
	info.phys_id = cpu->phys_id;
	info.log_id = cpu->cpu_id;
	info.cluster_id = cpu->cluster_id;
	info.cluster_type = cpu->cluster_type;
	info.l2_cache_id = cpu->l2_cache_id;
	info.l2_cache_size = cpu->l2_cache_size;
	info.l3_cache_id = cpu->l3_cache_id;
	info.l3_cache_size = cpu->l3_cache_size;
	perfmon_interrupt_handler_func pmi_handler = NULL;
	kern_return_t result = ml_processor_register(&info, &machProcessor, &ipi_handler, &pmi_handler);
	if (result != KERN_SUCCESS) {
		panic("SWEET CPU: ml_processor_register failed: %d", result);
	}
	if (pmi_handler != NULL) {
		panic("SWEET CPU: PMI routing is not implemented");
	}

	registerService();
	__atomic_store_n(&sCpus[cpu->cpu_id], this, __ATOMIC_RELEASE);
	__atomic_add_fetch(&sRegistered, 1, __ATOMIC_ACQ_REL);
	if (cpu == topology->boot_cpu) {
		thread_t thread;
		result = kernel_thread_start(&SweetCPU::startAll, NULL, &thread);
		if (result != KERN_SUCCESS) {
			panic("SWEET CPU: cannot create startup thread: %d", result);
		}
		thread_deallocate(thread);
	}
	return true;
}

/* Do not wait in a nub's start(): matching can be asynchronous or serialized. */
void
SweetCPU::startAll(void *arg __unused, wait_result_t result __unused)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint32_t requested = 1;
	PE_parse_boot_argn("cpus", &requested, sizeof(requested));
	IOLog("SWEET CPU: requested=%u selected=%u (limit=%u)\n",
	    requested, topology->num_cpus, SWEET_SMP_MAX_CPUS);

	uint64_t deadline;
	nanoseconds_to_deadline(10 * NSEC_PER_SEC, &deadline);
	while (__atomic_load_n(&sRegistered, __ATOMIC_ACQUIRE) != topology->num_cpus) {
		if (mach_absolute_time() > deadline) {
			for (unsigned int i = 0; i < topology->num_cpus; i++) {
				if (__atomic_load_n(&sCpus[i], __ATOMIC_ACQUIRE) == NULL) {
					IOLog("SWEET CPU: cpu=%u NOT registered (IOKit matching timeout)\n", i);
				}
			}
			panic("SWEET CPU: CPU registration timeout");
		}
		IOSleep(1);
	}
	/* The supplied ADT has cpu0 as the boot CPU and ascending A55 nodes. */
	if (topology->boot_cpu->cpu_id != 0 || topology->boot_cpu->phys_id != 0) {
		panic("SWEET CPU: expected boot MPIDR 0 and logical CPU 0");
	}
	for (unsigned int i = 0; i < topology->num_cpus; i++) {
		SweetCPU *cpu = __atomic_load_n(&sCpus[i], __ATOMIC_ACQUIRE);
		kern_return_t kr = processor_start(cpu->machProcessor);
		if (kr != KERN_SUCCESS) {
			panic("SWEET CPU: cpu=%u processor_start failed: %d", i, kr);
		}
		/* processor_start() is asynchronous for secondaries in this XNU. */
		nanoseconds_to_deadline(5 * NSEC_PER_SEC, &deadline);
		while (__atomic_load_n(&cpu->initialized, __ATOMIC_ACQUIRE) == 0 ||
		    !sweet_cpu_signal_is_enabled(i)) {
			if (mach_absolute_time() > deadline) {
				IOLog("SWEET CPU: cpu=%u mpidr=0x%x NOT alive after 5s\n",
				    i, topology->cpus[i].phys_id);
				panic("SWEET CPU: cpu=%u startup timeout (reset/MMU/GIC/SGI)", i);
			}
			IOSleep(1);
		}
		IOLog("SWEET CPU: cpu=%u mpidr=0x%x came alive; SGI1 OK\n",
		    i, topology->cpus[i].phys_id);
	}
	/* Publish exactly once, after every selected CPU has completed initCPU(). */
	ml_cpu_init_completed();
	__atomic_load_n(&sCpus[topology->boot_cpu->cpu_id], __ATOMIC_ACQUIRE)->cpusRunning();
	IOService::publishResource(gIOAllCPUInitializedKey, kOSBooleanTrue);
	ml_set_max_cpus(topology->max_cpu_id + 1);
	IOLog("SWEET CPU: %u/%u CPUs initialized, SGI1 verified; clusters=%u E=%u P=%u\n",
	    topology->num_cpus, topology->num_cpus,
	    topology->num_clusters,
	    topology->cluster_type_num_cpus[CLUSTER_TYPE_E],
	    topology->cluster_type_num_cpus[CLUSTER_TYPE_P]);
#if defined(ARM64_BOARD_CONFIG_MH2LM)
	gic_enable_ecore_spread();
	sweet_psci_probe_capabilities();
#endif
	thread_terminate(current_thread());
}

void
SweetCPU::free(void)
{
	OSSafeReleaseNULL(cpuName);
	IOCPU::free();
}

void
SweetCPU::initCPU(bool boot)
{
	if (!boot) {
		panic("SWEET CPU: cpu=%u resume is not implemented", getCPUNumber());
	}
	assert(cpu_number() == (int)getCPUNumber());

	ml_broadcast_cpu_event(CPU_BOOTED, getCPUNumber());

	/* Secondary startup runs at splsched: queue the self-IPI and return.
	 * startAll waits for its delivery after the startup thread unmasks IRQs.
	 * Waiting here with DAIF.I set would deadlock every secondary. */
	signalCPU(this);
	setCPUState(kIOCPUStateRunning);
	kprintf("SWEET CPU: cpu=%u entered initCPU mpidr=0x%llx EL%llu IRQs=%u\n",
	    getCPUNumber(), __builtin_arm_rsr64("MPIDR_EL1") & 0xffffULL,
	    __builtin_arm_rsr64("CurrentEL") >> 2, ml_get_interrupts_enabled());
	__atomic_store_n(&initialized, 1, __ATOMIC_RELEASE);
}

void
SweetCPU::signalCPU(IOCPU *target)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	unsigned int logical = target->getCPUNumber();
	if (logical >= topology->num_cpus) {
		panic("SWEET CPU: invalid SGI target %u", logical);
	}
	/* Use the TARGET affinity, including Aff1, never the sender's MPIDR. */
	uint64_t mpidr = topology->cpus[logical].phys_id;
	unsigned int aff0 = mpidr & 0xff;
	if (aff0 >= 16) {
		panic("SWEET CPU: SGI target requires unsupported range selector");
	}
	uint64_t sgi = (((mpidr >> 32) & 0xff) << 48) |
	    (((mpidr >> 16) & 0xff) << 32) |
	    (((mpidr >> 8) & 0xff) << 16) |
	    ((uint64_t)SWEET_IPI_SGI << 24) | (1ULL << aff0);
	__builtin_arm_dsb(DSB_ISHST);
	__builtin_arm_wsr64("ICC_SGI1R_EL1", sgi);
	__builtin_arm_isb(ISB_SY);
}

kern_return_t
SweetCPU::startCPU(vm_offset_t start_paddr, vm_offset_t arg_paddr)
{
	const ml_topology_cpu_t *cpu = &ml_get_topology_info()->cpus[getCPUNumber()];
	/* cpu_start() passes NULL,NULL: x20/x21 are set by LowResetVectorBase. */
	if (start_paddr != 0 || arg_paddr != 0 || cpu->phys_id == 0 ||
	    __atomic_load_n(&initialized, __ATOMIC_ACQUIRE) != 0) {
		panic("SWEET CPU: cpu=%u unsupported restart", getCPUNumber());
	}
	vm_offset_t entry = ml_static_vtop((vm_offset_t)&sweet_secondary_entry);
	IOLog("SWEET CPU: cpu=%u CPU_ON target=0x%x entry_pa=0x%llx context=%u\n",
	    getCPUNumber(), cpu->phys_id, (uint64_t)entry, getCPUNumber());
	__builtin_arm_dsb(DSB_SY);
	int32_t rc = sweet_psci_cpu_on(cpu->phys_id, entry, getCPUNumber());
	IOLog("SWEET CPU: cpu=%u PSCI CPU_ON rc=%d\n", getCPUNumber(), rc);
	/* cpu_start() discards PE_cpu_start's return; do not silently carry on. */
	if (rc != 0) {
		panic("SWEET CPU: cpu=%u NOT alive: PSCI CPU_ON rc=%d", getCPUNumber(), rc);
	}
	return KERN_SUCCESS;
}

void
SweetCPU::quiesceCPU(void)
{
	panic("SWEET CPU: CPU quiesce is not implemented");
}

void
SweetCPU::haltCPU(void)
{
	panic("SWEET CPU: CPU halt/suspend is not implemented");
}

const OSSymbol *
SweetCPU::getCPUName(void)
{
	return cpuName;
}
#endif /* SWEET */
