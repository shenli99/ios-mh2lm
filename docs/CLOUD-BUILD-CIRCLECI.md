# CircleCI Cloud Build & Artifact Workflow (MH2LM / XNU-8796.141.3)

This document records the proven CircleCI macOS cloud-build workflow for `ref/ios-mh2lm` (branch `full-source`, target `DEVELOPMENT ARM64 MH2LM`), so we can return to it anytime for official milestone baselines or macOS-native Apple Clang / CTF / dSYM verification, while using the faster local Linux build (`tools/build-local-linux.sh`) for daily iteration.

---

## 1. Local Linux Build vs. CircleCI Cloud Build

| Aspect | Local Linux Build (`tools/build-local-linux.sh`) | CircleCI Cloud Build (`.github/workflows/circleci.yml`) |
| --- | --- | --- |
| **Host / Compiler** | WSL2 Debian 13, `/opt/unixnu-linux` (Clang 24 + `ld64-956.6` + adaptive `iig`) | CircleCI macOS runner, Xcode 15.4 (Apple Clang 15) |
| **Fakeroot / Static Libs** | Reusable `/home/shenli/work1/out/mh2lm-macos135-fakeroot/` (CircleCI headers + `arm64-apple-macos13.5` `libfirehose_kernel.a` & `libcc_kext.a`) | Built/cached dynamically by `dxb/build.sh` via `xcodebuild` |
| **Turnaround Time** | ~60s clean, ~10–20s incremental | ~3.5 min build + macOS runner queue time (0–10 min) |
| **Kernel Size** | ~17.5 MiB (`DO_CTFMERGE=0`, no `__CTF` section, `BUILD_DSYM=0`) | ~19.1 MiB (includes `__CTF` + `.dSYM` bundle in `xnu-kernel-*.gz`) |
| **Compiler Strictness** | `BUILD_WERROR=0`, `CCC_OVERRIDE_OPTIONS="# +-w"` (6 Linux host adaptations in staging copy only) | Full Apple Clang `-Werror` + `require_marker` static gate (920+ markers) |
| **Best Used For** | Daily driver iteration, Wi-Fi/UFS/MDSS bring-up, fast log turnaround | Official milestone baselines, strict `-Werror` verification, dSYM/CTF symbol archival |

---

## 2. CircleCI Project Coordinates

- **Git repository**: `github.com:shenli99/ios-mh2lm.git` (local checkout `/home/shenli/work1/ref/ios-mh2lm`)
- **Branch**: `full-source`
- **CircleCI Project UUID**: `5151f876-c95a-4add-8ea9-ed05447a404a`
- **Workflow config**: `.github/workflows/circleci.yml` (executed by CircleCI bridge / `dxb/build.sh`)
- **Build trigger**: Pushing to `origin full-source` automatically starts workflow `build-on-push` -> job `build`.

---

## 3. Pre-Push Checks (Zero Wasted CI Minutes)

Before pushing to `origin full-source` for a CircleCI build:

1. **Run relevant host ASan/UBSan + mutation suites** (e.g. Wi-Fi):
   ```bash
   python3 tools/tests/test-mh2lm-w5-apple80211.py
   python3 tools/tests/test-mh2lm-w4a-crypto.py dxb/xnu
   python3 tools/tests/test-mh2lm-w3b-wcn3990.py dxb/xnu
   python3 tools/tests/test-mh2lm-w0-icnss.py dxb/xnu
   ```
2. **Verify all `require_marker` assertions locally** (prevents CircleCI failing after 3 minutes due to a renamed symbol or log marker):
   ```bash
   python3 -c '
   import pathlib, re, shlex
   root = pathlib.Path(".")
   yml = (root / ".github/workflows/circleci.yml").read_text()
   ok = fail = 0
   for m in re.finditer(r"^\s*require_marker\s+(.+)$", yml, re.M):
       parts = shlex.split(m.group(1))
       f = root / "dxb" / parts[0]
       if f.exists() and parts[1] in f.read_text(errors="ignore"):
           ok += 1
       else:
           print(f"FAIL: {parts[0]} missing {parts[1]!r}")
           fail += 1
   print(f"require_marker: {ok} PASS, {fail} FAIL")
   assert fail == 0
   '
   ```
3. **Check Apple Clang `-Werror` pitfalls**:
   - Declare every `extern "C"` function in a header included by its `.cpp`/`.c` file (`-Wmissing-prototypes`).
   - Declare `extern` prototypes at file scope, never inside functions (`-Wnested-externs`).
   - Keep constructor initializer lists in exact member declaration order (`-Wreorder`).
   - Guard host-test-only parameters with `(void)param;` (`-Wunused-parameter`).
   - Do **not** commit the 6 Linux host adaptations (`doconf`, `makesyscalls.sh`, `kalloc.h`, etc.) into `dxb/xnu` unless verified macOS-compatible.

---

## 4. Querying Status & Downloading Artifacts via CircleCI MCP

1. **Push**: `git -C /home/shenli/work1/ref/ios-mh2lm push origin full-source` (note: push + download need network access outside the sandbox).
2. **Wait ~220 seconds** (normal compile is ~195–220s; if the macOS runner is `queued`, wait an additional ~135–180s after `started_at`).
3. **Locate job UUID** using the `circleci-ci_circleci-ci` MCP server chain:
   - `list_runs(project="5151f876-c95a-4add-8ea9-ed05447a404a", branch="full-source", limit=3)` -> match `revision == HEAD` -> `run.id`
   - `list_run_workflows(run=<run.id>)` -> `workflow.id`
   - `list_workflow_jobs(workflow=<workflow.id>)` -> verify `outcome == "succeeded"` -> `job.id`
4. **Download artifacts** using `/home/shenli/work1/logs/download.sh`:
   ```bash
   cd /home/shenli/work1/logs && bash ./download.sh <job-uuid> <build-num>
   ```
   This downloads and runs `gzip -t` on:
   - `xnu-buildtree-<build-num>.gz` (~23 MiB: `no_kextd.h`, `fakeroot/usr/local/include/*`, and built source snapshot)
   - `xnu-kernel-<build-num>.gz` (~62 MiB: `kernel.development.mh2lm`, `SHA256SUMS`, `.dSYM`, `kdk-libs/`)

---

## 5. Artifact Verification & Single-Image `4.75g` Packaging

Always verify before packaging or booting:

1. **`SHA256SUMS`** inside `xnu-kernel-<num>.gz` matches `kernel.development.mh2lm`.
2. **Binary markers**: grep the new `phase=...` strings inside `kernel.development.mh2lm`.
3. **Buildtree checks** inside `xnu-buildtree-<num>.gz`:
   - `no_kextd.h` contains `#define NO_KEXTD 1` (required so IOKit `busyState` drops to 0 and `configd`/`wifid` don't stall 5 minutes).
   - Every modified kernel file matches local `ref/ios-mh2lm/dxb/xnu/...` byte-for-byte.
4. **Single-image `4.75g` Android bootimg v1 repackaging** (`/home/shenli/work1/out-bs/boot-16k-<num>-gpioirq-panel-pipeline-qupv3-475g.img`):
   - Extract the FAT32 ESP ramdisk slice from the previous verified `4.75g` boot image.
   - Snapshot and preserve bit-exact:
     - `::/EFI/UniXNU/unixnu.toml` (**1,072 B**)
     - `::/EFI/UniXNU/Payloads/kernel.macho.adt` (**31,048 B**)
   - Replace **only** `::/EFI/UniXNU/Payloads/kernel.macho` via `mcopy -o`.
   - Read back all 3 files with `mcopy` and verify byte-exact equality.
   - Recompute Android bootimg v1 SHA-1 at header offset `576..596` over `kernel + le32(kernel_size) + ramdisk + le32(ramdisk_size) + second + le32(second_size)` (`dtbo_size == 0` excluded).
5. **Safe device boot (NEVER `fastboot flash`)**:
   ```bash
   fastboot -s LMG850UM856c643b boot /home/shenli/work1/out-bs/boot-16k-<num>-gpioirq-panel-pipeline-qupv3-475g.img
   ```

---

## 6. Known Lessons Learned

- **macOS runner queueing**: CircleCI macOS jobs occasionally stay `queued` for 2–5 minutes before `started_at`; always check `phase` before assuming failure.
- **`require_marker` drift**: Whenever refactoring a function signature (e.g., `sweet_wcn3990_start_runtime(this, isRecovery)`), update `.github/workflows/circleci.yml` and run the local `require_marker` check before pushing.
- **Standalone fakeroot sync**: If macOS SDK private headers ever change in CircleCI, refresh `/home/shenli/work1/out/mh2lm-macos135-fakeroot/usr/local/include/` from `xnu-buildtree-<num>.gz` (with `chmod -R u+w` first because `installhdrs` marks headers read-only).
- **Local Linux Clang 24 ARMv8.2-A target flags (`0285` lesson)**: Upstream Clang 24 with `-target arm64-apple-macos13.5` defaults to `-target-cpu apple-m1`, which leaks ARMv8.3+ PAUTH (`xpaci`, `0xdac143eX`) and ARMv8.3/8.4 RCPC/RCPC2 (`ldapr`, `stlur`) even with `-march=armv8.2-a+crypto` (trapping on SM8150 with `ESR=0x02000000` / `sleh.c:952`). Both XNU (`tools/build-local-linux.sh`) and `libfirehose_kernel.a` in `mh2lm-macos135-fakeroot` must be compiled with `-mcpu=generic -march=armv8.2-a+crypto -D__ARM_ARCH_8_2__=1`, and `build-local-linux.sh` audits `__TEXT_EXEC` after every link for `0` PAUTH/RCPC/RCPC2 instructions.
