/*
 * Shared read-only ext4 single-file reader for Qualcomm SM8150 (mh2lm).
 *
 * Strictly read-only (zero disk writes, bounded heap buffers, zero >=256B stack
 * allocations). Used by IOQcomICNSS (/etc/wifi/GLOBAL/bdwlan.bin) and
 * IOQcomAdreno640 (/firmware/a630_sqe.fw, a640_gmu.bin, a640_zap.mdt/.b02)
 * against LUN 0 vendor_a.
 */
#ifndef IOQCOM_EXT4_H
#define IOQCOM_EXT4_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#if defined(ARM64_BOARD_CONFIG_MH2LM)

#include <IOKit/IOReturn.h>

/* Read-only byte-range reader callback (0 writes, host-testable). */
typedef bool (*IOQcomExt4ReadAtFn)(void *ctx, uint64_t byteOffset, void *dst, uint32_t len);

/* Read one regular file from an ext4 image through readAt (strictly read-only). */
IOReturn ioQcomExt4ReadFile(IOQcomExt4ReadAtFn readAt, void *ctx,
    const char *absPath, uint8_t *dst, uint32_t dstCap, uint32_t *sizeOut);

/* Kernel convenience wrapper: read one regular file from a named GPT partition (e.g. "vendor_a"). */
IOReturn ioQcomExt4ReadPartitionFile(const char *partName, const char *absPath,
    uint8_t *dst, uint32_t dstCap, uint32_t *sizeOut);

#endif /* ARM64_BOARD_CONFIG_MH2LM */
#endif /* __cplusplus */

#endif /* IOQCOM_EXT4_H */
