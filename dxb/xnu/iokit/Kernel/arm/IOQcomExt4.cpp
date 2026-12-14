/*
 * Shared read-only ext4 single-file reader for Qualcomm SM8150 (mh2lm).
 */
#include "IOQcomExt4.h"

#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOLib.h>
#include <string.h>
#if !defined(SWEET_EXT4_HOST_TEST) && !defined(SWEET_ICNSS_HOST_TEST) && !defined(SWEET_GPU_HOST_TEST)
#include "IOQcomUFS.h"
#endif

namespace {

static inline uint16_t
ext4Le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
ext4Le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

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
	uint8_t *sb = (uint8_t *)IOMallocData(1024u);
	if (!sb) return false;

	bool ok = false;
	if (readAt(ctx, 1024ULL, sb, 1024u) && ext4Le16(sb + 0x38u) == 0xef53u) {
		uint32_t inodesCount    = ext4Le32(sb + 0x00u);
		uint32_t blocksLo       = ext4Le32(sb + 0x04u);
		uint32_t logBlockSize   = ext4Le32(sb + 0x18u);
		uint32_t inodesPerGroup = ext4Le32(sb + 0x28u);
		uint32_t revLevel       = ext4Le32(sb + 0x4cu);
		uint32_t featIncompat   = ext4Le32(sb + 0x60u);

		if (inodesCount >= 2u && inodesPerGroup != 0u && logBlockSize <= 4u) {
			uint32_t blockSize = 1024u << logBlockSize;
			uint32_t inodeSize = (revLevel >= 1u) ? (uint32_t)ext4Le16(sb + 0x58u) : 128u;
			bool is64Bit       = (featIncompat & 0x80u) != 0u;
			uint32_t rawDesc   = (uint32_t)ext4Le16(sb + 0xfeu);
			uint32_t descSize  = (is64Bit && rawDesc >= 64u) ? rawDesc : 32u;
			uint64_t blocksCount = (uint64_t)blocksLo;
			if (is64Bit) {
				blocksCount |= ((uint64_t)ext4Le32(sb + 0x150u) << 32);
			}
			if (blockSize >= 1024u && blockSize <= 16384u &&
			    inodeSize >= 128u && inodeSize <= blockSize &&
			    descSize <= 1024u && blocksCount != 0ULL) {
				sbOut->blockSize      = blockSize;
				sbOut->inodesCount    = inodesCount;
				sbOut->blocksCount    = blocksCount;
				sbOut->inodesPerGroup = inodesPerGroup;
				sbOut->inodeSize      = inodeSize;
				sbOut->descSize       = descSize;
				sbOut->is64Bit        = is64Bit;
				ok = true;
			}
		}
	}
	IOFreeData(sb, 1024u);
	return ok;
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

	uint64_t itblBlock = (uint64_t)ext4Le32(gd + 8u);
	if (sb.is64Bit && sb.descSize >= 64u) {
		itblBlock |= ((uint64_t)ext4Le32(gd + 40u) << 32);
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
	uint16_t magic   = ext4Le16(nodeBuf + 0u);
	uint16_t entries = ext4Le16(nodeBuf + 2u);
	uint16_t depth   = ext4Le16(nodeBuf + 6u);
	if (magic != 0xf30au || depth > maxDepth) return false;
	if (12u + (uint32_t)entries * 12u > nodeLen) return false;

	if (depth == 0u) {
		for (uint16_t i = 0u; i < entries; ++i) {
			const uint8_t *ee = nodeBuf + 12u + (uint32_t)i * 12u;
			uint32_t eeBlock  = ext4Le32(ee + 0u);
			uint16_t rawLen   = ext4Le16(ee + 4u);
			if (rawLen > 32768u) continue; /* Unwritten extent -> stays zero */
			uint32_t eeLen    = (uint32_t)rawLen;
			uint64_t physBlk  = (uint64_t)ext4Le32(ee + 8u) |
			                    ((uint64_t)ext4Le16(ee + 6u) << 32);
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
		uint64_t leafBlk = (uint64_t)ext4Le32(ei + 4u) |
		                   ((uint64_t)ext4Le16(ei + 8u) << 32);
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

	uint32_t flags = ext4Le32(inode + 0x20u);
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
				uint32_t blk = ext4Le32(inode + 0x28u + k * 4u);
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
			uint32_t ino    = ext4Le32(dirData + pos + 0u);
			uint16_t recLen = ext4Le16(dirData + pos + 4u);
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

#if !defined(SWEET_EXT4_HOST_TEST) && !defined(SWEET_ICNSS_HOST_TEST) && !defined(SWEET_GPU_HOST_TEST)
static bool
ext4UfsPartitionReadAt(void *ctx, uint64_t byteOffset, void *dst, uint32_t len)
{
	const char *partName = (const char *)ctx;
	if (!partName || !*partName) return false;
	uint32_t got = 0u;
	return (sweet_ufs_ctrl_read_partition(partName, byteOffset, dst, len, &got) == 0 && got == len);
}
#endif

} /* namespace */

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
		uint16_t mode = ext4Le16(inode + 0x00u);
		if ((mode & 0xf000u) != 0x4000u) return kIOReturnNotFound; /* Must be directory */
		uint32_t dirSize = ext4Le32(inode + 0x04u);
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
	uint16_t fmode = ext4Le16(inode + 0x00u);
	if ((fmode & 0xf000u) != 0x8000u) return kIOReturnNotFound; /* Must be regular file */
	uint64_t fsize = (uint64_t)ext4Le32(inode + 0x04u) |
	                 ((uint64_t)ext4Le32(inode + 0x6cu) << 32);
	if (fsize == 0ULL || fsize > (uint64_t)dstCap) return kIOReturnNoSpace;

	if (!ext4ReadInodeContent(readAt, ctx, sb, inode, dst, (uint32_t)fsize)) {
		return kIOReturnIOError;
	}
	*sizeOut = (uint32_t)fsize;
	return kIOReturnSuccess;
}

IOReturn
ioQcomExt4ReadPartitionFile(const char *partName, const char *absPath,
    uint8_t *dst, uint32_t dstCap, uint32_t *sizeOut)
{
	if (sizeOut) *sizeOut = 0u;
	if (!partName || !*partName || !absPath || !dst || dstCap == 0u || !sizeOut) {
		return kIOReturnBadArgument;
	}
#if !defined(SWEET_EXT4_HOST_TEST) && !defined(SWEET_ICNSS_HOST_TEST) && !defined(SWEET_GPU_HOST_TEST)
	return ioQcomExt4ReadFile(&ext4UfsPartitionReadAt, (void *)partName, absPath, dst, dstCap, sizeOut);
#else
	return kIOReturnUnsupported;
#endif
}

#endif /* ARM64_BOARD_CONFIG_MH2LM */
