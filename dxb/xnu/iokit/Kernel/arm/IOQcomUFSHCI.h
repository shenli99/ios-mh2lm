/*
 * Qualcomm SM8150 UFSHCI 2.1 lightweight IOService controller shell (L2-4a).
 *
 * Strictly 0 MMIO writes in this module: matches /arm-io/ufshci
 * ("qcom,sm8150-ufshci"), snapshots UFSHCI 2.1 CAP / VER / AHIT / HCS / HCE
 * (including AH8 Auto-Hibernate8 capability bit 28 and idle timer value) to
 * establish real-silicon truth for L2-4b without disturbing sweet_ufs.c rootfs
 * block I/O, and attaches to gIOPowerPlane (2 states, refuses unsolicited OFF).
 */
#ifndef IOQCOM_UFSHCI_H
#define IOQCOM_UFSHCI_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

int  sweet_ufshci_is_active(void);
int  sweet_ufshci_enable_ah8(void);
void sweet_ufshci_disable_ah8(const char *reason);
void sweet_ufshci_observe_is(uint32_t is_val);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <mach/vm_param.h>

enum : uint32_t {
	kIOQcomUfshciAbiVersion   = 1u,
	kIOQcomUfshciMinRegSize   = 0x3000u,

	/* Standard UFSHCI 2.1 read-only capability & status registers. */
	kIOQcomUfshciRegCap       = 0x00u,
	kIOQcomUfshciRegVer       = 0x08u,
	kIOQcomUfshciRegHcddid    = 0x10u,
	kIOQcomUfshciRegHcpmid    = 0x14u,
	kIOQcomUfshciRegAhit      = 0x18u,
	kIOQcomUfshciRegIs        = 0x20u,
	kIOQcomUfshciRegIe        = 0x24u,
	kIOQcomUfshciRegHcs       = 0x30u,
	kIOQcomUfshciRegHce       = 0x34u,
	kIOQcomUfshciRegUtrldbr   = 0x58u,
	kIOQcomUfshciRegUtmrldbr  = 0x78u,

	/* IS (Interrupt Status 0x20) Hibern8 transition bits. */
	kIOQcomUfshciIsUhesBit    = (1u << 5),   /* UIC Hibernate Enter Status */
	kIOQcomUfshciIsUhxsBit    = (1u << 6),   /* UIC Hibernate Exit Status */

	/* L2-4b AH8 policy bounds (UFSHCI 2.1/3.0 scale=3 => 1 ms ticks). */
	kIOQcomUfshciAhitScale1Ms = 3u,
	kIOQcomUfshciAh8DefaultMs = 150u,
	kIOQcomUfshciAh8MinMs     = 10u,
	kIOQcomUfshciAh8MaxMs     = 1000u,
	kIOQcomUfshciMinAh8Ver    = 0x210u,

	/* CAP bitfields (UFSHCI 2.1/3.0 spec). */
	kIOQcomUfshciCapNutrsMask = 0x1fu,
	kIOQcomUfshciCapNutmrsSh  = 16u,
	kIOQcomUfshciCapNutmrsMsk = 0x7u,
	kIOQcomUfshciCapAh8Bit    = (1u << 23),  /* AUTOH8: Auto-Hibernate8 Support */
	kIOQcomUfshciCap64AsBit   = (1u << 24),
	kIOQcomUfshciCapOodBit    = (1u << 25),
	kIOQcomUfshciCapUicDmeBit = (1u << 26),
	kIOQcomUfshciCapCryptoBit = (1u << 28),  /* CS: Crypto Support */

	/* AHIT bitfields (Auto-Hibernate Idle Timer). */
	kIOQcomUfshciAhitValMask  = 0x3ffu,
	kIOQcomUfshciAhitScaleSh  = 10u,
	kIOQcomUfshciAhitScaleMsk = 0x7u,

	/* HCS bitfields. */
	kIOQcomUfshciHcsDpBit     = (1u << 0),
	kIOQcomUfshciHcsUtrlRdy   = (1u << 1),
	kIOQcomUfshciHcsUtmrlRdy  = (1u << 2),
	kIOQcomUfshciHcsUcRdy     = (1u << 3),
	kIOQcomUfshciHcsUpmcrsSh  = 8u,
	kIOQcomUfshciHcsUpmcrsMsk = 0x7u,

	/* HCE bitfield. */
	kIOQcomUfshciHceEnableBit = (1u << 0),
};

enum IOQcomUfshciPmAttachState : uint32_t {
	kIOQcomUfshciPmDetached = 0u,
	kIOQcomUfshciPmDeferred = 1u,
	kIOQcomUfshciPmAttached = 2u,
	kIOQcomUfshciPmStopped  = 3u,
	kIOQcomUfshciPmFailed   = 4u,
};

struct IOQcomUfshciSnapshot {
	uint64_t basePa;
	uint64_t regSize;
	uint32_t cap;
	uint32_t ver;
	uint32_t hcddid;
	uint32_t hcpmid;
	uint32_t ahit;
	uint32_t isReg;
	uint32_t ieReg;
	uint32_t hcs;
	uint32_t hce;
	uint32_t nutrs;
	uint32_t nutmrs;
	uint32_t ahitTimerVal;
	uint32_t ahitTimerScale;
	uint32_t upmcrs;
	bool     cap64As;
	bool     capAh8;
	bool     capCrypto;
	bool     ahitEnabled;
	bool     hceEnabled;
	bool     devicePresent;
	bool     utrlReady;
	bool     utmrlReady;
	bool     uicCmdReady;
	bool     ah8Configured;
	uint32_t ah8IdleMs;
	uint32_t hibern8Enters;
	uint32_t hibern8Exits;
	uint32_t writeCount;
	bool     ready;
};

struct IOQcomUfshciPowerPlaneState {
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

class IOQcomUFSHCI : public IOService {
	OSDeclareDefaultStructors(IOQcomUFSHCI);

public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	IOReturn powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) APPLE_KEXT_OVERRIDE;

	static IOQcomUFSHCI *copyController(void);
	static uint32_t encodeAhitMs(uint32_t idleMs);

	/* L2-4b: single-writer AHIT (0x18) hardware Auto-Hibernate8 control. */
	IOReturn enableAutoHibernate(uint32_t idleMs = kIOQcomUfshciAh8DefaultMs);
	IOReturn disableAutoHibernate(const char *reason);
	void     observeInterruptStatus(uint32_t isVal);

	IOReturn copySnapshot(IOQcomUfshciSnapshot *out);
	IOReturn copyPowerPlaneState(IOQcomUfshciPowerPlaneState *out);
	IOReturn requestPowerPlaneTransition(unsigned long targetState, IOQcomUfshciPowerPlaneState *out);

private:
	IOLock      *fLock;
	IOLock      *fPmLock;
	IOService   *fPmProvider;

	uint64_t     fBasePa;
	uint64_t     fRegSize;
	vm_offset_t  fBase;

	bool         fAh8Configured;
	uint32_t     fAh8IdleMs;
	uint32_t     fAh8AhitValue;
	uint32_t     fHibern8Enters;
	uint32_t     fHibern8Exits;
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

	void     writeAhitLocked(uint32_t val);
	void     fillSnapshotLocked(IOQcomUfshciSnapshot *out) const;
	void     shutdown(void);
	void     releaseResources(void);
	bool     attachPowerPlane(IOService *provider);
	bool     retryPowerPlaneAttach(void);
	void     detachPowerPlane(void);
	bool     probePowerParent(char *nameBuf, unsigned nameSize) const;
	void     fillPowerPlaneState(IOQcomUfshciPowerPlaneState *out) const;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_UFSHCI_H */
