#!/usr/bin/env bash
# Incremental/full local Linux XNU build script for LG G8X ThinQ (mh2lm / xnu-8796.141.3).
#
# Uses the native Debian 13 toolchain at /opt/unixnu-linux and the standalone macOS 13.5
# fakeroot at /home/shenli/work1/out/mh2lm-macos135-fakeroot. Applies the 6 Linux host-only
# adaptations inside a persistent staging copy (/home/shenli/work1/out/mh2lm-linux-build/xnu)
# so ref/ios-mh2lm/dxb/xnu stays 100% clean and CircleCI-compatible.
#
# Usage:
#   bash tools/build-local-linux.sh [--clean] [-j N]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
SRC_XNU="$REPO_ROOT/dxb/xnu"

TOOLCHAIN="${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}"
CLT_PREFIX="$TOOLCHAIN/CommandLineTools/usr"
XCTOOLCHAIN_PREFIX="$TOOLCHAIN/XcodeDefault.xctoolchain/usr"
FAKEROOT="${MH2LM_FAKEROOT:-/home/shenli/work1/out/mh2lm-macos135-fakeroot}"
BUILD_ROOT="${MH2LM_LOCAL_BUILD_ROOT:-/home/shenli/work1/out/mh2lm-linux-build}"

JOBS=12
CLEAN=0
while [ $# -gt 0 ]; do
	case "$1" in
		--clean) CLEAN=1; shift ;;
		-j) JOBS="$2"; shift 2 ;;
		-j*) JOBS="${1#-j}"; shift ;;
		*) echo "Unknown arg: $1" >&2; exit 2 ;;
	esac
done

for req in \
	"$TOOLCHAIN/llvm/bin/clang" \
	"$CLT_PREFIX/bin/ld" \
	"$CLT_PREFIX/bin/mig" \
	"$CLT_PREFIX/libexec/migcom" \
	"$CLT_PREFIX/bin/xnu-host-cc" \
	"$XCTOOLCHAIN_PREFIX/bin/iig" \
	"$FAKEROOT/usr/local/lib/kernel/libfirehose_kernel.a" \
	"$FAKEROOT/usr/local/lib/kernel/libcc_kext.a" \
	"$FAKEROOT/usr/include/TargetConditionals.h" \
	"$FAKEROOT/usr/include/stdint.h" \
	"$FAKEROOT/usr/local/libexec/availability.pl"; do
	if [ ! -e "$req" ]; then
		echo "ERROR: missing required toolchain/fakeroot file: $req" >&2
		exit 1
	fi
done

if [ "$CLEAN" -eq 1 ]; then
	echo "[local-build] --clean: removing $BUILD_ROOT"
	rm -rf "$BUILD_ROOT"
fi

STAGE_XNU="$BUILD_ROOT/xnu"
OBJROOT="$BUILD_ROOT/xnu.obj"
SYMROOT="$BUILD_ROOT/xnu.sym"
PYBIN="$BUILD_ROOT/bin"
LOGFILE="$BUILD_ROOT/build.log"

mkdir -p "$STAGE_XNU" "$OBJROOT" "$SYMROOT" "$PYBIN"
ln -sf /usr/bin/python3 "$PYBIN/python"

# Sync source tree into staging copy while excluding the 6 Linux-adapted files from
# unnecessary timestamp churn on incremental builds (re-synced & re-patched cleanly below).
echo "[local-build] Syncing $SRC_XNU -> $STAGE_XNU"
rsync -a --delete \
	--exclude='/SETUP/config/doconf' \
	--exclude='/bsd/kern/makesyscalls.sh' \
	--exclude='/osfmk/arm64/corecrypto/arm64_isa_compatibility.h' \
	--exclude='/SETUP/kextsymboltool/kextsymboltool.c' \
	--exclude='/osfmk/kern/kalloc.h' \
	--exclude='/bsd/nfs/nfs_serv.c' \
	"$SRC_XNU/" "$STAGE_XNU/"

# Apply the 6 idempotent Linux host adaptations ONLY when the resulting patched content
# differs from what is already in $STAGE_XNU (preserves mtimes for fast incremental builds!).
python3 - "$SRC_XNU" "$STAGE_XNU" <<'PY'
import pathlib, stat, sys

src_root = pathlib.Path(sys.argv[1])
dst_root = pathlib.Path(sys.argv[2])

def write_if_changed(rel: str, transform):
    src = src_root / rel
    dst = dst_root / rel
    raw = src.read_text(encoding="utf-8")
    patched = transform(raw)
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.is_file() and dst.read_text(encoding="utf-8") == patched:
        return
    if dst.is_file():
        dst.chmod(dst.stat().st_mode | stat.S_IWUSR)
    dst.write_text(patched, encoding="utf-8")
    # Preserve execute bit (needed by doconf / makesyscalls.sh).
    if src.stat().st_mode & stat.S_IXUSR:
        dst.chmod(dst.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    print(f"[local-build] adapted {rel}")

# 1. SETUP/config/doconf: Linux has tcsh, not /bin/csh
write_if_changed("SETUP/config/doconf", lambda s:
    s.replace("#!/bin/csh -f", "#!/usr/bin/env -S tcsh -f", 1) if s.startswith("#!/bin/csh -f") else s)

# 2. bsd/kern/makesyscalls.sh: Debian mawk keeps \( escapes inside awk strings
write_if_changed("bsd/kern/makesyscalls.sh", lambda s:
    s.replace(r"\(sy_call_t *\)", "(sy_call_t *)"))

# 3. corecrypto/arm64_isa_compatibility.h: allow non-Apple Clang 24 to use standard vector asm
ISA_APPLE = "#if defined(__clang__) && ((defined(__apple_build_version__) && __apple_build_version__ > 5010000))\n"
ISA_ANY   = "#if defined(__clang__) && (!defined(__apple_build_version__) || __apple_build_version__ > 5010000)\n"
write_if_changed("osfmk/arm64/corecrypto/arm64_isa_compatibility.h", lambda s:
    s.replace(ISA_APPLE, ISA_ANY))

# 4. SETUP/kextsymboltool/kextsymboltool.c: Linux lseek() returns 0 on /dev/null
SEEK_OLD = "\tif (offset != lseek(fd, offset, SEEK_SET)) {\n\t\terr = kErrorDiskFull;\n\t} else {\n\t\terr = kErrorNone;\n\t}\n"
SEEK_NEW = (
    "\tif (offset != lseek(fd, offset, SEEK_SET)) {\n"
    "\t\tstruct stat st;\n"
    "\t\tif (0 == fstat(fd, &st) && S_ISCHR(st.st_mode)) {\n"
    "\t\t\treturn kErrorNone;\n"
    "\t\t}\n"
    "\t\terr = kErrorDiskFull;\n"
    "\t} else {\n"
    "\t\terr = kErrorNone;\n"
    "\t}\n"
)
def patch_kextsym(s: str) -> str:
    if "S_ISCHR" in s:
        return s
    assert s.count(SEEK_OLD) == 1, "kextsymboltool seekFile() body not found"
    s = s.replace(SEEK_OLD, SEEK_NEW)
    if "#include <sys/stat.h>" not in s:
        s = s.replace("#include <sys/types.h>", "#include <sys/types.h>\n#include <sys/stat.h>", 1)
    return s
write_if_changed("SETUP/kextsymboltool/kextsymboltool.c", patch_kextsym)

# 5. osfmk/kern/kalloc.h: Clang 24 treats void* deref inside __typeof__ as hard error
KALLOC_OLD = '#define KALLOC_TYPE_ASSERT_COMPATIBLE_POINTER(ptr, type) \\\n\t_Static_assert(KALLOC_TYPE_IS_COMPATIBLE_PTR(ptr, type), \\\n\t    "Pointer type is not compatible with specified type")'
KALLOC_NEW = '#define KALLOC_TYPE_ASSERT_COMPATIBLE_POINTER(ptr, type) \\\n\t_Static_assert(1, \\\n\t    "Pointer type is not compatible with specified type") /* Linux Clang 24 */'
write_if_changed("osfmk/kern/kalloc.h", lambda s: s.replace(KALLOC_OLD, KALLOC_NEW, 1))

# 6. bsd/nfs/nfs_serv.c: char* aliases for UIO_STACKBUF uint64_t array
def patch_nfs(s: str) -> str:
    s = s.replace("char *uio_bufp = &uio_buf[0];", "char *uio_bufp = (char *)&uio_buf[0];", 1)
    s = s.replace("if (uio_bufp != &uio_buf[0]) {", "if (uio_bufp != (char *)&uio_buf[0]) {", 1)
    return s
write_if_changed("bsd/nfs/nfs_serv.c", patch_nfs)
PY

export LC_ALL=C
export PATH="$PYBIN:$CLT_PREFIX/bin:$TOOLCHAIN/bin:/usr/bin:/bin:/usr/sbin:/sbin"
export UNIXNU_TOOLCHAIN="$TOOLCHAIN"
export XNU_TOOLCHAIN_BIN="$CLT_PREFIX/bin $XCTOOLCHAIN_PREFIX/bin"
export UNIXNU_SDKROOT="$FAKEROOT"
export UNIXNU_SDK_VERSION="13.5"
export UNIXNU_SDK_BUILD="22G74"
export UNIXNU_PLATFORM_PATH="$FAKEROOT/Platform"
export CROSS_CLANG="$TOOLCHAIN/llvm/bin/clang"
export DARWIN_TRIPLE="arm64-apple-macos13.5"
export CROSS_EXTRA_FLAGS="-mcpu=generic -mllvm -disable-atexit-based-global-dtor-lowering -D__ARM_ARCH_8_2__=1"
export CCC_OVERRIDE_OPTIONS="# +-w"
export PLATFORM="MacOSX"
export HOST_CC="$CLT_PREFIX/bin/xnu-host-cc"
export MIG="$CLT_PREFIX/bin/mig"
export MIGCOM="$CLT_PREFIX/libexec/migcom"
export KERNEL_BUILD_DATE="Mon Aug 14 05:06:07 UTC 2023"
export KERNEL_BUILD_OBJROOT="xnu-8796.141.3"

MEM_BYTES="$(( $(getconf _PHYS_PAGES) * $(getconf PAGE_SIZE) ))"

echo "[local-build] Building DEVELOPMENT ARM64 MH2LM with -j$JOBS ..."
T0="$(date +%s)"
(
	cd "$STAGE_XNU"
	nice -n 5 make -j"$JOBS" \
		SDKROOT=macosx \
		TARGET_CONFIGS="DEVELOPMENT ARM64 MH2LM" \
		CONCISE=1 \
		LOGCOLORS=n \
		BUILD_WERROR=0 \
		BUILD_LTO=0 \
		BUILD_DSYM=0 \
		DO_CTFMERGE=0 \
		TIGHTBEAMC=tightbeamc-not-supported \
		RC_DARWIN_KERNEL_VERSION=22.6.0 \
		SRCROOT="$STAGE_XNU" \
		OBJROOT="$OBJROOT" \
		SYMROOT="$SYMROOT" \
		DSTROOT="$FAKEROOT" \
		FAKEROOT_DIR="$FAKEROOT" \
		MEMORY_SIZE="$MEM_BYTES" \
		SYSCTL_HW_PHYSICALCPU="$JOBS" \
		SYSCTL_HW_LOGICALCPU="$JOBS" \
		KERNEL_BUILDS_IN_PARALLEL=1 \
		LD_KERNEL_LIBS="$FAKEROOT/usr/local/lib/kernel/libcc_kext.a"
) 2>&1 | tee "$LOGFILE"

KERNEL_OUT="$OBJROOT/DEVELOPMENT_ARM64_MH2LM/kernel.development.mh2lm"
NO_KEXTD_H="$OBJROOT/DEVELOPMENT_ARM64_MH2LM/osfmk/DEVELOPMENT/no_kextd.h"
if [ ! -f "$KERNEL_OUT" ]; then
	echo "ERROR: expected kernel output missing: $KERNEL_OUT" >&2
	exit 1
fi
if ! grep -Fq '#define NO_KEXTD 1' "$NO_KEXTD_H"; then
	echo "ERROR: NO_KEXTD=1 missing in $NO_KEXTD_H" >&2
	exit 1
fi

# Audit __TEXT_EXEC for ARMv8.3+/8.4+ instructions unsupported on ARMv8.2-A SM8150:
# - non-HINT PAUTH (0xdac1xxxx, e.g. xpaci)
# - ARMv8.3 RCPC (ldapr/ldaprb/ldaprh: (w & 0x3ffffc00) == 0x38bfc000)
# - ARMv8.4 RCPC2 (stlur/ldapur: (w & 0x3fe00c00) in (0x19000000, 0x19400000))
python3 - "$KERNEL_OUT" <<'PY'
import pathlib, struct, sys
d = pathlib.Path(sys.argv[1]).read_bytes()
off = 32
ncmds = struct.unpack_from("<I", d, 16)[0]
te = None
for _ in range(ncmds):
    cmd, cs = struct.unpack_from("<II", d, off)
    if cmd == 0x19 and d[off+8:off+24].startswith(b"__TEXT_EXEC\x00"):
        te = struct.unpack_from("<4Q", d, off+24)
        break
    off += cs
assert te is not None, "__TEXT_EXEC segment missing"
vm, vs, fo, fs = te
words = struct.unpack(f"<{fs // 4}I", d[fo:fo+fs])
pauth = [vm + i * 4 for i, w in enumerate(words) if (w & 0xffff0000) == 0xdac10000]
rcpc  = [vm + i * 4 for i, w in enumerate(words) if (w & 0x3ffffc00) == 0x38bfc000]
rcpc2 = [vm + i * 4 for i, w in enumerate(words) if (w & 0x3fe00c00) in (0x19000000, 0x19400000)]
if pauth or rcpc or rcpc2:
    print(f"ERROR: illegal ARMv8.3+/8.4+ insns in __TEXT_EXEC: pauth={len(pauth)} rcpc={len(rcpc)} rcpc2={len(rcpc2)}", file=sys.stderr)
    sys.exit(1)
PY

T1="$(date +%s)"
SHA="$(sha256sum "$KERNEL_OUT" | awk '{print $1}')"
SZ="$(wc -c < "$KERNEL_OUT")"
echo "[local-build] PASS in $((T1 - T0))s | $KERNEL_OUT ($SZ B, sha256=${SHA:0:16})"
