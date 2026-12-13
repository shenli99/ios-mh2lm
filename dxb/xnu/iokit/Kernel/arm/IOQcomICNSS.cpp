/*
 * Qualcomm SM8150 WCN3990 Integrated Wi-Fi Platform Driver (IOQcomICNSS) — W0 Reconnaissance.
 */
#include "IOQcomICNSS.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <pexpert/pexpert.h>
#include <string.h>
#if !defined(SWEET_ICNSS_HOST_TEST)
#include "IOQcomSMMU.h"
#endif
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

namespace {

static bool
icnssReadU32Prop(IOService *provider, const char *key, uint32_t *out)
{
	if (!provider || !key || !out) return false;
	OSData *d = OSDynamicCast(OSData, provider->getProperty(key));
	if (!d || d->getLength() < sizeof(uint32_t) || !d->getBytesNoCopy()) return false;
	memcpy(out, d->getBytesNoCopy(), sizeof(uint32_t));
	return true;
}

static bool
icnssReadU64Prop(IOService *provider, const char *key, uint64_t *out)
{
	if (!provider || !key || !out) return false;
	OSData *d = OSDynamicCast(OSData, provider->getProperty(key));
	if (!d || d->getLength() < sizeof(uint64_t) || !d->getBytesNoCopy()) return false;
	memcpy(out, d->getBytesNoCopy(), sizeof(uint64_t));
	return true;
}

static IOSimpleLock *
icnssGlobalLock(void)
{
	static IOSimpleLock *gLock = NULL;
	IOSimpleLock *cur = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
	if (cur) return cur;
	IOSimpleLock *fresh = IOSimpleLockAlloc();
	if (!fresh) return NULL;
	IOSimpleLock *expected = NULL;
	if (__atomic_compare_exchange_n(&gLock, &expected, fresh, false,
	    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return fresh;
	}
	IOSimpleLockFree(fresh);
	return expected;
}

static IOQcomICNSS *gIcnssController = NULL;

} /* namespace */

/* ---- Standalone WLFW_IND_REGISTER_REQ (0x0020) TLV Codec ---- */

bool
ioQcomWlfwEncodeIndRegisterReq(uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || cap == 0u || !lenOut) return false;
	IOQcomQmiTlvWriter w(buf, cap);
	(void)w.putU8(0x10u, 1u);                        /* fw_ready_enable */
	(void)w.putU8(0x13u, 1u);                        /* msa_ready_enable */
	(void)w.putU8(0x14u, 1u);                        /* pin_connect_result_enable */
	(void)w.putU32(0x15u, kIOQcomWlfwIndClientId);   /* client_id = "KNEL" */
	(void)w.putU32(0x19u, 1u);                       /* rejuvenate_enable */
	if (!w.ok()) return false;
	*lenOut = w.length();
	return true;
}

bool
ioQcomWlfwDecodeIndRegisterResp(const void *tlvData, uint32_t tlvLen,
    uint16_t *qmiErrOut, bool *hasFwStatusOut, uint64_t *fwStatusOut)
{
	if (qmiErrOut)      *qmiErrOut = kIOQcomQmiErrMalformedMsg;
	if (hasFwStatusOut) *hasFwStatusOut = false;
	if (fwStatusOut)    *fwStatusOut = 0ULL;
	if (!tlvData || tlvLen == 0u) return false;

	IOQcomQmiTlvReader rd(tlvData, tlvLen);
	uint16_t res = 1u, err = kIOQcomQmiErrMalformedMsg;
	if (!rd.readResult(&res, &err)) {
		return false;
	}
	if (qmiErrOut) *qmiErrOut = err;
	if (res != kIOQcomQmiResultSuccess) {
		return false;
	}

	uint64_t status = 0ULL;
	if (rd.readU64(0x10u, &status)) {
		if (hasFwStatusOut) *hasFwStatusOut = true;
		if (fwStatusOut)    *fwStatusOut = status;
	}
	return true;
}

OSDefineMetaClassAndStructors(IOQcomICNSS, IOService);
static_assert(sizeof(IOQcomICNSS) <= (16u * 1024u), "IOQcomICNSS exceeds XNU 16 KiB OSObject limit");

IOQcomICNSS *
IOQcomICNSS::copyController(void)
{
	IOSimpleLock *glock = icnssGlobalLock();
	if (!glock) return NULL;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	IOQcomICNSS *ctrl = gIcnssController;
	if (ctrl) ctrl->retain();
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	return ctrl;
}

bool
IOQcomICNSS::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLock            = NULL;
	fProvider        = NULL;
	fQrtr            = NULL;
	fQrtrNotifier    = NULL;
	fBindCall        = NULL;
	fProbeCall       = NULL;
	fMode            = 1u;
	fReady           = false;
	fStopping        = false;
	fSuperStarted    = false;
	fBindScheduled   = false;
	fProbeScheduled  = false;
	fMmioBase        = 0ULL;
	fMmioSize        = 0ULL;
	fCeIrqCount      = 0u;
	memset(fCeIntids, 0, sizeof(fCeIntids));
	fSid             = 0u;
	fSidMask         = 0u;
	fMsaBase         = 0ULL;
	fMsaSize         = 0ULL;
	fIovaBase        = 0ULL;
	fIovaSize        = 0ULL;
	fSmmuChecked     = false;
	fSmmuSidFree     = false;
	fSmmuFreeCb      = 0u;
	fSmmuFreeSmr     = 0u;
	fQrtrBound       = false;
	fQrtrWatchId     = 0u;
	fWlfwArrived     = false;
	fWlfwInstance    = 0u;
	fWlfwNode        = 0u;
	fWlfwPort        = 0u;
	fIndRegAttempted = false;
	fIndRegOk        = false;
	fIndRegQmiErr    = 0u;
	fHasFwStatus     = false;
	fFwStatus        = 0ULL;
	fIndCount        = 0u;
	fWrites          = 0u;
	return true;
}

/* ---- ADT Parsing & Validation (strictly read-only, 0 MMIO maps/writes) ---- */

bool
IOQcomICNSS::parseAdtProperties(IOService *provider)
{
	if (!provider) return false;

	uint32_t abi = 0u;
	if (!icnssReadU32Prop(provider, "sweet,icnss-abi", &abi) || abi != kIOQcomIcnssAbiVersion) {
		SWEET_LOG_ERROR("SWEET ICNSS: planID=W0 phase=start result=%d detail=invalid-abi\n",
		    kIOReturnBadArgument);
		return false;
	}

	uint64_t regPair[2] = { 0ULL, 0ULL };
	if (IODeviceMemory *mem = provider->getDeviceMemoryWithIndex(0)) {
		regPair[0] = (uint64_t)mem->getPhysicalAddress();
		regPair[1] = (uint64_t)mem->getLength();
	} else {
		OSData *regData = OSDynamicCast(OSData, provider->getProperty("reg"));
		if (!regData || regData->getLength() < (2u * sizeof(uint64_t)) || !regData->getBytesNoCopy()) {
			SWEET_LOG_ERROR("SWEET ICNSS: planID=W0 phase=start result=%d detail=missing-reg\n",
			    kIOReturnBadArgument);
			return false;
		}
		memcpy(regPair, regData->getBytesNoCopy(), sizeof(regPair));
	}
	if (regPair[0] != (uint64_t)kIOQcomIcnssExpectedMmioBase ||
	    regPair[1] != (uint64_t)kIOQcomIcnssExpectedMmioSize) {
		SWEET_LOG_ERROR("SWEET ICNSS: planID=W0 phase=start result=%d detail=bad-reg base=%#llx sz=%#llx\n",
		    kIOReturnBadArgument, (unsigned long long)regPair[0], (unsigned long long)regPair[1]);
		return false;
	}

	OSArray *irqSpecs = OSDynamicCast(OSArray, provider->getProperty("IOInterruptSpecifiers"));
	if (irqSpecs) {
		if (irqSpecs->getCount() != kIOQcomIcnssCeIrqCount) {
			SWEET_LOG_ERROR("SWEET ICNSS: planID=W0 phase=start result=%d detail=bad-irq-count n=%u\n",
			    kIOReturnBadArgument, (unsigned)irqSpecs->getCount());
			return false;
		}
		for (uint32_t i = 0u; i < kIOQcomIcnssCeIrqCount; ++i) {
			OSData *cellData = OSDynamicCast(OSData, irqSpecs->getObject(i));
			if (!cellData || cellData->getLength() < (3u * sizeof(uint32_t)) || !cellData->getBytesNoCopy()) {
				SWEET_LOG_ERROR("SWEET ICNSS: planID=W0 phase=start result=%d detail=bad-irq-spec idx=%u\n",
				    kIOReturnBadArgument, i);
				return false;
			}
			uint32_t cells[3];
			memcpy(cells, cellData->getBytesNoCopy(), sizeof(cells));
			uint32_t intid = cells[0];
			uint32_t flags = cells[2];
			if (intid < 32u || flags != kIOQcomIcnssIrqLevelHigh) {
				SWEET_LOG_ERROR("SWEET ICNSS: planID=W0 phase=start result=%d detail=bad-ce-irq idx=%u intid=%u flags=%u\n",
				    kIOReturnBadArgument, i, intid, flags);
				return false;
			}
			fCeIntids[i] = intid;
		}
	} else {
		OSData *irqData = OSDynamicCast(OSData, provider->getProperty("interrupts"));
		const uint32_t expectedIrqBytes = kIOQcomIcnssCeIrqCount * 3u * (uint32_t)sizeof(uint32_t);
		if (!irqData || irqData->getLength() != expectedIrqBytes || !irqData->getBytesNoCopy()) {
			SWEET_LOG_ERROR("SWEET ICNSS: planID=W0 phase=start result=%d detail=bad-irqs len=%u\n",
			    kIOReturnBadArgument, irqData ? (unsigned)irqData->getLength() : 0u);
			return false;
		}
		uint32_t rawIrqs[kIOQcomIcnssCeIrqCount * 3u];
		memcpy(rawIrqs, irqData->getBytesNoCopy(), sizeof(rawIrqs));
		for (uint32_t i = 0u; i < kIOQcomIcnssCeIrqCount; ++i) {
			uint32_t intid = rawIrqs[i * 3u + 0u];
			uint32_t flags = rawIrqs[i * 3u + 2u];
			if (intid < 32u || flags != kIOQcomIcnssIrqLevelHigh) {
				SWEET_LOG_ERROR("SWEET ICNSS: planID=W0 phase=start result=%d detail=bad-ce-irq idx=%u intid=%u flags=%u\n",
				    kIOReturnBadArgument, i, intid, flags);
				return false;
			}
			fCeIntids[i] = intid;
		}
	}

	uint32_t sid = 0u, sidMask = 0u;
	uint64_t msaBase = 0ULL, msaSize = 0ULL, iovaBase = 0ULL, iovaSize = 0ULL;
	if (!icnssReadU32Prop(provider, "sweet,icnss-sid", &sid) ||
	    !icnssReadU32Prop(provider, "sweet,icnss-sid-mask", &sidMask) ||
	    !icnssReadU64Prop(provider, "sweet,icnss-msa-base", &msaBase) ||
	    !icnssReadU64Prop(provider, "sweet,icnss-msa-size", &msaSize) ||
	    !icnssReadU64Prop(provider, "sweet,icnss-iova-base", &iovaBase) ||
	    !icnssReadU64Prop(provider, "sweet,icnss-iova-size", &iovaSize) ||
	    sid == 0u || msaBase == 0ULL || msaSize == 0ULL || (msaBase + msaSize <= msaBase) ||
	    iovaBase == 0ULL || iovaSize == 0ULL || (iovaBase + iovaSize <= iovaBase)) {
		SWEET_LOG_ERROR("SWEET ICNSS: planID=W0 phase=start result=%d detail=bad-props\n",
		    kIOReturnBadArgument);
		return false;
	}

	fMmioBase   = regPair[0];
	fMmioSize   = regPair[1];
	fCeIrqCount = kIOQcomIcnssCeIrqCount;
	fSid        = sid;
	fSidMask    = sidMask;
	fMsaBase    = msaBase;
	fMsaSize    = msaSize;
	fIovaBase   = iovaBase;
	fIovaSize   = iovaSize;
	return true;
}

/* ---- Platform Virtual Hooks (strictly read-only in W0) ---- */

bool
IOQcomICNSS::checkSmmuReadOnly(uint32_t sid, uint32_t sidMask,
    bool *sidFreeOut, uint32_t *freeCbOut, uint32_t *freeSmrOut)
{
	if (sidFreeOut) *sidFreeOut = false;
	if (freeCbOut)  *freeCbOut  = 0u;
	if (freeSmrOut) *freeSmrOut = 0u;
#if !defined(SWEET_ICNSS_HOST_TEST)
	IOQcomSMMU *smmu = IOQcomSMMU::copyController();
	if (!smmu) return false;
	IOQcomSmmuSnapshot snap;
	memset(&snap, 0, sizeof(snap));
	IOReturn rc = smmu->copySnapshot(&snap);
	if (rc != kIOReturnSuccess || !snap.ready) {
		smmu->release();
		return false;
	}
	IOQcomSmmuStreamLookup lu0, lu1;
	memset(&lu0, 0, sizeof(lu0));
	memset(&lu1, 0, sizeof(lu1));
	(void)smmu->lookupStream(sid, &lu0);
	(void)smmu->lookupStream(sid | sidMask, &lu1);
	smmu->release();
	if (sidFreeOut) *sidFreeOut = (!lu0.found && !lu1.found);
	if (freeCbOut)  *freeCbOut  = snap.freeCbCount;
	if (freeSmrOut) *freeSmrOut = snap.freeSmrCount;
	return true;
#else
	(void)sid; (void)sidMask;
	return false;
#endif
}

IOReturn
IOQcomICNSS::probeWlfwIndRegister(uint32_t node, uint32_t port,
    uint16_t *qmiErrOut, bool *hasFwStatusOut, uint64_t *fwStatusOut)
{
	if (qmiErrOut)      *qmiErrOut = 0u;
	if (hasFwStatusOut) *hasFwStatusOut = false;
	if (fwStatusOut)    *fwStatusOut = 0ULL;

	uint8_t reqTlv[48];
	uint32_t reqLen = 0u;
	if (!ioQcomWlfwEncodeIndRegisterReq(reqTlv, (uint32_t)sizeof(reqTlv), &reqLen)) {
		return kIOReturnBadArgument;
	}

	IOQcomQRTR *qrtr = NULL;
	if (fLock) {
		IOLockLock(fLock);
		if (fQrtr) {
			qrtr = fQrtr;
			qrtr->retain();
		}
		IOLockUnlock(fLock);
	}
	if (!qrtr) qrtr = IOQcomQRTR::copyController();
	if (!qrtr) return kIOReturnNotReady;

	IOReturn orc = fWlfwClient.open(qrtr, &IOQcomICNSS::wlfwIndTrampoline, this);
	qrtr->release();
	if (orc != kIOReturnSuccess && orc != kIOReturnBusy) {
		return orc;
	}

	uint8_t respTlv[128];
	uint32_t respLen = 0u;
	IOReturn rc = fWlfwClient.sendRequestSync(node, port, kIOQcomWlfwMsgIndRegister,
	    reqTlv, reqLen, respTlv, (uint32_t)sizeof(respTlv), &respLen,
	    kIOQcomWlfwProbeTimeoutMs);
	if (rc != kIOReturnSuccess) {
		return rc;
	}

	uint16_t qerr = 0u;
	bool hasStatus = false;
	uint64_t fwStatus = 0ULL;
	bool ok = ioQcomWlfwDecodeIndRegisterResp(respTlv, respLen, &qerr, &hasStatus, &fwStatus);
	if (qmiErrOut)      *qmiErrOut = qerr;
	if (hasFwStatusOut) *hasFwStatusOut = hasStatus;
	if (fwStatusOut)    *fwStatusOut = fwStatus;
	return ok ? kIOReturnSuccess : kIOReturnError;
}

/* ---- Trampolines & Async Work ---- */

void
IOQcomICNSS::bindWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomICNSS *self = (IOQcomICNSS *)p0;
	if (self) self->runBindWork();
}

void
IOQcomICNSS::probeWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomICNSS *self = (IOQcomICNSS *)p0;
	if (self) self->runWlfwProbeWork();
}

void
IOQcomICNSS::wlfwWatcherTrampoline(void *ctx, bool arrived, uint32_t service,
    uint32_t instance, uint32_t node, uint32_t port)
{
	IOQcomICNSS *self = (IOQcomICNSS *)ctx;
	if (self) self->handleWlfwServiceEvent(arrived, service, instance, node, port);
}

void
IOQcomICNSS::wlfwIndTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen)
{
	IOQcomICNSS *self = (IOQcomICNSS *)ctx;
	if (self) self->handleWlfwIndication(srcNode, srcPort, msgId, tlvData, tlvLen);
}

bool
IOQcomICNSS::depMatchedHandler(void *target, void *refCon,
    IOService *newService, IONotifier *notifier)
{
	(void)refCon; (void)notifier;
	IOQcomICNSS *self = (IOQcomICNSS *)target;
	if (!self || !newService || !self->fLock) return true;
	IOQcomQRTR *qrtr = OSDynamicCast(IOQcomQRTR, newService);
	if (!qrtr) return true;

	IOLockLock(self->fLock);
	if (self->fStopping) {
		IOLockUnlock(self->fLock);
		return false;
	}
	if (!self->fQrtr) {
		qrtr->retain();
		self->fQrtr = qrtr;
	}
	IOLockUnlock(self->fLock);

	self->tryScheduleBindWork();
	return false;
}

void
IOQcomICNSS::tryScheduleBindWork(void)
{
	if (!fLock || !fBindCall) return;
	bool shouldSchedule = false;
	IOLockLock(fLock);
	if (!fStopping && !fBindScheduled && fQrtr != NULL) {
		fBindScheduled = true;
		shouldSchedule = true;
	}
	IOLockUnlock(fLock);
	if (shouldSchedule) {
		thread_call_enter(fBindCall);
	}
}

void
IOQcomICNSS::runBindWork(void)
{
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	/* Perform read-only SMMU check outside fLock if not yet done at start(). */
	bool needSmmu = false;
	uint32_t sid = 0u, sidMask = 0u;
	IOQcomQRTR *qrtr = NULL;
	IOLockLock(fLock);
	if (!fStopping) {
		needSmmu = !fSmmuChecked;
		sid      = fSid;
		sidMask  = fSidMask;
		if (fQrtr && !fQrtrBound) {
			qrtr = fQrtr;
			qrtr->retain();
		}
	}
	IOLockUnlock(fLock);

	if (needSmmu) {
		bool sidFree = false;
		uint32_t freeCb = 0u, freeSmr = 0u;
		if (checkSmmuReadOnly(sid, sidMask, &sidFree, &freeCb, &freeSmr)) {
			IOLockLock(fLock);
			fSmmuChecked = true;
			fSmmuSidFree = sidFree;
			fSmmuFreeCb  = freeCb;
			fSmmuFreeSmr = freeSmr;
			IOLockUnlock(fLock);
			SWEET_LOG_INFO(
			    "SWEET ICNSS: planID=W0 phase=smmu-check result=0 sid=%#x/%#x free=%u free-cb=%u free-smr=%u writes=0\n",
			    sid, sidMask, sidFree ? 1u : 0u, freeCb, freeSmr);
		}
	}

	if (!qrtr) return;

	/* Register WLFW (service 69) watcher strictly OUTSIDE fLock because
	 * addServiceWatcher() synchronously replays existing matching services. */
	uint32_t watchId = 0u;
	IOReturn rc = qrtr->addServiceWatcher(kIOQcomIcnssQmiSvcWlfw, 0u, 0u,
	    &IOQcomICNSS::wlfwWatcherTrampoline, this, &watchId);
	qrtr->release();

	if (rc == kIOReturnSuccess) {
		IOLockLock(fLock);
		fQrtrBound   = true;
		fQrtrWatchId = watchId;
		IOLockUnlock(fLock);
	}

	SWEET_LOG_INFO(
	    "SWEET ICNSS: planID=W0 phase=qrtr-watch result=%d svc=%u watch-id=%u writes=0\n",
	    rc, kIOQcomIcnssQmiSvcWlfw, watchId);
}

void
IOQcomICNSS::handleWlfwServiceEvent(bool arrived, uint32_t service, uint32_t instance,
    uint32_t node, uint32_t port)
{
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	bool shouldProbe = false;
	IOLockLock(fLock);
	if (!fStopping) {
		fWlfwArrived  = arrived;
		fWlfwInstance = instance;
		fWlfwNode     = node;
		fWlfwPort     = port;
		if (arrived && !fProbeScheduled && fProbeCall != NULL) {
			fProbeScheduled = true;
			shouldProbe = true;
		}
	}
	IOLockUnlock(fLock);

	SWEET_LOG_INFO(
	    "SWEET ICNSS: planID=W0 phase=wlfw-svc arrived=%u svc=%u inst=%#x node=%u port=%u\n",
	    arrived ? 1u : 0u, service, instance, node, port);

	if (shouldProbe) {
		thread_call_enter(fProbeCall);
	}
}

void
IOQcomICNSS::runWlfwProbeWork(void)
{
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	uint32_t node = 0u, port = 0u;
	bool active = false;
	IOLockLock(fLock);
	if (!fStopping && fWlfwArrived) {
		active = true;
		node   = fWlfwNode;
		port   = fWlfwPort;
	}
	IOLockUnlock(fLock);
	if (!active) return;

	uint16_t qmiErr = 0u;
	bool hasStatus = false;
	uint64_t fwStatus = 0ULL;
	IOReturn rc = probeWlfwIndRegister(node, port, &qmiErr, &hasStatus, &fwStatus);

	IOLockLock(fLock);
	fIndRegAttempted = true;
	fIndRegOk        = (rc == kIOReturnSuccess);
	fIndRegQmiErr    = qmiErr;
	fHasFwStatus     = hasStatus;
	fFwStatus        = fwStatus;
	IOLockUnlock(fLock);

	SWEET_LOG_INFO(
	    "SWEET ICNSS: planID=W0 phase=wlfw-ind-reg result=%d qmi-err=%u has-status=%u fw-status=%#llx writes=0\n",
	    rc, (unsigned)qmiErr, hasStatus ? 1u : 0u, (unsigned long long)fwStatus);
}

void
IOQcomICNSS::handleWlfwIndication(uint32_t srcNode, uint32_t srcPort,
    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen)
{
	(void)tlvData;
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	uint32_t count = 0u;
	IOLockLock(fLock);
	fIndCount++;
	count = fIndCount;
	IOLockUnlock(fLock);

	if (count <= 16u) {
		SWEET_LOG_INFO(
		    "SWEET ICNSS: planID=W0 phase=wlfw-ind idx=%u node=%u port=%u msg=%#x len=%u\n",
		    count, srcNode, srcPort, (unsigned)msgId, tlvLen);
	}
}

/* ---- IOService Lifecycle ---- */

bool
IOQcomICNSS::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	uint32_t mode = 1u;
	(void)PE_parse_boot_argn("sweeticnss", &mode, sizeof(mode));
	fMode = mode;
	if (mode == 0u) {
		SWEET_LOG_INFO("SWEET ICNSS: planID=W0 phase=start result=0 detail=boot-arg-disabled writes=0\n");
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	if (!parseAdtProperties(provider)) {
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fLock      = IOLockAlloc();
	fBindCall  = thread_call_allocate(&IOQcomICNSS::bindWorkTrampoline, (thread_call_param_t)this);
	fProbeCall = thread_call_allocate(&IOQcomICNSS::probeWorkTrampoline, (thread_call_param_t)this);
	if (!fLock || !fBindCall || !fProbeCall) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	IOSimpleLock *glock = icnssGlobalLock();
	if (!glock) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
	bool taken = (gIcnssController != NULL);
	if (!taken) gIcnssController = this;
	IOSimpleLockUnlockEnableInterrupt(glock, saved);
	if (taken) {
		SWEET_LOG_WARN("SWEET ICNSS: planID=W0 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	provider->retain();
	fProvider = provider;

	bool sidFree = false;
	uint32_t freeCb = 0u, freeSmr = 0u;
	bool smmuOk = checkSmmuReadOnly(fSid, fSidMask, &sidFree, &freeCb, &freeSmr);

	IOLockLock(fLock);
	fReady       = true;
	fSmmuChecked = smmuOk;
	fSmmuSidFree = sidFree;
	fSmmuFreeCb  = freeCb;
	fSmmuFreeSmr = freeSmr;
	fQrtr        = IOQcomQRTR::copyController();
	bool needQrtr = (fQrtr == NULL);
	IOLockUnlock(fLock);

	SWEET_LOG_INFO(
	    "SWEET ICNSS: planID=W0 phase=ready result=0 mode=%u reg=%#llx/%#llx ce=%u(%u..%u) sid=%#x/%#x msa=%#llx/%#llx writes=0\n",
	    fMode, (unsigned long long)fMmioBase, (unsigned long long)fMmioSize,
	    fCeIrqCount, fCeIntids[0], fCeIntids[fCeIrqCount - 1u],
	    fSid, fSidMask, (unsigned long long)fMsaBase, (unsigned long long)fMsaSize);

	if (smmuOk) {
		SWEET_LOG_INFO(
		    "SWEET ICNSS: planID=W0 phase=smmu-check result=0 sid=%#x/%#x free=%u free-cb=%u free-smr=%u writes=0\n",
		    fSid, fSidMask, sidFree ? 1u : 0u, freeCb, freeSmr);
	}

	if (needQrtr) {
		OSDictionary *m = IOService::serviceMatching("IOQcomQRTR");
		if (m) {
			fQrtrNotifier = IOService::addMatchingNotification(
			    gIOFirstPublishNotification, m,
			    &IOQcomICNSS::depMatchedHandler, this, NULL);
			m->release();
		}
	}

	tryScheduleBindWork();

	setProperty("SweetIcnssABI", (unsigned long long)kIOQcomIcnssAbiVersion, 32);
	setProperty("SweetIcnssSid", (unsigned long long)fSid, 32);
	setProperty("SweetIcnssCeIrqCount", (unsigned long long)fCeIrqCount, 32);
	registerService();
	return true;
}

IOReturn
IOQcomICNSS::copySnapshot(IOQcomIcnssSnapshot *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	out->ready           = fReady && !fStopping;
	out->mode            = fMode;
	out->mmioBase        = fMmioBase;
	out->mmioSize        = fMmioSize;
	out->ceIrqCount      = fCeIrqCount;
	out->ceIntidFirst    = fCeIrqCount ? fCeIntids[0] : 0u;
	out->ceIntidLast     = fCeIrqCount ? fCeIntids[fCeIrqCount - 1u] : 0u;
	out->sid             = fSid;
	out->sidMask         = fSidMask;
	out->msaBase         = fMsaBase;
	out->msaSize         = fMsaSize;
	out->iovaBase        = fIovaBase;
	out->iovaSize        = fIovaSize;
	out->smmuChecked     = fSmmuChecked;
	out->smmuSidFree     = fSmmuSidFree;
	out->smmuFreeCb      = fSmmuFreeCb;
	out->smmuFreeSmr     = fSmmuFreeSmr;
	out->qrtrBound       = fQrtrBound;
	out->qrtrWatchId     = fQrtrWatchId;
	out->wlfwArrived     = fWlfwArrived;
	out->wlfwInstance    = fWlfwInstance;
	out->wlfwNode        = fWlfwNode;
	out->wlfwPort        = fWlfwPort;
	out->indRegAttempted = fIndRegAttempted;
	out->indRegOk        = fIndRegOk;
	out->indRegQmiErr    = fIndRegQmiErr;
	out->hasFwStatus     = fHasFwStatus;
	out->fwStatus        = fFwStatus;
	out->indCount        = fIndCount;
	out->writes          = fWrites;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

void
IOQcomICNSS::shutdown(void)
{
	if (__atomic_exchange_n(&fStopping, true, __ATOMIC_ACQ_REL)) return;

	if (fQrtrNotifier) {
		fQrtrNotifier->remove();
		fQrtrNotifier = NULL;
	}
	if (fBindCall) {
		thread_call_cancel_wait(fBindCall);
	}
	if (fProbeCall) {
		thread_call_cancel_wait(fProbeCall);
	}

	IOQcomQRTR *qrtr = NULL;
	uint32_t watchId = 0u;
	if (fLock) {
		IOLockLock(fLock);
		fReady = false;
		qrtr = fQrtr;
		fQrtr = NULL;
		watchId = fQrtrBound ? fQrtrWatchId : 0u;
		fQrtrBound = false;
		fQrtrWatchId = 0u;
		IOLockUnlock(fLock);
	}

	fWlfwClient.close();
	if (qrtr) {
		if (watchId != 0u) {
			(void)qrtr->removeServiceWatcher(watchId);
		}
		qrtr->release();
	}

	IOSimpleLock *glock = icnssGlobalLock();
	if (glock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(glock);
		if (gIcnssController == this) gIcnssController = NULL;
		IOSimpleLockUnlockEnableInterrupt(glock, saved);
	}
}

void
IOQcomICNSS::releaseResources(void)
{
	if (fBindCall)  { thread_call_free(fBindCall);  fBindCall  = NULL; }
	if (fProbeCall) { thread_call_free(fProbeCall); fProbeCall = NULL; }
	if (fProvider)  { fProvider->release();         fProvider  = NULL; }
	if (fLock)      { IOLockFree(fLock);            fLock      = NULL; }
}

bool
IOQcomICNSS::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomICNSS::stop(IOService *provider)
{
	shutdown();
	releaseResources();
	if (fSuperStarted) {
		IOService::stop(provider);
		fSuperStarted = false;
	}
}

void
IOQcomICNSS::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
