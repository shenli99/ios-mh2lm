/*
 * Qualcomm SM8150 SMEM v12 Shared Memory IOService (H1b).
 *
 * ADT-matched singleton (/arm-io/smem, "qcom,sm8150-smem"):
 *   - Maps SMEM region 0x86000000 / 2 MiB via ml_io_map_unmappable(VM_WIMG_WCOMB)
 *     (never consumes the 8 MiB ml_io_map() window).
 *   - Strictly 0 SMEM writes at start(): validates SBL v12 header, $TOC,
 *     SIII dynamic item count, global $PRT (0xfffe), and all APPS (host 0)
 *     private partitions (MPSS=1, ADSP=2, SLPI=3, CDSP=5, TZ=6, etc.).
 *   - Production getItem() (uncached + cached lists with 0xa5a5 canary &
 *     strict overflow-safe bounds checks), allocItem() (TCSR mutex #3 +
 *     8-byte alignment + dmb oshst ordering), getFreeSpace(), virtToPhys().
 */
#ifndef IOQCOM_SMEM_H
#define IOQCOM_SMEM_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <mach/vm_param.h>

class IOQcomTcsrMutex;

enum : uint32_t {
	kIOQcomSmemAbiVersion       = 1u,
	kIOQcomSmemMinRegionSize    = 0x100000u, /* >= 1 MiB */
	kIOQcomSmemPtableTailOff    = 0x1000u,   /* $TOC sits 4 KiB from end */
	kIOQcomSmemSblVerIndex      = 7u,
	kIOQcomSmemVerGlobalHeap    = 11u,
	kIOQcomSmemVerGlobalPart    = 12u,
	kIOQcomSmemFixedItems       = 8u,
	kIOQcomSmemDefaultItems     = 512u,
	kIOQcomSmemMaxItems         = 4096u,
	kIOQcomSmemHostApps         = 0u,
	kIOQcomSmemHostMpss         = 1u,
	kIOQcomSmemHostAdsp         = 2u,
	kIOQcomSmemHostSlpi         = 3u,
	kIOQcomSmemHostCdsp         = 5u,
	kIOQcomSmemHostTz           = 6u,
	kIOQcomSmemHostCount        = 13u,
	kIOQcomSmemGlobalHost       = 0xfffeu,
	kIOQcomSmemHostAny          = 0xffffffffu,
	kIOQcomSmemPrivateCanary    = 0xa5a5u,

	/* Well-known read-only SMEM item IDs for boot verification. */
	kIOQcomSmemItemSocInfo      = 137u,
	kIOQcomSmemItemGlinkDesc    = 478u,
	kIOQcomSmemItemGlinkTxFifo  = 479u,
	kIOQcomSmemItemGlinkRxFifo  = 480u,
};

struct IOQcomSmemPartInfo {
	bool     present;
	uint16_t host0;
	uint16_t host1;
	uint32_t offset;
	uint32_t size;
	uint32_t cacheline;
	uint32_t freeUncached;
	uint32_t freeCached;
};

struct IOQcomSmemSnapshot {
	bool     ready;
	uint64_t basePa;
	uint64_t regionSize;
	uint32_t sblVersion;
	uint32_t smemMajor;
	uint32_t itemCount;
	uint32_t tocEntries;
	uint32_t privatePartMask;
	uint32_t privatePartCount;
	bool     hasGlobalPart;
	uint32_t globalPartSize;
	uint32_t globalFreeBytes;
	bool     socInfoFound;
	uint32_t socInfoSize;
	uint64_t getCount;
	uint64_t allocCount;
};

class IONotifier;
class IOQcomSMEM;

typedef bool (*IOQcomSmemReadyCallback)(void *ctx, IOQcomSMEM *ctrl);

template <typename T>
struct IOQcomSingletonSlot;

class IOQcomSMEM : public IOService {
	OSDeclareDefaultStructors(IOQcomSMEM);

public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	static IOQcomSMEM *copyController(void);
	static IONotifier *watchController(IOQcomSmemReadyCallback cb, void *ctx);
	static IOQcomSMEM *waitForController(uint64_t timeoutNs = 5000000000ULL);

	IOReturn getItem(uint32_t host, uint32_t item, void **ptrOut, size_t *sizeOut,
	    bool lockHw = true);
	IOReturn allocItem(uint32_t host, uint32_t item, size_t size, void **ptrOut = NULL);
	IOReturn getFreeSpace(uint32_t host, uint32_t *freeBytesOut);
	IOReturn virtToPhys(const void *addr, uint64_t *physOut) const;
	IOReturn copyPartitionInfo(uint32_t host, IOQcomSmemPartInfo *out);
	IOReturn copySnapshot(IOQcomSmemSnapshot *out);

private:
	IOLock            *fLock;
	IOService         *fProvider;
	IOQcomTcsrMutex   *fTcsr;
	IONotifier        *fTcsrNotifier;
	uint64_t           fBasePa;
	uint64_t           fRegionSize;
	vm_offset_t        fBase;

	uint32_t           fSblVersion;
	uint32_t           fSmemMajor;
	uint32_t           fItemCount;
	uint32_t           fTocEntries;
	uint32_t           fPrivatePartMask;
	uint32_t           fPrivatePartCount;
	IOQcomSmemPartInfo fGlobalPart;
	IOQcomSmemPartInfo fPrivateParts[kIOQcomSmemHostCount];
	bool               fSocInfoFound;
	uint32_t           fSocInfoSize;

	uint64_t           fGetCount;
	uint64_t           fAllocCount;

	bool               fReady;
	bool               fPublished;
	bool               fStopping;
	bool               fSuperStarted;

	static bool tcsrMatchedHandler(void *ctx, IOQcomTcsrMutex *tcsr);
	bool     publishReady(void);
	IOReturn parseSmemReadOnlyLocked(void);
	IOReturn getPrivateItemLocked(const IOQcomSmemPartInfo &part, uint32_t item,
	    void **ptrOut, size_t *sizeOut) const;
	IOReturn getGlobalHeapItemLocked(uint32_t item, void **ptrOut, size_t *sizeOut) const;
	IOReturn allocPrivateItemLocked(const IOQcomSmemPartInfo &part, uint32_t item,
	    size_t size, void **ptrOut);
	IOReturn acquireHwLock(IOQcomTcsrMutex **heldOut);
	void     releaseHwLock(IOQcomTcsrMutex *held);
	void     shutdown(void);
	void     releaseResources(void);

	static IOQcomSingletonSlot<IOQcomSMEM> sSlot;
};

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */
#endif /* IOQCOM_SMEM_H */
