/* C6-04: single-owner public clock-handle & consumer-lease door published by
 * IOQcomClockProvider for migrated display clock consumers.
 *
 * Allows SweetMDSS to bind real IOQcomClockHandle instances for migrated
 * branches (C6-03b DSI0 branches 0..6, mask=0x7f) and obtain/validate/release
 * provider-issued lease tokens strictly through IOQcomClockProvider without
 * coupling SweetMDSS directly to IOQcomClockProvider internals or falling back
 * to local token minting when the unified entry is absent or withdrawn.
 */
#ifndef SWEET_CLOCK_LEASE_DOOR_H
#define SWEET_CLOCK_LEASE_DOOR_H
#if defined(ARM64_BOARD_CONFIG_MH2LM)
#include <IOKit/IOTypes.h>
#include <IOKit/IOReturn.h>

class IOService;

enum : uint32_t {
	kSweetClockLeaseControllerDispCC = 2u,
	kSweetClockLeaseDsiMask          = 0x7fu,
	kSweetClockLeaseDsiCount         = 7u,
	kSweetClockLeaseMdpCoreMask      = 0x07u,
	kSweetClockLeaseMdpCoreCount     = 3u,
	kSweetClockLeaseMdpScanMask      = 0x7fu,
	kSweetClockLeaseMdpScanCount     = 7u,
	kSweetClockLeaseRscMask          = 0x381u,
	kSweetClockLeaseRscCount         = 4u,
	kSweetClockLeaseCoreCoordMask    = 0x3fu,
	kSweetClockLeaseCoreCoordCount   = 6u,
	kSweetClockLeaseMaxHandles       = 8u,
	kSweetDispClockLocalMdp          = 1u,
	kSweetDispClockLocalMdpSrc       = 2u,
	kSweetDispClockLocalMdssGdsc     = 3u,
	kSweetDispClockLocalPll1         = 4u,
	kSweetDispClockLocalNonGdscAhb   = 5u,
	kSweetDispClockLocalAhbSrc       = 6u,
	kSweetDispClockLocalAhb          = 7u,
	kSweetDispClockLocalVsync        = 8u,
	kSweetDispClockLocalEsc0         = 9u,
	kSweetDispClockLocalByte0        = 10u,
	kSweetDispClockLocalByte0Intf    = 11u,
	kSweetDispClockLocalPclk0        = 12u,
	kSweetDispClockLocalRsccAhb      = 13u,
	kSweetDispClockLocalRsccVsync    = 14u,
};

enum : uint64_t {
	kSweetClockLeaseTokenBase = 0x10000ULL,
};

struct SweetClockLeaseBindOp {
	uint32_t bindingID;
	uint32_t controller;
	uint32_t mask;
	uint32_t handleCount;
	uint64_t generation;
	uint64_t firstHandleToken;
	const char *owner;
	const char *stage;
	const char *detail;
};

struct SweetClockLeaseOp {
	uint32_t bindingID;
	uint32_t mask;
	uint32_t holders;
	uint32_t handleCount;
	uint64_t token;
	uint64_t generation;
	const char *owner;
	const char *stage;
	const char *detail;
};

struct SweetClockLeaseDoor {
	const char *name;
	void *context;
	IOReturn (*bindGroup)(void *context, IOService *consumer, const char *groupName,
	                      uint32_t controller, const uint32_t *localIDs,
	                      unsigned count, uint32_t mask, SweetClockLeaseBindOp *op);
	void (*unbindGroup)(void *context, uint32_t bindingID);
	IOReturn (*acquireLease)(void *context, uint32_t bindingID, const char *role,
	                         uint32_t mask, bool silent, SweetClockLeaseOp *op);
	IOReturn (*releaseLease)(void *context, uint32_t bindingID, uint64_t token,
	                         const char *role, bool silent, SweetClockLeaseOp *op);
	IOReturn (*validateLease)(void *context, uint32_t bindingID, uint64_t token,
	                          uint64_t *generationOut);
};

bool sweet_clock_lease_door_publish(const SweetClockLeaseDoor *door);
void sweet_clock_lease_door_withdraw(const SweetClockLeaseDoor *door);
const SweetClockLeaseDoor *sweet_clock_lease_door(void);

IOReturn sweet_clock_lease_door_bind(IOService *consumer, const char *groupName,
                                     uint32_t controller, const uint32_t *localIDs,
                                     unsigned count, uint32_t mask,
                                     SweetClockLeaseBindOp *op);
void sweet_clock_lease_door_unbind(uint32_t bindingID);
IOReturn sweet_clock_lease_door_acquire(uint32_t bindingID, const char *role,
                                        uint32_t mask, bool silent,
                                        SweetClockLeaseOp *op);
IOReturn sweet_clock_lease_door_release(uint32_t bindingID, uint64_t token,
                                        const char *role, bool silent,
                                        SweetClockLeaseOp *op);
IOReturn sweet_clock_lease_door_validate(uint32_t bindingID, uint64_t token,
                                         uint64_t *generationOut = NULL);

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* SWEET_CLOCK_LEASE_DOOR_H */
