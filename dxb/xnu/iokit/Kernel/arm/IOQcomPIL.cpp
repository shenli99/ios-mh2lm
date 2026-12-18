/*
 * Qualcomm SM8150 Peripheral Image Loader (IOQcomPIL) — P0 Core + P1 Live ADSP Bring-Up.
 */
#include "IOQcomPIL.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include "IOQcomServiceReady.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#if !defined(SWEET_PIL_HOST_TEST)
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#endif
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include <string.h>
#include "IOQcomUFS.h"
#include "IOQcomSMEM.h"
#include "SweetRPMh.h"
#if !defined(SWEET_PIL_HOST_TEST)
extern "C" void sweet_log_flush_now(void);
#include <sys/sysctl.h>
#include <sys/vnode.h>
#include <sys/fcntl.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include "IOQcomAPCS.h"
#include "IOQcomQMI.h"
#include "IOQcomICNSS.h"
#include "IOQcomBasebandProbe.h"
#include "IOQcomBaseband.h"
#include "IOQcomBasebandPolicy.h"
#include "IOQcomIPA.h"
#include "IOQcomModemServices.h"
#include "TLMMGPIOController.h"
#include "../../../bsd/dev/sweet_spmi.h"
#endif
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

extern "C" void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);

namespace {

/*
 * Strict LG G8X (mh2lm) +18 MiB shifted PIL carve-out table.
 * Cross-verified against android_kernel_lge_sm8150/.../sm8150-mh2lm_common.dtsi:84-118
 * and sm8150.dtsi:1706-1810 (proxy rails & SMEM crash item IDs).
 */
static const IOQcomPilSubsysConfig kPilSubsysTable[kIOQcomPilSubsysCount] = {
	/* name,      fwStem,          qmpName,  pasId,            carveBase,       carveSize,       smp2pEdge,                 glinkEdge,                 proxyCxLevel,                proxyMssLevel,               crashSmemItem,              smemHost */
	{ "adsp",    "image/adsp",    "adsp",   kIOQcomPasAdsp,   0x8be00000ULL,   0x02200000ULL,   kIOQcomSmp2pEdgeAdsp,      kIOQcomGlinkEdgeAdsp,      kIOQcomPilProxyCxTurboLevel, 0u,                          kIOQcomPilSmemCrashAdsp,    kIOQcomSmemHostAdsp  },
	{ "modem",   "image/modem",   "modem",  kIOQcomPasMpss,   0x8e000000ULL,   0x0a000000ULL,   kIOQcomSmp2pEdgeMpss,      kIOQcomGlinkEdgeMpss,      kIOQcomPilProxyCxTurboLevel, kIOQcomPilProxyCxTurboLevel, kIOQcomPilSmemCrashModem,   kIOQcomSmemHostMpss  },
	{ "slpi",    "image/slpi",    "slpi",   kIOQcomPasSlpi,   0x98500000ULL,   0x01400000ULL,   kIOQcomSmp2pEdgeSlpi,      kIOQcomGlinkEdgeSlpi,      kIOQcomPilProxyCxTurboLevel, 0u,                          kIOQcomPilSmemCrashSlpi,    kIOQcomSmemHostSlpi  },
	{ "cdsp",    "image/cdsp",    "cdsp",   kIOQcomPasCdsp,   0x99b00000ULL,   0x01400000ULL,   kIOQcomSmp2pEdgeCdsp,      kIOQcomGlinkEdgeCdsp,      kIOQcomPilProxyCxTurboLevel, 0u,                          kIOQcomPilSmemCrashCdsp,    kIOQcomSmemHostCdsp  },
	{ "venus",   "image/venus",   NULL,     kIOQcomPasVenus,  0x98000000ULL,   0x00500000ULL,   kIOQcomPilNoEdge,          kIOQcomPilNoEdge,          0u,                          0u,                          0u,                         kIOQcomSmemGlobalHost },
	{ "ipa_fws", "image/ipa_fws", NULL,     kIOQcomPasIpa,    0x99900000ULL,   0x00010000ULL,   kIOQcomPilNoEdge,          kIOQcomPilNoEdge,          0u,                          0u,                          0u,                         kIOQcomSmemGlobalHost },
};

static inline uint16_t
pilLe16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
pilLe32(const uint8_t *p)
{
	return (uint32_t)p[0] |
	    ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) |
	    ((uint32_t)p[3] << 24);
}

static inline uint64_t
pilLe64(const uint8_t *p)
{
	return (uint64_t)pilLe32(p) | ((uint64_t)pilLe32(p + 4) << 32);
}

static inline uint64_t
pilAlign4k(uint64_t v)
{
	return (v + 0xfffULL) & ~0xfffULL;
}

static inline char
pilToUpper(char c)
{
	return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}

static bool
pilStrCaseEq(const char *a, const char *b)
{
	if (!a || !b) return false;
	while (*a && *b) {
		if (pilToUpper(*a) != pilToUpper(*b)) return false;
		++a; ++b;
	}
	return (*a == '\0' && *b == '\0');
}

static bool
pilIsPow2(uint32_t v)
{
	return v != 0u && (v & (v - 1u)) == 0u;
}

static inline void
pilMemoryBarrier(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static bool
pilReadU32Prop(IOService *provider, const char *key, uint32_t *out)
{
	if (!provider || !key || !out) return false;
	OSData *d = OSDynamicCast(OSData, provider->getProperty(key));
	if (!d || d->getLength() < sizeof(uint32_t) || !d->getBytesNoCopy()) return false;
	memcpy(out, d->getBytesNoCopy(), sizeof(uint32_t));
	return true;
}

template <typename EntryT>
static bool
pilReadRegionProp(EntryT *entry, const char *key, uint64_t *baseOut, uint64_t *sizeOut)
{
	if (!entry || !key || !baseOut || !sizeOut) return false;
	OSData *d = OSDynamicCast(OSData, entry->getProperty(key));
	if (!d || d->getLength() != 16u || !d->getBytesNoCopy()) return false;
	uint64_t v[2] = {};
	memcpy(v, d->getBytesNoCopy(), 16u);
	if (v[0] == 0ULL || (v[0] & 0xfffULL) != 0ULL ||
	    v[1] < 0x1000ULL || (v[1] & 0xfffULL) != 0ULL ||
	    v[0] + v[1] <= v[0]) {
		return false;
	}
	*baseOut = v[0];
	*sizeOut = v[1];
	return true;
}


struct PilCarveMapHandle {
	IOMemoryDescriptor *desc;
	IOMemoryMap        *map;
};

/* Decode an 8.3 FAT directory entry name into dst (cap >= 13). */
static void
fatDecodeShortName(const uint8_t *ent, char *dst, uint32_t dstCap)
{
	if (!ent || !dst || dstCap < 13u) return;
	uint32_t pos = 0u;
	uint32_t baseEnd = 8u;
	while (baseEnd > 0u && ent[baseEnd - 1u] == ' ') baseEnd--;
	for (uint32_t i = 0u; i < baseEnd && pos + 1u < dstCap; ++i) {
		dst[pos++] = (char)ent[i];
	}
	uint32_t extEnd = 3u;
	while (extEnd > 0u && ent[8u + extEnd - 1u] == ' ') extEnd--;
	if (extEnd > 0u && pos + 1u < dstCap) {
		dst[pos++] = '.';
		for (uint32_t i = 0u; i < extEnd && pos + 1u < dstCap; ++i) {
			dst[pos++] = (char)ent[8u + i];
		}
	}
	dst[pos] = '\0';
}

/* Extract up to 13 ASCII characters from one VFAT LFN entry into lfnBuf at slot `(seq-1)*13`. */
static void
fatExtractLfnChars(const uint8_t *ent, char *lfnBuf, uint32_t lfnCap)
{
	uint8_t ord = ent[0] & 0x1fu;
	if (ord == 0u || ord > 20u) return;
	uint32_t base = (uint32_t)(ord - 1u) * 13u;
	static const uint8_t kOffsets[13] = {
		1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
	};
	for (uint32_t i = 0u; i < 13u; ++i) {
		uint32_t idx = base + i;
		if (idx + 1u >= lfnCap) break;
		uint16_t ch = pilLe16(ent + kOffsets[i]);
		if (ch == 0x0000u || ch == 0xffffu) {
			lfnBuf[idx] = '\0';
			break;
		}
		lfnBuf[idx] = (ch < 0x80u) ? (char)ch : '?';
	}
}

} /* namespace */

/* ---- Read-Only FAT16 / FAT32 Volume Parser ---- */

IOQcomFatVolume::IOQcomFatVolume(void)
    : fReadFn(NULL), fReadCtx(NULL), fMounted(false), fFatBits(0u),
      fBytesPerSector(0u), fSectorsPerCluster(0u), fClusterBytes(0u),
      fReservedSectors(0u), fNumFats(0u), fRootEntryCount(0u),
      fFatSizeSectors(0u), fRootDirSectors(0u), fFirstDataSector(0u),
      fRootCluster(0u), fTotalClusters(0u)
{
}

IOReturn
IOQcomFatVolume::readAt(uint64_t off, void *buf, uint32_t len) const
{
	if (!fReadFn || !buf || len == 0u) return kIOReturnBadArgument;
	return fReadFn(fReadCtx, off, buf, len);
}

IOReturn
IOQcomFatVolume::mount(IOQcomPilPartReadFn readFn, void *readCtx)
{
	fMounted = false;
	fReadFn  = readFn;
	fReadCtx = readCtx;
	if (!readFn) return kIOReturnBadArgument;

	uint8_t bpb[512];
	memset(bpb, 0, sizeof(bpb));
	IOReturn rc = readAt(0ULL, bpb, (uint32_t)sizeof(bpb));
	if (rc != kIOReturnSuccess) return rc;

	if (bpb[510] != 0x55u || bpb[511] != 0xaau) {
		return kIOReturnIOError;
	}

	uint16_t bps    = pilLe16(bpb + 11);
	uint8_t  spc    = bpb[13];
	uint16_t rsvd   = pilLe16(bpb + 14);
	uint8_t  nfats  = bpb[16];
	uint16_t rcnt   = pilLe16(bpb + 17);
	uint16_t tot16  = pilLe16(bpb + 19);
	uint16_t fsz16  = pilLe16(bpb + 22);
	uint32_t tot32  = pilLe32(bpb + 32);
	uint32_t fsz32  = pilLe32(bpb + 36);
	uint32_t rclus  = pilLe32(bpb + 44);

	if (bps < 512u || bps > 4096u || !pilIsPow2(bps)) return kIOReturnIOError;
	if (spc == 0u || spc > 128u || !pilIsPow2(spc)) return kIOReturnIOError;
	if (rsvd == 0u || nfats == 0u || nfats > 4u) return kIOReturnIOError;

	uint32_t fatSz   = (fsz16 != 0u) ? (uint32_t)fsz16 : fsz32;
	uint32_t totSec  = (tot16 != 0u) ? (uint32_t)tot16 : tot32;
	if (fatSz == 0u || totSec == 0u) return kIOReturnIOError;

	uint32_t rootDirSecs = (((uint32_t)rcnt * 32u) + ((uint32_t)bps - 1u)) / (uint32_t)bps;
	uint64_t firstData64 = (uint64_t)rsvd + (uint64_t)nfats * (uint64_t)fatSz + (uint64_t)rootDirSecs;
	if (firstData64 >= (uint64_t)totSec) return kIOReturnIOError;

	uint32_t dataSecs = totSec - (uint32_t)firstData64;
	uint32_t clusters = dataSecs / (uint32_t)spc;
	uint8_t  bits = 0u;
	if (clusters < 4085u) {
		return kIOReturnUnsupported; /* FAT12 not used on SM8150 modem_a */
	} else if (clusters < 65525u) {
		bits = 16u;
		if (rcnt == 0u) return kIOReturnIOError;
	} else {
		bits = 32u;
		if (rclus < 2u || rclus >= (clusters + 2u)) return kIOReturnIOError;
	}

	uint32_t clusBytes = (uint32_t)bps * (uint32_t)spc;
	if (clusBytes == 0u || clusBytes > (128u * 1024u)) return kIOReturnIOError;

	fFatBits           = bits;
	fBytesPerSector    = bps;
	fSectorsPerCluster = spc;
	fClusterBytes      = clusBytes;
	fReservedSectors   = rsvd;
	fNumFats           = nfats;
	fRootEntryCount    = rcnt;
	fFatSizeSectors    = fatSz;
	fRootDirSectors    = rootDirSecs;
	fFirstDataSector   = (uint32_t)firstData64;
	fRootCluster       = (bits == 32u) ? rclus : 0u;
	fTotalClusters     = clusters;
	fMounted           = true;
	return kIOReturnSuccess;
}

uint64_t
IOQcomFatVolume::clusterToByteOffset(uint32_t cluster) const
{
	uint64_t sec = (uint64_t)fFirstDataSector + (uint64_t)(cluster - 2u) * (uint64_t)fSectorsPerCluster;
	return sec * (uint64_t)fBytesPerSector;
}

IOReturn
IOQcomFatVolume::nextCluster(uint32_t cluster, uint32_t *nextOut, bool *isEocOut) const
{
	if (!fMounted || !nextOut || !isEocOut) return kIOReturnBadArgument;
	if (cluster < 2u || cluster >= (fTotalClusters + 2u)) return kIOReturnIOError;

	uint64_t fatBase = (uint64_t)fReservedSectors * (uint64_t)fBytesPerSector;
	if (fFatBits == 16u) {
		uint8_t raw[2] = { 0, 0 };
		IOReturn rc = readAt(fatBase + (uint64_t)cluster * 2ULL, raw, 2u);
		if (rc != kIOReturnSuccess) return rc;
		uint16_t val = pilLe16(raw);
		if (val >= 0xfff8u) { *isEocOut = true; *nextOut = 0u; return kIOReturnSuccess; }
		if (val < 2u || val == 0xfff7u || val >= (fTotalClusters + 2u)) return kIOReturnIOError;
		*isEocOut = false;
		*nextOut = (uint32_t)val;
		return kIOReturnSuccess;
	}

	uint8_t raw[4] = { 0, 0, 0, 0 };
	IOReturn rc = readAt(fatBase + (uint64_t)cluster * 4ULL, raw, 4u);
	if (rc != kIOReturnSuccess) return rc;
	uint32_t val = pilLe32(raw) & 0x0fffffffu;
	if (val >= 0x0ffffff8u) { *isEocOut = true; *nextOut = 0u; return kIOReturnSuccess; }
	if (val < 2u || val == 0x0ffffff7u || val >= (fTotalClusters + 2u)) return kIOReturnIOError;
	*isEocOut = false;
	*nextOut = val;
	return kIOReturnSuccess;
}

IOReturn
IOQcomFatVolume::lookupInDir(uint32_t dirCluster, bool isFat16Root, const char *component,
    uint32_t *sizeOut, uint32_t *clusterOut, bool *isDirOut) const
{
	if (!fMounted || !component || component[0] == '\0') return kIOReturnBadArgument;

	uint32_t chunkBytes = isFat16Root ? (fRootDirSectors * (uint32_t)fBytesPerSector) : fClusterBytes;
	if (chunkBytes == 0u || chunkBytes > (256u * 1024u)) return kIOReturnIOError;
	uint8_t *buf = (uint8_t *)IOMallocData(chunkBytes);
	if (!buf) return kIOReturnNoMemory;

	char lfnBuf[264];
	memset(lfnBuf, 0, sizeof(lfnBuf));
	bool hasLfn = false;

	uint32_t curCluster = dirCluster;
	IOReturn result = kIOReturnNotFound;

	for (uint32_t hop = 0u; hop < 4096u; ++hop) {
		uint64_t off = isFat16Root
		    ? ((uint64_t)(fReservedSectors + (uint32_t)fNumFats * fFatSizeSectors) * (uint64_t)fBytesPerSector)
		    : clusterToByteOffset(curCluster);
		IOReturn rc = readAt(off, buf, chunkBytes);
		if (rc != kIOReturnSuccess) { result = rc; break; }

		bool hitEnd = false;
		for (uint32_t pos = 0u; pos + 32u <= chunkBytes; pos += 32u) {
			const uint8_t *ent = buf + pos;
			if (ent[0] == 0x00u) { hitEnd = true; break; }
			if (ent[0] == 0xe5u) { hasLfn = false; memset(lfnBuf, 0, sizeof(lfnBuf)); continue; }

			uint8_t attr = ent[11];
			if (attr == 0x0fu) {
				if ((ent[0] & 0x40u) != 0u) {
					memset(lfnBuf, 0, sizeof(lfnBuf));
					hasLfn = true;
				}
				if (hasLfn) fatExtractLfnChars(ent, lfnBuf, (uint32_t)sizeof(lfnBuf));
				continue;
			}
			if ((attr & 0x08u) != 0u) {
				/* Volume label: skip. */
				hasLfn = false;
				continue;
			}

			char shortName[16];
			fatDecodeShortName(ent, shortName, (uint32_t)sizeof(shortName));
			bool matched = pilStrCaseEq(shortName, component) ||
			    (hasLfn && lfnBuf[0] != '\0' && pilStrCaseEq(lfnBuf, component));

			hasLfn = false;
			memset(lfnBuf, 0, sizeof(lfnBuf));

			if (matched) {
				uint32_t hi = (fFatBits == 32u) ? (uint32_t)pilLe16(ent + 20) : 0u;
				uint32_t lo = (uint32_t)pilLe16(ent + 26);
				uint32_t fclus = (hi << 16) | lo;
				uint32_t fsz   = pilLe32(ent + 28);
				if (sizeOut)    *sizeOut    = fsz;
				if (clusterOut) *clusterOut = fclus;
				if (isDirOut)   *isDirOut   = ((attr & 0x10u) != 0u);
				result = kIOReturnSuccess;
				hitEnd = true;
				break;
			}
		}

		if (hitEnd || isFat16Root) break;

		uint32_t nxt = 0u;
		bool eoc = false;
		rc = nextCluster(curCluster, &nxt, &eoc);
		if (rc != kIOReturnSuccess) { result = rc; break; }
		if (eoc) break;
		curCluster = nxt;
	}

	IOFreeData(buf, chunkBytes);
	return result;
}

IOReturn
IOQcomFatVolume::statFile(const char *path, uint32_t *sizeOut,
    uint32_t *startClusterOut, bool *isDirOut) const
{
	if (!fMounted || !path) return kIOReturnNotReady;
	while (*path == '/') ++path;
	if (*path == '\0') {
		if (sizeOut) *sizeOut = 0u;
		if (startClusterOut) *startClusterOut = fRootCluster;
		if (isDirOut) *isDirOut = true;
		return kIOReturnSuccess;
	}

	uint32_t curCluster = fRootCluster;
	bool curFat16Root = (fFatBits == 16u);
	uint32_t curSize = 0u;
	bool curIsDir = true;

	while (*path != '\0') {
		if (!curIsDir) return kIOReturnNotFound;
		const char *slash = path;
		while (*slash != '\0' && *slash != '/') ++slash;
		size_t clen = (size_t)(slash - path);
		if (clen == 0u || clen >= 128u) return kIOReturnBadArgument;

		char comp[128];
		memcpy(comp, path, clen);
		comp[clen] = '\0';

		uint32_t nextClus = 0u, nextSz = 0u;
		bool nextDir = false;
		IOReturn rc = lookupInDir(curCluster, curFat16Root, comp, &nextSz, &nextClus, &nextDir);
		if (rc != kIOReturnSuccess) return rc;

		curCluster = nextClus;
		curSize = nextSz;
		curIsDir = nextDir;
		curFat16Root = false;

		path = slash;
		while (*path == '/') ++path;
	}

	if (sizeOut)         *sizeOut         = curSize;
	if (startClusterOut) *startClusterOut = curCluster;
	if (isDirOut)        *isDirOut        = curIsDir;
	return kIOReturnSuccess;
}

IOReturn
IOQcomFatVolume::readFile(const char *path, void *dst, uint32_t dstCap, uint32_t *actualOut) const
{
	if (!fMounted || !path || !dst) return kIOReturnBadArgument;
	uint32_t fileSize = 0u, startCluster = 0u;
	bool isDir = false;
	IOReturn rc = statFile(path, &fileSize, &startCluster, &isDir);
	if (rc != kIOReturnSuccess) return rc;
	if (isDir) return kIOReturnBadArgument;
	if (fileSize > dstCap) return kIOReturnNoSpace;
	if (fileSize == 0u) {
		if (actualOut) *actualOut = 0u;
		return kIOReturnSuccess;
	}

	uint8_t *out = (uint8_t *)dst;
	uint32_t remaining = fileSize;
	uint32_t cur = startCluster;
	uint32_t maxHops = (fileSize / fClusterBytes) + 4u;

	for (uint32_t hop = 0u; remaining > 0u && hop < maxHops; ++hop) {
		if (cur < 2u || cur >= (fTotalClusters + 2u)) return kIOReturnIOError;
		uint32_t take = (remaining < fClusterBytes) ? remaining : fClusterBytes;
		rc = readAt(clusterToByteOffset(cur), out, take);
		if (rc != kIOReturnSuccess) return rc;
		out += take;
		remaining -= take;
		if (remaining == 0u) break;

		uint32_t nxt = 0u;
		bool eoc = false;
		rc = nextCluster(cur, &nxt, &eoc);
		if (rc != kIOReturnSuccess) return rc;
		if (eoc) return kIOReturnIOError; /* Truncated cluster chain */
		cur = nxt;
	}

	if (remaining != 0u) return kIOReturnIOError;
	if (actualOut) *actualOut = fileSize;
	return kIOReturnSuccess;
}

IOReturn
IOQcomFatVolume::readFileRange(const char *path, uint64_t offset, void *dst, uint32_t len,
    uint32_t *actualOut) const
{
	if (actualOut) *actualOut = 0u;
	if (!fMounted || !path || (!dst && len > 0u)) return kIOReturnBadArgument;
	uint32_t fileSize = 0u, startCluster = 0u;
	bool isDir = false;
	IOReturn rc = statFile(path, &fileSize, &startCluster, &isDir);
	if (rc != kIOReturnSuccess) return rc;
	if (isDir) return kIOReturnBadArgument;
	if (offset > (uint64_t)fileSize || (uint64_t)len > ((uint64_t)fileSize - offset)) {
		return kIOReturnBadArgument;
	}
	if (len == 0u) return kIOReturnSuccess;

	uint8_t *out = (uint8_t *)dst;
	uint64_t skipClusters = offset / (uint64_t)fClusterBytes;
	uint32_t firstSkip    = (uint32_t)(offset % (uint64_t)fClusterBytes);
	uint32_t remaining    = len;
	uint32_t cur          = startCluster;
	uint32_t maxHops      = (fileSize / fClusterBytes) + 4u;

	/* Advance cluster chain to the cluster containing `offset` without reading data blocks. */
	for (uint64_t h = 0ULL; h < skipClusters; ++h) {
		if (cur < 2u || cur >= (fTotalClusters + 2u)) return kIOReturnIOError;
		uint32_t nxt = 0u;
		bool eoc = false;
		rc = nextCluster(cur, &nxt, &eoc);
		if (rc != kIOReturnSuccess) return rc;
		if (eoc) return kIOReturnIOError;
		cur = nxt;
	}

	/* Read ONLY clusters overlapping [offset, offset + len). */
	for (uint32_t hop = 0u; remaining > 0u && hop < maxHops; ++hop) {
		if (cur < 2u || cur >= (fTotalClusters + 2u)) return kIOReturnIOError;
		uint32_t availInClus = fClusterBytes - firstSkip;
		uint32_t take = (remaining < availInClus) ? remaining : availInClus;
		rc = readAt(clusterToByteOffset(cur) + (uint64_t)firstSkip, out, take);
		if (rc != kIOReturnSuccess) return rc;
		out += take;
		remaining -= take;
		firstSkip = 0u;
		if (remaining == 0u) break;

		uint32_t nxt = 0u;
		bool eoc = false;
		rc = nextCluster(cur, &nxt, &eoc);
		if (rc != kIOReturnSuccess) return rc;
		if (eoc) return kIOReturnIOError;
		cur = nxt;
	}

	if (remaining != 0u) return kIOReturnIOError;
	if (actualOut) *actualOut = len;
	return kIOReturnSuccess;
}

IOReturn
IOQcomFatVolume::countDirFiles(const char *dirPath, uint32_t *countOut) const
{
	if (!fMounted || !countOut) return kIOReturnBadArgument;
	*countOut = 0u;
	uint32_t dirClus = 0u;
	bool isDir = false;
	IOReturn rc = statFile(dirPath, NULL, &dirClus, &isDir);
	if (rc != kIOReturnSuccess) return rc;
	if (!isDir) return kIOReturnBadArgument;

	bool isFat16Root = (fFatBits == 16u && (dirPath[0] == '\0' || (dirPath[0] == '/' && dirPath[1] == '\0')));
	uint32_t chunkBytes = isFat16Root ? (fRootDirSectors * (uint32_t)fBytesPerSector) : fClusterBytes;
	if (chunkBytes == 0u || chunkBytes > (256u * 1024u)) return kIOReturnIOError;
	uint8_t *buf = (uint8_t *)IOMallocData(chunkBytes);
	if (!buf) return kIOReturnNoMemory;

	uint32_t count = 0u;
	uint32_t cur = dirClus;
	for (uint32_t hop = 0u; hop < 4096u; ++hop) {
		uint64_t off = isFat16Root
		    ? ((uint64_t)(fReservedSectors + (uint32_t)fNumFats * fFatSizeSectors) * (uint64_t)fBytesPerSector)
		    : clusterToByteOffset(cur);
		rc = readAt(off, buf, chunkBytes);
		if (rc != kIOReturnSuccess) break;

		bool hitEnd = false;
		for (uint32_t pos = 0u; pos + 32u <= chunkBytes; pos += 32u) {
			const uint8_t *ent = buf + pos;
			if (ent[0] == 0x00u) { hitEnd = true; break; }
			if (ent[0] == 0xe5u) continue;
			uint8_t attr = ent[11];
			if (attr == 0x0fu || (attr & 0x08u) != 0u || (attr & 0x10u) != 0u) continue;
			count++;
		}
		if (hitEnd || isFat16Root) break;

		uint32_t nxt = 0u;
		bool eoc = false;
		rc = nextCluster(cur, &nxt, &eoc);
		if (rc != kIOReturnSuccess || eoc) break;
		cur = nxt;
	}

	IOFreeData(buf, chunkBytes);
	if (rc == kIOReturnSuccess) *countOut = count;
	return rc;
}

IOReturn
IOQcomFatVolume::forEachDirFile(const char *dirPath, IOQcomPilDirEnumFn cb, void *ctx) const
{
	if (!fMounted || !dirPath || !cb) return kIOReturnBadArgument;
	uint32_t dirClus = 0u;
	bool isDir = false;
	IOReturn rc = statFile(dirPath, NULL, &dirClus, &isDir);
	if (rc != kIOReturnSuccess) return rc;
	if (!isDir) return kIOReturnBadArgument;

	bool isFat16Root = (fFatBits == 16u && (dirPath[0] == '\0' || (dirPath[0] == '/' && dirPath[1] == '\0')));
	uint32_t chunkBytes = isFat16Root ? (fRootDirSectors * (uint32_t)fBytesPerSector) : fClusterBytes;
	if (chunkBytes == 0u || chunkBytes > (256u * 1024u)) return kIOReturnIOError;
	uint8_t *buf = (uint8_t *)IOMallocData(chunkBytes);
	if (!buf) return kIOReturnNoMemory;

	char lfnBuf[264];
	memset(lfnBuf, 0, sizeof(lfnBuf));
	bool hasLfn = false;
	uint32_t cur = dirClus;

	for (uint32_t hop = 0u; hop < 4096u; ++hop) {
		uint64_t off = isFat16Root
		    ? ((uint64_t)(fReservedSectors + (uint32_t)fNumFats * fFatSizeSectors) * (uint64_t)fBytesPerSector)
		    : clusterToByteOffset(cur);
		rc = readAt(off, buf, chunkBytes);
		if (rc != kIOReturnSuccess) break;

		bool hitEnd = false;
		for (uint32_t pos = 0u; pos + 32u <= chunkBytes; pos += 32u) {
			const uint8_t *ent = buf + pos;
			if (ent[0] == 0x00u) { hitEnd = true; break; }
			if (ent[0] == 0xe5u) { hasLfn = false; memset(lfnBuf, 0, sizeof(lfnBuf)); continue; }
			uint8_t attr = ent[11];
			if (attr == 0x0fu) {
				if ((ent[0] & 0x40u) != 0u) {
					memset(lfnBuf, 0, sizeof(lfnBuf));
					hasLfn = true;
				}
				if (hasLfn) fatExtractLfnChars(ent, lfnBuf, (uint32_t)sizeof(lfnBuf));
				continue;
			}
			if ((attr & 0x08u) != 0u || (attr & 0x10u) != 0u) {
				hasLfn = false;
				memset(lfnBuf, 0, sizeof(lfnBuf));
				continue;
			}
			char shortName[16];
			fatDecodeShortName(ent, shortName, (uint32_t)sizeof(shortName));
			const char *useName = (hasLfn && lfnBuf[0] != '\0') ? lfnBuf : shortName;
			uint32_t fsz = pilLe32(ent + 28);
			cb(ctx, useName, fsz);
			hasLfn = false;
			memset(lfnBuf, 0, sizeof(lfnBuf));
		}
		if (hitEnd || isFat16Root) break;

		uint32_t nxt = 0u;
		bool eoc = false;
		rc = nextCluster(cur, &nxt, &eoc);
		if (rc != kIOReturnSuccess || eoc) break;
		cur = nxt;
	}

	IOFreeData(buf, chunkBytes);
	return rc;
}

/* ---- ELF32 / ELF64 Split-MDT Parser & Strict LG G8X Carve-Out Verifier ---- */

IOReturn
ioQcomPilParseAndValidateMdt(const void *mdtData, uint32_t mdtLen,
    uint64_t carveBase, uint64_t carveSize, IOQcomPilElfPlan *planOut)
{
	if (!mdtData || !planOut || mdtLen < 52u || carveSize == 0u) {
		return kIOReturnBadArgument;
	}
	memset(planOut, 0, sizeof(*planOut));

	const uint8_t *b = (const uint8_t *)mdtData;
	if (b[0] != 0x7fu || b[1] != 'E' || b[2] != 'L' || b[3] != 'F') {
		return kIOReturnBadArgument;
	}
	uint8_t eiClass = b[4];
	uint8_t eiData  = b[5];
	if (eiData != 1u || (eiClass != 1u && eiClass != 2u)) {
		return kIOReturnUnsupported;
	}

	uint64_t phoff = 0ULL;
	uint16_t phentsize = 0u, phnum = 0u;
	if (eiClass == 1u) {
		phoff     = (uint64_t)pilLe32(b + 28);
		phentsize = pilLe16(b + 42);
		phnum     = pilLe16(b + 44);
		if (phentsize < 32u) return kIOReturnBadArgument;
	} else {
		if (mdtLen < 64u) return kIOReturnBadArgument;
		phoff     = pilLe64(b + 32);
		phentsize = pilLe16(b + 54);
		phnum     = pilLe16(b + 56);
		if (phentsize < 56u) return kIOReturnBadArgument;
	}

	if (phnum == 0u || phoff > (uint64_t)mdtLen) return kIOReturnBadArgument;
	uint64_t phTableBytes = (uint64_t)phnum * (uint64_t)phentsize;
	if (phTableBytes > ((uint64_t)mdtLen - phoff)) return kIOReturnBadArgument;

	planOut->elfClass = (eiClass == 1u) ? 32u : 64u;
	planOut->phnum    = phnum;

	uint64_t minAddr = ~0ULL;
	uint64_t maxAddr = 0ULL;
	bool relocate = false;
	bool anyOutsideMdt = false;
	uint32_t loadCount = 0u;
	uint64_t totalFileBytes = 0ULL;

	for (uint16_t i = 0u; i < phnum; ++i) {
		const uint8_t *ph = b + (size_t)(phoff + (uint64_t)i * (uint64_t)phentsize);
		uint32_t pType = 0u, pFlags = 0u;
		uint64_t pOff = 0ULL, pPaddr = 0ULL, pFilesz = 0ULL, pMemsz = 0ULL;

		if (eiClass == 1u) {
			pType   = pilLe32(ph + 0);
			pOff    = (uint64_t)pilLe32(ph + 4);
			pPaddr  = (uint64_t)pilLe32(ph + 12);
			pFilesz = (uint64_t)pilLe32(ph + 16);
			pMemsz  = (uint64_t)pilLe32(ph + 20);
			pFlags  = pilLe32(ph + 24);
		} else {
			pType   = pilLe32(ph + 0);
			pFlags  = pilLe32(ph + 4);
			pOff    = pilLe64(ph + 8);
			pPaddr  = pilLe64(ph + 24);
			pFilesz = pilLe64(ph + 32);
			pMemsz  = pilLe64(ph + 40);
		}

		if (pType != kIOQcomPilElfPtLoad) continue;
		if ((pFlags & kIOQcomPilMdtTypeMask) == kIOQcomPilMdtTypeHash) continue;
		if (pMemsz == 0ULL) continue;

		/* Reject corrupt segment sizes or arithmetic overflow! */
		if (pFilesz > pMemsz) return kIOReturnBadArgument;
		if (pPaddr > (~0ULL - pMemsz)) return kIOReturnBadArgument;
		if (loadCount >= kIOQcomPilMaxLoadSegs) return kIOReturnNoSpace;

		if ((pFlags & kIOQcomPilMdtRelocatable) != 0u) {
			relocate = true;
		}
		if (pPaddr < minAddr) minAddr = pPaddr;
		uint64_t segEnd = pilAlign4k(pPaddr + pMemsz);
		if (segEnd < pPaddr) return kIOReturnBadArgument;
		if (segEnd > maxAddr) maxAddr = segEnd;

		if (pFilesz > 0ULL && (pOff > (uint64_t)mdtLen || pFilesz > ((uint64_t)mdtLen - pOff))) {
			anyOutsideMdt = true;
		}

		IOQcomPilElfSeg &s = planOut->segs[loadCount++];
		s.phIndex = i;
		s.flags   = pFlags;
		s.paddr   = pPaddr;
		s.offset  = pOff;
		s.filesz  = pFilesz;
		s.memsz   = pMemsz;
		totalFileBytes += pFilesz;
	}

	if (loadCount == 0u || minAddr >= maxAddr) {
		return kIOReturnBadArgument;
	}

	uint64_t memSpan = maxAddr - minAddr;
	uint64_t relocBase = relocate ? minAddr : carveBase;

	/* HARD LG G8X CARVE-OUT BOUNDS CHECK: refuse ANY segment outside carveout! */
	if (memSpan > carveSize) {
		return kIOReturnNoSpace;
	}
	for (uint32_t i = 0u; i < loadCount; ++i) {
		IOQcomPilElfSeg &s = planOut->segs[i];
		if (s.paddr < relocBase) {
			return kIOReturnNotPermitted;
		}
		uint64_t rel = s.paddr - relocBase;
		if (rel > carveSize || s.memsz > (carveSize - rel)) {
			return kIOReturnNotPermitted;
		}
		s.relOffset = rel;
	}

	planOut->relocatable    = relocate;
	planOut->isSplit        = anyOutsideMdt;
	planOut->loadSegCount   = loadCount;
	planOut->minAddr        = minAddr;
	planOut->maxAddr        = maxAddr;
	planOut->memSpan        = memSpan;
	planOut->totalFileBytes = totalFileBytes;
	return kIOReturnSuccess;
}

bool
ioQcomPilDecodeDmsMacResp(const void *tlvData, uint32_t tlvLen,
    uint8_t macOut[6], uint16_t *qmiErrOut)
{
	if (macOut) memset(macOut, 0, 6u);
	if (qmiErrOut) *qmiErrOut = 1u; /* QMI_ERR_MALFORMED_MSG */
	if (!tlvData || tlvLen < 7u) return false;

	const uint8_t *p = (const uint8_t *)tlvData;
	bool haveResult = false;
	uint16_t qmiRes = 1u;
	uint16_t qmiErr = 1u;
	const uint8_t *macTlv = NULL;
	uint16_t macTlvLen = 0u;

	uint32_t pos = 0u;
	while (pos + 3u <= tlvLen) {
		uint8_t t = p[pos];
		uint16_t l = (uint16_t)((uint32_t)p[pos + 1u] | ((uint32_t)p[pos + 2u] << 8));
		pos += 3u;
		if ((uint32_t)l > (tlvLen - pos)) {
			return false;
		}
		if (t == 0x02u && l == 4u) {
			qmiRes = (uint16_t)((uint32_t)p[pos] | ((uint32_t)p[pos + 1u] << 8));
			qmiErr = (uint16_t)((uint32_t)p[pos + 2u] | ((uint32_t)p[pos + 3u] << 8));
			haveResult = true;
		} else if (t == 0x10u) {
			macTlv = p + pos;
			macTlvLen = l;
		}
		pos += (uint32_t)l;
	}

	if (!haveResult) return false;
	if (qmiErrOut) *qmiErrOut = qmiErr;
	if (qmiRes != 0u || !macTlv || macTlvLen < 7u || macTlv[0] != 6u) {
		return false;
	}

	const uint8_t *m = macTlv + 1u;
	uint8_t orAll = (uint8_t)(m[0] | m[1] | m[2] | m[3] | m[4] | m[5]);
	if (orAll == 0u || (m[0] & 0x01u) != 0u) {
		return false; /* Reject all-zero or multicast MAC */
	}
	if (macOut) memcpy(macOut, m, 6u);
	return true;
}

bool
ioQcomPilAllowSsrWindow(uint64_t *timestampsNs, uint32_t capacity,
    uint64_t nowNs, uint64_t windowNs, uint32_t *recentCountOut)
{
	if (!timestampsNs || capacity == 0u || windowNs == 0ULL) {
		if (recentCountOut) *recentCountOut = 0u;
		return false;
	}
	uint32_t active = 0u;
	uint32_t replaceIdx = capacity;
	for (uint32_t i = 0u; i < capacity; ++i) {
		uint64_t ts = timestampsNs[i];
		bool inWindow = (ts != 0ULL && nowNs >= ts && (nowNs - ts) < windowNs);
		if (inWindow) {
			active++;
		} else if (replaceIdx == capacity) {
			replaceIdx = i;
		}
	}
	if (recentCountOut) *recentCountOut = active;
	if (active >= capacity || replaceIdx >= capacity) {
		return false;
	}
	/* Store a non-zero timestamp (if nowNs == 0 in a synthetic test, clamp to 1). */
	timestampsNs[replaceIdx] = (nowNs == 0ULL) ? 1ULL : nowNs;
	if (recentCountOut) *recentCountOut = active + 1u;
	return true;
}

/* ---- IOQcomPIL IOService ---- */

OSDefineMetaClassAndStructors(IOQcomPIL, IOService);
IOQcomSingletonSlot<IOQcomPIL> IOQcomPIL::sSlot = { NULL, NULL };
static_assert(sizeof(IOQcomPIL) <= (16u * 1024u), "IOQcomPIL exceeds XNU 16 KiB OSObject limit");

IOQcomPIL *
IOQcomPIL::copyController(void)
{
	return sSlot.copy();
}

const IOQcomPilSubsysConfig *
IOQcomPIL::subsysConfig(uint32_t subsysIdx)
{
	if (subsysIdx >= kIOQcomPilSubsysCount) return NULL;
	return &kPilSubsysTable[subsysIdx];
}

bool
IOQcomPIL::init(OSDictionary *dictionary)
{
	if (!IOService::init(dictionary)) return false;
	fLock = NULL;
	fProvider = NULL;
	fRpmh = NULL;
	fRpmhClient = 0ULL;
	fModemServices = NULL;
	fP3Enabled = true;
	fDryRunCall = NULL;
	fBbProbeCall = NULL;
	fBandClampCall = NULL;
	fModemSsrCall = NULL;
	fAdspSysmonCli = NULL;
	fSysmonIndLock = NULL;
	fSysmonIndWaitChan = 0u;
	fSysmonIndSeq = 0u;
	fGlinkSsrAckSeq = 0u;
	fAdspGlinkSsrRegistered = false;
	memset(fModemSsrWindowNs, 0, sizeof(fModemSsrWindowNs));
	fBbDmsNode = 0u;
	fBbDmsPort = 0u;
	fBbProbeStep = 0u;
	fModemSsrCount = 0u;
	fModemSsrInFlight = false;
	fModemSmp2pRegistered = false;
	fCachedMdtHandle = NULL;
	fCachedMdtVa = NULL;
	fCachedMdtPa = 0ULL;
	fCachedMdtCap = 0u;
	fMode = 2u;
	fReady = false;
	fStopping = false;
	fSuperStarted = false;
	fPmInitialized = false;
	fPmPowerState = 1u;
	fUfsCbRegistered = false;
	fDryRunScheduled = false;
	fDryRunComplete = false;
	fWlanMacValid = false;
	memset(fWlanMac, 0, sizeof(fWlanMac));
	memcpy(fSubsysCfg, kPilSubsysTable, sizeof(fSubsysCfg));
	memset(fStates, 0, sizeof(fStates));
	return true;
}

void
IOQcomPIL::parseAdtCarveouts(IOService *provider)
{
	memcpy(fSubsysCfg, kPilSubsysTable, sizeof(fSubsysCfg));
	if (!provider) return;
	static const char *kRegionKeys[kIOQcomPilSubsysCount] = {
		"adsp-region",
		"modem-region",
		"slpi-region",
		"cdsp-region",
		"venus-region",
		"ipa-fw-region",
	};
	for (uint32_t i = 0u; i < kIOQcomPilSubsysCount; ++i) {
		uint64_t b = 0ULL, s = 0ULL;
		if (pilReadRegionProp(provider, kRegionKeys[i], &b, &s)) {
			fSubsysCfg[i].carveBase = b;
			fSubsysCfg[i].carveSize = s;
		}
	}
#if !defined(SWEET_PIL_HOST_TEST)
	/* If ipa-fw-region is not on /arm-io/qcom-pil, inherit from /arm-io/ipa ADT node. */
	uint64_t ib = 0ULL, is = 0ULL;
	if (!pilReadRegionProp(provider, "ipa-fw-region", &ib, &is)) {
		if (IORegistryEntry *ipaDt = IORegistryEntry::fromPath("/arm-io/ipa", gIODTPlane)) {
			if (pilReadRegionProp(ipaDt, "ipa-fw-region", &ib, &is)) {
				fSubsysCfg[kIOQcomPilSubsysIpaFws].carveBase = ib;
				fSubsysCfg[kIOQcomPilSubsysIpaFws].carveSize = is;
			}
			ipaDt->release();
		}
	}
#endif
}

bool
IOQcomPIL::copyFactoryWlanMac(uint8_t out[6])
{
	if (!out || !fLock) return false;
	bool valid = false;
	IOLockLock(fLock);
	if (fWlanMacValid) {
		memcpy(out, fWlanMac, 6u);
		valid = true;
	}
	IOLockUnlock(fLock);
	return valid;
}

void
IOQcomPIL::ufsReadyTrampoline(void *ctx)
{
	IOQcomPIL *self = (IOQcomPIL *)ctx;
	if (self) self->notifyUfsReady();
}

void
IOQcomPIL::dryRunWorkTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomPIL *self = (IOQcomPIL *)p0;
	if (self) self->runDryRunWork();
}

IOReturn
IOQcomPIL::fatReadAdapter(void *ctx, uint64_t byteOff, void *buf, uint32_t len)
{
	IOQcomPIL *self = (IOQcomPIL *)ctx;
	if (!self) return kIOReturnBadArgument;
	return self->readModemPartition(byteOff, buf, len);
}

/* ---- Virtual Platform Hooks (overridden in host unit tests) ---- */

IOReturn
IOQcomPIL::readModemPartition(uint64_t byteOff, void *buf, uint32_t len)
{
	if (!buf || len == 0u) return kIOReturnBadArgument;
	uint32_t actual = 0u;
	int err = sweet_ufs_ctrl_read_partition("modem_a", byteOff, buf, len, &actual);
	if (err != 0 || actual != len) {
		return kIOReturnIOError;
	}
	return kIOReturnSuccess;
}

void *
IOQcomPIL::mapCarveout(uint64_t physBase, uint64_t size, void **handleOut)
{
	if (!handleOut || size == 0u) return NULL;
	*handleOut = NULL;
	IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(
	    (IOPhysicalAddress)physBase, (IOByteCount)size, kIODirectionInOut);
	if (!desc) return NULL;
	IOMemoryMap *map = desc->map(kIOMapWriteCombineCache);
	if (!map) {
		desc->release();
		return NULL;
	}
	PilCarveMapHandle *h = IONewZero(PilCarveMapHandle, 1u);
	if (!h) {
		map->release();
		desc->release();
		return NULL;
	}
	h->desc = desc;
	h->map  = map;
	*handleOut = h;
	return (void *)map->getVirtualAddress();
}

void
IOQcomPIL::unmapCarveout(void *va, uint64_t size, void *handle)
{
	(void)va; (void)size;
	PilCarveMapHandle *h = (PilCarveMapHandle *)handle;
	if (!h) return;
	if (h->map)  h->map->release();
	if (h->desc) h->desc->release();
	IODelete(h, PilCarveMapHandle, 1u);
}

IOReturn
IOQcomPIL::allocMdtDma(uint32_t size, void **vaOut, uint64_t *paOut, void **handleOut)
{
	if (size == 0u || !vaOut || !paOut || !handleOut) return kIOReturnBadArgument;
	uint32_t allocSz = (size + 4095u) & ~4095u;
	if (fCachedMdtHandle && fCachedMdtVa && fCachedMdtPa != 0ULL && allocSz <= fCachedMdtCap) {
		memset(fCachedMdtVa, 0, allocSz);
		*vaOut = fCachedMdtVa;
		*paOut = fCachedMdtPa;
		*handleOut = NULL; /* borrowed reusable <4 GiB buffer; do not free per-boot */
		return kIOReturnSuccess;
	}
	IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone,
	    (mach_vm_size_t)allocSz, 0x00000000FFFFF000ULL);
	if (!buf) return kIOReturnNoMemory;
	if (buf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		buf->release();
		return kIOReturnIOError;
	}
	void *va = buf->getBytesNoCopy();
	IOByteCount segLen = 0u;
	uint64_t pa = (uint64_t)buf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
	if (!va || pa == 0ULL || segLen < allocSz || (pa >> 32) != 0ULL) {
		buf->complete(kIODirectionInOut);
		buf->release();
		return kIOReturnNoMemory;
	}
	/* Retain the first <=64 KiB <4 GiB buffer for reuse across MPSS SSR! */
	if (!fCachedMdtHandle && allocSz <= 65536u) {
		fCachedMdtHandle = buf;
		fCachedMdtVa     = va;
		fCachedMdtPa     = pa;
		fCachedMdtCap    = allocSz;
		*vaOut = va;
		*paOut = pa;
		*handleOut = NULL;
		return kIOReturnSuccess;
	}
	*vaOut = va;
	*paOut = pa;
	*handleOut = buf;
	return kIOReturnSuccess;
}

void
IOQcomPIL::freeMdtDma(void *handle)
{
	IOBufferMemoryDescriptor *buf = (IOBufferMemoryDescriptor *)handle;
	if (!buf) return;
	buf->complete(kIODirectionInOut);
	buf->release();
}

void
IOQcomPIL::flushDmaRange(void *va, uint32_t size)
{
	if (!va || size == 0u) return;
	FlushPoC_DcacheRegion((vm_offset_t)va, (size_t)size);
	pilMemoryBarrier();
}

static bool
pilWaitForServiceClass(const char *className, uint64_t timeoutNs)
{
	if (!className) return false;
	OSDictionary *match = IOService::serviceMatching(className);
	if (!match) return false;
	IOService *svc = IOService::waitForMatchingService(match, timeoutNs);
	match->release();
	if (!svc) return false;
	svc->release();
	return true;
}

IOReturn
IOQcomPIL::setProxyCxFloor(uint32_t subsysIdx, uint32_t minRawLevel)
{
	if (subsysIdx >= kIOQcomPilSubsysCount) return kIOReturnBadArgument;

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

	if (rpmh->waitForExecutorReady(5000u, &fStopping) != kIOReturnSuccess) {
		rpmh->release();
		return __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) ? kIOReturnAborted : kIOReturnNotReady;
	}

	/* Submit single-writer CX-only ARC floor vote through SweetRPMh / IOQcomRSCChannel.
	 * Wait event-driven on SweetRPMh::waitForSlot if busy (zero IOSleep polling). */
	uint64_t token = 0ULL;
	IOReturn rc = kIOReturnNotReady;
	for (unsigned attempt = 0u; attempt < 100u; ++attempt) {
		if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
			rc = kIOReturnAborted;
			break;
		}
		rc = rpmh->requestCxFloor(clientId, minRawLevel, &token);
		if (rc == kIOReturnSuccess) break;
		if (rc != kIOReturnNotReady && rc != kIOReturnBusy) break;
		if (rpmh->waitForSlot(50u, &fStopping) == kIOReturnAborted) {
			rc = kIOReturnAborted;
			break;
		}
	}
	if (rc == kIOReturnSuccess) {
		SweetDisplayPowerStatus st;
		memset(&st, 0, sizeof(st));
		IOReturn qrc = rpmh->waitForDisplayPower(clientId, token, &st, 1000u, &fStopping);
		if (qrc != kIOReturnSuccess) {
			rc = qrc;
		} else if (st.state == SweetRPMhComplete) {
			rc = st.result;
		} else if (st.state == SweetRPMhFailed) {
			rc = (st.result != kIOReturnSuccess) ? st.result : kIOReturnIOError;
		} else {
			rc = kIOReturnTimeout;
		}
	}

	rpmh->release();
	return rc;
}

IOReturn
IOQcomPIL::setProxyMssFloor(uint32_t subsysIdx, uint32_t minRawLevel)
{
	if (subsysIdx >= kIOQcomPilSubsysCount) return kIOReturnBadArgument;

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
		/* Reuse setProxyCxFloor's attachment flow by calling it if not attached yet. */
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

	if (rpmh->waitForExecutorReady(5000u, &fStopping) != kIOReturnSuccess) {
		rpmh->release();
		return __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) ? kIOReturnAborted : kIOReturnNotReady;
	}

	uint64_t token = 0ULL;
	bool cached = false;
	IOReturn rc = kIOReturnNotReady;
	for (unsigned attempt = 0u; attempt < 100u; ++attempt) {
		if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
			rc = kIOReturnAborted;
			break;
		}
		rc = rpmh->requestArcFloorByName(clientId, "mss.lvl", minRawLevel, &token, &cached);
		if (rc == kIOReturnSuccess) break;
		if (rc != kIOReturnNotReady && rc != kIOReturnBusy) break;
		if (rpmh->waitForSlot(50u, &fStopping) == kIOReturnAborted) {
			rc = kIOReturnAborted;
			break;
		}
	}
	if (rc == kIOReturnSuccess && !cached) {
		SweetClockVoteStatus st;
		memset(&st, 0, sizeof(st));
		IOReturn qrc = rpmh->waitForClockVote(clientId, token, &st, 1000u, &fStopping);
		if (qrc != kIOReturnSuccess) {
			rc = qrc;
		} else if (st.state == SweetRPMhComplete) {
			rc = st.result;
		} else if (st.state == SweetRPMhFailed) {
			rc = (st.result != kIOReturnSuccess) ? st.result : kIOReturnIOError;
		} else {
			rc = kIOReturnTimeout;
		}
	}

	rpmh->release();
	return rc;
}

void
IOQcomPIL::dumpCrashReason(uint32_t subsysIdx)
{
	if (subsysIdx >= kIOQcomPilSubsysCount) return;
	const IOQcomPilSubsysConfig &cfg = fSubsysCfg[subsysIdx];
	if (cfg.crashSmemItem == 0u) return;

	IOQcomSMEM *smem = IOQcomSMEM::copyController();
	if (!smem) return;

	void *ptr = NULL;
	size_t sz = 0u;
	IOReturn rc = smem->getItem(cfg.smemHost, cfg.crashSmemItem, &ptr, &sz, true);
	if (rc != kIOReturnSuccess) {
		rc = smem->getItem(kIOQcomSmemGlobalHost, cfg.crashSmemItem, &ptr, &sz, true);
	}
	char msg[128];
	memset(msg, 0, sizeof(msg));
	if (rc == kIOReturnSuccess && ptr && sz > 0u) {
		const uint8_t *src = (const uint8_t *)ptr;
		size_t outLen = 0u;
		for (size_t i = 0u; i < sz && outLen + 1u < sizeof(msg); ++i) {
			uint8_t c = src[i];
			if (c == 0u) break;
			if (c == '\r' || c == '\n' || c == '\t') {
				msg[outLen++] = ' ';
			} else if (c >= 0x20u && c <= 0x7eu) {
				msg[outLen++] = (char)c;
			}
		}
		msg[outLen] = '\0';
	}
	smem->release();

	SWEET_LOG_ERROR(
	    "SWEET PIL: planID=P1 phase=fatal subsys=%s smem=%u rc=%d msg=\"%s\"\n",
	    cfg.name, cfg.crashSmemItem, rc, msg[0] ? msg : "(empty)");
	if (rc == kIOReturnSuccess && ptr && sz > 127u) {
		const uint8_t *src = (const uint8_t *)ptr;
		size_t totalLen = 0u;
		while (totalLen < sz && src[totalLen] != 0u) ++totalLen;
		if (totalLen > 127u) {
			char msg2[128];
			size_t out2 = 0u;
			for (size_t i = 127u; i < totalLen && out2 + 1u < sizeof(msg2); ++i) {
				uint8_t c = src[i];
				if (c == '\r' || c == '\n' || c == '\t') msg2[out2++] = ' ';
				else if (c >= 0x20u && c <= 0x7eu) msg2[out2++] = (char)c;
			}
			msg2[out2] = '\0';
			SWEET_LOG_ERROR(
			    "SWEET PIL: planID=P1 phase=fatal2 subsys=%s len=%zu tail=\"%s\"\n",
			    cfg.name, totalLen, msg2);
		}
	}

	if (subsysIdx == kIOQcomPilSubsysModem) {
		IOQcomSMEM *msmem = IOQcomSMEM::copyController();
		if (msmem) {
			void *mptr = NULL;
			size_t msz = 0u;
			IOReturn mrc = msmem->getItem(cfg.smemHost, kIOQcomPilSmemMicrodumpModem, &mptr, &msz, true);
			if (mrc != kIOReturnSuccess) {
				mrc = msmem->getItem(kIOQcomSmemGlobalHost, kIOQcomPilSmemMicrodumpModem, &mptr, &msz, true);
			}
			if (mrc == kIOReturnSuccess && mptr && msz > 0u) {
				const uint8_t *b = (const uint8_t *)mptr;
				/* Emit concise single-line printable failure summary from smem=611 microdump. */
				char head[128];
				size_t hl = 0u;
				for (size_t i = 0u; i < msz && b[i] != 0u && hl + 1u < sizeof(head); ++i) {
					uint8_t c = b[i];
					if (c == '\r' || c == '\n' || c == '\t') head[hl++] = ' ';
					else if (c >= 0x20u && c <= 0x7eu) head[hl++] = (char)c;
				}
				head[hl] = '\0';
				SWEET_LOG_ERROR(
				    "SWEET PIL: planID=P4 phase=microdump subsys=%s smem=611 sz=%u txt=\"%s\"\n",
				    cfg.name, (unsigned)msz, head);
			}
			msmem->release();
		}
	}
}

bool
IOQcomPIL::waitForBootDeps(uint32_t subsysIdx)
{
	if (subsysIdx >= kIOQcomPilSubsysCount) return false;
	const IOQcomPilSubsysConfig &cfg = fSubsysCfg[subsysIdx];
	constexpr uint64_t kDepTimeoutNs = 10000000000ULL;

	bool scmOk  = pilWaitForServiceClass("IOQcomSCM", kDepTimeoutNs);
	bool qmpOk  = cfg.qmpName ? pilWaitForServiceClass("IOQcomQMP", kDepTimeoutNs) : true;
	bool smpOk  = (cfg.smp2pEdge != kIOQcomPilNoEdge) ? pilWaitForServiceClass("IOQcomSMP2P", kDepTimeoutNs) : true;
	bool glOk   = (cfg.glinkEdge != kIOQcomPilNoEdge) ? pilWaitForServiceClass("IOQcomGLINK", kDepTimeoutNs) : true;
	bool qrtrOk = (cfg.glinkEdge != kIOQcomPilNoEdge) ? pilWaitForServiceClass("IOQcomQRTR", kDepTimeoutNs) : true;
	bool rpmhOk = true;
	if (cfg.proxyCxLevel > 0u) {
		/* IOQcomRPMhCC registers via IOQcomClock (not IOService::registerService()),
		 * so match the actual registered IOService providers IOQcomRSCChannel + SweetRPMh. */
		bool r1 = pilWaitForServiceClass("IOQcomRSCChannel", kDepTimeoutNs);
		bool r2 = pilWaitForServiceClass("SweetRPMh", kDepTimeoutNs);
		rpmhOk = r1 && r2;
	}
	/* Event-driven readiness on SMEM, QMP (AOP LIAM handshake), SMP2P
	 * (SMEM outbound item), GLINK (SMEM TX FIFO), and QRTR (zero IOSleep polling). */
	if (scmOk && qmpOk && smpOk && glOk && qrtrOk && rpmhOk) {
		IOQcomSMEM *smem = IOQcomSMEM::waitForController(kDepTimeoutNs);
		if (smem) smem->release();

		IOQcomQMP   *qmp   = cfg.qmpName ? IOQcomQMP::copyController() : NULL;
		IOQcomSMP2P *smp2p = (cfg.smp2pEdge != kIOQcomPilNoEdge) ? IOQcomSMP2P::copyController() : NULL;
		IOQcomGLINK *glink = (cfg.glinkEdge != kIOQcomPilNoEdge) ? IOQcomGLINK::copyController() : NULL;
		IOQcomQRTR  *qrtr  = (cfg.glinkEdge != kIOQcomPilNoEdge) ? IOQcomQRTR::copyController() : NULL;

		bool qmpOpen = (qmp == NULL);
		if (qmp && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
			qmpOpen = (qmp->openChannel(5000u) == kIOReturnSuccess);
		}
		bool smpUp = (smp2p == NULL);
		if (smp2p && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
			smpUp = (smp2p->ensureOutboundReady(cfg.smp2pEdge) == kIOReturnSuccess);
		}
		bool glUp = (glink == NULL);
		if (glink && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
			glUp = (glink->ensureEdgeReady(cfg.glinkEdge) == kIOReturnSuccess);
		}
		bool qrtrUp = (qrtr == NULL);
		if (qrtr && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
			IOQcomQrtrSnapshot qrs;
			memset(&qrs, 0, sizeof(qrs));
			qrtrUp = (qrtr->copySnapshot(&qrs) == kIOReturnSuccess && qrs.ready);
		}

		if (qmp)   qmp->release();
		if (smp2p) smp2p->release();
		if (glink) glink->release();
		if (qrtr)  qrtr->release();
		qmpOk  = qmpOpen;
		smpOk  = smpUp;
		glOk   = glUp;
		qrtrOk = qrtrUp;
	}
	SWEET_LOG_INFO(
	    "SWEET PIL: planID=P1 phase=deps-ready subsys=%s scm=%u qmp=%u smp2p=%u glink=%u qrtr=%u rpmh=%u\n",
	    cfg.name, scmOk ? 1u : 0u, qmpOk ? 1u : 0u, smpOk ? 1u : 0u,
	    glOk ? 1u : 0u, qrtrOk ? 1u : 0u, rpmhOk ? 1u : 0u);
	return scmOk && qmpOk && smpOk && glOk && qrtrOk && rpmhOk;
}

void
IOQcomPIL::logPostBootDiscovery(uint32_t subsysIdx)
{
	if (subsysIdx >= kIOQcomPilSubsysCount) return;
	const IOQcomPilSubsysConfig &cfg = fSubsysCfg[subsysIdx];
	if (cfg.glinkEdge == kIOQcomPilNoEdge) return;

	IOQcomGLINK *glink = IOQcomGLINK::copyController();
	IOQcomQRTR *qrtr = IOQcomQRTR::copyController();

	const bool isModem = (subsysIdx == kIOQcomPilSubsysModem);
	const char *planTag = isModem ? "P4" : "P1";

	uint32_t svcCount = 0u;
	uint32_t peerNode = 0xffffffffu;
	uint32_t dmsNode = 0u, dmsPort = 0u;
	bool dmsFound = false;
	bool qrtrOpen = false;
	bool openedIpcrtr = false;

	/* Event-driven QRTR service discovery (zero IOSleep polling):
	 *   - Modem: register watchers for DMS (2), UIM (11), NAS (3); wake immediately
	 *     when all three are live (or DMS arrives and 80ms quiet window passes).
	 *   - ADSP: wake when SSCTL (43) arrives and 120ms quiet window passes. */
	struct QrtrBootWaiter {
		IOLock  *lock;
		uint32_t seq;
		bool     dms;
		bool     uim;
		bool     nas;
		bool     ssctl;
	};
	IOLock *wLock = IOLockAlloc();
	QrtrBootWaiter waiter = { wLock, 0u, false, false, false, false };
	auto onSvc = [](void *ctx, bool arrived, uint32_t svc, uint32_t inst, uint32_t node, uint32_t port) {
		(void)inst; (void)node; (void)port;
		if (!arrived) return;
		QrtrBootWaiter *w = (QrtrBootWaiter *)ctx;
		if (!w || !w->lock) return;
		IOLockLock(w->lock);
		if (svc == 2u)  w->dms = true;
		if (svc == 11u) w->uim = true;
		if (svc == 3u)  w->nas = true;
		if (svc == 43u) w->ssctl = true;
		w->seq++;
		IOLockWakeup(w->lock, &w->seq, false);
		IOLockUnlock(w->lock);
	};
	uint32_t wid[4] = { 0u, 0u, 0u, 0u };
	if (qrtr && wLock) {
		if (isModem) {
			(void)qrtr->addServiceWatcher(2u,  0u, 0u, onSvc, &waiter, &wid[0]);
			(void)qrtr->addServiceWatcher(11u, 0u, 0u, onSvc, &waiter, &wid[1]);
			(void)qrtr->addServiceWatcher(3u,  0u, 0u, onSvc, &waiter, &wid[2]);
		} else {
			(void)qrtr->addServiceWatcher(43u, 0u, 0u, onSvc, &waiter, &wid[3]);
		}
	}

	uint64_t totalDl = 0ULL;
	clock_interval_to_deadline(isModem ? 20000u : 2500u, kMillisecondScale, &totalDl);
	uint64_t openCheckDl = 0ULL;
	clock_interval_to_deadline(300u, kMillisecondScale, &openCheckDl);
	for (;;) {
		if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) break;
		uint64_t now = mach_absolute_time();
		if (glink && !openedIpcrtr && now >= openCheckDl) {
			IOQcomGlinkEdgeSnapshot curG;
			memset(&curG, 0, sizeof(curG));
			if (glink->copyEdgeSnapshot(cfg.glinkEdge, &curG) == kIOReturnSuccess &&
			    curG.versionAgreed && curG.openChannels == 0u) {
				openedIpcrtr = true;
				(void)glink->openChannel(cfg.glinkEdge, "IPCRTR", 1000u);
			}
		}
		if (qrtr) {
			IOQcomQrtrSnapshot qsnap;
			memset(&qsnap, 0, sizeof(qsnap));
			if (qrtr->copySnapshot(&qsnap) == kIOReturnSuccess) {
				qrtrOpen = ((qsnap.edgesOpenMask & (1u << cfg.glinkEdge)) != 0u);
			}
			uint32_t curCount = 0u;
			if (qrtr->copyEdgeServices(cfg.glinkEdge, NULL, 0u, &curCount, &peerNode) == kIOReturnSuccess) {
				svcCount = curCount;
			}
			if (isModem && !dmsFound &&
			    qrtr->findService(2u /* QMI DMS */, 0u, 0u, &dmsNode, &dmsPort, NULL) == kIOReturnSuccess) {
				dmsFound = true;
			}
			bool ready = false;
			if (wLock) {
				IOLockLock(wLock);
				ready = isModem ? (dmsFound && waiter.uim && waiter.nas) : (curCount > 0u && waiter.ssctl);
				IOLockUnlock(wLock);
			} else {
				ready = isModem ? dmsFound : (curCount > 0u);
			}
			if (ready) {
				(void)qrtr->copyEdgeServices(cfg.glinkEdge, NULL, 0u, &svcCount, &peerNode);
				break;
			}
		}
		if (now >= totalDl) break;
		if (!wLock) break;
		uint64_t stepDl = totalDl;
		uint64_t slice = 0ULL;
		clock_interval_to_deadline(dmsFound ? 80u : 250u, kMillisecondScale, &slice);
		if (slice < stepDl) stepDl = slice;
		IOLockLock(wLock);
		uint32_t seq = waiter.seq;
		bool doneNow = isModem ? (dmsFound && waiter.uim && waiter.nas) : (svcCount > 0u && waiter.ssctl);
		if (!doneNow && waiter.seq == seq) {
			IOLockSleepDeadline(wLock, &waiter.seq, stepDl, THREAD_ABORTSAFE);
		}
		IOLockUnlock(wLock);
		if (dmsFound && waiter.seq == seq) {
			/* Quiet window elapsed after DMS arrived; proceed without extra stall. */
			if (qrtr) (void)qrtr->copyEdgeServices(cfg.glinkEdge, NULL, 0u, &svcCount, &peerNode);
			break;
		}
	}
	if (qrtr) {
		for (unsigned i = 0u; i < 4u; ++i) {
			if (wid[i] != 0u) (void)qrtr->removeServiceWatcher(wid[i]);
		}
	}
	if (wLock) IOLockFree(wLock);

	IOQcomGlinkEdgeSnapshot gsnap;
	memset(&gsnap, 0, sizeof(gsnap));
	if (glink) {
		(void)glink->copyEdgeSnapshot(cfg.glinkEdge, &gsnap);
	}

	IOLockLock(fLock);
	fStates[subsysIdx].qrtrServiceCount = svcCount;
	IOLockUnlock(fLock);

	SWEET_LOG_INFO(
	    "SWEET PIL: planID=%s phase=glink-qrtr subsys=%s ver=%u open=%u rx-irqs=%llu rx-pkts=%llu qrtr-open=%u node=%u svcs=%u\n",
	    planTag, cfg.name, gsnap.versionAgreed ? 1u : 0u, gsnap.openChannels,
	    (unsigned long long)gsnap.rxIrqs, (unsigned long long)gsnap.rxPackets,
	    qrtrOpen ? 1u : 0u, peerNode, svcCount);

	if (qrtr && svcCount > 0u) {
		uint32_t cap = (svcCount > 64u) ? 64u : svcCount;
		IOQcomQrtrServiceInfo *list = IONewZero(IOQcomQrtrServiceInfo, cap);
		if (list) {
			uint32_t got = 0u;
			if (qrtr->copyEdgeServices(cfg.glinkEdge, list, cap, &got, &peerNode) == kIOReturnSuccess) {
				uint32_t shown = (got < cap) ? got : cap;
				for (uint32_t base = 0u; base < shown; base += 4u) {
					char line[160];
					size_t pos = 0u;
					line[0] = '\0';
					for (uint32_t j = base; j < shown && j < base + 4u; ++j) {
						int n = snprintf(line + pos, sizeof(line) - pos,
						    "%s%u:%u@%u:%u",
						    (j > base) ? "," : "",
						    list[j].service, list[j].instance,
						    list[j].node, list[j].port);
						if (n > 0 && (size_t)n < (sizeof(line) - pos)) {
							pos += (size_t)n;
						}
					}
					SWEET_LOG_INFO(
					    "SWEET PIL: planID=%s phase=qrtr-svc subsys=%s idx=%u/%u list=%s\n",
					    planTag, cfg.name, base, got, line);
				}
			}
			IODelete(list, IOQcomQrtrServiceInfo, cap);
		}
	}

	if (isModem && dmsFound) {
		if (fModemSsrCount == 0u || fBbMode < 2u) {
			(void)queryModemDms(dmsNode, dmsPort);
		}
		if (fBbMode >= 1u) {
			(void)probeModemBasebandB0(dmsNode, dmsPort, "boot");
#if !defined(SWEET_PIL_HOST_TEST)
			/* Only schedule the B0 diagnostic post-MCFG re-probe in read-only mode (sweetbb=1).
			 * Under native CommCenter (sweetbb >= 2), scheduling a t+10s blocking QMI probe
			 * stalls MPSS SSR #2 by 25-30s waiting on dead-modem timeouts in thread_call_cancel_wait. */
			if (fBbMode == 1u && fBbProbeCall) {
				fBbDmsNode = dmsNode;
				fBbDmsPort = dmsPort;
				fBbProbeStep = 0u;
				uint64_t dl = 0ULL;
				clock_interval_to_deadline(10000u, kMillisecondScale, &dl);
				thread_call_enter_delayed(fBbProbeCall, dl);
			}
#endif
		}
	}
#if !defined(SWEET_PIL_HOST_TEST)
	if (isModem && fModemServices) {
		IOQcomP3Snapshot p3s;
		if (fModemServices->copySnapshot(&p3s) == kIOReturnSuccess) {
			SWEET_LOG_INFO(
			    "SWEET P3: planID=P4 phase=p3-stats pd=%u rmtfs-r=%u rmtfs-w=%u rmtfs-err=%u tftp-r=%u tftp-w=%u tftp-err=%u\n",
			    p3s.pdLookups, p3s.rmtfsReads, p3s.rmtfsWrites, p3s.rmtfsErrors,
			    p3s.tftpReads, p3s.tftpWrites, p3s.tftpErrors);
		}
	}
#endif

	if (qrtr)  qrtr->release();
	if (glink) glink->release();
}

IOReturn
IOQcomPIL::queryModemDms(uint32_t dmsNode, uint32_t dmsPort)
{
#if !defined(SWEET_PIL_HOST_TEST)
	IOQcomQmiClient client;
	IOReturn rc = client.open();
	if (rc != kIOReturnSuccess) {
		SWEET_LOG_WARN("SWEET PIL: planID=P4 phase=qmi-dms result=%d detail=open-failed\n", rc);
		return rc;
	}

	auto sendDmsWithRetry = [&](uint16_t msgId, const void *req, uint32_t reqLen,
	    uint8_t *resp, uint32_t respCap, uint32_t *rlenOut) -> IOReturn {
		*rlenOut = 0u;
		return client.sendRequestSync(dmsNode, dmsPort, msgId, req, reqLen,
		    resp, respCap, rlenOut, 3000u);
	};

	auto queryStr = [&](uint16_t msgId, char *out, uint32_t cap) -> IOReturn {
		out[0] = '\0';
		uint8_t resp[256];
		uint32_t rlen = 0u;
		IOReturn qrc = sendDmsWithRetry(msgId, NULL, 0u, resp, (uint32_t)sizeof(resp), &rlen);
		if (qrc != kIOReturnSuccess) return qrc;
		IOQcomQmiTlvReader rd(resp, rlen);
		uint16_t res = 1u, err = 0u;
		if (!rd.readResult(&res, &err) || res != 0u) return kIOReturnError;
		(void)rd.readString(0x01u, out, cap);
		/* Sanitize to single-line printable ASCII. */
		for (uint32_t i = 0u; out[i]; ++i) {
			if ((unsigned char)out[i] < 0x20u || (unsigned char)out[i] > 0x7eu) out[i] = ' ';
		}
		return kIOReturnSuccess;
	};

	char rev[80], mfr[48], model[48];
	IOReturn revRc   = queryStr(0x0023u, rev, sizeof(rev));     /* DMS_GET_DEVICE_REV_ID */
	IOReturn mfrRc   = queryStr(0x0021u, mfr, sizeof(mfr));     /* DMS_GET_DEVICE_MFR */
	IOReturn modelRc = queryStr(0x0022u, model, sizeof(model)); /* DMS_GET_DEVICE_MODEL_ID */
	(void)mfrRc; (void)modelRc;

	uint8_t opMode = 0xffu;
	{
		uint8_t resp[64];
		uint32_t rlen = 0u;
		if (sendDmsWithRetry(0x002du, NULL, 0u, resp, (uint32_t)sizeof(resp), &rlen) == kIOReturnSuccess) {
			IOQcomQmiTlvReader rd(resp, rlen);
			uint16_t res = 1u, err = 0u;
			if (rd.readResult(&res, &err) && res == 0u) {
				(void)rd.readU8(0x01u, &opMode);
			}
		}
	}

	/* W0: Query factory WLAN MAC via DMS_GET_MAC_ADDRESS_REQ (0x005c, device=0=WLAN). */
	uint8_t mac[6] = { 0u, 0u, 0u, 0u, 0u, 0u };
	bool macValid = false;
	uint16_t macQmiErr = 0u;
	IOReturn macRc = kIOReturnError;
	{
		uint8_t reqTlv[16];
		IOQcomQmiTlvWriter mw(reqTlv, (uint32_t)sizeof(reqTlv));
		(void)mw.putU32(0x01u, 0u); /* DMS_DEVICE_MAC_WLAN = 0 */
		uint8_t resp[64];
		uint32_t rlen = 0u;
		macRc = sendDmsWithRetry(0x005cu, mw.data(), mw.length(),
		    resp, (uint32_t)sizeof(resp), &rlen);
		if (macRc == kIOReturnSuccess) {
			macValid = ioQcomPilDecodeDmsMacResp(resp, rlen, mac, &macQmiErr);
			if (macValid && fLock) {
				IOLockLock(fLock);
				memcpy(fWlanMac, mac, 6u);
				fWlanMacValid = true;
				IOLockUnlock(fLock);
			}
		}
	}
	client.close();

	SWEET_LOG_INFO(
	    "SWEET PIL: planID=P4 phase=qmi-dms result=%d node=%u port=%u rev=\"%s\" mfr=\"%s\" model=\"%s\" opmode=%u\n",
	    revRc, dmsNode, dmsPort, rev[0] ? rev : "?", mfr[0] ? mfr : "?",
	    model[0] ? model : "?", (unsigned)opMode);
	SWEET_LOG_INFO(
	    "SWEET PIL: planID=W0 phase=dms-mac result=%d valid=%u qmi-err=%u mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
	    macRc, macValid ? 1u : 0u, (unsigned)macQmiErr,
	    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	return (revRc == kIOReturnSuccess || modelRc == kIOReturnSuccess) ? kIOReturnSuccess : revRc;
#else
	(void)dmsNode; (void)dmsPort;
	return kIOReturnSuccess;
#endif
}

IOReturn
IOQcomPIL::probeModemBasebandB0(uint32_t dmsNode, uint32_t dmsPort, const char *tag)
{
#if !defined(SWEET_PIL_HOST_TEST)
	if (!tag) tag = "boot";
	IOQcomQRTR *qrtr = IOQcomQRTR::copyController();
	if (!qrtr) return kIOReturnNotReady;

	struct PdcIndWaiter {
		IOLock  *lock;
		uint16_t wantMsg;
		bool     got;
		uint32_t len;
		uint8_t *buf;
		uint32_t cap;
	};
	static constexpr uint32_t kRespCap = 1024u;
	uint8_t *resp = (uint8_t *)IOMallocData(kRespCap);
	uint8_t *indBuf = (uint8_t *)IOMallocData(kRespCap);
	IOLock *indLock = IOLockAlloc();
	if (!resp || !indBuf || !indLock) {
		if (resp) IOFreeData(resp, kRespCap);
		if (indBuf) IOFreeData(indBuf, kRespCap);
		if (indLock) IOLockFree(indLock);
		qrtr->release();
		return kIOReturnNoMemory;
	}

	PdcIndWaiter waiter = { indLock, 0u, false, 0u, indBuf, kRespCap };
	auto onInd = [](void *ctx, uint32_t srcNode, uint32_t srcPort,
	    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen) {
		(void)srcNode; (void)srcPort;
		PdcIndWaiter *w = (PdcIndWaiter *)ctx;
		if (!w || !w->lock) return;
		IOLockLock(w->lock);
		if (w->wantMsg != 0u && msgId == w->wantMsg && !w->got) {
			uint32_t cp = (tlvLen <= w->cap) ? tlvLen : w->cap;
			if (cp > 0u && tlvData) memcpy(w->buf, tlvData, cp);
			w->len = cp;
			w->got = true;
			IOLockWakeup(w->lock, w, false);
		}
		IOLockUnlock(w->lock);
	};

	const bool fastControlBoot = (fBbMode >= 2u && strcmp(tag, "boot") == 0);
	bool modemTimedOut = false;

	/* 1) DMS (2:1): exit boot opmode=5 -> LPM(1) in B2+; full serials dump only in B0. */
	IOReturn dmsRc = kIOReturnSuccess;
	{
		IOQcomQmiClient dmsCli;
		IOReturn orc = dmsCli.open(qrtr);
		IOQcomBbDmsSerials ser;
		memset(&ser, 0, sizeof(ser));
		uint32_t rlen = 0u;
		char tlvTypes[48] = "";
		if (!fastControlBoot) {
			IOReturn qrc = (orc == kIOReturnSuccess)
			    ? dmsCli.sendRequestSync(dmsNode, dmsPort, kIOQcomDmsGetSerialNumbers,
			          NULL, 0u, resp, kRespCap, &rlen, 3000u)
			    : orc;
			dmsRc = qrc;
			if (qrc == kIOReturnTimeout) modemTimedOut = true;
			if (qrc == kIOReturnSuccess) {
				(void)ioQcomBbDecodeDmsSerials(resp, rlen, &ser);
				uint32_t off = 0u, pos = 0u;
				while (off + 3u <= rlen && pos + 8u < sizeof(tlvTypes)) {
					uint8_t tt = resp[off];
					uint16_t tl = (uint16_t)((uint16_t)resp[off + 1u] | ((uint16_t)resp[off + 2u] << 8));
					if (off + 3u + tl > rlen) break;
					int n = snprintf(tlvTypes + pos, sizeof(tlvTypes) - pos, "%s%02x:%u",
					    pos ? "," : "", (unsigned)tt, (unsigned)tl);
					if (n > 0) pos += (uint32_t)n;
					off += 3u + tl;
				}
			}
		}
		uint8_t opMode = 0xffu;
		uint16_t offReason = 0u;
		uint8_t hwCtrl = 0u;
		uint32_t omlen = 0u;
		if (!modemTimedOut && orc == kIOReturnSuccess) {
			IOReturn omRc = dmsCli.sendRequestSync(dmsNode, dmsPort, 0x002du, NULL, 0u,
			    resp, kRespCap, &omlen, 2000u);
			if (fastControlBoot) dmsRc = omRc;
			if (omRc == kIOReturnTimeout) {
				modemTimedOut = true;
			} else if (omRc == kIOReturnSuccess) {
				IOQcomQmiTlvReader omRd(resp, omlen);
				uint16_t ores = 1u, oerr = 0u;
				if (omRd.readResult(&ores, &oerr) && ores == 0u) {
					(void)omRd.readU8(0x01u, &opMode);
					(void)omRd.readU16(0x10u, &offReason);
					(void)omRd.readU8(0x11u, &hwCtrl);
				}
			}
		}
		/* B2: SM8150 MPSS boots into DMS mode 5 (SHUTTING_DOWN boot window).
		 * Under native CommCenter mode (fBbMode >= 2), mirror Android qcril and
		 * transition 5 -> 1 (LOW_POWER, still zero RF) so CommCenter sees LPM
		 * instead of SHUTTING_DOWN and brings the radio ONLINE automatically. */
		if (!modemTimedOut && orc == kIOReturnSuccess && opMode == 5u && fBbMode >= kIOQcomBbModeControl) {
			uint8_t lpBuf[8];
			IOQcomQmiTlvWriter lpw(lpBuf, sizeof(lpBuf));
			(void)lpw.putU8(0x01u, 1u); /* LOW_POWER (RF OFF) */
			uint32_t lplen = 0u;
			IOReturn lprc = dmsCli.sendRequestSync(dmsNode, dmsPort, 0x002eu,
			    lpw.data(), lpw.length(), resp, kRespCap, &lplen, 2000u);
			if (lprc == kIOReturnTimeout) modemTimedOut = true;
			uint16_t lpres = 1u, lperr = 0u;
			if (lprc == kIOReturnSuccess) {
				(void)IOQcomQmiTlvReader(resp, lplen).readResult(&lpres, &lperr);
				if (lpres == 0u) opMode = 1u;
			}
			SWEET_LOG_INFO("SWEET BB: planID=B2 phase=dms-exit5 tag=%s rc=%d res=%u err=%u\n",
			    tag, lprc, (unsigned)lpres, (unsigned)lperr);
		}
		dmsCli.close();
		if (!fastControlBoot) {
			char mImei[16], mMeid[16];
			ioQcomBbMaskId(ser.imei, mImei, sizeof(mImei));
			ioQcomBbMaskId(ser.meid, mMeid, sizeof(mMeid));
			SWEET_LOG_INFO(
			    "SWEET BB: planID=B0 phase=dms-serials tag=%s rc=%d opmode=%u off=%#x hw=%u imei=%s(%u) svn=%s esn=%s tlvs=%s\n",
			    tag, dmsRc, (unsigned)opMode, (unsigned)offReason, (unsigned)hwCtrl,
			    mImei, (unsigned)strlen(ser.imei), ser.svn[0] ? ser.svn : "-",
			    ser.esn[0] ? ser.esn : "-", tlvTypes[0] ? tlvTypes : "-");
		}
	}

	/* 1b) LG QMI_VSS_COMMON (svc=800) SERVER_CONNECT_CB (0x0602): on MH2LM
	 *     MPSS, simlock_task waits for APPS RIL to connect to vss_common before
	 *     finishing USIM personalization check (app_state 1 -> 4 -> 7 READY). */
	if (!modemTimedOut && fBbMode >= kIOQcomBbModeControl && strcmp(tag, "boot") == 0) {
		uint32_t vssNode = 0u, vssPort = 0u;
		IOReturn vf = qrtr->findService(800u, 0u, 0u, &vssNode, &vssPort, NULL);
		if (vf == kIOReturnSuccess) {
			IOQcomQmiClient vssCli;
			if (vssCli.open(qrtr) == kIOReturnSuccess) {
				uint8_t vReq[16];
				IOQcomQmiTlvWriter vw(vReq, sizeof(vReq));
				(void)vw.putU32(0x01u, 0u);
				uint32_t vlen = 0u;
				IOReturn vrc = vssCli.sendRequestSync(vssNode, vssPort, 0x0602u,
				    vw.data(), vw.length(), resp, kRespCap, &vlen, 1500u);
				if (vrc == kIOReturnTimeout) modemTimedOut = true;
				uint16_t vres = 0xffffu, verr = 0xffffu;
				if (vrc == kIOReturnSuccess) {
					(void)IOQcomQmiTlvReader(resp, vlen).readResult(&vres, &verr);
				}
				vssCli.close();
				SWEET_LOG_INFO("SWEET BB: planID=B2 phase=vss-connect tag=%s node=%u:%u rc=%d res=%u err=%u\n",
				    tag, vssNode, vssPort, vrc, (unsigned)vres, (unsigned)verr);
			}
		}
	}

	/* 2) UIM (11:1): GET_CARD_STATUS (0x002f) + uim-prov + ICCID/IMSI seed (skip slow slot-status in fastControlBoot). */
	uint32_t uimNode = 0u, uimPort = 0u;
	bool simPresent = false;
	if (!modemTimedOut && qrtr->findService(kIOQcomBbSvcUim, 0u, 0u, &uimNode, &uimPort, NULL) == kIOReturnSuccess) {
		IOQcomQmiClient uimCli;
		IOReturn orc = uimCli.open(qrtr);
		IOQcomBbUimSlotStatus sl;
		IOQcomBbUimCardStatus cs;
		memset(&sl, 0, sizeof(sl));
		memset(&cs, 0, sizeof(cs));
		cs.primaryGw = 0xffffu;
		cs.secondaryGw = 0xffffu;

		uint32_t rlen = 0u;
		IOReturn slRc = kIOReturnSuccess;
		if (!fastControlBoot) {
			slRc = (orc == kIOReturnSuccess)
			    ? uimCli.sendRequestSync(uimNode, uimPort, kIOQcomUimGetSlotStatus,
			          NULL, 0u, resp, kRespCap, &rlen, 2000u)
			    : orc;
			if (slRc == kIOReturnTimeout) modemTimedOut = true;
			if (slRc == kIOReturnSuccess) (void)ioQcomBbDecodeUimSlotStatus(resp, rlen, &sl);
		}

		rlen = 0u;
		IOReturn csRc = (!modemTimedOut && orc == kIOReturnSuccess)
		    ? uimCli.sendRequestSync(uimNode, uimPort, kIOQcomUimGetCardStatus,
		          NULL, 0u, resp, kRespCap, &rlen, 2000u)
		    : orc;
		if (csRc == kIOReturnTimeout) modemTimedOut = true;
		if (csRc == kIOReturnSuccess) (void)ioQcomBbDecodeUimCardStatus(resp, rlen, &cs);

		/* B2: If USIM is still in DETECTED (1) rather than READY (7) under native
		 * CommCenter mode, explicitly send QMI_UIM_CHANGE_PROVISIONING_SESSION (0x0038)
		 * to activate PRIMARY_GW on the USIM AID (matching qcril / hakios-thyme). */
		if (orc == kIOReturnSuccess && fBbMode >= kIOQcomBbModeControl &&
		    cs.hasUsimApp && cs.usimAppState != 7u && cs.usimAidLen > 0u && cs.usimAidLen <= 16u) {
			uint8_t provBuf[48];
			IOQcomQmiTlvWriter pw(provBuf, sizeof(provBuf));
			const uint8_t sessChange[2] = { 0x00u /* PRIMARY_GW */, 0x01u /* ACTIVATE */ };
			uint8_t appInfo[2u + 16u];
			appInfo[0] = (uint8_t)(cs.usimSlot + 1u);
			appInfo[1] = cs.usimAidLen;
			memcpy(appInfo + 2u, cs.usimAid, cs.usimAidLen);
			if (pw.putBytes(0x01u, sessChange, 2u) &&
			    pw.putBytes(0x10u, appInfo, (uint16_t)(2u + cs.usimAidLen))) {
				uint32_t plen = 0u;
				IOReturn prc = uimCli.sendRequestSync(uimNode, uimPort, 0x0038u,
				    pw.data(), pw.length(), resp, kRespCap, &plen, 3000u);
				uint16_t pres = 1u, perr = 0u;
				if (prc == kIOReturnSuccess) {
					(void)IOQcomQmiTlvReader(resp, plen).readResult(&pres, &perr);
				}
				SWEET_LOG_INFO(
				    "SWEET BB: planID=B2 phase=uim-prov tag=%s slot=%u aid=%u rc=%d res=%u err=%u\n",
				    tag, (unsigned)(cs.usimSlot + 1u), (unsigned)cs.usimAidLen,
				    prc, (unsigned)pres, (unsigned)perr);
				/* Re-read card status after provisioning activation. */
				rlen = 0u;
				if (uimCli.sendRequestSync(uimNode, uimPort, kIOQcomUimGetCardStatus,
				        NULL, 0u, resp, kRespCap, &rlen, 3000u) == kIOReturnSuccess) {
					(void)ioQcomBbDecodeUimCardStatus(resp, rlen, &cs);
				}
			}
		}

		SWEET_LOG_INFO(
		    "SWEET BB: planID=B0 phase=uim-status tag=%s sl-rc=%d pslots=%u pcard=%u/%u pst=%u/%u cs-rc=%d slots=%u cst=%u/%u cerr=%u/%u pres=%#x pgw=%#x app=%u/%u\n",
		    tag, slRc, (unsigned)sl.physicalSlots, (unsigned)sl.cardState[0], (unsigned)sl.cardState[1],
		    (unsigned)sl.physState[0], (unsigned)sl.logicalSlot[0],
		    csRc, (unsigned)cs.slotCount, (unsigned)cs.cardState[0], (unsigned)cs.cardState[1],
		    (unsigned)cs.cardError[0], (unsigned)cs.cardError[1],
		    (unsigned)cs.presentMask, (unsigned)cs.primaryGw,
		    (unsigned)cs.usimAppType, (unsigned)cs.usimAppState);

		/* Note: UIM_GET_SLOT_STATUS physical_card_status uses 1=ABSENT, 2=PRESENT! */
		bool cardPresent = ((cs.presentMask & 0x0fu) != 0u) || (sl.cardState[0] == 2u) || (sl.cardState[1] == 2u);
		simPresent = cardPresent;
		if (orc == kIOReturnSuccess && cardPresent) {
			/* EF_ICCID (0x2FE2) via MF 3F00, fallback to slot-status ICCID. */
			char iccid[24] = "";
			uint8_t iccidReadOrder[kIOQcomBbIccidBytes] = {};
			uint8_t imsiReadOrder[kIOQcomBbImsiBytes] = {};
			bool hasIccidRo = false, hasImsiRo = false;
			uint16_t iccErr = 0u;
			IOReturn iccRc = kIOReturnNotFound;
			static const uint8_t kMfPath[2] = { 0x00u, 0x3fu };
			uint8_t reqBuf[48];
			uint8_t iccSession = (cs.primaryGw != 0xffffu) ? 0u : 6u; /* 0=PRIMARY_GW, 6=CARD_ON_SLOT_1 */
			uint32_t reqLen = ioQcomBbBuildUimReadTransparentReq(
			    iccSession, NULL, 0u, 0x2fe2u, kMfPath, 2u, reqBuf, sizeof(reqBuf));
			if (reqLen > 0u) {
				rlen = 0u;
				iccRc = uimCli.sendRequestSync(uimNode, uimPort, kIOQcomUimReadTransparent,
				    reqBuf, reqLen, resp, kRespCap, &rlen, 3000u);
				uint8_t ef[16];
				uint32_t efLen = 0u;
				if (iccRc == kIOReturnSuccess &&
				    ioQcomBbDecodeUimReadContent(resp, rlen, ef, sizeof(ef), &efLen, &iccErr)) {
					(void)ioQcomBbDecodeIccidBcd(ef, efLen, iccid, sizeof(iccid));
					hasIccidRo = ioQcomBbIccidFromEf(ef, efLen, iccidReadOrder);
				}
			}
			if (!iccid[0] && sl.iccidRawLen > 0u) {
				(void)ioQcomBbDecodeIccidBcd(sl.iccidRaw, sl.iccidRawLen, iccid, sizeof(iccid));
				if (!hasIccidRo) hasIccidRo = ioQcomBbIccidFromEf(sl.iccidRaw, sl.iccidRawLen, iccidReadOrder);
			}

			/* EF_IMSI (0x6F07) via ADF 3F00/7FFF. */
			char imsi[20] = "", mccmnc[8] = "-";
			uint16_t imsiErr = 0u;
			IOReturn imsiRc = kIOReturnNotFound;
			static const uint8_t kAdfPath[4] = { 0x00u, 0x3fu, 0xffu, 0x7fu };
			uint8_t imsiSess = (cs.primaryGw != 0xffffu) ? 0u : 4u; /* 0=PRIMARY_GW, 4=NONPROV_SLOT_1 */
			const uint8_t *aidPtr = (imsiSess == 4u && cs.usimAidLen > 0u) ? cs.usimAid : NULL;
			uint8_t aidLen = (aidPtr) ? cs.usimAidLen : 0u;
			reqLen = ioQcomBbBuildUimReadTransparentReq(
			    imsiSess, aidPtr, aidLen, 0x6f07u, kAdfPath, 4u, reqBuf, sizeof(reqBuf));
			if (reqLen > 0u) {
				rlen = 0u;
				imsiRc = uimCli.sendRequestSync(uimNode, uimPort, kIOQcomUimReadTransparent,
				    reqBuf, reqLen, resp, kRespCap, &rlen, 3000u);
				uint8_t ef[16];
				uint32_t efLen = 0u;
				if (imsiRc == kIOReturnSuccess &&
				    ioQcomBbDecodeUimReadContent(resp, rlen, ef, sizeof(ef), &efLen, &imsiErr)) {
					(void)ioQcomBbDecodeImsiBcd(ef, efLen, imsi, sizeof(imsi), mccmnc, sizeof(mccmnc));
					hasImsiRo = ioQcomBbImsiFromEf(ef, efLen, imsiReadOrder);
				}
			}
			if (hasIccidRo || hasImsiRo) {
				if (IOQcomBaseband *bb = IOQcomBaseband::copyController()) {
					bb->seedSimIdentity(iccidReadOrder, hasIccidRo, imsiReadOrder, hasImsiRo);
					bb->release();
				}
			}
			char mIccid[16], mImsi[16];
			ioQcomBbMaskId(iccid, mIccid, sizeof(mIccid));
			ioQcomBbMaskId(imsi, mImsi, sizeof(mImsi));
			SWEET_LOG_INFO(
			    "SWEET BB: planID=B0 phase=uim-sim icc-rc=%d/%u iccid=%s(len=%u) imsi-rc=%d/%u mccmnc=%s imsi=%s\n",
			    iccRc, (unsigned)iccErr, mIccid, (unsigned)strlen(iccid),
			    imsiRc, (unsigned)imsiErr, mccmnc, mImsi);
		}
		uimCli.close();
	} else {
		SWEET_LOG_WARN("SWEET BB: planID=B0 phase=uim-status detail=svc-not-found\n");
	}

	/* 3) PDC (34:1) GET_SELECTED_CONFIG + LIST_CONFIGS: diagnostic-only (skip in fastControlBoot to avoid 2-5s wait per boot/SSR). */
	uint32_t pdcNode = 0u, pdcPort = 0u;
	if (!modemTimedOut && !fastControlBoot &&
	    qrtr->findService(kIOQcomBbSvcPdc, 0u, 0u, &pdcNode, &pdcPort, NULL) == kIOReturnSuccess) {
		IOQcomQmiClient pdcCli;
		if (pdcCli.open(qrtr, onInd, &waiter) == kIOReturnSuccess) {
			auto waitInd = [&](uint16_t msgId, uint32_t timeoutMs, uint32_t *lenOut) -> bool {
				*lenOut = 0u;
				AbsoluteTime dl;
				clock_interval_to_deadline(timeoutMs, kMillisecondScale, &dl);
				IOLockLock(indLock);
				while (!waiter.got) {
					int wr = IOLockSleepDeadline(indLock, &waiter, dl, THREAD_UNINT);
					if (wr == THREAD_TIMED_OUT) break;
				}
				bool ok = waiter.got && waiter.wantMsg == msgId;
				if (ok) *lenOut = waiter.len;
				waiter.wantMsg = 0u;
				waiter.got = false;
				IOLockUnlock(indLock);
				return ok;
			};

			/* SW selected config (sub 0) */
			uint8_t reqBuf[32];
			uint32_t reqLen = ioQcomBbBuildPdcGetSelectedReq(
			    kIOQcomPdcConfigTypeSw, 1u, 0u, reqBuf, sizeof(reqBuf));
			IOLockLock(indLock);
			waiter.wantMsg = kIOQcomPdcGetSelected;
			waiter.got = false;
			waiter.len = 0u;
			IOLockUnlock(indLock);
			uint32_t rlen = 0u;
			IOReturn selRc = pdcCli.sendRequestSync(pdcNode, pdcPort, kIOQcomPdcGetSelected,
			    reqBuf, reqLen, resp, kRespCap, &rlen, 3000u);
			uint16_t selRespRes = 1u, selRespErr = 0u;
			if (selRc == kIOReturnSuccess) (void)IOQcomQmiTlvReader(resp, rlen).readResult(&selRespRes, &selRespErr);
			IOQcomBbPdcSelected pdcSel;
			memset(&pdcSel, 0, sizeof(pdcSel));
			uint32_t indLen = 0u;
			bool gotSelInd = (selRc == kIOReturnSuccess && selRespRes == 0u) && waitInd(kIOQcomPdcGetSelected, 2000u, &indLen);
			if (gotSelInd) (void)ioQcomBbDecodePdcSelectedInd(indBuf, indLen, &pdcSel);

			/* List resident SW configs */
			reqLen = ioQcomBbBuildPdcListReq(2u, 16u, kIOQcomPdcConfigTypeSw, reqBuf, sizeof(reqBuf));
			IOLockLock(indLock);
			waiter.wantMsg = kIOQcomPdcListConfigs;
			waiter.got = false;
			waiter.len = 0u;
			IOLockUnlock(indLock);
			rlen = 0u;
			IOReturn lstRc = pdcCli.sendRequestSync(pdcNode, pdcPort, kIOQcomPdcListConfigs,
			    reqBuf, reqLen, resp, kRespCap, &rlen, 3000u);
			uint16_t lstRespRes = 1u, lstRespErr = 0u;
			if (lstRc == kIOReturnSuccess) (void)IOQcomQmiTlvReader(resp, rlen).readResult(&lstRespRes, &lstRespErr);
			IOQcomBbPdcList pdcLst;
			memset(&pdcLst, 0, sizeof(pdcLst));
			indLen = 0u;
			bool gotLstInd = (lstRc == kIOReturnSuccess && lstRespRes == 0u) && waitInd(kIOQcomPdcListConfigs, 2000u, &indLen);
			if (gotLstInd) (void)ioQcomBbDecodePdcListInd(indBuf, indLen, &pdcLst);

			pdcCli.close();
			char actHex[20], pendHex[20], firstHex[20];
			ioQcomBbFormatHex(pdcSel.activeId, (pdcSel.activeLen > 8u) ? 8u : pdcSel.activeLen, actHex, sizeof(actHex));
			ioQcomBbFormatHex(pdcSel.pendingId, (pdcSel.pendingLen > 8u) ? 8u : pdcSel.pendingLen, pendHex, sizeof(pendHex));
			ioQcomBbFormatHex(pdcLst.firstId, (pdcLst.firstLen > 8u) ? 8u : pdcLst.firstLen, firstHex, sizeof(firstHex));
			SWEET_LOG_INFO(
			    "SWEET BB: planID=B0 phase=pdc-sw tag=%s sel=%d/%u ind=%u/%u act=%u(%s) pend=%u(%s) list=%d/%u ind=%u cnt=%u first=%s\n",
			    tag, selRc, (unsigned)selRespErr, gotSelInd ? 1u : 0u, (unsigned)pdcSel.indErr,
			    pdcSel.hasActive ? 1u : 0u, actHex[0] ? actHex : "-",
			    pdcSel.hasPending ? 1u : 0u, pendHex[0] ? pendHex : "-",
			    lstRc, (unsigned)lstRespErr,
			    gotLstInd ? 1u : 0u, (unsigned)pdcLst.count, firstHex[0] ? firstHex : "-");
		}
	}

	/* 4) NAS (3:1): set PS_ONLY+DATA_CENTRIC in B2+; full GET_SERVING_SYSTEM dump only in B0. */
	uint32_t nasNode = 0u, nasPort = 0u;
	if (!modemTimedOut &&
	    qrtr->findService(kIOQcomBbSvcNas, 0u, 0u, &nasNode, &nasPort, NULL) == kIOReturnSuccess) {
		IOQcomQmiClient nasCli;
		IOReturn orc = nasCli.open(qrtr);
		IOQcomBbNasServing nas;
		memset(&nas, 0, sizeof(nas));
		uint32_t rlen = 0u;
		IOReturn nrc = kIOReturnSuccess;
		if (!fastControlBoot) {
			nrc = (orc == kIOReturnSuccess)
			    ? nasCli.sendRequestSync(nasNode, nasPort, kIOQcomNasGetServingSystem,
			          NULL, 0u, resp, kRespCap, &rlen, 2000u)
			    : orc;
			if (nrc == kIOReturnSuccess) (void)ioQcomBbDecodeNasServingSystem(resp, rlen, &nas);
		}
		/* B2: Before CommCenter brings radio ONLINE (opmode 1->0), set power-cycle-only
		 * PS_ONLY (TLV 0x18=1) + DATA_CENTRIC (TLV 0x21=2, fallback 0x20=2) so LTE-only
		 * networks (e.g. China Telecom 460-11 without CSFB/IMS) perform EPS-only attach
		 * instead of receiving EMM #18 (CS domain not available) and detaching. */
		if (orc == kIOReturnSuccess && fBbMode >= kIOQcomBbModeControl && strcmp(tag, "boot") == 0) {
			uint8_t pReq[48];
			uint16_t pres = 0xffffu, perr = 0xffffu;
			uint8_t usedTag = 0x21u;
			IOReturn prc = kIOReturnError;
			for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
				usedTag = (attempt == 0u) ? 0x21u : 0x20u;
				IOQcomQmiTlvWriter pw(pReq, sizeof(pReq));
				(void)pw.putU8(0x17u, 0x00u);    /* power-cycle only, zero EFS writes */
				(void)pw.putU32(0x18u, 1u);      /* PS_ONLY */
				(void)pw.putU32(usedTag, 2u);    /* DATA_CENTRIC */
				uint32_t plen = 0u;
				prc = nasCli.sendRequestSync(nasNode, nasPort, 0x0033u,
				    pw.data(), pw.length(), resp, kRespCap, &plen, 1500u);
				pres = 0xffffu; perr = 0xffffu;
				if (prc == kIOReturnSuccess) (void)IOQcomQmiTlvReader(resp, plen).readResult(&pres, &perr);
				if (prc == kIOReturnSuccess && pres == 0u && perr == 0u) break;
				if (prc == kIOReturnTimeout) break;
			}
			SWEET_LOG_INFO("SWEET BB: planID=B2 phase=nas-data-centric tag=%s tlv=%#x rc=%d res=%u err=%u\n",
			    tag, (unsigned)usedTag, prc, (unsigned)pres, (unsigned)perr);
		}
		nasCli.close();
		if (!fastControlBoot) {
			SWEET_LOG_INFO(
			    "SWEET BB: planID=B0 phase=nas-serving tag=%s rc=%d ok=%u err=%u reg=%u cs=%u ps=%u rif=%u\n",
			    tag, nrc, nas.ok ? 1u : 0u, (unsigned)nas.qmiErr,
			    (unsigned)nas.regState, (unsigned)nas.csAttach,
			    (unsigned)nas.psAttach, (unsigned)nas.radioIf);
		}
	}

	/* 5) On post-mcfg/post-lpm: read-only TLMM UIM1/UIM2/SD-CD pin dump; on post-mcfg issue LPM + UIM_POWER_UP and schedule t+2s verify. */
	if (strcmp(tag, "post-mcfg") == 0 || strcmp(tag, "post-lpm") == 0) {
		TLMMGPIOController *tlmm = TLMMGPIOController::copyController();
		if (tlmm) {
			struct tlmm_pin_config c1[5], c2[4], c48;
			memset(c1, 0, sizeof(c1));
			memset(c2, 0, sizeof(c2));
			memset(&c48, 0, sizeof(c48));
			for (uint32_t i = 0u; i < 5u; ++i) (void)tlmm->getPinConfig(109u + i, &c1[i]);
			for (uint32_t i = 0u; i < 4u; ++i) (void)tlmm->getPinConfig(105u + i, &c2[i]);
			(void)tlmm->getPinConfig(48u, &c48);
			SWEET_LOG_INFO(
			    "SWEET BB: planID=B0 phase=uim1-pins tag=%s g109=%#x/%#x g110=%#x/%#x g111=%#x/%#x g112=%#x/%#x g113=%#x/%#x\n",
			    tag, c1[0].cfg, c1[0].io, c1[1].cfg, c1[1].io, c1[2].cfg, c1[2].io,
			    c1[3].cfg, c1[3].io, c1[4].cfg, c1[4].io);
			SWEET_LOG_INFO(
			    "SWEET BB: planID=B0 phase=uim2-pins tag=%s g105=%#x/%#x g106=%#x/%#x g107=%#x/%#x g108=%#x/%#x g48=%#x/%#x\n",
			    tag, c2[0].cfg, c2[0].io, c2[1].cfg, c2[1].io, c2[2].cfg, c2[2].io,
			    c2[3].cfg, c2[3].io, c48.cfg, c48.io);
			tlmm->release();
		}
		/* Read-only SPMI observer check of PM8150L LDO4 (VSIM1: SID=5, periph=0x43). */
		uint8_t vtype = 0u, vsub = 0u, vst = 0u, ven = 0u, vlb = 0u, vub = 0u;
		int r0 = sweet_spmi_read(5u, 0x4304u, &vtype);
		int r1 = sweet_spmi_read(5u, 0x4305u, &vsub);
		int r2 = sweet_spmi_read(5u, 0x4308u, &vst);
		int r3 = sweet_spmi_read(5u, 0x4346u, &ven);
		int r4 = sweet_spmi_read(5u, 0x4340u, &vlb);
		int r5 = sweet_spmi_read(5u, 0x4341u, &vub);
		uint32_t vmv = (uint32_t)vlb | ((uint32_t)vub << 8);
		SWEET_LOG_INFO(
		    "SWEET BB: planID=B0 phase=vsim1-spmi tag=%s rc=%d/%d/%d/%d/%d/%d type=%#x/%#x en=%#x st=%#x mv=%u\n",
		    tag, r0, r1, r2, r3, r4, r5, (unsigned)vtype, (unsigned)vsub,
		    (unsigned)ven, (unsigned)vst, vmv);
	}
	if (strcmp(tag, "post-mcfg") == 0 && dmsRc == kIOReturnTimeout) {
		dumpCrashReason(kIOQcomPilSubsysModem);
	}
	if (strcmp(tag, "post-mcfg") == 0 && dmsRc == kIOReturnSuccess && !simPresent) {
		/* Test DMS_SET_OPERATING_MODE(1 = LOW_POWER / Airplane Mode: ZERO RF!) + UIM_POWER_UP(slot 1). */
		{
			IOQcomQmiClient dmsCli;
			if (dmsCli.open(qrtr) == kIOReturnSuccess) {
				uint8_t reqBuf[16];
				IOQcomQmiTlvWriter dw(reqBuf, sizeof(reqBuf));
				(void)dw.putU8(0x01u, 1u); /* 1 = LOW_POWER (RF OFF) */
				uint32_t rlen = 0u;
				IOReturn lrc = dmsCli.sendRequestSync(dmsNode, dmsPort, 0x002eu,
				    dw.data(), dw.length(), resp, kRespCap, &rlen, 3000u);
				uint16_t lres = 1u, lerr = 0u;
				if (lrc == kIOReturnSuccess) (void)IOQcomQmiTlvReader(resp, rlen).readResult(&lres, &lerr);
				dmsCli.close();
				SWEET_LOG_INFO(
				    "SWEET BB: planID=B0 phase=dms-lpm rc=%d res=%u err=%u\n",
				    lrc, (unsigned)lres, (unsigned)lerr);
			}
		}

		if (uimPort != 0u) {
			IOQcomQmiClient uimCli;
			if (uimCli.open(qrtr) == kIOReturnSuccess) {
				uint8_t reqBuf[16];
				uint32_t rlen = 0u;
				/* UIM_POWER_DOWN (0x0030, slot=1) then UIM_POWER_UP (0x0031, slot=1, ignore_hot_swap_switch=1). */
				IOQcomQmiTlvWriter pdw(reqBuf, sizeof(reqBuf));
				(void)pdw.putU8(0x01u, 1u);
				IOReturn drc = uimCli.sendRequestSync(uimNode, uimPort, 0x0030u /* UIM_POWER_DOWN */,
				    pdw.data(), pdw.length(), resp, kRespCap, &rlen, 3000u);
				uint16_t dres = 1u, derr = 0u;
				if (drc == kIOReturnSuccess) (void)IOQcomQmiTlvReader(resp, rlen).readResult(&dres, &derr);

				IOQcomQmiTlvWriter uw(reqBuf, sizeof(reqBuf));
				(void)uw.putU8(0x01u, 1u);  /* slot 1 */
				(void)uw.putU8(0x10u, 1u);  /* ignore_hot_swap_switch = 1 */
				rlen = 0u;
				IOReturn prc = uimCli.sendRequestSync(uimNode, uimPort, 0x0031u /* UIM_POWER_UP */,
				    uw.data(), uw.length(), resp, kRespCap, &rlen, 3000u);
				uint16_t pres = 1u, perr = 0u;
				if (prc == kIOReturnSuccess) (void)IOQcomQmiTlvReader(resp, rlen).readResult(&pres, &perr);
				SWEET_LOG_INFO(
				    "SWEET BB: planID=B0 phase=uim-pwr-up down=%d/%u/%u up=%d/%u/%u ign-hs=1\n",
				    drc, (unsigned)dres, (unsigned)derr, prc, (unsigned)pres, (unsigned)perr);
				uimCli.close();
			}
		}
		if (fBbProbeCall && !fStopping) {
			fBbProbeStep = 1u;
			uint64_t dl = 0ULL;
			clock_interval_to_deadline(2500u, kMillisecondScale, &dl);
			thread_call_enter_delayed(fBbProbeCall, dl);
		}
	}
	if (strcmp(tag, "post-lpm") == 0 && uimPort != 0u) {
		IOQcomQmiClient uimCli;
		if (uimCli.open(qrtr) == kIOReturnSuccess) {
			uint8_t reqBuf[16];
			IOQcomQmiTlvWriter aw(reqBuf, sizeof(reqBuf));
			(void)aw.putU8(0x01u, 1u); /* slot 1 */
			uint32_t rlen = 0u;
			uint16_t atrMsg = 0x0041u; /* UIM_GET_ATR */
			IOReturn arc = uimCli.sendRequestSync(uimNode, uimPort, atrMsg,
			    aw.data(), aw.length(), resp, kRespCap, &rlen, 3000u);
			uint16_t ares = 1u, aerr = 0u;
			if (arc == kIOReturnSuccess) (void)IOQcomQmiTlvReader(resp, rlen).readResult(&ares, &aerr);
			char atrHex[48] = "-";
			uint32_t atrLen = 0u;
			if (arc == kIOReturnSuccess && ares == 0u) {
				const uint8_t *av = NULL;
				uint16_t avl = 0u;
				if (IOQcomQmiTlvReader(resp, rlen).find(0x10u, &av, &avl) && av && avl >= 1u) {
					atrLen = av[0];
					uint32_t cp = (atrLen <= (uint32_t)(avl - 1u)) ? atrLen : (uint32_t)(avl - 1u);
					if (cp > 20u) cp = 20u;
					ioQcomBbFormatHex(av + 1u, cp, atrHex, sizeof(atrHex));
				}
			}
			/* Also query UIM_GET_CONFIGURATION (0x003a, mask=0x3f). */
			IOQcomQmiTlvWriter cw(reqBuf, sizeof(reqBuf));
			(void)cw.putU32(0x10u, 0x3fu);
			uint32_t clen = 0u;
			IOReturn crc = uimCli.sendRequestSync(uimNode, uimPort, 0x003au,
			    cw.data(), cw.length(), resp, kRespCap, &clen, 3000u);
			uint16_t cres = 1u, cerr = 0u;
			char cfgTlvs[64] = "-";
			if (crc == kIOReturnSuccess) {
				(void)IOQcomQmiTlvReader(resp, clen).readResult(&cres, &cerr);
				uint32_t off = 0u, pos = 0u;
				cfgTlvs[0] = '\0';
				while (off + 3u <= clen && pos + 10u < sizeof(cfgTlvs)) {
					uint8_t tt = resp[off];
					uint16_t tl = (uint16_t)((uint16_t)resp[off + 1u] | ((uint16_t)resp[off + 2u] << 8));
					if (off + 3u + tl > clen) break;
					char valHex[12] = "";
					if (tt != 0x02u && tl > 0u) {
						uint32_t cp = (tl <= 4u) ? tl : 4u;
						ioQcomBbFormatHex(resp + off + 3u, cp, valHex, sizeof(valHex));
					}
					int n = (valHex[0] != '\0')
					    ? snprintf(cfgTlvs + pos, sizeof(cfgTlvs) - pos, "%s%02x=%s",
					          pos ? "," : "", (unsigned)tt, valHex)
					    : snprintf(cfgTlvs + pos, sizeof(cfgTlvs) - pos, "%s%02x:%u",
					          pos ? "," : "", (unsigned)tt, (unsigned)tl);
					if (n > 0) pos += (uint32_t)n;
					off += 3u + tl;
				}
				if (!cfgTlvs[0]) strlcpy(cfgTlvs, "-", sizeof(cfgTlvs));
			}
			SWEET_LOG_INFO(
			    "SWEET BB: planID=B0 phase=uim-atr rc=%d/%u/%u len=%u hex=%s cfg=%d/%u/%u tlvs=%s\n",
			    arc, (unsigned)ares, (unsigned)aerr, atrLen, atrHex,
			    crc, (unsigned)cres, (unsigned)cerr, cfgTlvs);
			uimCli.close();
		}
	}

	IOFreeData(resp, kRespCap);
	IOFreeData(indBuf, kRespCap);
	IOLockFree(indLock);
	qrtr->release();
	return kIOReturnSuccess;
#else
	(void)dmsNode; (void)dmsPort; (void)tag;
	return kIOReturnSuccess;
#endif
}

void
IOQcomPIL::bbProbeDelayedTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomPIL *self = (IOQcomPIL *)p0;
	if (!self || self->fStopping) return;
	const char *tag = (self->fBbProbeStep == 0u) ? "post-mcfg" : "post-lpm";
	(void)self->probeModemBasebandB0(self->fBbDmsNode, self->fBbDmsPort, tag);
}

void
IOQcomPIL::requestPostOnlineBandClamp(uint32_t delayMs)
{
#if !defined(SWEET_PIL_HOST_TEST)
	if (fStopping || !fBandClampCall) return;
	if (fBbMode < kIOQcomBbModeControl) return;
	if (delayMs > 0u) {
		uint64_t deadline = 0ULL;
		clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
		thread_call_enter_delayed(fBandClampCall, deadline);
	} else {
		thread_call_enter(fBandClampCall);
	}
#else
	(void)delayMs;
#endif
}

void
IOQcomPIL::bandClampTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomPIL *self = (IOQcomPIL *)p0;
	if (!self || self->fStopping) return;
	self->applyCalibratedLteBandClamp("post-reg");
}

void
IOQcomPIL::applyCalibratedLteBandClamp(const char *tag)
{
#if !defined(SWEET_PIL_HOST_TEST)
	if (!tag) tag = "post-reg";
	IOQcomBbBoardPolicy pol;
	ioQcomBbPolicyInitDefault(&pol);
	if (IOQcomBaseband *bb = IOQcomBaseband::copyController()) {
		bb->copyBoardPolicy(&pol);
		bb->release();
	}
	if ((pol.quirkFlags & kIOQcomBbQuirkLteBandClamp) == 0u) return;

	IOQcomQRTR *qrtr = IOQcomQRTR::copyController();
	if (!qrtr) return;
	uint32_t nasNode = 0u, nasPort = 0u;
	if (qrtr->findService(kIOQcomBbSvcNas, 0u, 0u, &nasNode, &nasPort, NULL) == kIOReturnSuccess) {
		IOQcomQmiClient nasCli;
		if (nasCli.open(qrtr) == kIOReturnSuccess) {
			uint8_t bReq[64];
			uint8_t resp[128];
			uint8_t ext[32];
			ioQcomBbPolicyFillBandExt32(&pol, ext);
			IOQcomQmiTlvWriter bw(bReq, sizeof(bReq));
			(void)bw.putU8(0x17u, 0x00u); /* change_duration=0: power-cycle only, zero EFS writes */
			(void)bw.putU32(0x18u, pol.srvDomainPref);
			(void)bw.putU32(0x21u, pol.usageSetting);
			(void)bw.putBytes(0x24u, ext, 32u);
			uint32_t blen = 0u;
			IOReturn brc = nasCli.sendRequestSync(nasNode, nasPort, 0x0033u,
			    bw.data(), bw.length(), resp, sizeof(resp), &blen, 2000u);
			uint16_t bres = 0xffffu, berr = 0xffffu;
			if (brc == kIOReturnSuccess) (void)IOQcomQmiTlvReader(resp, blen).readResult(&bres, &berr);
			nasCli.close();
			SWEET_LOG_INFO("SWEET BB: planID=B2 phase=lte-band-clamp tag=%s rc=%d res=%u err=%u\n",
			    tag, brc, (unsigned)bres, (unsigned)berr);
		}
	}
	qrtr->release();
#else
	(void)tag;
#endif
}

void
IOQcomPIL::modemSmp2pTrampoline(void *ctx, uint32_t edgeIdx, const char *entryName,
    uint32_t oldVal, uint32_t newVal)
{
	IOQcomPIL *self = (IOQcomPIL *)ctx;
	if (!self) return;
	self->handleModemSmp2p(edgeIdx, entryName, oldVal, newVal);
}

void
IOQcomPIL::handleModemSmp2p(uint32_t edgeIdx, const char *entryName,
    uint32_t oldVal, uint32_t newVal)
{
	if (edgeIdx != kIOQcomSmp2pEdgeMpss || !entryName) return;
	if (strcmp(entryName, "slave-kernel") != 0) return;
	if ((newVal & kIOQcomSmp2pInFatal) == 0u || (oldVal & kIOQcomSmp2pInFatal) != 0u) return;
	if (!fLock || !fModemSsrCall || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	uint64_t nowNs = 1ULL;
#if !defined(SWEET_PIL_HOST_TEST)
	absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
	if (nowNs == 0ULL) nowNs = 1ULL;
#endif
	bool shouldSsr = false;
	bool rateLimited = false;
	uint32_t ssrNum = 0u;
	uint32_t winCnt = 0u;
	IOLockLock(fLock);
	if (!fStopping && fStates[kIOQcomPilSubsysModem].booted && !fModemSsrInFlight) {
		if (ioQcomPilAllowSsrWindow(fModemSsrWindowNs, kIOQcomPilSsrWindowMax,
		    nowNs, kIOQcomPilSsrWindowNs, &winCnt)) {
			fModemSsrInFlight = true;
			fModemSsrCount++;
			ssrNum = fModemSsrCount;
			shouldSsr = true;
		} else {
			rateLimited = true;
		}
	}
	IOLockUnlock(fLock);

	if (shouldSsr) {
		SWEET_LOG_WARN(
		    "SWEET PIL: planID=B1 phase=modem-ssr-trigger count=%u win=%u/%u old=%#x new=%#x\n",
		    ssrNum, winCnt, kIOQcomPilSsrWindowMax, oldVal, newVal);
		thread_call_enter(fModemSsrCall);
	} else if (rateLimited) {
		SWEET_LOG_ERROR(
		    "SWEET PIL: planID=B1 phase=modem-ssr-throttled count=%u win=%u/%u old=%#x new=%#x\n",
		    fModemSsrCount, winCnt, kIOQcomPilSsrWindowMax, oldVal, newVal);
	}
}

void
IOQcomPIL::modemSsrTrampoline(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p1;
	IOQcomPIL *self = (IOQcomPIL *)p0;
	if (!self || __atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE)) return;
	self->runModemSsrWork();
}

void
IOQcomPIL::adspGlinkSsrRxTrampoline(void *ctx, uint32_t edgeIdx,
    const char *channelName, const void *data, uint32_t len)
{
	(void)edgeIdx; (void)channelName;
	IOQcomPIL *self = (IOQcomPIL *)ctx;
	if (!self || !data || len < 12u || !self->fSysmonIndLock) return;
#if !defined(SWEET_PIL_HOST_TEST)
	const uint8_t *b = (const uint8_t *)data;
	uint32_t ver  = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
	uint32_t resp = (uint32_t)b[4] | ((uint32_t)b[5] << 8) | ((uint32_t)b[6] << 16) | ((uint32_t)b[7] << 24);
	uint32_t seq  = (uint32_t)b[8] | ((uint32_t)b[9] << 8) | ((uint32_t)b[10] << 16) | ((uint32_t)b[11] << 24);
	if (ver == 0u && resp == 1u /* GLINK_SSR_CLEANUP_DONE */) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(self->fSysmonIndLock);
		self->fGlinkSsrAckSeq = seq;
		thread_wakeup((event_t)&self->fSysmonIndWaitChan);
		IOSimpleLockUnlockEnableInterrupt(self->fSysmonIndLock, saved);
	}
#else
	(void)len;
#endif
}

void
IOQcomPIL::adspSysmonIndTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
    uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen)
{
	(void)srcNode; (void)srcPort; (void)tlvData; (void)tlvLen;
	IOQcomPIL *self = (IOQcomPIL *)ctx;
	if (!self || msgId != 0x0023u || !self->fSysmonIndLock) return;
#if !defined(SWEET_PIL_HOST_TEST)
	IOInterruptState saved = IOSimpleLockLockDisableInterrupt(self->fSysmonIndLock);
	self->fSysmonIndSeq++;
	thread_wakeup((event_t)&self->fSysmonIndWaitChan);
	IOSimpleLockUnlockEnableInterrupt(self->fSysmonIndLock, saved);
#endif
}

void
IOQcomPIL::runModemSsrWork(void)
{
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
	uint32_t ssrNum = fModemSsrCount;
	SWEET_LOG_INFO("SWEET PIL: planID=B1 phase=modem-ssr-start count=%u\n", ssrNum);

	dumpCrashReason(kIOQcomPilSubsysModem);

	if (fBbProbeCall) {
		thread_call_cancel_wait(fBbProbeCall);
	}
	if (fBandClampCall) {
		thread_call_cancel_wait(fBandClampCall);
	}

	/* Notify ADSP (QMI SSCTL 0x2b:0x0023 on node 5) using ONE persistent QMI client
	 * (ADSP qmi_ssctl_ser_v02 only allows 1 client connection!) and wait event-driven
	 * for SUBSYS_EVENT_READY_IND_V02 (0x0023) before proceeding. */
	auto sendAdspSysmon = [&](uint32_t evVal, const char *evName) {
#if !defined(SWEET_PIL_HOST_TEST)
		IOQcomQRTR *qrtr = IOQcomQRTR::copyController();
		if (!qrtr) return;
		uint32_t adspNode = 0u, adspPort = 0u;
		IOReturn frc = qrtr->findService(43u, 0x1402u, 0xffffu, &adspNode, &adspPort, NULL);
		if (frc == kIOReturnSuccess && adspNode != 0u) {
			IOQcomQmiClient *cli = fAdspSysmonCli;
			if (!cli) {
				cli = IONew(IOQcomQmiClient, 1u);
				if (cli) {
					new (cli) IOQcomQmiClient();
					if (cli->open(qrtr, &IOQcomPIL::adspSysmonIndTrampoline, this) == kIOReturnSuccess) {
						fAdspSysmonCli = cli;
					} else {
						cli->~IOQcomQmiClient();
						IODelete(cli, IOQcomQmiClient, 1u);
						cli = NULL;
					}
				}
			}
			if (cli) {
				uint32_t seqBefore = 0u;
				if (fSysmonIndLock) {
					IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fSysmonIndLock);
					seqBefore = fSysmonIndSeq;
					IOSimpleLockUnlockEnableInterrupt(fSysmonIndLock, saved);
				}
				uint8_t reqBuf[40], respBuf[32];
				IOQcomQmiTlvWriter w(reqBuf, sizeof(reqBuf));
				uint8_t nameTlv[6] = { 5u, 'm', 'o', 'd', 'e', 'm' };
				(void)w.putBytes(0x01u, nameTlv, 6u);
				(void)w.putU32(0x02u, evVal);
				(void)w.putU32(0x10u, 0u); /* SSCTL_SSR_EVENT_FORCED */
				uint32_t rlen = 0u;
				IOReturn qrc = cli->sendRequestSync(adspNode, adspPort, 0x0023u,
				    w.data(), w.length(), respBuf, sizeof(respBuf), &rlen, 1000u);
				uint16_t res = 1u, err = 0u;
				if (qrc == kIOReturnSuccess) (void)IOQcomQmiTlvReader(respBuf, rlen).readResult(&res, &err);
				bool gotInd = false;
				if (qrc == kIOReturnSuccess && res == 0u && fSysmonIndLock) {
					uint64_t waitAbs = 0ULL;
					clock_interval_to_absolutetime_interval(500u, kMillisecondScale, &waitAbs);
					uint64_t deadline = mach_absolute_time() + waitAbs;
					for (;;) {
						IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fSysmonIndLock);
						if (fSysmonIndSeq != seqBefore) {
							gotInd = true;
							IOSimpleLockUnlockEnableInterrupt(fSysmonIndLock, saved);
							break;
						}
						uint64_t now = mach_absolute_time();
						if (now >= deadline || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
							IOSimpleLockUnlockEnableInterrupt(fSysmonIndLock, saved);
							break;
						}
						wait_result_t wr = assert_wait_deadline_with_leeway(
						    (event_t)&fSysmonIndWaitChan, THREAD_UNINT,
						    TIMEOUT_URGENCY_SYS_CRITICAL, deadline, 0);
						IOSimpleLockUnlockEnableInterrupt(fSysmonIndLock, saved);
						if (wr == THREAD_WAITING) {
							thread_block(THREAD_CONTINUE_NULL);
						}
					}
				}
				SWEET_LOG_INFO(
				    "SWEET PIL: planID=B1 phase=sysmon-adsp ev=%s(%u) node=%u:%u rc=%d/%u/%u ind=%u\n",
				    evName, evVal, adspNode, adspPort, qrc, (unsigned)res, (unsigned)err,
				    gotInd ? 1u : 0u);
			}
		}
		qrtr->release();
#else
		(void)evVal; (void)evName;
#endif
	};

	/* Synchronize ICNSS & Baseband BEFORE pasShutdown so neither races PIL shutdown. */
#if !defined(SWEET_PIL_HOST_TEST)
	IOQcomICNSS *icnss = IOQcomICNSS::copyController();
	if (icnss) {
		icnss->onModemSsrBeforeShutdown();
	}
	IOQcomBaseband *bbCtrl = IOQcomBaseband::copyController();
	if (bbCtrl) {
		bbCtrl->onModemSsrBeforeShutdown();
	}
#endif

	sendAdspSysmon(2u /* BEFORE_SHUTDOWN */, "before-shut");

	/* MPSS already asserted ERR_FATAL: skip SMP2P force_stop (subsys-pil-tz.c:887). */
	IOReturn shutRc = shutdownSubsystem(kIOQcomPilSubsysModem, 1500u, true);
	IOLockLock(fLock);
	bool isStillBooted = fStates[kIOQcomPilSubsysModem].booted;
#if !defined(SWEET_PIL_HOST_TEST)
	IOQcomModemServices *ms = fModemServices;
	if (ms) ms->retain();
#endif
	IOLockUnlock(fLock);

#if !defined(SWEET_PIL_HOST_TEST)
	/* Reclaim orphaned TFTP transfer slots (eliminates slot-busy) while preserving RAM EFS. */
	if (ms) {
		(void)ms->onModemSsrReset(0u);
		ms->release();
	}
	if (IOQcomIPA *ipa = IOQcomIPA::copyController()) {
		ipa->notifyModemStopped(true);
		ipa->release();
	}
#endif

	sendAdspSysmon(3u /* AFTER_SHUTDOWN */, "after-shut");

#if !defined(SWEET_PIL_HOST_TEST)
	/* Send GLINK_SSR_DO_CLEANUP("mpss") on ADSP GLINK channel "glink_ssr" (glink_probe.c:127)
	 * so ADSP resets its ADSP<->MPSS GLINK SMEM edge before MPSS powers back up. */
	{
		IOQcomGLINK *glink = IOQcomGLINK::copyController();
		if (glink) {
			if (!fAdspGlinkSsrRegistered) {
				IOQcomGlinkClientOps ops = {};
				ops.ctx = this;
				ops.onRx = &IOQcomPIL::adspGlinkSsrRxTrampoline;
				if (glink->registerChannelClient(kIOQcomGlinkEdgeAdsp, "glink_ssr",
				    &ops, 2u, 64u) == kIOReturnSuccess) {
					fAdspGlinkSsrRegistered = true;
				}
			}
			IOReturn openRc = glink->openChannel(kIOQcomGlinkEdgeAdsp, "glink_ssr", 1000u);
			IOReturn txRc = kIOReturnNotReady;
			bool gotAck = false;
			if (openRc == kIOReturnSuccess) {
				struct {
					uint32_t version;
					uint32_t command;
					uint32_t seqNum;
					uint32_t nameLen;
					char     name[32];
				} msg;
				memset(&msg, 0, sizeof(msg));
				msg.version = 0u;
				msg.command = 0u; /* GLINK_SSR_DO_CLEANUP */
				msg.seqNum  = ssrNum;
				msg.nameLen = 4u;
				memcpy(msg.name, "mpss", 4u);
				txRc = glink->send(kIOQcomGlinkEdgeAdsp, "glink_ssr", &msg, (uint32_t)sizeof(msg), 1000u);
				if (txRc == kIOReturnSuccess && fSysmonIndLock) {
					uint64_t waitAbs = 0ULL;
					clock_interval_to_absolutetime_interval(1000u, kMillisecondScale, &waitAbs);
					uint64_t deadline = mach_absolute_time() + waitAbs;
					for (;;) {
						IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fSysmonIndLock);
						if (fGlinkSsrAckSeq == ssrNum) {
							gotAck = true;
							IOSimpleLockUnlockEnableInterrupt(fSysmonIndLock, saved);
							break;
						}
						uint64_t now = mach_absolute_time();
						if (now >= deadline || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
							IOSimpleLockUnlockEnableInterrupt(fSysmonIndLock, saved);
							break;
						}
						wait_result_t wr = assert_wait_deadline_with_leeway(
						    (event_t)&fSysmonIndWaitChan, THREAD_UNINT,
						    TIMEOUT_URGENCY_SYS_CRITICAL, deadline, 0);
						IOSimpleLockUnlockEnableInterrupt(fSysmonIndLock, saved);
						if (wr == THREAD_WAITING) {
							thread_block(THREAD_CONTINUE_NULL);
						}
					}
				}
			}
			SWEET_LOG_INFO(
			    "SWEET PIL: planID=B1 phase=glink-ssr-adsp target=mpss seq=%u open=%d tx=%d ack=%u\n",
			    ssrNum, openRc, txRc, gotAck ? 1u : 0u);
			glink->release();
		}
	}
#endif

	IOReturn bootRc = kIOReturnAborted;
#if !defined(SWEET_PIL_HOST_TEST)
	if (icnss) {
		icnss->onModemSsrAfterShutdown();
		icnss->release();
		icnss = NULL;
	}
	if (bbCtrl) {
		bbCtrl->onModemSsrAfterShutdown();
		bbCtrl->release();
		bbCtrl = NULL;
	}
#endif
	if (!isStillBooted && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		sendAdspSysmon(0u /* BEFORE_POWERUP */, "before-up");
		bootRc = bootSubsystem(kIOQcomPilSubsysModem, kIOQcomPilMpssReadyMs, true);
		if (bootRc == kIOReturnSuccess) {
			sendAdspSysmon(1u /* AFTER_POWERUP */, "after-up");
		}
	}

	IOLockLock(fLock);
	fModemSsrInFlight = false;
	IOLockUnlock(fLock);

	SWEET_LOG_INFO("SWEET PIL: planID=B1 phase=modem-ssr-done count=%u shut=%d boot=%d\n",
	    ssrNum, shutRc, bootRc);
}

/* ---- Core PIL Operations ---- */

IOReturn
IOQcomPIL::ensureFatMountedLocked(void)
{
	if (fFat.isMounted()) return kIOReturnSuccess;
	return fFat.mount(&IOQcomPIL::fatReadAdapter, this);
}

IOReturn
IOQcomPIL::statModemFile(const char *relPath, uint32_t *sizeOut)
{
	if (!relPath || !sizeOut || !fLock) return kIOReturnBadArgument;
	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	IOReturn rc = ensureFatMountedLocked();
	IOLockUnlock(fLock);
	if (rc != kIOReturnSuccess) return rc;
	bool isDir = false;
	rc = fFat.statFile(relPath, sizeOut, NULL, &isDir);
	if (rc != kIOReturnSuccess) return rc;
	return isDir ? kIOReturnBadArgument : kIOReturnSuccess;
}

IOReturn
IOQcomPIL::readModemFile(const char *relPath, void *dst, uint32_t dstCap, uint32_t *actualOut)
{
	if (!relPath || !dst || !fLock) return kIOReturnBadArgument;
	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	IOReturn rc = ensureFatMountedLocked();
	IOLockUnlock(fLock);
	if (rc != kIOReturnSuccess) return rc;
	return fFat.readFile(relPath, dst, dstCap, actualOut);
}

IOReturn
IOQcomPIL::readModemFileRange(const char *relPath, uint64_t offset, void *dst, uint32_t len,
    uint32_t *actualOut)
{
	if (!relPath || (!dst && len > 0u) || !fLock) return kIOReturnBadArgument;
	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	IOReturn rc = ensureFatMountedLocked();
	IOLockUnlock(fLock);
	if (rc != kIOReturnSuccess) return rc;
	return fFat.readFileRange(relPath, offset, dst, len, actualOut);
}

IOReturn
IOQcomPIL::forEachModemDirFile(const char *dirPath, IOQcomPilDirEnumFn cb, void *ctx)
{
	if (!dirPath || !cb || !fLock) return kIOReturnBadArgument;
	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		return kIOReturnNotReady;
	}
	IOReturn rc = ensureFatMountedLocked();
	IOLockUnlock(fLock);
	if (rc != kIOReturnSuccess) return rc;
	return fFat.forEachDirFile(dirPath, cb, ctx);
}

IOReturn
IOQcomPIL::dryRunSubsystem(uint32_t subsysIdx, IOQcomPilDryRunReport *reportOut)
{
	if (subsysIdx >= kIOQcomPilSubsysCount) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;

	const IOQcomPilSubsysConfig &cfg = fSubsysCfg[subsysIdx];
	IOQcomPilDryRunReport rep;
	memset(&rep, 0, sizeof(rep));

	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		rep.status = kIOReturnNotReady;
		if (reportOut) *reportOut = rep;
		return rep.status;
	}
	IOReturn rc = ensureFatMountedLocked();
	if (rc != kIOReturnSuccess) {
		fStates[subsysIdx].dryRunDone = true;
		fStates[subsysIdx].dryRunOk   = false;
		fStates[subsysIdx].lastError  = rc;
		IOLockUnlock(fLock);
		rep.status = rc;
		if (reportOut) *reportOut = rep;
		return rc;
	}

	char mdtPath[96];
	snprintf(mdtPath, sizeof(mdtPath), "%s.mdt", cfg.fwStem);
	uint32_t mdtSize = 0u;
	rc = fFat.statFile(mdtPath, &mdtSize, NULL, NULL);
	if (rc != kIOReturnSuccess || mdtSize < 52u || mdtSize > kIOQcomPilMaxMdtBytes) {
		rc = (rc == kIOReturnSuccess) ? kIOReturnBadArgument : rc;
		fStates[subsysIdx].dryRunDone = true;
		fStates[subsysIdx].dryRunOk   = false;
		fStates[subsysIdx].lastError  = rc;
		IOLockUnlock(fLock);
		rep.status = rc;
		if (reportOut) *reportOut = rep;
		return rc;
	}

	uint8_t *mdtBuf = (uint8_t *)IOMallocData(mdtSize);
	IOQcomPilElfPlan *plan = IONewZero(IOQcomPilElfPlan, 1u);
	if (!mdtBuf || !plan) {
		if (mdtBuf) IOFreeData(mdtBuf, mdtSize);
		if (plan)   IODelete(plan, IOQcomPilElfPlan, 1u);
		IOLockUnlock(fLock);
		rep.status = kIOReturnNoMemory;
		if (reportOut) *reportOut = rep;
		return rep.status;
	}

	uint32_t actual = 0u;
	rc = fFat.readFile(mdtPath, mdtBuf, mdtSize, &actual);
	if (rc == kIOReturnSuccess && actual == mdtSize) {
		rc = ioQcomPilParseAndValidateMdt(mdtBuf, mdtSize, cfg.carveBase, cfg.carveSize, plan);
	} else if (rc == kIOReturnSuccess) {
		rc = kIOReturnIOError;
	}
	IOFreeData(mdtBuf, mdtSize);

	bool allFilesOk = (rc == kIOReturnSuccess);
	uint32_t filesChecked = 0u;
	if (rc == kIOReturnSuccess) {
		for (uint32_t i = 0u; i < plan->loadSegCount; ++i) {
			const IOQcomPilElfSeg &seg = plan->segs[i];
			if (seg.filesz == 0ULL) continue;
			if (plan->isSplit) {
				char segPath[96];
				snprintf(segPath, sizeof(segPath), "%s.b%02u", cfg.fwStem, (unsigned)seg.phIndex);
				uint32_t segFileSz = 0u;
				IOReturn frc = fFat.statFile(segPath, &segFileSz, NULL, NULL);
				if (frc != kIOReturnSuccess || (uint64_t)segFileSz != seg.filesz) {
					allFilesOk = false;
					rc = (frc == kIOReturnSuccess) ? kIOReturnIOError : frc;
					break;
				}
				filesChecked++;
			} else {
				if (seg.offset > (uint64_t)mdtSize || seg.filesz > ((uint64_t)mdtSize - seg.offset)) {
					allFilesOk = false;
					rc = kIOReturnIOError;
					break;
				}
				filesChecked++;
			}
		}
	}

	rep.ok              = (rc == kIOReturnSuccess && allFilesOk);
	rep.filesOk         = allFilesOk;
	rep.elfClass        = plan->elfClass;
	rep.relocatable     = plan->relocatable;
	rep.isSplit         = plan->isSplit;
	rep.mdtBytes        = mdtSize;
	rep.loadSegCount    = plan->loadSegCount;
	rep.segFilesChecked = filesChecked;
	rep.minAddr         = plan->minAddr;
	rep.maxAddr         = plan->maxAddr;
	rep.memSpan         = plan->memSpan;
	rep.totalFileBytes  = plan->totalFileBytes;
	rep.status          = rc;

	fStates[subsysIdx].dryRunDone = true;
	fStates[subsysIdx].dryRunOk   = rep.ok;
	fStates[subsysIdx].lastError  = rc;
	IOLockUnlock(fLock);

	IODelete(plan, IOQcomPilElfPlan, 1u);
	if (reportOut) *reportOut = rep;
	return rc;
}

IOReturn
IOQcomPIL::bootSubsystem(uint32_t subsysIdx, uint32_t readyTimeoutMs, bool allowSsrOverride)
{
	if (subsysIdx >= kIOQcomPilSubsysCount) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	if (readyTimeoutMs == 0u) readyTimeoutMs = kIOQcomPilDefaultReadyMs;

	const IOQcomPilSubsysConfig &cfg = fSubsysCfg[subsysIdx];

	/* Step 1: Mandatory SMP2P reload safety fence BEFORE touching TZ or carveout! */
	IOQcomSMP2P *smp2p = NULL;
	if (cfg.smp2pEdge != kIOQcomPilNoEdge) {
		smp2p = IOQcomSMP2P::copyController();
		if (!smp2p) return kIOReturnNotReady;
		IOReturn fenceRc = smp2p->checkReloadSafe(cfg.smp2pEdge, allowSsrOverride);
		if (fenceRc != kIOReturnSuccess) {
			SWEET_LOG_ERROR("SWEET PIL: planID=P0 phase=boot subsys=%s result=%d detail=smp2p-reload-fence-refused\n",
			    cfg.name, fenceRc);
			smp2p->release();
			return fenceRc;
		}
	}

	IOQcomSCM *scm = IOQcomSCM::copyController();
	if (!scm) {
		if (smp2p) smp2p->release();
		return kIOReturnNotReady;
	}
	IOQcomQMP *qmp = cfg.qmpName ? IOQcomQMP::copyController() : NULL;
	IOQcomGLINK *glink = (cfg.glinkEdge != kIOQcomPilNoEdge) ? IOQcomGLINK::copyController() : NULL;

	IOLockLock(fLock);
	if (!fReady || fStopping) {
		IOLockUnlock(fLock);
		if (glink) glink->release();
		if (qmp)   qmp->release();
		scm->release();
		if (smp2p) smp2p->release();
		return kIOReturnNotReady;
	}
	if (fStates[subsysIdx].booted || fStates[subsysIdx].booting) {
		IOLockUnlock(fLock);
		if (glink) glink->release();
		if (qmp)   qmp->release();
		scm->release();
		if (smp2p) smp2p->release();
		return kIOReturnBusy;
	}
	fStates[subsysIdx].booting = true;
	fStates[subsysIdx].handoverSeen = false;
	fStates[subsysIdx].fatalSeen = false;

	IOReturn rc = ensureFatMountedLocked();
	char mdtPath[96];
	snprintf(mdtPath, sizeof(mdtPath), "%s.mdt", cfg.fwStem);
	uint32_t mdtSize = 0u;
	if (rc == kIOReturnSuccess) {
		rc = fFat.statFile(mdtPath, &mdtSize, NULL, NULL);
		if (rc == kIOReturnSuccess && (mdtSize < 52u || mdtSize > kIOQcomPilMaxMdtBytes)) {
			rc = kIOReturnBadArgument;
		}
	}

	IOQcomPilElfPlan *plan = NULL;
	void *mdtDmaVa = NULL;
	uint64_t mdtDmaPa = 0ULL;
	void *mdtDmaHandle = NULL;
	void *carveVa = NULL;
	void *carveHandle = NULL;
	bool proxyVoted = false;
	bool proxyMssVoted = false;
	bool qmpLoadOn = false;
	bool pasAuthDone = false;
	bool handoverSeen = false;
	bool fatalSeen = false;

	if (rc == kIOReturnSuccess) {
		plan = IONewZero(IOQcomPilElfPlan, 1u);
		if (!plan) rc = kIOReturnNoMemory;
	}
	if (rc == kIOReturnSuccess) {
		rc = allocMdtDma(mdtSize, &mdtDmaVa, &mdtDmaPa, &mdtDmaHandle);
	}
	if (rc == kIOReturnSuccess) {
		uint32_t actual = 0u;
		rc = fFat.readFile(mdtPath, mdtDmaVa, mdtSize, &actual);
		if (rc == kIOReturnSuccess && actual != mdtSize) rc = kIOReturnIOError;
	}
	if (rc == kIOReturnSuccess) {
		rc = ioQcomPilParseAndValidateMdt(mdtDmaVa, mdtSize, cfg.carveBase, cfg.carveSize, plan);
	}

	/* Unlock fLock before RPMh / QMP / TZ / SMP2P blocking operations so concurrent
	 * copySubsysState() or shutdown() never stalls on fLock. */
	IOLockUnlock(fLock);

	/* Step 2: Vote single-writer cx.lvl (+ mss.lvl for MPSS) TURBO proxy rails through SweetRPMh before QMP/TZ. */
	if (rc == kIOReturnSuccess && cfg.proxyCxLevel > 0u) {
		IOReturn prc = setProxyCxFloor(subsysIdx, cfg.proxyCxLevel);
		SWEET_LOG_INFO(
		    "SWEET PIL: planID=P1 phase=proxy-vote subsys=%s rail=cx.lvl level=%u result=%d\n",
		    cfg.name, cfg.proxyCxLevel, prc);
		if (prc == kIOReturnSuccess) {
			proxyVoted = true;
		} else {
			rc = prc;
		}
	}
	if (rc == kIOReturnSuccess && cfg.proxyMssLevel > 0u) {
		IOReturn mrc = setProxyMssFloor(subsysIdx, cfg.proxyMssLevel);
		SWEET_LOG_INFO(
		    "SWEET PIL: planID=P4 phase=proxy-vote subsys=%s rail=mss.lvl level=%u result=%d\n",
		    cfg.name, cfg.proxyMssLevel, mrc);
		if (mrc == kIOReturnSuccess) {
			proxyMssVoted = true;
		} else {
			rc = mrc;
		}
	}

	/* Step 3: Notify AOSS QMP load_state=on (if configured and QMP is ready). */
	if (rc == kIOReturnSuccess && qmp && cfg.qmpName) {
		char msg[96];
		snprintf(msg, sizeof(msg), "{class: image, res: load_state, name: %s, val: on}", cfg.qmpName);
		IOReturn qrc = qmp->sendText(msg);
		SWEET_LOG_INFO(
		    "SWEET PIL: planID=P1 phase=qmp-on subsys=%s result=%d\n",
		    cfg.name, qrc);
		if (qrc == kIOReturnSuccess) {
			qmpLoadOn = true;
		} else {
			rc = qrc;
		}
	}

	/* Step 4: Flush .mdt metadata to PoC + dsb sy and call TZ pasInitImage + pasMemSetup. */
	if (rc == kIOReturnSuccess) {
		flushDmaRange(mdtDmaVa, mdtSize);
		rc = scm->pasInitImage(cfg.pasId, mdtDmaPa);
		SWEET_LOG_INFO(
		    "SWEET PIL: planID=P1 phase=pas-init subsys=%s pas=%u mdt=%u pa=%#llx result=%d\n",
		    cfg.name, cfg.pasId, mdtSize, (unsigned long long)mdtDmaPa, rc);
	}
	if (rc == kIOReturnSuccess) {
		rc = scm->pasMemSetup(cfg.pasId, cfg.carveBase, plan->memSpan);
		SWEET_LOG_INFO(
		    "SWEET PIL: planID=P1 phase=pas-mem subsys=%s base=%#llx span=%#llx result=%d\n",
		    cfg.name, (unsigned long long)cfg.carveBase,
		    (unsigned long long)plan->memSpan, rc);
#if !defined(SWEET_PIL_HOST_TEST)
		if (allowSsrOverride) sweet_log_flush_now();
#endif
	}

	/* Step 5: Map LG G8X carve-out WCOMB, load all ELF segments, zero BSS, flush & unmap! */
	if (rc == kIOReturnSuccess) {
		carveVa = mapCarveout(cfg.carveBase, cfg.carveSize, &carveHandle);
		if (!carveVa) rc = kIOReturnNoMemory;
	}
	if (rc == kIOReturnSuccess) {
		uint8_t *base = (uint8_t *)carveVa;
		if (allowSsrOverride) {
			/* On SSR, zero all unloaded inter-segment gaps in [0, memSpan) so RAM matches cold boot. */
			uint64_t cursor = 0ULL;
			while (cursor < plan->memSpan) {
				uint64_t nextStart = plan->memSpan;
				uint64_t coverEnd  = cursor;
				for (uint32_t i = 0u; i < plan->loadSegCount; ++i) {
					uint64_t s0 = plan->segs[i].relOffset;
					uint64_t s1 = s0 + plan->segs[i].memsz;
					if (s0 <= cursor && s1 > coverEnd) coverEnd = s1;
					if (s0 > cursor && s0 < nextStart) nextStart = s0;
				}
				if (coverEnd > cursor) {
					cursor = coverEnd;
				} else {
					memset(base + (size_t)cursor, 0, (size_t)(nextStart - cursor));
					cursor = nextStart;
				}
			}
		}
		for (uint32_t i = 0u; i < plan->loadSegCount; ++i) {
			const IOQcomPilElfSeg &seg = plan->segs[i];
			uint8_t *dst = base + (size_t)seg.relOffset;
			if (seg.filesz > 0ULL) {
				if (plan->isSplit) {
					char segPath[96];
					snprintf(segPath, sizeof(segPath), "%s.b%02u", cfg.fwStem, (unsigned)seg.phIndex);
					uint32_t got = 0u;
					rc = fFat.readFile(segPath, dst, (uint32_t)seg.filesz, &got);
					if (rc != kIOReturnSuccess || (uint64_t)got != seg.filesz) {
						rc = (rc == kIOReturnSuccess) ? kIOReturnIOError : rc;
						break;
					}
				} else {
					memcpy(dst, (const uint8_t *)mdtDmaVa + (size_t)seg.offset, (size_t)seg.filesz);
				}
			}
			if (seg.memsz > seg.filesz) {
				memset(dst + (size_t)seg.filesz, 0, (size_t)(seg.memsz - seg.filesz));
			}
		}
		if (rc == kIOReturnSuccess) {
			flushDmaRange(carveVa, (uint32_t)plan->memSpan);
		}
		unmapCarveout(carveVa, cfg.carveSize, carveHandle);
		carveVa = NULL;
		carveHandle = NULL;
	}

	if (mdtDmaHandle) {
		freeMdtDma(mdtDmaHandle);
		mdtDmaHandle = NULL;
	}

	/* Step 6: Prepare GLINK local FIFO pointers BEFORE releasing subsystem from reset
	 * on cold boot. On SSR, keep GLINK in reset (inReset=true) until SMP2P READY so we
	 * never parse stale Boot #1 rxHead/txTail pointers (matching qcom_glink_smem_register). */
	if (rc == kIOReturnSuccess && !allowSsrOverride && glink && cfg.glinkEdge != kIOQcomPilNoEdge) {
		(void)glink->prepareEdge(cfg.glinkEdge);
	}
	uint32_t prevSsrAcks = 0u;
	if (rc == kIOReturnSuccess && allowSsrOverride && smp2p && cfg.smp2pEdge != kIOQcomPilNoEdge) {
		prevSsrAcks = smp2p->prepareForSsr(cfg.smp2pEdge);
	}

	/* Step 7: Authenticate and release subsystem from reset via TrustZone! */
	if (rc == kIOReturnSuccess) {
		IOQcomScmSnapshot scmBefore = {};
		IOQcomScmSnapshot scmAfter  = {};
		(void)scm->copySnapshot(&scmBefore);
		SWEET_LOG_INFO(
		    "SWEET PIL: planID=P1 phase=pas-auth-enter subsys=%s pas=%u\n",
		    cfg.name, cfg.pasId);
#if !defined(SWEET_PIL_HOST_TEST)
		if (subsysIdx == kIOQcomPilSubsysModem) {
			/* Persist P3/P4 pre-boot evidence to sweetlog before MPSS leaves reset. */
			sweet_log_flush_now();
		}
#endif
		rc = scm->pasAuthAndReset(cfg.pasId);
		(void)scm->copySnapshot(&scmAfter);
		if (rc == kIOReturnSuccess) {
			pasAuthDone = true;
		}
		uint64_t intrDelta  = scmAfter.interruptedCount - scmBefore.interruptedCount;
		uint64_t ebusyDelta = scmAfter.ebusyCount - scmBefore.ebusyCount;
		SWEET_LOG_INFO(
		    "SWEET PIL: planID=P1 phase=pas-auth subsys=%s pas=%u result=%d intr=%llu ebusy=%llu\n",
		    cfg.name, cfg.pasId, rc,
		    (unsigned long long)intrDelta, (unsigned long long)ebusyDelta);
	}

	/* Step 8: Kick GLINK VERSION on cold boot only (SSR kicks after SMP2P READY). */
	if (rc == kIOReturnSuccess && !allowSsrOverride && glink && cfg.glinkEdge != kIOQcomPilNoEdge) {
		(void)glink->startEdgeIfNeeded(cfg.glinkEdge);
	}

	/* Step 9: Wait via true GIC SPI for SMP2P READY + HANDOVER (catching FATAL immediately!). */
	if (rc == kIOReturnSuccess && smp2p && cfg.smp2pEdge != kIOQcomPilNoEdge) {
		if (allowSsrOverride) {
			uint32_t inf = 0u, outf = 0u, acks = 0u;
			IOReturn clrRc = smp2p->waitForSsrClear(cfg.smp2pEdge, prevSsrAcks, 3000u,
			    &inf, &outf, &acks);
			SWEET_LOG_INFO(
			    "SWEET PIL: planID=B1 phase=smp2p-ssr-clear subsys=%s rc=%d inF=%#x outF=%#x acks=%u->%u\n",
			    cfg.name, clrRc, inf, outf, prevSsrAcks, acks);
		}
		uint32_t bits = 0u;
		rc = smp2p->waitForInboundAnyBits(cfg.smp2pEdge, "slave-kernel",
		    kIOQcomSmp2pInReady | kIOQcomSmp2pInFatal, readyTimeoutMs, &bits);
		if (rc == kIOReturnSuccess && (bits & kIOQcomSmp2pInFatal) != 0u) {
			fatalSeen = true;
			dumpCrashReason(subsysIdx);
			rc = kIOReturnAborted;
		} else if (rc == kIOReturnSuccess) {
			if ((bits & kIOQcomSmp2pInHandover) != 0u) {
				handoverSeen = true;
			} else {
				uint32_t hbits = 0u;
				IOReturn hrc = smp2p->waitForInboundAnyBits(cfg.smp2pEdge, "slave-kernel",
				    kIOQcomSmp2pInHandover | kIOQcomSmp2pInFatal, readyTimeoutMs, &hbits);
				if (hrc == kIOReturnSuccess) {
					bits = hbits;
					if ((hbits & kIOQcomSmp2pInFatal) != 0u) {
						fatalSeen = true;
						dumpCrashReason(subsysIdx);
						rc = kIOReturnAborted;
					} else if ((hbits & kIOQcomSmp2pInHandover) != 0u) {
						handoverSeen = true;
					}
				}
			}
		}
		SWEET_LOG_INFO(
		    "SWEET PIL: planID=P1 phase=smp2p subsys=%s ready=%u handover=%u fatal=%u bits=%#x rc=%d\n",
		    cfg.name, (bits & kIOQcomSmp2pInReady) ? 1u : 0u,
		    handoverSeen ? 1u : 0u, fatalSeen ? 1u : 0u, bits, rc);
		if (rc != kIOReturnSuccess && !fatalSeen) {
			IOQcomSmp2pEdgeSnapshot ssnap = {};
			(void)smp2p->copyEdgeSnapshot(cfg.smp2pEdge, &ssnap);
			uint64_t apcsBit14 = 0ULL;
#if !defined(SWEET_PIL_HOST_TEST)
			IOQcomAPCS *apcs = IOQcomAPCS::copyController();
			if (apcs) {
				IOQcomApcsSnapshot asnap = {};
				if (apcs->copySnapshot(&asnap) == kIOReturnSuccess) {
					apcsBit14 = asnap.bitRings[kIOQcomApcsBitMpssSmp2p];
				}
				apcs->release();
			}
#endif
			SWEET_LOG_WARN(
			    "SWEET PIL: planID=B1 phase=smp2p-timeout subsys=%s open=%u ssrEn=%u ssrSt=%u acks=%llu irqs=%llu tx=%llu apcs14=%llu outM=%#x\n",
			    cfg.name, ssnap.open ? 1u : 0u, ssnap.ssrAckEnabled ? 1u : 0u,
			    ssnap.ssrAckState ? 1u : 0u, (unsigned long long)ssnap.ssrAcksSent,
			    (unsigned long long)ssnap.rxIrqs, (unsigned long long)ssnap.txRings,
			    (unsigned long long)apcsBit14, ssnap.outMasterVal);
#if !defined(SWEET_PIL_HOST_TEST)
			/* Read-only SMEM 435/428/478 diagnostic snapshot to pinpoint SSR stall. */
			IOQcomSMEM *smem = IOQcomSMEM::copyController();
			if (smem) {
				void *inPtr = NULL, *outPtr = NULL, *gdPtr = NULL;
				size_t inSz = 0u, outSz = 0u, gdSz = 0u;
				(void)smem->getItem(cfg.smemHost, 435u, &inPtr, &inSz);
				(void)smem->getItem(cfg.smemHost, 428u, &outPtr, &outSz);
				(void)smem->getItem(cfg.smemHost, 478u, &gdPtr, &gdSz);
				if (inPtr && inSz >= sizeof(IOQcomSmp2pWireItem) && outPtr && outSz >= sizeof(IOQcomSmp2pWireItem)) {
					const IOQcomSmp2pWireItem *inI = (const IOQcomSmp2pWireItem *)inPtr;
					const IOQcomSmp2pWireItem *outI = (const IOQcomSmp2pWireItem *)outPtr;
					uint32_t g0 = 0u, g1 = 0u, g2 = 0u, g3 = 0u;
					if (gdPtr && gdSz >= 16u) {
						const volatile uint32_t *gd = (const volatile uint32_t *)gdPtr;
						g0 = gd[0]; g1 = gd[1]; g2 = gd[2]; g3 = gd[3];
					}
					SWEET_LOG_WARN(
					    "SWEET PIL: planID=B1 phase=ssr-smem inVF=%#x inF=%#x inN=%u outVF=%#x outF=%#x gdesc=%u/%u/%u/%u\n",
					    inI->verFeat, inI->flags, (unsigned)inI->validEntries,
					    outI->verFeat, outI->flags, g0, g1, g2, g3);
					uint16_t n = inI->validEntries;
					if (n > 6u) n = 6u;
					for (uint16_t ei = 0u; ei < n; ++ei) {
						char nm[17];
						memcpy(nm, inI->entries[ei].name, 16u);
						nm[16] = '\0';
						SWEET_LOG_WARN("SWEET PIL: planID=B1 phase=ssr-smp2p-in idx=%u name=%s val=%#x\n",
						    (unsigned)ei, nm, inI->entries[ei].value);
					}
				}
				smem->release();
			}
#endif
			dumpCrashReason(subsysIdx);
		}
	}

	/* Step 10: ALWAYS withdraw mss.lvl + cx.lvl proxy votes on HANDOVER or boot failure! */
	if (proxyMssVoted) {
		IOReturn murc = setProxyMssFloor(subsysIdx, 0u);
		SWEET_LOG_INFO(
		    "SWEET PIL: planID=P4 phase=proxy-unvote subsys=%s rail=mss.lvl result=%d\n",
		    cfg.name, murc);
	}
	if (proxyVoted) {
		IOReturn urc = setProxyCxFloor(subsysIdx, 0u);
		SWEET_LOG_INFO(
		    "SWEET PIL: planID=P1 phase=proxy-unvote subsys=%s rail=cx.lvl result=%d\n",
		    cfg.name, urc);
	}

	if (rc != kIOReturnSuccess) {
		/* Clean rollback so a failed boot never leaves a wedged DSP running. */
		if (glink && cfg.glinkEdge != kIOQcomPilNoEdge && pasAuthDone) {
			(void)glink->resetEdge(cfg.glinkEdge);
		}
		if (pasAuthDone) {
			(void)scm->pasShutdown(cfg.pasId);
		}
		if (qmpLoadOn && qmp && cfg.qmpName) {
			char offMsg[96];
			snprintf(offMsg, sizeof(offMsg), "{class: image, res: load_state, name: %s, val: off}", cfg.qmpName);
			(void)qmp->sendText(offMsg);
		}
	}

	IOLockLock(fLock);
	fStates[subsysIdx].booting = false;
	fStates[subsysIdx].handoverSeen = handoverSeen;
	fStates[subsysIdx].fatalSeen = fatalSeen;
	if (rc == kIOReturnSuccess) {
		fStates[subsysIdx].booted = true;
		fStates[subsysIdx].bootCount++;
		fStates[subsysIdx].lastError = kIOReturnSuccess;
	} else {
		fStates[subsysIdx].lastError = rc;
	}
	IOLockUnlock(fLock);

	SWEET_LOG_INFO(
	    "SWEET PIL: planID=P1 phase=boot subsys=%s pas=%u result=%d\n",
	    cfg.name, cfg.pasId, rc);

	if (rc == kIOReturnSuccess) {
		if (subsysIdx == kIOQcomPilSubsysModem && smp2p && !fModemSmp2pRegistered) {
			if (smp2p->registerInboundCallback(kIOQcomSmp2pEdgeMpss, "slave-kernel",
			    &IOQcomPIL::modemSmp2pTrampoline, this) == kIOReturnSuccess) {
				fModemSmp2pRegistered = true;
			}
		}
		/* Re-kick GLINK after READY (preparing fresh local pointers on SSR). */
		if (glink && cfg.glinkEdge != kIOQcomPilNoEdge) {
			if (allowSsrOverride) {
				(void)glink->prepareEdge(cfg.glinkEdge);
			}
			(void)glink->startEdgeIfNeeded(cfg.glinkEdge);
		}
		logPostBootDiscovery(subsysIdx);
	}

	if (plan)  IODelete(plan, IOQcomPilElfPlan, 1u);
	if (glink) glink->release();
	if (qmp)   qmp->release();
	scm->release();
	if (smp2p) smp2p->release();
	return rc;
}

IOReturn
IOQcomPIL::shutdownSubsystem(uint32_t subsysIdx, uint32_t stopTimeoutMs, bool alreadyCrashed)
{
	if (subsysIdx >= kIOQcomPilSubsysCount) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	if (stopTimeoutMs == 0u) stopTimeoutMs = kIOQcomPilDefaultStopMs;

	const IOQcomPilSubsysConfig &cfg = fSubsysCfg[subsysIdx];

	IOLockLock(fLock);
	if (!fStates[subsysIdx].booted) {
		IOLockUnlock(fLock);
		return kIOReturnNotFound;
	}
	IOLockUnlock(fLock);

	/* Step 1: Mandatory SMP2P DSP_STOP -> STOP_ACK fence for clean shutdown; skip when
	 * remote subsystem already crashed via ERR_FATAL (matches subsys-pil-tz.c:887). */
	IOReturn stopRc = kIOReturnSuccess;
	if (!alreadyCrashed && cfg.smp2pEdge != kIOQcomPilNoEdge) {
		IOQcomSMP2P *smp2p = IOQcomSMP2P::copyController();
		if (smp2p) {
			bool acked = false;
			stopRc = smp2p->requestStop(cfg.smp2pEdge, stopTimeoutMs, &acked);
			smp2p->release();
		}
	}

	/* Step 2: Reset GLINK edge before TZ pasShutdown. */
	if (cfg.glinkEdge != kIOQcomPilNoEdge) {
		IOQcomGLINK *glink = IOQcomGLINK::copyController();
		if (glink) {
			(void)glink->resetEdge(cfg.glinkEdge);
			glink->release();
		}
	}

	/* Step 3: Vote proxy rails (subsys-pil-tz.c:765-786 REQUIRES vdd_cx + vdd_mss
	 * enabled around PAS_SHUTDOWN_CMD so TZ can safely tear down MPSS clocks/XPU!). */
	bool shutCxVoted = false, shutMssVoted = false;
	if (cfg.proxyCxLevel > 0u && setProxyCxFloor(subsysIdx, cfg.proxyCxLevel) == kIOReturnSuccess) {
		shutCxVoted = true;
	}
	if (cfg.proxyMssLevel > 0u && setProxyMssFloor(subsysIdx, cfg.proxyMssLevel) == kIOReturnSuccess) {
		shutMssVoted = true;
	}

	IOReturn scmRc = kIOReturnNotReady;
	IOQcomSCM *scm = IOQcomSCM::copyController();
	if (scm) {
#if !defined(SWEET_PIL_HOST_TEST)
		if (subsysIdx == kIOQcomPilSubsysModem) sweet_log_flush_now();
#endif
		scmRc = scm->pasShutdown(cfg.pasId);
		scm->release();
	}

	if (shutMssVoted) (void)setProxyMssFloor(subsysIdx, 0u);
	if (shutCxVoted)  (void)setProxyCxFloor(subsysIdx, 0u);

	IOReturn qmpOffRc = kIOReturnSuccess;
	if (scmRc == kIOReturnSuccess && cfg.qmpName) {
		IOQcomQMP *qmp = IOQcomQMP::copyController();
		if (qmp) {
			char offMsg[96];
			snprintf(offMsg, sizeof(offMsg), "{class: image, res: load_state, name: %s, val: off}", cfg.qmpName);
			qmpOffRc = qmp->sendText(offMsg);
			qmp->release();
		}
	}

	SWEET_LOG_INFO(
	    "SWEET PIL: planID=B1 phase=pas-shutdown subsys=%s pas=%u scm-rc=%d stop-rc=%d qmp=%d cx=%u mss=%u\n",
	    cfg.name, cfg.pasId, scmRc, stopRc, qmpOffRc, shutCxVoted ? 1u : 0u, shutMssVoted ? 1u : 0u);
#if !defined(SWEET_PIL_HOST_TEST)
	if (subsysIdx == kIOQcomPilSubsysModem) sweet_log_flush_now();
#endif

	IOLockLock(fLock);
	/* Fail closed: ONLY clear booted if TZ pasShutdown succeeded and unlocked the carveout XPU! */
	if (scmRc == kIOReturnSuccess) {
		fStates[subsysIdx].booted = false;
		fStates[subsysIdx].shutdownCount++;
	}
	fStates[subsysIdx].lastError = (scmRc != kIOReturnSuccess) ? scmRc : stopRc;
	IOLockUnlock(fLock);

	return (scmRc != kIOReturnSuccess) ? scmRc : stopRc;
}

IOReturn
IOQcomPIL::copySubsysState(uint32_t subsysIdx, IOQcomPilSubsysState *out)
{
	if (subsysIdx >= kIOQcomPilSubsysCount || !out) return kIOReturnBadArgument;
	if (!fLock) return kIOReturnNotReady;
	IOLockLock(fLock);
	*out = fStates[subsysIdx];
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

void
IOQcomPIL::notifyUfsReady(void)
{
	if (!fLock || !fDryRunCall) return;
	bool shouldSchedule = false;
	IOLockLock(fLock);
	if (fReady && !fStopping && !fDryRunScheduled) {
		fDryRunScheduled = true;
		shouldSchedule = true;
	}
	IOLockUnlock(fLock);
	if (shouldSchedule) {
		thread_call_enter(fDryRunCall);
	}
}

void
IOQcomPIL::runDryRunWork(void)
{
	if (!fLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;

	IOLockLock(fLock);
	IOReturn mountRc = ensureFatMountedLocked();
	uint8_t fatBits = fFat.fatBits();
	uint32_t clusBytes = fFat.clusterBytes();
	uint32_t imgFiles = 0u;
	if (mountRc == kIOReturnSuccess) {
		(void)fFat.countDirFiles("image", &imgFiles);
	}
	IOLockUnlock(fLock);

	SWEET_LOG_INFO(
	    "SWEET PIL: planID=P0 phase=fat-mount part=modem_a result=%d fat=%u clus=%u image-files=%u writes=0\n",
	    mountRc, (unsigned)fatBits, clusBytes, imgFiles);

	if (mountRc != kIOReturnSuccess) return;

	uint32_t okMask = 0u;
	/* Dry-run all 4 DSP/Modem subsystems strictly read-only against LG G8X +18 MiB table. */
	for (uint32_t i = 0u; i < 4u; ++i) {
		if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) break;
		const IOQcomPilSubsysConfig &cfg = fSubsysCfg[i];
		IOQcomPilDryRunReport rep;
		IOReturn rc = dryRunSubsystem(i, &rep);
		if (rc == kIOReturnSuccess && rep.ok) okMask |= (1u << i);
		SWEET_LOG_INFO(
		    "SWEET PIL: planID=P0 phase=dryrun subsys=%s pas=%u elf=%u rel=%u segs=%u(%u) span=%#llx carve=%#llx/%#llx ok=%u rc=%d\n",
		    cfg.name, cfg.pasId, (unsigned)rep.elfClass, (unsigned)rep.relocatable,
		    rep.loadSegCount, rep.segFilesChecked,
		    (unsigned long long)rep.memSpan,
		    (unsigned long long)cfg.carveBase, (unsigned long long)cfg.carveSize,
		    rep.ok ? 1u : 0u, rc);
	}

	IOLockLock(fLock);
	fDryRunComplete = true;
	IOLockUnlock(fLock);

	SWEET_LOG_INFO(
	    "SWEET PIL: planID=P0 phase=ready result=0 mode=%u ok-mask=%#x writes=0\n",
	    fMode, okMask);

	/* P1 + P3: Under default mode >= 2, wait for all hetero IPC + single-writer
	 * SweetRPMh dependencies, start P3 host companion services (PD-Mapper / RMTFS /
	 * TFTP) BEFORE live DSP boots so QRTR automatically advertises them on every
	 * GLINK edge open, then bring up real-silicon ADSP (PAS 1)! */
	if (fMode >= 2u && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) &&
	    (okMask & (1u << kIOQcomPilSubsysAdsp)) != 0u) {
		if (waitForBootDeps(kIOQcomPilSubsysAdsp) &&
		    !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
#if !defined(SWEET_PIL_HOST_TEST)
			if (fP3Enabled) {
				IOQcomModemServices *ms = OSTypeAlloc(IOQcomModemServices);
				if (ms && ms->init()) {
					IOReturn p3rc = ms->startServices(this);
					if (p3rc == kIOReturnSuccess) {
						IOLockLock(fLock);
						fModemServices = ms;
						IOLockUnlock(fLock);
						sweet_log_flush_now();
					} else {
						ms->stopServices();
						ms->release();
					}
				} else if (ms) {
					ms->release();
				}
			}
#endif
			IOReturn brc = bootSubsystem(kIOQcomPilSubsysAdsp, kIOQcomPilDefaultReadyMs);
			SWEET_LOG_INFO(
			    "SWEET PIL: planID=P1 phase=ready subsys=adsp result=%d mode=%u\n",
			    brc, fMode);

			/* P4: Under default mode >= 3, bring up real-silicon MPSS (PAS 4,
			 * 0x8E000000 / 160 MiB) once P3 host services (PD-Mapper/RMTFS/TFTP)
			 * are up and verify QMI DMS baseband version over node 0! */
			if (fMode >= 3u && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) &&
			    (okMask & (1u << kIOQcomPilSubsysModem)) != 0u) {
#if !defined(SWEET_PIL_HOST_TEST)
				bool p3Up = (fModemServices != NULL);
#else
				bool p3Up = true;
#endif
				if (p3Up && waitForBootDeps(kIOQcomPilSubsysModem) &&
				    !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
#if !defined(SWEET_PIL_HOST_TEST)
					if (IOQcomIPA::bootMode() >= 1u) {
						IOQcomIPA *ipa = IOQcomIPA::copyController();
						if (ipa) {
							IOReturn iparc = ipa->prepareBeforeModemBoot(this);
							SWEET_LOG_INFO(
							    "SWEET PIL: planID=B3 phase=pre-modem-ipa result=%d\n", iparc);
							ipa->release();
						}
					}
#endif
					IOReturn mrc = bootSubsystem(kIOQcomPilSubsysModem, kIOQcomPilMpssReadyMs);
					SWEET_LOG_INFO(
					    "SWEET PIL: planID=P4 phase=ready subsys=modem result=%d mode=%u\n",
					    mrc, fMode);
#if !defined(SWEET_PIL_HOST_TEST)
					sweet_log_flush_now();
#endif
				} else {
					SWEET_LOG_ERROR(
					    "SWEET PIL: planID=P4 phase=ready subsys=modem result=%d detail=%s\n",
					    kIOReturnNotReady, p3Up ? "deps-timeout" : "p3-not-ready");
				}
			}
		} else {
			SWEET_LOG_ERROR(
			    "SWEET PIL: planID=P1 phase=ready subsys=adsp result=%d detail=deps-timeout\n",
			    kIOReturnNotReady);
		}
	}
}

IOReturn
IOQcomPIL::bootIpaFirmware(void)
{
	IOQcomPilDryRunReport rep = {};
	IOReturn drc = dryRunSubsystem(kIOQcomPilSubsysIpaFws, &rep);
	SWEET_LOG_INFO(
	    "SWEET PIL: planID=B3 phase=ipa-dryrun pas=%u elf=%u rel=%u segs=%u(%u) span=%#llx carve=%#llx/%#llx ok=%u rc=%d\n",
	    kIOQcomPasIpa, (unsigned)rep.elfClass, (unsigned)rep.relocatable,
	    rep.loadSegCount, rep.segFilesChecked,
	    (unsigned long long)rep.memSpan,
	    (unsigned long long)fSubsysCfg[kIOQcomPilSubsysIpaFws].carveBase,
	    (unsigned long long)fSubsysCfg[kIOQcomPilSubsysIpaFws].carveSize,
	    rep.ok ? 1u : 0u, drc);
	if (drc != kIOReturnSuccess || !rep.ok) {
		return (drc == kIOReturnSuccess) ? kIOReturnIOError : drc;
	}
	return bootSubsystem(kIOQcomPilSubsysIpaFws, 0u, false);
}

void
IOQcomPIL::shutdownAllBooted(uint32_t stopTimeoutMs)
{
	if (!fLock) return;
	/* Explicit reverse dependency order: stop modem (PAS 4) BEFORE ipa_fws (PAS 15)
	 * and adsp (PAS 1) so MPSS never accesses unauthenticated IPA/GSI or dead ADSP. */
	static const uint32_t kShutdownOrder[kIOQcomPilSubsysCount] = {
		kIOQcomPilSubsysCdsp,
		kIOQcomPilSubsysSlpi,
		kIOQcomPilSubsysModem,
		kIOQcomPilSubsysVenus,
		kIOQcomPilSubsysIpaFws,
		kIOQcomPilSubsysAdsp,
	};
	for (uint32_t ord = 0u; ord < kIOQcomPilSubsysCount; ++ord) {
		const uint32_t i = kShutdownOrder[ord];
		IOLockLock(fLock);
		bool isUp = fStates[i].booted;
		IOLockUnlock(fLock);
		if (!isUp) continue;
		IOReturn rc = shutdownSubsystem(i, stopTimeoutMs);
		SWEET_LOG_INFO(
		    "SWEET PIL: planID=P1 phase=shutdown subsys=%s pas=%u result=%d\n",
		    fSubsysCfg[i].name, fSubsysCfg[i].pasId, rc);
	}
#if !defined(SWEET_PIL_HOST_TEST)
	IOLockLock(fLock);
	IOQcomModemServices *ms = fModemServices;
	fModemServices = NULL;
	IOLockUnlock(fLock);
	if (ms) {
		ms->stopServices();
		ms->release();
	}
#endif
}

extern "C" void
sweet_pil_shutdown_all(void)
{
	IOQcomPIL *pil = IOQcomPIL::copyController();
	if (!pil) return;
	pil->shutdownAllBooted(1500u);
	pil->release();
}

#if !defined(SWEET_PIL_HOST_TEST)
static int
sysctl_sweet_uim_probe SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char out[240];
	out[0] = '\0';

	struct tlmm_pin_config c[5], c48;
	memset(c, 0, sizeof(c));
	memset(&c48, 0, sizeof(c48));
	TLMMGPIOController *tlmm = TLMMGPIOController::copyController();
	if (tlmm) {
		for (uint32_t i = 0u; i < 5u; ++i) (void)tlmm->getPinConfig(109u + i, &c[i]);
		(void)tlmm->getPinConfig(48u, &c48);
		tlmm->release();
	}

	uint8_t pcard0 = 0xffu, pres = 0u, cst0 = 0xffu, cerr0 = 0xffu;
	uint16_t pgw = 0xffffu, atrErr = 0xffffu;
	uint32_t atrLen = 0u;
	IOQcomQRTR *qrtr = IOQcomQRTR::copyController();
	if (qrtr) {
		uint32_t uimNode = 0u, uimPort = 0u;
		if (qrtr->findService(kIOQcomBbSvcUim, 0u, 0u, &uimNode, &uimPort, NULL) == kIOReturnSuccess) {
			uint8_t *resp = (uint8_t *)IOMallocData(512u);
			IOQcomQmiClient uimCli;
			if (resp && uimCli.open(qrtr) == kIOReturnSuccess) {
				uint32_t rlen = 0u;
				if (uimCli.sendRequestSync(uimNode, uimPort, kIOQcomUimGetSlotStatus, NULL, 0u, resp, 512u, &rlen, 2000u) == kIOReturnSuccess) {
					IOQcomBbUimSlotStatus sl;
					if (ioQcomBbDecodeUimSlotStatus(resp, rlen, &sl)) pcard0 = sl.cardState[0];
				}
				rlen = 0u;
				if (uimCli.sendRequestSync(uimNode, uimPort, kIOQcomUimGetCardStatus, NULL, 0u, resp, 512u, &rlen, 2000u) == kIOReturnSuccess) {
					IOQcomBbUimCardStatus cs;
					if (ioQcomBbDecodeUimCardStatus(resp, rlen, &cs)) {
						pres = cs.presentMask;
						cst0 = cs.cardState[0];
						cerr0 = cs.cardError[0];
						pgw = cs.primaryGw;
					}
				}
				uint8_t reqBuf[16];
				IOQcomQmiTlvWriter aw(reqBuf, sizeof(reqBuf));
				(void)aw.putU8(0x01u, 1u);
				rlen = 0u;
				if (uimCli.sendRequestSync(uimNode, uimPort, 0x0041u, aw.data(), aw.length(), resp, 512u, &rlen, 2000u) == kIOReturnSuccess) {
					uint16_t ares = 1u;
					(void)IOQcomQmiTlvReader(resp, rlen).readResult(&ares, &atrErr);
					const uint8_t *av = NULL;
					uint16_t avl = 0u;
					if (ares == 0u && IOQcomQmiTlvReader(resp, rlen).find(0x10u, &av, &avl) && av && avl >= 1u) {
						atrLen = av[0];
					}
				}
				uimCli.close();
			}
			if (resp) IOFreeData(resp, 512u);
		}
		qrtr->release();
	}

	uint8_t vtype = 0u, vst = 0u, ven = 0u, vlb = 0u, vub = 0u;
	int vr = sweet_spmi_read(5u, 0x4304u, &vtype) | sweet_spmi_read(5u, 0x4308u, &vst) |
	    sweet_spmi_read(5u, 0x4346u, &ven) | sweet_spmi_read(5u, 0x4340u, &vlb) |
	    sweet_spmi_read(5u, 0x4341u, &vub);
	uint32_t vmv = (uint32_t)vlb | ((uint32_t)vub << 8);
	snprintf(out, sizeof(out),
	    "g109=%#x/%x g110=%#x/%x g111=%#x/%x g112=%#x/%x g48=%#x/%x pcard=%u cst=%u/%u pres=%#x pgw=%#x atr=%u/%u vsim1=%d:%#x/%#x/%#x/%u",
	    c[0].cfg, c[0].io, c[1].cfg, c[1].io, c[2].cfg, c[2].io,
	    c[3].cfg, c[3].io, c48.cfg, c48.io,
	    (unsigned)pcard0, (unsigned)cst0, (unsigned)cerr0, (unsigned)pres, (unsigned)pgw,
	    (unsigned)atrErr, atrLen, vr, (unsigned)vtype, (unsigned)ven, (unsigned)vst, vmv);
	return SYSCTL_OUT(req, out, strlen(out) + 1u);
}

SYSCTL_PROC(_debug, OID_AUTO, sweet_uim_probe,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_uim_probe, "A",
    "MH2LM on-demand read-only UIM1 TLMM and QMI probe");

static int
sysctl_sweet_bb_live SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char out[240];
	out[0] = '\0';

	uint8_t opMode = 0xffu, hwCtrl = 0u;
	uint16_t offReason = 0u;
	uint32_t imeiLen = 0u;
	uint16_t pgw = 0xffffu;
	char appDump[48];
	appDump[0] = '-'; appDump[1] = '\0';
	uint8_t reg = 0xffu, cs = 0xffu, ps = 0xffu, rif = 0xffu;
	uint16_t mcc = 0u, mnc = 0u, tac = 0u;
	uint8_t lteSrv = 0xffu, lteDom = 0xffu, lteCap = 0xffu, lteRoam = 0xffu;
	uint8_t simRejDom = 0xffu, simRejCause = 0xffu;
	int8_t lteRssi = 0;
	int16_t lteRsrp = 0, lteSnr = 0;
	uint16_t modePref = 0u;
	uint8_t netSel = 0xffu;

	IOQcomQRTR *qrtr = IOQcomQRTR::copyController();
	uint8_t *resp = qrtr ? (uint8_t *)IOMallocData(1024u) : NULL;
	if (qrtr && resp) {
		uint32_t node = 0u, port = 0u, rlen = 0u;
		if (qrtr->findService(kIOQcomBbSvcDms, 0u, 0u, &node, &port, NULL) == kIOReturnSuccess) {
			IOQcomQmiClient dms;
			if (dms.open(qrtr) == kIOReturnSuccess) {
				if (dms.sendRequestSync(node, port, 0x002du, NULL, 0u, resp, 1024u, &rlen, 2000u) == kIOReturnSuccess) {
					IOQcomQmiTlvReader rd(resp, rlen);
					uint16_t r = 1u, e = 0u;
					if (rd.readResult(&r, &e) && r == 0u) {
						(void)rd.readU8(0x01u, &opMode);
						(void)rd.readU16(0x10u, &offReason);
						(void)rd.readU8(0x11u, &hwCtrl);
					}
				}
				if (dms.sendRequestSync(node, port, 0x0025u, NULL, 0u, resp, 1024u, &rlen, 2000u) == kIOReturnSuccess) {
					IOQcomBbDmsSerials ser;
					memset(&ser, 0, sizeof(ser));
					if (ioQcomBbDecodeDmsSerials(resp, rlen, &ser)) {
						imeiLen = (uint32_t)strlen(ser.imei);
					}
				}
				dms.close();
			}
		}
		if (qrtr->findService(kIOQcomBbSvcUim, 0u, 0u, &node, &port, NULL) == kIOReturnSuccess) {
			IOQcomQmiClient uim;
			if (uim.open(qrtr) == kIOReturnSuccess) {
				if (uim.sendRequestSync(node, port, kIOQcomUimGetCardStatus, NULL, 0u, resp, 1024u, &rlen, 2000u) == kIOReturnSuccess) {
					const uint8_t *cv = NULL; uint16_t cl = 0u;
					if (IOQcomQmiTlvReader(resp, rlen).find(0x10u, &cv, &cl) && cv && cl >= 15u) {
						pgw = (uint16_t)((uint16_t)cv[0] | ((uint16_t)cv[1] << 8));
						uint8_t nSlots = cv[8];
						uint32_t at = 9u;
						uint32_t pos = 0u;
						if (nSlots >= 1u && at + 6u <= cl) {
							uint8_t nApps = cv[at + 5u];
							at += 6u;
							for (uint8_t a = 0u; a < nApps && at + 14u <= cl; ++a) {
								uint8_t aidLen = cv[at + 6u];
								if ((uint32_t)aidLen > (uint32_t)cl - at - 14u) break;
								uint8_t pin1St = cv[at + 7u + aidLen + 1u];
								int n = snprintf(appDump + pos, sizeof(appDump) - pos, "%s%u:%u/%u/%u/%u",
								    pos ? "," : "", (unsigned)a, (unsigned)cv[at],
								    (unsigned)cv[at + 1u], (unsigned)cv[at + 2u], (unsigned)pin1St);
								if (n > 0 && pos + (uint32_t)n < sizeof(appDump)) pos += (uint32_t)n;
								at += 14u + (uint32_t)aidLen;
							}
						}
					}
				}
				uim.close();
			}
		}
		if (qrtr->findService(kIOQcomBbSvcNas, 0u, 0u, &node, &port, NULL) == kIOReturnSuccess) {
			IOQcomQmiClient nas;
			if (nas.open(qrtr) == kIOReturnSuccess) {
				if (nas.sendRequestSync(node, port, kIOQcomNasGetServingSystem, NULL, 0u, resp, 1024u, &rlen, 2000u) == kIOReturnSuccess) {
					IOQcomBbNasServing ns;
					memset(&ns, 0, sizeof(ns));
					if (ioQcomBbDecodeNasServingSystem(resp, rlen, &ns) && ns.ok) {
						reg = ns.regState; cs = ns.csAttach; ps = ns.psAttach; rif = ns.radioIf;
					}
					const uint8_t *pv = NULL; uint16_t pl = 0u;
					if (IOQcomQmiTlvReader(resp, rlen).find(0x12u, &pv, &pl) && pv && pl >= 4u) {
						mcc = (uint16_t)pv[0] | ((uint16_t)pv[1] << 8);
						mnc = (uint16_t)pv[2] | ((uint16_t)pv[3] << 8);
					}
				}
				if (nas.sendRequestSync(node, port, 0x004du, NULL, 0u, resp, 1024u, &rlen, 2000u) == kIOReturnSuccess) {
					IOQcomQmiTlvReader rd(resp, rlen);
					const uint8_t *v = NULL; uint16_t l = 0u;
					if (rd.find(0x14u, &v, &l) && v && l >= 2u) { lteSrv = v[0]; lteDom = v[1]; }
					if (rd.find(0x19u, &v, &l) && v && l >= 16u) {
						/* lte_sys_info: [0]=dom_valid,[1]=dom,[2]=cap_valid,[3]=cap,[4]=roam_valid,[5]=roam,... */
						if (v[2]) lteCap = v[3];
						if (v[4]) lteRoam = v[5];
						if (l >= 29u && v[26]) tac = (uint16_t)v[27] | ((uint16_t)v[28] << 8);
					}
					if (rd.find(0x25u, &v, &l) && v && l >= 8u) { simRejDom = v[0]; simRejCause = v[4]; }
				}
				if (nas.sendRequestSync(node, port, 0x004fu, NULL, 0u, resp, 1024u, &rlen, 2000u) == kIOReturnSuccess) {
					IOQcomQmiTlvReader rd(resp, rlen);
					const uint8_t *v = NULL; uint16_t l = 0u;
					if (rd.find(0x14u, &v, &l) && v && l >= 6u) {
						lteRssi = (int8_t)v[0];
						lteRsrp = (int16_t)((uint16_t)v[2] | ((uint16_t)v[3] << 8));
						lteSnr  = (int16_t)((uint16_t)v[4] | ((uint16_t)v[5] << 8));
					}
				}
				if (nas.sendRequestSync(node, port, 0x0034u, NULL, 0u, resp, 1024u, &rlen, 2000u) == kIOReturnSuccess) {
					IOQcomQmiTlvReader rd(resp, rlen);
					(void)rd.readU16(0x11u, &modePref);
					const uint8_t *v = NULL; uint16_t l = 0u;
					if (rd.find(0x14u, &v, &l) && v && l >= 1u) netSel = v[0];
				}
				nas.close();
			}
		}
	}
	if (resp) IOFreeData(resp, 1024u);
	if (qrtr) qrtr->release();

	snprintf(out, sizeof(out),
	    "op=%u imei=%u pgw=%#x apps=[%s] reg=%u cs=%u ps=%u rif=%u plmn=%u-%u lte=%u/%u/%u/%u tac=%#x rej=%u/%u sig=%d/%d/%d pref=%#x/%u",
	    (unsigned)opMode, imeiLen, (unsigned)pgw, appDump,
	    (unsigned)reg, (unsigned)cs, (unsigned)ps, (unsigned)rif,
	    (unsigned)mcc, (unsigned)mnc, (unsigned)lteSrv, (unsigned)lteDom,
	    (unsigned)lteCap, (unsigned)lteRoam, (unsigned)tac,
	    (unsigned)simRejDom, (unsigned)simRejCause,
	    (int)lteRssi, (int)lteRsrp, (int)lteSnr,
	    (unsigned)modePref, (unsigned)netSel);
	return SYSCTL_OUT(req, out, strlen(out) + 1u);
}

SYSCTL_PROC(_debug, OID_AUTO, sweet_bb_live,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_bb_live, "A",
    "MH2LM on-demand read-only DMS/NAS RF and registration probe");
#endif

/* ---- IOService Lifecycle ---- */

bool
IOQcomPIL::start(IOService *provider)
{
	if (!provider || !IOService::start(provider)) return false;
	fSuperStarted = true;

	uint32_t abi = 0u;
	if (!pilReadU32Prop(provider, "sweet,pil-abi", &abi) || abi != kIOQcomPilAbiVersion) {
		SWEET_LOG_ERROR("SWEET PIL: planID=P0 phase=start result=%d detail=invalid-abi\n",
		    kIOReturnBadArgument);
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	/* sweetpil=0 disabled, 1 P0 dry-run, 2 P0+P3+P1 ADSP, 3 P0+P3+P1 ADSP + P4 MPSS (default). */
	uint32_t mode = 3u;
	(void)PE_parse_boot_argn("sweetpil", &mode, sizeof(mode));
	uint32_t p3Mode = 1u;
	(void)PE_parse_boot_argn("sweetp3", &p3Mode, sizeof(p3Mode));
	uint32_t bbMode = 2u; /* 0=off, 1=B0 probe only, 2=B1 control bridge (default), 3=full data */
	(void)PE_parse_boot_argn("sweetbb", &bbMode, sizeof(bbMode));
	fMode = mode;
	fBbMode = bbMode;
	fP3Enabled = (p3Mode != 0u);
	if (mode == 0u) {
		SWEET_LOG_INFO("SWEET PIL: planID=P0 phase=start result=0 detail=boot-arg-disabled writes=0\n");
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	fLock = IOLockAlloc();
	fSysmonIndLock = IOSimpleLockAlloc();
	fDryRunCall = thread_call_allocate(&IOQcomPIL::dryRunWorkTrampoline, (thread_call_param_t)this);
	fBbProbeCall = thread_call_allocate(&IOQcomPIL::bbProbeDelayedTrampoline, (thread_call_param_t)this);
	fBandClampCall = thread_call_allocate(&IOQcomPIL::bandClampTrampoline, (thread_call_param_t)this);
	fModemSsrCall = thread_call_allocate(&IOQcomPIL::modemSsrTrampoline, (thread_call_param_t)this);
	if (!fLock || !fSysmonIndLock || !fDryRunCall || !fBbProbeCall || !fBandClampCall || !fModemSsrCall) {
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}
#if !defined(SWEET_PIL_HOST_TEST)
	/* Pre-allocate one reusable 32 KiB <4 GiB DMA buffer early while low RAM is free so MPSS SSR never OOMs. */
	{
		void *va = NULL, *h = NULL;
		uint64_t pa = 0ULL;
		(void)allocMdtDma(32768u, &va, &pa, &h);
	}
#endif

	if (sSlot.isOwned()) {
		SWEET_LOG_WARN("SWEET PIL: planID=P0 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	provider->retain();
	fProvider = provider;
	parseAdtCarveouts(provider);

	IOLockLock(fLock);
	fReady = true;
	IOLockUnlock(fLock);

	if (!sSlot.publish(this)) {
		shutdown();
		SWEET_LOG_WARN("SWEET PIL: planID=P0 phase=start result=%d detail=already-owned\n",
		    kIOReturnBusy);
		releaseResources();
		IOService::stop(provider);
		fSuperStarted = false;
		return false;
	}

	if (sweet_ufs_ctrl_register_ready_callback(&IOQcomPIL::ufsReadyTrampoline, this) == 0) {
		fUfsCbRegistered = true;
	}

	setProperty("SweetPilABI", (unsigned long long)kIOQcomPilAbiVersion, 32);
	setProperty("SweetPilMode", (unsigned long long)fMode, 32);
#if !defined(SWEET_PIL_HOST_TEST)
	static IOPMPowerState kPilPowerStates[2] = {
		{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
		{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable,
		  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
	};
	if (IOService *pmParent = provider->inPlane(gIOPowerPlane) ? provider : getPMRootDomain()) {
		PMinit();
		pmParent->joinPMtree(this);
		if (registerPowerDriver(this, kPilPowerStates, 2u) == kIOReturnSuccess) {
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

#if !defined(SWEET_PIL_HOST_TEST)
IOReturn
IOQcomPIL::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
	(void)whatDevice;
	if (powerStateOrdinal >= 2u) return kIOPMNoSuchState;
	if (fLock) {
		IOLockLock(fLock);
		fPmPowerState = (uint32_t)powerStateOrdinal;
		IOLockUnlock(fLock);
	}
	/* Keep DSP/MPSS alive during normal screen-off sleep for cellular/VoLTE paging;
	 * platform halt/restart calls sweet_pil_shutdown_all() explicitly. */
	return kIOPMAckImplied;
}
#endif

void
IOQcomPIL::shutdown(void)
{
	sSlot.unpublish(this);
	__atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
	if (fUfsCbRegistered) {
		sweet_ufs_ctrl_unregister_ready_callback(&IOQcomPIL::ufsReadyTrampoline, this);
		fUfsCbRegistered = false;
	}
#if !defined(SWEET_PIL_HOST_TEST)
	if (fPmInitialized) {
		fPmInitialized = false;
		PMstop();
	}
#endif
	if (fLock) {
		IOLockLock(fLock);
		fReady = false;
		IOLockUnlock(fLock);
	}
	if (fModemSmp2pRegistered) {
		IOQcomSMP2P *smp2p = IOQcomSMP2P::copyController();
		if (smp2p) {
			(void)smp2p->unregisterInboundCallback(kIOQcomSmp2pEdgeMpss,
			    &IOQcomPIL::modemSmp2pTrampoline, this);
			smp2p->release();
		}
		fModemSmp2pRegistered = false;
	}
	if (fDryRunCall) {
		thread_call_cancel_wait(fDryRunCall);
	}
	if (fBbProbeCall) {
		thread_call_cancel_wait(fBbProbeCall);
	}
	if (fBandClampCall) {
		thread_call_cancel_wait(fBandClampCall);
	}
#if !defined(SWEET_PIL_HOST_TEST)
	if (fSysmonIndLock) {
		IOInterruptState saved = IOSimpleLockLockDisableInterrupt(fSysmonIndLock);
		thread_wakeup((event_t)&fSysmonIndWaitChan);
		IOSimpleLockUnlockEnableInterrupt(fSysmonIndLock, saved);
	}
#endif
	if (fModemSsrCall) {
		thread_call_cancel_wait(fModemSsrCall);
	}
#if !defined(SWEET_PIL_HOST_TEST)
	if (fAdspSysmonCli) {
		IOQcomQmiClient *cli = fAdspSysmonCli;
		fAdspSysmonCli = NULL;
		cli->close();
		cli->~IOQcomQmiClient();
		IODelete(cli, IOQcomQmiClient, 1u);
	}
#endif
}

void
IOQcomPIL::releaseResources(void)
{
	if (fUfsCbRegistered) {
		sweet_ufs_ctrl_unregister_ready_callback(&IOQcomPIL::ufsReadyTrampoline, this);
		fUfsCbRegistered = false;
	}
#if !defined(SWEET_PIL_HOST_TEST)
	if (fPmInitialized) {
		fPmInitialized = false;
		PMstop();
	}
#endif
	if (fDryRunCall) {
		thread_call_cancel_wait(fDryRunCall);
		thread_call_free(fDryRunCall);
		fDryRunCall = NULL;
	}
	if (fBbProbeCall) {
		thread_call_cancel_wait(fBbProbeCall);
		thread_call_free(fBbProbeCall);
		fBbProbeCall = NULL;
	}
	if (fBandClampCall) {
		thread_call_cancel_wait(fBandClampCall);
		thread_call_free(fBandClampCall);
		fBandClampCall = NULL;
	}
	if (fModemSsrCall) {
		thread_call_cancel_wait(fModemSsrCall);
		thread_call_free(fModemSsrCall);
		fModemSsrCall = NULL;
	}
#if !defined(SWEET_PIL_HOST_TEST)
	if (fAdspSysmonCli) {
		IOQcomQmiClient *cli = fAdspSysmonCli;
		fAdspSysmonCli = NULL;
		cli->close();
		cli->~IOQcomQmiClient();
		IODelete(cli, IOQcomQmiClient, 1u);
	}
#endif
	if (fSysmonIndLock) {
		IOSimpleLockFree(fSysmonIndLock);
		fSysmonIndLock = NULL;
	}
	if (fCachedMdtHandle) {
		freeMdtDma(fCachedMdtHandle);
		fCachedMdtHandle = NULL;
		fCachedMdtVa     = NULL;
		fCachedMdtPa     = 0ULL;
		fCachedMdtCap    = 0u;
	}
#if !defined(SWEET_PIL_HOST_TEST)
	if (fModemServices) {
		fModemServices->stopServices();
		fModemServices->release();
		fModemServices = NULL;
	}
#endif
	if (fRpmh) {
		if (fRpmhClient != 0ULL) {
			(void)fRpmh->detachConsumer(fRpmhClient);
			fRpmhClient = 0ULL;
		}
		fRpmh->release();
		fRpmh = NULL;
	}
	if (fProvider) { fProvider->release(); fProvider = NULL; }
	if (fLock) { IOLockFree(fLock); fLock = NULL; }
}

bool
IOQcomPIL::willTerminate(IOService *provider, IOOptionBits options)
{
	shutdown();
	return IOService::willTerminate(provider, options);
}

void
IOQcomPIL::stop(IOService *provider)
{
	shutdown();
	releaseResources();
	if (fSuperStarted) {
		fSuperStarted = false;
		IOService::stop(provider);
	}
}

void
IOQcomPIL::free(void)
{
	shutdown();
	releaseResources();
	IOService::free();
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
