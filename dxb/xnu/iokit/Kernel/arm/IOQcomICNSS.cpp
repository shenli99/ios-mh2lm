/*
 * Qualcomm SM8150 WCN3990 Integrated Wi-Fi Platform Driver (IOQcomICNSS) — W0 + W1 Bring-Up.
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
#include "IOQcomSCM.h"
#include "IOQcomQMP.h"
#include "IOQcomUFS.h"
#include "IOQcomPIL.h"
#include "SweetRPMh.h"
#endif
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

namespace {

static const char kWlanPdrDomain[] = "msm/modem/wlan_pd";

/*
 * Strict LG G8X (mh2lm) WCN3990 4-rail VRM table (sm8150.dtsi:3850-3855).
 * ldoc10 is NOT wired on LG G8X and must NEVER be included here!
 */
static const IOQcomIcnssVrmRailSpec kMh2lmVrmRails[kIOQcomIcnssVrmRailCount] = {
	{ "ldoa1",   752u, 4u }, /* pm8150_l1  vdd-cx-mx   (752 mV)       */
	{ "ldoa7",  1800u, 4u }, /* pm8150_l7  vdd-1.8-xo  (1800 mV, BT)  */
	{ "ldoc2",  1304u, 4u }, /* pm8150l_l2 vdd-1.3-rfa (1304 mV, BT)  */
	{ "ldoc11", 3104u, 4u }, /* pm8150l_l11 vdd-3.3-ch0 (3104..3312)  */
};

static inline uint32_t
icnssLe32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t
icnssLe64(const uint8_t *p)
{
	return (uint64_t)icnssLe32(p) | ((uint64_t)icnssLe32(p + 4u) << 32);
}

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

/* ---- Standalone Pure Codecs & Validators (host-testable, 0 HW access) ---- */

bool
ioQcomIcnssValidateMac(const uint8_t mac[6])
{
	if (!mac) return false;
	uint8_t orAll = (uint8_t)(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]);
	if (orAll == 0u) return false;
	if ((mac[0] & 0x01u) != 0u) return false; /* Reject multicast/broadcast */
	return true;
}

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

bool
ioQcomWlfwEncodeMsaInfoReq(uint64_t msaBase, uint32_t msaSize,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || cap == 0u || !lenOut || msaBase == 0ULL || msaSize == 0u) return false;
	IOQcomQmiTlvWriter w(buf, cap);
	(void)w.putU64(0x01u, msaBase);
	(void)w.putU32(0x02u, msaSize);
	if (!w.ok()) return false;
	*lenOut = w.length();
	return true;
}

bool
ioQcomWlfwDecodeMsaInfoResp(const void *tlvData, uint32_t tlvLen,
    uint64_t msaBase, uint64_t msaSize,
    IOQcomWlfwMsaRegion *regionsOut, uint32_t *countOut, uint16_t *qmiErrOut)
{
	if (countOut)  *countOut  = 0u;
	if (qmiErrOut) *qmiErrOut = kIOQcomQmiErrMalformedMsg;
	if (!tlvData || tlvLen == 0u || !regionsOut || !countOut ||
	    msaBase == 0ULL || msaSize == 0ULL || (msaBase + msaSize <= msaBase)) {
		return false;
	}

	IOQcomQmiTlvReader rd(tlvData, tlvLen);
	uint16_t res = 1u, err = kIOQcomQmiErrMalformedMsg;
	if (!rd.readResult(&res, &err)) return false;
	if (qmiErrOut) *qmiErrOut = err;
	if (res != kIOQcomQmiResultSuccess) return false;

	const uint8_t *v = NULL;
	uint16_t l = 0u;
	if (!rd.find(0x03u, &v, &l) || l < 1u) return false;
	uint32_t cnt = v[0];
	if (cnt == 0u || cnt > kIOQcomIcnssMaxMsaRegions || (uint32_t)l != (1u + 13u * cnt)) {
		return false;
	}

	const uint64_t msaEnd = msaBase + msaSize;
	for (uint32_t i = 0u; i < cnt; ++i) {
		const uint8_t *r = v + 1u + 13u * i;
		uint64_t addr = icnssLe64(r);
		uint32_t sz   = icnssLe32(r + 8u);
		uint8_t  flag = r[12];
		if (addr < msaBase || addr >= msaEnd || sz == 0u || (uint64_t)sz > (msaEnd - addr) ||
		    (addr & 0xfffULL) != 0ULL || (sz & 0xfffu) != 0u || flag > 1u) {
			return false;
		}
		for (uint32_t j = 0u; j < i; ++j) {
			uint64_t prevEnd = regionsOut[j].addr + (uint64_t)regionsOut[j].size;
			uint64_t curEnd  = addr + (uint64_t)sz;
			if (addr < prevEnd && curEnd > regionsOut[j].addr) {
				return false; /* Overlapping MSA regions */
			}
		}
		regionsOut[i].addr               = addr;
		regionsOut[i].size               = sz;
		regionsOut[i].secureFlag         = flag;
		regionsOut[i].assignedOwnersMask = 0u;
	}
	*countOut = cnt;
	return true;
}

bool
ioQcomWlfwDecodeCapResp(const void *tlvData, uint32_t tlvLen,
    IOQcomWlfwCapInfo *capOut, uint16_t *qmiErrOut)
{
	if (capOut)    memset(capOut, 0, sizeof(*capOut));
	if (qmiErrOut) *qmiErrOut = kIOQcomQmiErrMalformedMsg;
	if (!tlvData || tlvLen == 0u || !capOut) return false;

	IOQcomQmiTlvReader rd(tlvData, tlvLen);
	uint16_t res = 1u, err = kIOQcomQmiErrMalformedMsg;
	if (!rd.readResult(&res, &err)) return false;
	if (qmiErrOut) *qmiErrOut = err;
	if (res != kIOQcomQmiResultSuccess) return false;

	const uint8_t *v = NULL;
	uint16_t l = 0u;
	if (rd.find(0x10u, &v, &l) && l >= 8u) {
		capOut->hasChipInfo = true;
		capOut->chipId      = icnssLe32(v);
		capOut->chipFamily  = icnssLe32(v + 4u);
	}
	if (rd.find(0x11u, &v, &l) && l >= 4u) {
		capOut->hasBoardInfo = true;
		capOut->boardId      = icnssLe32(v);
	}
	if (rd.find(0x12u, &v, &l) && l >= 4u) {
		capOut->hasSocInfo = true;
		capOut->socId      = icnssLe32(v);
	}
	if (rd.find(0x13u, &v, &l) && l >= 4u) {
		capOut->hasFwVersion = true;
		capOut->fwVersion    = icnssLe32(v);
		uint32_t tsLen = (uint32_t)(l - 4u);
		if (tsLen >= sizeof(capOut->fwTimestamp)) tsLen = (uint32_t)sizeof(capOut->fwTimestamp) - 1u;
		uint32_t outPos = 0u;
		for (uint32_t i = 0u; i < tsLen; ++i) {
			unsigned char c = v[4u + i];
			if (c == 0u) break;
			capOut->fwTimestamp[outPos++] = (c >= 0x20u && c <= 0x7eu && c != '"') ? (char)c : '?';
		}
		capOut->fwTimestamp[outPos] = '\0';
	}
	return true;
}

bool
ioQcomPdrEncodeRegisterReq(const char *domain, uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!domain || !domain[0] || !buf || cap == 0u || !lenOut) return false;
	IOQcomQmiTlvWriter w(buf, cap);
	(void)w.putU8(0x01u, 1u);
	(void)w.putString(0x02u, domain);
	if (!w.ok()) return false;
	*lenOut = w.length();
	return true;
}

bool
ioQcomPdrDecodeStateInd(const void *tlvData, uint32_t tlvLen, const char *expectedDomain,
    uint32_t *stateOut, uint16_t *txnIdOut)
{
	if (!tlvData || tlvLen == 0u || !expectedDomain || !stateOut || !txnIdOut) return false;
	IOQcomQmiTlvReader rd(tlvData, tlvLen);
	uint32_t st = 0u;
	uint16_t txn = 0u;
	const uint8_t *name = NULL;
	uint16_t nameLen = 0u;
	size_t expLen = strlen(expectedDomain);
	if (!rd.readU32(0x01u, &st) || !rd.find(0x02u, &name, &nameLen) ||
	    nameLen != expLen || memcmp(name, expectedDomain, expLen) != 0 ||
	    !rd.readU16(0x03u, &txn)) {
		return false;
	}
	*stateOut = st;
	*txnIdOut = txn;
	return true;
}

bool
ioQcomPdrEncodeAckReq(const char *domain, uint16_t txnId,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!domain || !domain[0] || !buf || cap == 0u || !lenOut) return false;
	IOQcomQmiTlvWriter w(buf, cap);
	(void)w.putString(0x01u, domain);
	(void)w.putU16(0x02u, txnId);
	if (!w.ok()) return false;
	*lenOut = w.length();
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

const IOQcomIcnssVrmRailSpec *
IOQcomICNSS::vrmRailTable(uint32_t *countOut)
{
	if (countOut) *countOut = kIOQcomIcnssVrmRailCount;
	return kMh2lmVrmRails;
}

bool
IOQcomICNSS::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLock            = NULL;
	fProvider        = NULL;
	fQrtr            = NULL;
	fQrtrNotifier    = NULL;
	fRpmh            = NULL;
	fRpmhClient      = 0ULL;
	fBindCall        = NULL;
	fProbeCall       = NULL;
	fPdrCall         = NULL;
	fMode            = 2u; /* Default: W1 live bring-up (0=off, 1=W0 recon, 2=W1 live) */
	fReady           = false;
	fStopping        = false;
	fSuperStarted    = false;
	fBindScheduled   = false;
	fProbeScheduled  = false;
	fPdrScheduled    = false;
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
	fSmmuActive      = false;
	fSmmuCb          = 0u;
	fSmmuCbToken     = 0ULL;
	fSmmuSmr         = 0u;
	fSmmuSmrToken    = 0ULL;
	fMacValid        = false;
	memset(fMac, 0, sizeof(fMac));
	fPdrWatchId      = 0u;
	fPdrArrived      = false;
	fPdrNode         = 0u;
	fPdrPort         = 0u;
	fPdrSubscribed   = false;
	fPdrState        = 0u;
	fPdrAcks         = 0u;
	fPdrAckPending   = false;
	fPdrAckTxnId     = 0u;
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
	fMsaRegionCount  = 0u;
	memset(fMsaRegions, 0, sizeof(fMsaRegions));
	fMsaAssigned     = false;
	fMsaReadySent    = false;
	fCapOk           = false;
	memset(&fCap, 0, sizeof(fCap));
	fVrmTouched      = false;
	fVrmPowered      = false;
	fQdssOn          = false;
	fW1Ready         = false;
	fIndCount        = 0u;
	fWrites          = 0u;
	return true;
}

/* ---- ADT Parsing & Validation (strictly read-only) ---- */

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

/* ---- Platform Virtual Hooks ---- */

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

bool
IOQcomICNSS::readFtmWlanMac(uint8_t macOut[6])
{
	if (!macOut) return false;
	memset(macOut, 0, 6u);
#if !defined(SWEET_ICNSS_HOST_TEST)
	uint32_t got = 0u;
	int err = sweet_ufs_ctrl_read_partition("ftm", (uint64_t)kIOQcomIcnssFtmMacOffset,
	    macOut, 6u, &got);
	if (err == 0 && got == 6u && ioQcomIcnssValidateMac(macOut)) {
		return true;
	}
	IOQcomPIL *pil = IOQcomPIL::copyController();
	if (pil) {
		bool ok = pil->copyFactoryWlanMac(macOut);
		pil->release();
		if (ok && ioQcomIcnssValidateMac(macOut)) return true;
	}
#endif
	memset(macOut, 0, 6u);
	return false;
}

IOReturn
IOQcomICNSS::setupSmmuStage1(uint32_t *cbOut, uint32_t *smrOut)
{
	if (cbOut)  *cbOut  = 0u;
	if (smrOut) *smrOut = 0u;
#if !defined(SWEET_ICNSS_HOST_TEST)
	if (fSmmuActive) {
		if (cbOut)  *cbOut  = fSmmuCb;
		if (smrOut) *smrOut = fSmmuSmr;
		return kIOReturnSuccess;
	}
	IOQcomSMMU *smmu = IOQcomSMMU::copyController();
	if (!smmu) return kIOReturnNotReady;

	uint32_t cb = 0u, smr = 0u;
	uint64_t cbTok = 0ULL, smrTok = 0ULL;
	bool cbAlloc = false, domInit = false, cbProg = false, smrAlloc = false;
	IOReturn rc = kIOReturnError;

	do {
		rc = smmu->allocateContextBank("icnss-wlan", &cb, &cbTok);
		if (rc != kIOReturnSuccess) break;
		cbAlloc = true;

		rc = fIommuDomain.init(kIOQcomIommuDomainStage1, (uint16_t)(cb + 1u),
		    IOQcomSMMU::kernelPageOps());
		if (rc != kIOReturnSuccess) break;
		domInit = true;

		IOQcomIommuContextRegs regs;
		memset(&regs, 0, sizeof(regs));
		rc = fIommuDomain.buildContextRegs(&regs);
		if (rc != kIOReturnSuccess) break;

		rc = smmu->programContextBank(cb, cbTok, regs);
		if (rc != kIOReturnSuccess) break;
		cbProg = true;

		rc = smmu->allocateSmr(fSid, fSidMask, cb, cbTok, "icnss-wlan", &smr, &smrTok);
		if (rc != kIOReturnSuccess) break;
		smrAlloc = true;

		rc = smmu->programSmr(smr, smrTok);
		if (rc != kIOReturnSuccess) break;

		fSmmuCb       = cb;
		fSmmuCbToken  = cbTok;
		fSmmuSmr      = smr;
		fSmmuSmrToken = smrTok;
		fSmmuActive   = true;
		fWrites++;
		if (cbOut)  *cbOut  = cb;
		if (smrOut) *smrOut = smr;
		smmu->release();
		return kIOReturnSuccess;
	} while (false);

	if (smrAlloc) (void)smmu->releaseSmr(smr, smrTok);
	if (cbProg)   (void)smmu->unprogramContextBank(cb, cbTok);
	if (domInit)  fIommuDomain.destroy();
	if (cbAlloc)  (void)smmu->releaseContextBank(cb, cbTok);
	smmu->release();
	return rc;
#else
	return kIOReturnUnsupported;
#endif
}

void
IOQcomICNSS::teardownSmmuStage1(void)
{
#if !defined(SWEET_ICNSS_HOST_TEST)
	if (!fSmmuActive) return;
	IOQcomSMMU *smmu = IOQcomSMMU::copyController();
	if (smmu) {
		(void)smmu->unprogramSmr(fSmmuSmr, fSmmuSmrToken);
		(void)smmu->releaseSmr(fSmmuSmr, fSmmuSmrToken);
		(void)smmu->unprogramContextBank(fSmmuCb, fSmmuCbToken);
		(void)smmu->releaseContextBank(fSmmuCb, fSmmuCbToken);
		smmu->release();
	}
	fIommuDomain.destroy();
	fSmmuActive   = false;
	fSmmuCb       = 0u;
	fSmmuCbToken  = 0ULL;
	fSmmuSmr      = 0u;
	fSmmuSmrToken = 0ULL;
#endif
}

IOReturn
IOQcomICNSS::scmAssignMsaRegion(uint64_t physAddr, uint32_t sizeBytes,
    uint32_t srcVmMask, uint32_t dstVmMask, uint32_t perm)
{
#if !defined(SWEET_ICNSS_HOST_TEST)
	IOQcomSCM *scm = IOQcomSCM::copyController();
	if (!scm) return kIOReturnNotReady;

	IOQcomScmVmPerm dst[4];
	uint32_t count = 0u;
	static const uint32_t kKnownVms[4] = {
		kIOQcomVmHlos, kIOQcomVmMssMsa, kIOQcomVmWlan, kIOQcomVmWlanCe
	};
	for (uint32_t i = 0u; i < 4u; ++i) {
		if ((dstVmMask & (1u << kKnownVms[i])) != 0u) {
			dst[count].vmid = kKnownVms[i];
			dst[count].perm = perm;
			count++;
		}
	}
	if (count == 0u) {
		scm->release();
		return kIOReturnBadArgument;
	}
	IOReturn rc = scm->assignMem(physAddr, (uint64_t)sizeBytes, srcVmMask, dst, count);
	scm->release();
	if (rc == kIOReturnSuccess) fWrites++;
	return rc;
#else
	(void)physAddr; (void)sizeBytes; (void)srcVmMask; (void)dstVmMask; (void)perm;
	return kIOReturnUnsupported;
#endif
}

IOReturn
IOQcomICNSS::setVrmRail(const char *railName, uint32_t voltageMv, uint32_t mode, bool enable)
{
#if !defined(SWEET_ICNSS_HOST_TEST)
	if (!railName || !railName[0]) return kIOReturnBadArgument;

	SweetRPMh *rpmh = NULL;
	uint64_t clientId = 0ULL;
	IOLockLock(fLock);
	if (fRpmh && fRpmhClient != 0ULL) {
		rpmh = fRpmh;
		rpmh->retain();
		clientId = fRpmhClient;
	}
	IOLockUnlock(fLock);

	if (!rpmh) {
		OSDictionary *match = IOService::serviceMatching("SweetRPMh");
		if (!match) return kIOReturnNotReady;
		IOService *svc = IOService::waitForMatchingService(match, 5000000000ULL);
		match->release();
		if (!svc) return kIOReturnNotReady;
		rpmh = OSDynamicCast(SweetRPMh, svc);
		if (!rpmh) {
			svc->release();
			return kIOReturnNotReady;
		}
		uint64_t cid = 0ULL;
		IOReturn arc = rpmh->attachConsumer(&cid);
		if (arc != kIOReturnSuccess || cid == 0ULL) {
			rpmh->release();
			return (arc == kIOReturnSuccess) ? kIOReturnNoResources : arc;
		}
		IOLockLock(fLock);
		if (!fRpmh) {
			rpmh->retain();
			fRpmh = rpmh;
			fRpmhClient = cid;
			clientId = cid;
		} else {
			clientId = fRpmhClient;
			rpmh->detachConsumer(cid);
			rpmh->release();
			rpmh = fRpmh;
			rpmh->retain();
		}
		IOLockUnlock(fLock);
	}

	for (unsigned w = 0u; w < 100u && !rpmh->isExecutorReady(); ++w) {
		if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
			rpmh->release();
			return kIOReturnAborted;
		}
		IOSleep(20u);
	}

	uint64_t token = 0ULL;
	IOReturn rc = kIOReturnNotReady;
	for (unsigned attempt = 0u; attempt < 50u; ++attempt) {
		rc = rpmh->requestVrmRailByName(clientId, railName, voltageMv, mode, enable, &token);
		if (rc != kIOReturnBusy && rc != kIOReturnNotReady) break;
		IOSleep(20u);
	}
	if (rc == kIOReturnSuccess && token != 0ULL) {
		SweetClockVoteStatus st;
		memset(&st, 0, sizeof(st));
		rc = kIOReturnTimeout;
		for (unsigned waitStep = 0u; waitStep < 500u; ++waitStep) {
			IOReturn qrc = rpmh->copyClockVoteStatus(clientId, token, &st);
			if (qrc != kIOReturnSuccess) {
				rc = qrc;
				break;
			}
			if (st.state == SweetRPMhComplete) {
				rc = st.result;
				break;
			}
			if (st.state == SweetRPMhFailed) {
				rc = (st.result != kIOReturnSuccess) ? st.result : kIOReturnIOError;
				break;
			}
			IOSleep(2u);
		}
	}
	rpmh->release();
	if (rc == kIOReturnSuccess) fWrites++;
	return rc;
#else
	(void)railName; (void)voltageMv; (void)mode; (void)enable;
	return kIOReturnUnsupported;
#endif
}

IOReturn
IOQcomICNSS::setQdssClock(bool enable)
{
#if !defined(SWEET_ICNSS_HOST_TEST)
	IOQcomQMP *qmp = IOQcomQMP::copyController();
	if (!qmp) return kIOReturnNotReady;
	const char *msg = enable ? "{class: clock, res: qdss, val: 1}"
	                         : "{class: clock, res: qdss, val: 0}";
	IOReturn rc = qmp->sendText(msg, 2000u);
	qmp->release();
	if (rc == kIOReturnSuccess) fWrites++;
	return rc;
#else
	(void)enable;
	return kIOReturnUnsupported;
#endif
}

IOReturn
IOQcomICNSS::sendWlfwSync(uint32_t node, uint32_t port, uint16_t msgId,
    const void *reqTlv, uint32_t reqLen,
    void *respTlv, uint32_t respCap, uint32_t *respLenOut)
{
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
	return fWlfwClient.sendRequestSync(node, port, msgId, reqTlv, reqLen,
	    respTlv, respCap, respLenOut, kIOQcomWlfwProbeTimeoutMs);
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

	uint8_t respTlv[128];
	uint32_t respLen = 0u;
	IOReturn rc = sendWlfwSync(node, port, kIOQcomWlfwMsgIndRegister,
	    reqTlv, reqLen, respTlv, (uint32_t)sizeof(respTlv), &respLen);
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

/* ---- Power & MSA Helpers ---- */

IOReturn
IOQcomICNSS::powerRailsAndQdss(bool enable)
{
	if (!enable) {
		IOReturn qrc = kIOReturnSuccess;
		if (fQdssOn) {
			qrc = setQdssClock(false);
			if (qrc == kIOReturnSuccess) fQdssOn = false;
			SWEET_LOG_INFO("SWEET ICNSS: planID=W1 phase=qdss en=0 result=%d\n", qrc);
		}
		if (!fVrmTouched) {
			fVrmPowered = false;
			return qrc;
		}
		IOReturn vrc = kIOReturnSuccess;
		for (int i = (int)kIOQcomIcnssVrmRailCount - 1; i >= 0; --i) {
			const IOQcomIcnssVrmRailSpec &r = kMh2lmVrmRails[i];
			IOReturn rc = setVrmRail(r.name, r.voltageMv, r.mode, false);
			if (rc != kIOReturnSuccess && vrc == kIOReturnSuccess) vrc = rc;
		}
		fVrmPowered = false;
		if (vrc == kIOReturnSuccess) fVrmTouched = false;
		SWEET_LOG_INFO("SWEET ICNSS: planID=W1 phase=vrm-off rails=4 result=%d\n", vrc);
		return (qrc != kIOReturnSuccess) ? qrc : vrc;
	}

	/* Enable strictly the 4 LG G8X rails in DT order: ldoa1 -> ldoa7 -> ldoc2 -> ldoc11. */
	fVrmTouched = true;
	for (uint32_t i = 0u; i < kIOQcomIcnssVrmRailCount; ++i) {
		const IOQcomIcnssVrmRailSpec &r = kMh2lmVrmRails[i];
		IOReturn rc = setVrmRail(r.name, r.voltageMv, r.mode, true);
		SWEET_LOG_INFO("SWEET ICNSS: planID=W1 phase=vrm-on rail=%s mv=%u mode=%u result=%d\n",
		    r.name, r.voltageMv, r.mode, rc);
		if (rc != kIOReturnSuccess) {
			(void)powerRailsAndQdss(false);
			return rc;
		}
	}
	fVrmPowered = true;

	IOReturn qrc = setQdssClock(true);
	SWEET_LOG_INFO("SWEET ICNSS: planID=W1 phase=qdss en=1 result=%d\n", qrc);
	if (qrc != kIOReturnSuccess) {
		(void)powerRailsAndQdss(false);
		return qrc;
	}
	fQdssOn = true;
	return kIOReturnSuccess;
}

void
IOQcomICNSS::revokeMsaRegions(void)
{
	const uint32_t hlosMask = (1u << 3u); /* kIOQcomVmHlos */
	for (uint32_t i = 0u; i < fMsaRegionCount && i < kIOQcomIcnssMaxMsaRegions; ++i) {
		IOQcomWlfwMsaRegion &reg = fMsaRegions[i];
		if (reg.assignedOwnersMask != 0u) {
			IOReturn rc = scmAssignMsaRegion(reg.addr, reg.size,
			    reg.assignedOwnersMask, hlosMask, 7u /* RWX */);
			SWEET_LOG_INFO(
			    "SWEET ICNSS: planID=W1 phase=msa-revoke idx=%u addr=%#llx sz=%#x result=%d\n",
			    i, (unsigned long long)reg.addr, reg.size, rc);
			if (rc == kIOReturnSuccess) {
				reg.assignedOwnersMask = 0u;
			}
		}
	}
	fMsaAssigned = false;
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
IOQcomICNSS::pdrWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomICNSS *self = (IOQcomICNSS *)p0;
	if (self) self->runPdrWork();
}

void
IOQcomICNSS::wlfwWatcherTrampoline(void *ctx, bool arrived, uint32_t service,
    uint32_t instance, uint32_t node, uint32_t port)
{
	IOQcomICNSS *self = (IOQcomICNSS *)ctx;
	if (self) self->handleWlfwServiceEvent(arrived, service, instance, node, port);
}

void
IOQcomICNSS::pdrWatcherTrampoline(void *ctx, bool arrived, uint32_t service,
    uint32_t instance, uint32_t node, uint32_t port)
{
	IOQcomICNSS *self = (IOQcomICNSS *)ctx;
	if (self) self->handlePdrServiceEvent(arrived, service, instance, node, port);
}

void
IOQcomICNSS::wlfwIndTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen)
{
	IOQcomICNSS *self = (IOQcomICNSS *)ctx;
	if (self) self->handleWlfwIndication(srcNode, srcPort, msgId, tlvData, tlvLen);
}

void
IOQcomICNSS::pdrIndTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen)
{
	IOQcomICNSS *self = (IOQcomICNSS *)ctx;
	if (self) self->handlePdrIndication(srcNode, srcPort, msgId, tlvData, tlvLen);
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

	bool needSmmu = false, needMac = false;
	uint32_t sid = 0u, sidMask = 0u;
	IOQcomQRTR *qrtr = NULL;
	IOLockLock(fLock);
	if (!fStopping) {
		needSmmu = !fSmmuChecked;
		needMac  = !fMacValid;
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

	if (needMac) {
		uint8_t mac[6];
		if (readFtmWlanMac(mac)) {
			IOLockLock(fLock);
			memcpy(fMac, mac, 6u);
			fMacValid = true;
			IOLockUnlock(fLock);
			SWEET_LOG_INFO(
			    "SWEET ICNSS: planID=W1 phase=ftm-mac result=0 src=ftm@0x6000 mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
			    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
		}
	}

	if (!qrtr) return;

	/* Register BOTH WLFW (69) and SERVREG_NOTIF (66:46081) watchers strictly OUTSIDE fLock
	 * because addServiceWatcher() synchronously replays existing matching services! */
	uint32_t wlfwWatchId = 0u, pdrWatchId = 0u;
	IOReturn rcW = qrtr->addServiceWatcher(kIOQcomIcnssQmiSvcWlfw, 0u, 0u,
	    &IOQcomICNSS::wlfwWatcherTrampoline, this, &wlfwWatchId);
	IOReturn rcP = qrtr->addServiceWatcher(kIOQcomIcnssQmiSvcServregNotif, 0xffffffffu,
	    kIOQcomIcnssServregWlanInst, &IOQcomICNSS::pdrWatcherTrampoline, this, &pdrWatchId);
	qrtr->release();

	IOLockLock(fLock);
	if (rcW == kIOReturnSuccess) {
		fQrtrBound   = true;
		fQrtrWatchId = wlfwWatchId;
	}
	if (rcP == kIOReturnSuccess) {
		fPdrWatchId = pdrWatchId;
	}
	IOLockUnlock(fLock);

	SWEET_LOG_INFO(
	    "SWEET ICNSS: planID=W0 phase=qrtr-watch result=%d svc=%u watch-id=%u pdr-id=%u writes=%u\n",
	    rcW, kIOQcomIcnssQmiSvcWlfw, wlfwWatchId, pdrWatchId, fWrites);
}

void
IOQcomICNSS::handlePdrServiceEvent(bool arrived, uint32_t service, uint32_t instance,
    uint32_t node, uint32_t port)
{
	(void)service; (void)instance;
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	bool shouldRun = false;
	IOLockLock(fLock);
	if (!fStopping) {
		fPdrArrived = arrived;
		fPdrNode    = node;
		fPdrPort    = port;
		if (arrived && !fPdrSubscribed && !fPdrScheduled && fPdrCall != NULL) {
			fPdrScheduled = true;
			shouldRun = true;
		}
	}
	IOLockUnlock(fLock);

	if (shouldRun) {
		thread_call_enter(fPdrCall);
	}
}

void
IOQcomICNSS::handlePdrIndication(uint32_t srcNode, uint32_t srcPort,
    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen)
{
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
	if (msgId != kIOQcomPdrMsgStateInd) return;

	uint32_t st = 0u;
	uint16_t txnId = 0u;
	if (!ioQcomPdrDecodeStateInd(tlvData, tlvLen, kWlanPdrDomain, &st, &txnId)) return;

	bool shouldAck = false;
	IOLockLock(fLock);
	if (!fStopping && srcNode == fPdrNode && srcPort == fPdrPort) {
		fPdrState      = st;
		fPdrAckPending = true;
		fPdrAckTxnId   = txnId;
		if (fPdrCall != NULL) {
			shouldAck = true;
		}
	}
	IOLockUnlock(fLock);

	SWEET_LOG_INFO("SWEET ICNSS: planID=W1 phase=pdr-ind domain=%s state=%#x txn=%u\n",
	    kWlanPdrDomain, st, (unsigned)txnId);

	if (shouldAck) {
		thread_call_enter(fPdrCall);
	}
}

void
IOQcomICNSS::runPdrWork(void)
{
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	bool needSub = false, needAck = false;
	uint32_t node = 0u, port = 0u;
	uint16_t ackTxn = 0u;
	IOQcomQRTR *qrtr = NULL;
	IOLockLock(fLock);
	if (!fStopping && fPdrArrived) {
		node = fPdrNode;
		port = fPdrPort;
		if (!fPdrSubscribed) needSub = true;
		if (fPdrAckPending) {
			needAck = true;
			ackTxn  = fPdrAckTxnId;
			fPdrAckPending = false;
		}
		if (fQrtr) {
			qrtr = fQrtr;
			qrtr->retain();
		}
	}
	IOLockUnlock(fLock);

	if (!qrtr) qrtr = IOQcomQRTR::copyController();
	if (!qrtr) return;

	IOReturn orc = fPdrClient.open(qrtr, &IOQcomICNSS::pdrIndTrampoline, this);
	qrtr->release();
	if (orc != kIOReturnSuccess && orc != kIOReturnBusy) return;

	if (needSub) {
		uint8_t req[48], resp[64];
		uint32_t reqLen = 0u, respLen = 0u;
		if (ioQcomPdrEncodeRegisterReq(kWlanPdrDomain, req, (uint32_t)sizeof(req), &reqLen)) {
			IOReturn rc = fPdrClient.sendRequestSync(node, port, kIOQcomPdrMsgRegister,
			    req, reqLen, resp, (uint32_t)sizeof(resp), &respLen, 2000u);
			uint32_t curState = 0u;
			uint16_t qres = 1u, qerr = 0u;
			if (rc == kIOReturnSuccess) {
				IOQcomQmiTlvReader rd(resp, respLen);
				if (rd.readResult(&qres, &qerr) && qres == 0u) {
					(void)rd.readU32(0x10u, &curState);
					IOLockLock(fLock);
					fPdrSubscribed = true;
					fPdrState = curState;
					IOLockUnlock(fLock);
				}
			}
			SWEET_LOG_INFO(
			    "SWEET ICNSS: planID=W1 phase=pdr-sub result=%d qmi-err=%u node=%u port=%u state=%#x\n",
			    rc, (unsigned)qerr, node, port, curState);
		}
	}

	if (needAck) {
		uint8_t req[48], resp[32];
		uint32_t reqLen = 0u, respLen = 0u;
		if (ioQcomPdrEncodeAckReq(kWlanPdrDomain, ackTxn, req, (uint32_t)sizeof(req), &reqLen)) {
			IOReturn arc = fPdrClient.sendRequestSync(node, port, kIOQcomPdrMsgStateAck,
			    req, reqLen, resp, (uint32_t)sizeof(resp), &respLen, 2000u);
			if (arc == kIOReturnSuccess) {
				IOLockLock(fLock);
				fPdrAcks++;
				IOLockUnlock(fLock);
			}
		}
	}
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

	uint32_t node = 0u, port = 0u, mode = 1u;
	uint64_t msaBase = 0ULL, msaSize = 0ULL;
	bool active = false, needMac = false;
	IOLockLock(fLock);
	if (!fStopping && fWlfwArrived) {
		active  = true;
		node    = fWlfwNode;
		port    = fWlfwPort;
		mode    = fMode;
		msaBase = fMsaBase;
		msaSize = fMsaSize;
		needMac = !fMacValid;
	}
	IOLockUnlock(fLock);
	if (!active) return;

	/* Retry FTM MAC read once now that UFS is guaranteed ready. */
	if (needMac) {
		uint8_t mac[6];
		if (readFtmWlanMac(mac)) {
			IOLockLock(fLock);
			memcpy(fMac, mac, 6u);
			fMacValid = true;
			IOLockUnlock(fLock);
			SWEET_LOG_INFO(
			    "SWEET ICNSS: planID=W1 phase=ftm-mac result=0 src=ftm@0x6000 mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
			    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
		}
	}

	/* Step 1: WLFW_IND_REGISTER_REQ (0x0020). */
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
	    "SWEET ICNSS: planID=W0 phase=wlfw-ind-reg result=%d qmi-err=%u has-status=%u fw-status=%#llx writes=%u\n",
	    rc, (unsigned)qmiErr, hasStatus ? 1u : 0u, (unsigned long long)fwStatus, fWrites);

	/* W0 read-only mode stops here with 0 hardware writes! */
	if (mode < 2u || rc != kIOReturnSuccess || (hasStatus && (fwStatus & 1ULL) != 0ULL)) {
		return;
	}
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	/* Step 2: Program apps_smmu Stage-1 Context Bank + SMR (0x0640/0x1). */
	uint32_t cb = 0u, smr = 0u;
	IOReturn smmuRc = setupSmmuStage1(&cb, &smr);
	SWEET_LOG_INFO("SWEET ICNSS: planID=W1 phase=smmu-bind result=%d cb=%u smr=%u sid=%#x/%#x\n",
	    smmuRc, cb, smr, fSid, fSidMask);
	if (smmuRc != kIOReturnSuccess) {
		return;
	}

	/* Step 3: WLFW_MSA_INFO_REQ (0x002d) -> validate -> SCM assignMem. */
	uint8_t msaReq[32], msaResp[128];
	uint32_t msaReqLen = 0u, msaRespLen = 0u;
	IOQcomWlfwMsaRegion regions[kIOQcomIcnssMaxMsaRegions];
	uint32_t regionCount = 0u;
	uint16_t msaQerr = 0u;

	if (!ioQcomWlfwEncodeMsaInfoReq(msaBase, (uint32_t)msaSize, msaReq, (uint32_t)sizeof(msaReq), &msaReqLen)) {
		teardownSmmuStage1();
		return;
	}
	IOReturn mrc = sendWlfwSync(node, port, kIOQcomWlfwMsgMsaInfo,
	    msaReq, msaReqLen, msaResp, (uint32_t)sizeof(msaResp), &msaRespLen);
	bool msaDecoded = (mrc == kIOReturnSuccess) &&
	    ioQcomWlfwDecodeMsaInfoResp(msaResp, msaRespLen, msaBase, msaSize,
	        regions, &regionCount, &msaQerr);
	SWEET_LOG_INFO("SWEET ICNSS: planID=W1 phase=msa-info result=%d qmi-err=%u regions=%u\n",
	    msaDecoded ? kIOReturnSuccess : (mrc != kIOReturnSuccess ? mrc : kIOReturnError),
	    (unsigned)msaQerr, regionCount);
	if (!msaDecoded) {
		teardownSmmuStage1();
		return;
	}

	const uint32_t hlosMask = (1u << 3u);
	for (uint32_t i = 0u; i < regionCount; ++i) {
		uint32_t owners = (1u << 15u) | (1u << 24u) |
		                  (regions[i].secureFlag ? 0u : (1u << 25u));
		IOReturn arc = scmAssignMsaRegion(regions[i].addr, regions[i].size,
		    hlosMask, owners, 6u /* RW */);
		SWEET_LOG_INFO(
		    "SWEET ICNSS: planID=W1 phase=msa-assign idx=%u addr=%#llx sz=%#x sec=%u owners=%#x result=%d\n",
		    i, (unsigned long long)regions[i].addr, regions[i].size,
		    (unsigned)regions[i].secureFlag, owners, arc);
		if (arc != kIOReturnSuccess) {
			fMsaRegionCount = i;
			for (uint32_t j = 0u; j < i; ++j) fMsaRegions[j] = regions[j];
			revokeMsaRegions();
			teardownSmmuStage1();
			return;
		}
		regions[i].assignedOwnersMask = owners;
	}

	IOLockLock(fLock);
	fMsaRegionCount = regionCount;
	for (uint32_t i = 0u; i < regionCount; ++i) fMsaRegions[i] = regions[i];
	fMsaAssigned = true;
	IOLockUnlock(fLock);

	/* Step 4: WLFW_MSA_READY_REQ (0x002e). */
	uint8_t readyResp[64];
	uint32_t readyLen = 0u;
	IOReturn rrc = sendWlfwSync(node, port, kIOQcomWlfwMsgMsaReady,
	    NULL, 0u, readyResp, (uint32_t)sizeof(readyResp), &readyLen);
	uint16_t rres = 1u, rerr = 0u;
	bool msaReadyOk = false;
	if (rrc == kIOReturnSuccess) {
		IOQcomQmiTlvReader rd(readyResp, readyLen);
		msaReadyOk = (rd.readResult(&rres, &rerr) && rres == 0u);
	}
	SWEET_LOG_INFO("SWEET ICNSS: planID=W1 phase=msa-ready result=%d qmi-err=%u\n",
	    msaReadyOk ? kIOReturnSuccess : (rrc != kIOReturnSuccess ? rrc : kIOReturnError),
	    (unsigned)rerr);
	if (!msaReadyOk) {
		revokeMsaRegions();
		teardownSmmuStage1();
		return;
	}
	IOLockLock(fLock);
	fMsaReadySent = true;
	IOLockUnlock(fLock);

	/* Step 5: WLFW_CAP_REQ (0x0024). */
	uint8_t capResp[256];
	uint32_t capLen = 0u;
	IOQcomWlfwCapInfo cap;
	uint16_t capQerr = 0u;
	IOReturn crc = sendWlfwSync(node, port, kIOQcomWlfwMsgCap,
	    NULL, 0u, capResp, (uint32_t)sizeof(capResp), &capLen);
	bool capOk = (crc == kIOReturnSuccess) &&
	    ioQcomWlfwDecodeCapResp(capResp, capLen, &cap, &capQerr);
	if (!capOk) {
		SWEET_LOG_ERROR("SWEET ICNSS: planID=W1 phase=wlfw-cap result=%d qmi-err=%u\n",
		    (crc != kIOReturnSuccess) ? crc : kIOReturnError, (unsigned)capQerr);
		revokeMsaRegions();
		teardownSmmuStage1();
		return;
	}
	IOLockLock(fLock);
	fCap   = cap;
	fCapOk = true;
	IOLockUnlock(fLock);
	SWEET_LOG_INFO(
	    "SWEET ICNSS: planID=W1 phase=wlfw-cap result=0 chip=%#x/%#x board=%#x soc=%#x fw=%#x ts=\"%s\"\n",
	    cap.chipId, cap.chipFamily, cap.boardId, cap.socId, cap.fwVersion,
	    cap.fwTimestamp[0] ? cap.fwTimestamp : "?");

	/* Step 6: Power on the 4 LG G8X VRM rails (NO ldoc10!) + AOSS QMP QDSS clock. */
	IOReturn prc = powerRailsAndQdss(true);
	if (prc != kIOReturnSuccess) {
		SWEET_LOG_ERROR("SWEET ICNSS: planID=W1 phase=power-on result=%d\n", prc);
		revokeMsaRegions();
		teardownSmmuStage1();
		return;
	}

	IOLockLock(fLock);
	fW1Ready = true;
	IOLockUnlock(fLock);

	SWEET_LOG_INFO(
	    "SWEET ICNSS: planID=W1 phase=w1-ready result=0 smmu=%u/%u msa=%u vrm=4 qdss=1 chip=%#x board=%#x\n",
	    cb, smr, regionCount, cap.chipId, cap.boardId);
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

	uint32_t mode = 2u; /* Default: W1 live bring-up (0=off, 1=W0 recon, 2=W1 live) */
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
	fPdrCall   = thread_call_allocate(&IOQcomICNSS::pdrWorkTrampoline, (thread_call_param_t)this);
	if (!fLock || !fBindCall || !fProbeCall || !fPdrCall) {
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

bool
IOQcomICNSS::copyWlanMac(uint8_t out[6])
{
	if (!out || !fLock) return false;
	bool valid = false;
	IOLockLock(fLock);
	if (fMacValid) {
		memcpy(out, fMac, 6u);
		valid = true;
	}
	IOLockUnlock(fLock);
	return valid;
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
	out->smmuActive      = fSmmuActive;
	out->smmuCb          = fSmmuCb;
	out->smmuSmr         = fSmmuSmr;
	out->qrtrBound       = fQrtrBound;
	out->qrtrWatchId     = fQrtrWatchId;
	out->pdrSubscribed   = fPdrSubscribed;
	out->pdrState        = fPdrState;
	out->pdrAcks         = fPdrAcks;
	out->macValid        = fMacValid;
	memcpy(out->mac, fMac, 6u);
	out->wlfwArrived     = fWlfwArrived;
	out->wlfwInstance    = fWlfwInstance;
	out->wlfwNode        = fWlfwNode;
	out->wlfwPort        = fWlfwPort;
	out->indRegAttempted = fIndRegAttempted;
	out->indRegOk        = fIndRegOk;
	out->indRegQmiErr    = fIndRegQmiErr;
	out->hasFwStatus     = fHasFwStatus;
	out->fwStatus        = fFwStatus;
	out->msaRegionCount  = fMsaRegionCount;
	out->msaAssigned     = fMsaAssigned;
	out->msaReadySent    = fMsaReadySent;
	out->capOk           = fCapOk;
	out->cap             = fCap;
	out->vrmPowered      = fVrmPowered;
	out->qdssOn          = fQdssOn;
	out->w1Ready         = fW1Ready;
	out->indCount        = fIndCount;
	out->writes          = fWrites;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

void
IOQcomICNSS::shutdownNow(void)
{
	shutdown();
}

void
IOQcomICNSS::shutdown(void)
{
	if (__atomic_exchange_n(&fStopping, true, __ATOMIC_ACQ_REL)) return;

	if (fQrtrNotifier) {
		fQrtrNotifier->remove();
		fQrtrNotifier = NULL;
	}
	if (fBindCall)  thread_call_cancel_wait(fBindCall);
	if (fProbeCall) thread_call_cancel_wait(fProbeCall);
	if (fPdrCall)   thread_call_cancel_wait(fPdrCall);

	/* Symmetric W1 hardware teardown: QDSS off -> 4-rail VRM disable -> SCM MSA revoke -> SMMU unbind. */
	if (fQdssOn || fVrmTouched) {
		(void)powerRailsAndQdss(false);
	}
	if (fMsaAssigned) {
		revokeMsaRegions();
	}
	if (fSmmuActive) {
		teardownSmmuStage1();
	}

	IOQcomQRTR *qrtr = NULL;
	uint32_t wlfwWatchId = 0u, pdrWatchId = 0u;
	SweetRPMh *rpmh = NULL;
	uint64_t rpmhCid = 0ULL;
	if (fLock) {
		IOLockLock(fLock);
		fReady       = false;
		fW1Ready     = false;
		qrtr         = fQrtr;
		fQrtr        = NULL;
		wlfwWatchId  = fQrtrBound ? fQrtrWatchId : 0u;
		pdrWatchId   = fPdrWatchId;
		fQrtrBound   = false;
		fQrtrWatchId = 0u;
		fPdrWatchId  = 0u;
		rpmh         = fRpmh;
		fRpmh        = NULL;
		rpmhCid      = fRpmhClient;
		fRpmhClient  = 0ULL;
		IOLockUnlock(fLock);
	}

	fWlfwClient.close();
	fPdrClient.close();
	if (qrtr) {
		if (wlfwWatchId != 0u) (void)qrtr->removeServiceWatcher(wlfwWatchId);
		if (pdrWatchId != 0u)  (void)qrtr->removeServiceWatcher(pdrWatchId);
		qrtr->release();
	}
#if !defined(SWEET_ICNSS_HOST_TEST)
	if (rpmh) {
		if (rpmhCid != 0ULL) (void)rpmh->detachConsumer(rpmhCid);
		rpmh->release();
	}
#else
	(void)rpmh; (void)rpmhCid;
#endif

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
	if (fPdrCall)   { thread_call_free(fPdrCall);   fPdrCall   = NULL; }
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

extern "C" void
sweet_icnss_shutdown(void)
{
	IOQcomICNSS *ctrl = IOQcomICNSS::copyController();
	if (!ctrl) return;
	ctrl->shutdownNow();
	ctrl->release();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
