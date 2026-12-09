/*
 * A55 SMP bring-up for sweet using XNU's legacy IOCPU interface and PSCI.
 * The architected timer and SGI1 already enter through pe_fiq/sleh_irq.
 * CPU_OFF, suspend and the A76 cores still require separate platform work.
 */
#include <pexpert/arm64/board_config.h>

#if defined(SWEET)
#include <IOKit/IOCPU.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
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

extern "C" void sweet_secondary_entry(void);
extern "C" boolean_t sweet_cpu_signal_is_enabled(unsigned int cpu);
#if defined(ARM64_BOARD_CONFIG_MH2LM)
extern "C" boolean_t sweet_cpu_c4_timer_clear(void);
extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern "C" void ml_io_unmap(vm_offset_t addr, vm_size_t size);
#endif

class SweetCPU;
static SweetCPU *sweet_cpus[MAX_CPUS];
static uint32_t sweet_cpus_registered;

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
/* PSCI-1/1b retention + PSCI-2a C4 rail-pc CPU power-collapse idle path. */
constexpr uint64_t kPsciCpuSuspend64       = 0xC4000001ULL;
constexpr uint32_t kPsciStateC1Retention   = 0x00000001u;
constexpr uint32_t kPsciStateD1Retention   = 0x01000011u;
constexpr uint32_t kPsciStateC4RailPc      = 0x40000004u;
constexpr uint32_t kPsciPowerStateResetBit = 1u << 30;
constexpr uint32_t kPsciC4DefaultMask      = 0xFEu; /* non-boot CPUs 1..7 only */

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
	uint64_t c4EnterTicks;
	uint32_t c4InFlight;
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
static thread_call_t gPsciStatsCall15;
static thread_call_t gPsciStatsCall60;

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
	if (cpu == 0u || cpu >= MAX_CPUS) {
		return false;
	}
	uint32_t mask = __atomic_load_n(&gPsciC4Mask, __ATOMIC_RELAXED) & ~1u;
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
	if (__atomic_exchange_n(&st.c4InFlight, 0u, __ATOMIC_ACQ_REL) == 0u) {
		return;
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

	/* PSCI-2a: safe CPU-only C4 rail-pc (0x40000004) on non-boot CPUs with zero
	 * pending local timer deadlines; warm resume returns via sweet_secondary_entry
	 * -> resume_idle_cpu -> arm_init_idle_cpu -> sweet_cpu_psci_resume_from_reset. */
	bool tryC4 = sweet_psci_c4_eligible(cpu, sweet_cpu_c4_timer_clear() != FALSE);
	if (tryC4) {
		uint64_t entryPa = __atomic_load_n(&gPsciC4EntryPa, __ATOMIC_RELAXED);
		SweetPsciCpuStats &st = gPsciCpuStats[cpu];
		uint64_t t0 = __builtin_arm_rsr64("CNTVCT_EL0");
		__atomic_store_n(&st.c4EnterTicks, t0, __ATOMIC_RELAXED);
		__atomic_store_n(&st.c4InFlight, 1u, __ATOMIC_RELEASE);
		__builtin_arm_dsb(DSB_SY);
		int32_t rc = sweet_psci_call(kPsciCpuSuspend64, kPsciStateC4RailPc, entryPa, (uint64_t)cpu);
		/* Returned directly without CPU reset: either early wakeup (rc == 0) or error. */
		__atomic_store_n(&st.c4InFlight, 0u, __ATOMIC_RELEASE);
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
			return;
		}
		__atomic_add_fetch(&st.c4Entries, 1ULL, __ATOMIC_RELAXED);
		if (rc == kPsciRetDenied) {
			__atomic_add_fetch(&st.c4Denied, 1ULL, __ATOMIC_RELAXED);
		} else {
			__atomic_add_fetch(&st.c4Errs, 1ULL, __ATOMIC_RELAXED);
			__atomic_store_n(&gPsciC4LastErr, rc, __ATOMIC_RELAXED);
			__atomic_store_n(&gPsciC4Fallback, 1u, __ATOMIC_RELEASE);
			__atomic_store_n(&gPsciC4Active, 0u, __ATOMIC_RELEASE);
		}
	}

	uint32_t target = __atomic_load_n(&gPsciTargetCpus, __ATOMIC_RELAXED);
	bool tryD1 = (!tryC4 && __atomic_load_n(&gPsciD1Active, __ATOMIC_ACQUIRE) != 0u &&
	    target != 0u && nowIdle >= target);
	uint32_t state = tryD1 ? kPsciStateD1Retention : baseState;
	if ((state & kPsciPowerStateResetBit) != 0u) {
		__atomic_sub_fetch(&gPsciIdleCount, 1u, __ATOMIC_RELEASE);
		__builtin_arm_wfi();
		return;
	}
	uint64_t t0 = __builtin_arm_rsr64("CNTVCT_EL0");
	int32_t rc = sweet_psci_call(kPsciCpuSuspend64, state, 0ULL, 0ULL);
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
		if (e > 0ULL) {
			usedCpus++;
		}
		if (c4e > 0ULL) {
			c4Cpus++;
		}
	}
	uint64_t freq = __builtin_arm_rsr64("CNTFRQ_EL0");
	uint64_t ticksPerMs = (freq >= 1000ULL) ? (freq / 1000ULL) : 0ULL;
	uint64_t resMs = ticksPerMs ? (ticks / ticksPerMs) : 0ULL;
	uint64_t d1Ms = ticksPerMs ? (d1Ticks / ticksPerMs) : 0ULL;
	uint64_t c4Ms = ticksPerMs ? (c4Ticks / ticksPerMs) : 0ULL;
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
	    __atomic_load_n(&gPsciC4Mask, __ATOMIC_RELAXED));
}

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

/* Strictly 0-write read-only probe of SM8150 always-on MMIO QTimer (0x17c20000 / 0x17c21000)
 * to collect real-silicon ground truth for future PSCI-2b broadcast timer support. */
static void
sweet_psci_probe_qtimer_ro(void)
{
	constexpr uint64_t kQtimerCntCtlPa = 0x17c20000ULL;
	constexpr uint64_t kQtimerFrame0Pa = 0x17c21000ULL;
	constexpr uint32_t kQtimerMapSize  = 0x1000u;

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
	if (tidr != 0u && (acr0 & 0x5u) != 0u) {
		vm_offset_t f0Map = ml_io_map_unmappable((vm_offset_t)kQtimerFrame0Pa, kQtimerMapSize, VM_WIMG_IO);
		if (f0Map) {
			frq = *(volatile const uint32_t *)(f0Map + 0x10u);
			ctl = *(volatile const uint32_t *)(f0Map + 0x2cu);
			pct0 = sweet_qtimer_read_cntpct(f0Map);
			for (unsigned int spin = 0u; spin < 64u; spin++) {
				__asm__ volatile("yield" ::: "memory");
			}
			uint64_t pct1 = sweet_qtimer_read_cntpct(f0Map);
			delta = (pct1 >= pct0) ? (pct1 - pct0) : 0ULL;
			ml_io_unmap(trunc_page(f0Map), round_page(kQtimerMapSize + (f0Map & PAGE_MASK)));
		}
	}
	IOLog("SWEET CPU QTIMER: planID=PSCI-2 phase=qtimer tidr=%#x acr0=%#x frq=%u ctl=%#x pct=%#llx delta=%llu writes=0\n",
	    tidr, acr0, frq, ctl, (unsigned long long)pct0, (unsigned long long)delta);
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
	uint32_t reqC4Mask = kPsciC4DefaultMask;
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
	sweet_psci_probe_qtimer_ro();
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
};

OSDefineMetaClassAndStructors(SweetCPU, IOCPU);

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
	__atomic_store_n(&sweet_cpus[cpu->cpu_id], this, __ATOMIC_RELEASE);
	__atomic_add_fetch(&sweet_cpus_registered, 1, __ATOMIC_ACQ_REL);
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
	while (__atomic_load_n(&sweet_cpus_registered, __ATOMIC_ACQUIRE) != topology->num_cpus) {
		if (mach_absolute_time() > deadline) {
			for (unsigned int i = 0; i < topology->num_cpus; i++) {
				if (__atomic_load_n(&sweet_cpus[i], __ATOMIC_ACQUIRE) == NULL) {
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
		SweetCPU *cpu = __atomic_load_n(&sweet_cpus[i], __ATOMIC_ACQUIRE);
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
	__atomic_load_n(&sweet_cpus[topology->boot_cpu->cpu_id], __ATOMIC_ACQUIRE)->cpusRunning();
	IOService::publishResource(gIOAllCPUInitializedKey, kOSBooleanTrue);
	ml_set_max_cpus(topology->max_cpu_id + 1);
	IOLog("SWEET CPU: %u/%u CPUs initialized, SGI1 verified\n",
	    topology->num_cpus, topology->num_cpus);
#if defined(ARM64_BOARD_CONFIG_MH2LM)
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
