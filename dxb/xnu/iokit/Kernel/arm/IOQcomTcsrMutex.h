/*
 * Qualcomm SM8150 TCSR Hardware Spinlock Bank IOService (H1a).
 *
 * ADT-matched singleton (/arm-io/tcsr-mutex, "qcom,sm8150-tcsr-mutex"):
 *   - Maps TCSR mutex bank 0x01f40000 / 0x20000 (32 locks, stride 0x1000;
 *     SMEM remote spinlock #3 lives at 0x01f43000).
 *   - Strictly 0 MMIO writes at start() (reads arrival owner3 only).
 *   - Local CPU serialization via IOLock + hardware atomic ownership
 *     (write APPS owner ID 1, read back == 1, unlock by writing 0).
 */
#ifndef IOQCOM_TCSR_MUTEX_H
#define IOQCOM_TCSR_MUTEX_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <mach/vm_param.h>

enum : uint32_t {
	kIOQcomTcsrMutexAbiVersion  = 1u,
	kIOQcomTcsrMutexNumLocks    = 32u,
	kIOQcomTcsrMutexStride      = 0x1000u,
	kIOQcomTcsrMutexMinSize     = (kIOQcomTcsrMutexNumLocks * kIOQcomTcsrMutexStride),
	kIOQcomTcsrMutexAppsOwnerId = 1u,
	kIOQcomTcsrMutexSmemLockId  = 3u,
	kIOQcomTcsrMutexDefaultMs   = 1000u,
};

struct IOQcomTcsrMutexSnapshot {
	bool     ready;
	uint64_t basePa;
	uint64_t regSize;
	uint32_t numLocks;
	uint32_t arrivalOwner3;
	uint64_t lockAcquires;
	uint64_t lockContentions;
	uint64_t lockTimeouts;
};

class IONotifier;
class IOQcomTcsrMutex;

typedef bool (*IOQcomTcsrReadyCallback)(void *ctx, IOQcomTcsrMutex *ctrl);

template <typename T>
struct IOQcomSingletonSlot;

class IOQcomTcsrMutex : public IOService {
	OSDeclareDefaultStructors(IOQcomTcsrMutex);

public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	static IOQcomTcsrMutex *copyController(void);
	static IONotifier      *watchController(IOQcomTcsrReadyCallback cb, void *ctx);
	static IOQcomTcsrMutex *waitForController(uint64_t timeoutNs = 5000000000ULL);

	IOReturn lock(uint32_t lockId, uint32_t timeoutMs = kIOQcomTcsrMutexDefaultMs);
	IOReturn unlock(uint32_t lockId);
	IOReturn readOwner(uint32_t lockId, uint32_t *ownerOut) const;
	IOReturn copySnapshot(IOQcomTcsrMutexSnapshot *out);

private:
	IOLock      *fStateLock;
	IOLock      *fSlotLocks[kIOQcomTcsrMutexNumLocks];
	IOService   *fProvider;
	uint64_t     fBasePa;
	uint64_t     fRegSize;
	vm_offset_t  fBase;
	uint32_t     fArrivalOwner3;
	uint64_t     fLockAcquires;
	uint64_t     fLockContentions;
	uint64_t     fLockTimeouts;
	bool         fReady;
	bool         fStopping;
	bool         fSuperStarted;

	uint32_t read32(uint32_t off) const;
	void     write32(uint32_t off, uint32_t val) const;
	void     shutdown(void);
	void     releaseResources(void);

	static IOQcomSingletonSlot<IOQcomTcsrMutex> sSlot;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_TCSR_MUTEX_H */
