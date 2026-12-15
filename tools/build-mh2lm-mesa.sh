#!/usr/bin/env bash
# Build stripped Mesa 25.0.7 static compiler/layout libraries (AIR -> NIR -> ir3 + fdl6)
# for LG G8X ThinQ (mh2lm / SM8150 Adreno 640 0x06040001).
#
# Usage:
#   bash tools/build-mh2lm-mesa.sh --host        # x86_64 Linux host archives for fake_gpu & compiler tests
#   bash tools/build-mh2lm-mesa.sh --ios         # arm64 iOS 16 (pure ARMv8.2-A) archives for hakios-metal-probe & bundle
#   bash tools/build-mh2lm-mesa.sh --both        # both host and iOS
#
# Keeps ref/ios-mh2lm clean: unpacks, patches, and builds under /home/shenli/work1/out/mesa-build.
set -euo pipefail

VERSION="25.0.7"
SHA256="592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6"

TARBALL="${MH2LM_MESA_TARBALL:-/home/shenli/work1/download/mesa-${VERSION}.tar.xz}"
HAKIOS_MESA_TOOLS="${MH2LM_HAKIOS_MESA_TOOLS:-/home/shenli/work1/ref/hakios-xnu-kernel/tools/mesa}"
BUILD_ROOT="${MH2LM_MESA_BUILD_ROOT:-/home/shenli/work1/out/mesa-build}"
VENV="${BUILD_ROOT}/venv"
TOOLCHAIN="${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}"
IOS_SDK="${MH2LM_IOS_SDK:-/home/shenli/work1/out/theos-sdks/iPhoneOS16.5.sdk}"
IOS_CLANG="${MH2LM_IOS_CLANG:-/usr/bin/clang-19}"
IOS_CLANGXX="${MH2LM_IOS_CLANGXX:-/usr/bin/clang++-19}"
IOS_LD="${MH2LM_IOS_LD:-/usr/bin/ld64.lld-19}"
IOS_AR="${MH2LM_IOS_AR:-/usr/bin/llvm-ar-19}"
IOS_RANLIB="${MH2LM_IOS_RANLIB:-/usr/bin/llvm-ranlib-19}"
IOS_STRIP="${MH2LM_IOS_STRIP:-/usr/bin/llvm-strip-19}"

MODE=""
while [ $# -gt 0 ]; do
	case "$1" in
		--host|--ios|--both) MODE="$1"; shift ;;
		*) echo "Usage: $0 [--host|--ios|--both]" >&2; exit 2 ;;
	esac
done
[ -n "$MODE" ] || MODE="--both"

if [ ! -f "$TARBALL" ]; then
	echo "ERROR: missing Mesa tarball: $TARBALL" >&2
	exit 1
fi
if [ ! -d "$HAKIOS_MESA_TOOLS/air" ]; then
	echo "ERROR: missing hakios AIR frontend: $HAKIOS_MESA_TOOLS/air" >&2
	exit 1
fi
if [ ! -x "$VENV/bin/meson" ]; then
	echo "ERROR: missing meson in $VENV/bin/meson" >&2
	exit 1
fi

export PATH="$VENV/bin:$PATH"

MESA_ARCHIVES=(
	src/compiler/air/libair.a
	src/freedreno/ir3/libfreedreno_ir3.a
	src/freedreno/isa/libir3encode.a
	src/freedreno/isa/libir3decode.a
	src/compiler/isaspec/libisaspec.a
	src/compiler/nir/libnir.a
	src/compiler/libcompiler.a
	src/freedreno/fdl/libfreedreno_layout.a
	src/freedreno/common/libfreedreno_common.a
	src/util/libmesa_util.a
	src/util/libmesa_util_sse41.a
	src/util/blake3/libblake3.a
	src/c11/impl/libmesa_util_c11.a
)

prepare_src() {
	local kind="$1"
	local src_dir="$BUILD_ROOT/src-${kind}/mesa-${VERSION}"
	local stamp_file="$src_dir/.mh2lm-patches"
	local patches=()

	if [ "$kind" = "host" ]; then
		patches=(
			"$HAKIOS_MESA_TOOLS/air-frontend.patch"
			"$HAKIOS_MESA_TOOLS/air-ir3.patch"
			"$HAKIOS_MESA_TOOLS/ir3-round-default.patch"
			"$HAKIOS_MESA_TOOLS/ir3-shift-split.patch"
			"$HAKIOS_MESA_TOOLS/ir3-ssbo-subdword.patch"
		)
	else
		patches=(
			"$HAKIOS_MESA_TOOLS/air-frontend.patch"
			"$HAKIOS_MESA_TOOLS/air-ir3.patch"
			"$HAKIOS_MESA_TOOLS/freedreno-darwin.patch"
			"$HAKIOS_MESA_TOOLS/ir3-round-default.patch"
			"$HAKIOS_MESA_TOOLS/ir3-shift-split.patch"
			"$HAKIOS_MESA_TOOLS/ir3-ssbo-subdword.patch"
			"$HAKIOS_MESA_TOOLS/osmesa-es-profile.patch"
		)
	fi

	local phash
	phash="$(cat "${patches[@]}" | sha256sum | cut -d' ' -f1)"
	if [ ! -d "$src_dir" ] || [ "$(cat "$stamp_file" 2>/dev/null || true)" != "$phash" ]; then
		echo "[mesa-${kind}] Verifying SHA-256 of $TARBALL ..."
		echo "${SHA256}  ${TARBALL}" | sha256sum -c --quiet
		rm -rf "$BUILD_ROOT/src-${kind}" "$BUILD_ROOT/build-${kind}"
		mkdir -p "$BUILD_ROOT/src-${kind}"
		echo "[mesa-${kind}] Extracting mesa-${VERSION} ..."
		tar xJf "$TARBALL" -C "$BUILD_ROOT/src-${kind}"
		for p in "${patches[@]}"; do
			echo "[mesa-${kind}] Applying $(basename "$p") ..."
			patch -s --no-backup-if-mismatch -d "$src_dir" -p1 < "$p"
		done

		if [ "$kind" = "host" ]; then
			# Guard glibc >= 2.43 C23 call_once clash in src/c11/threads.h
			python3 - "$src_dir" <<-'PY'
			import sys
			root = sys.argv[1]
			p = root + '/src/c11/threads.h'
			s = open(p).read()
			old = "typedef pthread_once_t  once_flag;\n#  define ONCE_FLAG_INIT PTHREAD_ONCE_INIT\n"
			new = ("#  if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 43)) && __GLIBC_USE(ISOC23) && !defined(__cplusplus)\n"
			       "#    define C11_LIBC_HAS_CALL_ONCE 1\n"
			       "#  else\n"
			       "typedef pthread_once_t  once_flag;\n"
			       "#    define ONCE_FLAG_INIT PTHREAD_ONCE_INIT\n"
			       "#  endif\n")
			if old in s:
			    open(p, 'w').write(s.replace(old, new))
			p = root + '/src/c11/impl/threads_posix.c'
			s = open(p).read()
			old = "call_once(once_flag *flag, void (*func)(void))\n{\n    pthread_once(flag, func);\n}\n"
			if old in s and 'C11_LIBC_HAS_CALL_ONCE' not in s:
			    i = s.index(old)
			    j = s.rfind('\n\n', 0, i)
			    s = (s[:j] + "\n\n#ifndef C11_LIBC_HAS_CALL_ONCE" + s[j:i + len(old)] +
			         "#endif\n" + s[i + len(old):])
			    open(p, 'w').write(s)
			PY
		else
			rm -rf "$src_dir/src/hakios-drm"
			cp -r "$HAKIOS_MESA_TOOLS/hakios-drm" "$src_dir/src/hakios-drm"
		fi

		rm -rf "$src_dir/src/compiler/air"
		cp -r "$HAKIOS_MESA_TOOLS/air" "$src_dir/src/compiler/air"
		echo "$phash" > "$stamp_file"
	fi
}

build_host() {
	prepare_src host
	local src_dir="$BUILD_ROOT/src-host/mesa-${VERSION}"
	local out_dir="$BUILD_ROOT/build-host"
	if [ ! -f "$out_dir/build.ninja" ]; then
		echo "[mesa-host] Configuring stripped meson build ..."
		meson setup "$out_dir" "$src_dir" \
			--buildtype=debugoptimized \
			-Dplatforms= \
			-Dgallium-drivers=softpipe,freedreno \
			-Dfreedreno-kmds=msm \
			-Dvulkan-drivers= \
			-Dglx=disabled -Degl=disabled -Dgbm=disabled -Dllvm=disabled \
			-Dopengl=true -Dgles2=enabled -Dshader-cache=disabled \
			-Dvalgrind=disabled -Dlibunwind=disabled -Dglvnd=disabled \
			-Dvideo-codecs= -Dtools= \
			-Dgallium-vdpau=disabled -Dgallium-va=disabled -Dgallium-xa=disabled \
			-Dlmsensors=disabled -Dbuild-tests=false \
			-Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled \
			> "$BUILD_ROOT/meson-host.log" 2>&1
	fi
	echo "[mesa-host] Building 13 stripped compiler/layout static archives ..."
	ninja -C "$out_dir" "${MESA_ARCHIVES[@]}" > "$BUILD_ROOT/ninja-host.log" 2>&1
	echo "[mesa-host] PASS: built ${#MESA_ARCHIVES[@]} archives in $out_dir"
}

build_ios() {
	if [ ! -d "$IOS_SDK/usr/include" ]; then
		echo "ERROR: missing iPhoneOS16.5.sdk at $IOS_SDK" >&2
		exit 1
	fi
	if [ ! -x "$IOS_CLANG" ] || [ ! -x "$IOS_LD" ]; then
		echo "ERROR: missing iOS cross tools ($IOS_CLANG / $IOS_LD)" >&2
		exit 1
	fi
	prepare_src ios
	local src_dir="$BUILD_ROOT/src-ios/mesa-${VERSION}"
	local out_dir="$BUILD_ROOT/build-ios"
	local wrap_dir="$BUILD_ROOT/ios-bin"
	mkdir -p "$wrap_dir"

	# Pure ARMv8.2-A iOS 16 wrappers (zero PAUTH/xpaci, zero RCPC/ldapr/stlur for SM8150!)
	cat > "$wrap_dir/ios-clang" <<EOF
#!/usr/bin/env bash
exec "$IOS_CLANG" \
	-target arm64-apple-ios16.0 \
	-mcpu=generic -march=armv8.2-a+crypto -D__ARM_ARCH_8_2__=1 \
	-isysroot "$IOS_SDK" \
	--ld-path="$IOS_LD" \
	-Wl,-platform_version,ios,16.0.0,16.5 \
	-Wl,-adhoc_codesign \
	-Qunused-arguments \
	"\$@"
EOF
	cat > "$wrap_dir/ios-clang++" <<EOF
#!/usr/bin/env bash
exec "$IOS_CLANGXX" \
	-target arm64-apple-ios16.0 \
	-mcpu=generic -march=armv8.2-a+crypto -D__ARM_ARCH_8_2__=1 \
	-isysroot "$IOS_SDK" \
	--ld-path="$IOS_LD" \
	-Wl,-platform_version,ios,16.0.0,16.5 \
	-Wl,-adhoc_codesign \
	-fuse-cxa-atexit \
	-Qunused-arguments \
	"\$@"
EOF
	cat > "$wrap_dir/ios-ar" <<EOF
#!/usr/bin/env bash
exec "$IOS_AR" --format=darwin "\$@"
EOF
	chmod +x "$wrap_dir/ios-clang" "$wrap_dir/ios-clang++" "$wrap_dir/ios-ar"

	cat > "$BUILD_ROOT/cross-ios.ini" <<EOF
[binaries]
c = ['$wrap_dir/ios-clang']
cpp = ['$wrap_dir/ios-clang++']
objc = ['$wrap_dir/ios-clang']
ar = ['$wrap_dir/ios-ar']
ranlib = ['$IOS_RANLIB']
strip = ['$IOS_STRIP']
pkg-config = 'false'

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'

[properties]
needs_exe_wrapper = true
EOF

	if [ ! -f "$out_dir/build.ninja" ]; then
		echo "[mesa-ios] Configuring stripped arm64 iOS 16 meson build ..."
		meson setup "$out_dir" "$src_dir" \
			--cross-file "$BUILD_ROOT/cross-ios.ini" \
			--wrap-mode=nofallback \
			--prefix=/redwood --libdir=lib \
			--buildtype=release -Db_ndebug=true \
			-Dplatforms= \
			-Dgallium-drivers=softpipe,freedreno \
			-Dfreedreno-kmds=msm \
			-Dvulkan-drivers= \
			-Dglx=disabled -Degl=disabled -Dgbm=disabled -Dosmesa=true \
			-Dllvm=disabled -Dshared-glapi=enabled \
			-Dgles1=disabled -Dgles2=enabled -Dopengl=true \
			-Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled \
			-Dshader-cache=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
			-Dglvnd=disabled -Dvideo-codecs= -Dtools= \
			-Dgallium-vdpau=disabled -Dgallium-va=disabled -Dgallium-xa=disabled \
			-Dlmsensors=disabled -Dbuild-tests=false \
			> "$BUILD_ROOT/meson-ios.log" 2>&1
	fi
	echo "[mesa-ios] Building 13 stripped arm64 iOS compiler/layout static archives ..."
	ninja -C "$out_dir" "${MESA_ARCHIVES[@]}" > "$BUILD_ROOT/ninja-ios.log" 2>&1
	echo "[mesa-ios] PASS: built ${#MESA_ARCHIVES[@]} arm64 iOS archives in $out_dir"
}

case "$MODE" in
	--host) build_host ;;
	--ios)  build_ios ;;
	--both) build_host; build_ios ;;
esac
