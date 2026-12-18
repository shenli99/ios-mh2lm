/*
 * Built-in AMFI interface for SWEET.
 *
 * On Apple platforms AppleMobileFileIntegrity registers this interface and
 * provides entitlements through the closed CoreEntitlements library. SWEET
 * has neither, and code signing reaches it on every exec (ubc_cs_blob_add).
 *
 * Entitlements: when a code signature is added, its XML entitlements blob
 * (already checked against the code directory) is parsed into a
 * SweetEntitlements object (iokit/Kernel/arm/SweetEntitlements.cpp), set as
 * the blob's csb_entitlements, and every query is answered from it. DER-only
 * signatures get none. Code signature and page hash validation stay with the
 * kernel. Trust caches remain unavailable (no Image4), so the TrustCache
 * interface is left at version 0.
 *
 * Platform binaries: AMFI marks binaries whose cdhash is in a trust cache
 * as platform binaries from its vnode_check_signature MAC hook. Without
 * trust caches, the SWEET policy below marks every binary on the root
 * filesystem instead (the iOS system binaries are ad-hoc signed and are
 * platform binaries only through the static trust cache).
 *
 * Interfaces no kernel path uses on SWEET (they serve other Apple kexts)
 * panic with a clear message instead of being NULL.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <kern/debug.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <libkern/amfi/amfi.h>
#include <mach/kern_return.h>
#include <sys/codesign.h>
#include <sys/mount.h>
#include <sys/priv.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/ubc_internal.h>
#include <sys/vnode.h>
#include <security/mac_policy.h>
#include "sweet_sandbox_state.h"

/* iokit/Kernel/arm/SweetEntitlements.cpp */
void *sweet_entitlements_create(const CS_GenericBlob *blob, size_t blob_len);
void *sweet_entitlements_copy_dict(const void *ent);
bool sweet_entitlements_copy_xml(const void *ent, CS_GenericBlob **out);
bool sweet_entitlements_bool(const void *ent, const char *name);
bool sweet_entitlements_string(const void *ent, const char *name, const char *value);
void *sweet_entitlements_copy_object(const void *ent, const char *name);
unsigned int sweet_entitlements_count(const void *ent);
extern void osobject_release(void *object);

/* boot-arg sweet_amfi_debug=1: log the entitlements attached to each signature. */
static TUNABLE(uint32_t, sweet_amfi_debug, "sweet_amfi_debug", 0);

/* The entitlements object of a process's main binary, or NULL. */
static void *
sweet_proc_entitlements(proc_t proc)
{
	struct cs_blob *blob = csproc_get_blob(proc);
	return blob != NULL ? csblob_os_entitlements_get(blob) : NULL;
}

static void
sweet_amfi_entitlements_invalidate(__unused void *os_entitlements)
{
	/* Queries already require a valid signature (csblob_get_entitlements). */
}

static void *
sweet_amfi_entitlements_as_dict(void *os_entitlements)
{
	return sweet_entitlements_copy_dict(os_entitlements);
}

static CEError_t
sweet_amfi_entitlements_query(__unused void *os_entitlements,
    __unused uint8_t cdhash[CS_CDHASH_LEN], __unused CEQuery_t query,
    __unused size_t query_length)
{
	panic("SWEET AMFI: CoreEntitlements queries are not implemented");
}

static bool
sweet_amfi_entitlements_get_transmuted(__unused void *os_entitlements,
    __unused const CS_GenericBlob **blob)
{
	return false;
}

static bool
sweet_amfi_entitlements_get_xml(void *os_entitlements, CS_GenericBlob **blob)
{
	return sweet_entitlements_copy_xml(os_entitlements, blob);
}

static bool
sweet_amfi_get_legacy_profile_exemptions(__unused const uint8_t **profile,
    __unused size_t *profile_length)
{
	return false;
}

static bool
sweet_amfi_get_udid(__unused const uint8_t **udid, __unused size_t *udid_length)
{
	return false;
}

static void *
sweet_amfi_query_context_to_object(__unused CEQueryContext_t ctx)
{
	panic("SWEET AMFI: CoreEntitlements query contexts are not implemented");
}

static kern_return_t
sweet_amfi_adjust_with_monitor(__unused void *os_entitlements,
    __unused const CEQueryContext_t ce_ctx, __unused const void *monitor_sig_obj,
    __unused const char *identity, __unused const uint32_t code_signing_flags)
{
	/* SWEET has no code signing monitor. */
	return KERN_NOT_SUPPORTED;
}

/*
 * Attach the parsed XML entitlements to a code signature being added. This
 * must happen in the vnode_check_signature MAC hook, like AMFI does: later,
 * converting a 4K-page signature to multilevel hashes drops the XML blob.
 * Nothing is granted when the blob is missing, unreadable or does not match
 * its code directory hash.
 */
static void
sweet_amfi_attach_entitlements(struct cs_blob *code_signing_blob)
{
	void *xml = NULL;
	size_t xml_len = 0;

	if (csblob_get_entitlements(code_signing_blob, &xml, &xml_len) != 0) {
		printf("SWEET AMFI: %s: entitlements do not match the code directory, granting none\n",
		    csblob_get_identity(code_signing_blob));
		return;
	}
	if (xml == NULL) {
		return;                 /* no XML entitlements */
	}
	void *ent = sweet_entitlements_create(xml, xml_len);
	if (ent == NULL) {
		printf("SWEET AMFI: %s: unreadable entitlements (%zu bytes), granting none\n",
		    csblob_get_identity(code_signing_blob), xml_len);
		return;
	}
	if (sweet_amfi_debug) {
		/* The test keys only exist in tools/mkinit.py test signatures. */
		printf("SWEET AMFI: %s: %u entitlements (test: bool %d string %d array %d)\n",
		    csblob_get_identity(code_signing_blob), sweet_entitlements_count(ent),
		    sweet_entitlements_bool(ent, "com.apple.private.sweet.test-bool"),
		    sweet_entitlements_string(ent, "com.apple.private.sweet.test-string", "hello"),
		    sweet_entitlements_string(ent, "com.apple.private.sweet.test-array", "two"));
	}
	csblob_os_entitlements_set(code_signing_blob, ent);    /* takes a reference */
	osobject_release(ent);
}

static kern_return_t
sweet_amfi_adjust_without_monitor(__unused void *os_entitlements,
    __unused struct cs_blob *code_signing_blob)
{
	/* Entitlements were attached in sweet_amfi_vnode_check_signature. */
	return KERN_SUCCESS;
}

static kern_return_t
sweet_amfi_query_boolean(const void *os_entitlements, const char *entitlement_name)
{
	return sweet_entitlements_bool(os_entitlements, entitlement_name) ? KERN_SUCCESS : KERN_DENIED;
}

static kern_return_t
sweet_amfi_query_boolean_with_proc(const proc_t proc, const char *entitlement_name)
{
	return sweet_amfi_query_boolean(sweet_proc_entitlements(proc), entitlement_name);
}

static kern_return_t
sweet_amfi_query_string(const void *os_entitlements,
    const char *entitlement_name, const char *entitlement_value)
{
	return sweet_entitlements_string(os_entitlements, entitlement_name, entitlement_value) ?
	       KERN_SUCCESS : KERN_DENIED;
}

static kern_return_t
sweet_amfi_query_string_with_proc(const proc_t proc,
    const char *entitlement_name, const char *entitlement_value)
{
	return sweet_amfi_query_string(sweet_proc_entitlements(proc), entitlement_name,
	           entitlement_value);
}

static kern_return_t
sweet_amfi_copy_object(const void *os_entitlements,
    const char *entitlement_name, void **entitlement_object)
{
	void *obj = sweet_entitlements_copy_object(os_entitlements, entitlement_name);
	if (entitlement_object) {
		*entitlement_object = obj;
	} else if (obj) {
		osobject_release(obj);
	}
	return obj ? KERN_SUCCESS : KERN_NOT_FOUND;
}

static kern_return_t
sweet_amfi_copy_object_with_proc(const proc_t proc,
    const char *entitlement_name, void **entitlement_object)
{
	return sweet_amfi_copy_object(sweet_proc_entitlements(proc), entitlement_name,
	           entitlement_object);
}

static const amfi_t sweet_amfi = {
	.OSEntitlements_invalidate = sweet_amfi_entitlements_invalidate,
	.OSEntitlements_asdict = sweet_amfi_entitlements_as_dict,
	.OSEntitlements_query = sweet_amfi_entitlements_query,
	.OSEntitlements_get_transmuted = sweet_amfi_entitlements_get_transmuted,
	.OSEntitlements_get_xml = sweet_amfi_entitlements_get_xml,
	/* CoreEntitlements is only used by the PMAP_CS code signing monitor. */
	.get_legacy_profile_exemptions = sweet_amfi_get_legacy_profile_exemptions,
	.get_udid = sweet_amfi_get_udid,
	.query_context_to_object = sweet_amfi_query_context_to_object,
	/* .TrustCache stays version 0: trust caches are unavailable without Image4. */
	.OSEntitlements = {
		.version = OSENTITLEMENTS_INTERFACE_VERSION,
		.adjustContextWithMonitor = sweet_amfi_adjust_with_monitor,
		.adjustContextWithoutMonitor = sweet_amfi_adjust_without_monitor,
		.queryEntitlementBoolean = sweet_amfi_query_boolean,
		.queryEntitlementBooleanWithProc = sweet_amfi_query_boolean_with_proc,
		.queryEntitlementString = sweet_amfi_query_string,
		.queryEntitlementStringWithProc = sweet_amfi_query_string_with_proc,
		.copyEntitlementAsOSObject = sweet_amfi_copy_object,
		.copyEntitlementAsOSObjectWithProc = sweet_amfi_copy_object_with_proc,
	},
};

__startup_func
static void
sweet_amfi_register(void)
{
	amfi_interface_register(&sweet_amfi);
	printf("SWEET AMFI: built-in interface registered (XML entitlements)\n");
}
STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE, sweet_amfi_register);

/*
 * The signature reached this hook validated, so mark it CS_SIGNED like AMFI
 * does: exec copies the flag to the process, and csproc_get_blob() (csops
 * status, cdhash, platform and entitlement queries by process) ignores
 * processes without it. Every signed binary on the root filesystem is a
 * platform binary. New signatures (ubc_cs_blob_add passes its writable copy;
 * revalidation passes the read-only blob itself) get their entitlements here.
 */
static int
sweet_amfi_vnode_check_signature(struct vnode *vp, __unused struct label *label,
    __unused cpu_type_t cpu_type, struct cs_blob *cs_blob,
    unsigned int *cs_flags, __unused unsigned int *signer_type,
    __unused int flags, __unused unsigned int platform,
    __unused char **fatal_failure_desc, __unused size_t *fatal_failure_desc_len)
{
	mount_t mp = vnode_mount(vp);
	*cs_flags |= CS_SIGNED;
	if (mp != NULL && (vfs_flags(mp) & MNT_ROOTFS)) {
		*cs_flags |= CS_PLATFORM_BINARY;
	}
	if (cs_blob != cs_blob->csb_ro_addr && cs_blob->csb_entitlements == NULL) {
		sweet_amfi_attach_entitlements(cs_blob);
	}
	return 0;
}

/*
 * Policy "Sandbox": libsystem_sandbox calls __mac_syscall("Sandbox", op,
 * arg). Without a policy of that name every call fails with ENOPOLICY and
 * launchd reports mach lookups as "error = 159: Sandbox restriction"
 * (backboardd cannot reach mobilegestalt or iohideventsystem; tccd:
 * "profile not found"). SWEET runs without a sandbox: operations succeed
 * (checks allow, profile init is accepted); the few that must return
 * data (container paths, extension tokens) fail with ENOENT. The first
 * use of each operation number is logged.
 */
static uint64_t sweet_sandbox_seen;
static TUNABLE(uint32_t, sweet_sandbox_track, "sweetsbx", 1);
static LCK_GRP_DECLARE(sweet_sandbox_lck_grp, "sweet-sandbox");
static LCK_MTX_DECLARE(sweet_sandbox_lock, &sweet_sandbox_lck_grp);
static struct sweet_sandbox_table g_sweet_sandbox_tbl;
static bool g_sweet_sandbox_full_logged;

static void
sweet_sandbox_mark(proc_t p, const char *profile, const char *how, bool always_log)
{
	if (!p || !profile || !profile[0]) return;
	lck_mtx_lock(&sweet_sandbox_lock);
	int rc = sweet_sandbox_table_record(&g_sweet_sandbox_tbl, proc_uniqueid(p), profile);
	uint32_t total = g_sweet_sandbox_tbl.total_recorded;
	lck_mtx_unlock(&sweet_sandbox_lock);
	if (rc < 0 && !g_sweet_sandbox_full_logged) {
		g_sweet_sandbox_full_logged = true;
		char name[32];
		proc_name(proc_pid(p), name, sizeof(name));
		printf("SWEET Sandbox: table full (%u); %s[%d] not tracked\n",
		    SWEET_SANDBOX_MAX_PROCS, name, proc_pid(p));
	} else if (rc == 0 && (always_log || (total & (total - 1u)) == 0u)) {
		char name[32];
		proc_name(proc_pid(p), name, sizeof(name));
		printf("SWEET Sandbox: tracked %s[%d] via %s profile=%s total=%u\n",
		    name, proc_pid(p), how, profile, total);
	}
}

static bool
sweet_sandbox_is_tracked(proc_t p, bool self_check)
{
	if (!p) return false;
	char prof[SWEET_SANDBOX_PROFILE_MAX];
	bool report = false;
	lck_mtx_lock(&sweet_sandbox_lock);
	struct sweet_sandbox_entry *e =
	    sweet_sandbox_table_lookup(&g_sweet_sandbox_tbl, proc_uniqueid(p));
	bool tracked = (e != NULL);
	if (tracked) {
		sweet_sandbox_copy_str(prof, sizeof(prof), e->profile, strlen(e->profile));
		if (self_check && (e->flags & SWEET_SANDBOX_FLAG_REPORTED) == 0u) {
			e->flags |= SWEET_SANDBOX_FLAG_REPORTED;
			report = true;
		}
	}
	lck_mtx_unlock(&sweet_sandbox_lock);
	if (report) {
		char name[32];
		proc_name(proc_pid(p), name, sizeof(name));
		printf("SWEET Sandbox: check(self) %s[%d] -> sandboxed (%s)\n",
		    name, proc_pid(p), prof);
	}
	return tracked;
}

static proc_t
sweet_sandbox_find_proc(int64_t pid, uint64_t flags, uint64_t id)
{
	proc_t target = proc_find((int)pid);
	if (target != NULL &&
	    (((flags & SWEET_SANDBOX_CHECK_BY_AUDIT_TOKEN) && (uint32_t)proc_pidversion(target) != (uint32_t)id) ||
	    ((flags & SWEET_SANDBOX_CHECK_BY_UNIQUEID) && proc_uniqueid(target) != id))) {
		proc_rele(target);
		target = NULL;
	}
	return target;
}

static int
sweet_sandbox_handle_check(proc_t caller, user_addr_t arg)
{
	struct sweet_sandbox_check_args args;
	int err = copyin(arg, &args, sizeof(args));
	if (err != 0) return err;
	if (args.operation != 0ULL) {
		return 0; /* permissive: all operations allowed */
	}
	uint64_t answer = 1ULL;
	if ((args.flags & SWEET_SANDBOX_CHECK_BY_REFERENCE) == SWEET_SANDBOX_CHECK_BY_REFERENCE) {
		lck_mtx_lock(&sweet_sandbox_lock);
		bool tracked = (sweet_sandbox_table_lookup(&g_sweet_sandbox_tbl, args.id) != NULL);
		lck_mtx_unlock(&sweet_sandbox_lock);
		return tracked ? copyout(&answer, (user_addr_t)args.result, sizeof(answer)) : 0;
	}
	proc_t target = sweet_sandbox_find_proc(args.pid, args.flags, args.id);
	if (target == NULL) return ESRCH;
	bool tracked = sweet_sandbox_is_tracked(target, target == caller);
	proc_rele(target);
	return tracked ? copyout(&answer, (user_addr_t)args.result, sizeof(answer)) : 0;
}

static void
sweet_sandbox_handle_apply(proc_t caller, int call, user_addr_t arg)
{
	if (call == SWEET_SANDBOX_OP_SET_PROFILE) {
		sweet_sandbox_mark(caller, "(compiled)", "sandbox_apply", true);
		return;
	}
	uint64_t first = 0ULL;
	if (copyin(arg, &first, sizeof(first)) != 0) return;
	if (call == SWEET_SANDBOX_OP_SET_BUILTIN) {
		char prof[SWEET_SANDBOX_PROFILE_MAX];
		size_t done = 0u;
		if (copyinstr((user_addr_t)first, prof, sizeof(prof), &done) != 0 || !prof[0]) {
			strlcpy(prof, "(builtin)", sizeof(prof));
		}
		prof[sizeof(prof) - 1u] = '\0';
		sweet_sandbox_mark(caller, prof, "sandbox_init", true);
		return;
	}
	proc_t src = proc_find((int)(int64_t)first);
	if (src != NULL) {
		char prof[SWEET_SANDBOX_PROFILE_MAX];
		bool has = false;
		lck_mtx_lock(&sweet_sandbox_lock);
		struct sweet_sandbox_entry *e =
		    sweet_sandbox_table_lookup(&g_sweet_sandbox_tbl, proc_uniqueid(src));
		if (e != NULL) {
			sweet_sandbox_copy_str(prof, sizeof(prof), e->profile, strlen(e->profile));
			has = true;
		}
		lck_mtx_unlock(&sweet_sandbox_lock);
		proc_rele(src);
		if (has) sweet_sandbox_mark(caller, prof, "sandbox_init_from_pid", true);
	}
}

static void
sweet_sandbox_cred_label_associate_fork(__unused kauth_cred_t cred, proc_t child)
{
	if (sweet_sandbox_track == 0u || child == NULL) return;
	proc_t parent = current_proc();
	if (parent == NULL) return;
	lck_mtx_lock(&sweet_sandbox_lock);
	(void)sweet_sandbox_table_inherit(&g_sweet_sandbox_tbl, proc_uniqueid(parent), proc_uniqueid(child));
	lck_mtx_unlock(&sweet_sandbox_lock);
}

static void
sweet_sandbox_proc_notify_exec_complete(proc_t p)
{
	if (sweet_sandbox_track == 0u || p == NULL) return;
	void *blob = NULL;
	size_t length = 0u;
	char prof[SWEET_SANDBOX_PROFILE_MAX];
	if (cs_entitlements_blob_get(p, &blob, &length) == 0 && blob != NULL &&
	    length > sizeof(CS_GenericBlob) &&
	    sweet_sandbox_extract_seatbelt_profile(((const CS_GenericBlob *)blob)->data,
	        length - sizeof(CS_GenericBlob), prof, sizeof(prof))) {
		sweet_sandbox_mark(p, prof, "seatbelt-profiles", false);
	}
}

static void
sweet_sandbox_proc_notify_exit(proc_t p)
{
	if (p == NULL) return;
	lck_mtx_lock(&sweet_sandbox_lock);
	(void)sweet_sandbox_table_forget(&g_sweet_sandbox_tbl, proc_uniqueid(p));
	lck_mtx_unlock(&sweet_sandbox_lock);
}

static int
sweet_sandbox_handle_issue(user_addr_t arg)
{
	struct sweet_sandbox_issue_args ia;
	int err = copyin(arg, &ia, sizeof(ia));
	if (err != 0) return err;
	char ext_class[128];
	memset(ext_class, 0, sizeof(ext_class));
	size_t done = 0u;
	(void)copyinstr((user_addr_t)ia.extension_class, ext_class, sizeof(ext_class), &done);
	ext_class[sizeof(ext_class) - 1u] = '\0';

	char *name = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
	char *token = kalloc_data(SWEET_SANDBOX_TOKEN_SIZE, Z_WAITOK | Z_ZERO);
	if (!name || !token) {
		err = ENOMEM;
	} else {
		if (ia.name != 0ULL) {
			(void)copyinstr((user_addr_t)ia.name, name, MAXPATHLEN, &done);
			name[MAXPATHLEN - 1u] = '\0';
		}
		size_t tlen = sweet_sandbox_format_token(token, SWEET_SANDBOX_TOKEN_SIZE, ext_class, name);
		err = (tlen > 0u) ? copyout(token, (user_addr_t)ia.token, tlen + 1u) : ENAMETOOLONG;
	}
	if (name) kfree_data(name, MAXPATHLEN);
	if (token) kfree_data(token, SWEET_SANDBOX_TOKEN_SIZE);
	return err;
}

static int
sweet_sandbox_handle_consume(user_addr_t arg)
{
	static int64_t next_handle = 0;
	struct sweet_sandbox_consume_args ca;
	int err = copyin(arg, &ca, sizeof(ca));
	if (err != 0) return err;
	int64_t h = __atomic_add_fetch(&next_handle, 1, __ATOMIC_RELAXED);
	return copyout(&h, (user_addr_t)ca.handle, sizeof(h));
}

static int
sweet_sandbox_syscall(struct proc *p, int call, user_addr_t arg)
{
	if (call >= 0 && call < 64 && !(sweet_sandbox_seen & (1ULL << call))) {
		sweet_sandbox_seen |= 1ULL << call;
		char name[32];
		proc_name(proc_pid(p), name, sizeof(name));
		printf("SWEET Sandbox: %s op %d\n", name, call);
	}
	if (sweet_sandbox_track != 0u) {
		switch (call) {
		case SWEET_SANDBOX_OP_CHECK:
			return sweet_sandbox_handle_check(p, arg);
		case SWEET_SANDBOX_OP_EXT_ISSUE:
			return sweet_sandbox_handle_issue(arg);
		case SWEET_SANDBOX_OP_EXT_CONSUME:
			return sweet_sandbox_handle_consume(arg);
		case SWEET_SANDBOX_OP_SET_PROFILE:
		case SWEET_SANDBOX_OP_SET_BUILTIN:
		case SWEET_SANDBOX_OP_INIT_FROM_PID:
			sweet_sandbox_handle_apply(p, call, arg);
			return 0;
		case SWEET_SANDBOX_OP_REF_RETAIN: {
			struct sweet_sandbox_ref_args ra;
			int err = copyin(arg, &ra, sizeof(ra));
			if (err != 0) return err;
			proc_t target = sweet_sandbox_find_proc(ra.pid,
			    SWEET_SANDBOX_CHECK_BY_AUDIT_TOKEN, ra.pidversion);
			if (target == NULL) return ESRCH;
			uint64_t ref = proc_uniqueid(target);
			proc_rele(target);
			return copyout(&ref, (user_addr_t)ra.reference, sizeof(ref));
		}
		case SWEET_SANDBOX_OP_STATE_FLAG: {
			struct sweet_sandbox_state_flag_args sf;
			int err = copyin(arg, &sf, sizeof(sf));
			if (err != 0) return err;
			proc_t target = sweet_sandbox_find_proc(sf.pid,
			    SWEET_SANDBOX_CHECK_BY_AUDIT_TOKEN, sf.pidversion);
			if (target == NULL) return ESRCH;
			bool tracked = sweet_sandbox_is_tracked(target, false);
			proc_rele(target);
			return tracked ? 0 : EINVAL;
		}
		default:
			break;
		}
	}
	switch (call) {
	case SWEET_SANDBOX_OP_CONTAINER_PATH: /* container path (audit token / pid) */
	case SWEET_SANDBOX_OP_EXT_ISSUE:      /* extension issue */
	case SWEET_SANDBOX_OP_EXT_CONSUME:    /* extension consume */
	case SWEET_SANDBOX_OP_CONTAINER_EXP:  /* container expected */
		return ENOENT;
	default:
		return 0;
	}
}

static const struct mac_policy_ops sweet_amfi_mac_ops = {
	.mpo_vnode_check_signature = sweet_amfi_vnode_check_signature,
};

/*
 * Privileges for non-root processes come from MAC policies (priv_check_cred
 * -> mac_priv_grant); on iOS Sandbox/AMFI grant them. Without a grant UIKit
 * apps die in CoreAnimation setup: work_interval_create(CA_CLIENT) needs
 * PRIV_WORK_INTERVAL ("Failed to create work interval", SpringBoard).
 * Grant that one; log the first denial of each other privilege per process.
 */
#define SWEET_PRIV_LOG_MAX      64
static struct {
	int  priv;
	char name[20];
} sweet_priv_logged[SWEET_PRIV_LOG_MAX];
static int sweet_priv_logged_count;

static int
sweet_sandbox_priv_grant(kauth_cred_t cred __unused, int priv)
{
	if (priv == PRIV_WORK_INTERVAL) {
		return 0;
	}
	char name[20];
	proc_selfname(name, sizeof(name));
	for (int i = 0; i < sweet_priv_logged_count; i++) {
		if (sweet_priv_logged[i].priv == priv &&
		    strncmp(sweet_priv_logged[i].name, name, sizeof(name)) == 0) {
			return EPERM;
		}
	}
	if (sweet_priv_logged_count < SWEET_PRIV_LOG_MAX) {
		sweet_priv_logged[sweet_priv_logged_count].priv = priv;
		strlcpy(sweet_priv_logged[sweet_priv_logged_count].name, name, sizeof(name));
		sweet_priv_logged_count++;
		printf("SWEET Sandbox: %s privilege %d denied\n", name, priv);
	}
	return EPERM;
}

static const struct mac_policy_ops sweet_sandbox_mac_ops = {
	.mpo_policy_syscall = sweet_sandbox_syscall,
	.mpo_priv_grant = sweet_sandbox_priv_grant,
	.mpo_cred_label_associate_fork = sweet_sandbox_cred_label_associate_fork,
	.mpo_proc_notify_exec_complete = sweet_sandbox_proc_notify_exec_complete,
	.mpo_proc_notify_exit = sweet_sandbox_proc_notify_exit,
};

static struct mac_policy_conf sweet_sandbox_mac_conf = {
	.mpc_name = "Sandbox",
	.mpc_fullname = "SWEET permissive sandbox stand-in",
	.mpc_ops = &sweet_sandbox_mac_ops,
};

static mac_policy_handle_t sweet_sandbox_mac_handle;

static struct mac_policy_conf sweet_amfi_mac_conf = {
	.mpc_name = "SWEET AMFI",
	.mpc_fullname = "SWEET built-in Mobile File Integrity",
	.mpc_ops = &sweet_amfi_mac_ops,
};

static mac_policy_handle_t sweet_amfi_mac_handle;

/* Called from bsd_init once MAC policies can register, before any exec. */
void sweet_amfi_policy_register(void);

void
sweet_amfi_policy_register(void)
{
	int error = mac_policy_register(&sweet_amfi_mac_conf, &sweet_amfi_mac_handle, NULL);
	printf("SWEET AMFI: platform binary policy %s (%d)\n",
	    error ? "NOT registered" : "registered", error);
	error = mac_policy_register(&sweet_sandbox_mac_conf, &sweet_sandbox_mac_handle, NULL);
	printf("SWEET Sandbox: permissive policy %s (%d)\n",
	    error ? "NOT registered" : "registered", error);
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
