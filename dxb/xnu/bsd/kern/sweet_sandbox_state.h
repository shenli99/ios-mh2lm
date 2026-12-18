/*
 * Pure-logic per-process sandbox state tracker for SWEET permissive Sandbox stand-in (B5).
 *
 * Host-testable with ASan/UBSan and mutation testing (zero kernel-only dependencies).
 * Tracks which processes have applied a sandbox profile (via seatbelt-profiles entitlement
 * at exec, sandbox_apply/sandbox_init/sandbox_init_from_pid, or fork inheritance) so that
 * sandbox_check(pid, NULL, 0) answers 1 for sandboxed services such as MessagesBlastDoorService
 * and IDSBlastDoorService, without confining or blocking any operations.
 */
#ifndef SWEET_SANDBOX_STATE_H
#define SWEET_SANDBOX_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWEET_SANDBOX_PROFILE_MAX        40u
#define SWEET_SANDBOX_MAX_PROCS          1024u
#define SWEET_SANDBOX_FLAG_REPORTED      0x1u

/* libsystem_sandbox __mac_syscall("Sandbox", call, arg) op numbers */
#define SWEET_SANDBOX_OP_SET_PROFILE     0
#define SWEET_SANDBOX_OP_SET_BUILTIN     1
#define SWEET_SANDBOX_OP_CHECK           2
#define SWEET_SANDBOX_OP_CONTAINER_PATH  4
#define SWEET_SANDBOX_OP_EXT_ISSUE       5
#define SWEET_SANDBOX_OP_EXT_CONSUME     6
#define SWEET_SANDBOX_OP_REF_RETAIN      0x1c
#define SWEET_SANDBOX_OP_INIT_FROM_PID   0x1e
#define SWEET_SANDBOX_OP_STATE_FLAG      0x41
#define SWEET_SANDBOX_OP_CONTAINER_EXP   0x43

#define SWEET_SANDBOX_CHECK_BY_AUDIT_TOKEN 0x40000000ULL
#define SWEET_SANDBOX_CHECK_BY_UNIQUEID    0x80000000ULL
#define SWEET_SANDBOX_CHECK_BY_REFERENCE   (SWEET_SANDBOX_CHECK_BY_AUDIT_TOKEN | SWEET_SANDBOX_CHECK_BY_UNIQUEID)

struct sweet_sandbox_check_args {
	uint64_t result;      /* user address of 40-byte output buffer; first u64 = 1 if sandboxed */
	int64_t  pid;
	uint64_t operation;   /* user address of operation string, or 0 for "is sandboxed?" */
	uint64_t filter_type;
	uint64_t filter_arg;
	uint64_t flags;
	uint64_t id;          /* pidversion (audit token), uniqueid, or reference */
};

struct sweet_sandbox_state_flag_args {
	int64_t  pid;
	uint64_t pidversion;
	uint64_t name;
};

struct sweet_sandbox_ref_args {
	int64_t  pid;
	uint64_t pidversion;
	uint64_t reference;
};

#define SWEET_SANDBOX_TOKEN_SIZE 0x800u

struct sweet_sandbox_issue_args {
	uint64_t extension_class;
	uint64_t type;
	uint64_t name;
	uint64_t flags;
	uint64_t token;
	int64_t  pid;
	uint64_t pidversion;
};

struct sweet_sandbox_consume_args {
	uint64_t token;
	uint64_t length;
	uint64_t handle;
};

struct sweet_sandbox_entry {
	uint64_t uniqueid;
	uint32_t flags;
	char     profile[SWEET_SANDBOX_PROFILE_MAX];
};

struct sweet_sandbox_table {
	struct sweet_sandbox_entry entries[SWEET_SANDBOX_MAX_PROCS];
	uint32_t count;
	uint32_t total_recorded;
};

static inline void
sweet_sandbox_copy_str(char *dst, size_t dst_cap, const char *src, size_t src_len)
{
	if (!dst || dst_cap == 0u) return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	size_t n = (src_len < dst_cap - 1u) ? src_len : (dst_cap - 1u);
	if (n > 0u) memcpy(dst, src, n);
	dst[n] = '\0';
}

static inline const char *
sweet_sandbox_skip_ws(const char *s, const char *end)
{
	while (s < end && (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')) {
		s++;
	}
	return s;
}

static inline bool
sweet_sandbox_expect_tok(const char **s, const char *end, const char *tok)
{
	size_t len = strlen(tok);
	const char *at = sweet_sandbox_skip_ws(*s, end);
	if ((size_t)(end - at) < len || memcmp(at, tok, len) != 0) {
		return false;
	}
	*s = at + len;
	return true;
}

/*
 * Parse the first <string> inside <key>seatbelt-profiles</key><array>...</array>
 * from a code-signature XML entitlements payload. Returns true if found.
 */
static inline bool
sweet_sandbox_extract_seatbelt_profile(const char *xml, size_t xml_len,
    char *out, size_t out_cap)
{
	static const char kKey[] = "<key>seatbelt-profiles</key>";
	const size_t key_len = sizeof(kKey) - 1u;
	if (!xml || !out || out_cap < 2u || xml_len < key_len) return false;

	const char *end = xml + xml_len;
	const char *s = xml;
	bool found_key = false;
	while ((size_t)(end - s) >= key_len) {
		if (*s == '<' && memcmp(s, kKey, key_len) == 0) {
			s += key_len;
			found_key = true;
			break;
		}
		s++;
	}
	if (!found_key) return false;
	if (!sweet_sandbox_expect_tok(&s, end, "<array>")) return false;
	if (!sweet_sandbox_expect_tok(&s, end, "<string>")) return false;

	const char *e = s;
	while (e < end && *e != '<') e++;
	size_t plen = (size_t)(e - s);
	if (plen == 0u || !sweet_sandbox_expect_tok(&e, end, "</string>")) return false;

	sweet_sandbox_copy_str(out, out_cap, s, plen);
	return true;
}

static inline struct sweet_sandbox_entry *
sweet_sandbox_table_lookup(struct sweet_sandbox_table *tbl, uint64_t uniqueid)
{
	if (!tbl || uniqueid == 0ULL) return NULL;
	for (uint32_t i = 0u; i < tbl->count; ++i) {
		if (tbl->entries[i].uniqueid == uniqueid) {
			return &tbl->entries[i];
		}
	}
	return NULL;
}

/* Returns 0 if newly recorded, 1 if already present, -1 if table full or invalid. */
static inline int
sweet_sandbox_table_record(struct sweet_sandbox_table *tbl, uint64_t uniqueid,
    const char *profile)
{
	if (!tbl || uniqueid == 0ULL || !profile || !profile[0]) return -1;
	if (sweet_sandbox_table_lookup(tbl, uniqueid) != NULL) return 1;
	if (tbl->count >= SWEET_SANDBOX_MAX_PROCS) return -1;
	struct sweet_sandbox_entry *e = &tbl->entries[tbl->count++];
	e->uniqueid = uniqueid;
	e->flags = 0u;
	sweet_sandbox_copy_str(e->profile, sizeof(e->profile), profile, strlen(profile));
	tbl->total_recorded++;
	return 0;
}

static inline int
sweet_sandbox_table_inherit(struct sweet_sandbox_table *tbl,
    uint64_t parent_uid, uint64_t child_uid)
{
	if (!tbl || parent_uid == 0ULL || child_uid == 0ULL || parent_uid == child_uid) {
		return 1;
	}
	struct sweet_sandbox_entry *parent = sweet_sandbox_table_lookup(tbl, parent_uid);
	if (!parent) return 1;
	char prof[SWEET_SANDBOX_PROFILE_MAX];
	sweet_sandbox_copy_str(prof, sizeof(prof), parent->profile, strlen(parent->profile));
	return sweet_sandbox_table_record(tbl, child_uid, prof);
}

static inline bool
sweet_sandbox_table_forget(struct sweet_sandbox_table *tbl, uint64_t uniqueid)
{
	struct sweet_sandbox_entry *e = sweet_sandbox_table_lookup(tbl, uniqueid);
	if (!e) return false;
	*e = tbl->entries[--tbl->count];
	return true;
}

/*
 * Format a syntactically valid sandbox extension token string for op 5 (__sandbox_extension_issue)
 * so sandboxed daemons (assetsd, MobileSMS, BlastDoor) receive a non-NULL XPC-passable token.
 * Returns written length (excluding NUL) or 0 on overflow/invalid args.
 */
static inline size_t
sweet_sandbox_format_token(char *out, size_t out_cap,
    const char *ext_class, const char *name)
{
	static const char kPrefix[] =
	    "0000000000000000000000000000000000000000000000000000000000000000"
	    ";00;00000000;00000000;00000000;";
	static const char kHex[] = "0123456789abcdef";
	if (!out || out_cap < sizeof(kPrefix) + 19u || !ext_class) return 0u;
	if (!name) name = "";
	const size_t clen = strlen(ext_class);
	const size_t nlen = strlen(name);
	const size_t need = (sizeof(kPrefix) - 1u) + 16u + 1u + clen + 1u + nlen;
	if (need + 1u > out_cap) return 0u;

	size_t pos = 0u;
	memcpy(out + pos, kPrefix, sizeof(kPrefix) - 1u);
	pos += sizeof(kPrefix) - 1u;
	uint64_t cl64 = (uint64_t)clen;
	for (int shift = 60; shift >= 0; shift -= 4) {
		out[pos++] = kHex[(cl64 >> shift) & 0xfu];
	}
	out[pos++] = ';';
	if (clen > 0u) {
		memcpy(out + pos, ext_class, clen);
		pos += clen;
	}
	out[pos++] = ';';
	if (nlen > 0u) {
		memcpy(out + pos, name, nlen);
		pos += nlen;
	}
	out[pos] = '\0';
	return pos;
}

#ifdef __cplusplus
}
#endif

#endif /* SWEET_SANDBOX_STATE_H */
