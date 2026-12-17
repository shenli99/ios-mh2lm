/*
 * Qualcomm SM8150 MPSS Host Companion Services (P3):
 *   PD-Mapper (64:0x101) + RMTFS (14:1) + TFTP (4096:1).
 */
#include "IOQcomModemServices.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <string.h>
#include "IOQcomPIL.h"
#include "IOQcomSCM.h"
#include "IOQcomUFS.h"
#define SWEET_LOG_SINK IOLog
#include "../../../bsd/dev/sweet_log_level.h"

#if !defined(SWEET_P3_HOST_TEST)
extern "C" void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);
#endif

namespace {

static inline uint16_t
p3Le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
p3Le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void
p3PutLe16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void
p3PutLe32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

/*
 * Strict QMI TLV finder:
 *   - Validates that the ENTIRE TLV stream [0..tlvLen) parses cleanly with no
 *     truncated headers or trailing garbage.
 *   - Rejects duplicate occurrences of `wantType`.
 *   - Sets `*malformedOut = true` on any framing error or duplicate `wantType`.
 */
static const uint8_t *
p3FindUniqueTlv(const uint8_t *tlvData, uint32_t tlvLen, uint8_t wantType,
    uint16_t *lenOut, bool *malformedOut)
{
	if (lenOut) *lenOut = 0u;
	if (malformedOut) *malformedOut = false;
	if (!tlvData && tlvLen > 0u) {
		if (malformedOut) *malformedOut = true;
		return NULL;
	}

	const uint8_t *found = NULL;
	uint16_t foundLen = 0u;
	uint32_t pos = 0u;
	while (pos < tlvLen) {
		if (tlvLen - pos < 3u) {
			if (malformedOut) *malformedOut = true;
			return NULL;
		}
		uint8_t  type = tlvData[pos];
		uint16_t flen = p3Le16(tlvData + pos + 1u);
		if ((uint32_t)flen > tlvLen - pos - 3u) {
			if (malformedOut) *malformedOut = true;
			return NULL;
		}
		if (type == wantType) {
			if (found != NULL) {
				if (malformedOut) *malformedOut = true;
				return NULL;
			}
			found = tlvData + pos + 3u;
			foundLen = flen;
		}
		pos += 3u + (uint32_t)flen;
	}
	if (lenOut) *lenOut = foundLen;
	return found;
}

struct RmtfsPartDesc {
	const char *ufsPartName;
	const char *rmtfsPath;
};

static const RmtfsPartDesc kRmtfsParts[kIOQcomRmtfsFileCount] = {
	{ "modemst1", "/boot/modem_fs1" },
	{ "modemst2", "/boot/modem_fs2" },
	{ "fsg",      "/boot/modem_fsg" },
	{ "fsc",      "/boot/modem_fsc" },
};

static const char *const kPdJsnFiles[] = {
	"image/modemr.jsn",
	"image/modemsr.jsn",
	"image/modemua.jsn",
	"image/adspr.jsn",
	"image/adspua.jsn",
	"image/cdspr.jsn",
	"image/slpir.jsn",
};

struct StaticPdMap {
	const char *service;
	const char *domain;
	uint32_t    instanceId;
};

static const StaticPdMap kStaticSm8150PdMap[] = {
	{ "tms/servreg",       "msm/adsp/root_pd",    74u  },
	{ "tms/servreg",       "msm/adsp/audio_pd",   74u  },
	{ "avs/audio",         "msm/adsp/audio_pd",   74u  },
	{ "tms/servreg",       "msm/cdsp/root_pd",    76u  },
	{ "tms/servreg",       "msm/modem/root_pd",   180u },
	{ "tms/pdr_enabled",   "msm/modem/root_pd",   180u },
	{ "gps/gps_service",   "msm/modem/root_pd",   180u },
	{ "kernel/elf_loader", "msm/modem/wlan_pd",   180u },
	{ "tms/servreg",       "msm/modem/wlan_pd",   180u },
	{ "wlan/fw",           "msm/modem/wlan_pd",   180u },
	{ "tms/servreg",       "msm/slpi/root_pd",    90u  },
	{ "tms/servreg",       "msm/slpi/sensor_pd",  90u  },
};

struct RmtfsDmaHandle {
	IOBufferMemoryDescriptor *bufDesc;
	IOMemoryDescriptor       *wcombDesc;
	IOMemoryMap              *wcombMap;
	uint32_t                  guardBytes;
	uint32_t                  payloadBytes;
};

/* Minimal bounded JSON helpers for Qualcomm servreg *.jsn parsing. */
static void
jsnSkipWs(const char *s, uint32_t len, uint32_t *pos)
{
	while (*pos < len) {
		char c = s[*pos];
		if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
			(*pos)++;
		} else {
			break;
		}
	}
}

static bool
jsnReadString(const char *s, uint32_t len, uint32_t *pos, char *out, uint32_t outCap)
{
	jsnSkipWs(s, len, pos);
	if (*pos >= len || s[*pos] != '"') return false;
	(*pos)++;
	uint32_t outLen = 0u;
	while (*pos < len) {
		char c = s[(*pos)++];
		if (c == '"') {
			if (out && outCap > 0u) out[outLen] = '\0';
			return true;
		}
		if (c == '\\') {
			if (*pos >= len) return false;
			c = s[(*pos)++];
		}
		if (out && outCap > 0u && outLen + 1u < outCap) {
			out[outLen++] = c;
		}
	}
	return false;
}

static bool
jsnReadU32(const char *s, uint32_t len, uint32_t *pos, uint32_t *out)
{
	jsnSkipWs(s, len, pos);
	if (*pos >= len) return false;
	bool negative = false;
	if (s[*pos] == '-') {
		negative = true;
		(*pos)++;
	}
	if (*pos >= len || s[*pos] < '0' || s[*pos] > '9') return false;
	uint64_t val = 0ULL;
	while (*pos < len && s[*pos] >= '0' && s[*pos] <= '9') {
		val = val * 10ULL + (uint64_t)(s[*pos] - '0');
		if (val > 0xffffffffULL) val = 0xffffffffULL;
		(*pos)++;
	}
	if (out) *out = negative ? 0u : (uint32_t)val;
	return true;
}

static bool
jsnSkipValue(const char *s, uint32_t len, uint32_t *pos, uint32_t depth)
{
	if (depth > 16u) return false;
	jsnSkipWs(s, len, pos);
	if (*pos >= len) return false;
	char c = s[*pos];
	if (c == '"') {
		return jsnReadString(s, len, pos, NULL, 0u);
	}
	if (c == '{' || c == '[') {
		char closeCh = (c == '{') ? '}' : ']';
		(*pos)++;
		jsnSkipWs(s, len, pos);
		if (*pos < len && s[*pos] == closeCh) {
			(*pos)++;
			return true;
		}
		while (*pos < len) {
			if (c == '{') {
				if (!jsnReadString(s, len, pos, NULL, 0u)) return false;
				jsnSkipWs(s, len, pos);
				if (*pos >= len || s[*pos] != ':') return false;
				(*pos)++;
			}
			if (!jsnSkipValue(s, len, pos, depth + 1u)) return false;
			jsnSkipWs(s, len, pos);
			if (*pos >= len) return false;
			if (s[*pos] == ',') { (*pos)++; continue; }
			if (s[*pos] == closeCh) { (*pos)++; return true; }
			return false;
		}
		return false;
	}
	while (*pos < len) {
		char ch = s[*pos];
		if (ch == ',' || ch == '}' || ch == ']' ||
		    ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
			break;
		}
		(*pos)++;
	}
	return true;
}

static bool
p3SanitizeModemImagePath(const char *tftpPath, char *fatPathOut, size_t fatPathCap)
{
	if (!tftpPath || !fatPathOut || fatPathCap < 16u) return false;
	const char *p = tftpPath;
	if (*p == '/') p++;

	static const char kPrefix[] = "readonly/firmware/image/";
	size_t prefixLen = sizeof(kPrefix) - 1u;
	if (strncmp(p, kPrefix, prefixLen) != 0) return false;

	const char *rel = p + prefixLen;
	if (rel[0] == '\0') return false;

	size_t relLen = strlen(rel);
	if (relLen == 0u || relLen > 128u) return false;

	/* Reject path traversal, backslashes, non-printable chars, empty components. */
	bool atSegStart = true;
	for (size_t i = 0u; i < relLen; ++i) {
		unsigned char c = (unsigned char)rel[i];
		if (c < 0x20u || c > 0x7eu || c == '\\') return false;
		if (c == '/') {
			if (atSegStart) return false; /* double slash or leading slash */
			atSegStart = true;
			continue;
		}
		if (atSegStart && c == '.') {
			if (i + 1u == relLen || rel[i + 1u] == '/' ||
			    (rel[i + 1u] == '.' && (i + 2u == relLen || rel[i + 2u] == '/'))) {
				return false;
			}
		}
		atSegStart = false;
	}
	if (atSegStart) return false; /* trailing slash */

	int n = snprintf(fatPathOut, fatPathCap, "image/%s", rel);
	return n > 6 && (size_t)n < fatPathCap;
}

static bool
p3IsAllowedTftpScratchPath(const char *normPath)
{
	if (!normPath || !normPath[0]) return false;
	size_t n = strnlen(normPath, kIOQcomTftpMaxScratchPath);
	if (n == 0u || n >= kIOQcomTftpMaxScratchPath) return false;
	if (strcmp(normPath, "readwrite/server_check.txt") == 0 ||
	    strcmp(normPath, "readwrite/mcfg.tmp") == 0) {
		return true;
	}
	/* B0: Allow Qualcomm MCFG RAM scratch files (readwrite/mcfg_sw*, readwrite/mcfg_hw*)
	 * while strictly rejecting arbitrary unauthorized paths and traversal. */
	static const char kMcfgSw[] = "readwrite/mcfg_sw";
	static const char kMcfgHw[] = "readwrite/mcfg_hw";
	if (strncmp(normPath, kMcfgSw, sizeof(kMcfgSw) - 1u) != 0 &&
	    strncmp(normPath, kMcfgHw, sizeof(kMcfgHw) - 1u) != 0) {
		return false;
	}
	bool atSegStart = true;
	for (size_t i = 0u; i < n; ++i) {
		char c = normPath[i];
		if ((unsigned char)c < 0x20u || (unsigned char)c > 0x7eu || c == '\\') return false;
		if (c == '/') {
			if (atSegStart) return false;
			atSegStart = true;
			continue;
		}
		if (atSegStart && c == '.') {
			if (i + 1u == n || normPath[i + 1u] == '/' ||
			    (normPath[i + 1u] == '.' && (i + 2u == n || normPath[i + 2u] == '/'))) {
				return false;
			}
		}
		atSegStart = false;
	}
	return !atSegStart;
}

static bool
p3ParseDecimalU64(const char *s, uint64_t *out)
{
	if (!s || !s[0] || !out) return false;
	uint64_t v = 0ULL;
	for (const char *c = s; *c; ++c) {
		if (*c < '0' || *c > '9') return false;
		uint64_t d = (uint64_t)(*c - '0');
		if (v > (UINT64_MAX - d) / 10ULL) return false;
		v = v * 10ULL + d;
	}
	*out = v;
	return true;
}

} /* anonymous namespace */

OSDefineMetaClassAndStructors(IOQcomModemServices, OSObject);

bool
IOQcomModemServices::init(void)
{
	if (!OSObject::init()) return false;
	fLock = NULL;
	fPil = NULL;
	fQrtr = NULL;
	fStarted = false;
	fStopping = false;

	fPdUp = false;
	fPdFromJsn = false;
	fPdJsnFiles = 0u;
	fPdEntries = NULL;
	fPdEntryCount = 0u;
	fPdLookups = 0u;

	fRmtfsUp = false;
	fRmtfsGranted = false;
	fRmtfsDmaHandle = NULL;
	fRmtfsPhys = 0ULL;
	fRmtfsVa = NULL;
	fRmtfsDmaSize = 0u;
	memset(fRmtfsFiles, 0, sizeof(fRmtfsFiles));
	fRmtfsLoadedMask = 0u;
	fRmtfsTotalEfsBytes = 0u;
	fRmtfsReads = 0u;
	fRmtfsWrites = 0u;
	fRmtfsErrors = 0u;

	fTftpUp = false;
	fTftpListenPort = 0u;
	fTftpWlanMdspFound = false;
	fTftpReads = 0u;
	fTftpWrites = 0u;
	fTftpErrors = 0u;
	fTftpRejectLogged = 0u;
	fTftpOptIgnoredLogged = 0u;
	fTftpRrqLogged = 0u;
	memset(fTftpScratch, 0, sizeof(fTftpScratch));
	strlcpy(fTftpScratch[0].path, "readwrite/server_check.txt", kIOQcomTftpMaxScratchPath);
	fTftpScratch[0].used = true;
	strlcpy(fTftpScratch[1].path, "readwrite/mcfg.tmp", kIOQcomTftpMaxScratchPath);
	fTftpScratch[1].used = true;
	memset(fTftpSessions, 0, sizeof(fTftpSessions));
	for (uint32_t i = 0u; i < kIOQcomTftpMaxSessions; ++i) {
		fTftpTags[i].self = this;
		fTftpTags[i].slotIdx = i;
	}
	return true;
}

void
IOQcomModemServices::free(void)
{
	stopServices();
	OSObject::free();
}

/* ---- Virtual Platform Hooks ---- */

IOReturn
IOQcomModemServices::allocRmtfsDma(uint32_t payloadBytes, uint32_t guardBytes,
    uint64_t *physOut, void **vaOut, void **handleOut)
{
	if (payloadBytes == 0u || (payloadBytes & 0xfffu) != 0u ||
	    (guardBytes & 0xfffu) != 0u || !physOut || !vaOut || !handleOut) {
		return kIOReturnBadArgument;
	}
#if !defined(SWEET_P3_HOST_TEST)
	uint64_t totalBytes = (uint64_t)payloadBytes + 2ULL * (uint64_t)guardBytes;
	if (totalBytes > 0x01000000ULL) return kIOReturnBadArgument;

	IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone,
	    (mach_vm_size_t)totalBytes, 0x00000000FFFFC000ULL);
	if (!buf) return kIOReturnNoMemory;
	if (buf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		buf->release();
		return kIOReturnIOError;
	}
	void *cachedVa = buf->getBytesNoCopy();
	IOByteCount segLen = 0u;
	uint64_t basePa = (uint64_t)buf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
	if (!cachedVa || basePa == 0ULL || (uint64_t)segLen < totalBytes ||
	    (basePa & 0x3fffULL) != 0ULL || basePa + totalBytes > 0x100000000ULL) {
		buf->complete(kIODirectionInOut);
		buf->release();
		return kIOReturnNoMemory;
	}

	uint64_t payloadPa = basePa + (uint64_t)guardBytes;
	/* Flush and invalidate any cached lines in the kernel alias before mapping WCOMB. */
	FlushPoC_DcacheRegion((vm_offset_t)((uint8_t *)cachedVa + guardBytes), (size_t)payloadBytes);
	memoryBarrier();

	IOMemoryDescriptor *wcombDesc = IOMemoryDescriptor::withPhysicalAddress(
	    (IOPhysicalAddress)payloadPa, (IOByteCount)payloadBytes, kIODirectionInOut);
	if (!wcombDesc) {
		buf->complete(kIODirectionInOut);
		buf->release();
		return kIOReturnNoMemory;
	}
	IOMemoryMap *wcombMap = wcombDesc->map(kIOMapWriteCombineCache);
	if (!wcombMap) {
		wcombDesc->release();
		buf->complete(kIODirectionInOut);
		buf->release();
		return kIOReturnNoMemory;
	}

	RmtfsDmaHandle *h = IONewZero(RmtfsDmaHandle, 1u);
	if (!h) {
		wcombMap->release();
		wcombDesc->release();
		buf->complete(kIODirectionInOut);
		buf->release();
		return kIOReturnNoMemory;
	}
	h->bufDesc      = buf;
	h->wcombDesc    = wcombDesc;
	h->wcombMap     = wcombMap;
	h->guardBytes   = guardBytes;
	h->payloadBytes = payloadBytes;

	void *va = (void *)wcombMap->getVirtualAddress();
	bzero(va, payloadBytes);
	memoryBarrier();

	*physOut   = payloadPa;
	*vaOut     = va;
	*handleOut = h;
	return kIOReturnSuccess;
#else
	(void)payloadBytes; (void)guardBytes;
	*physOut = 0ULL; *vaOut = NULL; *handleOut = NULL;
	return kIOReturnUnsupported;
#endif
}

void
IOQcomModemServices::freeRmtfsDma(void *handle)
{
#if !defined(SWEET_P3_HOST_TEST)
	RmtfsDmaHandle *h = (RmtfsDmaHandle *)handle;
	if (!h) return;
	if (h->wcombMap)  h->wcombMap->release();
	if (h->wcombDesc) h->wcombDesc->release();
	if (h->bufDesc) {
		h->bufDesc->complete(kIODirectionInOut);
		h->bufDesc->release();
	}
	IODelete(h, RmtfsDmaHandle, 1u);
#else
	(void)handle;
#endif
}

IOReturn
IOQcomModemServices::scmAssignRmtfs(uint64_t physAddr, uint32_t sizeBytes, bool grantToMss)
{
	IOQcomSCM *scm = IOQcomSCM::copyController();
	if (!scm) return kIOReturnNotReady;

	IOReturn rc = kIOReturnError;
	if (grantToMss) {
		IOQcomScmVmPerm dst[2] = {
			{ kIOQcomVmHlos,   kIOQcomPermRw },
			{ kIOQcomVmMssMsa, kIOQcomPermRw },
		};
		rc = scm->assignMem(physAddr, (uint64_t)sizeBytes,
		    (1u << kIOQcomVmHlos), dst, 2u);
	} else {
		IOQcomScmVmPerm dst[1] = {
			{ kIOQcomVmHlos, kIOQcomPermRw },
		};
		rc = scm->assignMem(physAddr, (uint64_t)sizeBytes,
		    (1u << kIOQcomVmHlos) | (1u << kIOQcomVmMssMsa), dst, 1u);
	}
	scm->release();
	return rc;
}

IOReturn
IOQcomModemServices::findEfsPartition(const char *partName, uint32_t *sizeBytesOut)
{
	if (!partName || !sizeBytesOut) return kIOReturnBadArgument;
	sweet_ufs_part_info_t info;
	memset(&info, 0, sizeof(info));
	if (sweet_ufs_ctrl_find_partition(partName, 5, &info) != 0) {
		return kIOReturnNotFound;
	}
	uint64_t bytes = info.block_count * (uint64_t)kIOQcomUfsBlockSize;
	if (bytes == 0ULL || bytes > kIOQcomRmtfsMaxPartBytes) {
		return kIOReturnBadArgument;
	}
	*sizeBytesOut = (uint32_t)bytes;
	return kIOReturnSuccess;
}

IOReturn
IOQcomModemServices::readEfsPartition(const char *partName, uint64_t off,
    void *dst, uint32_t len, uint32_t *actualOut)
{
	if (!partName || !dst || len == 0u) return kIOReturnBadArgument;
	uint32_t actual = 0u;
	int err = sweet_ufs_ctrl_read_partition(partName, off, dst, len, &actual);
	if (actualOut) *actualOut = actual;
	if (err != 0 || actual != len) return kIOReturnIOError;
	return kIOReturnSuccess;
}

IOReturn
IOQcomModemServices::statModemFile(const char *relPath, uint32_t *sizeOut)
{
	if (!fPil || !relPath || !sizeOut) return kIOReturnNotReady;
	return fPil->statModemFile(relPath, sizeOut);
}

IOReturn
IOQcomModemServices::readModemFile(const char *relPath, void *dst, uint32_t dstCap,
    uint32_t *actualOut)
{
	if (!fPil || !relPath || !dst) return kIOReturnNotReady;
	return fPil->readModemFile(relPath, dst, dstCap, actualOut);
}

IOReturn
IOQcomModemServices::readModemFileRange(const char *relPath, uint64_t offset, void *dst,
    uint32_t len, uint32_t *actualOut)
{
	if (actualOut) *actualOut = 0u;
	if (!relPath || (!dst && len > 0u)) return kIOReturnBadArgument;
	if (fPil) {
		return fPil->readModemFileRange(relPath, offset, dst, len, actualOut);
	}
	/* Fallback for host tests that override statModemFile/readModemFile without a PIL instance. */
	uint32_t fsz = 0u;
	IOReturn rc = statModemFile(relPath, &fsz);
	if (rc != kIOReturnSuccess) return rc;
	if (offset > (uint64_t)fsz || (uint64_t)len > ((uint64_t)fsz - offset)) {
		return kIOReturnBadArgument;
	}
	if (len == 0u) return kIOReturnSuccess;
	uint8_t *tmp = (uint8_t *)IOMallocData(fsz);
	if (!tmp) return kIOReturnNoMemory;
	uint32_t got = 0u;
	rc = readModemFile(relPath, tmp, fsz, &got);
	if (rc == kIOReturnSuccess && got == fsz) {
		memcpy(dst, tmp + offset, len);
		if (actualOut) *actualOut = len;
	} else {
		rc = (rc == kIOReturnSuccess) ? kIOReturnIOError : rc;
	}
	IOFreeData(tmp, fsz);
	return rc;
}

IOReturn
IOQcomModemServices::forEachModemDirFile(const char *dirPath,
    void (*cb)(void *ctx, const char *name, uint32_t size), void *ctx)
{
	if (!fPil || !dirPath || !cb) return kIOReturnUnsupported;
	return fPil->forEachModemDirFile(dirPath, cb, ctx);
}

uint64_t
IOQcomModemServices::nowUs(void) const
{
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000ULL;
}

void
IOQcomModemServices::memoryBarrier(void) const
{
#if defined(__aarch64__) && !defined(SWEET_P3_HOST_TEST)
	__asm__ volatile("dsb sy" ::: "memory");
#endif
}

/* ---- Trampolines ---- */

void
IOQcomModemServices::pdMapperTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
    uint16_t txnId, uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen)
{
	IOQcomModemServices *self = (IOQcomModemServices *)ctx;
	if (self) self->handlePdMapperRequest(srcNode, srcPort, txnId, msgId, tlvData, tlvLen);
}

void
IOQcomModemServices::rmtfsTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
    uint16_t txnId, uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen)
{
	IOQcomModemServices *self = (IOQcomModemServices *)ctx;
	if (self) self->handleRmtfsRequest(srcNode, srcPort, txnId, msgId, tlvData, tlvLen);
}

void
IOQcomModemServices::tftpListenTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
    const void *data, uint32_t len)
{
	IOQcomModemServices *self = (IOQcomModemServices *)ctx;
	if (self) self->handleTftpRequest(srcNode, srcPort, data, len);
}

void
IOQcomModemServices::tftpSessionTrampoline(void *ctx, uint32_t srcNode, uint32_t srcPort,
    const void *data, uint32_t len)
{
	TftpSlotTag *tag = (TftpSlotTag *)ctx;
	if (tag && tag->self) {
		tag->self->handleTftpSessionPacket(tag->slotIdx, srcNode, srcPort, data, len);
	}
}

/* ---- 1) PD-Mapper (QMI SERVREG_LOC 64:0x101) ---- */

bool
IOQcomModemServices::addPdEntry(const char *service, const char *domain, uint32_t instanceId,
    uint8_t svcDataValid, uint32_t svcData)
{
	if (!fPdEntries || !service || !domain || !service[0] || !domain[0]) return false;
	size_t slen = strlen(service);
	size_t dlen = strlen(domain);
	if (slen > kIOQcomPdMaxNameLen || dlen > kIOQcomPdMaxNameLen) return false;

	for (uint32_t i = 0u; i < fPdEntryCount; ++i) {
		if (strcmp(fPdEntries[i].service, service) == 0 &&
		    strcmp(fPdEntries[i].domain, domain) == 0 &&
		    fPdEntries[i].instanceId == instanceId) {
			return false;
		}
	}
	if (fPdEntryCount >= kIOQcomPdMaxEntries) return false;

	PdEntry &e = fPdEntries[fPdEntryCount++];
	memset(&e, 0, sizeof(e));
	memcpy(e.service, service, slen + 1u);
	memcpy(e.domain, domain, dlen + 1u);
	e.instanceId   = instanceId;
	e.svcDataValid = svcDataValid;
	e.svcData      = svcData;
	return true;
}

uint32_t
IOQcomModemServices::parseServregJson(const char *json, uint32_t jsonLen)
{
	if (!json || jsonLen < 2u || !fPdEntries) return 0u;

	char soc[24] = "msm";
	char dom[32] = "";
	char sub[32] = "";
	uint32_t instId = 0u;
	bool hasDomain = false;

	struct PendingSvc {
		char     provider[32];
		char     service[32];
		uint8_t  dataValid;
		uint32_t data;
	};
	PendingSvc *pending = IONewZero(PendingSvc, 64u);
	if (!pending) return 0u;
	uint32_t pendingCount = 0u;

	uint32_t pos = 0u;
	jsnSkipWs(json, jsonLen, &pos);
	if (pos < jsonLen && json[pos] == '{') {
		pos++;
		while (pos < jsonLen) {
			jsnSkipWs(json, jsonLen, &pos);
			if (pos >= jsonLen || json[pos] == '}') break;
			char key[48] = "";
			if (!jsnReadString(json, jsonLen, &pos, key, sizeof(key))) break;
			jsnSkipWs(json, jsonLen, &pos);
			if (pos >= jsonLen || json[pos] != ':') break;
			pos++;
			jsnSkipWs(json, jsonLen, &pos);

			if (strcmp(key, "sr_domain") == 0 && pos < jsonLen && json[pos] == '{') {
				pos++;
				while (pos < jsonLen) {
					jsnSkipWs(json, jsonLen, &pos);
					if (pos >= jsonLen || json[pos] == '}') { if (pos < jsonLen) pos++; break; }
					char dk[32] = "";
					if (!jsnReadString(json, jsonLen, &pos, dk, sizeof(dk))) break;
					jsnSkipWs(json, jsonLen, &pos);
					if (pos >= jsonLen || json[pos] != ':') break;
					pos++;
					if (strcmp(dk, "soc") == 0) {
						(void)jsnReadString(json, jsonLen, &pos, soc, sizeof(soc));
					} else if (strcmp(dk, "domain") == 0) {
						(void)jsnReadString(json, jsonLen, &pos, dom, sizeof(dom));
					} else if (strcmp(dk, "subdomain") == 0) {
						(void)jsnReadString(json, jsonLen, &pos, sub, sizeof(sub));
					} else if (strcmp(dk, "qmi-instance-id") == 0) {
						(void)jsnReadU32(json, jsonLen, &pos, &instId);
					} else {
						if (!jsnSkipValue(json, jsonLen, &pos, 0u)) break;
					}
					jsnSkipWs(json, jsonLen, &pos);
					if (pos < jsonLen && json[pos] == ',') pos++;
				}
				hasDomain = (dom[0] != '\0' && sub[0] != '\0');
			} else if (strcmp(key, "sr_service") == 0 && pos < jsonLen && json[pos] == '[') {
				pos++;
				while (pos < jsonLen) {
					jsnSkipWs(json, jsonLen, &pos);
					if (pos >= jsonLen || json[pos] == ']') { if (pos < jsonLen) pos++; break; }
					if (json[pos] != '{') {
						if (!jsnSkipValue(json, jsonLen, &pos, 0u)) break;
					} else {
						pos++;
						PendingSvc sv;
						memset(&sv, 0, sizeof(sv));
						while (pos < jsonLen) {
							jsnSkipWs(json, jsonLen, &pos);
							if (pos >= jsonLen || json[pos] == '}') { if (pos < jsonLen) pos++; break; }
							char sk[32] = "";
							if (!jsnReadString(json, jsonLen, &pos, sk, sizeof(sk))) break;
							jsnSkipWs(json, jsonLen, &pos);
							if (pos >= jsonLen || json[pos] != ':') break;
							pos++;
							if (strcmp(sk, "provider") == 0) {
								(void)jsnReadString(json, jsonLen, &pos, sv.provider, sizeof(sv.provider));
							} else if (strcmp(sk, "service") == 0) {
								(void)jsnReadString(json, jsonLen, &pos, sv.service, sizeof(sv.service));
							} else if (strcmp(sk, "service_data_valid") == 0) {
								uint32_t dv = 0u;
								if (jsnReadU32(json, jsonLen, &pos, &dv)) sv.dataValid = (uint8_t)(dv ? 1u : 0u);
							} else if (strcmp(sk, "service_data") == 0) {
								(void)jsnReadU32(json, jsonLen, &pos, &sv.data);
							} else {
								if (!jsnSkipValue(json, jsonLen, &pos, 0u)) break;
							}
							jsnSkipWs(json, jsonLen, &pos);
							if (pos < jsonLen && json[pos] == ',') pos++;
						}
						if (sv.provider[0] != '\0' && sv.service[0] != '\0' && pendingCount < 64u) {
							pending[pendingCount++] = sv;
						}
					}
					jsnSkipWs(json, jsonLen, &pos);
					if (pos < jsonLen && json[pos] == ',') pos++;
				}
			} else {
				if (!jsnSkipValue(json, jsonLen, &pos, 0u)) break;
			}
			jsnSkipWs(json, jsonLen, &pos);
			if (pos < jsonLen && json[pos] == ',') pos++;
		}
	}

	uint32_t added = 0u;
	if (hasDomain && pendingCount > 0u) {
		char fullDomain[kIOQcomPdMaxNameLen + 1u];
		int dn = snprintf(fullDomain, sizeof(fullDomain), "%s/%s/%s", soc, dom, sub);
		if (dn > 0 && (size_t)dn < sizeof(fullDomain)) {
			for (uint32_t i = 0u; i < pendingCount; ++i) {
				char fullSvc[kIOQcomPdMaxNameLen + 1u];
				int sn = snprintf(fullSvc, sizeof(fullSvc), "%s/%s",
				    pending[i].provider, pending[i].service);
				if (sn > 0 && (size_t)sn < sizeof(fullSvc)) {
					if (addPdEntry(fullSvc, fullDomain, instId,
					    pending[i].dataValid, pending[i].data)) {
						added++;
					}
				}
			}
		}
	}

	IODelete(pending, PendingSvc, 64u);
	return added;
}

void
IOQcomModemServices::populateStaticPdEntries(void)
{
	for (size_t i = 0u; i < sizeof(kStaticSm8150PdMap) / sizeof(kStaticSm8150PdMap[0]); ++i) {
		(void)addPdEntry(kStaticSm8150PdMap[i].service, kStaticSm8150PdMap[i].domain,
		    kStaticSm8150PdMap[i].instanceId, 0u, 0u);
	}
}

struct PdJsnScanCtx {
	IOQcomModemServices *self;
	char                *jsnBuf;
	uint32_t             filesLoaded;
};

static bool
p3HasJsnSuffix(const char *name)
{
	if (!name) return false;
	size_t n = strlen(name);
	if (n < 5u) return false;
	auto lower = [](char c) -> char { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; };
	return name[n - 4u] == '.' && lower(name[n - 3u]) == 'j' &&
	       lower(name[n - 2u]) == 's' && lower(name[n - 1u]) == 'n';
}

static void
p3OnModemImageFile(void *ctx, const char *name, uint32_t size)
{
	PdJsnScanCtx *sc = (PdJsnScanCtx *)ctx;
	if (!sc || !sc->self || !sc->jsnBuf || !p3HasJsnSuffix(name)) return;
	if (size == 0u || size >= kIOQcomPdMaxJsnBytes) return;
	char rel[160];
	int n = snprintf(rel, sizeof(rel), "image/%s", name);
	if (n <= 6 || (size_t)n >= sizeof(rel)) return;
	uint32_t got = 0u;
	if (sc->self->readModemFile(rel, sc->jsnBuf, size, &got) == kIOReturnSuccess && got == size) {
		sc->jsnBuf[got] = '\0';
		if (sc->self->parseServregJson(sc->jsnBuf, got) > 0u) {
			sc->filesLoaded++;
		}
	}
}

IOReturn
IOQcomModemServices::startPdMapper(void)
{
	fPdEntries = IONewZero(PdEntry, kIOQcomPdMaxEntries);
	if (!fPdEntries) return kIOReturnNoMemory;
	fPdEntryCount = 0u;
	fPdJsnFiles = 0u;
	fPdFromJsn = false;

	/* Scan ALL *.jsn files in LUN 4 modem_a/image/ (catching modemr, modemsr,
	 * modemuw/wlan_pd, adspr, adspua, cdspr, slpir, slpius, etc.); fall back to
	 * probing the known filenames when directory enumeration is unavailable. */
	char *jsnBuf = (char *)IOMallocData(kIOQcomPdMaxJsnBytes);
	if (jsnBuf) {
		PdJsnScanCtx sc = { this, jsnBuf, 0u };
		IOReturn erc = forEachModemDirFile("image", &p3OnModemImageFile, &sc);
		if (erc == kIOReturnSuccess) {
			fPdJsnFiles = sc.filesLoaded;
		} else {
			for (size_t i = 0u; i < sizeof(kPdJsnFiles) / sizeof(kPdJsnFiles[0]); ++i) {
				uint32_t sz = 0u;
				if (statModemFile(kPdJsnFiles[i], &sz) == kIOReturnSuccess &&
				    sz > 0u && sz < kIOQcomPdMaxJsnBytes) {
					uint32_t got = 0u;
					if (readModemFile(kPdJsnFiles[i], jsnBuf, sz, &got) == kIOReturnSuccess &&
					    got == sz) {
						jsnBuf[got] = '\0';
						if (parseServregJson(jsnBuf, got) > 0u) {
							fPdJsnFiles++;
						}
					}
				}
			}
		}
		IOFreeData(jsnBuf, kIOQcomPdMaxJsnBytes);
	}

	if (fPdEntryCount > 0u) {
		fPdFromJsn = true;
	} else {
		populateStaticPdEntries();
	}

	IOReturn rc = fPdServer.start(kIOQcomP3PdMapperService, kIOQcomP3PdMapperInstance,
	    &IOQcomModemServices::pdMapperTrampoline, this, fQrtr);
	if (rc != kIOReturnSuccess) return rc;
	fPdUp = true;

	SWEET_LOG_INFO(
	    "SWEET P3: planID=P3 phase=pd-mapper result=0 svc=%u inst=%#x port=%u src=%s jsn=%u entries=%u\n",
	    kIOQcomP3PdMapperService, kIOQcomP3PdMapperInstance, fPdServer.localPort(),
	    fPdFromJsn ? "modem_a-jsn" : "static-sm8150", fPdJsnFiles, fPdEntryCount);
	return kIOReturnSuccess;
}

void
IOQcomModemServices::handlePdMapperRequest(uint32_t srcNode, uint32_t srcPort,
    uint16_t txnId, uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen)
{
	if (!fPdUp || !fLock) return;

	uint8_t respBuf[1024];
	IOQcomQmiTlvWriter w(respBuf, (uint32_t)sizeof(respBuf));

	if (msgId == kIOQcomPdMsgPfr) {
		(void)w.putResult(kIOQcomQmiResultSuccess, kIOQcomQmiErrNone);
		(void)fPdServer.sendResponse(srcNode, srcPort, txnId, msgId, w.data(), w.length());
		return;
	}

	if (msgId != kIOQcomPdMsgGetDomainList) {
		(void)w.putResult(kIOQcomQmiResultFailure, kIOQcomQmiErrNotSupported);
		(void)fPdServer.sendResponse(srcNode, srcPort, txnId, msgId, w.data(), w.length());
		return;
	}

	bool badName = false, badOff = false;
	uint16_t nameLen = 0u, offLen = 0u;
	const uint8_t *namePtr = p3FindUniqueTlv(tlvData, tlvLen, 0x01u, &nameLen, &badName);
	const uint8_t *offPtr  = p3FindUniqueTlv(tlvData, tlvLen, 0x10u, &offLen, &badOff);

	bool valid = !badName && !badOff && namePtr != NULL &&
	             nameLen > 0u && nameLen <= kIOQcomPdMaxNameLen &&
	             (offPtr == NULL || offLen == 4u);
	if (valid) {
		for (uint16_t i = 0u; i < nameLen; ++i) {
			if (namePtr[i] < 0x20u || namePtr[i] > 0x7eu) {
				valid = false;
				break;
			}
		}
	}
	if (!valid) {
		(void)w.putResult(kIOQcomQmiResultFailure, kIOQcomQmiErrMalformedMsg);
		(void)fPdServer.sendResponse(srcNode, srcPort, txnId, msgId, w.data(), w.length());
		return;
	}

	uint32_t firstOffset = offPtr ? p3Le32(offPtr) : 0u;
	char svcName[kIOQcomPdMaxNameLen + 1u];
	memcpy(svcName, namePtr, nameLen);
	svcName[nameLen] = '\0';

	IOLockLock(fLock);
	fPdLookups++;
	uint16_t totalMatches = 0u;
	uint8_t  listBuf[896];
	uint32_t listPos = 1u; /* reserve listBuf[0] for count */
	uint8_t  returned = 0u;

	if (fPdEntries) {
		for (uint32_t i = 0u; i < fPdEntryCount; ++i) {
			if (strcmp(fPdEntries[i].service, svcName) != 0) continue;
			uint32_t matchIdx = totalMatches++;
			if (matchIdx < firstOffset) continue;
			size_t dlen = strlen(fPdEntries[i].domain);
			if (dlen > 255u || listPos + 1u + dlen + 4u + 1u + 4u > sizeof(listBuf)) continue;
			listBuf[listPos++] = (uint8_t)dlen;
			memcpy(listBuf + listPos, fPdEntries[i].domain, dlen);
			listPos += (uint32_t)dlen;
			p3PutLe32(listBuf + listPos, fPdEntries[i].instanceId);
			listPos += 4u;
			listBuf[listPos++] = fPdEntries[i].svcDataValid;
			p3PutLe32(listBuf + listPos, fPdEntries[i].svcData);
			listPos += 4u;
			returned++;
		}
	}
	IOLockUnlock(fLock);

	(void)w.putResult(kIOQcomQmiResultSuccess, kIOQcomQmiErrNone);
	(void)w.putU16(0x10u, totalMatches);
	(void)w.putU16(0x11u, 1u); /* db_rev_count */
	if (returned > 0u) {
		listBuf[0] = returned;
		(void)w.putBytes(0x12u, listBuf, (uint16_t)listPos);
	}

	SWEET_LOG_INFO(
	    "SWEET P3: planID=P3 phase=pd-lookup node=%u svc=\"%s\" total=%u off=%u ret=%u\n",
	    srcNode, svcName, (unsigned)totalMatches, firstOffset, (unsigned)returned);
	(void)fPdServer.sendResponse(srcNode, srcPort, txnId, msgId, w.data(), w.length());
}

/* ---- 2) RMTFS (QMI service 14:1, LUN 5 RO snapshots + RAM overlay + SCM assignMem) ---- */

IOReturn
IOQcomModemServices::startRmtfs(void)
{
	/* Step 1: Load LG G8X LUN 5 EFS partitions strictly READ-ONLY into RAM snapshots. */
	fRmtfsLoadedMask = 0u;
	fRmtfsTotalEfsBytes = 0u;
	for (uint32_t i = 0u; i < kIOQcomRmtfsFileCount; ++i) {
		uint32_t partSize = 0u;
		IOReturn frc = findEfsPartition(kRmtfsParts[i].ufsPartName, &partSize);
		if (frc != kIOReturnSuccess || partSize == 0u || partSize > kIOQcomRmtfsMaxPartBytes) {
			SWEET_LOG_WARN("SWEET P3: planID=P3 phase=rmtfs-efs part=%s rc=%d sz=%u\n",
			    kRmtfsParts[i].ufsPartName, frc, partSize);
			continue;
		}
		uint8_t *snap = (uint8_t *)IOMallocData(partSize);
		if (!snap) {
			return kIOReturnNoMemory;
		}
		uint32_t got = 0u;
		IOReturn rrc = readEfsPartition(kRmtfsParts[i].ufsPartName, 0ULL, snap, partSize, &got);
		if (rrc != kIOReturnSuccess || got != partSize) {
			IOFreeData(snap, partSize);
			SWEET_LOG_WARN("SWEET P3: planID=P3 phase=rmtfs-read part=%s rc=%d got=%u/%u\n",
			    kRmtfsParts[i].ufsPartName, rrc, got, partSize);
			continue;
		}
		fRmtfsFiles[i].data = snap;
		fRmtfsFiles[i].size = partSize;
		fRmtfsFiles[i].open = false;
		fRmtfsLoadedMask |= (1u << i);
		fRmtfsTotalEfsBytes += partSize;
	}

	/* Step 2: Allocate 3 MiB <4 GiB guarded WCOMB DMA buffer and assign to HLOS|MSS_MSA. */
	uint64_t phys = 0ULL;
	void *va = NULL;
	void *handle = NULL;
	IOReturn drc = allocRmtfsDma(kIOQcomRmtfsDmaBytes, kIOQcomRmtfsGuardBytes,
	    &phys, &va, &handle);
	if (drc != kIOReturnSuccess || phys == 0ULL || !va ||
	    phys > 0x100000000ULL - kIOQcomRmtfsDmaBytes) {
		SWEET_LOG_ERROR("SWEET P3: planID=P3 phase=rmtfs-dma rc=%d pa=%#llx\n",
		    drc, (unsigned long long)phys);
		return (drc == kIOReturnSuccess) ? kIOReturnNoMemory : drc;
	}
	fRmtfsDmaHandle = handle;
	fRmtfsPhys      = phys;
	fRmtfsVa        = (uint8_t *)va;
	fRmtfsDmaSize   = kIOQcomRmtfsDmaBytes;

	IOReturn arc = scmAssignRmtfs(fRmtfsPhys, fRmtfsDmaSize, true);
	if (arc != kIOReturnSuccess) {
		SWEET_LOG_ERROR(
		    "SWEET P3: planID=P3 phase=rmtfs-assign grant=1 pa=%#llx sz=%#x rc=%d\n",
		    (unsigned long long)fRmtfsPhys, fRmtfsDmaSize, arc);
		return arc;
	}
	fRmtfsGranted = true;

	/* Step 3: Publish QMI RMTFS server (service=14, instance=1). */
	IOReturn src = fRmtfsServer.start(kIOQcomP3RmtfsService, kIOQcomP3RmtfsInstance,
	    &IOQcomModemServices::rmtfsTrampoline, this, fQrtr);
	if (src != kIOReturnSuccess) return src;
	fRmtfsUp = true;

	SWEET_LOG_INFO(
	    "SWEET P3: planID=P3 phase=rmtfs result=0 svc=%u inst=%u port=%u pa=%#llx sz=%#x guard=%#x assign=1 efs-mask=%#x efs-kb=%u disk-writes=0\n",
	    kIOQcomP3RmtfsService, kIOQcomP3RmtfsInstance, fRmtfsServer.localPort(),
	    (unsigned long long)fRmtfsPhys, fRmtfsDmaSize, kIOQcomRmtfsGuardBytes,
	    fRmtfsLoadedMask, fRmtfsTotalEfsBytes / 1024u);
	{
		uint32_t h0 = (fRmtfsFiles[0].data && fRmtfsFiles[0].size >= 4u) ? p3Le32(fRmtfsFiles[0].data) : 0u;
		uint32_t h1 = (fRmtfsFiles[1].data && fRmtfsFiles[1].size >= 4u) ? p3Le32(fRmtfsFiles[1].data) : 0u;
		uint32_t h2 = (fRmtfsFiles[2].data && fRmtfsFiles[2].size >= 4u) ? p3Le32(fRmtfsFiles[2].data) : 0u;
		uint32_t m0 = (fRmtfsFiles[0].data && fRmtfsFiles[0].size >= 0x38u) ? p3Le32(fRmtfsFiles[0].data + 0x2cu) : 0u;
		uint32_t m1 = (fRmtfsFiles[1].data && fRmtfsFiles[1].size >= 0x38u) ? p3Le32(fRmtfsFiles[1].data + 0x2cu) : 0u;
		uint32_t s1_0 = (fRmtfsFiles[0].data && fRmtfsFiles[0].size >= 0x208u) ? p3Le32(fRmtfsFiles[0].data + 0x200u) : 0u;
		SWEET_LOG_INFO(
		    "SWEET P3: planID=B0 phase=rmtfs-head fs1=%#x(%u,m=%#x,s1=%#x) fs2=%#x(%u,m=%#x) fsg=%#x(%u)\n",
		    h0, fRmtfsFiles[0].size, m0, s1_0, h1, fRmtfsFiles[1].size, m1, h2, fRmtfsFiles[2].size);
	}
	return kIOReturnSuccess;
}

static uint32_t sRmtfsIoLogs = 0u;

void
IOQcomModemServices::handleRmtfsRequest(uint32_t srcNode, uint32_t srcPort,
    uint16_t txnId, uint16_t msgId, const uint8_t *tlvData, uint32_t tlvLen)
{
	if (!fRmtfsUp || !fLock) return;

	uint8_t respBuf[64];
	IOQcomQmiTlvWriter w(respBuf, (uint32_t)sizeof(respBuf));

	bool badF1 = false;
	uint16_t f1Len = 0u;
	const uint8_t *f1 = p3FindUniqueTlv(tlvData, tlvLen, 0x01u, &f1Len, &badF1);

	IOLockLock(fLock);
	bool ok = false;
	uint32_t callerId = 0u;

	if (!badF1 && f1 != NULL) {
		if (msgId == kIOQcomRmtfsMsgOpen) {
			for (uint32_t i = 0u; i < kIOQcomRmtfsFileCount; ++i) {
				size_t plen = strlen(kRmtfsParts[i].rmtfsPath);
				if (f1Len == plen &&
				    memcmp(f1, kRmtfsParts[i].rmtfsPath, plen) == 0 &&
				    fRmtfsFiles[i].data != NULL) {
					callerId = i + 1u;
					fRmtfsFiles[i].open = true;
					(void)w.putResult(kIOQcomQmiResultSuccess, kIOQcomQmiErrNone);
					(void)w.putU32(0x10u, callerId);
					ok = true;
					SWEET_LOG_INFO(
					    "SWEET P3: planID=P3 phase=rmtfs-open node=%u path=%s id=%u sz=%u\n",
					    srcNode, kRmtfsParts[i].rmtfsPath, callerId, fRmtfsFiles[i].size);
					break;
				}
			}
		} else if (f1Len == 4u) {
			callerId = p3Le32(f1);
			if (callerId >= 1u && callerId <= kIOQcomRmtfsFileCount &&
			    fRmtfsFiles[callerId - 1u].open &&
			    fRmtfsFiles[callerId - 1u].data != NULL) {
				RmtfsFileSlot &slot = fRmtfsFiles[callerId - 1u];

				if (msgId == kIOQcomRmtfsMsgClose) {
					slot.open = false;
					(void)w.putResult(kIOQcomQmiResultSuccess, kIOQcomQmiErrNone);
					ok = true;
				} else if (msgId == kIOQcomRmtfsMsgAllocBuff) {
					bool badSz = false;
					uint16_t szLen = 0u;
					const uint8_t *szPtr = p3FindUniqueTlv(tlvData, tlvLen, 0x02u, &szLen, &badSz);
					if (!badSz && szPtr && szLen == 4u && fRmtfsGranted) {
						uint32_t reqSz = p3Le32(szPtr);
						if (reqSz > 0u && reqSz <= fRmtfsDmaSize) {
							(void)w.putResult(kIOQcomQmiResultSuccess, kIOQcomQmiErrNone);
							(void)w.putU64(0x10u, fRmtfsPhys);
							ok = true;
						}
					}
				} else if (msgId == kIOQcomRmtfsMsgGetDevError) {
					(void)w.putResult(kIOQcomQmiResultSuccess, kIOQcomQmiErrNone);
					(void)w.putU8(0x10u, 0u);
					ok = true;
				} else if (msgId == kIOQcomRmtfsMsgForceSync) {
					(void)w.putResult(kIOQcomQmiResultSuccess, kIOQcomQmiErrNone);
					ok = true;
				} else if (msgId == kIOQcomRmtfsMsgRwIovec) {
					bool badDir = false, badVec = false, badForce = false;
					uint16_t dirLen = 0u, vecLen = 0u, forceLen = 0u;
					const uint8_t *dirPtr   = p3FindUniqueTlv(tlvData, tlvLen, 0x02u, &dirLen, &badDir);
					const uint8_t *vecPtr   = p3FindUniqueTlv(tlvData, tlvLen, 0x03u, &vecLen, &badVec);
					const uint8_t *forcePtr = p3FindUniqueTlv(tlvData, tlvLen, 0x04u, &forceLen, &badForce);

					bool valid = !badDir && !badVec && !badForce &&
					             fRmtfsGranted && fRmtfsVa != NULL &&
					             dirPtr != NULL && dirLen == 1u && dirPtr[0] <= 1u &&
					             forcePtr != NULL && forceLen == 1u && forcePtr[0] <= 1u &&
					             vecPtr != NULL && vecLen >= 1u && vecPtr[0] != 0u &&
					             (uint32_t)vecLen == 1u + 12u * (uint32_t)vecPtr[0];

					/* Phase 1: Atomically validate EVERY vector before touching any memory. */
					if (valid) {
						uint32_t vcnt = vecPtr[0];
						for (uint32_t vi = 0u; vi < vcnt; ++vi) {
							const uint8_t *v = vecPtr + 1u + 12u * vi;
							uint64_t fileOff = (uint64_t)p3Le32(v) * kIOQcomRmtfsSectorBytes;
							uint64_t dmaAddr = (uint64_t)p3Le32(v + 4u);
							uint64_t nBytes  = (uint64_t)p3Le32(v + 8u) * kIOQcomRmtfsSectorBytes;
							if (fileOff > (uint64_t)slot.size ||
							    nBytes > (uint64_t)slot.size - fileOff ||
							    dmaAddr < fRmtfsPhys ||
							    dmaAddr - fRmtfsPhys > (uint64_t)fRmtfsDmaSize ||
							    nBytes > (uint64_t)fRmtfsDmaSize - (dmaAddr - fRmtfsPhys)) {
								valid = false;
								break;
							}
						}
					}

					/* Phase 2: Execute validated copies strictly against private RAM snapshot. */
					if (valid) {
						uint32_t vcnt = vecPtr[0];
						bool isWrite = (dirPtr[0] == 1u);
						memoryBarrier();
						for (uint32_t vi = 0u; vi < vcnt; ++vi) {
							const uint8_t *v = vecPtr + 1u + 12u * vi;
							uint32_t sector   = p3Le32(v);
							uint64_t dmaOff   = (uint64_t)p3Le32(v + 4u) - fRmtfsPhys;
							uint32_t nSectors = p3Le32(v + 8u);
							size_t   nBytes   = (size_t)nSectors * kIOQcomRmtfsSectorBytes;
							uint8_t *shared   = fRmtfsVa + dmaOff;
							uint8_t *snap     = slot.data + (uint64_t)sector * kIOQcomRmtfsSectorBytes;
							if (isWrite) {
								memcpy(snap, shared, nBytes);
								fRmtfsWrites += nSectors;
							} else {
								memcpy(shared, snap, nBytes);
								fRmtfsReads += nSectors;
							}
							uint32_t li = __atomic_fetch_add(&sRmtfsIoLogs, 1u, __ATOMIC_RELAXED);
							if (li < 10u) {
								if (isWrite && sector == 0u && nBytes >= 0x38u) {
									SWEET_LOG_INFO(
									    "SWEET P3: planID=B0 phase=rmtfs-io idx=%u id=%u dir=1 sec=%u cnt=%u h0=%#x m=%#x ver=%#x\n",
									    li + 1u, callerId, sector, nSectors,
									    p3Le32(snap), p3Le32(snap + 0x2cu), p3Le32(snap + 0x30u));
								} else {
									SWEET_LOG_INFO(
									    "SWEET P3: planID=B0 phase=rmtfs-io idx=%u id=%u dir=%u sec=%u cnt=%u\n",
									    li + 1u, callerId, isWrite ? 1u : 0u, sector, nSectors);
								}
							}
						}
						memoryBarrier();
						(void)w.putResult(kIOQcomQmiResultSuccess, kIOQcomQmiErrNone);
						ok = true;
					}
				}
			}
		}
	}

	if (!ok) {
		fRmtfsErrors++;
		(void)w.putResult(kIOQcomQmiResultFailure, kIOQcomQmiErrInternal);
		SWEET_LOG_WARN(
		    "SWEET P3: planID=P3 phase=rmtfs-reject node=%u msg=%#x id=%u len=%u\n",
		    srcNode, (unsigned)msgId, callerId, tlvLen);
	}
	IOLockUnlock(fLock);

	(void)fRmtfsServer.sendResponse(srcNode, srcPort, txnId, msgId, w.data(), w.length());
}

/* ---- 3) TFTP (QRTR service 4096:1, modem_a RO FAT + 2x 64 KiB RAM scratch) ---- */

IOReturn
IOQcomModemServices::startTftp(void)
{
	/* B0: Lazy-allocate per-file RAM scratch buffers on WRQ commit (0 B wasted at boot,
	 * up to kIOQcomTftpScratchCount x 1 MiB RAM-only, disk-writes=0). */
	for (uint32_t i = 0u; i < kIOQcomTftpScratchCount; ++i) {
		fTftpScratch[i].data = NULL;
		fTftpScratch[i].cap = 0u;
		fTftpScratch[i].size = 0u;
		fTftpScratch[i].exists = false;
		fTftpScratch[i].writing = false;
	}

	/* Probe wlanmdsp.mbn presence read-only on LUN 4 modem_a for telemetry. */
	uint32_t wlanSz = 0u;
	fTftpWlanMdspFound = (statModemFile("image/wlanmdsp.mbn", &wlanSz) == kIOReturnSuccess &&
	                      wlanSz > 0u);

	uint32_t port = 0u;
	IOReturn rc = fQrtr->openPort(&IOQcomModemServices::tftpListenTrampoline, this, &port);
	if (rc != kIOReturnSuccess) return rc;

	rc = fQrtr->publishLocalService(kIOQcomP3TftpService, kIOQcomP3TftpInstance, port);
	if (rc != kIOReturnSuccess) {
		(void)fQrtr->closePort(port);
		return rc;
	}
	fTftpListenPort = port;
	fTftpUp = true;

	SWEET_LOG_INFO(
	    "SWEET P3: planID=P3 phase=tftp result=0 svc=%u inst=%u port=%u wlanmdsp=%u(%uB) scratch=%u disk-writes=0\n",
	    kIOQcomP3TftpService, kIOQcomP3TftpInstance, fTftpListenPort,
	    fTftpWlanMdspFound ? 1u : 0u, wlanSz, kIOQcomTftpScratchCount);
	return kIOReturnSuccess;
}

void
IOQcomModemServices::sendTftpError(uint32_t fromPort, uint32_t node, uint32_t port, uint8_t code)
{
	if (!fQrtr || fromPort == 0u) return;
	const uint8_t msg[] = { 0u, 5u, 0u, code, 'e', 'r', 'r', 0u };
	(void)fQrtr->send(fromPort, node, port, msg, (uint32_t)sizeof(msg));
}

void
IOQcomModemServices::logTftpReject(uint32_t srcNode, uint8_t op, uint8_t errCode,
    const char *reason, const char *path)
{
	uint32_t idx = __atomic_fetch_add(&fTftpRejectLogged, 1u, __ATOMIC_RELAXED);
	if (idx >= kIOQcomTftpMaxRejectLogs) return;
	char safePath[96];
	size_t n = 0u;
	if (path) {
		while (path[n] && n + 1u < sizeof(safePath)) {
			unsigned char c = (unsigned char)path[n];
			safePath[n] = (c >= 0x20u && c <= 0x7eu && c != '"') ? (char)c : '?';
			n++;
		}
	}
	safePath[n] = '\0';
	SWEET_LOG_INFO(
	    "SWEET P3: planID=W0 phase=tftp-reject idx=%u node=%u op=%u code=%u reason=%s path=\"%s\"\n",
	    idx + 1u, srcNode, (unsigned)op, (unsigned)errCode, reason ? reason : "?", safePath);
}

void
IOQcomModemServices::detachTftpSessionLocked(uint32_t slotIdx, TftpDetachedSession *out)
{
	if (out) memset(out, 0, sizeof(*out));
	if (slotIdx >= kIOQcomTftpMaxSessions) return;
	TftpSession &s = fTftpSessions[slotIdx];
	if (!s.active) return;

	if (out) {
		out->port = s.localPort;
		out->buf  = s.buf;
		out->cap  = s.bufCap;
	}
	if (s.writing && s.scratch) {
		s.scratch->writing = false;
	}
	memset(&s, 0, sizeof(s));
}

void
IOQcomModemServices::finishDetachedSession(const TftpDetachedSession &d)
{
	if (d.port != 0u && fQrtr) {
		(void)fQrtr->closePort(d.port);
	}
	if (d.buf && d.cap > 0u) {
		IOFreeData(d.buf, d.cap);
	}
}

void
IOQcomModemServices::expireTftpSessionsLocked(uint64_t now, TftpDetachedSession *out, uint32_t *outCount)
{
	for (uint32_t i = 0u; i < kIOQcomTftpMaxSessions; ++i) {
		if (fTftpSessions[i].active && now >= fTftpSessions[i].deadlineUs) {
			TftpDetachedSession d;
			detachTftpSessionLocked(i, &d);
			if (out && outCount && *outCount < kIOQcomTftpMaxSessions) {
				out[(*outCount)++] = d;
			}
		}
	}
}

uint32_t
IOQcomModemServices::onModemSsrReset(uint32_t peerNode)
{
	if (!fLock) return 0u;
	TftpDetachedSession detached[kIOQcomTftpMaxSessions];
	uint32_t detachedCount = 0u;

	IOLockLock(fLock);
	for (uint32_t i = 0u; i < kIOQcomTftpMaxSessions; ++i) {
		if (fTftpSessions[i].active && fTftpSessions[i].peerNode == peerNode) {
			TftpDetachedSession d;
			detachTftpSessionLocked(i, &d);
			if (detachedCount < kIOQcomTftpMaxSessions) {
				detached[detachedCount++] = d;
			}
		}
	}
	for (uint32_t i = 0u; i < kIOQcomTftpScratchCount; ++i) {
		fTftpScratch[i].writing = false;
	}
	/* Close stale RMTFS open flags while strictly preserving RAM EFS contents across SSR. */
	for (uint32_t i = 0u; i < kIOQcomRmtfsFileCount; ++i) {
		fRmtfsFiles[i].open = false;
	}
	IOLockUnlock(fLock);

	for (uint32_t i = 0u; i < detachedCount; ++i) {
		finishDetachedSession(detached[i]);
	}
	SWEET_LOG_INFO("SWEET P3: planID=B1 phase=ssr-reset node=%u tftp-reclaimed=%u\n",
	    peerNode, detachedCount);
	return detachedCount;
}

void
IOQcomModemServices::stageTftpWindowLocked(TftpSession *s, TftpStagedWindow *winOut)
{
	if (winOut) memset(winOut, 0, sizeof(*winOut));
	if (!s || !winOut || !s->active || s->writing || !s->buf || !fQrtr) return;

	uint32_t window = s->window;
	if (window > kIOQcomTftpMaxWindow) window = kIOQcomTftpMaxWindow;
	uint32_t blkSz   = s->blockSize;
	uint32_t baseAck = s->acked;

	uint32_t pktCount = 0u;
	uint32_t totalBytes = 0u;
	uint32_t lastBlock = s->sent;
	bool lastSent = s->lastSent;

	for (uint32_t n = 0u; n < window; ++n) {
		uint32_t block = baseAck + n + 1u;
		uint64_t at    = (uint64_t)(block - 1u) * (uint64_t)blkSz;
		if (block > 65535u || at > s->size) break;
		uint32_t take = (uint32_t)(((s->size - at) < (uint64_t)blkSz) ? (s->size - at) : (uint64_t)blkSz);
		winOut->pktLens[pktCount++] = take;
		totalBytes += take;
		lastBlock = block;
		lastSent = (take < blkSz);
		if (lastSent) break;
	}
	if (pktCount == 0u) return;

	uint8_t *slice = NULL;
	if (totalBytes > 0u) {
		slice = (uint8_t *)IOMallocData(totalBytes);
		if (!slice) return;
		uint64_t firstAt = (uint64_t)baseAck * (uint64_t)blkSz;
		memcpy(slice, s->buf + s->offset + firstAt, totalBytes);
	}

	winOut->localPort = s->localPort;
	winOut->peerNode  = s->peerNode;
	winOut->peerPort  = s->peerPort;
	winOut->blkSz     = blkSz;
	winOut->baseBlock = baseAck + 1u;
	winOut->pktCount  = pktCount;
	winOut->slice     = slice;
	winOut->sliceCap  = totalBytes;

	s->sent     = lastBlock;
	s->lastSent = lastSent;
}

void
IOQcomModemServices::sendStagedTftpWindow(TftpStagedWindow *win)
{
	if (!win || win->pktCount == 0u || !fQrtr) {
		if (win && win->slice && win->sliceCap > 0u) {
			IOFreeData(win->slice, win->sliceCap);
			win->slice = NULL;
			win->sliceCap = 0u;
		}
		return;
	}

	uint32_t pktCap = win->blkSz + 4u;
	uint8_t *pkt = (uint8_t *)IOMallocData(pktCap);
	if (pkt) {
		uint32_t off = 0u;
		for (uint32_t n = 0u; n < win->pktCount; ++n) {
			uint32_t block = win->baseBlock + n;
			uint32_t take  = win->pktLens[n];
			pkt[0] = 0u;
			pkt[1] = 3u; /* DATA */
			pkt[2] = (uint8_t)(block >> 8);
			pkt[3] = (uint8_t)(block & 0xffu);
			if (take > 0u && win->slice) {
				memcpy(pkt + 4u, win->slice + off, take);
				off += take;
			}
			IOReturn src = fQrtr->send(win->localPort, win->peerNode, win->peerPort,
			    pkt, take + 4u);
			if (src != kIOReturnSuccess) {
				static uint32_t gTftpDataFail = 0u;
				if (__atomic_fetch_add(&gTftpDataFail, 1u, __ATOMIC_RELAXED) < 8u) {
					SWEET_LOG_WARN(
					    "SWEET P3: planID=W1 phase=tftp-send-fail stage=data block=%u len=%u rc=%d\n",
					    block, take + 4u, src);
				}
				break;
			}
		}
		IOFreeData(pkt, pktCap);
	}
	if (win->slice && win->sliceCap > 0u) {
		IOFreeData(win->slice, win->sliceCap);
		win->slice = NULL;
		win->sliceCap = 0u;
	}
}

void
IOQcomModemServices::handleTftpSessionPacket(uint32_t slotIdx, uint32_t srcNode, uint32_t srcPort,
    const void *data, uint32_t len)
{
	if (slotIdx >= kIOQcomTftpMaxSessions || !data || len < 4u || !fLock) return;
	const uint8_t *bytes = (const uint8_t *)data;
	if (bytes[0] != 0u) return;

	TftpDetachedSession detached;
	memset(&detached, 0, sizeof(detached));
	TftpStagedWindow win;
	memset(&win, 0, sizeof(win));
	bool sendErr = false;
	uint8_t errCode = 0u;
	uint32_t errPort = 0u;
	bool sendAck = false;
	uint32_t ackPort = 0u;
	uint8_t ack[4] = { 0u, 4u, 0u, 0u };

	IOLockLock(fLock);
	TftpSession &s = fTftpSessions[slotIdx];
	if (!s.active || s.peerNode != srcNode || s.peerPort != srcPort) {
		IOLockUnlock(fLock);
		return;
	}
	s.deadlineUs = nowUs() + kIOQcomTftpSessionTimeoutUs;

	/* Peer ERROR (opcode 5) terminates session cleanly. */
	if (bytes[1] == 5u) {
		detachTftpSessionLocked(slotIdx, &detached);
		IOLockUnlock(fLock);
		finishDetachedSession(detached);
		return;
	}

	if (s.writing) {
		/* WRQ DATA (opcode 3). */
		if (bytes[1] != 3u || len - 4u > s.blockSize) {
			IOLockUnlock(fLock);
			return;
		}
		uint32_t block = ((uint32_t)bytes[2] << 8) | (uint32_t)bytes[3];
		if (block == s.sent + 1u) {
			uint64_t at = (uint64_t)(block - 1u) * (uint64_t)s.blockSize;
			uint32_t chunk = len - 4u;
			if (at > kIOQcomTftpScratchCapacity - s.offset ||
			    chunk > kIOQcomTftpScratchCapacity - s.offset - at ||
			    at + chunk > s.bufCap) {
				fTftpErrors++;
				sendErr = true;
				errCode = 3u; /* Disk full */
				errPort = s.localPort;
				detachTftpSessionLocked(slotIdx, &detached);
				IOLockUnlock(fLock);
				sendTftpError(errPort, srcNode, srcPort, errCode);
				finishDetachedSession(detached);
				return;
			}
			if (chunk > 0u) {
				memcpy(s.buf + at, bytes + 4u, chunk);
			}
			s.size = at + chunk;
			s.sent = block;
			s.lastSent = (chunk < s.blockSize);
		} else if (block > s.sent) {
			IOLockUnlock(fLock);
			return;
		}

		sendAck = true;
		ackPort = s.localPort;
		ack[2] = (uint8_t)(s.sent >> 8);
		ack[3] = (uint8_t)(s.sent & 0xffu);

		if (s.lastSent && s.scratch) {
			uint32_t endPos = (uint32_t)(s.offset + s.size);
			uint8_t *oldScratchData = NULL;
			uint32_t oldScratchCap = 0u;
			if (s.offset == 0u) {
				/* Transfer WRQ buffer ownership directly into scratch slot (zero extra alloc/copy). */
				oldScratchData = s.scratch->data;
				oldScratchCap  = s.scratch->cap;
				s.scratch->data = s.buf;
				s.scratch->cap  = s.bufCap;
				s.scratch->size = endPos;
				s.scratch->exists = true;
				s.buf = NULL;
				s.bufCap = 0u;
			} else if (s.scratch->data && endPos <= s.scratch->cap) {
				if (s.size > 0u) {
					memcpy(s.scratch->data + s.offset, s.buf, (size_t)s.size);
				}
				s.scratch->size = (endPos > s.scratch->size) ? endPos : s.scratch->size;
				s.scratch->exists = true;
			}
			fTftpWrites++;
			SWEET_LOG_INFO(
			    "SWEET P3: planID=P3 phase=tftp-wrq-done node=%u path=%s bytes=%u ram-only=1\n",
			    srcNode, s.scratch->path, s.scratch->size);
			detachTftpSessionLocked(slotIdx, &detached);
			if (oldScratchData && oldScratchCap > 0u) {
				/* Free replaced scratch backing outside fLock (detached.buf is NULL here since s.buf moved). */
				detached.buf = oldScratchData;
				detached.cap = oldScratchCap;
			}
		}
		IOLockUnlock(fLock);

		if (sendAck && ackPort != 0u && fQrtr) {
			(void)fQrtr->send(ackPort, srcNode, srcPort, ack, 4u);
		}
		finishDetachedSession(detached);
		return;
	}

	/* RRQ ACK (opcode 4). */
	if (bytes[1] != 4u || len != 4u) {
		IOLockUnlock(fLock);
		return;
	}
	uint32_t ackNum = ((uint32_t)bytes[2] << 8) | (uint32_t)bytes[3];
	if (ackNum < s.acked || ackNum > s.sent) {
		IOLockUnlock(fLock);
		return;
	}
	if (s.lastSent && ackNum == s.sent) {
		uint64_t doneBytes = s.size;
		bool wasModemFile = (s.scratch == NULL);
		fTftpReads++;
		uint32_t totalReads = fTftpReads;
		detachTftpSessionLocked(slotIdx, &detached);
		IOLockUnlock(fLock);
		if (wasModemFile && totalReads <= 16u) {
			SWEET_LOG_INFO(
			    "SWEET P3: planID=W1 phase=tftp-rrq-done node=%u bytes=%llu reads=%u\n",
			    srcNode, (unsigned long long)doneBytes, totalReads);
		}
		finishDetachedSession(detached);
		return;
	}
	s.acked = ackNum;
	stageTftpWindowLocked(&s, &win);
	IOLockUnlock(fLock);

	sendStagedTftpWindow(&win);
}

void
IOQcomModemServices::handleTftpRequest(uint32_t srcNode, uint32_t srcPort,
    const void *data, uint32_t len)
{
	if (!fTftpUp || !fLock || !fQrtr || !data || len < 4u) return;
	const uint8_t *bytes = (const uint8_t *)data;
	if (bytes[0] != 0u) return;

	const uint8_t op = bytes[1];
	bool writing = (op == 2u);
	if (op != 1u && !writing) {
		IOLockLock(fLock);
		fTftpErrors++;
		IOLockUnlock(fLock);
		logTftpReject(srcNode, op, 2u, "bad-op", "");
		sendTftpError(fTftpListenPort, srcNode, srcPort, 2u);
		return;
	}

	/* Heap-allocate field table so we keep kernel stack usage tiny (< 1 KiB). */
	constexpr uint32_t kMaxFields = 14u;
	constexpr uint32_t kFieldCap  = 160u;
	char *fieldsBuf = (char *)IOMallocData(kMaxFields * kFieldCap);
	if (!fieldsBuf) {
		IOLockLock(fLock); fTftpErrors++; IOLockUnlock(fLock);
		logTftpReject(srcNode, op, 0u, "oom-fields", "");
		sendTftpError(fTftpListenPort, srcNode, srcPort, 0u);
		return;
	}
	auto fieldAt = [&](uint32_t idx) -> char * { return fieldsBuf + idx * kFieldCap; };

	/* Parse NUL-terminated strings: filename, mode, and optional key/value pairs. */
	uint32_t count = 0u;
	uint32_t at = 2u;
	while (at < len) {
		uint32_t rem = len - at;
		size_t slen = strnlen((const char *)(bytes + at), rem);
		if (slen == rem || slen >= kFieldCap || count >= kMaxFields) {
			IOFreeData(fieldsBuf, kMaxFields * kFieldCap);
			IOLockLock(fLock); fTftpErrors++; IOLockUnlock(fLock);
			logTftpReject(srcNode, op, 8u, "bad-fields", "");
			sendTftpError(fTftpListenPort, srcNode, srcPort, 8u);
			return;
		}
		memcpy(fieldAt(count), bytes + at, slen + 1u);
		count++;
		at += (uint32_t)slen + 1u;
	}
	if (count < 2u || (count % 2u) != 0u || strcmp(fieldAt(1), "octet") != 0) {
		char rawPath[96];
		size_t rn = count > 0u ? strnlen(fieldAt(0), sizeof(rawPath) - 1u) : 0u;
		if (rn > 0u) memcpy(rawPath, fieldAt(0), rn);
		rawPath[rn] = '\0';
		IOFreeData(fieldsBuf, kMaxFields * kFieldCap);
		IOLockLock(fLock); fTftpErrors++; IOLockUnlock(fLock);
		logTftpReject(srcNode, op, 8u, "bad-mode", rawPath);
		sendTftpError(fTftpListenPort, srcNode, srcPort, 8u);
		return;
	}

	char reqPath[96];
	{
		size_t rn = strnlen(fieldAt(0), sizeof(reqPath) - 1u);
		memcpy(reqPath, fieldAt(0), rn);
		reqPath[rn] = '\0';
	}
	const char *normPath = fieldAt(0) + ((fieldAt(0)[0] == '/') ? 1u : 0u);
	TftpScratchFile *scratch = NULL;
	if (p3IsAllowedTftpScratchPath(normPath)) {
		IOLockLock(fLock);
		for (uint32_t i = 0u; i < kIOQcomTftpScratchCount; ++i) {
			if (fTftpScratch[i].used && strcmp(normPath, fTftpScratch[i].path) == 0) {
				scratch = &fTftpScratch[i];
				break;
			}
		}
		if (!scratch && writing) {
			for (uint32_t i = 0u; i < kIOQcomTftpScratchCount; ++i) {
				if (!fTftpScratch[i].used) {
					strlcpy(fTftpScratch[i].path, normPath, kIOQcomTftpMaxScratchPath);
					fTftpScratch[i].used = true;
					fTftpScratch[i].exists = false;
					fTftpScratch[i].size = 0u;
					scratch = &fTftpScratch[i];
					break;
				}
			}
		}
		IOLockUnlock(fLock);
	}

	uint64_t fileSize = 0ULL;
	char fatPath[160] = "";
	uint8_t *loadedFile = NULL;
	uint32_t loadedCap = 0u;

	if (scratch) {
		IOLockLock(fLock);
		if (!writing && !scratch->exists) {
			fTftpErrors++;
			IOLockUnlock(fLock);
			IOFreeData(fieldsBuf, kMaxFields * kFieldCap);
			logTftpReject(srcNode, op, 1u, "scratch-empty", reqPath);
			sendTftpError(fTftpListenPort, srcNode, srcPort, 1u); /* Not found */
			return;
		}
		fileSize = writing ? (uint64_t)kIOQcomTftpScratchCapacity : (uint64_t)scratch->size;
		IOLockUnlock(fLock);
	} else {
		if (writing) {
			IOFreeData(fieldsBuf, kMaxFields * kFieldCap);
			IOLockLock(fLock); fTftpErrors++; IOLockUnlock(fLock);
			logTftpReject(srcNode, op, 2u, "ro-write", reqPath);
			sendTftpError(fTftpListenPort, srcNode, srcPort, 2u); /* Access violation */
			return;
		}
		if (!p3SanitizeModemImagePath(fieldAt(0), fatPath, sizeof(fatPath))) {
			IOFreeData(fieldsBuf, kMaxFields * kFieldCap);
			IOLockLock(fLock); fTftpErrors++; IOLockUnlock(fLock);
			logTftpReject(srcNode, op, 1u, "bad-path", reqPath);
			sendTftpError(fTftpListenPort, srcNode, srcPort, 1u);
			return;
		}
		uint32_t sz = 0u;
		if (statModemFile(fatPath, &sz) != kIOReturnSuccess ||
		    sz == 0u || sz > kIOQcomTftpMaxReadFileBytes) {
			IOFreeData(fieldsBuf, kMaxFields * kFieldCap);
			IOLockLock(fLock); fTftpErrors++; IOLockUnlock(fLock);
			logTftpReject(srcNode, op, 1u, "not-found", reqPath);
			sendTftpError(fTftpListenPort, srcNode, srcPort, 1u);
			return;
		}
		fileSize = sz;
	}

	/* Parse and validate Qualcomm / RFC 2347 options. */
	uint32_t blockSize  = 512u;
	uint32_t window     = 1u;
	uint32_t timeoutMs  = 1000u;
	uint32_t timeoutSec = 1u;
	uint64_t seek       = 0ULL;
	uint64_t rsize      = 0ULL;
	uint64_t writeSize  = 0ULL;
	uint32_t optMask    = 0u;

	static const char *const kOptNames[7] = {
		"blksize", "wsize", "timeoutms", "tsize", "rsize", "seek", "timeout"
	};

	for (uint32_t i = 2u; i < count; i += 2u) {
		uint32_t opt = 0u;
		while (opt < 7u && strcmp(fieldAt(i), kOptNames[opt]) != 0) ++opt;
		if (opt >= 7u) {
			/* RFC 2347: Unknown options are omitted from OACK rather than aborting WRQ/RRQ. */
			uint32_t ign = __atomic_fetch_add(&fTftpOptIgnoredLogged, 1u, __ATOMIC_RELAXED);
			if (ign < kIOQcomTftpMaxOptIgnoreLogs) {
				SWEET_LOG_INFO(
				    "SWEET P3: planID=B0 phase=tftp-opt-ignored op=%u path=\"%s\" opt=\"%s\" val=\"%s\"\n",
				    (unsigned)op, reqPath, fieldAt(i), fieldAt(i + 1u));
			}
			continue;
		}
		if ((optMask & (1u << opt)) != 0u) {
			IOFreeData(fieldsBuf, kMaxFields * kFieldCap);
			IOLockLock(fLock); fTftpErrors++; IOLockUnlock(fLock);
			logTftpReject(srcNode, op, 8u, "dup-opt", reqPath);
			sendTftpError(fTftpListenPort, srcNode, srcPort, 8u);
			return;
		}
		uint64_t val = 0ULL;
		if (!p3ParseDecimalU64(fieldAt(i + 1u), &val)) {
			IOFreeData(fieldsBuf, kMaxFields * kFieldCap);
			IOLockLock(fLock); fTftpErrors++; IOLockUnlock(fLock);
			logTftpReject(srcNode, op, 8u, "bad-opt-val", reqPath);
			sendTftpError(fTftpListenPort, srcNode, srcPort, 8u);
			return;
		}
		optMask |= (1u << opt);
		bool badOpt = false;
		switch (opt) {
		case 0u: /* blksize */
			if (val < 8ULL || val > 65464ULL) badOpt = true;
			else blockSize = (val > kIOQcomTftpMaxBlockSize) ? kIOQcomTftpMaxBlockSize : (uint32_t)val;
			break;
		case 1u: /* wsize */
			if (val < 1ULL || val > 65535ULL) badOpt = true;
			else window = (val > kIOQcomTftpMaxWindow) ? kIOQcomTftpMaxWindow : (uint32_t)val;
			break;
		case 2u: /* timeoutms */
			if (val < 1ULL || val > 255000ULL) badOpt = true;
			else timeoutMs = (uint32_t)val;
			break;
		case 3u: /* tsize */
			if ((!writing && val != 0ULL) || (writing && val > kIOQcomTftpScratchCapacity)) badOpt = true;
			else writeSize = val;
			break;
		case 4u: /* rsize */
			if (writing || val == 0ULL || val > fileSize) badOpt = true;
			else rsize = val;
			break;
		case 5u: /* seek */
			if (val > fileSize) badOpt = true;
			else seek = val;
			break;
		case 6u: /* timeout (RFC 2349 seconds) */
			if (val < 1ULL || val > 255ULL) badOpt = true;
			else {
				timeoutSec = (uint32_t)val;
				timeoutMs = timeoutSec * 1000u;
			}
			break;
		}
		if (badOpt) {
			IOFreeData(fieldsBuf, kMaxFields * kFieldCap);
			IOLockLock(fLock); fTftpErrors++; IOLockUnlock(fLock);
			logTftpReject(srcNode, op, 8u, "bad-opt-range", reqPath);
			sendTftpError(fTftpListenPort, srcNode, srcPort, 8u);
			return;
		}
	}
	IOFreeData(fieldsBuf, kMaxFields * kFieldCap);

	uint64_t xferSize = rsize ? rsize : (fileSize - seek);
	if ((rsize && rsize > fileSize - seek) ||
	    (!writing && (xferSize / blockSize) >= 65535ULL) ||
	    (writing && writeSize > (uint64_t)kIOQcomTftpScratchCapacity - seek)) {
		IOLockLock(fLock); fTftpErrors++; IOLockUnlock(fLock);
		logTftpReject(srcNode, op, 8u, "bad-xfer-bounds", reqPath);
		sendTftpError(fTftpListenPort, srcNode, srcPort, 8u);
		return;
	}

	/* Read ONLY the requested [seek, seek + xferSize) range from LUN 4 modem_a outside fLock
	 * so segmented ELF fetches (e.g. wlanmdsp.mbn) never allocate 4 MiB or scan 248 clusters per RRQ. */
	if (!scratch) {
		loadedCap = (uint32_t)(xferSize ? xferSize : 1u);
		loadedFile = (uint8_t *)IOMallocData(loadedCap);
		if (!loadedFile) {
			IOLockLock(fLock); fTftpErrors++; IOLockUnlock(fLock);
			logTftpReject(srcNode, op, 0u, "oom-file", reqPath);
			sendTftpError(fTftpListenPort, srcNode, srcPort, 0u);
			return;
		}
		if (xferSize > 0ULL) {
			uint32_t got = 0u;
			IOReturn rrc = readModemFileRange(fatPath, seek, loadedFile, (uint32_t)xferSize, &got);
			if (rrc != kIOReturnSuccess || got != (uint32_t)xferSize) {
				IOFreeData(loadedFile, loadedCap);
				IOLockLock(fLock); fTftpErrors++; IOLockUnlock(fLock);
				logTftpReject(srcNode, op, 1u, "read-fail", reqPath);
				sendTftpError(fTftpListenPort, srcNode, srcPort, 1u);
				return;
			}
		}
		uint32_t ridx = __atomic_fetch_add(&fTftpRrqLogged, 1u, __ATOMIC_RELAXED);
		if (ridx < 16u) {
			SWEET_LOG_INFO(
			    "SWEET P3: planID=W1 phase=tftp-rrq idx=%u node=%u port=%u path=\"%s\" seek=%llu xfer=%llu blk=%u win=%u\n",
			    ridx + 1u, srcNode, srcPort, reqPath, (unsigned long long)seek,
			    (unsigned long long)xferSize, blockSize, window);
		}
	} else {
		if (writing) {
			uint64_t wantCap = (writeSize > 0ULL && writeSize <= kIOQcomTftpScratchCapacity - seek)
			    ? writeSize : (kIOQcomTftpScratchCapacity - seek);
			loadedCap = (wantCap > 0ULL) ? (uint32_t)wantCap : 1u;
		} else {
			loadedCap = (xferSize > 0ULL) ? (uint32_t)xferSize : 1u;
		}
		loadedFile = (uint8_t *)IOMallocData(loadedCap);
		if (!loadedFile) {
			IOLockLock(fLock); fTftpErrors++; IOLockUnlock(fLock);
			logTftpReject(srcNode, op, 0u, "oom-scratch", reqPath);
			sendTftpError(fTftpListenPort, srcNode, srcPort, 0u);
			return;
		}
	}

	uint8_t *seekGrowBuf = NULL;
	uint32_t seekGrowCap = 0u;
	if (scratch && writing && seek > 0ULL) {
		seekGrowCap = kIOQcomTftpScratchCapacity;
		seekGrowBuf = (uint8_t *)IOMallocData(seekGrowCap);
		if (!seekGrowBuf) {
			IOFreeData(loadedFile, loadedCap);
			IOLockLock(fLock); fTftpErrors++; IOLockUnlock(fLock);
			logTftpReject(srcNode, op, 0u, "oom-scratch-seek", reqPath);
			sendTftpError(fTftpListenPort, srcNode, srcPort, 0u);
			return;
		}
		bzero(seekGrowBuf, seekGrowCap);
	}

	uint64_t now = nowUs();
	TftpDetachedSession detached[kIOQcomTftpMaxSessions];
	uint32_t detachedCount = 0u;

	IOLockLock(fLock);
	expireTftpSessionsLocked(now, detached, &detachedCount);

	/* Close any prior transfer from the same (peerNode, peerPort) and pick a free slot. */
	uint32_t slotIdx = kIOQcomTftpMaxSessions;
	uint32_t oldestRrq = kIOQcomTftpMaxSessions;
	uint64_t oldestDeadline = ~0ULL;
	for (uint32_t i = 0u; i < kIOQcomTftpMaxSessions; ++i) {
		if (fTftpSessions[i].active &&
		    fTftpSessions[i].peerNode == srcNode &&
		    fTftpSessions[i].peerPort == srcPort) {
			TftpDetachedSession d;
			detachTftpSessionLocked(i, &d);
			if (detachedCount < kIOQcomTftpMaxSessions) detached[detachedCount++] = d;
		}
		if (!fTftpSessions[i].active && slotIdx == kIOQcomTftpMaxSessions) {
			slotIdx = i;
		} else if (fTftpSessions[i].active && !fTftpSessions[i].writing &&
		           fTftpSessions[i].deadlineUs < oldestDeadline) {
			oldestDeadline = fTftpSessions[i].deadlineUs;
			oldestRrq = i;
		}
	}
	/* Under display-sleep SSR bursts, MPSS retries wlanmdsp.mbn on new ports before 10s expiry:
	 * evict the oldest idle RRQ (>= 4s without ACK) rather than stalling wlan_process into dog timeout. */
	if (slotIdx >= kIOQcomTftpMaxSessions && oldestRrq < kIOQcomTftpMaxSessions &&
	    oldestDeadline <= now + (kIOQcomTftpSessionTimeoutUs - kIOQcomTftpEvictIdleUs)) {
		TftpDetachedSession d;
		detachTftpSessionLocked(oldestRrq, &d);
		if (detachedCount < kIOQcomTftpMaxSessions) detached[detachedCount++] = d;
		slotIdx = oldestRrq;
	}
	if (slotIdx >= kIOQcomTftpMaxSessions || (writing && scratch && scratch->writing)) {
		fTftpErrors++;
		IOLockUnlock(fLock);
		for (uint32_t i = 0u; i < detachedCount; ++i) finishDetachedSession(detached[i]);
		IOFreeData(loadedFile, loadedCap);
		if (seekGrowBuf) IOFreeData(seekGrowBuf, seekGrowCap);
		logTftpReject(srcNode, op, 0u, "slot-busy", reqPath);
		sendTftpError(fTftpListenPort, srcNode, srcPort, 0u);
		return;
	}

	uint8_t *oldGrowDrop = NULL;
	uint32_t oldGrowDropCap = 0u;
	if (seekGrowBuf && scratch && writing) {
		if (scratch->cap < seekGrowCap) {
			if (scratch->data && scratch->size > 0u) {
				uint32_t cp = (scratch->size <= seekGrowCap) ? scratch->size : seekGrowCap;
				memcpy(seekGrowBuf, scratch->data, cp);
			}
			oldGrowDrop = scratch->data;
			oldGrowDropCap = scratch->cap;
			scratch->data = seekGrowBuf;
			scratch->cap = seekGrowCap;
			seekGrowBuf = NULL;
		}
	}

	if (scratch && !writing && xferSize > 0u) {
		if (scratch->data && seek + xferSize <= scratch->cap) {
			memcpy(loadedFile, scratch->data + seek, (size_t)xferSize);
		}
	}
	if (writing) {
		window = 1u;
		if (scratch) scratch->writing = true;
	}

	/* Reserve slot before releasing lock to open ephemeral QRTR port. */
	TftpSession &s = fTftpSessions[slotIdx];
	memset(&s, 0, sizeof(s));
	s.active     = true;
	s.writing    = writing;
	s.peerNode   = srcNode;
	s.peerPort   = srcPort;
	s.blockSize  = blockSize;
	s.window     = window;
	s.offset     = writing ? seek : 0ULL; /* RRQ buffer already begins at `seek`! */
	s.size       = writing ? 0ULL : xferSize;
	s.deadlineUs = now + kIOQcomTftpSessionTimeoutUs;
	s.buf        = loadedFile;
	s.bufCap     = loadedCap;
	s.scratch    = scratch;
	IOLockUnlock(fLock);

	for (uint32_t i = 0u; i < detachedCount; ++i) {
		finishDetachedSession(detached[i]);
	}
	if (seekGrowBuf) IOFreeData(seekGrowBuf, seekGrowCap);
	if (oldGrowDrop && oldGrowDropCap > 0u) IOFreeData(oldGrowDrop, oldGrowDropCap);

	uint32_t xferPort = 0u;
	IOReturn orc = fQrtr->openPort(&IOQcomModemServices::tftpSessionTrampoline,
	    &fTftpTags[slotIdx], &xferPort);

	TftpDetachedSession failedDetached;
	memset(&failedDetached, 0, sizeof(failedDetached));
	TftpStagedWindow initWin;
	memset(&initWin, 0, sizeof(initWin));

	IOLockLock(fLock);
	if (orc != kIOReturnSuccess || !s.active) {
		if (s.active) detachTftpSessionLocked(slotIdx, &failedDetached);
		IOLockUnlock(fLock);
		finishDetachedSession(failedDetached);
		if (orc == kIOReturnSuccess) (void)fQrtr->closePort(xferPort);
		return;
	}
	s.localPort = xferPort;
	if (optMask == 0u && !writing) {
		stageTftpWindowLocked(&s, &initWin);
	}
	IOLockUnlock(fLock);

	/* All QRTR sends happen strictly OUTSIDE fLock so GLINK TX/RX never re-enters fLock! */
	if (optMask != 0u) {
		uint8_t oack[256];
		oack[0] = 0u;
		oack[1] = 6u; /* OACK */
		size_t used = 2u;
		uint64_t vals[7] = {
			blockSize, window, timeoutMs,
			writing ? writeSize : fileSize, rsize, seek, timeoutSec
		};
		bool oackOk = true;
		for (uint32_t i = 0u; i < 7u; ++i) {
			if (!(optMask & (1u << i))) continue;
			int n1 = snprintf((char *)oack + used, sizeof(oack) - used, "%s", kOptNames[i]);
			if (n1 < 0 || (size_t)n1 >= sizeof(oack) - used) { oackOk = false; break; }
			used += (size_t)n1 + 1u;
			int n2 = snprintf((char *)oack + used, sizeof(oack) - used, "%llu",
			    (unsigned long long)vals[i]);
			if (n2 < 0 || (size_t)n2 >= sizeof(oack) - used) { oackOk = false; break; }
			used += (size_t)n2 + 1u;
		}
		IOReturn orcSend = oackOk
		    ? fQrtr->send(xferPort, srcNode, srcPort, oack, (uint32_t)used)
		    : kIOReturnNoSpace;
		if (orcSend != kIOReturnSuccess) {
			static uint32_t gTftpOackFail = 0u;
			if (__atomic_fetch_add(&gTftpOackFail, 1u, __ATOMIC_RELAXED) < 8u) {
				SWEET_LOG_WARN(
				    "SWEET P3: planID=W1 phase=tftp-send-fail stage=oack block=0 len=%u rc=%d\n",
				    (uint32_t)used, orcSend);
			}
			IOLockLock(fLock);
			if (fTftpSessions[slotIdx].active && fTftpSessions[slotIdx].localPort == xferPort) {
				detachTftpSessionLocked(slotIdx, &failedDetached);
			}
			IOLockUnlock(fLock);
			finishDetachedSession(failedDetached);
		}
	} else if (writing) {
		const uint8_t ack0[4] = { 0u, 4u, 0u, 0u };
		if (fQrtr->send(xferPort, srcNode, srcPort, ack0, 4u) != kIOReturnSuccess) {
			IOLockLock(fLock);
			if (fTftpSessions[slotIdx].active && fTftpSessions[slotIdx].localPort == xferPort) {
				detachTftpSessionLocked(slotIdx, &failedDetached);
			}
			IOLockUnlock(fLock);
			finishDetachedSession(failedDetached);
		}
	} else {
		sendStagedTftpWindow(&initWin);
	}
}

/* ---- Lifecycle ---- */

IOReturn
IOQcomModemServices::startServices(IOQcomPIL *pil, IOQcomQRTR *qrtrOverride)
{
	if (fStarted) return kIOReturnSuccess;
	fLock = IOLockAlloc();
	if (!fLock) return kIOReturnNoMemory;

	fPil = pil;
	if (qrtrOverride) {
		qrtrOverride->retain();
		fQrtr = qrtrOverride;
	} else {
		fQrtr = IOQcomQRTR::copyController();
	}
	if (!fQrtr) {
		SWEET_LOG_ERROR("SWEET P3: planID=P3 phase=start rc=%d detail=no-qrtr\n",
		    kIOReturnNotReady);
		stopServices();
		return kIOReturnNotReady;
	}

	IOReturn rcPd    = startPdMapper();
	IOReturn rcRmtfs = startRmtfs();
	IOReturn rcTftp  = startTftp();

	if (rcPd != kIOReturnSuccess || rcRmtfs != kIOReturnSuccess || rcTftp != kIOReturnSuccess) {
		SWEET_LOG_ERROR(
		    "SWEET P3: planID=P3 phase=ready result=%d pd=%d rmtfs=%d tftp=%d\n",
		    kIOReturnError, rcPd, rcRmtfs, rcTftp);
		stopServices();
		return (rcPd != kIOReturnSuccess) ? rcPd :
		       (rcRmtfs != kIOReturnSuccess) ? rcRmtfs : rcTftp;
	}

	fStarted = true;
	SWEET_LOG_INFO(
	    "SWEET P3: planID=P3 phase=ready result=0 pd=%u(%u) rmtfs=%u(pa=%#llx,efs=%#x) tftp=%u(wlan=%u) writes=0\n",
	    fPdServer.localPort(), fPdEntryCount,
	    fRmtfsServer.localPort(), (unsigned long long)fRmtfsPhys, fRmtfsLoadedMask,
	    fTftpListenPort, fTftpWlanMdspFound ? 1u : 0u);
	return kIOReturnSuccess;
}

void
IOQcomModemServices::stopServices(void)
{
	__atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);

	if (fTftpUp && fQrtr && fTftpListenPort != 0u) {
		(void)fQrtr->unpublishLocalService(kIOQcomP3TftpService, kIOQcomP3TftpInstance, fTftpListenPort);
		(void)fQrtr->closePort(fTftpListenPort);
		fTftpListenPort = 0u;
		fTftpUp = false;
	}
	if (fLock) {
		TftpDetachedSession detached[kIOQcomTftpMaxSessions];
		uint32_t detachedCount = 0u;
		IOLockLock(fLock);
		for (uint32_t i = 0u; i < kIOQcomTftpMaxSessions; ++i) {
			if (fTftpSessions[i].active) {
				detachTftpSessionLocked(i, &detached[detachedCount++]);
			}
		}
		IOLockUnlock(fLock);
		for (uint32_t i = 0u; i < detachedCount; ++i) {
			finishDetachedSession(detached[i]);
		}
	}
	for (uint32_t i = 0u; i < kIOQcomTftpScratchCount; ++i) {
		if (fTftpScratch[i].data && fTftpScratch[i].cap > 0u) {
			IOFreeData(fTftpScratch[i].data, fTftpScratch[i].cap);
			fTftpScratch[i].data = NULL;
			fTftpScratch[i].cap = 0u;
		}
		fTftpScratch[i].size = 0u;
		fTftpScratch[i].exists = false;
		fTftpScratch[i].writing = false;
	}

	if (fRmtfsUp) {
		fRmtfsServer.stop();
		fRmtfsUp = false;
	}
	if (fRmtfsGranted) {
		IOReturn rrc = scmAssignRmtfs(fRmtfsPhys, fRmtfsDmaSize, false);
		SWEET_LOG_INFO(
		    "SWEET P3: planID=P3 phase=rmtfs-revoke pa=%#llx rc=%d reads=%u writes=%u disk-writes=0\n",
		    (unsigned long long)fRmtfsPhys, rrc, fRmtfsReads, fRmtfsWrites);
		if (rrc == kIOReturnSuccess) {
			fRmtfsGranted = false;
		}
	}
	if (fRmtfsDmaHandle) {
		freeRmtfsDma(fRmtfsDmaHandle);
		fRmtfsDmaHandle = NULL;
		fRmtfsPhys = 0ULL;
		fRmtfsVa = NULL;
		fRmtfsDmaSize = 0u;
	}
	for (uint32_t i = 0u; i < kIOQcomRmtfsFileCount; ++i) {
		if (fRmtfsFiles[i].data && fRmtfsFiles[i].size > 0u) {
			IOFreeData(fRmtfsFiles[i].data, fRmtfsFiles[i].size);
		}
		fRmtfsFiles[i].data = NULL;
		fRmtfsFiles[i].size = 0u;
		fRmtfsFiles[i].open = false;
	}

	if (fPdUp) {
		fPdServer.stop();
		fPdUp = false;
	}
	if (fPdEntries) {
		IODelete(fPdEntries, PdEntry, kIOQcomPdMaxEntries);
		fPdEntries = NULL;
		fPdEntryCount = 0u;
	}

	if (fQrtr) {
		fQrtr->release();
		fQrtr = NULL;
	}
	fPil = NULL;
	fStarted = false;
	if (fLock) {
		IOLockFree(fLock);
		fLock = NULL;
	}
}

IOReturn
IOQcomModemServices::copySnapshot(IOQcomP3Snapshot *out)
{
	if (!out) return kIOReturnBadArgument;
	memset(out, 0, sizeof(*out));
	if (!fLock) return kIOReturnNotReady;

	IOLockLock(fLock);
	out->started              = fStarted;
	out->pdMapperUp           = fPdUp;
	out->rmtfsUp              = fRmtfsUp;
	out->rmtfsGranted         = fRmtfsGranted;
	out->tftpUp               = fTftpUp;
	out->pdFromJsn            = fPdFromJsn;
	out->pdJsnFiles           = fPdJsnFiles;
	out->pdEntries            = fPdEntryCount;
	out->pdPort               = fPdUp ? fPdServer.localPort() : 0u;
	out->pdLookups            = fPdLookups;
	out->rmtfsPort            = fRmtfsUp ? fRmtfsServer.localPort() : 0u;
	out->rmtfsPhys            = fRmtfsPhys;
	out->rmtfsDmaSize         = fRmtfsDmaSize;
	out->rmtfsFilesLoadedMask = fRmtfsLoadedMask;
	out->rmtfsTotalEfsBytes   = fRmtfsTotalEfsBytes;
	out->rmtfsReads           = fRmtfsReads;
	out->rmtfsWrites          = fRmtfsWrites;
	out->rmtfsErrors          = fRmtfsErrors;
	out->tftpPort             = fTftpListenPort;
	out->tftpReads            = fTftpReads;
	out->tftpWrites           = fTftpWrites;
	out->tftpErrors           = fTftpErrors;
	out->tftpWlanMdspFound    = fTftpWlanMdspFound;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
