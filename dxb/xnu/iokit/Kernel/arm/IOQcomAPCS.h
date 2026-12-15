/*
 * Qualcomm SM8150 APCS HMSS Global IPC Doorbell IOService (H2a).
 *
 * ADT-matched singleton (/arm-io/apcs-ipc, "qcom,sm8150-apcs-hmss-global"):
 *   - MMIO base 0x17c00000 / 0x1000, IPC register at offset 0x0c (0x17c0000C).
 *   - 32 write-1-to-ring outbound doorbell bits shared by AOP QMP (bit 0),
 *     CDSP GLINK/SMP2P (bits 4/6), ADSP GLINK/SMP2P (bits 8/10),
 *     MPSS GLINK/SMP2P (bits 12/14), and SLPI GLINK/SMP2P (bits 24/26).
 *   - Strictly 0 MMIO writes at start().
 */
#ifndef IOQCOM_APCS_H
#define IOQCOM_APCS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>

enum : uint32_t {
	kIOQcomApcsAbiVersion        = 1u,
	kIOQcomApcsDefaultIpcOffset  = 0x0cu,
	kIOQcomApcsMaxBits           = 32u,

	/* SM8150 APCS HMSS Global IPC outbound doorbell bits (sm8150.dtsi). */
	kIOQcomApcsBitAopQmp         = 0u,
	kIOQcomApcsBitCdspGlink      = 4u,
	kIOQcomApcsBitCdspSmp2p      = 6u,
	kIOQcomApcsBitAdspGlink      = 8u,
	kIOQcomApcsBitAdspSmp2p      = 10u,
	kIOQcomApcsBitMpssGlink      = 12u,
	kIOQcomApcsBitMpssSmp2p      = 14u,
	kIOQcomApcsBitSlpiGlink      = 24u,
	kIOQcomApcsBitSlpiSmp2p      = 26u,
};

struct IOQcomApcsSnapshot {
	bool     ready;
	uint64_t basePa;
	uint64_t regSize;
	uint32_t ipcOffset;
	uint64_t totalRings;
	uint32_t lastMask;
	uint64_t bitRings[kIOQcomApcsMaxBits];
};

class IONotifier;
class IOQcomAPCS;

typedef bool (*IOQcomApcsReadyCallback)(void *ctx, IOQcomAPCS *ctrl);

template <typename T>
struct IOQcomSingletonSlot;

class IOQcomAPCS : public IOService
{
	OSDeclareDefaultStructors(IOQcomAPCS)

public:
	static IOQcomAPCS *copyController(void);
	static IONotifier *watchController(IOQcomApcsReadyCallback cb, void *ctx);
	static IOQcomAPCS *waitForController(uint64_t timeoutNs = 5000000000ULL);

	bool init(OSDictionary *dictionary = NULL) override;
	bool start(IOService *provider) override;
	bool willTerminate(IOService *provider, IOOptionBits options) override;
	void stop(IOService *provider) override;
	void free(void) override;

	/* Ring a single outbound doorbell bit (0..31) with store-ordering barrier. */
	IOReturn ringBit(uint32_t bit);

	/* Ring one or more outbound doorbell bits in a single IPC write. */
	IOReturn ringMask(uint32_t mask);

	IOReturn copySnapshot(IOQcomApcsSnapshot *out);

	/* Virtual MMIO hook for host unit/mutation tests. */
	virtual void writeIpc32(uint32_t val) const;

protected:
	void shutdown(void);
	void releaseResources(void);

	IOSimpleLock *fLock;
	IOService    *fProvider;
	IOMemoryMap  *fMap;
	uint64_t      fBasePa;
	uint64_t      fRegSize;
	vm_offset_t   fBase;
	uint32_t      fIpcOffset;
	bool          fReady;
	bool          fStopping;
	bool          fSuperStarted;
	uint64_t      fTotalRings;
	uint32_t      fLastMask;
	uint64_t      fBitRings[kIOQcomApcsMaxBits];

private:
	static IOQcomSingletonSlot<IOQcomAPCS> sSlot;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#endif /* IOQCOM_APCS_H */
