/*
 * Built-in AppleKeyStore for SWEET / MH2LM (iOS 16.7 / XNU-8796):
 * passwordless system keybag with real RFC 3394 AES-256 Key Wrap and
 * dual-slot persistence at /private/var/sweet-keybag.
 *
 * Apple's AppleKeyStore kext (closed, SEP-backed) owns the keybags behind
 * data protection and the iOS Keychain (securityd). libaks opens
 * IOServiceMatching("AppleKeyStore") with type 0, calls selector 0, then
 * one selector per aks_* function (iOS 16.7 numbering below).
 *
 * Safety & durability guarantees:
 *   - Zero filesystem encryption (CONFIG_PROTECT stays disabled; /private/var
 *     is never encrypted or locked out).
 *   - Real RFC 3394 AES-256 Key Wrap (sel 10 / sel 11) with per-class KEKs
 *     derived from persistent random tier roots (A/B/C/P/D), verified at boot
 *     against RFC 3394 s4.6.
 *   - Dual-slot 4 KiB persistence (/private/var/sweet-keybag, 0600 root:wheel,
 *     VNODE_LOOKUP_NOFOLLOW, vnode_isreg, F_FULLFSYNC -> VNOP_FSYNC fallback).
 *   - Boot-arg sweet_aks_reset=1 cleanly wipes & reinitializes both slots.
 *   - Leaf lock discipline: gAksLock never nests with VM prepare/complete or
 *     any other driver lock.
 */
#include <pexpert/arm64/board_config.h>

#if defined(SWEET)
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
#include <sys/mount.h>
#include <sys/uio.h>
#include <sys/random.h>
#include <sys/errno.h>

#include "SweetKeyStoreCore.h"

/* libaks selectors (AppleKeyStore.framework, iOS 16.7). */
enum {
	kAKSOpen              = 0,
	kAKSCreateBag         = 2,
	kAKSSaveBag           = 3,
	kAKSUnloadBag         = 4,
	kAKSSetSystem         = 5,
	kAKSLoadBag           = 6,
	kAKSGetLockState      = 7,
	kAKSLockDevice        = 8,
	kAKSUnlockDevice      = 9,
	kAKSWrapKey           = 10,
	kAKSUnwrapKey         = 11,
	kAKSUnlockBag         = 12,
	kAKSLockBag           = 13,
	kAKSGetSystem         = 14,
	kAKSGetDeviceState    = 17,
	kAKSGetBagUUID        = 23,
	kAKSAssertHold        = 26,
	kAKSAssertDrop        = 27,
	kAKSSetConfiguration  = 30,
	kAKSGetConfiguration  = 31,
	kAKSLockDeviceNow     = 32,
	kAKSGetExtDeviceState = 35,     /* aks_get_extended_device_state */
	kAKSGeneration        = 40,
	kAKSUnloadSessionBags = 55,
	kAKSAssertPromote     = 100,
	kAKSAssertConsume     = 101,    /* aks_assert_consume */
	kAKSNotifyStateSet    = 102,
	kAKSNotifyStateIsSet  = 103,
	kAKSPrewarm           = 115,
};

class AppleKeyStoreUserClient;

class AppleKeyStore : public IOService {
	OSDeclareDefaultStructors(AppleKeyStore);
	friend class AppleKeyStoreUserClient;

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;

private:
	static IOLock               *sLock;
	static struct SweetAksEngine sEngine;
	static bool                  sLoadLogged;
	static bool                  sWriteErrLogged;
	static uint64_t              sLoggedSel[4];
	static uint64_t              sWrapLogCount;
	static uint64_t              sFullSyncOk;
	static uint64_t              sFullSyncFb;
	static uint64_t              sPermRepairs;

	static void enforcePermissions(vnode_t vp, vfs_context_t vctx);
	static bool isStorageWritable(void *ctx);
	static int  readSlot(void *ctx, uint32_t slotIdx, uint8_t buf[SWEET_AKS_SLOT_SIZE]);
	static int  writeSlot(void *ctx, uint32_t slotIdx, const uint8_t buf[SWEET_AKS_SLOT_SIZE]);
	static void randomBytes(void *ctx, uint8_t *buf, size_t len);
	static void logLoadStateLocked(bool created);
};

OSDefineMetaClassAndStructors(AppleKeyStore, IOService);

IOLock               *AppleKeyStore::sLock;
struct SweetAksEngine AppleKeyStore::sEngine;
bool                  AppleKeyStore::sLoadLogged;
bool                  AppleKeyStore::sWriteErrLogged;
uint64_t              AppleKeyStore::sLoggedSel[4];
uint64_t              AppleKeyStore::sWrapLogCount;
uint64_t              AppleKeyStore::sFullSyncOk;
uint64_t              AppleKeyStore::sFullSyncFb;
uint64_t              AppleKeyStore::sPermRepairs;

/* =========================================================================
 * XNU VFS Persistence Callbacks (0600 root:wheel, NOFOLLOW, F_FULLFSYNC)
 * ========================================================================= */

void
AppleKeyStore::enforcePermissions(vnode_t vp, vfs_context_t vctx)
{
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_mode);
	VATTR_WANTED(&va, va_uid);
	VATTR_WANTED(&va, va_gid);
	if (vnode_getattr(vp, &va, vctx) != 0) {
		return;
	}
	uint16_t curMode = VATTR_IS_SUPPORTED(&va, va_mode) ? (uint16_t)va.va_mode : (uint16_t)SWEET_AKS_EXPECTED_MODE;
	uint32_t curUid  = VATTR_IS_SUPPORTED(&va, va_uid)  ? (uint32_t)va.va_uid  : SWEET_AKS_EXPECTED_UID;
	uint32_t curGid  = VATTR_IS_SUPPORTED(&va, va_gid)  ? (uint32_t)va.va_gid  : SWEET_AKS_EXPECTED_GID;
	if (!sweet_aks_perm_needs_repair(curMode, curUid, curGid)) {
		return;
	}

	struct vnode_attr setva;
	VATTR_INIT(&setva);
	VATTR_SET(&setva, va_mode, (mode_t)SWEET_AKS_EXPECTED_MODE);
	VATTR_SET(&setva, va_uid,  (uid_t)SWEET_AKS_EXPECTED_UID);
	VATTR_SET(&setva, va_gid,  (gid_t)SWEET_AKS_EXPECTED_GID);
	if (vnode_setattr(vp, &setva, vctx) == 0) {
		sPermRepairs++;
	}
}

bool
AppleKeyStore::isStorageWritable(__unused void *ctx)
{
	vfs_context_t vctx = vfs_context_kernel();
	vnode_t vp = NULL;
	if (vnode_lookup("/private/var", 0, &vp, vctx) != 0 || vp == NULL) {
		return false;
	}
	mount_t mp = vnode_mount(vp);
	bool writable = (mp != NULL && (vfs_flags(mp) & MNT_RDONLY) == 0u);
	vnode_put(vp);
	return writable;
}

int
AppleKeyStore::readSlot(__unused void *ctx, uint32_t slotIdx, uint8_t buf[SWEET_AKS_SLOT_SIZE])
{
	vfs_context_t vctx = vfs_context_kernel();
	vnode_t vp = NULL;
	int resid = 0;

	int err = vnode_open(SWEET_AKS_BAG_PATH, FREAD, 0, VNODE_LOOKUP_NOFOLLOW, &vp, vctx);
	if (err == ENOENT) {
		return 1;
	}
	if (err != 0 || vp == NULL) {
		return -1;
	}
	if (!vnode_isreg(vp)) {
		vnode_close(vp, FREAD, vctx);
		return -1;
	}
	err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)SWEET_AKS_SLOT_SIZE,
	    (off_t)slotIdx * (off_t)SWEET_AKS_SLOT_SIZE, UIO_SYSSPACE, 0,
	    vfs_context_ucred(vctx), &resid, vfs_context_proc(vctx));
	vnode_close(vp, FREAD, vctx);
	if (err == 0 && resid == 0) {
		return 0;
	}
	if (err == 0 && resid == (int)SWEET_AKS_SLOT_SIZE && slotIdx > 0u) {
		/* Secondary slot not yet written on first boot; slot 0 0-byte EOF still fails closed. */
		return 1;
	}
	return -1;
}

int
AppleKeyStore::writeSlot(__unused void *ctx, uint32_t slotIdx, const uint8_t buf[SWEET_AKS_SLOT_SIZE])
{
	vfs_context_t vctx = vfs_context_kernel();
	vnode_t vp = NULL;
	int resid = 0;

	int err = vnode_open(SWEET_AKS_BAG_PATH, O_CREAT | FREAD | FWRITE,
	    (int)SWEET_AKS_EXPECTED_MODE, VNODE_LOOKUP_NOFOLLOW, &vp, vctx);
	if (err != 0 || vp == NULL) {
		if (!sWriteErrLogged) {
			sWriteErrLogged = true;
			IOLog("SWEET AKS: cannot open %s for write (err=%d)\n", SWEET_AKS_BAG_PATH, err);
		}
		return -1;
	}
	if (!vnode_isreg(vp)) {
		vnode_close(vp, FREAD | FWRITE, vctx);
		if (!sWriteErrLogged) {
			sWriteErrLogged = true;
			IOLog("SWEET AKS: refusing non-regular store %s\n", SWEET_AKS_BAG_PATH);
		}
		return -1;
	}
	enforcePermissions(vp, vctx);

	err = vn_rdwr(UIO_WRITE, vp, (caddr_t)(uintptr_t)buf, (int)SWEET_AKS_SLOT_SIZE,
	    (off_t)slotIdx * (off_t)SWEET_AKS_SLOT_SIZE, UIO_SYSSPACE, IO_SYNC,
	    vfs_context_ucred(vctx), &resid, vfs_context_proc(vctx));
	if (err == 0 && resid == 0) {
		int fullErr = VNOP_IOCTL(vp, F_FULLFSYNC, (caddr_t)NULL, 0, vctx);
		int policy = sweet_aks_select_sync_policy(fullErr);
		if (policy == SWEET_AKS_SYNC_FULL_OK) {
			sFullSyncOk++;
		} else {
			int fsErr = VNOP_FSYNC(vp, MNT_WAIT, vctx);
			if (policy == SWEET_AKS_SYNC_FALLBACK_FSYNC && fsErr == 0) {
				sFullSyncFb++;
			} else if (fsErr != 0) {
				err = fsErr;
			} else if (policy == SWEET_AKS_SYNC_ERR) {
				err = fullErr;
			}
		}
	}
	vnode_close(vp, FREAD | FWRITE, vctx);
	if (err != 0 || resid != 0) {
		if (!sWriteErrLogged) {
			sWriteErrLogged = true;
			IOLog("SWEET AKS: write slot %u failed (err=%d resid=%d)\n", slotIdx, err, resid);
		}
		return -1;
	}
	sWriteErrLogged = false;
	return 0;
}

void
AppleKeyStore::randomBytes(__unused void *ctx, uint8_t *buf, size_t len)
{
	read_random(buf, (u_int)len);
}

void
AppleKeyStore::logLoadStateLocked(bool created)
{
	if (!sEngine.loaded || sLoadLogged) {
		return;
	}
	sLoadLogged = true;
	if (sEngine.damaged) {
		IOLog("SWEET AKS: keybag DAMAGED (fail-closed; boot with sweet_aks_reset=1 to recover)\n");
	} else {
		IOLog("SWEET AKS: keybag %s slot=%d gen=%llu uuid=%02x%02x%02x%02x fsync=%llu/%llu perm=%llu\n",
		    created ? "created" : "loaded",
		    sEngine.newestSlot,
		    (unsigned long long)sEngine.record.generation,
		    sEngine.record.bagUUID[0], sEngine.record.bagUUID[1],
		    sEngine.record.bagUUID[2], sEngine.record.bagUUID[3],
		    (unsigned long long)sFullSyncOk,
		    (unsigned long long)sFullSyncFb,
		    (unsigned long long)sPermRepairs);
	}
}

/* =========================================================================
 * IOKit Service & UserClient
 * ========================================================================= */

bool
AppleKeyStore::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	if (sLock == NULL) {
		sLock = IOLockAlloc();
		if (sLock == NULL) {
			return false;
		}
	}

	uint32_t resetArg = 0u;
	PE_parse_boot_argn("sweet_aks_reset", &resetArg, sizeof(resetArg));

	struct SweetAksOps ops;
	memset(&ops, 0, sizeof(ops));
	ops.readSlot          = &AppleKeyStore::readSlot;
	ops.writeSlot         = &AppleKeyStore::writeSlot;
	ops.randomBytes       = &AppleKeyStore::randomBytes;
	ops.isStorageWritable = &AppleKeyStore::isStorageWritable;

	IOLockLock(sLock);
	sLoadLogged = false;
	sWriteErrLogged = false;
	sweet_aks_engine_init(&sEngine, &ops, resetArg != 0u);
	bool cryptoGood = sEngine.cryptoGood;
	IOLockUnlock(sLock);

	setProperty(kIOUserClientClassKey, "AppleKeyStoreUserClient");
	registerService();
	IOLog("SWEET AKS: AppleKeyStore registered (rfc3394=%s, path=%s%s)\n",
	    cryptoGood ? "ok" : "FAIL", SWEET_AKS_BAG_PATH,
	    resetArg != 0u ? ", reset=1" : "");
	return true;
}

class AppleKeyStoreUserClient : public IOUserClient {
	OSDeclareDefaultStructors(AppleKeyStoreUserClient);

public:
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient);

IOReturn
AppleKeyStoreUserClient::clientClose(void)
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

/* Read caller's structure input (inline or OOL descriptor). Called OUTSIDE gAksLock. */
static IOReturn
sweet_aks_struct_in(IOExternalMethodArguments *args, uint8_t *buf, size_t maxLen, size_t *outLen)
{
	*outLen = 0u;
	if (args->structureInputDescriptor != NULL) {
		IOMemoryDescriptor *in = args->structureInputDescriptor;
		size_t len = (size_t)in->getLength();
		if (len == 0u || len > maxLen) {
			return kIOReturnBadArgument;
		}
		IOReturn ret = in->prepare();
		if (ret != kIOReturnSuccess) {
			return ret;
		}
		IOByteCount got = in->readBytes(0, buf, len);
		in->complete();
		if (got != len) {
			sweet_aks_wipe(buf, maxLen);
			return kIOReturnError;
		}
		*outLen = len;
		return kIOReturnSuccess;
	}
	if (args->structureInput == NULL || args->structureInputSize == 0u ||
	    args->structureInputSize > maxLen) {
		return kIOReturnBadArgument;
	}
	memcpy(buf, args->structureInput, args->structureInputSize);
	*outLen = args->structureInputSize;
	return kIOReturnSuccess;
}

/* Write len bytes to caller's structure output (inline or OOL descriptor). Called OUTSIDE gAksLock. */
static IOReturn
sweet_aks_struct_out(IOExternalMethodArguments *args, const void *buf, uint32_t len)
{
	if (args->structureOutputDescriptor != NULL) {
		IOMemoryDescriptor *out = args->structureOutputDescriptor;
		if (len > out->getLength()) {
			return kIOReturnNoSpace;
		}
		IOReturn ret = out->prepare();
		if (ret != kIOReturnSuccess) {
			return ret;
		}
		IOByteCount wrote = out->writeBytes(0, buf, len);
		out->complete();
		if (wrote != len) {
			return kIOReturnError;
		}
		args->structureOutputDescriptorSize = len;
		return kIOReturnSuccess;
	}
	if (args->structureOutput == NULL || len > args->structureOutputSize) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, buf, len);
	args->structureOutputSize = len;
	return kIOReturnSuccess;
}

static uint32_t
sweet_aks_struct_out_size(IOExternalMethodArguments *args)
{
	return args->structureOutputDescriptor != NULL ?
	       (uint32_t)args->structureOutputDescriptor->getLength() : args->structureOutputSize;
}

IOReturn
AppleKeyStoreUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	IOReturn ret = kIOReturnSuccess;
	uint32_t in_scalars = args->scalarInputCount;
	uint32_t in_struct = args->structureInputDescriptor != NULL ?
	    (uint32_t)args->structureInputDescriptor->getLength() : args->structureInputSize;
	uint32_t out_scalars = args->scalarOutputCount;
	uint32_t out_struct = sweet_aks_struct_out_size(args);
	uint64_t arg0 = in_scalars > 0u ? args->scalarInput[0] : 0u;
	uint64_t arg1 = in_scalars > 1u ? args->scalarInput[1] : 0u;

	uint8_t inBuf[256];
	uint8_t outBuf[160];
	size_t inLen = 0u;
	size_t outLen = 0u;
	bool hasStructOut = false;

	/* Read OOL/inline inputs BEFORE acquiring AppleKeyStore::sLock (zero lock nesting with VM prepare). */
	if (selector == kAKSWrapKey || selector == kAKSUnwrapKey || selector == kAKSSetConfiguration) {
		ret = sweet_aks_struct_in(args, inBuf, sizeof(inBuf), &inLen);
	}

	uint64_t wrapOk = 0u, wrapErr = 0u, unwOk = 0u, unwErr = 0u;
	bool shouldLogWrap = false;
	bool firstSeenSel = false;

	IOLockLock(AppleKeyStore::sLock);

	switch (selector) {
	case kAKSOpen:
	case kAKSUnloadBag:
	case kAKSSetSystem:
	case kAKSLockDevice:
	case kAKSUnlockDevice:
	case kAKSUnlockBag:
	case kAKSLockBag:
	case kAKSAssertHold:
	case kAKSAssertDrop:
	case kAKSLockDeviceNow:
	case kAKSUnloadSessionBags:
	case kAKSAssertPromote:
	case kAKSAssertConsume:
	case kAKSPrewarm:
		args->scalarOutputCount = 0;
		break;

	case kAKSNotifyStateSet:
		AppleKeyStore::sEngine.notifyState = true;
		args->scalarOutputCount = 0;
		break;

	case kAKSNotifyStateIsSet:
		if (out_scalars < 1u) {
			ret = kIOReturnBadArgument;
			break;
		}
		args->scalarOutput[0] = AppleKeyStore::sEngine.notifyState ? 1u : 0u;
		args->scalarOutputCount = 1;
		break;

	case kAKSGetSystem:
		if (out_scalars < 1u) {
			ret = kIOReturnBadArgument;
			break;
		}
		args->scalarOutput[0] = SWEET_AKS_SYSTEM_HANDLE;
		args->scalarOutputCount = 1;
		break;

	case kAKSGetLockState:
		if (out_scalars < 1u) {
			ret = kIOReturnBadArgument;
			break;
		}
		args->scalarOutput[0] = SWEET_AKS_LOCK_STATE;
		args->scalarOutputCount = 1;
		break;

	case kAKSGeneration: {
		bool created = false;
		(void)sweet_aks_engine_ensure_loaded(&AppleKeyStore::sEngine, &created);
		AppleKeyStore::logLoadStateLocked(created);
		if (out_scalars >= 1u) {
			args->scalarOutput[0] = (AppleKeyStore::sEngine.loaded && !AppleKeyStore::sEngine.damaged)
			    ? AppleKeyStore::sEngine.record.generation : 0u;
			args->scalarOutputCount = 1;
		}
		break;
	}

	case kAKSGetDeviceState:
	case kAKSGetExtDeviceState: {
		bool graceSet = (AppleKeyStore::sEngine.loaded && !AppleKeyStore::sEngine.damaged && AppleKeyStore::sEngine.record.gracePeriod > 0u);
		outLen = sweet_aks_der_device_state(outBuf, SWEET_AKS_LOCK_STATE, 0u, graceSet);
		hasStructOut = true;
		args->scalarOutputCount = 0;
		break;
	}

	case kAKSGetConfiguration: {
		uint32_t gp = (AppleKeyStore::sEngine.loaded && !AppleKeyStore::sEngine.damaged) ? AppleKeyStore::sEngine.record.gracePeriod : 0u;
		outLen = sweet_aks_der_configuration(outBuf, gp);
		hasStructOut = true;
		args->scalarOutputCount = 0;
		break;
	}

	case kAKSSetConfiguration: {
		args->scalarOutputCount = 0;
		if (ret == kIOReturnSuccess) {
			bool created = false;
			int lrc = sweet_aks_engine_ensure_loaded(&AppleKeyStore::sEngine, &created);
			AppleKeyStore::logLoadStateLocked(created);
			uint32_t grace = 0u;
			if (lrc == 0 && sweet_aks_parse_grace_der(inBuf, inLen, &grace) &&
			    AppleKeyStore::sEngine.record.gracePeriod != grace) {
				AppleKeyStore::sEngine.record.gracePeriod = grace;
				(void)sweet_aks_persist_next(&AppleKeyStore::sEngine);
			}
		}
		break;
	}

	case kAKSGetBagUUID: {
		args->scalarOutputCount = 0;
		bool created = false;
		int lrc = sweet_aks_engine_ensure_loaded(&AppleKeyStore::sEngine, &created);
		AppleKeyStore::logLoadStateLocked(created);
		if (lrc == 1) {
			ret = kIOReturnNotReady;
		} else if (lrc < 0) {
			ret = kIOReturnNotPermitted;
		} else {
			memcpy(outBuf, AppleKeyStore::sEngine.record.bagUUID, sizeof(AppleKeyStore::sEngine.record.bagUUID));
			outLen = sizeof(AppleKeyStore::sEngine.record.bagUUID);
			hasStructOut = true;
		}
		break;
	}

	case kAKSWrapKey: {
		if (in_scalars < 2u) {
			ret = kIOReturnBadArgument;
			args->scalarOutputCount = 0;
			break;
		}
		if (ret == kIOReturnSuccess) {
			bool created = false;
			(void)sweet_aks_engine_ensure_loaded(&AppleKeyStore::sEngine, &created);
			AppleKeyStore::logLoadStateLocked(created);
			ret = (IOReturn)sweet_aks_bag_wrap(&AppleKeyStore::sEngine, (uint32_t)arg1,
			    inBuf, inLen, outBuf);
			if (ret == kIOReturnSuccess) {
				outLen = inLen + SWEET_AKS_KW_OVERHEAD;
				hasStructOut = true;
				if (out_scalars >= 1u) {
					args->scalarOutput[0] = arg1;
					args->scalarOutputCount = 1;
				}
			} else {
				args->scalarOutputCount = 0;
			}
		} else {
			args->scalarOutputCount = 0;
		}
		AppleKeyStore::sWrapLogCount++;
		shouldLogWrap = (ret != kIOReturnSuccess) || (AppleKeyStore::sWrapLogCount <= 24u) || ((AppleKeyStore::sWrapLogCount % 100u) == 0u);
		break;
	}

	case kAKSUnwrapKey: {
		args->scalarOutputCount = 0;
		if (in_scalars < 2u) {
			ret = kIOReturnBadArgument;
			break;
		}
		if (ret == kIOReturnSuccess) {
			bool created = false;
			(void)sweet_aks_engine_ensure_loaded(&AppleKeyStore::sEngine, &created);
			AppleKeyStore::logLoadStateLocked(created);
			ret = (IOReturn)sweet_aks_bag_unwrap(&AppleKeyStore::sEngine, (uint32_t)arg1,
			    inBuf, inLen, outBuf);
			if (ret == kIOReturnSuccess) {
				outLen = inLen - SWEET_AKS_KW_OVERHEAD;
				hasStructOut = true;
			}
		}
		AppleKeyStore::sWrapLogCount++;
		shouldLogWrap = (ret != kIOReturnSuccess) || (AppleKeyStore::sWrapLogCount <= 24u) || ((AppleKeyStore::sWrapLogCount % 100u) == 0u);
		break;
	}

	default:
		args->scalarOutputCount = 0;
		ret = kIOReturnUnsupported;
		break;
	}

	wrapOk  = AppleKeyStore::sEngine.stats.wrapOk;
	wrapErr = AppleKeyStore::sEngine.stats.wrapErr;
	unwOk   = AppleKeyStore::sEngine.stats.unwrapOk;
	unwErr  = AppleKeyStore::sEngine.stats.unwrapErr;

	if (selector < 256u && !(AppleKeyStore::sLoggedSel[selector / 64u] & (1ULL << (selector % 64u)))) {
		AppleKeyStore::sLoggedSel[selector / 64u] |= (1ULL << (selector % 64u));
		firstSeenSel = true;
	}

	IOLockUnlock(AppleKeyStore::sLock);

	/* Write OOL/inline output AFTER releasing AppleKeyStore::sLock. */
	if (ret == kIOReturnSuccess && hasStructOut) {
		ret = sweet_aks_struct_out(args, outBuf, (uint32_t)outLen);
	}
	if (ret != kIOReturnSuccess) {
		if (args->structureOutputDescriptor != NULL) {
			args->structureOutputDescriptorSize = 0;
		} else {
			args->structureOutputSize = 0;
		}
	}

	/* Always wipe stack key material before returning. */
	sweet_aks_wipe(inBuf, sizeof(inBuf));
	sweet_aks_wipe(outBuf, sizeof(outBuf));

	if (selector == kAKSWrapKey || selector == kAKSUnwrapKey) {
		if (shouldLogWrap || ret != kIOReturnSuccess) {
			char name[32];
			proc_selfname(name, sizeof(name));
			IOLog("SWEET AKS: %s sel %u handle=%llu cls=%llu in=%u/%u out=%u/%u -> 0x%x (wrap=%llu/%llu unw=%llu/%llu)\n",
			    name, selector, arg0, arg1, in_scalars, in_struct, out_scalars, out_struct, ret,
			    (unsigned long long)wrapOk, (unsigned long long)wrapErr,
			    (unsigned long long)unwOk, (unsigned long long)unwErr);
		}
	} else if (ret != kIOReturnSuccess || firstSeenSel) {
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("SWEET AKS: %s sel %u arg0 %llu in %u/%u out %u/%u -> 0x%x\n",
		    name, selector, arg0, in_scalars, in_struct, out_scalars, out_struct, ret);
	}
	return ret;
}
#endif /* SWEET */
