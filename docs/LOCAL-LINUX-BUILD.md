# MH2LM Local Linux XNU Build Guide

This document records the native Linux XNU cross-compilation workflow for LG G8X ThinQ (`mh2lm` / SM8150 / iOS 16.7.16 / `xnu-8796.141.3`), validated on real silicon from `0285` onward.

- **Build time**: **~55 s clean** / **~6 s incremental** (vs ~15 min on CircleCI macOS).
- **Source tree cleanliness**: `ref/ios-mh2lm/dxb/xnu` is **never** modified with Linux-only hacks; all 6 host adaptations are applied idempotently inside a staging directory so the repo remains 100% compatible with CircleCI (see [CLOUD-BUILD-CIRCLECI.md](CLOUD-BUILD-CIRCLECI.md)).

---

## 1. Environment Layout

| Component | Path | Notes |
|---|---|---|
| Native Linux Darwin Toolchain | `/opt/unixnu-linux` | Debian 13 Clang 24 (`__builtin_xnu_type_*`), `ld64-956.6`, `mig`/`migcom`, `xnu-host-cc`, adaptive `iig`, `libtool`, `strip`, `codesign` |
| Standalone macOS 13.5 Fakeroot | `/home/shenli/work1/out/mh2lm-macos135-fakeroot` | ~34 MB: macOS 13.5 Kernel/SDK headers (from CircleCI `xnu-buildtree`) + ARMv8.2-A `libfirehose_kernel.a` & `libcc_kext.a` |
| Persistent Staging & Object Tree | `/home/shenli/work1/out/mh2lm-linux-build` | Contains `xnu/` (staging copy), `xnu.obj/`, `xnu.sym/`, `bin/`, `build.log` |
| Kernel Output | `/home/shenli/work1/out/mh2lm-linux-build/xnu.obj/DEVELOPMENT_ARM64_MH2LM/kernel.development.mh2lm` | ~17.4 MB ARM64 Mach-O (18 segments; omits `__CTF` via `DO_CTFMERGE=0`) |
| Build Script | `tools/build-local-linux.sh` | One-command incremental or `--clean` build with automatic post-link checks |

---

## 2. Quick Usage

### Incremental rebuild (~6 s)
```bash
bash /home/shenli/work1/ref/ios-mh2lm/tools/build-local-linux.sh
```

### Full clean rebuild (~55 s)
```bash
bash /home/shenli/work1/ref/ios-mh2lm/tools/build-local-linux.sh --clean
```

### Custom parallelism
```bash
bash /home/shenli/work1/ref/ios-mh2lm/tools/build-local-linux.sh -j12
```

---

## 3. Staging-Only Linux Adaptations (6 Patches)

`tools/build-local-linux.sh` syncs `dxb/xnu` into `/home/shenli/work1/out/mh2lm-linux-build/xnu` via `rsync -a --delete` (excluding the 6 files below) and patches them only when content changes so object mtimes stay intact for fast incremental builds:

1. `SETUP/config/doconf`: `#!/bin/csh -f` -> `#!/usr/bin/env -S tcsh -f` (Linux uses `tcsh`).
2. `bsd/kern/makesyscalls.sh`: remove `\(sy_call_t *\)` backslash escapes rejected by Debian `mawk`.
3. `osfmk/arm64/corecrypto/arm64_isa_compatibility.h`: allow non-Apple Clang 24 (`!defined(__apple_build_version__)`) to use standard vector crypto assembly macros.
4. `SETUP/kextsymboltool/kextsymboltool.c`: allow `lseek()` returning `0` on `/dev/null` (`S_ISCHR`).
5. `osfmk/kern/kalloc.h`: relax `KALLOC_TYPE_ASSERT_COMPATIBLE_POINTER` (`void *` deref inside `__typeof__` is a hard error in Clang 24).
6. `bsd/nfs/nfs_serv.c`: add `(char *)` cast for `UIO_STACKBUF` `uint64_t` buffer pointer aliases.

---

## 4. Critical SM8150 (ARMv8.2-A) Compiler & Static Library Rules

Qualcomm SM8150 (Kryo 485) implements **ARMv8.2-A + Crypto** and does **NOT** implement ARMv8.3+ PAUTH (`xpaci`), ARMv8.3 RCPC (`ldapr`), or ARMv8.4 RCPC2 (`stlur`/`ldapur`).

### Pitfall 1: Upstream Clang 24 defaults `-target arm64-apple-macos13.5` to `-target-cpu apple-m1`
Even when XNU passes `-march=armv8.2-a+crypto`, Clang 24 keeps `apple-m1` CPU features enabled unless overridden, leaking:
- **160 illegal `xpaci` (`0xdac143eX`) instructions** into `__builtin_return_address(0)` (including `_panic+0x18`, causing infinite `ESR=0x02000000` recursion during early boot right after `SWEET EARLY 5`).
- Missing `__ARM_ARCH_8_2__` macro (Apple Clang predefines it for `-march=armv8.2-a+crypto`; used by `machine_cpuid.c`, `cswitch.s`, `machine_routines_asm.s`).

**Solution (enforced in `tools/build-local-linux.sh`)**:
```bash
export CROSS_EXTRA_FLAGS="-mcpu=generic -mllvm -disable-atexit-based-global-dtor-lowering -D__ARM_ARCH_8_2__=1"
```

### Pitfall 2: Static libraries in `mh2lm-macos135-fakeroot` must also be pure ARMv8.2-A
A `libfirehose_kernel.a` compiled with default `apple-m1` embeds `ldapr` (`0xf8bfc2ff`) and `stlur` (`0xd9010308`) inside `_firehose_buffer_stream_chunk_install`, causing `undefined kernel instruction @sleh.c:952` during multi-core boot.

If `libfirehose_kernel.a` ever needs to be rebuilt from `libdispatch`:
```bash
/opt/unixnu-linux/llvm/bin/clang \
  -target arm64-apple-macos13.5 -mcpu=generic -march=armv8.2-a+crypto -D__ARM_ARCH_8_2__=1 \
  -std=gnu11 -Os -mkernel -nostdinc -Wno-packed \
  -DKERNEL=1 -DDISPATCH_USE_DTRACE=0 \
  -DOS_ATOMIC_CONFIG_MEMORY_ORDER_DEPENDENCY=1 -DOS_ATOMIC_CONFIG_STARVATION_FREE_ONLY=0 \
  -I/home/shenli/work1/ref/UniXNU-src/out/feeds/libdispatch-d8f167ce \
  -I/home/shenli/work1/out/mh2lm-macos135-fakeroot/System/Library/Frameworks/Kernel.framework/PrivateHeaders \
  -I/home/shenli/work1/out/mh2lm-macos135-fakeroot/System/Library/Frameworks/Kernel.framework/Headers \
  -I/home/shenli/work1/out/mh2lm-macos135-fakeroot/usr/local/include/os \
  -I/home/shenli/work1/out/mh2lm-macos135-fakeroot/usr/local/include/firehose \
  -I/home/shenli/work1/out/mh2lm-macos135-fakeroot/usr/include \
  -I/home/shenli/work1/out/mh2lm-macos135-fakeroot/usr/local/include \
  -I/home/shenli/work1/ref/ios-mh2lm/dxb/xnu/EXTERNAL_HEADERS \
  -c /home/shenli/work1/ref/UniXNU-src/out/feeds/libdispatch-d8f167ce/src/firehose/firehose_buffer.c \
  -o /tmp/firehose_buffer_v82.o
/opt/unixnu-linux/CommandLineTools/usr/bin/libtool -static \
  -o /home/shenli/work1/out/mh2lm-macos135-fakeroot/usr/local/lib/kernel/libfirehose_kernel.a \
  /tmp/firehose_buffer_v82.o
rm -f /tmp/firehose_buffer_v82.o
```

### Automatic Post-Link Verification (built into `tools/build-local-linux.sh`)
Every build automatically asserts:
1. `osfmk/DEVELOPMENT/no_kextd.h` contains `#define NO_KEXTD 1`.
2. `__TEXT_EXEC` contains **0** non-HINT PAUTH (`0xdac1xxxx`), **0** ARMv8.3 RCPC (`ldapr`), and **0** ARMv8.4 RCPC2 (`stlur`/`ldapur`) instructions.

---

## 5. Pre-Flight Tests, Packaging & Safe Boot

1. **Run host unit/mutation tests & CI marker check**:
   ```bash
   python3 /home/shenli/work1/ref/ios-mh2lm/tools/tests/test-mh2lm-w5-apple80211.py
   python3 /home/shenli/work1/ref/ios-mh2lm/tools/tests/test-mh2lm-w3b-wcn3990.py /home/shenli/work1/ref/ios-mh2lm/dxb/xnu
   ```
2. **Build locally**:
   ```bash
   bash /home/shenli/work1/ref/ios-mh2lm/tools/build-local-linux.sh
   ```
3. **Single-image `4.75g` bootimg v1 repackaging**:
   - Start from the previous verified `boot-16k-<prev>-gpioirq-panel-pipeline-qupv3-475g.img`.
   - Replace **only** `::/EFI/UniXNU/Payloads/kernel.macho` in the FAT32 ESP ramdisk slice.
   - Read back and verify bit-exact equality for:
     - `::/EFI/UniXNU/Payloads/kernel.macho`
     - `::/EFI/UniXNU/unixnu.toml` (**1,072 B**)
     - `::/EFI/UniXNU/Payloads/kernel.macho.adt` (**31,048 B**)
   - Recompute Android bootimg v1 SHA-1 at header offset `576..596`.
4. **Boot via `fastboot boot` ONLY (NEVER `fastboot flash`)**:
   ```bash
   fastboot -s LMG850UM856c643b boot /home/shenli/work1/out-bs/boot-16k-<num>-gpioirq-panel-pipeline-qupv3-475g.img
   ```
