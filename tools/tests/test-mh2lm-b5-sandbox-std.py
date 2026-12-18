#!/usr/bin/env python3
"""Host ASan/UBSan + mutation test for B5 BlastDoor sandbox tracking & Driver Standardization."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
XNU = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT / "dxb" / "xnu"
KERN = XNU / "bsd" / "kern"
BSD_DEV = XNU / "bsd" / "dev"
ARM = XNU / "iokit" / "Kernel" / "arm"


def check_static_invariants():
    bsd_init = (KERN / "bsd_init.c").read_text()
    assert "sweet_pdp_net" not in bsd_init, "bsd_init.c must not contain manual PDP hooks"
    assert "sweet_wifi_" not in bsd_init, "bsd_init.c must not contain manual Wi-Fi hooks"

    wifi_c = (BSD_DEV / "sweet_wifi_net.c").read_text()
    assert "net_init_add(sweet_wifi_early_attach_cb)" in wifi_c
    assert "sweet_wifi_ensure_ifnamer_control" not in wifi_c
    assert "sweet_wifi_schedule_early_attach(" in (ARM / "IOQcomWlanInterface.cpp").read_text()

    clk_cpp = (ARM / "IOQcomClock.cpp").read_text()
    rpmhcc_cpp = (ARM / "IOQcomRPMhCC.cpp").read_text()
    assert "registerService();" in clk_cpp, "IOQcomClockProvider must call registerService()"
    assert "registerService();" in rpmhcc_cpp, "IOQcomRPMhCC must call registerService()"
    assert rpmhcc_cpp.count("waitForClockVote(") >= 2, "IOQcomRPMhCC must use SweetRPMh::waitForClockVote"

    icnss_cpp = (ARM / "IOQcomICNSS.cpp").read_text()
    assert "rpmh->waitForExecutorReady(" in icnss_cpp
    assert "rpmh->waitForClockVote(" in icnss_cpp
    assert "IOSleep(20u)" not in icnss_cpp and "IOSleep(2u)" not in icnss_cpp

    pil_cpp = (ARM / "IOQcomPIL.cpp").read_text()
    assert pil_cpp.count("rpmh->waitForExecutorReady(") >= 2
    assert "rpmh->waitForDisplayPower(" in pil_cpp
    assert "rpmh->waitForClockVote(" in pil_cpp
    assert "qrtr->addServiceWatcher(" in pil_cpp
    assert "IOSleep(50u)" not in pil_cpp
    assert "IOSleep(100u)" not in pil_cpp
    assert "IOSleep(150u)" not in pil_cpp
    assert "IOSleep(300u)" not in pil_cpp
    assert "IOSleep(500u)" not in pil_cpp

    amfi_c = (KERN / "sweet_amfi.c").read_text()
    assert "sweet_sandbox_state.h" in amfi_c
    assert "mpo_cred_label_associate_fork" in amfi_c
    assert "mpo_proc_notify_exec_complete" in amfi_c
    assert "mpo_proc_notify_exit" in amfi_c
    assert "SWEET_SANDBOX_OP_CHECK" in amfi_c

    adt_py = (ROOT / "tools" / "mk-mh2lm-mdss-adt.py").read_text()
    assert "--wlan" in adt_py and "b'qcom,wcn3990-wifi\\0'" in adt_py

    print("PASS: B5 & Driver Standardization static architectural invariants")


HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "sweet_sandbox_state.h"

static void test_seatbelt_xml(void) {
    char prof[SWEET_SANDBOX_PROFILE_MAX];
    const char *xml =
        "<?xml version=\"1.0\"?>\n"
        "<plist><dict>\n"
        "  <key>platform-application</key><true/>\n"
        "  <key>seatbelt-profiles</key>\n"
        "  <array>\n"
        "    <string>blastdoor-messages</string>\n"
        "  </array>\n"
        "</dict></plist>";
    assert(sweet_sandbox_extract_seatbelt_profile(xml, strlen(xml), prof, sizeof(prof)));
    assert(strcmp(prof, "blastdoor-messages") == 0);

    const char *noKey = "<plist><dict><key>foo</key><string>bar</string></dict></plist>";
    assert(!sweet_sandbox_extract_seatbelt_profile(noKey, strlen(noKey), prof, sizeof(prof)));

    const char *emptyStr = "<key>seatbelt-profiles</key><array><string></string></array>";
    assert(!sweet_sandbox_extract_seatbelt_profile(emptyStr, strlen(emptyStr), prof, sizeof(prof)));

    const char *badClose = "<key>seatbelt-profiles</key><array><string>blastdoor</array>";
    assert(!sweet_sandbox_extract_seatbelt_profile(badClose, strlen(badClose), prof, sizeof(prof)));

    const char *notArray = "<key>seatbelt-profiles</key><string>blastdoor</string>";
    assert(!sweet_sandbox_extract_seatbelt_profile(notArray, strlen(notArray), prof, sizeof(prof)));
}

static void test_table_lifecycle(void) {
    static struct sweet_sandbox_table tbl;
    memset(&tbl, 0, sizeof(tbl));

    /* Reject zero uid or empty profile */
    assert(sweet_sandbox_table_record(&tbl, 0ULL, "blastdoor") == -1);
    assert(sweet_sandbox_table_record(&tbl, 100ULL, "") == -1);

    /* Record & idempotent duplicate */
    assert(sweet_sandbox_table_record(&tbl, 101ULL, "blastdoor-messages") == 0);
    assert(sweet_sandbox_table_record(&tbl, 101ULL, "other") == 1);
    struct sweet_sandbox_entry *e = sweet_sandbox_table_lookup(&tbl, 101ULL);
    assert(e && strcmp(e->profile, "blastdoor-messages") == 0);

    /* Fork inheritance */
    assert(sweet_sandbox_table_inherit(&tbl, 101ULL, 202ULL) == 0);
    struct sweet_sandbox_entry *child = sweet_sandbox_table_lookup(&tbl, 202ULL);
    assert(child && strcmp(child->profile, "blastdoor-messages") == 0);

    /* Unsandboxed parent does not sandbox child */
    assert(sweet_sandbox_table_inherit(&tbl, 999ULL, 303ULL) == 1);
    assert(sweet_sandbox_table_lookup(&tbl, 303ULL) == NULL);

    /* Forget swaps last entry cleanly without losing remaining entries */
    assert(sweet_sandbox_table_forget(&tbl, 101ULL));
    assert(sweet_sandbox_table_lookup(&tbl, 101ULL) == NULL);
    child = sweet_sandbox_table_lookup(&tbl, 202ULL);
    assert(child && strcmp(child->profile, "blastdoor-messages") == 0);
    assert(tbl.count == 1u);
    assert(!sweet_sandbox_table_forget(&tbl, 101ULL));

    /* Fill to capacity and verify clean overflow refusal */
    for (uint32_t i = 0u; i < SWEET_SANDBOX_MAX_PROCS - 1u; ++i) {
        assert(sweet_sandbox_table_record(&tbl, 1000ULL + i, "p") == 0);
    }
    assert(tbl.count == SWEET_SANDBOX_MAX_PROCS);
    assert(sweet_sandbox_table_record(&tbl, 999999ULL, "overflow") == -1);

    /* Extension token formatting (op 5) */
    char tok[SWEET_SANDBOX_TOKEN_SIZE];
    size_t tlen = sweet_sandbox_format_token(tok, sizeof(tok), "com.apple.app-sandbox.read", "/var/mobile");
    assert(tlen > 0u && strlen(tok) == tlen);
    assert(strstr(tok, ";000000000000001a;com.apple.app-sandbox.read;/var/mobile") != NULL);
    /* Overflow refused cleanly even when out_cap > prefix+19 */
    char tight[128];
    assert(sweet_sandbox_format_token(tight, sizeof(tight), "com.apple.app-sandbox.read", "/var/mobile/Library/Preferences") == 0u);
}

int main(void) {
    test_seatbelt_xml();
    test_table_lifecycle();
    return 0;
}
"""


def run_case(td: Path, tag: str, src: str) -> int:
    sub = td / tag
    sub.mkdir(parents=True, exist_ok=True)
    (sub / "sweet_sandbox_state.h").write_text(src)
    (sub / "harness.c").write_text(HARNESS)
    exe = sub / "test"
    c = subprocess.run(
        [os.environ.get("CC", "clang"), "-std=c11", "-O1", "-g",
         "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
         "-I", str(sub), str(sub / "harness.c"), "-o", str(exe)],
        capture_output=True, text=True)
    if c.returncode != 0:
        if tag == "base":
            print("BASE COMPILE ERROR:\n", c.stderr)
        return 99
    r = subprocess.run([str(exe)], capture_output=True, text=True)
    if r.returncode != 0 and tag == "base":
        print("BASE RUN ERROR:\n", r.stderr)
    return r.returncode


def main():
    check_static_invariants()
    hdr = (KERN / "sweet_sandbox_state.h").read_text()

    mutations = [
        ("M1_wrong_seatbelt_key", hdr.replace("<key>seatbelt-profiles</key>", "<key>seatbelt-profile</key>")),
        ("M2_skip_array_check", hdr.replace("if (!sweet_sandbox_expect_tok(&s, end, \"<array>\")) return false;", "")),
        ("M3_skip_close_string_check", hdr.replace("if (plen == 0u || !sweet_sandbox_expect_tok(&e, end, \"</string>\")) return false;", "if (plen == 0u) return false;")),
        ("M4_allow_empty_profile", hdr.replace("if (plen == 0u || !sweet_sandbox_expect_tok(&e, end, \"</string>\")) return false;", "if (!sweet_sandbox_expect_tok(&e, end, \"</string>\")) return false;")),
        ("M5_allow_zero_uid", hdr.replace("if (!tbl || uniqueid == 0ULL || !profile || !profile[0]) return -1;", "if (!tbl || !profile || !profile[0]) return -1;")),
        ("M6_overwrite_existing_profile", hdr.replace("if (sweet_sandbox_table_lookup(tbl, uniqueid) != NULL) return 1;", "")),
        ("M7_skip_inherit_parent_lookup", hdr.replace("if (!parent) return 1;", "if (!parent) return sweet_sandbox_table_record(tbl, child_uid, \"x\");")),
        ("M8_broken_forget_swap", hdr.replace("*e = tbl->entries[--tbl->count];", "tbl->count--;")),
        ("M9_skip_table_full_guard", hdr.replace("if (tbl->count >= SWEET_SANDBOX_MAX_PROCS) return -1;", "")),
        ("M10_wrong_lookup_cond", hdr.replace("if (tbl->entries[i].uniqueid == uniqueid)", "if (tbl->entries[i].uniqueid != uniqueid)")),
        ("M11_skip_token_overflow_guard", hdr.replace("if (need + 1u > out_cap) return 0u;", "")),
        ("M12_wrong_token_class_hex_len", hdr.replace("uint64_t cl64 = (uint64_t)clen;", "uint64_t cl64 = (uint64_t)(clen + 1u);")),
    ]

    with tempfile.TemporaryDirectory(prefix="b5-sbx-") as tmp:
        td = Path(tmp)
        assert run_case(td, "base", hdr) == 0, "Baseline B5 sandbox test FAILED!"
        print("PASS: B5 sweet_sandbox_state host ASan/UBSan suite")
        for name, mut in mutations:
            assert mut != hdr, f"Mutation had no effect: {name}"
            rc = run_case(td, name, mut)
            assert rc != 0, f"SURVIVED mutation: {name}"
            print(f"KILLED mutation: {name} (rc={rc})")

    print(f"ALL B5 sandbox + Driver Standardization tests + {len(mutations)}/{len(mutations)} mutations PASSED!")


if __name__ == "__main__":
    main()
