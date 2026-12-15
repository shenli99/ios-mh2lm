/*
 * Qualcomm SM8150 TrustZone SCM (Secure Channel Manager) IOService (H0).
 *
 * ADT-matched singleton (/arm-io/qcom-scm, "qcom,sm8150-scm"):
 *   - ARM SMCCC Qualcomm SiP SMC64 calling convention (0x42000000 STD,
 *     0xC2000000 FAST probe), x6 session retry on SCM_INTERRUPTED (1),
 *     backoff retry on SCM_V2_EBUSY (-12), and 4 KiB contiguous DMA buffer
 *     with FlushPoC_DcacheRegion + dsb sy for >4 indirect arguments.
 *   - Production API for Track P (IOQcomPIL) & memory protection:
 *       isCallAvailable, pasIsSupported, pasInitImage, pasMemSetup,
 *       pasAuthAndReset, pasShutdown, pasMssReset, assignMem.
 *   - Strictly read-only probe at start() (zero TZ state mutation).
 */
#ifndef IOQCOM_SCM_H
#define IOQCOM_SCM_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <mach/vm_param.h>

enum : uint32_t {
	kIOQcomScmAbiVersion         = 1u,

	/* ARM SMCCC Qualcomm SiP prefixes. */
	kIOQcomScmSmc64StdPrefix     = 0x42000000u,
	kIOQcomScmSmc64FastPrefix    = 0xc2000000u,
	kIOQcomScmSmc32StdPrefix     = 0x02000000u,
	kIOQcomScmOwnerSipShift      = 24u,
	kIOQcomScmOwnerSip           = 2u,

	/* Argument types (2 bits per arg, starting at bit 4). */
	kIOQcomScmArgVal             = 0u,
	kIOQcomScmArgRo              = 1u,
	kIOQcomScmArgRw              = 2u,
	kIOQcomScmArgBufVal          = 3u,

	/* Limits matching Qualcomm SCM v2 / Linux qcom_scm-64.c / LG SM8150 scm.c.
	 * Note: QCOM_SCM_INTERRUPTED (1) MUST always be resumed with session a6
	 * until TZ completes (never aborted mid-session). */
	kIOQcomScmMaxArgs            = 10u,
	kIOQcomScmRegArgs            = 4u,
	kIOQcomScmExtArgs            = 7u,
	kIOQcomScmFirstExtArg        = 3u,
	kIOQcomScmEbusyMaxRetry      = 67u,
	kIOQcomScmEbusyWaitMs        = 30u,

	/* Service & Command IDs (verified against LG SM8150 qcom_scm.h). */
	kIOQcomScmSvcBoot            = 0x01u,
	kIOQcomScmCmdSetRemoteState  = 0x0au,

	kIOQcomScmSvcPil             = 0x02u,
	kIOQcomScmCmdPasInitImage    = 0x01u,
	kIOQcomScmCmdPasMemSetup     = 0x02u,
	kIOQcomScmCmdPasAuthAndReset = 0x05u,
	kIOQcomScmCmdPasShutdown     = 0x06u,
	kIOQcomScmCmdPasIsSupported  = 0x07u,
	kIOQcomScmCmdPasMssReset     = 0x0au,

	kIOQcomScmSvcInfo            = 0x06u,
	kIOQcomScmCmdIsCallAvail     = 0x01u,

	kIOQcomScmSvcMp              = 0x0cu,
	kIOQcomScmCmdRestoreSecCfg   = 0x02u,
	kIOQcomScmCmdAssignMem       = 0x16u,

	/* Standard SM8150 PAS peripheral IDs. */
	kIOQcomPasAdsp               = 1u,
	kIOQcomPasMpss               = 4u,
	kIOQcomPasVenus              = 9u,
	kIOQcomPasSlpi               = 12u,
	kIOQcomPasZap                = 13u,
	kIOQcomPasIpa                = 15u,
	kIOQcomPasCdsp               = 18u,

	/* Qualcomm VMIDs & permissions for assignMem(). */
	kIOQcomVmHlos                = 3u,
	kIOQcomVmMssMsa              = 15u,
	kIOQcomVmWlan                = 24u,  /* QCOM_SCM_VMID_WLAN (0x18) */
	kIOQcomVmWlanCe              = 25u,  /* QCOM_SCM_VMID_WLAN_CE (0x19) */
	kIOQcomPermExec              = 0x1u,
	kIOQcomPermWrite             = 0x2u,
	kIOQcomPermRead              = 0x4u,
	kIOQcomPermRw                = (kIOQcomPermRead | kIOQcomPermWrite),
	kIOQcomPermRwx               = (kIOQcomPermRead | kIOQcomPermWrite | kIOQcomPermExec),
};

enum : int64_t {
	kIOQcomScmInterrupted        = 1,
	kIOQcomScmOk                 = 0,
	kIOQcomScmErrGeneric         = -1,
	kIOQcomScmErrInvalArg        = -2,
	kIOQcomScmErrInvalAddr       = -3,
	kIOQcomScmErrOpNotSupp       = -4,
	kIOQcomScmErrNoMem           = -5,
	kIOQcomScmErrV2Ebusy         = -12,
};

struct IOQcomScmDesc {
	uint32_t arginfo;
	uint64_t args[kIOQcomScmMaxArgs];
};

struct IOQcomScmRes {
	uint64_t a0;
	uint64_t a1;
	uint64_t a2;
	uint64_t a3;
};

struct IOQcomScmVmPerm {
	uint32_t vmid;
	uint32_t perm;
};

struct IOQcomScmSnapshot {
	bool     ready;
	bool     smc64;
	uint32_t availMask;
	uint32_t pasMask;
	uint64_t callCount;
	uint64_t interruptedCount;
	uint64_t ebusyCount;
	uint64_t indirectCount;
	uint64_t errorCount;
};

static inline uint32_t
IOQcomScmMakeArgInfo(uint32_t nargs,
    uint32_t t0 = 0u, uint32_t t1 = 0u, uint32_t t2 = 0u, uint32_t t3 = 0u,
    uint32_t t4 = 0u, uint32_t t5 = 0u, uint32_t t6 = 0u, uint32_t t7 = 0u,
    uint32_t t8 = 0u, uint32_t t9 = 0u)
{
	return (nargs & 0xfu) |
	       ((t0 & 0x3u) << 4)  | ((t1 & 0x3u) << 6)  |
	       ((t2 & 0x3u) << 8)  | ((t3 & 0x3u) << 10) |
	       ((t4 & 0x3u) << 12) | ((t5 & 0x3u) << 14) |
	       ((t6 & 0x3u) << 16) | ((t7 & 0x3u) << 18) |
	       ((t8 & 0x3u) << 20) | ((t9 & 0x3u) << 22);
}

class IONotifier;
class IOQcomSCM;

typedef bool (*IOQcomScmReadyCallback)(void *ctx, IOQcomSCM *ctrl);

template <typename T>
struct IOQcomSingletonSlot;

class IOQcomSCM : public IOService {
	OSDeclareDefaultStructors(IOQcomSCM);

public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	static IOQcomSCM  *copyController(void);
	static IONotifier *watchController(IOQcomScmReadyCallback cb, void *ctx);
	static IOQcomSCM  *waitForController(uint64_t timeoutNs = 5000000000ULL);

	IOReturn call(uint32_t svcId, uint32_t cmdId, const IOQcomScmDesc *desc,
	    IOQcomScmRes *resOut);

	IOReturn isCallAvailable(uint32_t svcId, uint32_t cmdId, bool *availOut);
	IOReturn pasIsSupported(uint32_t pasId, bool *supportedOut);
	IOReturn pasInitImage(uint32_t pasId, uint64_t metadataPhys);
	IOReturn pasMemSetup(uint32_t pasId, uint64_t addr, uint64_t size);
	IOReturn pasAuthAndReset(uint32_t pasId);
	IOReturn pasShutdown(uint32_t pasId);
	IOReturn pasMssReset(bool reset);
	IOReturn assignMem(uint64_t memPhys, uint64_t memSize, uint32_t srcVmMask,
	    const IOQcomScmVmPerm *dstVms, uint32_t dstCount);
	IOReturn copySnapshot(IOQcomScmSnapshot *out);

private:
	IOLock                    *fLock;
	IOLock                    *fAssignLock;
	IOService                 *fProvider;
	IOBufferMemoryDescriptor  *fDmaMem;
	vm_offset_t                fDmaVa;
	uint64_t                   fDmaPa;

	bool                       fReady;
	bool                       fStopping;
	bool                       fSuperStarted;
	bool                       fSmc64;
	uint32_t                   fAvailMask;
	uint32_t                   fPasMask;
	uint64_t                   fCallCount;
	uint64_t                   fInterruptedCount;
	uint64_t                   fEbusyCount;
	uint64_t                   fIndirectCount;
	uint64_t                   fErrorCount;

	static void rawSmc(uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3,
	    uint64_t x4, uint64_t x5, uint64_t x6, IOQcomScmRes *resOut, uint64_t *a6Out);
	static IOReturn remapScmError(int64_t scmErr);
	bool     probeConventionLocked(void);
	void     runReadOnlyBootProbe(void);
	void     shutdown(void);
	void     releaseResources(void);

	static IOQcomSingletonSlot<IOQcomSCM> sSlot;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_SCM_H */
