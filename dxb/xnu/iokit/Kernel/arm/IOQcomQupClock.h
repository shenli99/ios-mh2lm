/*
 * Qualcomm SM8150 QUPv3_2 GCC clock controller (Q1) + clocked Q0b/G0b probe.
 *
 * Single MMIO owner of disjoint QUPv3_2 GCC windows:
 *   - 0x0011e000 (4K): GCC_QUPV3_WRAP_2_M_AHB_CBCR (0x004), S_AHB_CBCR (0x008),
 *                      WRAP2_S0_CBCR (0x144), S0_CMD_RCGR (0x148), S0_CFG_RCGR (0x14c)
 *   - 0x00152000 (4K): GCC_APCS_CLOCK_BRANCH_ENA_VOTE_2 (0x014)
 *
 * Strictly disjoint from IOQcomGCC's C2/C5 windows (0x10b000/0x133000/0x143000/
 * 0x162000/0x14d000). 0 MMIO writes at start(); attached to gIOPowerPlane under
 * IOPMrootDomain.
 */
#ifndef IOQCOM_QUP_CLOCK_H
#define IOQCOM_QUP_CLOCK_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Board publication (late IOService nub attached to IOPlatformExpert, 0 writes). */
int sweet_qup2_clock_start(void);

/* Controlled Q1 enable -> Q0b/G0b read-only SE17 & HLOS GPII 1 probe -> Q1 disable. */
int sweet_qup2_probe_clocked(void);

#ifdef __cplusplus
}

#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>

enum : uint32_t {
	kIOQcomQup2GccClkPa    = 0x0011e000u,
	kIOQcomQup2GccVotePa   = 0x00152000u,
	kIOQcomQup2PageSize    = 0x00001000u,

	/* Offsets inside 0x0011e000 (vendor gcc-sm8150.c) */
	kIOQcomQup2OffMAhbCbcr = 0x0004u,
	kIOQcomQup2OffSAhbCbcr = 0x0008u,
	kIOQcomQup2OffS0Cbcr   = 0x0144u,
	kIOQcomQup2OffS0CmdRcg = 0x0148u,
	kIOQcomQup2OffS0CfgRcg = 0x014cu,

	/* Offset inside 0x00152000 */
	kIOQcomQup2OffVote2    = 0x0014u,

	/* Vote bits in GCC_APCS_CLOCK_BRANCH_ENA_VOTE_2 (0x52014) */
	kIOQcomQup2ClkSAhb     = (1u << 1), /* gcc_qupv3_wrap_2_s_ahb_clk (hwcg_bit=1) */
	kIOQcomQup2ClkMAhb     = (1u << 2), /* gcc_qupv3_wrap_2_m_ahb_clk */
	kIOQcomQup2ClkS0       = (1u << 4), /* gcc_qupv3_wrap2_s0_clk (SE17) */
	kIOQcomQup2ClkAhbMask  = (kIOQcomQup2ClkSAhb | kIOQcomQup2ClkMAhb),
	kIOQcomQup2ClkAllMask  = (kIOQcomQup2ClkSAhb | kIOQcomQup2ClkMAhb | kIOQcomQup2ClkS0),

	/* CBCR fields (vendor clk-branch.c) */
	kIOQcomQup2CbcrClkOff  = 0x80000000u,
	kIOQcomQup2CbcrFsmMask = 0x70000000u,
	kIOQcomQup2CbcrFsmOn   = 0x20000000u,
	kIOQcomQup2CbcrHwCtl   = 0x00000002u,

	/* Vendor clk_branch_wait() budgets for BRANCH_HALT_VOTED */
	kIOQcomQup2PollTries   = 500u,
	kIOQcomQup2ReadbackTry = 200u,
	kIOQcomQup2SettleUs    = 10u,

	/* Q0b / G0b read-only target physical windows (HLOS GPII 1 only) */
	kIOQcomQup2WrapPa      = 0x00cc0000u,
	kIOQcomQup2Se17Pa      = 0x00c80000u,
	kIOQcomQup2Gpii1Pa     = 0x00c24000u, /* 0x00c00000 + 0x20000 + 0x4000*1 */
	kIOQcomQup2GpiiSize    = 0x00004000u,
};

enum IOQcomQupClkPmAttachState : uint32_t {
	kIOQcomQupClkPmDetached = 0u,
	kIOQcomQupClkPmDeferred = 1u,
	kIOQcomQupClkPmAttached = 2u,
	kIOQcomQupClkPmStopped  = 3u,
	kIOQcomQupClkPmFailed   = 4u,
};

struct IOQcomQup2ClkSnapshot {
	uint32_t mAhbCbcr;
	uint32_t sAhbCbcr;
	uint32_t s0Cbcr;
	uint32_t s0CmdRcgr;
	uint32_t s0CfgRcgr;
	uint32_t vote2;
	uint32_t activeVoteMask;
	uint32_t writeCount;
	uint32_t refMAhb;
	uint32_t refSAhb;
	uint32_t refS0;
	bool     ready;
};

struct IOQcomQup2ProbeResult {
	bool     ahbAcquired;
	bool     s0Acquired;
	bool     se17Read;
	bool     gsiRead;
	bool     restoredClean;
	uint32_t wrapVer;
	uint32_t seStatus;
	uint32_t seMclk;
	uint32_t seFwRev;
	uint32_t seProto;
	uint32_t seDmaEn;
	uint32_t seHwp0;
	uint32_t seHwp1;
	uint32_t gpiiCh0;
	uint32_t gpiiCh1;
	uint32_t gpiiEv0;
	uint32_t gpiiIrq;
	uint32_t gpiiMsk;
	uint32_t gpiiGlob;
	uint32_t gpiiErr;
	uint32_t voteAfter;
};

struct IOQcomQupClkPowerPlaneState {
	uint32_t attachState;
	uint32_t powerStates;
	uint32_t currentState;
	uint32_t onCallbacks;
	uint32_t refusedTransitions;
	IOReturn lastRefusal;
	bool     pmInitialized;
	bool     joinedTree;
	bool     registeredDriver;
	bool     registryConnected;
	bool     offSupported;
	char     parentName[32];
};

class IONotifier;

class IOQcomQupClock : public IOService {
	OSDeclareDefaultStructors(IOQcomQupClock);

public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;

	/* Retained singleton accessor & unified event-driven readiness waits. */
	static IOQcomQupClock *copyController(void);
	static IONotifier     *watchController(bool (*cb)(void *ctx, IOQcomQupClock *ctrl), void *ctx);
	static IOQcomQupClock *waitForController(uint64_t timeoutNs = 5000000000ULL);

	/* Refcounted single-writer QUPv3_2 clock control (0x52014). */
	IOReturn acquireClocks(uint32_t mask, const char *owner, IOQcomQup2ClkSnapshot *out = NULL);
	IOReturn releaseClocks(uint32_t mask, const char *owner, IOQcomQup2ClkSnapshot *out = NULL);
	IOReturn copySnapshot(IOQcomQup2ClkSnapshot *out);

	/* Controlled Q1 enable -> Q0b/G0b read-only SE17 & GPII 1 probe -> Q1 disable. */
	IOReturn runClockedSe17GpiiProbe(IOQcomQup2ProbeResult *out = NULL);

	IOReturn copyPowerPlaneState(IOQcomQupClkPowerPlaneState *out);
	IOReturn requestPowerPlaneTransition(unsigned long targetState, IOQcomQupClkPowerPlaneState *out);

private:
	vm_offset_t  fClkBase;
	vm_offset_t  fVoteBase;
	IOLock       *fLock;
	IOLock       *fPmLock;
	IOService    *fPmProvider;
	uint32_t     fRefMAhb;
	uint32_t     fRefSAhb;
	uint32_t     fRefS0;
	uint32_t     fActiveVoteMask;
	uint32_t     fWriteCount;
	uint32_t     fPmAttachState;
	uint32_t     fPmCurrentState;
	uint32_t     fPmOnCallbacks;
	uint32_t     fPmRefusedTransitions;
	IOReturn     fPmLastRefusal;
	bool         fReady;
	bool         fStopping;
	bool         fSuperStarted;
	bool         fPmInitialized;
	bool         fPmJoined;
	bool         fPmRegistered;
	bool         fPmStopping;

	uint32_t readClk(uint32_t off) const;
	uint32_t readVote(uint32_t off) const;
	void     writeVote(uint32_t off, uint32_t val);
	IOReturn enableOneBitLocked(uint32_t bit);
	IOReturn disableOneBitLocked(uint32_t bit);
	void     fillSnapshotLocked(IOQcomQup2ClkSnapshot *out) const;
	void     shutdown(void);
	void     releaseResources(void);
	bool     attachPowerPlane(IOService *provider);
	bool     retryPowerPlaneAttach(void);
	void     detachPowerPlane(void);
	bool     probePowerParent(char *nameBuf, unsigned nameSize) const;
	void     fillPowerPlaneState(IOQcomQupClkPowerPlaneState *out) const;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_QUP_CLOCK_H */
