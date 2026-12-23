#!/bin/bash
# Build Mesa 25.0.7 (freedreno fd5 + softpipe, OSMesa) for Sony Xperia XZ1 (poplar, MSM8998).
# Strictly targets ARMv8.0-A (-mcpu=cortex-a53 -mno-outline-atomics) with 0 LSE / 0 LDAPR.
set -euo pipefail

VERSION="25.0.7"
SHA256="592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6"
MESA_URL="https://archive.mesa3d.org/mesa-${VERSION}.tar.xz"

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
USERLAND_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
WORK="${WORK:-${USERLAND_DIR}/.work-mesa}"
OUT="${OUT:-${USERLAND_DIR}/.out}"
CACHE_DIR="${MESA_CACHE_DIR:-${WORK}/cache}"

mkdir -p "${WORK}" "${OUT}/poplar/lib" "${CACHE_DIR}"

if [ ! -x "${WORK}/venv/bin/meson" ]; then
	python3 -m venv "${WORK}/venv"
	"${WORK}/venv/bin/pip" install --quiet --upgrade pip
	"${WORK}/venv/bin/pip" install --quiet meson mako pyyaml packaging
fi
export PATH="${WORK}/venv/bin:${PATH}"

if command -v brew >/dev/null 2>&1; then
	BISON_PREFIX="$(brew --prefix bison 2>/dev/null || true)"
	FLEX_PREFIX="$(brew --prefix flex 2>/dev/null || true)"
	if [ -n "${BISON_PREFIX}" ] && [ -d "${BISON_PREFIX}/bin" ]; then
		export PATH="${BISON_PREFIX}/bin:${PATH}"
	fi
	if [ -n "${FLEX_PREFIX}" ] && [ -d "${FLEX_PREFIX}/bin" ]; then
		export PATH="${FLEX_PREFIX}/bin:${PATH}"
	fi
fi

BISON_VER="$(bison --version | sed -n '1p')"
FLEX_VER="$(flex --version | sed -n '1p')"
echo "mk-mesa.sh: bison = $(command -v bison) (${BISON_VER})"
echo "mk-mesa.sh: flex  = $(command -v flex) (${FLEX_VER})"
case "${BISON_VER}" in
	*2.3*)
		echo "mk-mesa.sh: ERROR: macOS system bison 2.3 found; install Homebrew bison" >&2
		exit 1
		;;
esac

SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
CLANG="$(xcrun --sdk iphoneos -f clang)"
CLANGXX="$(xcrun --sdk iphoneos -f clang++)"
AR_BIN="$(xcrun -f ar)"
RANLIB_BIN="$(xcrun -f ranlib)"
STRIP_BIN="$(xcrun -f strip)"

echo "mk-mesa.sh: iPhoneOS SDK = ${SDK}"

# Ensure IOKit headers and stub library are available for iphoneos cross-compile.
EXTRA_INC_JSON=""
if [ ! -f "${SDK}/System/Library/Frameworks/IOKit.framework/Headers/IOKitLib.h" ]; then
	EXTRA_INC_JSON="'-I${USERLAND_DIR}/include', "
	echo "mk-mesa.sh: using userland/include/IOKit/IOKitLib.h shim"
fi

EXTRA_FW_JSON=""
if [ ! -f "${SDK}/System/Library/Frameworks/IOKit.framework/IOKit.tbd" ]; then
	mkdir -p "${WORK}/fw/IOKit.framework"
	cat > "${WORK}/fw/IOKit.framework/IOKit.tbd" <<'TBD'
--- !tapi-tbd
tbd-version: 4
targets: [ arm64-ios ]
install-name: '/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit'
exports:
  - targets: [ arm64-ios ]
    symbols:
      - _IOConnectCallStructMethod
      - _IOConnectMapMemory64
      - _IOConnectUnmapMemory64
      - _IOObjectRetain
      - _IOServiceClose
      - _IORegistryEntryGetRegistryEntryID
      - _IOObjectRelease
      - _IORegistryEntryCreateCFProperty
      - _IOServiceGetMatchingService
      - _IOServiceMatching
      - _IOServiceOpen
      - _kIOMainPortDefault
...
TBD
	EXTRA_FW_JSON="'-F${WORK}/fw', "
	echo "mk-mesa.sh: generated fallback IOKit.tbd in ${WORK}/fw"
fi

TARBALL="${CACHE_DIR}/mesa-${VERSION}.tar.xz"
if [ ! -f "${TARBALL}" ]; then
	echo "mk-mesa.sh: downloading ${MESA_URL}"
	curl --retry 3 --connect-timeout 60 -sL --fail -o "${TARBALL}.tmp" "${MESA_URL}"
	mv "${TARBALL}.tmp" "${TARBALL}"
fi
echo "${SHA256}  ${TARBALL}" | shasum -a 256 -c -

PATCH_HASH="$(cat "${SCRIPT_DIR}/osmesa-es-profile.patch" "${SCRIPT_DIR}/freedreno-darwin.patch" "${SCRIPT_DIR}/darwin-sdk.patch" "${SCRIPT_DIR}/air/"*.patch "${SCRIPT_DIR}/integrate-air.py" | shasum -a 256 | awk '{print $1}')"
SRC="${WORK}/mesa-${VERSION}"
BUILD="${WORK}/build"

if [ ! -d "${SRC}" ] || [ "$(cat "${SRC}/.poplar-patches" 2>/dev/null || true)" != "${PATCH_HASH}" ]; then
	rm -rf "${SRC}" "${BUILD}"
	tar -xJf "${TARBALL}" -C "${WORK}"
	for p in "${SCRIPT_DIR}/osmesa-es-profile.patch" "${SCRIPT_DIR}/freedreno-darwin.patch" "${SCRIPT_DIR}/darwin-sdk.patch"; do
		echo "mk-mesa.sh: applying $(basename "$p")"
		patch -p1 --forward --no-backup-if-mismatch -d "${SRC}" < "$p"
	done
	for p in "${SCRIPT_DIR}/air/"*.patch; do
		patch -p1 --forward --no-backup-if-mismatch -d "${SRC}" < "$p"
	done
	python3 "${SCRIPT_DIR}/integrate-air.py" "${SRC}"
	printf '%s\n' "${PATCH_HASH}" > "${SRC}/.poplar-patches"
fi

rm -rf "${SRC}/src/poplar-drm"
cp -R "${SCRIPT_DIR}/poplar-drm" "${SRC}/src/poplar-drm"
mkdir -p "${SRC}/src/compiler/air" "${SRC}/src/compiler/metal-air"
cp "${SCRIPT_DIR}/metal-air/"*.c "${SCRIPT_DIR}/metal-air/"*.h "${SRC}/src/compiler/metal-air/"
cp "${SCRIPT_DIR}/air/"*.c "${SCRIPT_DIR}/air/"*.h "${SCRIPT_DIR}/air/meson.build" "${SRC}/src/compiler/air/"

cc -std=gnu11 -pthread -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC -I"${SRC}/include" -I"${SRC}/src" -I"${SCRIPT_DIR}/air" \
	"${SCRIPT_DIR}/validate-air.c" "${SCRIPT_DIR}/air/air_bitcode.c" \
	"${SCRIPT_DIR}/air/air_module.c" "${SCRIPT_DIR}/air/air_layout.c" "${SRC}/src/util/ralloc.c" -o "${SRC}/poplar-validate-air"
(cd "${SCRIPT_DIR}/air" && "${SRC}/poplar-validate-air")
METAL_AIR="${SCRIPT_DIR}/metal-air"
cc -std=gnu11 -pthread -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC -I"${SRC}/include" -I"${SRC}/src" -I"${METAL_AIR}" \
	-include "${METAL_AIR}/poplar_namespace.h" "${SCRIPT_DIR}/validate-air.c" "${METAL_AIR}/air_bitcode.c" \
	"${METAL_AIR}/air_module.c" "${METAL_AIR}/air_layout.c" "${SRC}/src/util/ralloc.c" -o "${SRC}/poplar-validate-metal"
(cd "${SCRIPT_DIR}/air" && "${SRC}/poplar-validate-metal")

CC_PREFIX=""
if command -v ccache >/dev/null 2>&1; then
	CC_PREFIX="'ccache', "
fi

cat > "${WORK}/cross.ini" <<INI
[binaries]
c = [${CC_PREFIX}'${CLANG}']
cpp = [${CC_PREFIX}'${CLANGXX}']
objc = [${CC_PREFIX}'${CLANG}']
ar = '${AR_BIN}'
ranlib = '${RANLIB_BIN}'
strip = '${STRIP_BIN}'
pkg-config = 'false'

[built-in options]
c_args = ['-target', 'arm64-apple-ios16.0', '-isysroot', '${SDK}', '-iframework', '${SDK}/System/Library/Frameworks', ${EXTRA_INC_JSON}'-mcpu=cortex-a53', '-mno-outline-atomics', '-D_DARWIN_C_SOURCE']
cpp_args = ['-target', 'arm64-apple-ios16.0', '-isysroot', '${SDK}', '-iframework', '${SDK}/System/Library/Frameworks', ${EXTRA_INC_JSON}'-mcpu=cortex-a53', '-mno-outline-atomics', '-D_DARWIN_C_SOURCE', '-fuse-cxa-atexit']
objc_args = ['-target', 'arm64-apple-ios16.0', '-isysroot', '${SDK}', '-iframework', '${SDK}/System/Library/Frameworks', ${EXTRA_INC_JSON}'-mcpu=cortex-a53', '-mno-outline-atomics', '-D_DARWIN_C_SOURCE']
c_link_args = ['-target', 'arm64-apple-ios16.0', '-isysroot', '${SDK}', ${EXTRA_FW_JSON}'-mcpu=cortex-a53']
cpp_link_args = ['-target', 'arm64-apple-ios16.0', '-isysroot', '${SDK}', ${EXTRA_FW_JSON}'-mcpu=cortex-a53']

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'

[properties]
needs_exe_wrapper = true
INI

if [ ! -f "${BUILD}/build.ninja" ]; then
	meson setup "${BUILD}" "${SRC}" \
		--cross-file="${WORK}/cross.ini" \
		--wrap-mode=nofallback \
		--prefix=/poplar \
		--libdir=lib \
		--buildtype=release \
		-Db_ndebug=true \
		-Dplatforms= \
		-Dopengl=true \
		-Dgles1=disabled \
		-Dgles2=enabled \
		-Degl=disabled \
		-Dgbm=disabled \
		-Dglx=disabled \
		-Dosmesa=true \
		-Dgallium-drivers=softpipe,freedreno \
		-Dfreedreno-kmds=msm \
		-Dvulkan-drivers= \
		-Dllvm=disabled \
		-Dshared-glapi=enabled \
		-Dshader-cache=disabled \
		-Dzstd=disabled \
		-Dzlib=enabled \
		-Dxmlconfig=disabled \
		-Dexpat=disabled \
		-Dvalgrind=disabled \
		-Dlibunwind=disabled \
		-Dglvnd=disabled \
		-Dvideo-codecs= \
		-Dtools= \
		-Dgallium-vdpau=disabled \
		-Dgallium-va=disabled \
		-Dgallium-xa=disabled \
		-Dlmsensors=disabled \
		-Dbuild-tests=false
fi

ninja -C "${BUILD}" src/gallium/targets/osmesa/libOSMesa.8.dylib

RAW_LIB="${BUILD}/src/gallium/targets/osmesa/libOSMesa.8.dylib"
OUT_LIB="${OUT}/poplar/lib/libOSMesa.8.dylib"
"${STRIP_BIN}" -x -o "${OUT_LIB}" "${RAW_LIB}"
install_name_tool -id /poplar/lib/libOSMesa.8.dylib "${OUT_LIB}"
/usr/bin/codesign -f -s - "${OUT_LIB}"

nm -gU "${OUT_LIB}" > "${WORK}/osmesa-syms.txt"
for symbol in rwa_device_open rwa_render_create rwa_render_draw rwa_texture_from_surface rwa_dispatch; do
	grep -q " _${symbol}$" "${WORK}/osmesa-syms.txt" || { echo "missing ${symbol}"; exit 1; }
done
nm "${RAW_LIB}" > "${WORK}/osmesa-raw-syms.txt"
awk '$3 ~ /^_gl/ { print substr($3, 2) }' "${WORK}/osmesa-syms.txt" | sort -u > "${OUT}/exported-gl.txt"
cp "${SRC}/src/mapi/glapi/registry/gl.xml" "${OUT}/gl.xml"

GL_COUNT="$(wc -l < "${OUT}/exported-gl.txt" | tr -d ' ')"
echo "mk-mesa.sh: exported ${GL_COUNT} gl* symbols"
test "${GL_COUNT}" -gt 300
grep -q ' _OSMesaCreateContextAttribs$' "${WORK}/osmesa-syms.txt"
grep -q ' _OSMesaMakeCurrent$' "${WORK}/osmesa-syms.txt"
grep -q ' _OSMesaGetProcAddress$' "${WORK}/osmesa-syms.txt"
grep -q ' _OSMesaPoplarAIRTest$' "${WORK}/osmesa-syms.txt"
grep -q ' _osmesa_surface_resource$' "${WORK}/osmesa-raw-syms.txt"
grep -q ' _poplar_drm_surface$' "${WORK}/osmesa-raw-syms.txt"
ls -lh "${OUT_LIB}"
