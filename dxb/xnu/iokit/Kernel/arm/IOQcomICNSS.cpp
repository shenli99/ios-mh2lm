/*
 * Qualcomm SM8150 WCN3990 Integrated Wi-Fi Platform Driver (IOQcomICNSS) — W0 + W1 + W2 + W3a.
 */
#include "IOQcomICNSS.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include "IOQcomServiceReady.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#if !defined(SWEET_ICNSS_HOST_TEST)
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#endif
#include <IOKit/IOPlatformExpert.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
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
#include "IOQcomSMP2P.h"
#include "IOQcomWcn3990.h"
#include "SweetRPMh.h"
#include "../../../bsd/dev/sweet_wifi_bridge.h"
#endif
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

namespace {

static const char kWlanPdrDomain[]    = "msm/modem/wlan_pd";
#if !defined(SWEET_ICNSS_HOST_TEST)
static const char kVendorBdfPath[]    = "/etc/wifi/GLOBAL/bdwlan.bin";
static const char kModemBdfFallback[] = "image/bdwlan.bin";
#endif

/*
 * Strict LG G8X (mh2lm) WCN3990 4-rail VRM table (sm8150.dtsi:3850-3855).
 * ldoc10 is NOT wired on LG G8X and must NEVER be included here!
 * PMIC5 LDO mode=7 is RPMH_REGULATOR_MODE_PMIC5_LDO_HPM (mode=4 is LPM ~10mA,
 * which starves WCN3990 RF PA/LNA on ldoc11/ldoc2; sm8150-regulator.dtsi has
 * qcom,mode-threshold-currents = <0 1>, switching all 4 rails to HPM on active load).
 */
static const IOQcomIcnssVrmRailSpec kMh2lmVrmRails[kIOQcomIcnssVrmRailCount] = {
	{ "ldoa1",   752u, 7u }, /* pm8150_l1  vdd-cx-mx   (752 mV,  HPM) */
	{ "ldoa7",  1800u, 7u }, /* pm8150_l7  vdd-1.8-xo  (1800 mV, HPM) */
	{ "ldoc2",  1304u, 7u }, /* pm8150l_l2 vdd-1.3-rfa (1304 mV, HPM) */
	{ "ldoc11", 3312u, 7u }, /* pm8150l_l11 vdd-3.3-ch0 (3312 mV, HPM) */
};

static inline uint16_t
icnssLe16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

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

static inline void
icnssPutLe16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void
icnssPutLe32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

/* ---- Read-only ext4 helpers (pure, zero writes, bounded memory) ---- */

struct Ext4SbInfo {
	uint32_t blockSize;
	uint32_t inodesCount;
	uint64_t blocksCount;
	uint32_t inodesPerGroup;
	uint32_t inodeSize;
	uint32_t descSize;
	bool     is64Bit;
};

static bool
ext4ParseSuperblock(IOQcomExt4ReadAtFn readAt, void *ctx, Ext4SbInfo *sbOut)
{
	uint8_t sb[1024];
	if (!readAt(ctx, 1024ULL, sb, (uint32_t)sizeof(sb))) return false;
	if (icnssLe16(sb + 0x38u) != 0xef53u) return false;

	uint32_t inodesCount    = icnssLe32(sb + 0x00u);
	uint32_t blocksLo       = icnssLe32(sb + 0x04u);
	uint32_t logBlockSize   = icnssLe32(sb + 0x18u);
	uint32_t inodesPerGroup = icnssLe32(sb + 0x28u);
	uint32_t revLevel       = icnssLe32(sb + 0x4cu);
	uint32_t featIncompat   = icnssLe32(sb + 0x60u);

	if (inodesCount < 2u || inodesPerGroup == 0u || logBlockSize > 4u) return false;
	uint32_t blockSize = 1024u << logBlockSize;
	if (blockSize < 1024u || blockSize > 16384u) return false;

	uint32_t inodeSize = (revLevel >= 1u) ? (uint32_t)icnssLe16(sb + 0x58u) : 128u;
	if (inodeSize < 128u || inodeSize > blockSize) return false;

	bool is64Bit = (featIncompat & 0x80u) != 0u;
	uint32_t rawDesc = (uint32_t)icnssLe16(sb + 0xfeu);
	uint32_t descSize = (is64Bit && rawDesc >= 64u) ? rawDesc : 32u;
	if (descSize > 1024u) return false;

	uint64_t blocksCount = (uint64_t)blocksLo;
	if (is64Bit) {
		blocksCount |= ((uint64_t)icnssLe32(sb + 0x150u) << 32);
	}
	if (blocksCount == 0ULL) return false;

	sbOut->blockSize      = blockSize;
	sbOut->inodesCount    = inodesCount;
	sbOut->blocksCount    = blocksCount;
	sbOut->inodesPerGroup = inodesPerGroup;
	sbOut->inodeSize      = inodeSize;
	sbOut->descSize       = descSize;
	sbOut->is64Bit        = is64Bit;
	return true;
}

static bool
ext4ReadInode128(IOQcomExt4ReadAtFn readAt, void *ctx, const Ext4SbInfo &sb,
    uint32_t ino, uint8_t inodeOut[128])
{
	if (ino == 0u || ino > sb.inodesCount) return false;
	uint32_t grp = (ino - 1u) / sb.inodesPerGroup;
	uint32_t idx = (ino - 1u) % sb.inodesPerGroup;
	uint64_t gdtBlock = (sb.blockSize > 1024u) ? 1ULL : 2ULL;
	uint64_t gdtOff = gdtBlock * (uint64_t)sb.blockSize + (uint64_t)grp * (uint64_t)sb.descSize;

	uint8_t gd[64];
	uint32_t gdReadLen = (sb.descSize >= 64u) ? 64u : 32u;
	if (!readAt(ctx, gdtOff, gd, gdReadLen)) return false;

	uint64_t itblBlock = (uint64_t)icnssLe32(gd + 8u);
	if (sb.is64Bit && sb.descSize >= 64u) {
		itblBlock |= ((uint64_t)icnssLe32(gd + 40u) << 32);
	}
	if (itblBlock == 0ULL || itblBlock >= sb.blocksCount) return false;

	uint64_t inoOff = itblBlock * (uint64_t)sb.blockSize + (uint64_t)idx * (uint64_t)sb.inodeSize;
	return readAt(ctx, inoOff, inodeOut, 128u);
}

static bool
ext4ReadExtentNode(IOQcomExt4ReadAtFn readAt, void *ctx, const Ext4SbInfo &sb,
    const uint8_t *nodeBuf, uint32_t nodeLen, uint32_t maxDepth,
    uint8_t *dst, uint32_t fileSize, uint8_t *blkScratch)
{
	if (nodeLen < 12u) return false;
	uint16_t magic   = icnssLe16(nodeBuf + 0u);
	uint16_t entries = icnssLe16(nodeBuf + 2u);
	uint16_t depth   = icnssLe16(nodeBuf + 6u);
	if (magic != 0xf30au || depth > maxDepth) return false;
	if (12u + (uint32_t)entries * 12u > nodeLen) return false;

	if (depth == 0u) {
		for (uint16_t i = 0u; i < entries; ++i) {
			const uint8_t *ee = nodeBuf + 12u + (uint32_t)i * 12u;
			uint32_t eeBlock  = icnssLe32(ee + 0u);
			uint16_t rawLen   = icnssLe16(ee + 4u);
			if (rawLen > 32768u) continue; /* Unwritten extent -> stays zero */
			uint32_t eeLen    = (uint32_t)rawLen;
			uint64_t physBlk  = (uint64_t)icnssLe32(ee + 8u) |
			                    ((uint64_t)icnssLe16(ee + 6u) << 32);
			if (eeLen == 0u) continue;
			if (physBlk >= sb.blocksCount || (uint64_t)eeLen > sb.blocksCount - physBlk) {
				return false;
			}
			for (uint32_t k = 0u; k < eeLen; ++k) {
				uint64_t logicalOff = (uint64_t)(eeBlock + k) * (uint64_t)sb.blockSize;
				if (logicalOff >= (uint64_t)fileSize) break;
				uint64_t diskOff = (physBlk + (uint64_t)k) * (uint64_t)sb.blockSize;
				if (!readAt(ctx, diskOff, blkScratch, sb.blockSize)) return false;
				uint32_t rem = fileSize - (uint32_t)logicalOff;
				uint32_t cp  = (rem < sb.blockSize) ? rem : sb.blockSize;
				memcpy(dst + (size_t)logicalOff, blkScratch, cp);
			}
		}
		return true;
	}

	uint8_t *childBuf = (uint8_t *)IOMallocData(sb.blockSize);
	if (!childBuf) return false;
	bool ok = true;
	for (uint16_t i = 0u; i < entries; ++i) {
		const uint8_t *ei = nodeBuf + 12u + (uint32_t)i * 12u;
		uint64_t leafBlk = (uint64_t)icnssLe32(ei + 4u) |
		                   ((uint64_t)icnssLe16(ei + 8u) << 32);
		if (leafBlk == 0ULL || leafBlk >= sb.blocksCount) { ok = false; break; }
		if (!readAt(ctx, leafBlk * (uint64_t)sb.blockSize, childBuf, sb.blockSize)) {
			ok = false; break;
		}
		if (!ext4ReadExtentNode(readAt, ctx, sb, childBuf, sb.blockSize,
		    depth - 1u, dst, fileSize, blkScratch)) {
			ok = false; break;
		}
	}
	IOFreeData(childBuf, sb.blockSize);
	return ok;
}

static bool
ext4ReadInodeContent(IOQcomExt4ReadAtFn readAt, void *ctx, const Ext4SbInfo &sb,
    const uint8_t inode[128], uint8_t *dst, uint32_t fileSize)
{
	if (fileSize == 0u) return true;
	memset(dst, 0, fileSize);
	uint8_t *blkScratch = (uint8_t *)IOMallocData(sb.blockSize);
	if (!blkScratch) return false;

	uint32_t flags = icnssLe32(inode + 0x20u);
	bool ok = false;
	if ((flags & 0x80000u) != 0u) {
		/* EXT4_EXTENTS_FL */
		ok = ext4ReadExtentNode(readAt, ctx, sb, inode + 0x28u, 60u, 4u,
		    dst, fileSize, blkScratch);
	} else {
		/* Classic direct block pointers (0..11) */
		uint32_t numBlocks = (fileSize + sb.blockSize - 1u) / sb.blockSize;
		if (numBlocks <= 12u) {
			ok = true;
			for (uint32_t k = 0u; k < numBlocks; ++k) {
				uint32_t blk = icnssLe32(inode + 0x28u + k * 4u);
				if (blk == 0u) continue;
				if ((uint64_t)blk >= sb.blocksCount) { ok = false; break; }
				uint64_t off = (uint64_t)k * (uint64_t)sb.blockSize;
				if (!readAt(ctx, (uint64_t)blk * (uint64_t)sb.blockSize, blkScratch, sb.blockSize)) {
					ok = false; break;
				}
				uint32_t rem = fileSize - (uint32_t)off;
				uint32_t cp  = (rem < sb.blockSize) ? rem : sb.blockSize;
				memcpy(dst + (size_t)off, blkScratch, cp);
			}
		}
	}
	IOFreeData(blkScratch, sb.blockSize);
	return ok;
}

static bool
ext4LookupDirEntry(const uint8_t *dirData, uint32_t dirSize, uint32_t blockSize,
    const char *comp, uint32_t compLen, uint32_t *inoOut)
{
	if (!dirData || !comp || compLen == 0u || !inoOut) return false;
	for (uint32_t blkOff = 0u; blkOff < dirSize; blkOff += blockSize) {
		uint32_t blkEnd = blkOff + blockSize;
		if (blkEnd > dirSize) blkEnd = dirSize;
		uint32_t pos = blkOff;
		while (pos + 8u <= blkEnd) {
			uint32_t ino    = icnssLe32(dirData + pos + 0u);
			uint16_t recLen = icnssLe16(dirData + pos + 4u);
			uint8_t  nLen   = dirData[pos + 6u];
			if (recLen < 8u || pos + (uint32_t)recLen > blkEnd) break;
			if (ino != 0u && nLen == compLen && pos + 8u + (uint32_t)nLen <= pos + (uint32_t)recLen) {
				if (memcmp(dirData + pos + 8u, comp, compLen) == 0) {
					*inoOut = ino;
					return true;
				}
			}
			pos += (uint32_t)recLen;
		}
	}
	return false;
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

static IOQcomSingletonSlot<IOQcomICNSS> gIcnssSlot = { NULL, NULL };

#if !defined(SWEET_ICNSS_HOST_TEST)
enum : unsigned long {
	kIOQcomIcnssPowerStateOff   = 0ul,
	kIOQcomIcnssPowerStateOn    = 1ul,
	kIOQcomIcnssPowerStateCount = 2ul,
};

static IOPMPowerState kIOQcomIcnssPowerStates[kIOQcomIcnssPowerStateCount] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMDeviceUsable | kIOPMPowerOn, kIOPMPowerOn,
	  kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};
#endif

} /* namespace */

/* ---- Standalone Read-Only ext4 Single-File Reader (0 writes, host-testable) ---- */

IOReturn
ioQcomExt4ReadFile(IOQcomExt4ReadAtFn readAt, void *ctx,
    const char *absPath, uint8_t *dst, uint32_t dstCap, uint32_t *sizeOut)
{
	if (sizeOut) *sizeOut = 0u;
	if (!readAt || !absPath || !dst || dstCap == 0u || !sizeOut) return kIOReturnBadArgument;

	Ext4SbInfo sb;
	memset(&sb, 0, sizeof(sb));
	if (!ext4ParseSuperblock(readAt, ctx, &sb)) return kIOReturnUnsupported;

	uint32_t curIno = 2u; /* EXT4_ROOT_INO */
	const char *p = absPath;
	while (*p == '/') p++;
	if (*p == '\0') return kIOReturnBadArgument;

	uint8_t inode[128];
	while (*p != '\0') {
		const char *slash = p;
		while (*slash != '\0' && *slash != '/') slash++;
		uint32_t compLen = (uint32_t)(slash - p);
		if (compLen == 0u || compLen > 255u) return kIOReturnBadArgument;

		if (!ext4ReadInode128(readAt, ctx, sb, curIno, inode)) return kIOReturnIOError;
		uint16_t mode = icnssLe16(inode + 0x00u);
		if ((mode & 0xf000u) != 0x4000u) return kIOReturnNotFound; /* Must be directory */
		uint32_t dirSize = icnssLe32(inode + 0x04u);
		if (dirSize == 0u || dirSize > (1024u * 1024u)) return kIOReturnIOError;

		uint8_t *dirBuf = (uint8_t *)IOMallocData(dirSize);
		if (!dirBuf) return kIOReturnNoMemory;
		bool readOk = ext4ReadInodeContent(readAt, ctx, sb, inode, dirBuf, dirSize);
		uint32_t nextIno = 0u;
		bool found = readOk && ext4LookupDirEntry(dirBuf, dirSize, sb.blockSize, p, compLen, &nextIno);
		IOFreeData(dirBuf, dirSize);
		if (!readOk) return kIOReturnIOError;
		if (!found)  return kIOReturnNotFound;

		curIno = nextIno;
		p = slash;
		while (*p == '/') p++;
	}

	if (!ext4ReadInode128(readAt, ctx, sb, curIno, inode)) return kIOReturnIOError;
	uint16_t fmode = icnssLe16(inode + 0x00u);
	if ((fmode & 0xf000u) != 0x8000u) return kIOReturnNotFound; /* Must be regular file */
	uint64_t fsize = (uint64_t)icnssLe32(inode + 0x04u) |
	                 ((uint64_t)icnssLe32(inode + 0x6cu) << 32);
	if (fsize == 0ULL || fsize > (uint64_t)dstCap) return kIOReturnNoSpace;

	if (!ext4ReadInodeContent(readAt, ctx, sb, inode, dst, (uint32_t)fsize)) {
		return kIOReturnIOError;
	}
	*sizeOut = (uint32_t)fsize;
	return kIOReturnSuccess;
}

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
		/* QMI_STRING embedded in wlfw_fw_version_info_s_v01 carries a 1-byte length prefix. */
		uint32_t tsOff = 4u;
		uint32_t tsLen = (uint32_t)(l - 4u);
		if (tsLen >= 1u && v[4u] <= (tsLen - 1u)) {
			tsLen = v[4u];
			tsOff = 5u;
		}
		if (tsLen >= sizeof(capOut->fwTimestamp)) tsLen = (uint32_t)sizeof(capOut->fwTimestamp) - 1u;
		uint32_t outPos = 0u;
		for (uint32_t i = 0u; i < tsLen; ++i) {
			unsigned char c = v[tsOff + i];
			if (c == 0u) break;
			capOut->fwTimestamp[outPos++] = (c >= 0x20u && c <= 0x7eu && c != '"') ? (char)c : '?';
		}
		capOut->fwTimestamp[outPos] = '\0';
	}
	return true;
}

bool
ioQcomWlfwDecodePinConnectInd(const void *tlvData, uint32_t tlvLen,
    IOQcomWlfwPinConnectInfo *pinOut)
{
	if (pinOut) memset(pinOut, 0, sizeof(*pinOut));
	if (!tlvData || tlvLen == 0u || !pinOut) return false;
	IOQcomQmiTlvReader rd(tlvData, tlvLen);
	uint32_t v = 0u;
	if (rd.readU32(0x10u, &v)) {
		pinOut->hasPwr    = true;
		pinOut->pwrResult = v;
	}
	if (rd.readU32(0x11u, &v)) {
		pinOut->hasPhyIo    = true;
		pinOut->phyIoResult = v;
	}
	if (rd.readU32(0x12u, &v)) {
		pinOut->hasRf    = true;
		pinOut->rfResult = v;
	}
	return pinOut->hasPwr || pinOut->hasPhyIo || pinOut->hasRf;
}

bool
ioQcomWlfwEncodeHostCapReq(uint32_t daemonSupport,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || cap == 0u || !lenOut) return false;
	IOQcomQmiTlvWriter w(buf, cap);
	(void)w.putU32(0x10u, daemonSupport); /* daemon_support (QMI_UNSIGNED_4_BYTE) */
	if (!w.ok()) return false;
	*lenOut = w.length();
	return true;
}

bool
ioQcomWlfwEncodeDynFeatureMaskReq(uint64_t mask,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || cap == 0u || !lenOut) return false;
	IOQcomQmiTlvWriter w(buf, cap);
	(void)w.putU64(0x10u, mask); /* mask (QMI_UNSIGNED_8_BYTE) */
	if (!w.ok()) return false;
	*lenOut = w.length();
	return true;
}

bool
ioQcomWlfwEncodeBdfDownloadReq(uint32_t fileId, uint32_t totalSize,
    uint32_t segId, const uint8_t *chunk, uint16_t chunkLen, bool isEnd,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || !chunk || chunkLen == 0u || chunkLen > kIOQcomWlfwMaxDataSize ||
	    totalSize == 0u) {
		return false;
	}
	/* Wire format from LG SM8150 ath10k/qmi_wlfw_v01.c & hackios-raphael:
	 *   0x01: u8  valid = 1                 (3 + 1 = 4)
	 *   0x10: s32 file_id                   (3 + 4 = 7)
	 *   0x11: u32 total_size                (3 + 4 = 7)
	 *   0x12: u32 seg_id                    (3 + 4 = 7)
	 *   0x13: u16 data_len + u8[data_len]   (3 + 2 + chunkLen)
	 *   0x14: u8  end                       (3 + 1 = 4)
	 *   0x15: u8  bdf_type = 0 (BIN)        (3 + 1 = 4)
	 */
	uint32_t need = 4u + 7u + 7u + 7u + (5u + (uint32_t)chunkLen) + 4u + 4u;
	if (need > cap) return false;

	uint32_t pos = 0u;
	buf[pos++] = 0x01u; icnssPutLe16(buf + pos, 1u); pos += 2u;
	buf[pos++] = 1u;

	buf[pos++] = 0x10u; icnssPutLe16(buf + pos, 4u); pos += 2u;
	icnssPutLe32(buf + pos, fileId); pos += 4u;

	buf[pos++] = 0x11u; icnssPutLe16(buf + pos, 4u); pos += 2u;
	icnssPutLe32(buf + pos, totalSize); pos += 4u;

	buf[pos++] = 0x12u; icnssPutLe16(buf + pos, 4u); pos += 2u;
	icnssPutLe32(buf + pos, segId); pos += 4u;

	buf[pos++] = 0x13u; icnssPutLe16(buf + pos, (uint16_t)(2u + chunkLen)); pos += 2u;
	icnssPutLe16(buf + pos, chunkLen); pos += 2u;
	memcpy(buf + pos, chunk, chunkLen); pos += (uint32_t)chunkLen;

	buf[pos++] = 0x14u; icnssPutLe16(buf + pos, 1u); pos += 2u;
	buf[pos++] = isEnd ? 1u : 0u;

	buf[pos++] = 0x15u; icnssPutLe16(buf + pos, 1u); pos += 2u;
	buf[pos++] = 0u; /* WLFW_BDF_TYPE_BIN */

	*lenOut = pos;
	return true;
}

bool
ioQcomWlfwEncodeCalReportReq(uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || cap == 0u || !lenOut) return false;
	/* TLV 0x01: u8 meta_data_len = 0; TLV 0x11: u8 xo_cal_data = 0 (matches hackios-raphael). */
	IOQcomQmiTlvWriter w(buf, cap);
	(void)w.putU8(0x01u, 0u);
	(void)w.putU8(0x11u, 0u);
	if (!w.ok()) return false;
	*lenOut = w.length();
	return true;
}

bool
ioQcomWlfwEncodeMacAddrReq(const uint8_t mac[6],
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!mac || !ioQcomIcnssValidateMac(mac) || !buf || cap == 0u || !lenOut) return false;
	/* TLV 0x10: STATIC_ARRAY u8 mac_addr[6] (6 raw bytes, no length prefix). */
	IOQcomQmiTlvWriter w(buf, cap);
	(void)w.putBytes(0x10u, mac, 6u);
	if (!w.ok()) return false;
	*lenOut = w.length();
	return true;
}

/*
 * LG SM8150 WCN3990 default Copy-Engine target pipe config, HTC service-to-CE map,
 * and shadow register config (verbatim from drivers/net/wireless/ath/ath10k/snoc.c).
 */
static const IOQcomWlfwCeTgtPipeCfg kWcn3990DefaultTgtCeCfg[12] = {
	{  0u, 2u,   32u,  2048u, 0u }, /* CE0:  host->target HTC ctrl (PIPEDIR_OUT) */
	{  1u, 1u,   32u,  2048u, 0u }, /* CE1:  target->host HTT+HTC  (PIPEDIR_IN)  */
	{  2u, 1u,   64u,  2048u, 0u }, /* CE2:  target->host WMI      (PIPEDIR_IN)  */
	{  3u, 2u,   32u,  2048u, 0u }, /* CE3:  host->target WMI      (PIPEDIR_OUT) */
	{  4u, 2u,  256u,   256u, 8u }, /* CE4:  host->target HTT      (DIS_INTR)    */
	{  5u, 2u, 1024u,    64u, 8u }, /* CE5:  host->target HTT      (DIS_INTR)    */
	{  6u, 3u,   32u, 16384u, 0u }, /* CE6:  target autonomous     (INOUT)       */
	{  7u, 4u,    0u,     0u, 8u }, /* CE7:  host-only diag        (DIS_INTR)    */
	{  8u, 1u,   32u,  2048u, 0u }, /* CE8:  target to uMC         (PIPEDIR_IN)  */
	{  9u, 1u,   32u,  2048u, 0u }, /* CE9:  target->host HTT2     (PIPEDIR_IN)  */
	{ 10u, 1u,   32u,  2048u, 0u }, /* CE10: target->host HTT3     (PIPEDIR_IN)  */
	{ 11u, 1u,   32u,  2048u, 0u }, /* CE11: target->host pktlog   (PIPEDIR_IN)  */
};

static const IOQcomWlfwCeSvcPipeCfg kWcn3990DefaultSvcCeMap[20] = {
	{ 0x0104u, 2u,  3u }, { 0x0104u, 1u,  2u }, /* WMI_DATA_VO */
	{ 0x0102u, 2u,  3u }, { 0x0102u, 1u,  2u }, /* WMI_DATA_BK */
	{ 0x0101u, 2u,  3u }, { 0x0101u, 1u,  2u }, /* WMI_DATA_BE */
	{ 0x0103u, 2u,  3u }, { 0x0103u, 1u,  2u }, /* WMI_DATA_VI */
	{ 0x0100u, 2u,  3u }, { 0x0100u, 1u,  2u }, /* WMI_CONTROL */
	{ 0x0001u, 2u,  0u }, { 0x0001u, 1u,  2u }, /* RSVD_CTRL   */
	{ 0xfe00u, 2u,  0u }, { 0xfe00u, 1u,  2u }, /* TEST_RAW    */
	{ 0x0300u, 2u,  4u }, { 0x0300u, 1u,  1u }, /* HTT_DATA    */
	{ 0xfe00u, 2u,  5u },                       /* TEST_RAW    */
	{ 0x0301u, 1u,  9u },                       /* HTT_DATA2   */
	{ 0x0302u, 1u, 10u },                       /* HTT_DATA3   */
	{ 0x0600u, 1u, 11u },                       /* HTT_LOG     */
};

static const IOQcomWlfwShadowRegCfg kWcn3990DefaultShadowRegs[12] = {
	{  0u, (uint16_t)kIOQcomWcn3990CeSrWrIdxOff  },
	{  3u, (uint16_t)kIOQcomWcn3990CeSrWrIdxOff  },
	{  4u, (uint16_t)kIOQcomWcn3990CeSrWrIdxOff  },
	{  5u, (uint16_t)kIOQcomWcn3990CeSrWrIdxOff  },
	{  7u, (uint16_t)kIOQcomWcn3990CeSrWrIdxOff  },
	{  1u, (uint16_t)kIOQcomWcn3990CeDstWrIdxOff },
	{  2u, (uint16_t)kIOQcomWcn3990CeDstWrIdxOff },
	{  7u, (uint16_t)kIOQcomWcn3990CeDstWrIdxOff },
	{  8u, (uint16_t)kIOQcomWcn3990CeDstWrIdxOff },
	{  9u, (uint16_t)kIOQcomWcn3990CeDstWrIdxOff },
	{ 10u, (uint16_t)kIOQcomWcn3990CeDstWrIdxOff },
	{ 11u, (uint16_t)kIOQcomWcn3990CeDstWrIdxOff },
};

bool
ioQcomWlfwEncodeWlanCfgReq(const IOQcomWlfwCeTgtPipeCfg *tgtCfg, uint32_t tgtCount,
    const IOQcomWlfwCeSvcPipeCfg *svcCfg, uint32_t svcCount,
    const IOQcomWlfwShadowRegCfg *shadowCfg, uint32_t shadowCount,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || !lenOut || !tgtCfg || tgtCount == 0u || tgtCount > 12u ||
	    !svcCfg || svcCount == 0u || svcCount > 24u ||
	    !shadowCfg || shadowCount == 0u || shadowCount > 24u) {
		return false;
	}
	uint32_t t11Len = 1u + tgtCount * 20u;
	uint32_t t12Len = 1u + svcCount * 12u;
	uint32_t t13Len = 1u + shadowCount * 4u;
	uint32_t need   = (3u + t11Len) + (3u + t12Len) + (3u + t13Len);
	if (need > cap) return false;

	uint32_t pos = 0u;
	/* TLV 0x11: u8 tgt_cfg_len + wlfw_ce_tgt_pipe_cfg_s_v01[tgt_cfg_len] */
	buf[pos++] = 0x11u; icnssPutLe16(buf + pos, (uint16_t)t11Len); pos += 2u;
	buf[pos++] = (uint8_t)tgtCount;
	for (uint32_t i = 0u; i < tgtCount; ++i) {
		icnssPutLe32(buf + pos, tgtCfg[i].pipeNum);   pos += 4u;
		icnssPutLe32(buf + pos, tgtCfg[i].pipeDir);   pos += 4u;
		icnssPutLe32(buf + pos, tgtCfg[i].nentries);  pos += 4u;
		icnssPutLe32(buf + pos, tgtCfg[i].nbytesMax); pos += 4u;
		icnssPutLe32(buf + pos, tgtCfg[i].flags);     pos += 4u;
	}

	/* TLV 0x12: u8 svc_cfg_len + wlfw_ce_svc_pipe_cfg_s_v01[svc_cfg_len] */
	buf[pos++] = 0x12u; icnssPutLe16(buf + pos, (uint16_t)t12Len); pos += 2u;
	buf[pos++] = (uint8_t)svcCount;
	for (uint32_t i = 0u; i < svcCount; ++i) {
		icnssPutLe32(buf + pos, svcCfg[i].serviceId); pos += 4u;
		icnssPutLe32(buf + pos, svcCfg[i].pipeDir);   pos += 4u;
		icnssPutLe32(buf + pos, svcCfg[i].pipeNum);   pos += 4u;
	}

	/* TLV 0x13: u8 shadow_reg_len + wlfw_shadow_reg_cfg_s_v01[shadow_reg_len] */
	buf[pos++] = 0x13u; icnssPutLe16(buf + pos, (uint16_t)t13Len); pos += 2u;
	buf[pos++] = (uint8_t)shadowCount;
	for (uint32_t i = 0u; i < shadowCount; ++i) {
		icnssPutLe16(buf + pos, shadowCfg[i].ceId);      pos += 2u;
		icnssPutLe16(buf + pos, shadowCfg[i].regOffset); pos += 2u;
	}

	*lenOut = pos;
	return true;
}

bool
ioQcomWlfwEncodeDefaultWlanCfgReq(uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	return ioQcomWlfwEncodeWlanCfgReq(
	    kWcn3990DefaultTgtCeCfg, 12u,
	    kWcn3990DefaultSvcCeMap, 20u,
	    kWcn3990DefaultShadowRegs, 12u,
	    buf, cap, lenOut);
}

bool
ioQcomWlfwEncodeWlanModeReq(uint32_t mode, uint8_t hwDebug,
    uint8_t *buf, uint32_t cap, uint32_t *lenOut)
{
	if (!buf || cap == 0u || !lenOut) return false;
	/* TLV 0x01: s32 mode (0=MISSION, 4=OFF), TLV 0x10: u8 hw_debug. */
	IOQcomQmiTlvWriter w(buf, cap);
	(void)w.putU32(0x01u, mode);
	(void)w.putU8(0x10u, hwDebug);
	if (!w.ok()) return false;
	*lenOut = w.length();
	return true;
}

/* ---- Pure Coalescing Stage-1 IOVA Pool (zero leaks, host-testable) ---- */

void
IOQcomIcnssIovaPool::reset(uint64_t base, uint64_t size)
{
	fBase        = base;
	fSize        = size;
	fLiveCount   = 0u;
	fLiveBytes   = 0ULL;
	fExtentCount = 0u;
	memset(fExtents, 0, sizeof(fExtents));
	if (base != 0ULL && size >= 4096ULL && (base & 0xfffULL) == 0ULL &&
	    (size & 0xfffULL) == 0ULL && base + size > base) {
		fExtents[0].base = base;
		fExtents[0].size = size;
		fExtentCount     = 1u;
	}
}

bool
IOQcomIcnssIovaPool::alloc(uint64_t size, uint64_t *iovaOut)
{
	if (iovaOut) *iovaOut = 0ULL;
	if (!iovaOut || size == 0ULL || size > fSize) return false;
	uint64_t aligned = (size + 4095ULL) & ~4095ULL;
	if (aligned == 0ULL || aligned > fSize) return false;

	for (uint32_t i = 0u; i < fExtentCount; ++i) {
		if (fExtents[i].size >= aligned) {
			uint64_t addr = fExtents[i].base;
			if (fExtents[i].size == aligned) {
				for (uint32_t j = i; j + 1u < fExtentCount; ++j) {
					fExtents[j] = fExtents[j + 1u];
				}
				fExtentCount--;
			} else {
				fExtents[i].base += aligned;
				fExtents[i].size -= aligned;
			}
			fLiveCount++;
			fLiveBytes += aligned;
			*iovaOut = addr;
			return true;
		}
	}
	return false;
}

bool
IOQcomIcnssIovaPool::free(uint64_t iova, uint64_t size)
{
	if (size == 0ULL || (iova & 0xfffULL) != 0ULL) return false;
	uint64_t aligned = (size + 4095ULL) & ~4095ULL;
	if (aligned == 0ULL || iova < fBase || iova + aligned <= iova ||
	    iova + aligned > fBase + fSize || fLiveCount == 0u || aligned > fLiveBytes) {
		return false;
	}
	uint64_t end = iova + aligned;

	/* Find sorted insertion position & reject overlaps with already-free extents. */
	uint32_t idx = 0u;
	while (idx < fExtentCount && fExtents[idx].base < iova) {
		if (fExtents[idx].base + fExtents[idx].size > iova) return false;
		idx++;
	}
	if (idx < fExtentCount && end > fExtents[idx].base) return false;

	bool mergeLeft  = (idx > 0u) && (fExtents[idx - 1u].base + fExtents[idx - 1u].size == iova);
	bool mergeRight = (idx < fExtentCount) && (end == fExtents[idx].base);

	if (mergeLeft && mergeRight) {
		fExtents[idx - 1u].size += aligned + fExtents[idx].size;
		for (uint32_t j = idx; j + 1u < fExtentCount; ++j) {
			fExtents[j] = fExtents[j + 1u];
		}
		fExtentCount--;
	} else if (mergeLeft) {
		fExtents[idx - 1u].size += aligned;
	} else if (mergeRight) {
		fExtents[idx].base  = iova;
		fExtents[idx].size += aligned;
	} else {
		if (fExtentCount >= kIOQcomIcnssMaxIovaExtents) return false;
		for (uint32_t j = fExtentCount; j > idx; --j) {
			fExtents[j] = fExtents[j - 1u];
		}
		fExtents[idx].base = iova;
		fExtents[idx].size = aligned;
		fExtentCount++;
	}

	fLiveCount--;
	fLiveBytes -= aligned;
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
	return gIcnssSlot.copy();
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
	fPmLock          = NULL;
	fIndWaitLock     = NULL;
	fIndWaitEpoch    = 0u;
	fIndWaitChan     = 0u;
	fProvider        = NULL;
	fQrtr            = NULL;
	fQrtrNotifier    = NULL;
	fSmp2p           = NULL;
	fSmp2pNotifier   = NULL;
	fPowerNotice     = NULL;
	fRpmh            = NULL;
	fRpmhClient      = 0ULL;
	fBindCall        = NULL;
	fProbeCall       = NULL;
	fPdrCall         = NULL;
	fRecoverCall     = NULL;
	fPmWorkCall      = NULL;
	fMode            = 4u; /* Default: W3a SNOC platform bridge (0=off, 1=W0, 2=W1, 3=W2, 4=W3a) */
	fReady           = false;
	fStopping        = false;
	fSuperStarted    = false;
	fBindScheduled   = false;
	fProbeScheduled  = false;
	fPdrScheduled    = false;
	fPdrRecoveryNeeded   = false;
	fPdrRecoverScheduled = false;
	fPdrRecoveryCount    = 0u;
	fCrashDetectCount    = 0u;
	fSmp2pBound          = false;
	fPmInitialized       = false;
	fPmJoined            = false;
	fPmRegistered        = false;
	fPmStopping          = false;
	fSystemSleeping      = false;
	fPmWorkPending       = false;
	fPmWantSleep         = false;
	fPmCurrentState      = 1u;
	fSleepCount          = 0u;
	fWakeCount           = 0u;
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
	fHostCapOk       = false;
	fDynFeatOk       = false;
	fMsaReadyInd     = false;
	fBdfLoaded       = false;
	fBdfFromVendor   = false;
	fBdfSize         = 0u;
	fBdfSegs         = 0u;
	fBdfDownloaded   = false;
	fCalReportOk     = false;
	fPinConnectSeen  = false;
	memset(&fPinConnect, 0, sizeof(fPinConnect));
	fFwReadyInd      = false;
	fMacAddrSent     = false;
	fW2Ready         = false;
	fMmioMap         = NULL;
	fMmioVirt        = 0;
	fMmioMapped      = false;
	memset(fCeIrqRegistered, 0, sizeof(fCeIrqRegistered));
	memset(fCeIrqEnabled, 0, sizeof(fCeIrqEnabled));
	memset(fCeIrqHandlers, 0, sizeof(fCeIrqHandlers));
	memset(fCeIrqCtxs, 0, sizeof(fCeIrqCtxs));
	fCeIrqCountReg   = 0u;
	fCeIrqSpurious   = 0u;
	fIovaPool.reset(0ULL, 0ULL);
	fWlanCfgOk       = false;
	fWlanModeMission = false;
	fWlanModeOffOk   = false;
	fDmaSelfTestOk   = false;
	fCeWrapIntrSum   = 0u;
	fCe0Ctrl1        = 0u;
	fCe1Ctrl1        = 0u;
	fSmmuCbFsr       = 0u;
	fW3aReady        = false;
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
	uint32_t timeoutMs = (msgId == kIOQcomWlfwMsgBdfDownload || msgId == kIOQcomWlfwMsgCalReport ||
	    msgId == kIOQcomWlfwMsgWlanMode || msgId == kIOQcomWlfwMsgWlanCfg)
	    ? kIOQcomWlfwBdfTimeoutMs : kIOQcomWlfwProbeTimeoutMs;
	return fWlfwClient.sendRequestSync(node, port, msgId, reqTlv, reqLen,
	    respTlv, respCap, respLenOut, timeoutMs);
}

#if !defined(SWEET_ICNSS_HOST_TEST)
static bool
icnssVendorExt4ReadAt(void *ctx, uint64_t byteOffset, void *dst, uint32_t len)
{
	(void)ctx;
	uint32_t got = 0u;
	return (sweet_ufs_ctrl_read_partition("vendor_a", byteOffset, dst, len, &got) == 0 && got == len);
}
#endif

IOReturn
IOQcomICNSS::loadBdfFile(uint8_t *dst, uint32_t dstCap,
    uint32_t *sizeOut, bool *fromVendorOut)
{
	if (sizeOut)       *sizeOut = 0u;
	if (fromVendorOut) *fromVendorOut = false;
	if (!dst || dstCap == 0u || !sizeOut) return kIOReturnBadArgument;

#if !defined(SWEET_ICNSS_HOST_TEST)
	/* Primary: LG G8X factory tuned BDF from LUN 0 vendor_a (strictly read-only ext4). */
	uint32_t got = 0u;
	IOReturn vrc = ioQcomExt4ReadFile(&icnssVendorExt4ReadAt, NULL, kVendorBdfPath, dst, dstCap, &got);
	if (vrc == kIOReturnSuccess && got > 0u) {
		*sizeOut = got;
		if (fromVendorOut) *fromVendorOut = true;
		return kIOReturnSuccess;
	}
	SWEET_LOG_WARN("SWEET ICNSS: planID=W2 phase=bdf-vendor-miss result=%d path=%s; falling back to modem_a\n",
	    vrc, kVendorBdfPath);

	/* Fallback: LUN 4 modem_a FAT16 image/bdwlan.bin (strictly read-only). */
	IOQcomPIL *pil = IOQcomPIL::copyController();
	if (pil) {
		got = 0u;
		IOReturn mrc = pil->readModemFile(kModemBdfFallback, dst, dstCap, &got);
		pil->release();
		if (mrc == kIOReturnSuccess && got > 0u) {
			*sizeOut = got;
			if (fromVendorOut) *fromVendorOut = false;
			return kIOReturnSuccess;
		}
		return mrc;
	}
	return kIOReturnNotFound;
#else
	return kIOReturnNotFound;
#endif
}

void
IOQcomICNSS::wakeIndicationWaiters(void)
{
	if (!fIndWaitLock) return;
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fIndWaitLock);
	fIndWaitEpoch++;
	IOSimpleLockUnlockEnableInterrupt(fIndWaitLock, saved);
	thread_wakeup((event_t)&fIndWaitChan);
}

bool
IOQcomICNSS::waitForIndicationFlag(const bool *flag, uint32_t timeoutMs)
{
	if (!flag || !fLock || !fIndWaitLock) return false;
	uint64_t deadline = 0ULL, stepAbs = 0ULL;
	clock_interval_to_deadline(timeoutMs, NSEC_PER_MSEC, &deadline);
	clock_interval_to_deadline(250u, NSEC_PER_MSEC, &stepAbs);
	uint64_t now0 = mach_absolute_time();
	stepAbs = (stepAbs > now0) ? (stepAbs - now0) : 1ULL;

	for (;;) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fIndWaitLock);
		uint32_t seen = fIndWaitEpoch;
		IOSimpleLockUnlockEnableInterrupt(fIndWaitLock, saved);

		IOLockLock(fLock);
		bool hit = *flag;
		bool stopping = fStopping;
		IOLockUnlock(fLock);
		if (hit) return true;
		if (stopping) return false;

		uint64_t now = mach_absolute_time();
		if (now >= deadline) return false;

		saved = IOSimpleLockLockDisableInterrupt(fIndWaitLock);
		if (fIndWaitEpoch == seen) {
			uint64_t rem  = deadline - now;
			uint64_t wake = now + ((stepAbs < rem) ? stepAbs : rem);
			wait_result_t wr = assert_wait_deadline_with_leeway(
			    (event_t)&fIndWaitChan, THREAD_UNINT,
			    TIMEOUT_URGENCY_SYS_CRITICAL, wake, 0);
			IOSimpleLockUnlockEnableInterrupt(fIndWaitLock, saved);
			if (wr == THREAD_WAITING) {
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			IOSimpleLockUnlockEnableInterrupt(fIndWaitLock, saved);
		}
	}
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

/* ---- W3a SNOC MMIO, 12 CE IRQs & Stage-1 IOVA DMA Bridge ---- */

IOReturn
IOQcomICNSS::mapSnocMmio(void)
{
#if !defined(SWEET_ICNSS_HOST_TEST)
	if (fMmioMapped && fMmioVirt != 0) return kIOReturnSuccess;
	if (!fProvider) return kIOReturnNotReady;
	IOMemoryMap *map = fProvider->mapDeviceMemoryWithIndex(0);
	if (!map) return kIOReturnNoMemory;
	vm_offset_t va = (vm_offset_t)map->getVirtualAddress();
	if (!va || map->getLength() < fMmioSize) {
		map->release();
		return kIOReturnNoResources;
	}
	fMmioMap    = map;
	fMmioVirt   = va;
	fMmioMapped = true;
	return kIOReturnSuccess;
#else
	return kIOReturnUnsupported;
#endif
}

void
IOQcomICNSS::unmapSnocMmio(void)
{
#if !defined(SWEET_ICNSS_HOST_TEST)
	fMmioMapped = false;
	fMmioVirt   = 0;
	if (fMmioMap) {
		fMmioMap->release();
		fMmioMap = NULL;
	}
#else
	fMmioMapped = false;
	fMmioVirt   = 0;
#endif
}

uint32_t
IOQcomICNSS::hwReadMmio32(uint32_t offset)
{
#if !defined(SWEET_ICNSS_HOST_TEST)
	if (!fMmioMapped || !fMmioVirt || (offset & 3u) != 0u || (uint64_t)offset + 4ULL > fMmioSize) {
		return 0xffffffffu;
	}
	volatile uint32_t *reg = (volatile uint32_t *)(fMmioVirt + (vm_offset_t)offset);
	uint32_t v = *reg;
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
#else
	(void)offset;
	return 0xffffffffu;
#endif
}

void
IOQcomICNSS::hwWriteMmio32(uint32_t offset, uint32_t val)
{
#if !defined(SWEET_ICNSS_HOST_TEST)
	if (!fMmioMapped || !fMmioVirt || (offset & 3u) != 0u || (uint64_t)offset + 4ULL > fMmioSize) {
		return;
	}
	volatile uint32_t *reg = (volatile uint32_t *)(fMmioVirt + (vm_offset_t)offset);
	__asm__ volatile("dsb st" ::: "memory");
	*reg = val;
	__asm__ volatile("dsb st" ::: "memory");
	fWrites++;
#else
	(void)offset; (void)val;
#endif
}

IOReturn
IOQcomICNSS::readMmio32(uint32_t offset, uint32_t *valOut)
{
	if (!valOut || (offset & 3u) != 0u || (uint64_t)offset + 4ULL > fMmioSize) {
		return kIOReturnBadArgument;
	}
	if (!fMmioMapped || !__atomic_load_n(&fWlanModeMission, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return kIOReturnNotReady;
	}
	*valOut = hwReadMmio32(offset);
	return kIOReturnSuccess;
}

IOReturn
IOQcomICNSS::writeMmio32(uint32_t offset, uint32_t val)
{
	if ((offset & 3u) != 0u || (uint64_t)offset + 4ULL > fMmioSize) {
		return kIOReturnBadArgument;
	}
	if (!fMmioMapped || !__atomic_load_n(&fWlanModeMission, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return kIOReturnNotReady;
	}
	hwWriteMmio32(offset, val);
	return kIOReturnSuccess;
}

void
IOQcomICNSS::ceInterruptTrampoline(OSObject *target, void *refCon, IOService *nub, int source)
{
	(void)nub; (void)source;
	IOQcomICNSS *self = OSDynamicCast(IOQcomICNSS, target);
	uint32_t ceIdx = (uint32_t)(uintptr_t)refCon;
	if (self) self->handleCeInterrupt(ceIdx);
}

void
IOQcomICNSS::handleCeInterrupt(uint32_t ceIdx)
{
	if (ceIdx >= kIOQcomIcnssCeIrqCount) return;
	bool enabled = __atomic_load_n(&fCeIrqEnabled[ceIdx], __ATOMIC_ACQUIRE);
	IOQcomIcnssCeIrqHandler fn = __atomic_load_n(&fCeIrqHandlers[ceIdx], __ATOMIC_ACQUIRE);
	void *ctx = __atomic_load_n(&fCeIrqCtxs[ceIdx], __ATOMIC_ACQUIRE);
	if (!enabled || !fn || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		/* Level-high spurious guard: mask line immediately so it can never storm. */
		__atomic_fetch_add(&fCeIrqSpurious, 1u, __ATOMIC_RELAXED);
		(void)hwSetCeIrqEnabled(ceIdx, false);
		return;
	}
	fn(ctx, ceIdx);
}

IOReturn
IOQcomICNSS::hwRegisterCeIrq(uint32_t ceIdx)
{
#if !defined(SWEET_ICNSS_HOST_TEST)
	if (!fProvider || ceIdx >= kIOQcomIcnssCeIrqCount) return kIOReturnBadArgument;
	return fProvider->registerInterrupt((int)ceIdx, this,
	    (IOInterruptAction)&IOQcomICNSS::ceInterruptTrampoline,
	    (void *)(uintptr_t)ceIdx);
#else
	(void)ceIdx;
	return kIOReturnUnsupported;
#endif
}

void
IOQcomICNSS::hwUnregisterCeIrq(uint32_t ceIdx)
{
#if !defined(SWEET_ICNSS_HOST_TEST)
	if (!fProvider || ceIdx >= kIOQcomIcnssCeIrqCount) return;
	(void)fProvider->disableInterrupt((int)ceIdx);
	(void)fProvider->unregisterInterrupt((int)ceIdx);
#else
	(void)ceIdx;
#endif
}

IOReturn
IOQcomICNSS::hwSetCeIrqEnabled(uint32_t ceIdx, bool enable)
{
#if !defined(SWEET_ICNSS_HOST_TEST)
	if (!fProvider || ceIdx >= kIOQcomIcnssCeIrqCount) return kIOReturnBadArgument;
	return enable ? fProvider->enableInterrupt((int)ceIdx)
	              : fProvider->disableInterrupt((int)ceIdx);
#else
	(void)ceIdx; (void)enable;
	return kIOReturnUnsupported;
#endif
}

IOReturn
IOQcomICNSS::setupCeInterrupts(void)
{
	uint32_t regCount = 0u;
	for (uint32_t i = 0u; i < kIOQcomIcnssCeIrqCount; ++i) {
		if (fCeIrqRegistered[i]) {
			regCount++;
			continue;
		}
		__atomic_store_n(&fCeIrqEnabled[i], false, __ATOMIC_RELEASE);
		__atomic_store_n(&fCeIrqHandlers[i], (IOQcomIcnssCeIrqHandler)NULL, __ATOMIC_RELEASE);
		__atomic_store_n(&fCeIrqCtxs[i], (void *)NULL, __ATOMIC_RELEASE);
		IOReturn rc = hwRegisterCeIrq(i);
		if (rc != kIOReturnSuccess) {
			teardownCeInterrupts();
			return rc;
		}
		fCeIrqRegistered[i] = true;
		regCount++;
	}
	fCeIrqCountReg = regCount;
	return kIOReturnSuccess;
}

void
IOQcomICNSS::teardownCeInterrupts(void)
{
	for (uint32_t i = 0u; i < kIOQcomIcnssCeIrqCount; ++i) {
		__atomic_store_n(&fCeIrqEnabled[i], false, __ATOMIC_RELEASE);
		__atomic_store_n(&fCeIrqHandlers[i], (IOQcomIcnssCeIrqHandler)NULL, __ATOMIC_RELEASE);
		__atomic_store_n(&fCeIrqCtxs[i], (void *)NULL, __ATOMIC_RELEASE);
		if (fCeIrqRegistered[i]) {
			hwUnregisterCeIrq(i);
			fCeIrqRegistered[i] = false;
		}
	}
	fCeIrqCountReg = 0u;
}

IOReturn
IOQcomICNSS::attachCeIrq(uint32_t ceIdx, IOQcomIcnssCeIrqHandler handler, void *ctx)
{
	if (ceIdx >= kIOQcomIcnssCeIrqCount || !handler) return kIOReturnBadArgument;
	if (!fLock || !fCeIrqRegistered[ceIdx] || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return kIOReturnNotReady;
	}
	IOLockLock(fLock);
	if (__atomic_load_n(&fCeIrqHandlers[ceIdx], __ATOMIC_ACQUIRE) != NULL) {
		IOLockUnlock(fLock);
		return kIOReturnBusy;
	}
	__atomic_store_n(&fCeIrqCtxs[ceIdx], ctx, __ATOMIC_RELEASE);
	__atomic_store_n(&fCeIrqHandlers[ceIdx], handler, __ATOMIC_RELEASE);
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomICNSS::detachCeIrq(uint32_t ceIdx)
{
	if (ceIdx >= kIOQcomIcnssCeIrqCount) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	(void)disableCeIrq(ceIdx);
	IOLockLock(fLock);
	__atomic_store_n(&fCeIrqHandlers[ceIdx], (IOQcomIcnssCeIrqHandler)NULL, __ATOMIC_RELEASE);
	__atomic_store_n(&fCeIrqCtxs[ceIdx], (void *)NULL, __ATOMIC_RELEASE);
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOQcomICNSS::enableCeIrq(uint32_t ceIdx)
{
	if (ceIdx >= kIOQcomIcnssCeIrqCount) return kIOReturnBadArgument;
	if (!fCeIrqRegistered[ceIdx] || !__atomic_load_n(&fCeIrqHandlers[ceIdx], __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return kIOReturnNotReady;
	}
	__atomic_store_n(&fCeIrqEnabled[ceIdx], true, __ATOMIC_RELEASE);
	IOReturn rc = hwSetCeIrqEnabled(ceIdx, true);
	if (rc != kIOReturnSuccess) {
		__atomic_store_n(&fCeIrqEnabled[ceIdx], false, __ATOMIC_RELEASE);
	}
	return rc;
}

IOReturn
IOQcomICNSS::disableCeIrq(uint32_t ceIdx)
{
	if (ceIdx >= kIOQcomIcnssCeIrqCount) return kIOReturnBadArgument;
	__atomic_store_n(&fCeIrqEnabled[ceIdx], false, __ATOMIC_RELEASE);
	if (!fCeIrqRegistered[ceIdx]) return kIOReturnSuccess;
	return hwSetCeIrqEnabled(ceIdx, false);
}

IOReturn
IOQcomICNSS::hwAllocMapDma(uint64_t iova, size_t size, IOQcomIcnssDmaBuf *out)
{
	if (!out || size == 0u || (size & 4095u) != 0u) return kIOReturnBadArgument;
#if !defined(SWEET_ICNSS_HOST_TEST)
	if (!fSmmuActive) return kIOReturnNotReady;
	IOQcomSMMU *smmu = IOQcomSMMU::copyController();
	if (!smmu) return kIOReturnNotReady;

	IOQcomSmmuDmaBuffer sb;
	memset(&sb, 0, sizeof(sb));
	IOReturn rc = IOQcomSMMU::allocDmaBuffer(size, &sb);
	if (rc != kIOReturnSuccess) {
		smmu->release();
		return rc;
	}
	rc = smmu->mapDmaBuffer(&fIommuDomain, fSmmuCb, fSmmuCbToken, iova,
	    kIOQcomIommuProtRead | kIOQcomIommuProtWrite, &sb);
	smmu->release();
	if (rc != kIOReturnSuccess) {
		IOQcomSMMU::freeDmaBuffer(&sb);
		return rc;
	}
	out->va     = sb.va;
	out->pa     = sb.pa;
	out->iova   = sb.iova;
	out->size   = sb.size;
	out->cookie = sb.cookie;
	out->mapped = sb.mapped;
	return kIOReturnSuccess;
#else
	(void)iova;
	return kIOReturnUnsupported;
#endif
}

void
IOQcomICNSS::hwUnmapFreeDma(IOQcomIcnssDmaBuf *buf)
{
	if (!buf) return;
#if !defined(SWEET_ICNSS_HOST_TEST)
	IOQcomSmmuDmaBuffer sb;
	sb.va     = buf->va;
	sb.pa     = buf->pa;
	sb.iova   = buf->iova;
	sb.size   = buf->size;
	sb.cookie = buf->cookie;
	sb.mapped = buf->mapped;
	if (sb.mapped && fSmmuActive) {
		IOQcomSMMU *smmu = IOQcomSMMU::copyController();
		if (smmu) {
			(void)smmu->unmapDmaBuffer(&fIommuDomain, fSmmuCb, fSmmuCbToken, &sb);
			smmu->release();
		}
	}
	IOQcomSMMU::freeDmaBuffer(&sb);
#endif
	memset(buf, 0, sizeof(*buf));
}

bool
IOQcomICNSS::hwQuerySmmuCbFsr(uint32_t *fsrOut)
{
	if (fsrOut) *fsrOut = 0u;
#if !defined(SWEET_ICNSS_HOST_TEST)
	if (!fSmmuActive) return false;
	IOQcomSMMU *smmu = IOQcomSMMU::copyController();
	if (!smmu) return false;
	IOQcomSmmuCbFaultStatus cf;
	memset(&cf, 0, sizeof(cf));
	IOReturn rc = smmu->queryContextFault(fSmmuCb, &cf);
	smmu->release();
	if (rc != kIOReturnSuccess) return false;
	if (fsrOut) *fsrOut = cf.fsr;
	return true;
#else
	return false;
#endif
}

IOReturn
IOQcomICNSS::allocDma(size_t size, IOQcomIcnssDmaBuf *out)
{
	if (!out || size == 0u) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock || !fSmmuActive || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return kIOReturnNotReady;
	}
	size_t aligned = (size + 4095u) & ~((size_t)4095u);
	if (aligned == 0u || aligned > (size_t)fIovaSize) return kIOReturnBadArgument;

	uint64_t iova = 0ULL;
	IOLockLock(fLock);
	bool gotIova = fIovaPool.alloc((uint64_t)aligned, &iova);
	IOLockUnlock(fLock);
	if (!gotIova) return kIOReturnNoSpace;

	IOReturn rc = hwAllocMapDma(iova, aligned, out);
	if (rc != kIOReturnSuccess) {
		IOLockLock(fLock);
		(void)fIovaPool.free(iova, (uint64_t)aligned);
		IOLockUnlock(fLock);
		memset(out, 0, sizeof(*out));
		return rc;
	}
	return kIOReturnSuccess;
}

void
IOQcomICNSS::freeDma(IOQcomIcnssDmaBuf *buf)
{
	if (!buf || buf->size == 0u) return;
	uint64_t iova = buf->iova;
	size_t   size = buf->size;
	hwUnmapFreeDma(buf);
	if (fLock && iova != 0ULL) {
		IOLockLock(fLock);
		(void)fIovaPool.free(iova, (uint64_t)size);
		IOLockUnlock(fLock);
	}
}

IOReturn
IOQcomICNSS::sendWlanConfigDefault(uint16_t *qmiErrOut)
{
	if (qmiErrOut) *qmiErrOut = 0u;
	if (!fLock) return kIOReturnNotReady;

	uint32_t node = 0u, port = 0u;
	bool arrived = false;
	IOLockLock(fLock);
	arrived = fWlfwArrived;
	node    = fWlfwNode;
	port    = fWlfwPort;
	IOLockUnlock(fLock);
	if (!arrived) return kIOReturnNotReady;

	uint8_t *cfgReq = (uint8_t *)IOMallocData(640u);
	if (!cfgReq) return kIOReturnNoMemory;
	uint32_t cfgLen = 0u;
	bool encOk = ioQcomWlfwEncodeDefaultWlanCfgReq(cfgReq, 640u, &cfgLen);
	if (!encOk) {
		IOFreeData(cfgReq, 640u);
		return kIOReturnBadArgument;
	}

	uint8_t resp[64];
	uint32_t respLen = 0u;
	IOReturn rc = sendWlfwSync(node, port, kIOQcomWlfwMsgWlanCfg,
	    cfgReq, cfgLen, resp, (uint32_t)sizeof(resp), &respLen);
	IOFreeData(cfgReq, 640u);
	if (rc != kIOReturnSuccess) return rc;

	uint16_t qres = 1u, qerr = 0u;
	IOQcomQmiTlvReader rd(resp, respLen);
	bool ok = (rd.readResult(&qres, &qerr) && qres == 0u);
	if (qmiErrOut) *qmiErrOut = qerr;
	if (ok) {
		IOLockLock(fLock);
		fWlanCfgOk = true;
		IOLockUnlock(fLock);
	}
	return ok ? kIOReturnSuccess : kIOReturnError;
}

IOReturn
IOQcomICNSS::setWlanMode(uint32_t mode, uint16_t *qmiErrOut)
{
	if (qmiErrOut) *qmiErrOut = 0u;
	if (!fLock) return kIOReturnNotReady;

	uint32_t node = 0u, port = 0u;
	bool arrived = false;
	IOLockLock(fLock);
	arrived = fWlfwArrived;
	node    = fWlfwNode;
	port    = fWlfwPort;
	IOLockUnlock(fLock);
	if (!arrived) return kIOReturnNotReady;

	uint8_t req[24], resp[64];
	uint32_t reqLen = 0u, respLen = 0u;
	if (!ioQcomWlfwEncodeWlanModeReq(mode, 0u, req, (uint32_t)sizeof(req), &reqLen)) {
		return kIOReturnBadArgument;
	}
	if (mode == kIOQcomWlfwModeOff) {
		/* Gate all SNOC MMIO (0x18800000) BEFORE asking WLFW to power-collapse
		 * WCN3990, preventing any AXI/NoC hang on clock-gated registers. */
		__atomic_store_n(&fWlanModeMission, false, __ATOMIC_RELEASE);
	}
	IOReturn rc = sendWlfwSync(node, port, kIOQcomWlfwMsgWlanMode,
	    req, reqLen, resp, (uint32_t)sizeof(resp), &respLen);
	if (rc != kIOReturnSuccess) return rc;

	uint16_t qres = 1u, qerr = 0u;
	IOQcomQmiTlvReader rd(resp, respLen);
	bool ok = (rd.readResult(&qres, &qerr) && qres == 0u);
	if (qmiErrOut) *qmiErrOut = qerr;
	if (ok) {
		IOLockLock(fLock);
		if (mode == kIOQcomWlfwModeMission) {
			__atomic_store_n(&fWlanModeMission, true, __ATOMIC_RELEASE);
		} else if (mode == kIOQcomWlfwModeOff) {
			__atomic_store_n(&fWlanModeMission, false, __ATOMIC_RELEASE);
			fWlanModeOffOk   = true;
		}
		IOLockUnlock(fLock);
	}
	return ok ? kIOReturnSuccess : kIOReturnError;
}

IOReturn
IOQcomICNSS::disableWlanForTeardown(uint16_t *qmiErrOut)
{
	if (qmiErrOut) *qmiErrOut = 0u;
	if (!fLock) return kIOReturnSuccess;
	IOLockLock(fLock);
	bool inMission = fWlanModeMission;
	IOLockUnlock(fLock);
	if (!inMission) return kIOReturnSuccess;

	uint16_t qerr = 0u;
	IOReturn rc = setWlanMode(kIOQcomWlfwModeOff, &qerr);
	if (qmiErrOut) *qmiErrOut = qerr;
	SWEET_LOG_INFO("SWEET ICNSS: planID=W3a phase=wlan-mode result=%d mode=off qmi-err=%u\n",
	    rc, (unsigned)qerr);
	return rc;
}

IOReturn
IOQcomICNSS::enableWlanForResume(uint16_t *qmiErrOut)
{
	if (qmiErrOut) *qmiErrOut = 0u;
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return kIOReturnNotReady;
	IOLockLock(fLock);
	bool ok = fW3aReady && !fStopping;
	bool alreadyMission = fWlanModeMission;
	IOLockUnlock(fLock);
	if (!ok) return kIOReturnNotReady;
	if (alreadyMission) return kIOReturnSuccess;

	/* Exact ath10k_qmi_wlan_enable() sequence: WLAN_CFG_REQ (0x23) -> WLAN_MODE_REQ (MISSION=0). */
	uint16_t qerr = 0u;
	const char *step = "cfg";
	IOReturn rc = sendWlanConfigDefault(&qerr);
	if (rc == kIOReturnSuccess) {
		step = "mode";
		rc = setWlanMode(kIOQcomWlfwModeMission, &qerr);
	}
	if (qmiErrOut) *qmiErrOut = qerr;
	SWEET_LOG_INFO("SWEET ICNSS: planID=W7b phase=wlan-resume step=%s result=%d qmi-err=%u\n",
	    step, rc, (unsigned)qerr);
	return rc;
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

	if (fVrmPowered && fQdssOn) {
		return kIOReturnSuccess;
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
IOQcomICNSS::recoverWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomICNSS *self = (IOQcomICNSS *)p0;
	if (self) self->runPdrRecoverWork();
}

void
IOQcomICNSS::pmWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomICNSS *self = (IOQcomICNSS *)p0;
	if (self) self->runPmWork();
}

bool
IOQcomICNSS::smp2pMatchedHandler(void *ctx, IOQcomSMP2P *smp2p)
{
	IOQcomICNSS *self = (IOQcomICNSS *)ctx;
	if (!self || !smp2p) return true;
	self->bindSmp2pController(smp2p);
	return false; /* one-shot match */
}

void
IOQcomICNSS::smp2pInboundTrampoline(void *ctx, uint32_t edgeIdx,
    const char *entryName, uint32_t oldVal, uint32_t newVal)
{
	IOQcomICNSS *self = (IOQcomICNSS *)ctx;
	if (self) self->handleSmp2pInbound(edgeIdx, entryName, oldVal, newVal);
}

void
IOQcomICNSS::onFirmwareCrashDetected(const char *reason, uint32_t detail)
{
	(void)reason;
	(void)detail;
#if !defined(SWEET_ICNSS_HOST_TEST)
	sweet_wcn3990_on_pdr_down();
#endif
}

void
IOQcomICNSS::onSleepPowerSave(bool enable)
{
#if !defined(SWEET_ICNSS_HOST_TEST)
	sweet_wcn3990_set_power_save(enable);
	sweet_wifi_log_net_stats(enable ? "display-sleep" : "display-wake", !enable);
#else
	(void)enable;
#endif
}

void
IOQcomICNSS::triggerFirmwareCrashRecovery(const char *reason, uint32_t detail)
{
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
	bool fire = false;
	uint32_t count = 0u;
	IOLockLock(fLock);
	if (!fStopping && !fPdrRecoveryNeeded) {
		fPdrRecoveryNeeded = true;
		count = ++fCrashDetectCount;
		fire = true;
	}
	IOLockUnlock(fLock);
	if (!fire) return;
	SWEET_LOG_WARN("SWEET ICNSS: planID=W6 phase=crash-detect reason=%s detail=%#x count=%u\n",
	    reason ? reason : "unknown", detail, count);
	onFirmwareCrashDetected(reason, detail);
}

void
IOQcomICNSS::bindSmp2pController(IOQcomSMP2P *smp2p)
{
#if !defined(SWEET_ICNSS_HOST_TEST)
	if (!smp2p || !fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
	bool shouldBind = false;
	IOLockLock(fLock);
	if (!fStopping && !fSmp2pBound) {
		smp2p->retain();
		fSmp2p = smp2p;
		fSmp2pBound = true;
		shouldBind = true;
	}
	IOLockUnlock(fLock);
	if (!shouldBind) return;
	IOReturn r1 = smp2p->registerInboundCallback(kIOQcomSmp2pEdgeMpss, "slave-kernel",
	    &IOQcomICNSS::smp2pInboundTrampoline, this);
	IOReturn r2 = smp2p->registerInboundCallback(kIOQcomSmp2pEdgeMpss, "wlan",
	    &IOQcomICNSS::smp2pInboundTrampoline, this);
	SWEET_LOG_INFO("SWEET ICNSS: planID=W6 phase=smp2p-bind edge=mpss slave-rc=%d wlan-rc=%d\n",
	    r1, r2);
#else
	(void)smp2p;
#endif
}

void
IOQcomICNSS::handleSmp2pInbound(uint32_t edgeIdx, const char *entryName,
    uint32_t oldVal, uint32_t newVal)
{
	if (edgeIdx != 0u /* kIOQcomSmp2pEdgeMpss */ || !entryName) return;
	if (strcmp(entryName, "slave-kernel") != 0 && strcmp(entryName, "wlan") != 0) return;
	/* Bit 0 = kIOQcomSmp2pInFatal (rising edge signals MPSS/WLAN fatal crash). */
	if ((newVal & 0x1u) != 0u && (oldVal & 0x1u) == 0u) {
		bool wlanLive = false;
		if (fLock) {
			IOLockLock(fLock);
			wlanLive = !fStopping && (fW3aReady || fWlanModeMission);
			IOLockUnlock(fLock);
		}
		if (wlanLive) {
			triggerFirmwareCrashRecovery("smp2p-fatal", newVal);
		}
	}
}

void
IOQcomICNSS::handleSleepWakeEvent(uint32_t pmEvent)
{
	if (!fPmLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
	if (pmEvent == kIOQcomIcnssPmEvShutdown) {
		SWEET_LOG_INFO("SWEET ICNSS: planID=W6 phase=pm-shutdown\n");
		shutdown();
		return;
	}
	if (pmEvent != kIOQcomIcnssPmEvSleep && pmEvent != kIOQcomIcnssPmEvWake) {
		return;
	}
	bool wantSleep = (pmEvent == kIOQcomIcnssPmEvSleep);
	bool schedule = false;
	bool changed = false;
	uint32_t sCnt = 0u, wCnt = 0u;
	IOLockLock(fPmLock);
	if (!fPmStopping && fSystemSleeping != wantSleep) {
		changed = true;
		fSystemSleeping = wantSleep;
		fPmWantSleep    = wantSleep;
		if (wantSleep) fSleepCount++; else fWakeCount++;
		sCnt = fSleepCount;
		wCnt = fWakeCount;
		if (!fPmWorkPending && fPmWorkCall != NULL) {
			fPmWorkPending = true;
			schedule = true;
		}
	}
	IOLockUnlock(fPmLock);
	if (!changed) return;
	SWEET_LOG_INFO("SWEET ICNSS: planID=W6 phase=pm-%s sleep=%u wake=%u\n",
	    wantSleep ? "sleep" : "wake", sCnt, wCnt);
	if (schedule) {
		thread_call_enter(fPmWorkCall);
	}
}

void
IOQcomICNSS::runPmWork(void)
{
	if (!fPmLock) return;
	for (;;) {
		bool wantSleep = false;
		bool run = false;
		IOLockLock(fPmLock);
		if (!fPmStopping && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) && fPmWorkPending) {
			wantSleep = fPmWantSleep;
			fPmWorkPending = false;
			run = true;
		} else {
			fPmWorkPending = false;
		}
		IOLockUnlock(fPmLock);
		if (!run) break;
		onSleepPowerSave(wantSleep);
		IOLockLock(fPmLock);
		bool more = (!fPmStopping && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) && fPmWorkPending);
		IOLockUnlock(fPmLock);
		if (!more) break;
	}
}

#if !defined(SWEET_ICNSS_HOST_TEST)
IOReturn
IOQcomICNSS::sleepWakeNotice(void *target, void *refCon, UInt32 messageType,
    IOService *provider, void *messageArgument, vm_size_t argSize)
{
	(void)refCon; (void)provider; (void)argSize;
	IOQcomICNSS *self = (IOQcomICNSS *)target;
	if (!self) return kIOReturnUnsupported;
	if (messageType == kIOMessageSystemWillSleep) {
		self->handleSleepWakeEvent(kIOQcomIcnssPmEvSleep);
		if (messageArgument) {
			sleepWakeNote *note = (sleepWakeNote *)messageArgument;
			note->returnValue = 0;
			acknowledgeSleepWakeNotification(note->powerRef);
		}
		return kIOReturnSuccess;
	}
	if (messageType == kIOMessageSystemHasPoweredOn) {
		self->handleSleepWakeEvent(kIOQcomIcnssPmEvWake);
		return kIOReturnSuccess;
	}
	if (messageType == kIOMessageSystemWillRestart || messageType == kIOMessageSystemWillPowerOff) {
		self->handleSleepWakeEvent(kIOQcomIcnssPmEvShutdown);
		return kIOReturnSuccess;
	}
	return kIOReturnUnsupported;
}

bool
IOQcomICNSS::attachPowerPlane(IOService *provider)
{
	if (!fPmLock) return false;
	IOLockLock(fPmLock);
	if (fPmStopping || fPmRegistered) {
		bool ok = fPmRegistered && !fPmStopping;
		IOLockUnlock(fPmLock);
		return ok;
	}
	IOLockUnlock(fPmLock);

	IOService *pmParent = (provider && provider->inPlane(gIOPowerPlane)) ? provider : getPMRootDomain();
	if (!pmParent) return false;

	PMinit();
	IOLockLock(fPmLock);
	fPmInitialized = true;
	IOLockUnlock(fPmLock);

	pmParent->joinPMtree(this);
	IOLockLock(fPmLock);
	fPmJoined = true;
	IOLockUnlock(fPmLock);

	IOReturn r = registerPowerDriver(this, kIOQcomIcnssPowerStates, kIOQcomIcnssPowerStateCount);
	if (r != kIOReturnSuccess) {
		PMstop();
		IOLockLock(fPmLock);
		fPmInitialized = false;
		fPmJoined      = false;
		fPmRegistered  = false;
		IOLockUnlock(fPmLock);
		return false;
	}
	IOLockLock(fPmLock);
	fPmRegistered   = true;
	fPmCurrentState = (uint32_t)kIOQcomIcnssPowerStateOn;
	IOLockUnlock(fPmLock);
	const char *pname = pmParent->getName();
	SWEET_LOG_INFO("SWEET ICNSS: planID=W6 phase=pm-attach attached=1 parent=%s states=%u\n",
	    pname ? pname : "unknown", (unsigned)kIOQcomIcnssPowerStateCount);
	return true;
}

void
IOQcomICNSS::detachPowerPlane(void)
{
	bool needStop = false;
	if (fPmLock) {
		IOLockLock(fPmLock);
		fPmStopping = true;
		needStop = fPmInitialized || fPmJoined || fPmRegistered;
		fPmInitialized = false;
		fPmJoined      = false;
		fPmRegistered  = false;
		IOLockUnlock(fPmLock);
	}
	if (needStop) PMstop();
}

IOReturn
IOQcomICNSS::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
	(void)whatDevice;
	if (!fPmLock) return kIOReturnNotReady;
	IOLockLock(fPmLock);
	if (fPmStopping || !fPmRegistered) {
		IOLockUnlock(fPmLock);
		return kIOReturnNotReady;
	}
	if (powerStateOrdinal >= kIOQcomIcnssPowerStateCount) {
		IOLockUnlock(fPmLock);
		return kIOReturnBadArgument;
	}
	if (powerStateOrdinal == kIOQcomIcnssPowerStateOff) {
		IOLockUnlock(fPmLock);
		return kIOReturnUnsupported;
	}
	fPmCurrentState = (uint32_t)kIOQcomIcnssPowerStateOn;
	IOLockUnlock(fPmLock);
	return kIOPMAckImplied;
}

IOReturn
IOQcomICNSS::powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
    IOService *whatDevice)
{
	(void)capabilities; (void)whatDevice;
	if (stateNumber >= kIOQcomIcnssPowerStateCount) return kIOReturnBadArgument;
	if (stateNumber == kIOQcomIcnssPowerStateOff) return kIOReturnUnsupported;
	return kIOPMAckImplied;
}

IOReturn
IOQcomICNSS::powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
    IOService *whatDevice)
{
	(void)capabilities; (void)whatDevice;
	if (stateNumber >= kIOQcomIcnssPowerStateCount) return kIOReturnBadArgument;
	if (stateNumber == kIOQcomIcnssPowerStateOff) return kIOReturnUnsupported;
	return kIOPMAckImplied;
}
#endif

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
IOQcomICNSS::qrtrMatchedHandler(void *ctx, IOQcomQRTR *qrtr)
{
	IOQcomICNSS *self = (IOQcomICNSS *)ctx;
	if (!self || !qrtr || !self->fLock) return true;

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
	bool wentDown = false;
	IOLockLock(fLock);
	if (!fStopping && srcNode == fPdrNode && srcPort == fPdrPort) {
		fPdrState      = st;
		fPdrAckPending = true;
		fPdrAckTxnId   = txnId;
		if (st == 0x0fffffffu && fW3aReady) {
			wentDown = true;
		}
		if (fPdrCall != NULL) {
			shouldAck = true;
		}
	}
	IOLockUnlock(fLock);

	SWEET_LOG_INFO("SWEET ICNSS: planID=W1 phase=pdr-ind domain=%s state=%#x txn=%u\n",
	    kWlanPdrDomain, st, (unsigned)txnId);

	if (wentDown) {
		SWEET_LOG_WARN("SWEET ICNSS: planID=W6 phase=pdr-down txn=%u\n", (unsigned)txnId);
		triggerFirmwareCrashRecovery("pdr-down", (uint32_t)txnId);
	}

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
	bool shouldRecover = false;
	bool unexpectedVanish = false;
	IOLockLock(fLock);
	if (!fStopping) {
		bool wasLive = (fW3aReady || fWlanModeMission);
		fWlfwArrived  = arrived;
		fWlfwInstance = instance;
		fWlfwNode     = node;
		fWlfwPort     = port;
		if (!arrived && wasLive) {
			unexpectedVanish = true;
		} else if (arrived && fPdrRecoveryNeeded && !fPdrRecoverScheduled && fRecoverCall != NULL) {
			fPdrRecoveryNeeded   = false;
			fPdrRecoverScheduled = true;
			shouldRecover = true;
		} else if (arrived && !fProbeScheduled && fProbeCall != NULL) {
			fProbeScheduled = true;
			shouldProbe = true;
		}
	}
	IOLockUnlock(fLock);

	SWEET_LOG_INFO(
	    "SWEET ICNSS: planID=W0 phase=wlfw-svc arrived=%u svc=%u inst=%#x node=%u port=%u\n",
	    arrived ? 1u : 0u, service, instance, node, port);

	if (unexpectedVanish) {
		triggerFirmwareCrashRecovery("wlfw-vanish", instance);
	} else if (shouldRecover) {
		thread_call_enter(fRecoverCall);
	} else if (shouldProbe) {
		thread_call_enter(fProbeCall);
	}
}

void
IOQcomICNSS::runPdrRecoverWork(void)
{
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	uint32_t recNum = 0u;
	IOLockLock(fLock);
	recNum = ++fPdrRecoveryCount;
	IOLockUnlock(fLock);

	SWEET_LOG_INFO("SWEET ICNSS: planID=W6 phase=pdr-recover-start attempt=%u node=%u port=%u\n",
	    recNum, fWlfwNode, fWlfwPort);

#if !defined(SWEET_ICNSS_HOST_TEST)
	/* 1. Cleanly stop & destroy dead WCN3990 runtime (preserves en0 & sta worker!). */
	sweet_wcn3990_stop_for_recovery();
#endif

	/* 2. Reset per-boot WLFW/SNOC state while preserving SMMU, MSA assignment, VRM & QDSS. */
	teardownCeInterrupts();
	unmapSnocMmio();
	IOLockLock(fLock);
	fIndRegAttempted = false;
	fIndRegOk        = false;
	fHasFwStatus     = false;
	fFwStatus        = 0ULL;
	fMsaReadySent    = false;
	fCapOk           = false;
	fHostCapOk       = false;
	fDynFeatOk       = false;
	fMsaReadyInd     = false;
	fBdfDownloaded   = false;
	fCalReportOk     = false;
	fPinConnectSeen  = false;
	fFwReadyInd      = false;
	fMacAddrSent     = false;
	fW2Ready         = false;
	fWlanCfgOk       = false;
	fWlanModeMission = false;
	fDmaSelfTestOk   = false;
	fW3aReady        = false;
	IOLockUnlock(fLock);

	/* 3. Re-run WLFW QMI + WCN3990 bring-up on the new restarted wlfw-svc port. */
	runWlfwProbeWork(true);

	bool ok = false;
	IOLockLock(fLock);
	ok = fW3aReady;
	fPdrRecoverScheduled = false;
	IOLockUnlock(fLock);

	SWEET_LOG_INFO("SWEET ICNSS: planID=W6 phase=pdr-recover-done attempt=%u result=%d\n",
	    recNum, ok ? kIOReturnSuccess : kIOReturnError);
}

void
IOQcomICNSS::runWlfwProbeWork(bool isRecovery)
{
	(void)isRecovery;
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
	if (mode < 2u || rc != kIOReturnSuccess) {
		return;
	}
	if (hasStatus && (fwStatus & 1ULL) != 0ULL) {
		IOLockLock(fLock);
		fFwReadyInd = true;
		IOLockUnlock(fLock);
		wakeIndicationWaiters();
		return;
	}
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	/* Step 1b (W2): WLFW_HOST_CAP_REQ (0x0034, daemon_support=0) matching ath10k/qmi.c:750. */
	if (mode >= 3u) {
		uint8_t hcReq[24], hcResp[64];
		uint32_t hcReqLen = 0u, hcRespLen = 0u;
		uint16_t hcQres = 1u, hcQerr = 0u;
		bool hcOk = false;
		IOReturn hrc = kIOReturnBadArgument;
		if (ioQcomWlfwEncodeHostCapReq(0u, hcReq, (uint32_t)sizeof(hcReq), &hcReqLen)) {
			hrc = sendWlfwSync(node, port, kIOQcomWlfwMsgHostCap,
			    hcReq, hcReqLen, hcResp, (uint32_t)sizeof(hcResp), &hcRespLen);
			if (hrc == kIOReturnSuccess) {
				IOQcomQmiTlvReader rd(hcResp, hcRespLen);
				hcOk = (rd.readResult(&hcQres, &hcQerr) && hcQres == 0u);
			}
		}
		IOLockLock(fLock);
		fHostCapOk = hcOk;
		IOLockUnlock(fLock);
		SWEET_LOG_INFO("SWEET ICNSS: planID=W2 phase=host-cap result=%d qmi-err=%u daemon=0\n",
		    hcOk ? kIOReturnSuccess : (hrc != kIOReturnSuccess ? hrc : kIOReturnError),
		    (unsigned)hcQerr);
	}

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
	if (!fMsaAssigned) {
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
	} else {
		SWEET_LOG_INFO("SWEET ICNSS: planID=W6 phase=msa-reuse regions=%u\n", fMsaRegionCount);
	}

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

	/* W1-only mode stops cleanly here (boot-arg sweeticnss=2). */
	if (mode < 3u || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return;
	}

	/* Step 7 (W2): WLFW_DYNAMIC_FEATURE_MASK_REQ (0x003b, mask=0x1, LG icnss.c:1042, non-fatal). */
	{
		uint8_t dfReq[24], dfResp[64];
		uint32_t dfReqLen = 0u, dfRespLen = 0u;
		uint16_t dfQres = 1u, dfQerr = 0u;
		bool dfOk = false;
		IOReturn drc = kIOReturnBadArgument;
		if (ioQcomWlfwEncodeDynFeatureMaskReq((uint64_t)kIOQcomWlfwDefaultDynFeatMask,
		    dfReq, (uint32_t)sizeof(dfReq), &dfReqLen)) {
			drc = sendWlfwSync(node, port, kIOQcomWlfwMsgDynFeatureMask,
			    dfReq, dfReqLen, dfResp, (uint32_t)sizeof(dfResp), &dfRespLen);
			if (drc == kIOReturnSuccess) {
				IOQcomQmiTlvReader rd(dfResp, dfRespLen);
				dfOk = (rd.readResult(&dfQres, &dfQerr) && dfQres == 0u);
			}
		}
		IOLockLock(fLock);
		fDynFeatOk = dfOk;
		IOLockUnlock(fLock);
		SWEET_LOG_INFO("SWEET ICNSS: planID=W2 phase=dyn-feat result=%d qmi-err=%u mask=%#x\n",
		    dfOk ? kIOReturnSuccess : (drc != kIOReturnSuccess ? drc : kIOReturnError),
		    (unsigned)dfQerr, kIOQcomWlfwDefaultDynFeatMask);
	}

	auto rollbackW2 = [&]() {
		IOLockLock(fLock);
		fW1Ready = false;
		IOLockUnlock(fLock);
		(void)powerRailsAndQdss(false);
		revokeMsaRegions();
		teardownSmmuStage1();
	};

	/* Step 8 (W2): Wait event-driven for WLFW_MSA_READY_IND (0x002b) before BDF download. */
	bool msaIndOk = waitForIndicationFlag(&fMsaReadyInd, kIOQcomWlfwProbeTimeoutMs);
	SWEET_LOG_INFO("SWEET ICNSS: planID=W2 phase=msa-ready-ind result=%d received=%u\n",
	    msaIndOk ? kIOReturnSuccess : kIOReturnTimeout, msaIndOk ? 1u : 0u);
	if (!msaIndOk || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		rollbackW2();
		return;
	}

	/* Step 9 (W2): Load LG G8X BDF from LUN 0 vendor_a (ext4 RO) with LUN 4 modem_a fallback. */
	uint8_t *bdfBuf = (uint8_t *)IOMallocData(kIOQcomIcnssMaxBdfBytes);
	if (!bdfBuf) {
		SWEET_LOG_ERROR("SWEET ICNSS: planID=W2 phase=bdf-load result=%d detail=no-mem\n",
		    kIOReturnNoMemory);
		rollbackW2();
		return;
	}
	uint32_t bdfSize = 0u;
	bool fromVendor = false;
	IOReturn brc = loadBdfFile(bdfBuf, kIOQcomIcnssMaxBdfBytes, &bdfSize, &fromVendor);
	if (brc != kIOReturnSuccess || bdfSize == 0u) {
		IOFreeData(bdfBuf, kIOQcomIcnssMaxBdfBytes);
		SWEET_LOG_ERROR("SWEET ICNSS: planID=W2 phase=bdf-load result=%d bytes=%u\n", brc, bdfSize);
		rollbackW2();
		return;
	}
	IOLockLock(fLock);
	fBdfLoaded     = true;
	fBdfFromVendor = fromVendor;
	fBdfSize       = bdfSize;
	IOLockUnlock(fLock);
	SWEET_LOG_INFO("SWEET ICNSS: planID=W2 phase=bdf-load result=0 src=%s bytes=%u head=%02x%02x%02x%02x\n",
	    fromVendor ? "vendor_a-ext4" : "modem_a-fat", bdfSize,
	    bdfSize > 0u ? bdfBuf[0] : 0u, bdfSize > 1u ? bdfBuf[1] : 0u,
	    bdfSize > 2u ? bdfBuf[2] : 0u, bdfSize > 3u ? bdfBuf[3] : 0u);

	/* Step 10 (W2): Chunked WLFW_BDF_DOWNLOAD_REQ (0x0025, 6144 B chunks, ath10k/qmi.c:228-295). */
	const uint32_t bdfReqCap = kIOQcomWlfwMaxDataSize + 64u;
	uint8_t *bdfReq = (uint8_t *)IOMallocData(bdfReqCap);
	if (!bdfReq) {
		IOFreeData(bdfBuf, kIOQcomIcnssMaxBdfBytes);
		rollbackW2();
		return;
	}
	uint32_t remaining = bdfSize;
	uint32_t offset = 0u, segId = 0u;
	uint16_t bdfQerr = 0u;
	IOReturn dnldRc = kIOReturnSuccess;
	uint32_t fileId = cap.hasBoardInfo ? cap.boardId : 0u;
	while (remaining > 0u && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		uint16_t chunkLen = (remaining > kIOQcomWlfwMaxDataSize)
		    ? (uint16_t)kIOQcomWlfwMaxDataSize : (uint16_t)remaining;
		bool isEnd = (remaining <= (uint32_t)chunkLen);
		uint32_t reqLen = 0u;
		if (!ioQcomWlfwEncodeBdfDownloadReq(fileId, bdfSize, segId,
		    bdfBuf + offset, chunkLen, isEnd, bdfReq, bdfReqCap, &reqLen)) {
			dnldRc = kIOReturnBadArgument;
			break;
		}
		uint8_t bdfResp[64];
		uint32_t bdfRespLen = 0u;
		IOReturn src = sendWlfwSync(node, port, kIOQcomWlfwMsgBdfDownload,
		    bdfReq, reqLen, bdfResp, (uint32_t)sizeof(bdfResp), &bdfRespLen);
		uint16_t qres = 1u, qerr = 0u;
		bool segOk = false;
		if (src == kIOReturnSuccess) {
			IOQcomQmiTlvReader rd(bdfResp, bdfRespLen);
			segOk = (rd.readResult(&qres, &qerr) && qres == 0u);
		}
		bdfQerr = qerr;
		if (!segOk) {
			dnldRc = (src != kIOReturnSuccess) ? src : kIOReturnError;
			break;
		}
		offset    += (uint32_t)chunkLen;
		remaining -= (uint32_t)chunkLen;
		segId++;
	}
	IOFreeData(bdfReq, bdfReqCap);
	IOFreeData(bdfBuf, kIOQcomIcnssMaxBdfBytes);

	SWEET_LOG_INFO("SWEET ICNSS: planID=W2 phase=bdf-dnld result=%d qmi-err=%u segs=%u bytes=%u file-id=%u\n",
	    dnldRc, (unsigned)bdfQerr, segId, bdfSize, fileId);
	if (dnldRc != kIOReturnSuccess || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		rollbackW2();
		return;
	}
	IOLockLock(fLock);
	fBdfSegs       = segId;
	fBdfDownloaded = true;
	IOLockUnlock(fLock);

	/* Step 11 (W2): WLFW_CAL_REPORT_REQ (0x0026, meta_data_len=0, ath10k/qmi.c:306-354). */
	uint8_t calReq[16], calResp[64];
	uint32_t calReqLen = 0u, calRespLen = 0u;
	uint16_t calQres = 1u, calQerr = 0u;
	bool calOk = false;
	IOReturn calRc = kIOReturnBadArgument;
	if (ioQcomWlfwEncodeCalReportReq(calReq, (uint32_t)sizeof(calReq), &calReqLen)) {
		calRc = sendWlfwSync(node, port, kIOQcomWlfwMsgCalReport,
		    calReq, calReqLen, calResp, (uint32_t)sizeof(calResp), &calRespLen);
		if (calRc == kIOReturnSuccess) {
			IOQcomQmiTlvReader rd(calResp, calRespLen);
			calOk = (rd.readResult(&calQres, &calQerr) && calQres == 0u);
		}
	}
	SWEET_LOG_INFO("SWEET ICNSS: planID=W2 phase=cal-report result=%d qmi-err=%u\n",
	    calOk ? kIOReturnSuccess : (calRc != kIOReturnSuccess ? calRc : kIOReturnError),
	    (unsigned)calQerr);
	if (!calOk || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		rollbackW2();
		return;
	}
	IOLockLock(fLock);
	fCalReportOk = true;
	IOLockUnlock(fLock);

	/* Step 12 (W2): Event-driven wait for WLFW_FW_READY_IND (0x0021) — zero IOSleep polling! */
	bool fwReady = waitForIndicationFlag(&fFwReadyInd, kIOQcomWlfwFwReadyTimeoutMs);
	SWEET_LOG_INFO("SWEET ICNSS: planID=W2 phase=fw-ready result=%d ind=%u\n",
	    fwReady ? kIOReturnSuccess : kIOReturnTimeout, fwReady ? 1u : 0u);
	if (!fwReady || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		rollbackW2();
		return;
	}

	/* Step 13 (W2): Optional WLFW_MAC_ADDR_REQ (0x0033) with LUN 0 ftm@0x6000 factory MAC. */
	uint8_t mac[6];
	bool hasMac = copyWlanMac(mac);
	if (hasMac) {
		uint8_t macReq[24], macResp[64];
		uint32_t macReqLen = 0u, macRespLen = 0u;
		uint16_t mQres = 1u, mQerr = 0u;
		bool macOk = false;
		IOReturn macRc = kIOReturnBadArgument;
		if (ioQcomWlfwEncodeMacAddrReq(mac, macReq, (uint32_t)sizeof(macReq), &macReqLen)) {
			macRc = sendWlfwSync(node, port, kIOQcomWlfwMsgMacAddr,
			    macReq, macReqLen, macResp, (uint32_t)sizeof(macResp), &macRespLen);
			if (macRc == kIOReturnSuccess) {
				IOQcomQmiTlvReader rd(macResp, macRespLen);
				macOk = (rd.readResult(&mQres, &mQerr) && mQres == 0u);
			}
		}
		IOLockLock(fLock);
		fMacAddrSent = macOk;
		IOLockUnlock(fLock);
		SWEET_LOG_INFO(
		    "SWEET ICNSS: planID=W2 phase=mac-set result=%d qmi-err=%u mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
		    macOk ? kIOReturnSuccess : (macRc != kIOReturnSuccess ? macRc : kIOReturnError),
		    (unsigned)mQerr, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	}

	IOLockLock(fLock);
	fW2Ready = true;
	IOLockUnlock(fLock);

	SWEET_LOG_INFO(
	    "SWEET ICNSS: planID=W2 phase=w2-ready result=0 chip=%#x board=%#x bdf=%s(%uB) fw-ready=1\n",
	    cap.chipId, cap.boardId, fromVendor ? "vendor_a" : "modem_a", bdfSize);

	/* W2-only mode stops cleanly here (boot-arg sweeticnss=3). */
	if (mode < 4u || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		return;
	}

	auto rollbackW3a = [&]() {
		if (fWlanModeMission) {
			uint16_t offErr = 0u;
			(void)setWlanMode(kIOQcomWlfwModeOff, &offErr);
		}
		teardownCeInterrupts();
		unmapSnocMmio();
		IOLockLock(fLock);
		fW3aReady = false;
		IOLockUnlock(fLock);
	};

	/* Step 14 (W3a): Register all 12 GICv3 level-high CE IRQs (INTID 446..457, kept masked). */
	IOReturn irqRc = setupCeInterrupts();
	SWEET_LOG_INFO("SWEET ICNSS: planID=W3a phase=ce-irq result=%d count=%u first=%u last=%u masked=1\n",
	    irqRc, fCeIrqCountReg, fCeIntids[0], fCeIntids[fCeIrqCount - 1u]);
	if (irqRc != kIOReturnSuccess || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		rollbackW3a();
		return;
	}

	/* Step 15 (W3a): QMI WLFW_WLAN_CFG_REQ (0x0023) + WLFW_WLAN_MODE_REQ (0x0022, MISSION=0). */
	uint16_t cfgErr = 0u;
	IOReturn cfgRc = sendWlanConfigDefault(&cfgErr);
	SWEET_LOG_INFO("SWEET ICNSS: planID=W3a phase=wlan-cfg result=%d qmi-err=%u ce=12 svc=20 shadow=12\n",
	    cfgRc, (unsigned)cfgErr);
	if (cfgRc != kIOReturnSuccess || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		rollbackW3a();
		return;
	}

	uint16_t modeOnErr = 0u;
	IOReturn modeOnRc = setWlanMode(kIOQcomWlfwModeMission, &modeOnErr);
	SWEET_LOG_INFO("SWEET ICNSS: planID=W3a phase=wlan-mode result=%d mode=mission qmi-err=%u\n",
	    modeOnRc, (unsigned)modeOnErr);
	if (modeOnRc != kIOReturnSuccess || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		rollbackW3a();
		return;
	}

	/* Step 16 (W3a): Map SNOC 8 MiB MMIO (0x18800000) & read-only probe CE registers. */
	IOReturn mmioRc = mapSnocMmio();
	uint32_t wrapSum = 0u, ce0Ctrl = 0u, ce1Ctrl = 0u;
	if (mmioRc == kIOReturnSuccess) {
		(void)readMmio32(kIOQcomWcn3990CeWrapIntrSumOff, &wrapSum);
		(void)readMmio32(kIOQcomWcn3990Ce0Base + kIOQcomWcn3990CeCtrl1Off, &ce0Ctrl);
		(void)readMmio32(kIOQcomWcn3990Ce0Base + kIOQcomWcn3990CeStride + kIOQcomWcn3990CeCtrl1Off, &ce1Ctrl);
		IOLockLock(fLock);
		fCeWrapIntrSum = wrapSum;
		fCe0Ctrl1      = ce0Ctrl;
		fCe1Ctrl1      = ce1Ctrl;
		IOLockUnlock(fLock);
	}
	SWEET_LOG_INFO(
	    "SWEET ICNSS: planID=W3a phase=snoc-mmio result=%d base=%#llx wrap-is=%#x ce0-ctrl1=%#x ce1-ctrl1=%#x\n",
	    mmioRc, (unsigned long long)fMmioBase, wrapSum, ce0Ctrl, ce1Ctrl);
	if (mmioRc != kIOReturnSuccess || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		rollbackW3a();
		return;
	}

	/* Step 17 (W3a): Stage-1 IOVA DMA alloc -> write/read -> free + SMMU CB_FSR==0 verification. */
	IOQcomIcnssDmaBuf probeBuf;
	memset(&probeBuf, 0, sizeof(probeBuf));
	IOReturn dmaRc = allocDma(4096u, &probeBuf);
	bool dmaOk = false;
	uint64_t probeIova = 0ULL, probePa = 0ULL;
	if (dmaRc == kIOReturnSuccess && probeBuf.va != NULL && probeBuf.iova == fIovaBase) {
		probeIova = probeBuf.iova;
		probePa   = probeBuf.pa;
		volatile uint32_t *p32 = (volatile uint32_t *)probeBuf.va;
		p32[0] = 0x57336131u; /* "W3a1" */
		p32[1] = 0xa5a55a5au;
		dmaOk = (p32[0] == 0x57336131u && p32[1] == 0xa5a55a5au);
	}
	if (dmaRc == kIOReturnSuccess) {
		freeDma(&probeBuf);
	}
	uint32_t liveCnt = 0u;
	IOLockLock(fLock);
	liveCnt = fIovaPool.liveCount();
	IOLockUnlock(fLock);
	uint32_t cbFsr = 0u;
	bool fsrQueried = hwQuerySmmuCbFsr(&cbFsr);
	/* ARM SMMU-500 CB_FSR bits [10:9] (0x400) are RO FORMAT=AArch64, NOT fault bits! */
	const uint32_t kCbFsrFaultMask = 0xc00001feu;
	bool cbFault = fsrQueried && ((cbFsr & kCbFsrFaultMask) != 0u);
	if (dmaOk && liveCnt == 0u && !cbFault) {
		IOLockLock(fLock);
		fDmaSelfTestOk = true;
		fSmmuCbFsr     = cbFsr;
		IOLockUnlock(fLock);
	} else {
		dmaOk = false;
		if (dmaRc == kIOReturnSuccess) dmaRc = kIOReturnError;
	}
	SWEET_LOG_INFO(
	    "SWEET ICNSS: planID=W3a phase=dma-probe result=%d iova=%#llx pa=%#llx live=%u cb-fsr=%#x fault=%u\n",
	    dmaOk ? kIOReturnSuccess : dmaRc,
	    (unsigned long long)probeIova, (unsigned long long)probePa, liveCnt, cbFsr, cbFault ? 1u : 0u);
	if (!dmaOk || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		rollbackW3a();
		return;
	}

	bool keepMissionLive = false;
#if !defined(SWEET_ICNSS_HOST_TEST)
	/* Step 17b (W3b/W4a): Native WCN3990 CE64 + HTC + HTT64 + WMI-TLV runtime!
	 *   sweetwifi=0 : skip WCN3990 (W3a probe only, return to WLAN_MODE=OFF)
	 *   sweetwifi=1 : persistent W4a runtime (stays live in MISSION mode until shutdown)
	 *   sweetwifi=2 : legacy W3b one-shot scan + WLAN_MODE=OFF */
	uint32_t wifiMode = 1u;
	(void)PE_parse_boot_argn("sweetwifi", &wifiMode, sizeof(wifiMode));
	if (wifiMode == 1u && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		IOReturn w4aRc = sweet_wcn3990_start_runtime(this, isRecovery);
		SWEET_LOG_INFO("SWEET ICNSS: planID=W4a phase=wcn3990-runtime result=%d rec=%u\n",
		    w4aRc, isRecovery ? 1u : 0u);
		if (w4aRc == kIOReturnSuccess) {
			keepMissionLive = true;
		}
	} else if (wifiMode == 2u && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		IOReturn w3bRc = sweet_wcn3990_run_scan(this);
		SWEET_LOG_INFO("SWEET ICNSS: planID=W3b phase=wcn3990-scan result=%d\n", w3bRc);
	}
#endif

	/* Step 18 (W3a): Return to WLAN_MODE=OFF unless W4a persistent runtime owns MISSION mode. */
	if (!keepMissionLive) {
		uint16_t modeOffErr = 0u;
		IOReturn modeOffRc = disableWlanForTeardown(&modeOffErr);
		if (modeOffRc != kIOReturnSuccess) {
			rollbackW3a();
			return;
		}
	}

	IOLockLock(fLock);
	fW3aReady = true;
	IOLockUnlock(fLock);

	SWEET_LOG_INFO(
	    "SWEET ICNSS: planID=W3a phase=w3a-ready result=0 mmio=1 ce-irq=%u spurious=%u dma-ok=1 mode-rt=%u live=%u cb-fsr=%#x\n",
	    fCeIrqCountReg, __atomic_load_n(&fCeIrqSpurious, __ATOMIC_RELAXED),
	    keepMissionLive ? 0u : 1u, keepMissionLive ? 1u : 0u, cbFsr);
}

void
IOQcomICNSS::handleWlfwIndication(uint32_t srcNode, uint32_t srcPort,
    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen)
{
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	IOQcomWlfwPinConnectInfo pin;
	bool pinDecoded = (msgId == kIOQcomWlfwIndPinConnect) &&
	    ioQcomWlfwDecodePinConnectInd(tlvData, tlvLen, &pin);

	uint32_t count = 0u;
	bool needWake = false;
	IOLockLock(fLock);
	fIndCount++;
	count = fIndCount;
	if (msgId == kIOQcomWlfwIndMsaReady) {
		fMsaReadyInd = true;
		needWake = true;
	} else if (msgId == kIOQcomWlfwIndFwReady) {
		fFwReadyInd = true;
		needWake = true;
	} else if (pinDecoded) {
		fPinConnectSeen = true;
		fPinConnect     = pin;
	}
	IOLockUnlock(fLock);

	if (needWake) {
		wakeIndicationWaiters();
	}
	if (msgId == kIOQcomWlfwIndFatal) {
		triggerFirmwareCrashRecovery("wlfw-fatal", tlvLen);
	}

	if (count <= 16u) {
		SWEET_LOG_INFO(
		    "SWEET ICNSS: planID=W0 phase=wlfw-ind idx=%u node=%u port=%u msg=%#x len=%u\n",
		    count, srcNode, srcPort, (unsigned)msgId, tlvLen);
	}
	if (pinDecoded) {
		SWEET_LOG_INFO(
		    "SWEET ICNSS: planID=W2 phase=pin-connect result=0 pwr=%#x(%u) phy=%#x(%u) rf=%#x(%u)\n",
		    pin.pwrResult, pin.hasPwr ? 1u : 0u,
		    pin.phyIoResult, pin.hasPhyIo ? 1u : 0u,
		    pin.rfResult, pin.hasRf ? 1u : 0u);
	}
}

/* ---- IOService Lifecycle ---- */

bool
IOQcomICNSS::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	uint32_t mode = 4u; /* Default: W3a SNOC platform bridge (0=off, 1=W0, 2=W1, 3=W2, 4=W3a) */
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
	fIovaPool.reset(fIovaBase, fIovaSize);

	fLock        = IOLockAlloc();
	fPmLock      = IOLockAlloc();
	fIndWaitLock = IOSimpleLockAlloc();
	fBindCall    = thread_call_allocate(&IOQcomICNSS::bindWorkTrampoline, (thread_call_param_t)this);
	fProbeCall   = thread_call_allocate(&IOQcomICNSS::probeWorkTrampoline, (thread_call_param_t)this);
	fPdrCall     = thread_call_allocate(&IOQcomICNSS::pdrWorkTrampoline, (thread_call_param_t)this);
	fRecoverCall = thread_call_allocate(&IOQcomICNSS::recoverWorkTrampoline, (thread_call_param_t)this);
	fPmWorkCall  = thread_call_allocate(&IOQcomICNSS::pmWorkTrampoline, (thread_call_param_t)this);
	if (!fLock || !fPmLock || !fIndWaitLock || !fBindCall || !fProbeCall ||
	    !fPdrCall || !fRecoverCall || !fPmWorkCall) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	if (gIcnssSlot.isOwned()) {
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

	if (!gIcnssSlot.publish(this)) {
		shutdown();
		SWEET_LOG_WARN("SWEET ICNSS: planID=W0 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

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
		fQrtrNotifier = IOQcomQRTR::watchController(
		    &IOQcomICNSS::qrtrMatchedHandler, this);
	}
#if !defined(SWEET_ICNSS_HOST_TEST)
	(void)attachPowerPlane(provider);
	fPowerNotice = registerPrioritySleepWakeInterest(&IOQcomICNSS::sleepWakeNotice, this);
	IOQcomSMP2P *smp2p = IOQcomSMP2P::copyController();
	if (smp2p) {
		bindSmp2pController(smp2p);
		smp2p->release();
	} else {
		fSmp2pNotifier = IOQcomSMP2P::watchController(&IOQcomICNSS::smp2pMatchedHandler, this);
	}
#endif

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
	out->hostCapOk       = fHostCapOk;
	out->dynFeatOk       = fDynFeatOk;
	out->msaReadyInd     = fMsaReadyInd;
	out->bdfLoaded       = fBdfLoaded;
	out->bdfFromVendor   = fBdfFromVendor;
	out->bdfSize         = fBdfSize;
	out->bdfSegs         = fBdfSegs;
	out->bdfDownloaded   = fBdfDownloaded;
	out->calReportOk     = fCalReportOk;
	out->pinConnectSeen  = fPinConnectSeen;
	out->pinConnect      = fPinConnect;
	out->fwReadyInd      = fFwReadyInd;
	out->macAddrSent     = fMacAddrSent;
	out->w2Ready         = fW2Ready;
	out->mmioMapped      = fMmioMapped;
	out->ceIrqRegistered = fCeIrqCountReg;
	out->ceIrqSpurious   = __atomic_load_n(&fCeIrqSpurious, __ATOMIC_RELAXED);
	out->wlanCfgOk       = fWlanCfgOk;
	out->wlanModeMission = fWlanModeMission;
	out->wlanModeOffOk   = fWlanModeOffOk;
	out->dmaSelfTestOk   = fDmaSelfTestOk;
	out->dmaLiveCount    = fIovaPool.liveCount();
	out->dmaLiveBytes    = fIovaPool.liveBytes();
	out->ceWrapIntrSum   = fCeWrapIntrSum;
	out->ce0Ctrl1        = fCe0Ctrl1;
	out->ce1Ctrl1        = fCe1Ctrl1;
	out->smmuCbFsr       = fSmmuCbFsr;
	out->w3aReady         = fW3aReady;
	out->smp2pBound       = fSmp2pBound;
	out->crashDetectCount = fCrashDetectCount;
	out->pdrRecoveryCount = fPdrRecoveryCount;
	out->indCount         = fIndCount;
	out->writes           = fWrites;
	IOLockUnlock(fLock);
	if (fPmLock) {
		IOLockLock(fPmLock);
		out->pmAttached     = fPmRegistered && !fPmStopping;
		out->systemSleeping = fSystemSleeping;
		out->sleepCount     = fSleepCount;
		out->wakeCount      = fWakeCount;
		IOLockUnlock(fPmLock);
	}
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
	wakeIndicationWaiters();
#if !defined(SWEET_ICNSS_HOST_TEST)
	sweet_wcn3990_stop();
#endif

	if (fPowerNotice) {
		fPowerNotice->remove();
		fPowerNotice = NULL;
	}
	if (fSmp2pNotifier) {
		fSmp2pNotifier->remove();
		fSmp2pNotifier = NULL;
	}
	if (fQrtrNotifier) {
		fQrtrNotifier->remove();
		fQrtrNotifier = NULL;
	}
#if !defined(SWEET_ICNSS_HOST_TEST)
	detachPowerPlane();
#endif
	if (fPmWorkCall)  thread_call_cancel_wait(fPmWorkCall);
	if (fBindCall)    thread_call_cancel_wait(fBindCall);
	if (fProbeCall)   thread_call_cancel_wait(fProbeCall);
	if (fPdrCall)     thread_call_cancel_wait(fPdrCall);
	if (fRecoverCall) thread_call_cancel_wait(fRecoverCall);

	/* Symmetric W3a -> W1 teardown: WLAN_MODE=OFF -> CE IRQs -> MMIO -> QDSS -> 4-rail VRM -> MSA -> SMMU. */
	if (fWlanModeMission) {
		uint16_t offErr = 0u;
		(void)setWlanMode(kIOQcomWlfwModeOff, &offErr);
	}
	teardownCeInterrupts();
	unmapSnocMmio();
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
	IOQcomSMP2P *smp2p = NULL;
	uint32_t wlfwWatchId = 0u, pdrWatchId = 0u;
	SweetRPMh *rpmh = NULL;
	uint64_t rpmhCid = 0ULL;
	if (fLock) {
		IOLockLock(fLock);
		fReady       = false;
		fW1Ready     = false;
		fW2Ready     = false;
		fW3aReady    = false;
		qrtr         = fQrtr;
		fQrtr        = NULL;
		smp2p        = fSmp2p;
		fSmp2p       = NULL;
		fSmp2pBound  = false;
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
	if (smp2p) {
		(void)smp2p->unregisterInboundCallback(kIOQcomSmp2pEdgeMpss,
		    &IOQcomICNSS::smp2pInboundTrampoline, this);
		smp2p->release();
	}
	if (rpmh) {
		if (rpmhCid != 0ULL) (void)rpmh->detachConsumer(rpmhCid);
		rpmh->release();
	}
#else
	(void)smp2p; (void)rpmh; (void)rpmhCid;
#endif

	gIcnssSlot.unpublish(this);
}

void
IOQcomICNSS::releaseResources(void)
{
	if (fPmWorkCall)  { thread_call_free(fPmWorkCall);  fPmWorkCall  = NULL; }
	if (fBindCall)    { thread_call_free(fBindCall);    fBindCall    = NULL; }
	if (fProbeCall)   { thread_call_free(fProbeCall);   fProbeCall   = NULL; }
	if (fPdrCall)     { thread_call_free(fPdrCall);     fPdrCall     = NULL; }
	if (fRecoverCall) { thread_call_free(fRecoverCall); fRecoverCall = NULL; }
	if (fProvider)    { fProvider->release();              fProvider    = NULL; }
	if (fIndWaitLock) { IOSimpleLockFree(fIndWaitLock);    fIndWaitLock = NULL; }
	if (fPmLock)      { IOLockFree(fPmLock);               fPmLock      = NULL; }
	if (fLock)        { IOLockFree(fLock);                 fLock        = NULL; }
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

extern "C" bool
sweet_icnss_read_factory_mac(uint8_t macOut[6])
{
	if (!macOut) return false;
	IOQcomICNSS *ctrl = IOQcomICNSS::copyController();
	if (ctrl) {
		bool ok = ctrl->copyWlanMac(macOut) || ctrl->readFtmWlanMac(macOut);
		ctrl->release();
		if (ok) return true;
	}
#if !defined(SWEET_ICNSS_HOST_TEST)
	uint32_t got = 0u;
	if (sweet_ufs_ctrl_read_partition("ftm", (uint64_t)kIOQcomIcnssFtmMacOffset,
	    macOut, 6u, &got) == 0 && got == 6u && ioQcomIcnssValidateMac(macOut)) {
		return true;
	}
#endif
	return false;
}

extern "C" void
sweet_icnss_on_display_sleep(bool sleeping)
{
	IOQcomICNSS *ctrl = IOQcomICNSS::copyController();
	if (!ctrl) return;
	ctrl->handleSleepWakeEvent(sleeping
	    ? IOQcomICNSS::kIOQcomIcnssPmEvSleep
	    : IOQcomICNSS::kIOQcomIcnssPmEvWake);
	ctrl->release();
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
