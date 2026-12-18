/*
 * IOQcomBaseband.cpp - Native XNU C++ single-writer control-plane baseband bridge (B1).
 */
#include "IOQcomBaseband.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <string.h>

#if !defined(SWEET_BB_HOST_TEST)
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <sys/sysctl.h>
#include "IOQcomPIL.h"
#include "IOQcomIPA.h"
#include "../../../bsd/dev/sweet_pdp_net.h"
#else
extern "C" uint32_t sweet_bb_host_now_ms(void);
#endif

#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

#define super IOService
OSDefineMetaClassAndStructors(IOQcomBaseband, IOService)

IOQcomSingletonSlot<IOQcomBaseband> IOQcomBaseband::sSlot;

static const uint32_t kIOQcomBbSaharaImages[1] = { kIOQcomSaharaImageSbl1 };
static constexpr uint32_t kIOQcomBbFixScratchSize = 2048u;
static constexpr uint32_t kIOQcomBbPortCtxCount   = kIOQcomQmuxMaxClients + kIOQcomNasMuxSubs;
#if !defined(SWEET_BB_HOST_TEST)
static constexpr uint32_t kIOQcomBbSyncReadSecs   = 30u;
#endif

#if !defined(SWEET_BB_HOST_TEST)
/* Protected-static trampoline for IOUserClient::sendAsyncResult64. */
class IOQcomBbAsyncHelper : public IOUserClient {
public:
	static IOReturn send64(OSAsyncReference64 ref, IOReturn res,
	    io_user_reference_t *args, UInt32 count)
	{
		return sendAsyncResult64(ref, res, args, count);
	}
};

static bool
bbArgsAreAsync(const IOExternalMethodArguments *args)
{
	return args != NULL && args->asyncWakePort != MACH_PORT_NULL && args->asyncReference != NULL;
}

static void
bbSendAsyncReply(IOExternalMethodArguments *args, IOReturn res,
    uint32_t count, uint64_t a = 0ULL, uint64_t b = 0ULL)
{
	if (!bbArgsAreAsync(args)) return;
	io_user_reference_t vals[2] = { a, b };
	OSAsyncReference64 ref;
	memset(ref, 0, sizeof(ref));
	uint32_t n = (args->asyncReferenceCount < kOSAsyncRef64Count)
	    ? args->asyncReferenceCount : (uint32_t)kOSAsyncRef64Count;
	memcpy(ref, args->asyncReference, (size_t)n * sizeof(io_user_reference_t));
	(void)IOQcomBbAsyncHelper::send64(ref, res, vals, count);
}

static uint8_t *
bbCopyInUser(task_t task, mach_vm_address_t addr, uint32_t len)
{
	if (len == 0u || len > kIOQcomBbFrameMax) return NULL;
	IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(addr, len, kIODirectionOut, task);
	uint8_t *buf = (uint8_t *)IOMallocData(len);
	bool ok = (md != NULL && buf != NULL && md->prepare() == kIOReturnSuccess);
	if (ok) {
		ok = (md->readBytes(0, buf, len) == len);
		md->complete();
	}
	OSSafeReleaseNULL(md);
	if (!ok && buf) {
		IOFreeData(buf, len);
		buf = NULL;
	}
	return buf;
}

template <class Client>
static IOReturn
bbOpenUserClient(IOService *svc, task_t task, void *sec, UInt32 type,
    OSDictionary *props, IOUserClient **out)
{
	if (!out) return kIOReturnBadArgument;
	*out = NULL;
	Client *c = OSTypeAlloc(Client);
	if (!c) return kIOReturnNoMemory;
	if (!c->initWithTask(task, sec, type, props) || !c->attach(svc)) {
		c->release();
		return kIOReturnError;
	}
	if (!c->start(svc)) {
		c->detach(svc);
		c->release();
		return kIOReturnError;
	}
	*out = c;
	return kIOReturnSuccess;
}

/* ---------------- 1. AppleIPAppender (+ UserClient selectors 0..20) ---------------- */
class AppleIPAppenderUserClient : public IOUserClient {
	OSDeclareDefaultStructors(AppleIPAppenderUserClient)
public:
	IOReturn clientClose(void) override
	{
		terminate();
		return kIOReturnSuccess;
	}
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *, OSObject *, void *) override
	{
		if (!args) return kIOReturnBadArgument;
		if (selector == 16u) {
			if (args->scalarInputCount != 2u) return kIOReturnBadArgument;
			return (sweet_pdp_net_set_blocked((uint32_t)args->scalarInput[0],
			    args->scalarInput[1] != 0ULL) == 0) ? kIOReturnSuccess : kIOReturnBadArgument;
		}
		for (uint32_t i = 0u; i < args->scalarOutputCount; ++i) {
			args->scalarOutput[i] = 0ULL;
		}
		if (args->structureOutput && args->structureOutputSize > 0u) {
			bzero(args->structureOutput, args->structureOutputSize);
		}
		if (args->structureOutputDescriptor) {
			args->structureOutputDescriptorSize = 0u;
		}
		return kIOReturnSuccess;
	}
};
OSDefineMetaClassAndStructors(AppleIPAppenderUserClient, IOUserClient)

class AppleIPAppender : public IOService {
	OSDeclareDefaultStructors(AppleIPAppender)
public:
	IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p,
	    IOUserClient **out) override
	{
		return bbOpenUserClient<AppleIPAppenderUserClient>(this, t, s, type, p, out);
	}
	IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override
	{
		return newUserClient(t, s, type, NULL, out);
	}
};
OSDefineMetaClassAndStructors(AppleIPAppender, IOService)

/* ---------------- 2. AppleBasebandPCIMAVPDPManager Hierarchy ---------------- */
class AppleBasebandPCIPDPManagerBase : public IOService {
	OSDeclareDefaultStructors(AppleBasebandPCIPDPManagerBase)
};
OSDefineMetaClassAndStructors(AppleBasebandPCIPDPManagerBase, IOService)

class AppleBasebandPCIPDPManager : public AppleBasebandPCIPDPManagerBase {
	OSDeclareDefaultStructors(AppleBasebandPCIPDPManager)
};
OSDefineMetaClassAndStructors(AppleBasebandPCIPDPManager, AppleBasebandPCIPDPManagerBase)

class AppleBasebandPCIMAVPDPManager : public AppleBasebandPCIPDPManager {
	OSDeclareDefaultStructors(AppleBasebandPCIMAVPDPManager)
};
OSDefineMetaClassAndStructors(AppleBasebandPCIMAVPDPManager, AppleBasebandPCIPDPManager)

/* ---------------- 3. AppleBasebandPCIControl (+ UserClient selectors 0..3) ---------------- */
class AppleBasebandPCIControlUserClient : public IOUserClient {
	OSDeclareDefaultStructors(AppleBasebandPCIControlUserClient)
	OSAsyncReference64 fLogsRef;
	bool fLogsPending;
public:
	bool initWithTask(task_t t, void *s, UInt32 type, OSDictionary *p) override
	{
		memset(fLogsRef, 0, sizeof(fLogsRef));
		fLogsPending = false;
		return IOUserClient::initWithTask(t, s, type, p);
	}
	void cancelPendingLogs(void)
	{
		if (!fLogsPending) return;
		fLogsPending = false;
		io_user_reference_t zero[1] = { 0ULL };
		(void)IOQcomBbAsyncHelper::send64(fLogsRef, kIOReturnAborted, zero, 1u);
	}
	IOReturn clientClose(void) override
	{
		cancelPendingLogs();
		terminate();
		return kIOReturnSuccess;
	}
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *, OSObject *, void *) override
	{
		if (!args) return kIOReturnBadArgument;
		switch (selector) {
		case 0u: /* open */
		case 3u: /* loggerTune */
			return kIOReturnSuccess;
		case 1u: /* close */
			cancelPendingLogs();
			return kIOReturnSuccess;
		case 2u: /* readLogs (held until close) */
			if (!bbArgsAreAsync(args) || fLogsPending) return kIOReturnBadArgument;
			memset(fLogsRef, 0, sizeof(fLogsRef));
			{
				uint32_t n = (args->asyncReferenceCount < kOSAsyncRef64Count)
				    ? args->asyncReferenceCount : (uint32_t)kOSAsyncRef64Count;
				memcpy(fLogsRef, args->asyncReference, (size_t)n * sizeof(io_user_reference_t));
			}
			fLogsPending = true;
			return kIOReturnSuccess;
		default:
			return kIOReturnUnsupported;
		}
	}
};
OSDefineMetaClassAndStructors(AppleBasebandPCIControlUserClient, IOUserClient)

class AppleBasebandPCIControl : public IOService {
	OSDeclareDefaultStructors(AppleBasebandPCIControl)
public:
	IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p,
	    IOUserClient **out) override
	{
		return bbOpenUserClient<AppleBasebandPCIControlUserClient>(this, t, s, type, p, out);
	}
	IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override
	{
		return newUserClient(t, s, type, NULL, out);
	}
};
OSDefineMetaClassAndStructors(AppleBasebandPCIControl, IOService)

/* ---------------- 4. 18x AppleBasebandPCIInterface (+ UserClient) ---------------- */
class AppleBasebandPCIUserClient : public IOUserClient {
	OSDeclareDefaultStructors(AppleBasebandPCIUserClient)
	task_t          fTask;
	uint32_t        fChannelIdx;
	IOQcomBaseband *fBridge;
public:
	void configure(IOQcomBaseband *bridge, uint32_t chIdx)
	{
		fBridge = bridge;
		if (fBridge) fBridge->retain();
		fChannelIdx = chIdx;
	}
	bool initWithTask(task_t task, void *sec, UInt32 type, OSDictionary *props) override
	{
		fTask = task;
		return IOUserClient::initWithTask(task, sec, type, props);
	}
	void free(void) override
	{
		OSSafeReleaseNULL(fBridge);
		IOUserClient::free();
	}
	IOReturn clientClose(void) override
	{
		if (fBridge) fBridge->handleChannelClose(fChannelIdx, this);
		terminate();
		return kIOReturnSuccess;
	}
	IOReturn doWrite(IOExternalMethodArguments *args)
	{
		if (!fBridge) return kIOReturnNotReady;
		uint8_t *copy = NULL;
		uint32_t len = 0u;
		if (bbArgsAreAsync(args)) {
			if (args->scalarInputCount < 2u) return kIOReturnBadArgument;
			len = (uint32_t)args->scalarInput[1];
			copy = bbCopyInUser(fTask, args->scalarInput[0], len);
		} else if (args->structureInputDescriptor) {
			IOMemoryDescriptor *md = args->structureInputDescriptor;
			len = (uint32_t)md->getLength();
			copy = (len > 0u && len <= kIOQcomBbFrameMax) ? (uint8_t *)IOMallocData(len) : NULL;
			bool ok = (copy != NULL && md->prepare() == kIOReturnSuccess);
			if (ok) {
				ok = (md->readBytes(0, copy, len) == len);
				md->complete();
			}
			if (!ok && copy) { IOFreeData(copy, len); copy = NULL; }
		} else if (args->structureInput && args->structureInputSize > 0u) {
			len = args->structureInputSize;
			copy = (len <= kIOQcomBbFrameMax) ? (uint8_t *)IOMallocData(len) : NULL;
			if (copy) memcpy(copy, args->structureInput, len);
		}
		if (!copy) return kIOReturnBadArgument;
		fBridge->handleChannelWrite(fChannelIdx, copy, len);
		IOFreeData(copy, len);
		if (bbArgsAreAsync(args)) bbSendAsyncReply(args, kIOReturnSuccess, 1u, len);
		return kIOReturnSuccess;
	}
	IOReturn doRead(IOExternalMethodArguments *args)
	{
		if (!fBridge) return kIOReturnNotReady;
		if (bbArgsAreAsync(args)) {
			if (args->scalarInputCount < 2u || args->scalarInput[1] == 0ULL) {
				return kIOReturnBadArgument;
			}
			uint32_t len = (uint32_t)args->scalarInput[1];
			IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
			    args->scalarInput[0], len, kIODirectionIn, fTask);
			if (!md || md->prepare() != kIOReturnSuccess) {
				OSSafeReleaseNULL(md);
				return kIOReturnVMError;
			}
			IOReturn rc = fBridge->handleChannelReadAsync(fChannelIdx, this,
			    args->asyncReference, args->asyncReferenceCount, md, len);
			if (rc != kIOReturnSuccess) {
				md->complete();
				md->release();
			}
			return rc;
		}
		uint8_t *frame = NULL;
		uint32_t flen = 0u;
		IOReturn rc = fBridge->handleChannelReadSync(fChannelIdx, this, &frame, &flen);
		if (rc != kIOReturnSuccess || !frame) return rc;
		IOReturn res = kIOReturnSuccess;
		if (args->structureOutputDescriptor) {
			IOMemoryDescriptor *md = args->structureOutputDescriptor;
			const uint32_t room = (uint32_t)md->getLength();
			const uint32_t n = (flen < room) ? flen : room;
			if (md->prepare() == kIOReturnSuccess) {
				md->writeBytes(0, frame, n);
				md->complete();
				args->structureOutputDescriptorSize = n;
			} else {
				res = kIOReturnVMError;
			}
			if (flen > room) res = kIOReturnOverrun;
		} else if (args->structureOutput) {
			const uint32_t n = (flen < args->structureOutputSize) ? flen : args->structureOutputSize;
			memcpy(args->structureOutput, frame, n);
			if (flen > args->structureOutputSize) res = kIOReturnOverrun;
			args->structureOutputSize = n;
		} else {
			res = kIOReturnBadArgument;
		}
		IOFreeData(frame, flen);
		return res;
	}
	IOReturn doReadRegister(IOExternalMethodArguments *args)
	{
		if (args->scalarInputCount < 1u) return kIOReturnBadArgument;
		const uint32_t reg = (uint32_t)args->scalarInput[0];
		if (args->structureOutput && args->structureOutputSize > 0u) {
			ioQcomBbReadBhiRegister(reg, (uint8_t *)args->structureOutput, args->structureOutputSize);
			return kIOReturnSuccess;
		}
		if (IOMemoryDescriptor *md = args->structureOutputDescriptor) {
			const uint32_t sz = (uint32_t)md->getLength();
			if (sz == 0u || sz > kIOQcomBbFrameMax) return kIOReturnBadArgument;
			uint8_t *buf = (uint8_t *)IOMallocData(sz);
			if (!buf) return kIOReturnNoMemory;
			ioQcomBbReadBhiRegister(reg, buf, sz);
			IOReturn rc = md->prepare();
			if (rc == kIOReturnSuccess) {
				md->writeBytes(0, buf, sz);
				md->complete();
				args->structureOutputDescriptorSize = sz;
			}
			IOFreeData(buf, sz);
			return rc;
		}
		return kIOReturnBadArgument;
	}
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *, OSObject *, void *) override
	{
		if (!args || !fBridge) return kIOReturnBadArgument;
		switch (selector) {
		case 0u: return fBridge->handleChannelOpen(fChannelIdx, this);
		case 1u: fBridge->handleChannelClose(fChannelIdx, this); return kIOReturnSuccess;
		case 2u: return doWrite(args);
		case 3u: return doRead(args);
		case 4u: /* sendImage (BHI) */
			fBridge->handleChannelSendImage(fChannelIdx,
			    (args->scalarInputCount > 1u) ? args->scalarInput[1] : 0ULL);
			if (bbArgsAreAsync(args)) {
				bbSendAsyncReply(args, kIOReturnSuccess, 2u,
				    (args->scalarInputCount > 1u) ? args->scalarInput[1] : 0ULL, 0ULL);
			}
			return kIOReturnSuccess;
		case 5u: return doReadRegister(args);
		case 6u: /* abortChannel */
			fBridge->handleChannelAbort(fChannelIdx, this, kIOReturnAborted);
			if (bbArgsAreAsync(args)) bbSendAsyncReply(args, kIOReturnSuccess, 0u);
			return kIOReturnSuccess;
		case 7u:  /* startChannel */
		case 9u:  /* mapMemory */
		case 10u: /* unmapMemory */
		case 12u: /* deregisterTimeEvent */
			if (bbArgsAreAsync(args)) bbSendAsyncReply(args, kIOReturnSuccess, 0u);
			return kIOReturnSuccess;
		case 11u: /* registerTimeEvent */
			return kIOReturnSuccess;
		default:
			return kIOReturnUnsupported;
		}
	}
};
OSDefineMetaClassAndStructors(AppleBasebandPCIUserClient, IOUserClient)

class AppleBasebandPCIInterface : public IOService {
	OSDeclareDefaultStructors(AppleBasebandPCIInterface)
	IOQcomBaseband *fBridge;
	uint32_t        fChannelIdx;
public:
	bool setupChannel(IOQcomBaseband *bridge, uint32_t chIdx)
	{
		if (!bridge || chIdx >= kIOQcomBbChannelCount) return false;
		fBridge = bridge;
		fBridge->retain();
		fChannelIdx = chIdx;
		bool ok1 = setProperty("ABPInterfaceProtocol", kIOQcomBbChannels[chIdx].protocol);
		bool ok2 = setProperty("ABPInterfaceUnit",
		    (unsigned long long)kIOQcomBbChannels[chIdx].unitId, 32u);
		return ok1 && ok2;
	}
	void detachBridge(void)
	{
		OSSafeReleaseNULL(fBridge);
	}
	void free(void) override
	{
		OSSafeReleaseNULL(fBridge);
		IOService::free();
	}
	bool matchChannelKeys(OSDictionary *table) const
	{
		if (!table) return true;
		if (OSString *proto = OSDynamicCast(OSString, table->getObject("ABPInterfaceProtocol"))) {
			if (!proto->isEqualTo(kIOQcomBbChannels[fChannelIdx].protocol)) return false;
		}
		if (OSNumber *unit = OSDynamicCast(OSNumber, table->getObject("ABPInterfaceUnit"))) {
			if (unit->unsigned32BitValue() != kIOQcomBbChannels[fChannelIdx].unitId) return false;
		}
		return true;
	}
	/* Override BOTH matchPropertyTable overloads so libIOABP matches the exact channel! */
	bool matchPropertyTable(OSDictionary *table, SInt32 *score) override
	{
		return IOService::matchPropertyTable(table, score) && matchChannelKeys(table);
	}
	bool matchPropertyTable(OSDictionary *table) override
	{
		return IOService::matchPropertyTable(table) && matchChannelKeys(table);
	}
	IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p,
	    IOUserClient **out) override
	{
		if (!out || !fBridge) return kIOReturnBadArgument;
		*out = NULL;
		AppleBasebandPCIUserClient *c = OSTypeAlloc(AppleBasebandPCIUserClient);
		if (!c) return kIOReturnNoMemory;
		c->configure(fBridge, fChannelIdx);
		if (!c->initWithTask(t, s, type, p) || !c->attach(this)) {
			c->release();
			return kIOReturnError;
		}
		if (!c->start(this)) {
			c->detach(this);
			c->release();
			return kIOReturnError;
		}
		*out = c;
		return kIOReturnSuccess;
	}
	IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override
	{
		return newUserClient(t, s, type, NULL, out);
	}
};
OSDefineMetaClassAndStructors(AppleBasebandPCIInterface, IOService)

/* ---------------- 5. AppleBaseband ("baseband", published LAST!) ---------------- */
class AppleBasebandUserClient : public IOUserClient {
	OSDeclareDefaultStructors(AppleBasebandUserClient)
	IOQcomBaseband *fBridge;
public:
	void configure(IOQcomBaseband *bridge)
	{
		fBridge = bridge;
		if (fBridge) fBridge->retain();
	}
	void detachBridge(void)
	{
		OSSafeReleaseNULL(fBridge);
	}
	void free(void) override
	{
		OSSafeReleaseNULL(fBridge);
		IOUserClient::free();
	}
	IOReturn clientClose(void) override
	{
		terminate();
		return kIOReturnSuccess;
	}
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *, OSObject *, void *) override
	{
		if (!args || !fBridge) return kIOReturnBadArgument;
		uint64_t out[4] = { 0ULL, 0ULL, 0ULL, 0ULL };
		uint32_t nout = (args->scalarOutputCount < 4u) ? args->scalarOutputCount : 4u;
		int32_t rc = fBridge->handleBoardControlCall(selector,
		    args->scalarInput, args->scalarInputCount, out, &nout);
		for (uint32_t i = 0u; i < nout; ++i) {
			args->scalarOutput[i] = out[i];
		}
		args->scalarOutputCount = nout;
		return (IOReturn)rc;
	}
};
OSDefineMetaClassAndStructors(AppleBasebandUserClient, IOUserClient)

class AppleBaseband : public IOService {
	OSDeclareDefaultStructors(AppleBaseband)
	IOQcomBaseband *fBridge;
public:
	void configure(IOQcomBaseband *bridge)
	{
		fBridge = bridge;
		if (fBridge) fBridge->retain();
	}
	void detachBridge(void)
	{
		OSSafeReleaseNULL(fBridge);
	}
	void free(void) override
	{
		OSSafeReleaseNULL(fBridge);
		IOService::free();
	}
	IOReturn setProperties(OSObject *properties) override
	{
		OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
		if (!dict) return kIOReturnBadArgument;
		IOReturn res = kIOReturnSuccess;
		OSCollectionIterator *it = OSCollectionIterator::withCollection(dict);
		while (OSSymbol *key = it ? OSDynamicCast(OSSymbol, it->getNextObject()) : NULL) {
			if (key->isEqualTo("StartDevice")) {
				if (fBridge) fBridge->handleDevicePowerToggle(true);
			} else if (key->isEqualTo("StopDevice")) {
				if (fBridge) fBridge->handleDevicePowerToggle(false);
			} else {
				res = kIOReturnUnsupported;
			}
		}
		OSSafeReleaseNULL(it);
		return res;
	}
	IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p,
	    IOUserClient **out) override
	{
		if (!out || !fBridge) return kIOReturnBadArgument;
		*out = NULL;
		AppleBasebandUserClient *c = OSTypeAlloc(AppleBasebandUserClient);
		if (!c) return kIOReturnNoMemory;
		c->configure(fBridge);
		if (!c->initWithTask(t, s, type, p) || !c->attach(this)) {
			c->release();
			return kIOReturnError;
		}
		if (!c->start(this)) {
			c->detach(this);
			c->release();
			return kIOReturnError;
		}
		*out = c;
		return kIOReturnSuccess;
	}
	IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override
	{
		return newUserClient(t, s, type, NULL, out);
	}
};
OSDefineMetaClassAndStructors(AppleBaseband, IOService)

static int
sweet_bb_selftest_sysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
	char out[220];
	out[0] = '\0';
	IOQcomBaseband *bb = IOQcomBaseband::copyController();
	if (!bb) {
		snprintf(out, sizeof(out), "bb=none");
	} else {
		bool ok = bb->runSelfTest();
		IOQcomBasebandSnapshot snap;
		memset(&snap, 0, sizeof(snap));
		(void)bb->copySnapshot(&snap);
		snprintf(out, sizeof(out),
		    "ok=%u mode=%u pub=%u svcs=%u dt=%u/%u srvs=%u open=0x%x sah=%u cli=%u qtx=%u qrx=%u pend=%u exp=%u dms=%u bsp=%u rfs=%u ssr=%u",
		    ok ? 1u : 0u, snap.mode, snap.published ? 1u : 0u, snap.servicesPublished,
		    snap.dtProps, snap.dtConfigPresent ? 1u : 0u, snap.serversKnown, snap.openMask,
		    snap.saharaState, snap.activeClients, snap.qmuxTx, snap.qmuxRx, snap.pendingCount,
		    snap.pendingExpired, snap.dmsRewrites, snap.bspActivations, snap.rfsSyncs,
		    snap.ssrResets);
		bb->release();
	}
	return sysctl_io_string(req, out, sizeof(out), 0, NULL);
}

SYSCTL_PROC(_debug, OID_AUTO, sweet_bb_selftest,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sweet_bb_selftest_sysctl, "A",
    "Run/report B1 IOQcomBaseband kernel control-plane bridge self-test");

static int
sweet_bb_qmi_sysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
	char *out = (char *)IOMallocData(512u);
	if (!out) return ENOMEM;
	out[0] = '\0';
	IOQcomBaseband *bb = IOQcomBaseband::copyController();
	if (bb) {
		bb->copyQmiErrSummary(out, 512u);
		bb->release();
	}
	int err = SYSCTL_OUT(req, out, strlen(out) + 1u);
	IOFreeData(out, 512u);
	return err;
}

SYSCTL_PROC(_debug, OID_AUTO, sweet_bb_qmi,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sweet_bb_qmi_sysctl, "A",
    "Report recent non-zero QMI errors delivered to CommCenter");
#endif /* !SWEET_BB_HOST_TEST */

/* ---------------- IOQcomBaseband Singleton & Lifecycle ---------------- */

IOQcomBaseband *
IOQcomBaseband::copyController(void)
{
	return sSlot.copy();
}

IOService *
IOQcomBaseband::probe(IOService *provider, SInt32 *score)
{
	if (!provider || sSlot.isOwned()) return NULL;
	uint32_t bbMode = kIOQcomBbModeControl;
	(void)PE_parse_boot_argn("sweetbb", &bbMode, sizeof(bbMode));
	if (bbMode < kIOQcomBbModeControl) return NULL;
#if !defined(SWEET_BB_HOST_TEST)
	/* ADT emits both /baseband (for launchd/MobileGestalt) and /arm-io/baseband;
	 * bind strictly to the /arm-io/baseband IOPlatformDevice nub. */
	IORegistryEntry *dtParent = provider->getParentEntry(gIODTPlane);
	const char *parentName = dtParent ? dtParent->getName(gIODTPlane) : NULL;
	if (!parentName || strcmp(parentName, "arm-io") != 0) {
		return NULL;
	}
#endif
	return super::probe(provider, score);
}

uint32_t
IOQcomBaseband::nowMs(void)
{
#if !defined(SWEET_BB_HOST_TEST)
	uint64_t ticks = 0ULL, ns = 0ULL;
	clock_get_uptime(&ticks);
	absolutetime_to_nanoseconds(ticks, &ns);
	return (uint32_t)(ns / 1000000ULL);
#else
	return sweet_bb_host_now_ms();
#endif
}

bool
IOQcomBaseband::init(OSDictionary *dictionary)
{
	if (!super::init(dictionary)) return false;
	fLock              = NULL;
	fWorkLoop          = NULL;
	fPendingTimer      = NULL;
	fPendingTimerAdded = false;
	fPendingTimerArmed = false;
	fImsTripTimer      = NULL;
	fImsTripTimerAdded = false;
	fImsDadTimer       = NULL;
	fImsDadTimerAdded  = false;
	fCompleteCall      = NULL;
	fSelfTestCall      = NULL;
	fQrtrNotifier      = NULL;
	fQrtr              = NULL;
	fQrtrWatchId       = 0u;
	fMode              = kIOQcomBbModeControl;
	fPublished         = false;
	fStopping          = false;
	fModemReady        = false;
	fTransportLost     = false;
	fBootImageSent     = false;
	fHelloWanted       = false;
	fSelfTestRan       = false;
	fSelfTestPassed    = false;
	fSelfTestScheduled = false;
	fPdpNetStarted     = false;
	fPmInitialized     = false;
	fPmPowerState      = 1u;
	fServicesPublished = 0u;
	memset(fChildServices, 0, sizeof(fChildServices));
	fChildCount        = 0u;
	fChannels          = NULL;
	fChannelFrames     = NULL;
	fQmux              = NULL;
	fSahara            = NULL;
	fPending           = NULL;
	fOutScratch        = NULL;
	fFixScratch        = NULL;
	fPortCtxs          = NULL;
	fPdpClients        = NULL;
	fDadStates         = NULL;
	fImsTrips          = NULL;
	fImsRtpSessions    = NULL;
	fImsTripHead       = 0u;
	fImsTripCount      = 0u;
	fImsEnabled        = false;
	fImsVopsLogged     = false;
	fImsDmsLogged      = false;
	fImsDadTxn         = 0u;
	fImsAudioSeenMask  = 0u;
	fImsRtpSeenMask[0] = 0ULL;
	fImsRtpSeenMask[1] = 0ULL;
	fImsVopsFlips      = 0u;
	fImsWdsV6Rewrites  = 0u;
	fImsDadSent        = 0u;
	fImsRtpOk          = 0u;
	fImsAudioOk        = 0u;
	fImsDmsFallbacks   = 0u;
	fBspActRegistered  = false;
	fBspActChannel     = 0u;
	fBspActCid         = 0u;
	fHasIccid          = false;
	fHasImsi           = false;
	memset(fIccid, 0, sizeof(fIccid));
	memset(fImsi, 0, sizeof(fImsi));
	memset(fUimSniff, 0, sizeof(fUimSniff));
	fDmsRewrites       = 0u;
	fEndpointFixes     = 0u;
	fWdsGated          = 0u;
	fWdsBindLocalOk    = 0u;
	fBspActivations    = 0u;
	fRfsSyncs          = 0u;
	fSsrResets         = 0u;
	fPostRegClamped    = false;
	fLastClampMs       = 0u;
	fClampAttempts     = 0u;
	fNasSigIndCount    = 0u;
	fTlvsStripped      = 0u;
	fNas03LocalOk      = 0u;
	fDtProps           = 0u;
	fDtConfigPresent   = false;
	fMilestoneLogged   = 0u;
	fQmuxTxCount       = 0u;
	fQmuxRxCount       = 0u;
	ioQcomBbCtrlInit(&fControl);
	ioQcomBbPolicyInitDefault(&fPolicy);
	return true;
}

void
IOQcomBaseband::unpublishChildServices(void)
{
#if !defined(SWEET_BB_HOST_TEST)
	/* Tear down in strict reverse publication order (AppleBaseband first,
	 * then 18x PCIInterface, PCIControl, MAVPDPManager, IPAppender). */
	while (fChildCount > 0u) {
		IOService *child = fChildServices[--fChildCount];
		fChildServices[fChildCount] = NULL;
		if (!child) continue;
		child->terminate(kIOServiceRequired | kIOServiceSynchronous);
		if (AppleBaseband *ab = OSDynamicCast(AppleBaseband, child)) {
			ab->detachBridge();
		} else if (AppleBasebandPCIInterface *ifc = OSDynamicCast(AppleBasebandPCIInterface, child)) {
			ifc->detachBridge();
		}
		child->detach(this);
		child->release();
	}
#endif
	fServicesPublished = 0u;
}

bool
IOQcomBaseband::publishChildServices(IOService *provider)
{
#if !defined(SWEET_BB_HOST_TEST)
	if (!provider) return false;
	uint32_t made = 0u;

	auto publishSimple = [&](IOService *svc) -> bool {
		if (!svc || fChildCount >= kMaxChildServices) {
			OSSafeReleaseNULL(svc);
			return false;
		}
		bool ok = svc->init() && svc->attach(this);
		if (ok && !svc->start(this)) {
			svc->detach(this);
			ok = false;
		}
		if (!ok) {
			svc->release();
			return false;
		}
		fChildServices[fChildCount++] = svc; /* retains ownership until unpublishChildServices */
		svc->registerService();
		made++;
		return true;
	};

	/* Strict order per BASEBAND-SIM-PLAN:
	 * 1. AppleIPAppender + 2. AppleBasebandPCIMAVPDPManager BEFORE AppleBaseband! */
	bool okAll = publishSimple(OSTypeAlloc(AppleIPAppender)) &&
	    publishSimple(OSTypeAlloc(AppleBasebandPCIMAVPDPManager)) &&
	    publishSimple(OSTypeAlloc(AppleBasebandPCIControl));

	/* 4. All 18 AppleBasebandPCIInterface channels */
	for (uint32_t c = 0u; okAll && c < kIOQcomBbChannelCount; ++c) {
		AppleBasebandPCIInterface *ifc = OSTypeAlloc(AppleBasebandPCIInterface);
		if (!ifc || fChildCount >= kMaxChildServices) {
			OSSafeReleaseNULL(ifc);
			okAll = false;
			break;
		}
		bool ok = ifc->init() && ifc->setupChannel(this, c) && ifc->attach(this);
		if (ok && !ifc->start(this)) {
			ifc->detachBridge();
			ifc->detach(this);
			ok = false;
		}
		if (!ok) {
			ifc->detachBridge();
			ifc->release();
			okAll = false;
			break;
		}
		fChildServices[fChildCount++] = ifc;
		ifc->registerService();
		made++;
	}

	/* 5. AppleBaseband ("baseband") LAST so CommCenter never races missing channels/PDP! */
	if (okAll) {
		AppleBaseband *ab = OSTypeAlloc(AppleBaseband);
		if (!ab || fChildCount >= kMaxChildServices) {
			OSSafeReleaseNULL(ab);
			okAll = false;
		} else {
			bool ok = ab->init();
			if (ok) {
				ab->configure(this);
				IORegistryEntry *dt = NULL;
				bool dtOwned = false;
				if (provider->getProperty("config") != NULL) {
					dt = provider;
				} else {
					dt = IORegistryEntry::fromPath("/baseband", gIODTPlane);
					dtOwned = (dt != NULL);
				}
				OSDictionary *props = dt ? dt->dictionaryWithProperties() : NULL;
				OSCollectionIterator *keys = props ? OSCollectionIterator::withCollection(props) : NULL;
				while (OSSymbol *k = keys ? OSDynamicCast(OSSymbol, keys->getNextObject()) : NULL) {
					ab->setProperty(k, props->getObject(k));
				}
				fDtProps = props ? (uint32_t)props->getCount() : 0u;
				fDtConfigPresent = (props != NULL && props->getObject("config") != NULL);
				ab->setName(dt ? dt->getName() : "baseband");
				OSSafeReleaseNULL(keys);
				OSSafeReleaseNULL(props);
				if (dtOwned) OSSafeReleaseNULL(dt);
				ok = ab->attach(this);
				if (ok && !ab->start(this)) {
					ab->detachBridge();
					ab->detach(this);
					ok = false;
				}
			}
			if (!ok) {
				ab->detachBridge();
				ab->release();
				okAll = false;
			} else {
				fChildServices[fChildCount++] = ab;
				ab->registerService();
				made++;
			}
		}
	}

	if (!okAll || made != kMaxChildServices) {
		unpublishChildServices();
		return false;
	}
	fServicesPublished = made;
	return true;
#else
	(void)provider;
	fServicesPublished = kMaxChildServices;
	return true;
#endif
}

bool
IOQcomBaseband::start(IOService *provider)
{
	if (!super::start(provider)) return false;
	uint32_t bbMode = fMode;
	(void)PE_parse_boot_argn("sweetbb", &bbMode, sizeof(bbMode));
	fMode = bbMode;
	if (fMode < kIOQcomBbModeControl) {
		super::stop(provider);
		return false;
	}

	/* Overlay optional ADT-driven board RF/quirk policy from /arm-io/baseband. */
	ioQcomBbPolicyInitDefault(&fPolicy);
#if !defined(SWEET_BB_HOST_TEST)
	if (provider) {
		OSData *bandData  = OSDynamicCast(OSData, provider->getProperty("calibrated-lte-bands"));
		OSData *domData   = OSDynamicCast(OSData, provider->getProperty("srv-domain-pref"));
		OSData *usageData = OSDynamicCast(OSData, provider->getProperty("usage-setting"));
		OSData *quirkData = OSDynamicCast(OSData, provider->getProperty("baseband-quirks"));
		ioQcomBbPolicyApplyAdtBlobs(&fPolicy,
		    bandData  ? (const uint8_t *)bandData->getBytesNoCopy()  : NULL, bandData  ? bandData->getLength()  : 0u,
		    domData   ? (const uint8_t *)domData->getBytesNoCopy()   : NULL, domData   ? domData->getLength()   : 0u,
		    usageData ? (const uint8_t *)usageData->getBytesNoCopy() : NULL, usageData ? usageData->getLength() : 0u,
		    quirkData ? (const uint8_t *)quirkData->getBytesNoCopy() : NULL, quirkData ? quirkData->getLength() : 0u);
	}
#endif

	fLock          = IOLockAlloc();
	fChannels      = IONewZero(ChannelState, kIOQcomBbChannelCount);
	fChannelFrames = IONewZero(FrameSlot, kIOQcomBbChannelCount * kIOQcomBbChannelQueue);
	fQmux          = IONewZero(IOQcomQmuxBridge, 1u);
	fSahara        = IONewZero(IOQcomSaharaDevice, 1u);
	fPending       = IONewZero(IOQcomBbPendingTable, 1u);
	fOutScratch    = (uint8_t *)IOMallocData(kIOQcomBbFrameMax);
	fFixScratch    = (uint8_t *)IOMallocData(kIOQcomBbFixScratchSize);
	fPortCtxs       = IONewZero(PortCtx, kIOQcomBbPortCtxCount);
	fPdpClients     = IONewZero(IOQcomBbPdpClient, kIOQcomQmuxMaxClients);
	fDadStates      = IONewZero(IOQcomBbDadState, kIOQcomQmuxMaxClients);
	fImsTrips       = IONewZero(ImsTripSlot, kImsTripSlots);
	fImsRtpSessions = IONewZero(uint8_t, kIOQcomQmuxMaxClients);
	if (!fLock || !fChannels || !fChannelFrames || !fQmux || !fSahara || !fPending ||
	    !fOutScratch || !fFixScratch || !fPortCtxs || !fPdpClients ||
	    !fDadStates || !fImsTrips || !fImsRtpSessions) {
		super::stop(provider);
		return false;
	}
	for (uint32_t c = 0u; c < kIOQcomBbChannelCount; ++c) {
		fChannels[c].frames = &fChannelFrames[c * kIOQcomBbChannelQueue];
	}

	ioQcomQmuxInit(fQmux);
#if defined(SWEET_BB_HOST_TEST)
	fImsEnabled = false;
#else
	uint32_t imsArg = 1u;
	(void)PE_parse_boot_argn("sweetims", &imsArg, sizeof(imsArg));
	fImsEnabled = isFullDataEnabled() && (imsArg != 0u);
#endif
	fQmux->imsRtpEnabled = fImsEnabled ? 1u : 0u;
	ioQcomSaharaInit(fSahara, kIOQcomBbSaharaImages, 1u, 0x10000u);
	ioQcomBbPendInit(fPending);

	for (uint32_t i = 0u; i < kIOQcomQmuxMaxClients; ++i) {
		fPortCtxs[i].self      = this;
		fPortCtxs[i].localPort = kIOQcomQmuxPortBase + i;
		fPortCtxs[i].opened    = false;
	}
	for (uint32_t s = 0u; s < kIOQcomNasMuxSubs; ++s) {
		fPortCtxs[kIOQcomQmuxMaxClients + s].self      = this;
		fPortCtxs[kIOQcomQmuxMaxClients + s].localPort = kIOQcomNasMuxPortBase + s;
		fPortCtxs[kIOQcomQmuxMaxClients + s].opened    = false;
	}

	fCompleteCall = thread_call_allocate(&IOQcomBaseband::completeThreadCall, this);
	fSelfTestCall = thread_call_allocate(&IOQcomBaseband::selfTestThreadCall, this);
#if !defined(SWEET_BB_HOST_TEST)
	fWorkLoop = IOWorkLoop::workLoop();
	fPendingTimer = IOTimerEventSource::timerEventSource(this, &IOQcomBaseband::pendingTimerAction);
	if (fWorkLoop && fPendingTimer && fWorkLoop->addEventSource(fPendingTimer) == kIOReturnSuccess) {
		fPendingTimerAdded = true;
	}
	fImsTripTimer = IOTimerEventSource::timerEventSource(this, &IOQcomBaseband::imsTripTimerAction);
	if (fWorkLoop && fImsTripTimer && fWorkLoop->addEventSource(fImsTripTimer) == kIOReturnSuccess) {
		fImsTripTimerAdded = true;
	}
	fImsDadTimer = IOTimerEventSource::timerEventSource(this, &IOQcomBaseband::imsDadTimerAction);
	if (fWorkLoop && fImsDadTimer && fWorkLoop->addEventSource(fImsDadTimer) == kIOReturnSuccess) {
		fImsDadTimerAdded = true;
	}
#endif

	auto detachTimers = [&]() {
		if (fImsDadTimer && fImsDadTimerAdded && fWorkLoop) {
			fImsDadTimer->cancelTimeout();
			fWorkLoop->removeEventSource(fImsDadTimer);
			fImsDadTimerAdded = false;
		}
		if (fImsTripTimer && fImsTripTimerAdded && fWorkLoop) {
			fImsTripTimer->cancelTimeout();
			fWorkLoop->removeEventSource(fImsTripTimer);
			fImsTripTimerAdded = false;
		}
		if (fPendingTimer && fPendingTimerAdded && fWorkLoop) {
			fPendingTimer->cancelTimeout();
			fWorkLoop->removeEventSource(fPendingTimer);
			fPendingTimerAdded = false;
		}
	};

	if (!sSlot.publish(this)) {
		detachTimers();
		super::stop(provider);
		return false;
	}

#if !defined(SWEET_BB_HOST_TEST)
	/* Attach BSD pdp_ip0..3 BEFORE publishing AppleBaseband so CommCenter/configd find them immediately. */
	if (isFullDataEnabled()) {
		sweet_pdp_net_init();
		fPdpNetStarted = true;
	}
#endif

	bool allPub = publishChildServices(provider);
	if (!allPub) {
#if !defined(SWEET_BB_HOST_TEST)
		if (fPdpNetStarted) {
			sweet_pdp_net_detach();
			fPdpNetStarted = false;
		}
#endif
		detachTimers();
		sSlot.unpublish(this);
		super::stop(provider);
		return false;
	}
	IOLockLock(fLock);
	fPublished = allPub;
	IOLockUnlock(fLock);

	SWEET_LOG_INFO("SWEET BB: planID=B1 phase=publish mode=%u ims=%u services=%u/22 dt=%u cfg=%u order=ipapp,pdp,ctrl,18ch,bb\n",
	    fMode, fImsEnabled ? 1u : 0u, fServicesPublished, fDtProps, fDtConfigPresent ? 1u : 0u);

	/* Bind asynchronously to IOQcomQRTR (replays existing MPSS services immediately). */
	IOQcomQRTR *qrtr = IOQcomQRTR::copyController();
	if (qrtr) {
		attachToQrtr(qrtr);
		qrtr->release();
	} else {
		fQrtrNotifier = IOQcomQRTR::watchController(&IOQcomBaseband::qrtrReadyCb, this);
	}

#if !defined(SWEET_BB_HOST_TEST)
	static IOPMPowerState kBbPowerStates[2] = {
		{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
		{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
		  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
	};
	if (IOService *pmParent = (provider && provider->inPlane(gIOPowerPlane)) ? provider : getPMRootDomain()) {
		PMinit();
		pmParent->joinPMtree(this);
		if (registerPowerDriver(this, kBbPowerStates, 2u) == kIOReturnSuccess) {
			fPmInitialized = true;
			fPmPowerState = 1u;
		} else {
			PMstop();
		}
	}
#endif

	registerService();
	return true;
}

#if !defined(SWEET_BB_HOST_TEST)
IOReturn
IOQcomBaseband::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
	(void)whatDevice;
	if (powerStateOrdinal >= 2u) return kIOPMNoSuchState;
	if (fLock) {
		IOLockLock(fLock);
		fPmPowerState = (uint32_t)powerStateOrdinal;
		IOLockUnlock(fLock);
	}
	return kIOPMAckImplied;
}
#endif

void
IOQcomBaseband::copyBoardPolicy(IOQcomBbBoardPolicy *out)
{
	if (!out) return;
	if (!fLock) {
		ioQcomBbPolicyInitDefault(out);
		return;
	}
	IOLockLock(fLock);
	*out = fPolicy;
	IOLockUnlock(fLock);
}

void
IOQcomBaseband::handleDevicePowerToggle(bool start)
{
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
	IOLockLock(fLock);
	fControl.powered = start ? 1u : 0u;
	IOLockUnlock(fLock);
	if (!start && fChannels) {
		for (uint32_t c = 0u; c < kIOQcomBbChannelCount; ++c) {
			handleChannelAbort(c, NULL, kIOReturnAborted);
		}
	}
	SWEET_LOG_INFO("SWEET BB: planID=B7 phase=power-toggle start=%u\n", start ? 1u : 0u);
}

void
IOQcomBaseband::stop(IOService *provider)
{
	__atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
	if (fQrtrNotifier) {
		fQrtrNotifier->remove();
		fQrtrNotifier = NULL;
	}
	if (fImsDadTimer && fImsDadTimerAdded && fWorkLoop) {
		fImsDadTimer->cancelTimeout();
		fWorkLoop->removeEventSource(fImsDadTimer);
		fImsDadTimerAdded = false;
	}
	if (fImsTripTimer && fImsTripTimerAdded && fWorkLoop) {
		fImsTripTimer->cancelTimeout();
		fWorkLoop->removeEventSource(fImsTripTimer);
		fImsTripTimerAdded = false;
	}
	if (fPendingTimer && fPendingTimerAdded && fWorkLoop) {
		fPendingTimer->cancelTimeout();
		fWorkLoop->removeEventSource(fPendingTimer);
		fPendingTimerAdded = false;
	}
	if (fCompleteCall) thread_call_cancel_wait(fCompleteCall);
	if (fSelfTestCall) thread_call_cancel_wait(fSelfTestCall);

	IOQcomQRTR *qrtr = NULL;
	uint32_t watchId = 0u;
	if (fLock) {
		IOLockLock(fLock);
		qrtr = fQrtr;
		fQrtr = NULL;
		watchId = fQrtrWatchId;
		fQrtrWatchId = 0u;
		IOLockUnlock(fLock);
	}
	if (qrtr) {
		if (watchId != 0u) (void)qrtr->removeServiceWatcher(watchId);
		if (fPortCtxs) {
			for (uint32_t i = 0u; i < kIOQcomBbPortCtxCount; ++i) {
				if (fPortCtxs[i].opened) {
					(void)qrtr->closePort(fPortCtxs[i].localPort);
					fPortCtxs[i].opened = false;
				}
			}
		}
		qrtr->release();
	}

	if (fChannels && fLock) {
		for (uint32_t c = 0u; c < kIOQcomBbChannelCount; ++c) {
			handleChannelAbort(c, NULL, kIOReturnAborted);
		}
		IOLockLock(fLock);
		for (uint32_t c = 0u; c < kIOQcomBbChannelCount; ++c) {
			flushChannelLocked(c);
		}
		IOLockUnlock(fLock);
	}

	unpublishChildServices();
#if !defined(SWEET_BB_HOST_TEST)
	if (fPmInitialized) {
		fPmInitialized = false;
		PMstop();
	}
	if (fPdpNetStarted) {
		sweet_pdp_net_detach();
		fPdpNetStarted = false;
	}
#endif
	sSlot.unpublish(this);
	super::stop(provider);
}

void
IOQcomBaseband::free(void)
{
	if (fCompleteCall) { thread_call_free(fCompleteCall); fCompleteCall = NULL; }
	if (fSelfTestCall) { thread_call_free(fSelfTestCall); fSelfTestCall = NULL; }
	OSSafeReleaseNULL(fImsDadTimer);
	OSSafeReleaseNULL(fImsTripTimer);
	OSSafeReleaseNULL(fPendingTimer);
	OSSafeReleaseNULL(fWorkLoop);
	if (fImsRtpSessions) { IODelete(fImsRtpSessions, uint8_t, kIOQcomQmuxMaxClients); fImsRtpSessions = NULL; }
	if (fImsTrips)   { IODelete(fImsTrips, ImsTripSlot, kImsTripSlots); fImsTrips = NULL; }
	if (fDadStates)  { IODelete(fDadStates, IOQcomBbDadState, kIOQcomQmuxMaxClients); fDadStates = NULL; }
	if (fPdpClients) { IODelete(fPdpClients, IOQcomBbPdpClient, kIOQcomQmuxMaxClients); fPdpClients = NULL; }
	if (fPortCtxs)   { IODelete(fPortCtxs, PortCtx, kIOQcomBbPortCtxCount); fPortCtxs = NULL; }
	if (fFixScratch) { IOFreeData(fFixScratch, kIOQcomBbFixScratchSize); fFixScratch = NULL; }
	if (fOutScratch) { IOFreeData(fOutScratch, kIOQcomBbFrameMax); fOutScratch = NULL; }
	if (fPending)    { IODelete(fPending, IOQcomBbPendingTable, 1u); fPending = NULL; }
	if (fSahara)     { IODelete(fSahara, IOQcomSaharaDevice, 1u); fSahara = NULL; }
	if (fQmux)       { IODelete(fQmux, IOQcomQmuxBridge, 1u); fQmux = NULL; }
	if (fChannelFrames) { IODelete(fChannelFrames, FrameSlot, kIOQcomBbChannelCount * kIOQcomBbChannelQueue); fChannelFrames = NULL; }
	if (fChannels)   { IODelete(fChannels, ChannelState, kIOQcomBbChannelCount); fChannels = NULL; }
	if (fLock)       { IOLockFree(fLock); fLock = NULL; }
	super::free();
}

/* ---------------- QRTR Attachment & Callbacks ---------------- */

bool
IOQcomBaseband::qrtrReadyCb(void *ctx, IOQcomQRTR *qrtr)
{
	IOQcomBaseband *self = (IOQcomBaseband *)ctx;
	if (!self || !qrtr || __atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE)) return false;
	self->attachToQrtr(qrtr);
	return false; /* one-shot */
}

void
IOQcomBaseband::attachToQrtr(IOQcomQRTR *qrtr)
{
	if (!qrtr || !fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
	IOLockLock(fLock);
	if (fQrtr != NULL || fStopping) {
		IOLockUnlock(fLock);
		return;
	}
	qrtr->retain();
	fQrtr = qrtr;
	IOLockUnlock(fLock);

	uint32_t wid = 0u;
	IOReturn rc = qrtr->addServiceWatcher(0u /* wildcard */, 0u, 0u,
	    &IOQcomBaseband::qrtrServerTrampoline, this, &wid);
	IOLockLock(fLock);
	if (rc == kIOReturnSuccess) {
		fQrtrWatchId = wid;
	}
	IOLockUnlock(fLock);
	SWEET_LOG_INFO("SWEET BB: planID=B1 phase=qrtr-bind rc=%d watch=%u\n", rc, wid);
}

void
IOQcomBaseband::qrtrServerTrampoline(void *ctx, bool arrived, uint32_t service,
    uint32_t instance, uint32_t node, uint32_t port)
{
	IOQcomBaseband *self = (IOQcomBaseband *)ctx;
	if (self) self->handleQrtrServerEvent(arrived, service, instance, node, port);
}

void
IOQcomBaseband::qrtrRxTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
    const void *data, uint32_t len)
{
	PortCtx *pc = (PortCtx *)ctx;
	if (pc && pc->self) {
		pc->self->handleQrtrPacket(pc->localPort, srcNode, srcPort, (const uint8_t *)data, len);
	}
}

bool
IOQcomBaseband::ensureQrtrPortOpen(uint32_t localPort)
{
	if (!fPortCtxs || !fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return false;
	uint32_t idx = kIOQcomBbPortCtxCount;
	if (localPort >= kIOQcomQmuxPortBase && localPort < kIOQcomQmuxPortBase + kIOQcomQmuxMaxClients) {
		idx = localPort - kIOQcomQmuxPortBase;
	} else if (localPort >= kIOQcomNasMuxPortBase &&
	           localPort < kIOQcomNasMuxPortBase + kIOQcomNasMuxSubs) {
		idx = kIOQcomQmuxMaxClients + (localPort - kIOQcomNasMuxPortBase);
	}
	if (idx >= kIOQcomBbPortCtxCount) return false;

	IOQcomQRTR *qrtr = NULL;
	IOLockLock(fLock);
	if (fPortCtxs[idx].opened) {
		IOLockUnlock(fLock);
		return true;
	}
	qrtr = fQrtr;
	if (qrtr) qrtr->retain();
	IOLockUnlock(fLock);
	if (!qrtr) return false;

	uint32_t gotPort = 0u;
	IOReturn rc = qrtr->openPort(&IOQcomBaseband::qrtrRxTrampoline, &fPortCtxs[idx], &gotPort, localPort);
	qrtr->release();
	if (rc == kIOReturnSuccess || rc == kIOReturnBusy) {
		IOLockLock(fLock);
		fPortCtxs[idx].opened = true;
		IOLockUnlock(fLock);
		return true;
	}
	return false;
}

void
IOQcomBaseband::sendPendingTxUnlocked(PendingTx *tx)
{
	if (!tx || !tx->valid || !tx->data || tx->len == 0u) return;
	if (ensureQrtrPortOpen(tx->localPort)) {
		IOQcomQRTR *qrtr = NULL;
		IOLockLock(fLock);
		qrtr = fQrtr;
		if (qrtr) qrtr->retain();
		IOLockUnlock(fLock);
		if (qrtr) {
			(void)qrtr->send(tx->localPort, tx->dstNode, tx->dstPort, tx->data, tx->len);
			qrtr->release();
		}
	}
	IOFreeData(tx->data, tx->len);
	tx->data = NULL;
	tx->valid = false;
}

void
IOQcomBaseband::handleQrtrServerEvent(bool arrived, uint32_t service, uint32_t instance,
    uint32_t node, uint32_t port)
{
	if (!fLock || !fQmux || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
	/* Only bridge MPSS node 0 QMI services (< 256). */
	if (node != 0u || service == 0u || service > 0xffu) return;

	bool runTest = false;
	IOLockLock(fLock);
	if (arrived) {
		(void)ioQcomQmuxServerNew(fQmux, service, instance, node, port);
		/* Once DMS (2) and UIM (11) are present on node 0, modem QMI is ready! */
		if (ioQcomQmuxServerFind(fQmux, kIOQcomQmuxSvcDms) &&
		    ioQcomQmuxServerFind(fQmux, kIOQcomQmuxSvcUim)) {
			fModemReady = true;
			fTransportLost = false;
			if (fHelloWanted) {
				fHelloWanted = false;
				restartSaharaLocked();
			}
			if (!fSelfTestRan && !fSelfTestScheduled && fSelfTestCall) {
				fSelfTestScheduled = true;
				runTest = true;
			}
		}
	} else {
		ioQcomQmuxServerDel(fQmux, service, node, port);
	}
	IOLockUnlock(fLock);

	if (runTest) {
		thread_call_enter(fSelfTestCall);
	}
}

void
IOQcomBaseband::handleQrtrPacket(uint32_t localPort, uint32_t srcNode, uint32_t srcPort,
    const uint8_t *data, uint32_t len)
{
	if (!fLock || !fQmux || !fPending || !data || len == 0u ||
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return;
	}

	IOLockLock(fLock);
	/* 1. Upstream NAS mux port (0x4210 + sub) */
	if (localPort >= kIOQcomNasMuxPortBase &&
	    localPort < kIOQcomNasMuxPortBase + kIOQcomNasMuxSubs) {
		bool triggerBandClamp = false;
		bool logVopsFlip = false;
		uint16_t vopsMsgId = 0u;
		bool logImsPrefSms = false;
		uint16_t imsPrefMsgId = 0u;
		uint8_t imsPrefMode = 0u;
		const uint8_t sub = (uint8_t)(localPort - kIOQcomNasMuxPortBase);
		const IOQcomQmuxServer *nasSrv = ioQcomQmuxServerFind(fQmux, kIOQcomQmuxSvcNas);
		if (nasSrv && nasSrv->node == srcNode && nasSrv->port == srcPort &&
		    len >= kIOQcomQmuxSduHdrLen && kIOQcomQmuxHdrLen + len <= kIOQcomBbFrameMax) {
			if (data[0] == kIOQcomQmuxTypeResponse && len <= kIOQcomBbFixScratchSize) {
				memcpy(fFixScratch, data, len);
				uint8_t ch = 0u, cid = 0u;
				if (ioQcomNasMuxMatchResponse(fQmux, sub, fFixScratch, len, &ch, &cid)) {
					if (fImsEnabled && ioQcomBbImsRewriteNasVops(fFixScratch, len)) {
						fImsVopsFlips++;
						if (!fImsVopsLogged) {
							fImsVopsLogged = true;
							logVopsFlip = true;
							vopsMsgId = ioQcomQmuxRd16(fFixScratch + 3u);
						}
					} else if (fImsEnabled && ioQcomBbImsEnableSmsInNasPref(fFixScratch, len, &imsPrefMode)) {
						logImsPrefSms = true;
						imsPrefMsgId = ioQcomQmuxRd16(fFixScratch + 3u);
					}
					recordQmiResponseErrLocked(kIOQcomQmuxSvcNas, fFixScratch, len);
					ioQcomQmuxWriteHeader(fOutScratch, len, kIOQcomQmuxSvcNas, cid);
					memcpy(fOutScratch + kIOQcomQmuxHdrLen, fFixScratch, len);
					const uint32_t chIdx = (ch == 0u) ? kIOQcomBbChQmux1 : kIOQcomBbChQmux2;
					pushChannelFrameLocked(chIdx, fOutScratch, kIOQcomQmuxHdrLen + len);
					fQmuxRxCount++;
				}
			} else if (data[0] == kIOQcomQmuxTypeIndication) {
				const uint16_t indMsg = ioQcomQmuxRd16(data + 3u);
				const uint32_t now = nowMs();
				if (indMsg == 0x0051u) {
					fNasSigIndCount++;
				} else if (indMsg == 0x0068u) {
					uint32_t l1 = 0u, l2 = 0u, l3 = 0u;
					const uint8_t *v1 = ioQcomDataFindTlv(data, len, 0x01u, &l1);
					const uint8_t *v2 = ioQcomDataFindTlv(data, len, 0x02u, &l2);
					const uint8_t *v3 = ioQcomDataFindTlv(data, len, 0x03u, &l3);
					SWEET_LOG_INFO("SWEET BB: planID=B2 phase=nas-rej rif=%u dom=%u cause=%u\n",
					    (v1 && l1 >= 1u) ? (unsigned)v1[0] : 255u,
					    (v2 && l2 >= 1u) ? (unsigned)v2[0] : 255u,
					    (v3 && l3 >= 1u) ? (unsigned)v3[0] : 255u);
				}
				/*
				 * Event-driven, zero-race band + PS_ONLY + DATA_CENTRIC enforcement:
				 * Whenever policyman announces SYS_SEL_PREF_IND (0x0034) with uncalibrated LTE bands
				 * outside LM-G850UM att_home_rf_bands (checking both 8B TLV 0x15 and 32B extended
				 * TLV 0x23), or reverts srv_domain != PS_ONLY or usage != DATA_CENTRIC, trigger
				 * power-cycle-only NAS 0x0033 clamp (rate-limited >= 2s, capped at 4 attempts per
				 * LPM/SSR cycle to prevent any 0x0033<->0x0034 ping-pong).
				 */
				if (indMsg == 0x0034u) {
					uint32_t l15 = 0u, l23 = 0u, l18 = 0u, l1f = 0u;
					const uint8_t *v15 = ioQcomDataFindTlv(data, len, 0x15u, &l15);
					const uint8_t *v23 = ioQcomDataFindTlv(data, len, 0x23u, &l23);
					const uint8_t *v18 = ioQcomDataFindTlv(data, len, 0x18u, &l18);
					const uint8_t *v1f = ioQcomDataFindTlv(data, len, 0x1fu, &l1f);
					const bool needClamp = ioQcomBbPolicyNeedsSysSelClamp(
					    &fPolicy, v15, l15, v23, l23, v18, l18, v1f, l1f);
					if (needClamp && fClampAttempts < 4u &&
					    (fLastClampMs == 0u || (now - fLastClampMs) >= 2000u)) {
						fLastClampMs = now;
						fClampAttempts++;
						fPostRegClamped = true;
						triggerBandClamp = true;
					}
				} else if ((fPolicy.quirkFlags & kIOQcomBbQuirkLteBandClamp) != 0u &&
				           !fPostRegClamped && fClampAttempts < 4u) {
					if (indMsg == 0x0024u) {
						uint32_t svl = 0u;
						const uint8_t *sv = ioQcomDataFindTlv(data, len, 0x01u, &svl);
						if (sv && svl >= 1u && sv[0] == 1u) {
							fLastClampMs = now;
							fClampAttempts++;
							fPostRegClamped = true;
							triggerBandClamp = true;
						}
					} else if (indMsg == 0x004eu) {
						uint32_t lvl = 0u;
						const uint8_t *lv = ioQcomDataFindTlv(data, len, 0x14u, &lvl);
						if (lv && lvl >= 1u && lv[0] == 2u) {
							fLastClampMs = now;
							fClampAttempts++;
							fPostRegClamped = true;
							triggerBandClamp = true;
						}
					}
				}
				/* Broadcast NAS indication to all active NAS clients bound to `sub`. */
				bool indVopsFlipped = false;
				bool indPrefSmsFlipped = false;
				for (uint32_t i = 0u; i < kIOQcomQmuxMaxClients; ++i) {
					const IOQcomQmuxClient &c = fQmux->client[i];
					if (!c.used || c.channel >= kIOQcomQmuxChannels ||
					    c.service != kIOQcomQmuxSvcNas || fQmux->nasSub[i] != sub) {
						continue;
					}
					ioQcomQmuxWriteHeader(fOutScratch, len, kIOQcomQmuxSvcNas, c.cid);
					memcpy(fOutScratch + kIOQcomQmuxHdrLen, data, len);
					if (fImsEnabled && ioQcomBbImsRewriteNasVops(fOutScratch + kIOQcomQmuxHdrLen, len)) {
						indVopsFlipped = true;
					} else if (fImsEnabled &&
					    ioQcomBbImsEnableSmsInNasPref(fOutScratch + kIOQcomQmuxHdrLen, len, &imsPrefMode)) {
						indPrefSmsFlipped = true;
					}
					const uint32_t chIdx = (c.channel == 0u) ? kIOQcomBbChQmux1 : kIOQcomBbChQmux2;
					pushChannelFrameLocked(chIdx, fOutScratch, kIOQcomQmuxHdrLen + len);
					fQmuxRxCount++;
				}
				if (indVopsFlipped) {
					fImsVopsFlips++;
					if (!fImsVopsLogged) {
						fImsVopsLogged = true;
						logVopsFlip = true;
						vopsMsgId = indMsg;
					}
				}
				if (indPrefSmsFlipped) {
					logImsPrefSms = true;
					imsPrefMsgId = indMsg;
				}
			}
		}
		IOLockUnlock(fLock);
		if (logVopsFlip) {
			SWEET_LOG_INFO("SWEET BB: planID=B6 phase=vops-flip msg=0x%04x tlv=0x21 0->1\n",
			    (unsigned)vopsMsgId);
		}
		if (logImsPrefSms) {
			SWEET_LOG_INFO("SWEET BB: planID=B6 phase=ims-pref-sms msg=0x%04x mode=%u 0x1->0x3\n",
			    (unsigned)imsPrefMsgId, (unsigned)imsPrefMode);
		}
#if !defined(SWEET_BB_HOST_TEST)
		if (triggerBandClamp) {
			IOQcomPIL *pil = IOQcomPIL::copyController();
			if (pil) {
				pil->requestPostOnlineBandClamp();
				pil->release();
			}
		}
#else
		(void)triggerBandClamp;
#endif
		return;
	}

	/* 2. Standard per-client QRTR port (0x4100 + slot) */
	bool needPdpUpdate = false;
	bool logWdaResp = false;
	bool wdaQmapOk = false;
	uint32_t wdaDlMax = 0u;
	bool armDadTimer = false;
	bool logDadArm = false;
	uint32_t dadArmCid = 0u, dadArmMux = 0u, dadArmKind = 0u, dadArmCands = 0u;
	bool logCallSmsRx = false;
	uint8_t csRxSvc = 0u, csRxType = 0u;
	uint16_t csRxMsg = 0u;
	bool logDmsFallback = false;
	bool logDmsMdnFix = false;
	const IOQcomQmuxResult r = ioQcomQmuxFromModem(fQmux, localPort, srcNode, srcPort,
	    data, len, fOutScratch, kIOQcomBbFrameMax);
	if (r.kind == kIOQcomQmuxToHost) {
		const uint32_t chIdx = (r.channel == 0u) ? kIOQcomBbChQmux1 : kIOQcomBbChQmux2;
		uint32_t outLen = r.len;
		if (fImsEnabled && r.service == kIOQcomQmuxSvcDms) {
			uint32_t patchedLen = outLen;
			if ((fPolicy.quirkFlags & kIOQcomBbQuirkZeroImeiFallback) != 0u) {
				patchedLen = ioQcomBbImsPatchDmsDeviceIds(
				    fOutScratch, outLen, kIOQcomBbFrameMax, "000000000000000");
			}
			if (patchedLen > outLen) {
				outLen = patchedLen;
				fImsDmsFallbacks++;
				if (!fImsDmsLogged) {
					fImsDmsLogged = true;
					logDmsFallback = true;
				}
			} else {
				bool mdnRewrote = false;
				const uint32_t mdnLen = ioQcomBbImsFixDmsVoiceNumber(
				    fOutScratch, outLen, &mdnRewrote);
				if (mdnRewrote) {
					outLen = mdnLen;
					logDmsMdnFix = true;
				}
			}
		}
		/* Push modem frame from fOutScratch FIRST before any helper reuses fOutScratch! */
		pushChannelFrameLocked(chIdx, fOutScratch, outLen);
		fQmuxRxCount++;
		if (data[0] == kIOQcomQmuxTypeResponse && len >= kIOQcomQmuxSduHdrLen) {
			recordQmiResponseErrLocked(r.service, data, len);
			const uint16_t txn = ioQcomQmuxRd16(data + 1);
			(void)ioQcomBbPendAnswer(fPending, localPort, txn, NULL);
			if (r.service == kIOQcomQmuxSvcUim) {
				handleUimSniffResponseLocked(localPort, txn, data, len);
			}
			if (r.service == kIOQcomQmuxSvcWda &&
			    ioQcomQmuxRd16(data + 3u) == kIOQcomWdaSetDataFormat) {
				logWdaResp = true;
				wdaQmapOk = ioQcomBbWdaRespIsQmapV1(data, len, &wdaDlMax);
			}
		}
		if ((r.service == kIOQcomQmuxSvcVoice || r.service == kIOQcomQmuxSvcWms) &&
		    len >= kIOQcomQmuxSduHdrLen) {
			const uint16_t rxMsg = ioQcomQmuxRd16(data + 3u);
			if (data[0] == kIOQcomQmuxTypeIndication ||
			    (r.service == kIOQcomQmuxSvcVoice && (rxMsg == 0x0020u || rxMsg == 0x0021u || rxMsg == 0x0022u)) ||
			    (r.service == kIOQcomQmuxSvcWms && rxMsg == 0x0020u)) {
				logCallSmsRx = true;
				csRxSvc = r.service;
				csRxType = data[0];
				csRxMsg = rxMsg;
			}
		}
		if (r.service == kIOQcomQmuxSvcWds && isFullDataEnabled()) {
			observeWdsLocked(localPort, r.channel, r.cid, data, len, &needPdpUpdate);
			if (fImsEnabled && fDadStates && localPort >= kIOQcomQmuxPortBase) {
				const uint32_t slot = localPort - kIOQcomQmuxPortBase;
				if (slot < kIOQcomQmuxMaxClients && len >= kIOQcomQmuxSduHdrLen) {
					const uint16_t wMsg = ioQcomQmuxRd16(data + 3u);
					if (data[0] == kIOQcomQmuxTypeResponse &&
					    wMsg == kIOQcomImsWdsGetRuntimeSettings) {
						IOQcomBbDadState *d = &fDadStates[slot];
						const bool elig = ioQcomBbDadCapture2d(d, data, len);
						const IOQcomBbPdpClient &pc = fPdpClients[slot];
						if (elig && pc.active && pc.family == 6u &&
						    pc.mux >= 1u && pc.mux <= kIOQcomBbPdpMaxIfaces &&
						    !d->armed && !d->firstSent) {
							d->armed = true;
							d->retries = 0u;
							d->nextFireMs = nowMs() + kIOQcomImsDadDelayMs;
							armDadTimer = true;
							logDadArm = true;
							dadArmCid = r.cid;
							dadArmMux = pc.mux;
							dadArmKind = d->imsKind;
							dadArmCands = d->candCount;
						}
					} else if (data[0] == kIOQcomQmuxTypeIndication &&
					    wMsg == kIOQcomImsWdsPktSvcStatus &&
					    !fPdpClients[slot].active) {
						ioQcomBbDadReset(&fDadStates[slot]);
					}
				}
			}
		}

		/* WDS Start Network (0x0020) 3GPP/MobileIP failure -> synthesize WDS 0x0022 indication! */
		if (r.service == kIOQcomQmuxSvcWds && data[0] == kIOQcomQmuxTypeResponse) {
			uint8_t indTlvs[32];
			const uint32_t ilen = ioQcomBbSynthWdsFailureIndTlvs(r.service, data, len,
			    0u, indTlvs, (uint32_t)sizeof(indTlvs));
			if (ilen > 0u) {
				const uint32_t m = ioQcomQmuxBuildIndication(kIOQcomWdsPacketSvcStatus,
				    kIOQcomQmuxSvcWds, r.cid, indTlvs, ilen, fOutScratch, kIOQcomBbFrameMax);
				if (m > 0u) pushChannelFrameLocked(chIdx, fOutScratch, m);
			}
		}
	}
	IOLockUnlock(fLock);

	if (logWdaResp) {
		SWEET_LOG_INFO("SWEET BB: planID=B4 phase=wda-resp qmap=%u dlMax=%u\n",
		    wdaQmapOk ? 1u : 0u, wdaDlMax);
	}
	if (logCallSmsRx) {
		SWEET_LOG_INFO("SWEET BB: planID=B6 phase=qmi-rx svc=0x%02x type=%u msg=0x%04x\n",
		    (unsigned)csRxSvc, (unsigned)csRxType, (unsigned)csRxMsg);
	}
	if (logDadArm) {
		SWEET_LOG_INFO("SWEET BB: planID=B6 phase=ims-dad-arm cid=%u mux=%u kind=%u cands=%u\n",
		    dadArmCid, dadArmMux, dadArmKind, dadArmCands);
	}
	if (logDmsFallback) {
		SWEET_LOG_INFO("SWEET BB: planID=B6 phase=dms-imei-fallback len=%u\n",
		    (unsigned)kIOQcomImsDmsImeiLen);
	}
	if (logDmsMdnFix) {
		SWEET_LOG_INFO("SWEET BB: planID=B6 phase=dms-mdn-fix err=0x%02x\n",
		    (unsigned)kIOQcomImsQmiErrNotProvisioned);
	}
	if (needPdpUpdate) {
		updatePdpInterfaces();
	}
#if !defined(SWEET_BB_HOST_TEST)
	if (armDadTimer && fImsDadTimer && fImsDadTimerAdded && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		fImsDadTimer->setTimeoutMS(kIOQcomImsDadDelayMs);
	}
#else
	(void)armDadTimer;
#endif
}

/* ---------------- Channel Queues & Lock-Free Async Completion ---------------- */

void
IOQcomBaseband::pushChannelFrameLocked(uint32_t chIdx, const uint8_t *data, uint32_t len)
{
	if (!fChannels || chIdx >= kIOQcomBbChannelCount || !data || len == 0u || len > kIOQcomBbFrameMax) {
		return;
	}
	ChannelState &ch = fChannels[chIdx];
	if (ch.count >= kIOQcomBbChannelQueue) {
		/* Drop oldest frame to keep latest indications flowing. */
		FrameSlot &old = ch.frames[ch.head];
		if (old.data) IOFreeData(old.data, old.len);
		old.data = NULL;
		old.len = 0u;
		ch.head = (ch.head + 1u) % kIOQcomBbChannelQueue;
		ch.count--;
		ch.framesDropped++;
	}
	uint8_t *copy = (uint8_t *)IOMallocData(len);
	if (!copy) {
		ch.framesDropped++;
		return;
	}
	memcpy(copy, data, len);
	const uint32_t tail = (ch.head + ch.count) % kIOQcomBbChannelQueue;
	ch.frames[tail].data = copy;
	ch.frames[tail].len  = len;
	ch.count++;
	ch.framesOut++;
	if (ch.readsWaiting > 0u && fCompleteCall) {
		thread_call_enter(fCompleteCall);
	}
#if !defined(SWEET_BB_HOST_TEST)
	IOLockWakeup(fLock, &ch, false);
#endif
}

bool
IOQcomBaseband::popChannelFrameLocked(uint32_t chIdx, FrameSlot *out)
{
	if (!fChannels || chIdx >= kIOQcomBbChannelCount || !out) return false;
	ChannelState &ch = fChannels[chIdx];
	if (ch.count == 0u) return false;
	*out = ch.frames[ch.head];
	ch.frames[ch.head].data = NULL;
	ch.frames[ch.head].len = 0u;
	ch.head = (ch.head + 1u) % kIOQcomBbChannelQueue;
	ch.count--;
	return true;
}

void
IOQcomBaseband::flushChannelLocked(uint32_t chIdx)
{
	if (!fChannels || chIdx >= kIOQcomBbChannelCount) return;
	FrameSlot fs = {};
	while (popChannelFrameLocked(chIdx, &fs)) {
		if (fs.data) IOFreeData(fs.data, fs.len);
	}
}

bool
IOQcomBaseband::armPendingTimerLocked(void)
{
#if !defined(SWEET_BB_HOST_TEST)
	if (fPendingTimer && fPendingTimerAdded && !fPendingTimerArmed && !fStopping) {
		fPendingTimerArmed = true;
		return true;
	}
#endif
	return false;
}

void
IOQcomBaseband::restartSaharaLocked(void)
{
	if (!fSahara) return;
	ioQcomSaharaInit(fSahara, kIOQcomBbSaharaImages, 1u, 0x10000u);
	IOQcomSaharaOut o;
	memset(&o, 0, sizeof(o));
	ioQcomSaharaStart(fSahara, &o);
	for (uint32_t i = 0u; i < o.count; ++i) {
		pushChannelFrameLocked(kIOQcomBbChSahara, o.data[i], o.len[i]);
	}
}

void
IOQcomBaseband::completeThreadCall(thread_call_param_t p0, thread_call_param_t)
{
	IOQcomBaseband *self = (IOQcomBaseband *)p0;
	if (self) self->drainAsyncCompletions();
}

void
IOQcomBaseband::imsTripTimerAction(OSObject *owner, IOTimerEventSource *sender)
{
	(void)sender;
	IOQcomBaseband *self = (IOQcomBaseband *)owner;
	if (self) self->drainImsTrips();
}

void
IOQcomBaseband::imsDadTimerAction(OSObject *owner, IOTimerEventSource *sender)
{
	(void)sender;
	IOQcomBaseband *self = (IOQcomBaseband *)owner;
	if (self) self->runImsDadTimer();
}

void
IOQcomBaseband::queueImsTripLocked(uint32_t chIdx, const uint8_t *frame, uint32_t len, bool *armTripOut)
{
	if (!frame || len == 0u) return;
#if defined(SWEET_BB_HOST_TEST)
	(void)armTripOut;
	pushChannelFrameLocked(chIdx, frame, len);
	return;
#else
	if (!fImsTripTimer || !fImsTripTimerAdded || !fImsTrips || len > sizeof(fImsTrips[0].frame) ||
	    fImsTripCount >= kImsTripSlots || fStopping) {
		pushChannelFrameLocked(chIdx, frame, len);
		return;
	}
	const uint32_t tail = (fImsTripHead + fImsTripCount) % kImsTripSlots;
	fImsTrips[tail].chIdx = chIdx;
	fImsTrips[tail].len   = len;
	memcpy(fImsTrips[tail].frame, frame, len);
	if (fImsTripCount++ == 0u && armTripOut) {
		*armTripOut = true;
	}
#endif
}

void
IOQcomBaseband::flushImsTripsLocked(void)
{
	if (!fImsTrips) return;
	while (fImsTripCount > 0u) {
		ImsTripSlot &t = fImsTrips[fImsTripHead];
		if (t.len > 0u) {
			pushChannelFrameLocked(t.chIdx, t.frame, t.len);
			t.len = 0u;
		}
		fImsTripHead = (fImsTripHead + 1u) % kImsTripSlots;
		fImsTripCount--;
	}
}

void
IOQcomBaseband::drainImsTrips(void)
{
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
	IOLockLock(fLock);
	flushImsTripsLocked();
	IOLockUnlock(fLock);
}

void
IOQcomBaseband::runImsDadTimer(void)
{
#if !defined(SWEET_BB_HOST_TEST)
	if (!fLock || !fQmux || !fPdpClients || !fDadStates || !fOutScratch ||
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return;
	}
	/* Snapshot pdp_ip0..3 global IPv6 ifaddrs strictly OUTSIDE fLock (Z_WAITOK). */
	uint8_t snap[kIOQcomBbPdpMaxIfaces][kIOQcomImsDadMaxIfAddrs][17];
	uint32_t snapN[kIOQcomBbPdpMaxIfaces] = {};
	for (uint32_t u = 0u; u < kIOQcomBbPdpMaxIfaces; ++u) {
		snapN[u] = sweet_pdp_net_copy_v6_addrs(u, snap[u], kIOQcomImsDadMaxIfAddrs);
	}

	bool rearm = false;
	uint32_t sentTotal = 0u;
	uint32_t lastCid = 0u, lastMux = 0u, lastIfN = 0u, lastRetries = 0u;
	uint16_t firstTxn = 0u, lastTxn = 0u;

	IOLockLock(fLock);
	if (fImsEnabled && !fStopping) {
		const uint32_t now = nowMs();
		for (uint32_t slot = 0u; slot < kIOQcomQmuxMaxClients; ++slot) {
			IOQcomBbDadState *d = &fDadStates[slot];
			if (!d->armed) continue;
			const IOQcomQmuxClient &qc = fQmux->client[slot];
			const IOQcomBbPdpClient &pc = fPdpClients[slot];
			if (!qc.used || qc.service != kIOQcomQmuxSvcWds || qc.channel >= kIOQcomQmuxChannels ||
			    !pc.active || pc.family != 6u || pc.mux < 1u || pc.mux > kIOQcomBbPdpMaxIfaces) {
				ioQcomBbDadReset(d);
				continue;
			}
			if ((int32_t)(now - d->nextFireMs) < 0) {
				rearm = true;
				continue;
			}
			const uint32_t unit = pc.mux - 1u;
			for (uint32_t k = 0u; k < snapN[unit]; ++k) {
				(void)ioQcomBbDadAddCand(d, snap[unit][k], snap[unit][k][16]);
			}
			const uint32_t chIdx = (qc.channel == 0u) ? kIOQcomBbChQmux1 : kIOQcomBbChQmux2;
			for (uint32_t i = 0u; i < d->candCount; ++i) {
				if (ioQcomBbDadWasSent(d, d->cand[i])) continue;
				if (++fImsDadTxn == 0u) fImsDadTxn = 1u;
				const uint32_t m = ioQcomBbDadBuildInd(qc.cid, fImsDadTxn, d->cand[i],
				    fOutScratch, kIOQcomBbFrameMax);
				if (m > 0u) {
					pushChannelFrameLocked(chIdx, fOutScratch, m);
					ioQcomBbDadMarkSent(d, d->cand[i]);
					fImsDadSent++;
					sentTotal++;
					if (firstTxn == 0u) firstTxn = fImsDadTxn;
					lastTxn = fImsDadTxn;
					lastCid = qc.cid;
					lastMux = pc.mux;
					lastIfN = snapN[unit];
					lastRetries = d->retries;
				}
			}
			d->firstSent = true;
			if (snapN[unit] == 0u && d->retries < kIOQcomImsDadRetryMax) {
				d->retries++;
				d->nextFireMs = now + kIOQcomImsDadDelayMs;
				rearm = true;
			} else {
				d->armed = false;
			}
		}
	}
	IOLockUnlock(fLock);

	if (sentTotal > 0u) {
		SWEET_LOG_INFO("SWEET BB: planID=B6 phase=ims-dad cid=%u mux=%u sent=%u ifv6=%u retry=%u txn=%u..%u\n",
		    lastCid, lastMux, sentTotal, lastIfN, lastRetries, (unsigned)firstTxn, (unsigned)lastTxn);
	}
	if (rearm && fImsDadTimer && fImsDadTimerAdded && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		fImsDadTimer->setTimeoutMS(kIOQcomImsDadDelayMs);
	}
#endif
}

void
IOQcomBaseband::drainAsyncCompletions(void)
{
	if (!fLock || !fChannels) return;
	for (;;) {
		AsyncReadSlot rd;
		FrameSlot fs = {};
		bool found = false;
		memset(&rd, 0, sizeof(rd));

		IOLockLock(fLock);
		for (uint32_t c = 0u; c < kIOQcomBbChannelCount && !found; ++c) {
			ChannelState &ch = fChannels[c];
			if (ch.readsWaiting == 0u || ch.count == 0u) continue;
			rd = ch.reads[0];
			ch.readsWaiting--;
			if (ch.readsWaiting > 0u) {
				memmove(&ch.reads[0], &ch.reads[1], ch.readsWaiting * sizeof(AsyncReadSlot));
			}
			found = popChannelFrameLocked(c, &fs);
		}
		IOLockUnlock(fLock);
		if (!found) return;

#if !defined(SWEET_BB_HOST_TEST)
		IOReturn res = kIOReturnSuccess;
		io_user_reference_t arg[1] = { 0ULL };
		IOMemoryDescriptor *md = (IOMemoryDescriptor *)rd.memDesc;
		if (md) {
			const uint32_t n = (fs.len < rd.len) ? fs.len : rd.len;
			arg[0] = md->writeBytes(0, fs.data, n);
			if (fs.len > rd.len) res = kIOReturnOverrun;
			md->complete();
			md->release();
		}
		OSAsyncReference64 ref;
		memcpy(ref, rd.asyncRef, sizeof(ref));
		(void)IOQcomBbAsyncHelper::send64(ref, res, arg, 1u);
#endif
		if (fs.data) IOFreeData(fs.data, fs.len);
	}
}

void
IOQcomBaseband::pendingTimerAction(OSObject *owner, IOTimerEventSource *sender)
{
	IOQcomBaseband *self = (IOQcomBaseband *)owner;
	if (!self || !self->fLock) return;
	self->sweepExpiredPending(self->nowMs());

	bool keepRunning = false;
	IOLockLock(self->fLock);
	self->fPendingTimerArmed = false;
	if (!self->fStopping && self->fPending && self->fPending->activeCount > 0u) {
		keepRunning = true;
		self->fPendingTimerArmed = true;
	}
	IOLockUnlock(self->fLock);
	if (keepRunning && sender) {
		sender->setTimeoutMS(1000u);
	}
}

void
IOQcomBaseband::sweepExpiredPending(uint32_t nowMsVal)
{
	if (!fLock || !fPending || !fOutScratch) return;
	IOLockLock(fLock);
	IOQcomBbPendingEntry exp = {};
	while (ioQcomBbPendTakeExpired(fPending, nowMsVal, &exp)) {
		const uint32_t chIdx = (exp.channel == 0u) ? kIOQcomBbChQmux1 : kIOQcomBbChQmux2;
		const uint32_t m = ioQcomQmuxBuildServiceMsg(kIOQcomQmuxTypeResponse,
		    exp.txn, exp.msgId, exp.service, exp.cid, kIOQcomQmuxErrInternal,
		    NULL, 0u, fOutScratch, kIOQcomBbFrameMax);
		if (m > 0u) pushChannelFrameLocked(chIdx, fOutScratch, m);
	}
	IOLockUnlock(fLock);
}

/* ---------------- Board Control, Channel Ops & Private Services ---------------- */

int32_t
IOQcomBaseband::handleBoardControlCall(uint32_t selector, const uint64_t *in, uint32_t nin,
    uint64_t *out, uint32_t *nout)
{
	if (!fLock || !fQmux || !fPending) return kIOQcomBbCtrlBadArg;
	IOLockLock(fLock);
	int32_t rc = ioQcomBbCtrlCall(&fControl, selector, in, nin, out, nout);
	bool resetPdp = false;
	if (rc == kIOQcomBbCtrlOk && ioQcomBbCtrlIsModemRestartTrigger(selector, in, nin)) {
		fBootImageSent = false;
		fHelloWanted = false;
		flushChannelLocked(kIOQcomBbChSahara);
		flushChannelLocked(kIOQcomBbChQmux1);
		flushChannelLocked(kIOQcomBbChQmux2);
		fBspActRegistered = false;
		for (uint32_t i = 0u; i < kIOQcomQmuxMaxClients; ++i) {
			if (fQmux->client[i].used && fQmux->client[i].channel < kIOQcomQmuxChannels) {
				ioQcomBbPendForgetPort(fPending, kIOQcomQmuxPortBase + i);
			}
		}
		if (fPdpClients) {
			memset(fPdpClients, 0, kIOQcomQmuxMaxClients * sizeof(IOQcomBbPdpClient));
			resetPdp = true;
		}
		if (fDadStates) {
			memset(fDadStates, 0, kIOQcomQmuxMaxClients * sizeof(IOQcomBbDadState));
		}
		if (fImsRtpSessions) {
			memset(fImsRtpSessions, 0, kIOQcomQmuxMaxClients);
		}
		fImsTripHead = 0u;
		fImsTripCount = 0u;
		(void)ioQcomQmuxResetHostClients(fQmux);
	}
	IOLockUnlock(fLock);
#if !defined(SWEET_BB_HOST_TEST)
	if (resetPdp) sweet_pdp_net_reset_all();
#else
	(void)resetPdp;
#endif
	return rc;
}

IOReturn
IOQcomBaseband::handleChannelOpen(uint32_t chIdx, void *owner)
{
	if (!fLock || !fChannels || chIdx >= kIOQcomBbChannelCount) return kIOReturnBadArgument;
	IOLockLock(fLock);
	ChannelState &ch = fChannels[chIdx];
	const bool ok = (ch.owner == NULL || ch.owner == owner);
	bool logOpen = false;
	bool logHold = false;
	if (ok) {
		ch.owner = owner;
		if (ch.opens++ == 0u) logOpen = true;
		if (chIdx == kIOQcomBbChSahara && fBootImageSent) {
			fBootImageSent = false;
			if (fModemReady) restartSaharaLocked();
			else {
				fHelloWanted = true;
				logHold = true;
			}
		}
	}
	IOLockUnlock(fLock);
	if (logOpen) {
		SWEET_LOG_INFO("SWEET BB: planID=B2 phase=ch-open ch=%s idx=%u ready=%u\n",
		    kIOQcomBbChannels[chIdx].protocol, chIdx, fModemReady ? 1u : 0u);
	}
	if (logHold) {
		SWEET_LOG_INFO("SWEET BB: planID=B2 phase=sahara-hold reason=modem-not-ready\n");
	}
	return ok ? kIOReturnSuccess : kIOReturnExclusiveAccess;
}

void
IOQcomBaseband::handleChannelClose(uint32_t chIdx, void *owner)
{
	if (!fLock || !fChannels || chIdx >= kIOQcomBbChannelCount) return;
	handleChannelAbort(chIdx, owner, kIOReturnAborted);
	IOLockLock(fLock);
	if (fChannels[chIdx].owner == owner) {
		fChannels[chIdx].owner = NULL;
	}
	IOLockUnlock(fLock);
}

void
IOQcomBaseband::handleChannelSendImage(uint32_t chIdx, uint64_t bytes)
{
	if (!fLock || chIdx >= kIOQcomBbChannelCount) return;
	bool logImg = false;
	IOLockLock(fLock);
	if (chIdx == kIOQcomBbChPbl) {
		fBootImageSent = true;
		if ((fMilestoneLogged & 1u) == 0u) {
			fMilestoneLogged |= 1u;
			logImg = true;
		}
	}
	IOLockUnlock(fLock);
	if (logImg) {
		SWEET_LOG_INFO("SWEET BB: planID=B2 phase=bhi-image ch=%s bytes=%llu\n",
		    kIOQcomBbChannels[chIdx].protocol, (unsigned long long)bytes);
	}
}

IOReturn
IOQcomBaseband::handleChannelReadAsync(uint32_t chIdx, void *owner, const void *asyncRef,
    uint32_t asyncRefCount, void *memDesc, uint32_t len)
{
	if (!fLock || !fChannels || chIdx >= kIOQcomBbChannelCount) return kIOReturnBadArgument;
	AsyncReadSlot rd;
	memset(&rd, 0, sizeof(rd));
	if (asyncRef && asyncRefCount > 0u) {
		uint32_t n = (asyncRefCount < 8u) ? asyncRefCount : 8u;
		memcpy(rd.asyncRef, asyncRef, (size_t)n * sizeof(uint64_t));
	}
	rd.memDesc = memDesc;
	rd.len     = len;
	rd.owner   = owner;

	IOLockLock(fLock);
	ChannelState &ch = fChannels[chIdx];
	if (ch.readsWaiting >= kIOQcomBbChannelReads) {
		IOLockUnlock(fLock);
		return kIOReturnNoResources;
	}
	ch.reads[ch.readsWaiting++] = rd;
	if (ch.count > 0u && fCompleteCall) {
		thread_call_enter(fCompleteCall);
	}
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomBaseband::handleChannelReadSync(uint32_t chIdx, void *owner, uint8_t **dataOut, uint32_t *lenOut)
{
	if (!fLock || !fChannels || chIdx >= kIOQcomBbChannelCount || !dataOut || !lenOut) {
		return kIOReturnBadArgument;
	}
	*dataOut = NULL;
	*lenOut = 0u;
#if !defined(SWEET_BB_HOST_TEST)
	uint64_t deadline = 0ULL;
	clock_interval_to_deadline(kIOQcomBbSyncReadSecs, kSecondScale, &deadline);
#endif
	IOLockLock(fLock);
	ChannelState &ch = fChannels[chIdx];
	int waited = 0;
#if !defined(SWEET_BB_HOST_TEST)
	waited = THREAD_AWAKENED;
	while (ch.count == 0u && ch.owner == owner && !fStopping && waited == THREAD_AWAKENED) {
		waited = IOLockSleepDeadline(fLock, &ch, deadline, THREAD_INTERRUPTIBLE);
	}
#else
	(void)ch; (void)owner; (void)waited;
#endif
	FrameSlot fs = {};
	bool got = popChannelFrameLocked(chIdx, &fs);
	IOLockUnlock(fLock);
	if (!got || !fs.data) {
#if !defined(SWEET_BB_HOST_TEST)
		return (waited == THREAD_TIMED_OUT) ? kIOReturnTimeout : kIOReturnAborted;
#else
		return kIOReturnTimeout;
#endif
	}
	*dataOut = fs.data;
	*lenOut  = fs.len;
	return kIOReturnSuccess;
}

void
IOQcomBaseband::handleChannelAbort(uint32_t chIdx, void *owner, IOReturn reason)
{
	if (!fLock || !fChannels || chIdx >= kIOQcomBbChannelCount) return;
	AsyncReadSlot ended[kIOQcomBbChannelReads];
	uint32_t n = 0u;
	IOLockLock(fLock);
	ChannelState &ch = fChannels[chIdx];
	for (uint32_t i = 0u; i < ch.readsWaiting;) {
		if (owner == NULL || ch.reads[i].owner == owner) {
			ended[n++] = ch.reads[i];
			ch.readsWaiting--;
			if (i < ch.readsWaiting) {
				memmove(&ch.reads[i], &ch.reads[i + 1u],
				    (ch.readsWaiting - i) * sizeof(AsyncReadSlot));
			}
		} else {
			++i;
		}
	}
#if !defined(SWEET_BB_HOST_TEST)
	IOLockWakeup(fLock, &ch, false);
#endif
	IOLockUnlock(fLock);

	for (uint32_t i = 0u; i < n; ++i) {
#if !defined(SWEET_BB_HOST_TEST)
		IOMemoryDescriptor *md = (IOMemoryDescriptor *)ended[i].memDesc;
		if (md) { md->complete(); md->release(); }
		OSAsyncReference64 ref;
		memcpy(ref, ended[i].asyncRef, sizeof(ref));
		io_user_reference_t zero[1] = { 0ULL };
		(void)IOQcomBbAsyncHelper::send64(ref, reason, zero, 1u);
#else
		(void)reason;
#endif
	}
}

bool
IOQcomBaseband::isFullDataEnabled(void) const
{
#if defined(SWEET_BB_HOST_TEST)
	return (fMode >= kIOQcomBbModeFullData);
#else
	return (fMode >= kIOQcomBbModeFullData) ||
	       (fMode >= kIOQcomBbModeControl && IOQcomIPA::bootMode() >= 2u);
#endif
}

void
IOQcomBaseband::observeWdsLocked(uint32_t localPort, uint8_t qmuxCh, uint8_t cid,
    const uint8_t *sdu, uint32_t len, bool *changedOut)
{
	if (!fPdpClients || localPort < kIOQcomQmuxPortBase) return;
	const uint32_t slot = localPort - kIOQcomQmuxPortBase;
	if (slot >= kIOQcomQmuxMaxClients) return;
	const uint32_t ownerTag = 1u + (uint32_t)cid + ((uint32_t)qmuxCh << 8);
	if (fPdpClients[slot].ownerTag != ownerTag) {
		ioQcomBbPdpClientReset(&fPdpClients[slot], ownerTag);
	}
	if (ioQcomBbPdpObserveWds(&fPdpClients[slot], sdu, len) && changedOut) {
		*changedOut = true;
	}
}

void
IOQcomBaseband::updatePdpInterfaces(void)
{
#if !defined(SWEET_BB_HOST_TEST)
	if (!fLock || !fPdpClients || !fQmux) return;
	uint32_t active[kIOQcomBbPdpMaxIfaces] = {};
	IOLockLock(fLock);
	for (uint32_t i = 0u; i < kIOQcomQmuxMaxClients; ++i) {
		const IOQcomQmuxClient &qc = fQmux->client[i];
		const uint32_t tag = 1u + (uint32_t)qc.cid + ((uint32_t)qc.channel << 8);
		if (!qc.used || qc.service != kIOQcomQmuxSvcWds || fPdpClients[i].ownerTag != tag) {
			ioQcomBbPdpClientReset(&fPdpClients[i], 0u);
		}
	}
	for (uint32_t m = 0u; m < kIOQcomBbPdpMaxIfaces; ++m) {
		active[m] = ioQcomBbPdpActiveFamilies(fPdpClients, kIOQcomQmuxMaxClients, m + 1u);
	}
	IOLockUnlock(fLock);
	for (uint32_t m = 0u; m < kIOQcomBbPdpMaxIfaces; ++m) {
		sweet_pdp_net_set_families(m, active[m]);
	}
#endif
}

void
IOQcomBaseband::sendBspActivationIndLocked(void)
{
	if (!fBspActRegistered || !fOutScratch) return;
	uint8_t tlvs[64];
	const uint32_t tlen = ioQcomBspBuildActivationTlvs(tlvs, (uint32_t)sizeof(tlvs),
	    fHasIccid ? fIccid : NULL, fHasImsi ? fImsi : NULL);
	if (tlen == 0u) return;
	const uint32_t m = ioQcomQmuxBuildIndication(kIOQcomBspActivationReg, kIOQcomQmuxSvcBsp,
	    fBspActCid, tlvs, tlen, fOutScratch, kIOQcomBbFrameMax);
	if (m > 0u) {
		const uint32_t chIdx = (fBspActChannel == 0u) ? kIOQcomBbChQmux1 : kIOQcomBbChQmux2;
		pushChannelFrameLocked(chIdx, fOutScratch, m);
		fBspActivations++;
	}
}

void
IOQcomBaseband::handlePrivateServiceLocked(uint32_t chIdx, const IOQcomQmuxResult &r,
    const uint8_t *sdu, ImsPrivLog *logOut, bool *armTripOut)
{
	const uint16_t msg = ioQcomQmuxRd16(sdu + 3);

	/* 0. B6 VoLTE / IMS AP-side private services: AUDIO (0xe1) & IMSRTP (0x28), 5 ms delayed trip. */
	if (fImsEnabled && r.service == kIOQcomImsSvcAudio) {
		uint8_t ev = 0u, sess = 0u;
		if (ioQcomBbImsHandleAudio(sdu, r.len, &ev, &sess)) {
			const uint32_t m = ioQcomQmuxAnswerRequest(sdu, r.service, r.cid, 0u,
			    NULL, 0u, fOutScratch, kIOQcomBbFrameMax);
			if (m > 0u) queueImsTripLocked(chIdx, fOutScratch, m, armTripOut);
			fImsAudioOk++;
			if (logOut && ev < 16u && (fImsAudioSeenMask & (1u << ev)) == 0u) {
				fImsAudioSeenMask |= (uint16_t)(1u << ev);
				*logOut = { true, 1u, msg, 0u, ev, sess };
			}
			return;
		}
	}
	if (fImsEnabled && r.service == kIOQcomImsSvcRtp) {
		const uint32_t slot = (r.localPort >= kIOQcomQmuxPortBase &&
		    r.localPort < kIOQcomQmuxPortBase + kIOQcomQmuxMaxClients)
		    ? (r.localPort - kIOQcomQmuxPortBase) : 0u;
		uint8_t *sessPtr = fImsRtpSessions ? &fImsRtpSessions[slot] : nullptr;
		uint16_t qmiErr = kIOQcomQmuxErrNotSupported;
		uint8_t indTlvs[32];
		uint32_t indLen = 0u;
		bool sendInd = false;
		ioQcomBbImsHandleRtp(sdu, r.len, sessPtr, &qmiErr, indTlvs, (uint32_t)sizeof(indTlvs),
		    &indLen, &sendInd);
		const uint32_t m = ioQcomQmuxAnswerRequest(sdu, r.service, r.cid, qmiErr,
		    NULL, 0u, fOutScratch, kIOQcomBbFrameMax);
		if (m > 0u) queueImsTripLocked(chIdx, fOutScratch, m, armTripOut);
		if (sendInd && indLen > 0u) {
			const uint32_t mi = ioQcomQmuxBuildIndication(msg, r.service, r.cid,
			    indTlvs, indLen, fOutScratch, kIOQcomBbFrameMax);
			if (mi > 0u) queueImsTripLocked(chIdx, fOutScratch, mi, armTripOut);
		}
		if (qmiErr == 0u) fImsRtpOk++;
		if (logOut && msg < 128u) {
			const uint64_t bit = 1ULL << (msg & 63u);
			if ((fImsRtpSeenMask[msg >> 6] & bit) == 0ULL) {
				fImsRtpSeenMask[msg >> 6] |= bit;
				*logOut = { true, 2u, msg, qmiErr, (uint8_t)(sendInd ? 1u : 0u), r.cid };
			}
		}
		return;
	}

	/* 1. Apple BSP (0xe2) */
	if (r.service == kIOQcomQmuxSvcBsp) {
		if (msg == kIOQcomBspActivationReg) {
			fBspActRegistered = true;
			fBspActChannel    = r.channel;
			fBspActCid        = r.cid;
			const uint32_t m = ioQcomQmuxAnswerRequest(sdu, r.service, r.cid, 0u,
			    NULL, 0u, fOutScratch, kIOQcomBbFrameMax);
			if (m > 0u) pushChannelFrameLocked(chIdx, fOutScratch, m);
			sendBspActivationIndLocked();
			return;
		}
		if (msg == kIOQcomBspChipInfo) {
			uint8_t tlvs[16];
			const uint32_t tlen = ioQcomBspBuildChipInfoTlvs(kIOQcomBbMav17ChipId,
			    kIOQcomBbSynthSerial, tlvs, (uint32_t)sizeof(tlvs));
			const uint32_t m = ioQcomQmuxAnswerRequest(sdu, r.service, r.cid, 0u,
			    tlvs, tlen, fOutScratch, kIOQcomBbFrameMax);
			if (m > 0u) pushChannelFrameLocked(chIdx, fOutScratch, m);
			return;
		}
		if (msg == kIOQcomBspSendFile) {
			IOQcomBspFileSeg seg = {};
			if (ioQcomBspParseFileSeg(sdu, r.len, &seg)) {
				uint8_t ansTlvs[16];
				const uint32_t alen = ioQcomBspBuildFileSegAnswerTlvs(&seg, ansTlvs, (uint32_t)sizeof(ansTlvs));
				const uint32_t m = ioQcomQmuxAnswerRequest(sdu, r.service, r.cid, 0u,
				    ansTlvs, alen, fOutScratch, kIOQcomBbFrameMax);
				if (m > 0u) pushChannelFrameLocked(chIdx, fOutScratch, m);
				if ((uint32_t)seg.segment + 1u == (uint32_t)seg.count) {
					uint8_t indTlvs[16];
					const uint32_t ilen = ioQcomBspBuildFileDoneIndTlvs(&seg, indTlvs, (uint32_t)sizeof(indTlvs));
					const uint32_t mi = ioQcomQmuxBuildIndication(kIOQcomBspFileStatusInd,
					    kIOQcomQmuxSvcBsp, r.cid, indTlvs, ilen, fOutScratch, kIOQcomBbFrameMax);
					if (mi > 0u) pushChannelFrameLocked(chIdx, fOutScratch, mi);
				}
				return;
			}
		}
		if (msg == kIOQcomBspSetConfig) {
			const uint32_t m = ioQcomQmuxAnswerRequest(sdu, r.service, r.cid, 0u,
			    NULL, 0u, fOutScratch, kIOQcomBbFrameMax);
			if (m > 0u) pushChannelFrameLocked(chIdx, fOutScratch, m);
			return;
		}
	}

	/* 2. Apple RFS (0x2c) — prevents 9s RFS sync watchdog reset! */
	if (r.service == kIOQcomQmuxSvcRfs) {
		if (msg == kIOQcomRfsEnableInds) {
			const uint32_t m = ioQcomQmuxAnswerRequest(sdu, r.service, r.cid, 0u,
			    NULL, 0u, fOutScratch, kIOQcomBbFrameMax);
			if (m > 0u) pushChannelFrameLocked(chIdx, fOutScratch, m);
			return;
		}
		if (msg == kIOQcomRfsSync) {
			uint8_t tlvs[16];
			const uint32_t tlen = ioQcomRfsBuildNothingToSyncTlvs(tlvs, (uint32_t)sizeof(tlvs));
			const uint32_t m = ioQcomQmuxAnswerRequest(sdu, r.service, r.cid,
			    kIOQcomQmuxErrNoEffect, tlvs, tlen, fOutScratch, kIOQcomBbFrameMax);
			if (m > 0u) pushChannelFrameLocked(chIdx, fOutScratch, m);
			fRfsSyncs++;
			return;
		}
	}

	/* Default private reply: QMI_ERR_NOT_SUPPORTED. */
	const uint32_t m = ioQcomQmuxAnswerRequest(sdu, r.service, r.cid,
	    kIOQcomQmuxErrNotSupported, NULL, 0u, fOutScratch, kIOQcomBbFrameMax);
	if (m > 0u) pushChannelFrameLocked(chIdx, fOutScratch, m);
}

void
IOQcomBaseband::recordQmiResponseErrLocked(uint8_t svc, const uint8_t *sdu, uint32_t len)
{
	if (!sdu || len < kIOQcomQmuxSduHdrLen + 7u || sdu[0] != kIOQcomQmuxTypeResponse) return;
	uint32_t rlen = 0u;
	const uint8_t *rv = ioQcomDataFindTlv(sdu, len, 0x02u, &rlen);
	if (!rv || rlen < 4u) return;
	const uint16_t res = ioQcomQmuxRd16(rv);
	const uint16_t err = ioQcomQmuxRd16(rv + 2u);
	if (res == 0u && err == 0u) return;
	const uint16_t msg = ioQcomQmuxRd16(sdu + 3u);
	fQmiErrTotal++;
	for (uint32_t i = 0u; i < fQmiErrUnique && i < kQmiErrRingCap; ++i) {
		if (fQmiErrRing[i].svc == svc && fQmiErrRing[i].msg == msg && fQmiErrRing[i].err == err) {
			if (fQmiErrRing[i].count < 65535u) fQmiErrRing[i].count++;
			return;
		}
	}
	if (fQmiErrUnique < kQmiErrRingCap) {
		fQmiErrRing[fQmiErrUnique++] = { svc, msg, err, 1u };
	}
}

void
IOQcomBaseband::copyQmiErrSummary(char *out, uint32_t cap)
{
	if (!out || cap == 0u) return;
	out[0] = '\0';
	if (!fLock) return;
	IOLockLock(fLock);
	uint32_t pos = 0u;
	int n = snprintf(out, cap, "sigInd=%u strip=%u n03ok=%u wdsG=%u bindOk=%u ims=%u:%u/%u/%u/%u/%u tot=%u uniq=%u ",
	    fNasSigIndCount, fTlvsStripped, fNas03LocalOk, fWdsGated, fWdsBindLocalOk,
	    fImsEnabled ? 1u : 0u, fImsVopsFlips, fImsDadSent, fImsRtpOk, fImsAudioOk,
	    fImsDmsFallbacks, fQmiErrTotal, fQmiErrUnique);
	if (n > 0 && (uint32_t)n < cap) pos = (uint32_t)n;
	const uint32_t cnt = (fQmiErrUnique < kQmiErrRingCap) ? fQmiErrUnique : kQmiErrRingCap;
	for (uint32_t i = 0u; i < cnt && pos + 20u < cap; ++i) {
		const QmiErrEntry &e = fQmiErrRing[i];
		n = snprintf(out + pos, cap - pos, "%s%x:%x=%u(%u)",
		    (i == 0u) ? "" : ",", (unsigned)e.svc, (unsigned)e.msg,
		    (unsigned)e.err, (unsigned)e.count);
		if (n > 0 && pos + (uint32_t)n < cap) pos += (uint32_t)n;
	}
	IOLockUnlock(fLock);
}

void
IOQcomBaseband::handleUimSniffRequestLocked(uint32_t localPort, uint16_t txn,
    const uint8_t *sdu, uint32_t len)
{
	const uint32_t fid = ioQcomUimSniffReadFileId(sdu, len);
	if (fid != kIOQcomEfIccid && fid != kIOQcomEfImsi) return;
	for (uint32_t i = 0u; i < 8u; ++i) {
		if (!fUimSniff[i].used) {
			fUimSniff[i] = { true, localPort, txn, (uint16_t)fid };
			return;
		}
	}
	fUimSniff[0] = { true, localPort, txn, (uint16_t)fid };
}

void
IOQcomBaseband::handleUimSniffResponseLocked(uint32_t localPort, uint16_t txn,
    const uint8_t *sdu, uint32_t len)
{
	uint16_t fid = 0u;
	for (uint32_t i = 0u; i < 8u; ++i) {
		if (fUimSniff[i].used && fUimSniff[i].localPort == localPort && fUimSniff[i].txn == txn) {
			fid = fUimSniff[i].fileId;
			fUimSniff[i].used = false;
			break;
		}
	}
	if (fid == 0u) return;
	uint8_t raw[16];
	const uint32_t rlen = ioQcomUimSniffReadContent(sdu, len, raw, (uint32_t)sizeof(raw));
	if (rlen == 0u) return;
	bool updated = false;
	if (fid == kIOQcomEfIccid && ioQcomBbIccidFromEf(raw, rlen, fIccid)) {
		fHasIccid = true;
		updated = true;
	} else if (fid == kIOQcomEfImsi && ioQcomBbImsiFromEf(raw, rlen, fImsi)) {
		fHasImsi = true;
		updated = true;
	}
	if (updated && fBspActRegistered) {
		sendBspActivationIndLocked();
	}
}

void
IOQcomBaseband::seedSimIdentity(const uint8_t *iccidReadOrder, bool hasIccid,
    const uint8_t *imsiReadOrder, bool hasImsi)
{
	if (!fLock) return;
	IOLockLock(fLock);
	if (hasIccid && iccidReadOrder) {
		memcpy(fIccid, iccidReadOrder, kIOQcomBbIccidBytes);
		fHasIccid = true;
	}
	if (hasImsi && imsiReadOrder) {
		memcpy(fImsi, imsiReadOrder, kIOQcomBbImsiBytes);
		fHasImsi = true;
	}
	if (fBspActRegistered && (hasIccid || hasImsi)) {
		sendBspActivationIndLocked();
	}
	IOLockUnlock(fLock);
}

void
IOQcomBaseband::handleChannelWrite(uint32_t chIdx, const uint8_t *data, uint32_t len)
{
	if (!fLock || !fChannels || !fQmux || !fSahara || !fPending ||
	    !fOutScratch || !fFixScratch || chIdx >= kIOQcomBbChannelCount || !data || len == 0u) {
		return;
	}

	PendingTx tx = {};
	const uint32_t now = nowMs();

	IOLockLock(fLock);
	fChannels[chIdx].framesIn++;

	/* 1. Fake Sahara channel */
	if (chIdx == kIOQcomBbChSahara) {
		const IOQcomSaharaState prevSt = fSahara->state;
		for (uint32_t at = 0u; at < len && fSahara->state != kIOQcomSaharaFailed;) {
			IOQcomSaharaOut o;
			memset(&o, 0, sizeof(o));
			const uint32_t used = ioQcomSaharaReceive(fSahara, data + at, len - at, &o);
			for (uint32_t i = 0u; i < o.count; ++i) {
				pushChannelFrameLocked(kIOQcomBbChSahara, o.data[i], o.len[i]);
			}
			if (used == 0u) break;
			at += used;
		}
		const IOQcomSaharaState newSt = fSahara->state;
		bool logSah = (prevSt != newSt && (newSt == kIOQcomSaharaFinished || newSt == kIOQcomSaharaFailed));
		IOLockUnlock(fLock);
		if (logSah) {
			SWEET_LOG_INFO("SWEET BB: planID=B2 phase=sahara-done state=%u imgs=%u\n",
			    (uint32_t)newSt, fSahara->imageIndex);
		}
		return;
	}

	/* 2. Non-QMUX auxiliary channels (diag/at/refs/etc.) are accepted & counted. */
	if (chIdx != kIOQcomBbChQmux1 && chIdx != kIOQcomBbChQmux2) {
		IOLockUnlock(fLock);
		return;
	}

	/* During MPSS SSR transport loss, drop silently so ABM's ATCS handles clean reset. */
	if (fTransportLost) {
		IOLockUnlock(fLock);
		return;
	}

	const uint32_t qmuxCh = (chIdx == kIOQcomBbChQmux1) ? 0u : 1u;
	fQmuxTxCount++;
	bool logMilestone = false;
	uint32_t milestoneKind = 0u;
	uint32_t milestoneVal = 0u;
	bool logDmsOp = false;
	uint32_t dmsReqMode = 0u, dmsSentMode = 0u;
	ImsPrivLog privLog = {};
	bool armPending = false;
	bool armImsTrip = false;
	bool logCallSmsTx = false;
	uint8_t csTxSvc = 0u;
	uint16_t csTxMsg = 0u;
	const IOQcomQmuxResult r = ioQcomQmuxFromHost(fQmux, qmuxCh, data, len,
	    fOutScratch, kIOQcomBbFrameMax);

	switch (r.kind) {
	case kIOQcomQmuxToHost:
		if (r.len > 0u) pushChannelFrameLocked(chIdx, fOutScratch, r.len);
		if ((fMilestoneLogged & 2u) == 0u && len >= 10u && data[4] == 0u) {
			fMilestoneLogged |= 2u;
			logMilestone = true;
			milestoneKind = 1u;
			milestoneVal = ioQcomQmuxRd16(data + 8);
		}
		break;

	case kIOQcomQmuxPrivate:
		handlePrivateServiceLocked(chIdx, r, data + kIOQcomQmuxHdrLen, &privLog, &armImsTrip);
		if ((fMilestoneLogged & 4u) == 0u && r.service == kIOQcomQmuxSvcBsp) {
			fMilestoneLogged |= 4u;
			logMilestone = true;
			milestoneKind = 2u;
			milestoneVal = ioQcomQmuxRd16(data + kIOQcomQmuxHdrLen + 3u);
		} else if ((fMilestoneLogged & 8u) == 0u && r.service == kIOQcomQmuxSvcRfs) {
			fMilestoneLogged |= 8u;
			logMilestone = true;
			milestoneKind = 3u;
			milestoneVal = ioQcomQmuxRd16(data + kIOQcomQmuxHdrLen + 3u);
		}
		break;

	case kIOQcomQmuxToModem: {
		const uint8_t *sdu = data + kIOQcomQmuxHdrLen;
		uint32_t slen = r.len;
		const uint16_t msg = ioQcomQmuxRd16(sdu + 3);

		/* Local shims: Apple vendor reporting 0x555b, UIM 0x006e, PDC 0x0027, WDS 0x0028 profile 255. */
		if (ioQcomBbIsVendorReporting(r.service, sdu, slen) ||
		    (r.service == kIOQcomQmuxSvcUim && msg == kIOQcomUimMapProvSession) ||
		    ioQcomWdsIsProfile255Modify(r.service, sdu, slen)) {
			const uint32_t m = ioQcomQmuxAnswerRequest(sdu, r.service, r.cid, 0u,
			    NULL, 0u, fOutScratch, kIOQcomBbFrameMax);
			if (m > 0u) pushChannelFrameLocked(chIdx, fOutScratch, m);
			break;
		}
		if (r.service == kIOQcomQmuxSvcPdc && msg == kIOQcomPdcActivateConfig) {
			const uint32_t m = ioQcomQmuxAnswerRequest(sdu, r.service, r.cid, 0u,
			    NULL, 0u, fOutScratch, kIOQcomBbFrameMax);
			if (m > 0u) pushChannelFrameLocked(chIdx, fOutScratch, m);
			uint8_t indTlvs[32];
			const uint32_t ilen = ioQcomPdcBuildRefreshIndTlvs(sdu, slen, indTlvs, (uint32_t)sizeof(indTlvs));
			if (ilen > 0u) {
				const uint32_t mi = ioQcomQmuxBuildIndication(kIOQcomPdcActivateConfig,
				    kIOQcomQmuxSvcPdc, r.cid, indTlvs, ilen, fOutScratch, kIOQcomBbFrameMax);
				if (mi > 0u) pushChannelFrameLocked(chIdx, fOutScratch, mi);
			}
			break;
		}
		/* SIM/control-only mode (sweetbb==2, before B3/B4 IPA):
		 * 1) WDA 0x0020 (SetDataFormat), WDS 0x00a2 (BindMuxDataPort), QOS 0x002b (BindDataPort):
		 *    answer locally with SUCCESS so CommCenter finishes data-mux setup without arming an
		 *    uninitialized Embedded IPA {4, 1} DL path on MPSS (prevents ipa_dl_opt_lte.c:550 SSR)
		 *    and without spin-retrying on NOT_SUPPORTED.
		 * 2) WDS 0x0020 (StartNetwork): answer with QMI_ERR_CALL_FAILED (0x000e) + permanent 3GPP
		 *    ESM #33 (REQUESTED_SERVICE_OPTION_NOT_SUBSCRIBED) + WDS 0x0022 DISCONNECTED indication
		 *    so CommCenter backs off cleanly instead of spin-retrying 250x/s! */
		if (!isFullDataEnabled()) {
			if (r.service == kIOQcomQmuxSvcWda && msg == kIOQcomWdaSetDataFormat) {
				fWdsBindLocalOk++;
				const uint8_t wdaOkTlvs[] = {
					0x11u, 4u, 0u, 2u, 0u, 0u, 0u, /* link_prot = IP (2) */
					0x12u, 4u, 0u, 0u, 0u, 0u, 0u, /* ul_data_aggregation_protocol = disabled */
					0x13u, 4u, 0u, 0u, 0u, 0u, 0u, /* dl_data_aggregation_protocol = disabled */
				};
				const uint32_t m = ioQcomQmuxAnswerRequest(sdu, r.service, r.cid, 0u,
				    wdaOkTlvs, (uint32_t)sizeof(wdaOkTlvs), fOutScratch, kIOQcomBbFrameMax);
				if (m > 0u) pushChannelFrameLocked(chIdx, fOutScratch, m);
				break;
			}
			if ((r.service == kIOQcomQmuxSvcWds && msg == kIOQcomWdsBindMuxDataPort) ||
			    (r.service == kIOQcomQmuxSvcQos && msg == kIOQcomQosBindDataPort)) {
				fWdsBindLocalOk++;
				const uint32_t m = ioQcomQmuxAnswerRequest(sdu, r.service, r.cid, 0u,
				    NULL, 0u, fOutScratch, kIOQcomBbFrameMax);
				if (m > 0u) pushChannelFrameLocked(chIdx, fOutScratch, m);
				break;
			}
			if (r.service == kIOQcomQmuxSvcWds && msg == kIOQcomWdsStartNetwork) {
				fWdsGated++;
				const uint8_t callFailTlvs[] = {
					0x10u, 2u, 0u, 0x01u, 0x00u,               /* call_end_reason = UNSPECIFIED */
					0x11u, 4u, 0u, 0x06u, 0x00u, 0x21u, 0x00u, /* verbose: 3GPP(6), ESM #33 NOT_SUBSCRIBED */
				};
				const uint32_t m = ioQcomQmuxAnswerRequest(sdu, r.service, r.cid,
				    0x000eu /* QMI_ERR_CALL_FAILED */,
				    callFailTlvs, (uint32_t)sizeof(callFailTlvs), fOutScratch, kIOQcomBbFrameMax);
				if (m > 0u) pushChannelFrameLocked(chIdx, fOutScratch, m);
				const uint8_t indTlvs[] = {
					0x01u, 2u, 0u, 0x01u, 0x00u,               /* status = DISCONNECTED, reconfig = 0 */
					0x10u, 2u, 0u, 0x01u, 0x00u,               /* call_end_reason = UNSPECIFIED */
					0x11u, 4u, 0u, 0x06u, 0x00u, 0x21u, 0x00u, /* verbose: 3GPP(6), ESM #33 */
				};
				const uint32_t mi = ioQcomQmuxBuildIndication(kIOQcomWdsPacketSvcStatus,
				    kIOQcomQmuxSvcWds, r.cid, indTlvs, (uint32_t)sizeof(indTlvs),
				    fOutScratch, kIOQcomBbFrameMax);
				if (mi > 0u) pushChannelFrameLocked(chIdx, fOutScratch, mi);
				break;
			}
		}

		/* NAS (0x03) multiplexer onto <= 2 upstream QRTR ports + Apple TLV strip + 0x55xx reject. */
		if (r.service == kIOQcomQmuxSvcNas) {
			if (msg >= 0x5500u && msg <= 0x55ffu) {
				const uint32_t m = ioQcomQmuxAnswerRequest(sdu, r.service, r.cid,
				    kIOQcomQmuxErrInvalidQmiCmd, NULL, 0u, fOutScratch, kIOQcomBbFrameMax);
				if (m > 0u) pushChannelFrameLocked(chIdx, fOutScratch, m);
				break;
			}
			bool cachedSub = false;
			uint32_t cleanLen = 0u;
			uint32_t stripped = 0u;
			const uint32_t slot = r.localPort - kIOQcomQmuxPortBase;
			const uint32_t muxPort = ioQcomNasMuxPrepareTx(fQmux, slot, qmuxCh, r.cid,
			    sdu, slen, now, fFixScratch, kIOQcomBbFixScratchSize,
			    &cachedSub, &cleanLen, &stripped);
			fTlvsStripped += stripped;
			if (cachedSub) {
				if (msg == 0x0003u) fNas03LocalOk++;
				const uint32_t m = ioQcomQmuxAnswerRequest(sdu, r.service, r.cid, 0u,
				    NULL, 0u, fOutScratch, kIOQcomBbFrameMax);
				if (m > 0u) pushChannelFrameLocked(chIdx, fOutScratch, m);
				break;
			}
			if (muxPort != 0u && cleanLen >= kIOQcomQmuxSduHdrLen) {
				uint8_t *buf = (uint8_t *)IOMallocData(cleanLen);
				if (buf) {
					memcpy(buf, fFixScratch, cleanLen);
					tx = { true, muxPort, r.node, r.port, cleanLen, buf };
				}
			}
			break;
		}

		/* Outbound Apple >=0x80 TLV strip on WDS (independent pre-step so B3/B4 sweetbb=3
		 * endpoint rewriting on WDS 0x00a2 also sees cleaned TLVs!), then SM8150 Embedded IPA
		 * {4, 1} endpoint rewrite, then DMS RESET/OFFLINE -> LPM rewrite. */
		if (r.service == kIOQcomQmuxSvcWds && slen <= kIOQcomBbFixScratchSize) {
			uint32_t stripped = 0u;
			const uint32_t wlen = ioQcomBbStripAppleTlvs(kIOQcomQmuxSvcWds, sdu, slen,
			    fFixScratch, kIOQcomBbFixScratchSize, &stripped);
			if (wlen >= kIOQcomQmuxSduHdrLen && stripped > 0u) {
				sdu = fFixScratch;
				slen = wlen;
				fTlvsStripped += stripped;
			}
			if (fImsEnabled && (fPolicy.quirkFlags & kIOQcomBbQuirkImsIpv6Only) != 0u &&
			    msg == kIOQcomImsWdsStartNetwork && slen <= kIOQcomBbFixScratchSize) {
				if (sdu != fFixScratch) memcpy(fFixScratch, sdu, slen);
				if (ioQcomBbImsPrepareWdsStart(fFixScratch, slen)) {
					sdu = fFixScratch;
					fImsWdsV6Rewrites++;
				}
			} else if (fImsEnabled && msg == kIOQcomImsWdsStopNetwork &&
			    fDadStates && r.localPort >= kIOQcomQmuxPortBase) {
				const uint32_t slot = r.localPort - kIOQcomQmuxPortBase;
				if (slot < kIOQcomQmuxMaxClients) ioQcomBbDadReset(&fDadStates[slot]);
			}
		}
		if ((r.service == kIOQcomQmuxSvcVoice && (msg == 0x0020u || msg == 0x0021u || msg == 0x0022u)) ||
		    (r.service == kIOQcomQmuxSvcWms && msg == 0x0020u)) {
			logCallSmsTx = true;
			csTxSvc = r.service;
			csTxMsg = msg;
		}
		if (r.service == kIOQcomQmuxSvcWda && msg == kIOQcomWdaSetDataFormat) {
			uint8_t *wdaDst = (sdu == fFixScratch) ? fOutScratch : fFixScratch;
			const uint32_t wdaCap = (sdu == fFixScratch) ? kIOQcomBbFrameMax : kIOQcomBbFixScratchSize;
			const uint32_t wlen = ioQcomBbSanitizeWdaSetDataFormat(r.service, sdu, slen,
			    wdaDst, wdaCap);
			if (wlen > 0u) {
				if (wdaDst != fFixScratch && wlen <= kIOQcomBbFixScratchSize) {
					memcpy(fFixScratch, wdaDst, wlen);
				}
				sdu = fFixScratch;
				slen = wlen;
				fEndpointFixes++;
			}
		} else if (r.service == kIOQcomQmuxSvcWds || r.service == kIOQcomQmuxSvcQos ||
		    r.service == kIOQcomQmuxSvcWda) {
			/* Use fOutScratch as temporary destination when sdu already aliases fFixScratch. */
			uint8_t *epDst = (sdu == fFixScratch) ? fOutScratch : fFixScratch;
			const uint32_t epCap = (sdu == fFixScratch) ? kIOQcomBbFrameMax : kIOQcomBbFixScratchSize;
			const IOQcomEndpointFixResult efix = ioQcomBbRewriteEndpoint(r.service, sdu, slen,
			    epDst, epCap);
			if (efix.len > 0u) {
				if (epDst != fFixScratch && efix.len <= kIOQcomBbFixScratchSize) {
					memcpy(fFixScratch, epDst, efix.len);
				}
				sdu = fFixScratch;
				slen = efix.len;
				fEndpointFixes++;
			}
		} else if (slen <= kIOQcomBbFixScratchSize) {
			memcpy(fFixScratch, sdu, slen);
			const uint32_t origMode = ioQcomBbRewriteDmsResetMode(r.service, fFixScratch, slen);
			if (origMode != 0u) {
				sdu = fFixScratch;
				fDmsRewrites++;
				logDmsOp = true;
				dmsReqMode = origMode;
				dmsSentMode = kIOQcomDmsModeLowPower;
				fPostRegClamped = false;
				fLastClampMs = 0u;
				fClampAttempts = 0u;
			} else if (r.service == kIOQcomQmuxSvcDms && msg == kIOQcomDmsSetOpMode) {
				uint32_t mlen = 0u;
				const uint8_t *mv = ioQcomDataFindTlv(fFixScratch, slen, 0x01u, &mlen);
				if (mv && mlen == 1u) {
					logDmsOp = true;
					dmsReqMode = mv[0];
					dmsSentMode = mv[0];
					if (mv[0] == kIOQcomDmsModeLowPower) {
						fPostRegClamped = false;
						fLastClampMs = 0u;
						fClampAttempts = 0u;
					}
				}
			}
		}

		if (r.service == kIOQcomQmuxSvcUim) {
			handleUimSniffRequestLocked(r.localPort, ioQcomQmuxRd16(sdu + 1), sdu, slen);
		} else if (r.service == kIOQcomQmuxSvcWds && isFullDataEnabled()) {
			observeWdsLocked(r.localPort, (uint8_t)qmuxCh, r.cid, sdu, slen, NULL);
		}

		/* Track in 8s pending guard; if table full, answer immediately with QMI_ERR_INTERNAL. */
		if (!ioQcomBbPendAdd(fPending, r.localPort, qmuxCh, r.cid, r.service,
		        ioQcomQmuxRd16(sdu + 1), msg, now)) {
			const uint32_t m = ioQcomQmuxAnswerRequest(sdu, r.service, r.cid,
			    kIOQcomQmuxErrInternal, NULL, 0u, fOutScratch, kIOQcomBbFrameMax);
			if (m > 0u) pushChannelFrameLocked(chIdx, fOutScratch, m);
			break;
		}
		if (armPendingTimerLocked()) armPending = true;

		uint8_t *buf = (uint8_t *)IOMallocData(slen);
		if (buf) {
			memcpy(buf, sdu, slen);
			tx = { true, r.localPort, r.node, r.port, slen, buf };
		}
		break;
	}

	case kIOQcomQmuxDrop:
	default:
		break;
	}
	IOLockUnlock(fLock);

#if !defined(SWEET_BB_HOST_TEST)
	/* Arm IOTimerEventSources strictly OUTSIDE fLock to prevent workLoopGate <-> fLock inversion. */
	if (armPending && fPendingTimer && fPendingTimerAdded && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		fPendingTimer->setTimeoutMS(1000u);
	}
	if (armImsTrip && fImsTripTimer && fImsTripTimerAdded && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		fImsTripTimer->setTimeoutMS(kIOQcomImsTripDelayMs);
	}
#else
	(void)armPending;
	(void)armImsTrip;
#endif

	if (logMilestone) {
		SWEET_LOG_INFO("SWEET BB: planID=B2 phase=qmux-first kind=%u msg=0x%x ch=%u\n",
		    milestoneKind, milestoneVal, qmuxCh);
	}
	if (logDmsOp) {
		SWEET_LOG_INFO("SWEET BB: planID=B2 phase=dms-opmode req=%u sent=%u\n",
		    dmsReqMode, dmsSentMode);
	}
	if (privLog.log) {
		if (privLog.kind == 1u) {
			SWEET_LOG_INFO("SWEET BB: planID=B6 phase=audio-e1 msg=0x%04x ev=%u sess=%u err=0\n",
			    (unsigned)privLog.msgId, (unsigned)privLog.a, (unsigned)privLog.b);
		} else if (privLog.kind == 2u) {
			SWEET_LOG_INFO("SWEET BB: planID=B6 phase=imsrtp msg=0x%04x err=0x%x ind=%u cid=%u\n",
			    (unsigned)privLog.msgId, (unsigned)privLog.err,
			    (unsigned)privLog.a, (unsigned)privLog.b);
		}
	}
	if (logCallSmsTx) {
		SWEET_LOG_INFO("SWEET BB: planID=B6 phase=qmi-tx svc=0x%02x msg=0x%04x\n",
		    (unsigned)csTxSvc, (unsigned)csTxMsg);
	}

	/* Perform QRTR port open + send strictly OUTSIDE fLock! */
	if (tx.valid) {
		sendPendingTxUnlocked(&tx);
	}
#if !defined(SWEET_BB_HOST_TEST)
	if (logDmsOp && dmsSentMode == kIOQcomDmsModeLowPower) {
		IOQcomPIL *pil = IOQcomPIL::copyController();
		if (pil) {
			pil->requestPostOnlineBandClamp(300u);
			pil->release();
		}
	}
#endif
}

void
IOQcomBaseband::onModemSsrBeforeShutdown(void)
{
	if (!fLock || !fQmux || !fPending) return;
	IOLockLock(fLock);
	fTransportLost = true;
	fModemReady = false;
	fSsrResets++;
	fPostRegClamped = false;
	fLastClampMs = 0u;
	fClampAttempts = 0u;
	if (fPdpClients) {
		memset(fPdpClients, 0, kIOQcomQmuxMaxClients * sizeof(IOQcomBbPdpClient));
	}
	if (fDadStates) {
		memset(fDadStates, 0, kIOQcomQmuxMaxClients * sizeof(IOQcomBbDadState));
	}
	if (fImsRtpSessions) {
		memset(fImsRtpSessions, 0, kIOQcomQmuxMaxClients);
	}
	fImsTripHead = 0u;
	fImsTripCount = 0u;
	ioQcomQmuxClearNodeServers(fQmux, 0u);
	(void)ioQcomQmuxResetHostClients(fQmux);
	ioQcomBbPendInit(fPending);
	flushChannelLocked(kIOQcomBbChQmux1);
	flushChannelLocked(kIOQcomBbChQmux2);
	IOLockUnlock(fLock);
#if !defined(SWEET_BB_HOST_TEST)
	sweet_pdp_net_reset_all();
#endif
	SWEET_LOG_INFO("SWEET BB: planID=B1 phase=ssr-sync stage=before-shut resets=%u\n", fSsrResets);
}

void
IOQcomBaseband::onModemSsrAfterShutdown(void)
{
	if (!fLock) return;
	IOLockLock(fLock);
	/* Keep fTransportLost true until MPSS DMS+UIM re-announce via QRTR watcher. */
	fBspActRegistered = false;
	IOLockUnlock(fLock);
	SWEET_LOG_INFO("SWEET BB: planID=B1 phase=ssr-sync stage=after-shut\n");
}

IOReturn
IOQcomBaseband::copySnapshot(IOQcomBasebandSnapshot *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	out->published         = fPublished;
	out->qrtrBound         = (fQrtr != NULL);
	out->modemReady        = fModemReady;
	out->transportLost     = fTransportLost;
	out->selfTestRan       = fSelfTestRan;
	out->selfTestPassed    = fSelfTestPassed;
	out->mode              = fMode;
	out->servicesPublished = fServicesPublished;
	if (fQmux) {
		for (uint32_t i = 0u; i < kIOQcomQmuxMaxServers; ++i) {
			if (fQmux->server[i].present) out->serversKnown++;
		}
		for (uint32_t i = 0u; i < kIOQcomQmuxMaxClients; ++i) {
			if (fQmux->client[i].used) out->activeClients++;
		}
	}
	if (fPending) {
		out->pendingCount   = fPending->activeCount;
		out->pendingExpired = fPending->expired;
	}
	out->dmsRewrites    = fDmsRewrites;
	out->endpointFixes  = fEndpointFixes;
	out->wdsGated       = fWdsGated;
	out->bspActivations = fBspActivations;
	out->rfsSyncs       = fRfsSyncs;
	out->ssrResets      = fSsrResets;
	out->dtProps        = fDtProps;
	out->dtConfigPresent = fDtConfigPresent;
	out->qmuxTx         = fQmuxTxCount;
	out->qmuxRx         = fQmuxRxCount;
	out->saharaState    = fSahara ? (uint32_t)fSahara->state : 0u;
	if (fChannels) {
		uint32_t mask = 0u;
		for (uint32_t i = 0u; i < kIOQcomBbChannelCount; ++i) {
			if (fChannels[i].owner != NULL) mask |= (1u << i);
		}
		out->openMask = mask;
	}
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

void
IOQcomBaseband::selfTestThreadCall(thread_call_param_t p0, thread_call_param_t)
{
	IOQcomBaseband *self = (IOQcomBaseband *)p0;
	if (self && !__atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE)) {
		(void)self->runSelfTest();
	}
}

/*
 * Pure in-kernel B1 protocol smoke self-test (does NOT touch CommCenter user channels
 * or transmit RF): verifies all 22 published services, board control state=3, Fake BHI,
 * Fake Sahara 0x15, QMUX CTL, BSP 0xe2, RFS 0x2c, DMS 0x002e rewrite, and endpoint fix.
 */
bool
IOQcomBaseband::runSelfTest(void)
{
	bool ok = true;

	/* 1. Verify 22 IOKit services published & managerState starts at 3. */
	IOQcomBasebandSnapshot snap = {};
	(void)copySnapshot(&snap);
	if (snap.servicesPublished != 22u) ok = false;

	IOQcomBbControlState ctrl;
	ioQcomBbCtrlInit(&ctrl);
	uint64_t outVal = 0ULL;
	uint32_t nout = 1u;
	if (ioQcomBbCtrlCall(&ctrl, kIOQcomBbSelGetManagerState, NULL, 0u, &outVal, &nout) != kIOQcomBbCtrlOk ||
	    nout != 1u || outVal != 3ULL) {
		ok = false;
	}

	/* 2. Fake BHI PK hash + Mav17 ChipId. */
	uint8_t pk[32], hw[8];
	ioQcomBbReadBhiRegister(4u, pk, sizeof(pk));
	ioQcomBbReadBhiRegister(3u, hw, sizeof(hw));
	if (memcmp(pk, kIOQcomBbDefaultPkHash, 32u) != 0 ||
	    ioQcomSaharaGet32(hw + 4) != kIOQcomBbMav17ChipId) {
		ok = false;
	}

	/* 3. Fake Sahara 0x15 non-ELF minimal handshake -> FINISHED. */
	IOQcomSaharaDevice *sah = IONewZero(IOQcomSaharaDevice, 1u);
	if (!sah) {
		ok = false;
	} else {
		IOQcomSaharaOut so = {};
		ioQcomSaharaInit(sah, kIOQcomBbSaharaImages, 1u, 0x10000u);
		ioQcomSaharaStart(sah, &so);
		if (so.count != 1u || ioQcomSaharaGet32(so.data[0]) != kIOQcomSaharaHello) ok = false;
		uint8_t hr[0x30];
		memset(hr, 0, sizeof(hr));
		ioQcomSaharaPut32(hr + 0, kIOQcomSaharaHelloResp);
		ioQcomSaharaPut32(hr + 4, 0x30u);
		ioQcomSaharaPut32(hr + 8, kIOQcomSaharaVersion);
		ioQcomSaharaPut32(hr + 12, kIOQcomSaharaVersionCompat);
		(void)ioQcomSaharaReceive(sah, hr, (uint32_t)sizeof(hr), &so);
		if (so.count != 1u || ioQcomSaharaGet32(so.data[0]) != kIOQcomSaharaReadData) ok = false;
		uint8_t dummy[64];
		memset(dummy, 0, sizeof(dummy));
		(void)ioQcomSaharaReceive(sah, dummy, 64u, &so);
		if (so.count != 1u || ioQcomSaharaGet32(so.data[0]) != kIOQcomSaharaEndImageTx) ok = false;
		uint8_t donePkt[8];
		ioQcomSaharaPut32(donePkt + 0, kIOQcomSaharaDone);
		ioQcomSaharaPut32(donePkt + 4, 8u);
		(void)ioQcomSaharaReceive(sah, donePkt, 8u, &so);
		if (sah->state != kIOQcomSaharaFinished) ok = false;
		IODelete(sah, IOQcomSaharaDevice, 1u);
	}

	/* 4. BSP 0xb00c TLV 0x15=1 + RFS 0x2c TLV 0x11=0x1f + DMS 0x002e 4->1 + Endpoint {4,1}. */
	uint8_t tlvs[64];
	if (ioQcomBspBuildActivationTlvs(tlvs, sizeof(tlvs), NULL, NULL) != 24u) ok = false;
	if (ioQcomRfsBuildNothingToSyncTlvs(tlvs, sizeof(tlvs)) != 7u || tlvs[3] != 0x1fu) ok = false;
	uint8_t dmsReq[11] = { 0x00, 0x01, 0x00, 0x2e, 0x00, 0x04, 0x00, 0x01, 0x01, 0x00, 0x04 };
	if (ioQcomBbRewriteDmsResetMode(kIOQcomQmuxSvcDms, dmsReq, sizeof(dmsReq)) != 4u || dmsReq[10] != 1u) {
		ok = false;
	}
	uint8_t wdsBind[11] = { 0x00, 0x02, 0x00, 0xa2, 0x00, 0x04, 0x00, 0x11, 0x01, 0x00, 0x01 };
	uint8_t wdsOut[32];
	IOQcomEndpointFixResult efix = ioQcomBbRewriteEndpoint(kIOQcomQmuxSvcWds, wdsBind, sizeof(wdsBind),
	    wdsOut, sizeof(wdsOut));
	if (!efix.inserted || efix.len != 22u) ok = false;

	IOLockLock(fLock);
	fSelfTestRan = true;
	fSelfTestPassed = ok;
	IOLockUnlock(fLock);

	SWEET_LOG_INFO("SWEET BB: planID=B1 phase=selftest result=%d services=%u servers=%u mode=%u\n",
	    ok ? kIOReturnSuccess : kIOReturnError, snap.servicesPublished, snap.serversKnown, snap.mode);
	return ok;
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
