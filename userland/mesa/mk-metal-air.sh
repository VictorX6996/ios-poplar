#!/bin/bash
set -euo pipefail

VERSION=26.2.5
SHA256=794b3d1729075dae7ebd47c7283b7ca0cdb5dec668f7f11cc0a5d82f6138a0a5
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
USERLAND_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
WORK="${WORK:-${USERLAND_DIR}/.work-mesa}"
OUT="${OUT:-${USERLAND_DIR}/.out}"
CACHE_DIR="${MESA_CACHE_DIR:-${WORK}/cache}"
export PATH="${WORK}/venv/bin:$(brew --prefix bison)/bin:$(brew --prefix flex)/bin:${PATH}"

SRC="${WORK}/mesa-${VERSION}"
BUILD="${WORK}/build-metal"
TARBALL="${CACHE_DIR}/mesa-${VERSION}.tar.xz"
PATCH="${SCRIPT_DIR}/metal-air/darwin.patch"
mkdir -p "${CACHE_DIR}" "${OUT}/poplar/lib"
if [ ! -f "${TARBALL}" ]; then
	curl --fail --location --retry 3 -o "${TARBALL}.part" "https://archive.mesa3d.org/mesa-${VERSION}.tar.xz"
	mv "${TARBALL}.part" "${TARBALL}"
fi
printf '%s  %s\n' "${SHA256}" "${TARBALL}" | shasum -a 256 -c
PATCH_HASH="$(shasum -a 256 "${PATCH}" | awk '{print $1}')"
if [ ! -f "${SRC}/.poplar-patch" ] || [ "$(cat "${SRC}/.poplar-patch")" != "${PATCH_HASH}" ]; then
	rm -rf "${SRC}" "${BUILD}"
	tar -xJf "${TARBALL}" -C "${WORK}"
	patch -d "${SRC}" -p1 < "${PATCH}"
	printf '%s\n' "${PATCH_HASH}" > "${SRC}/.poplar-patch"
fi

mkdir -p "${SRC}/src/compiler/air" "${SRC}/src/darwin-drm"
cp "${SCRIPT_DIR}/metal-air/"*.{c,h} "${SCRIPT_DIR}/metal-air/meson.build" "${SRC}/src/compiler/air/"
cp "${SCRIPT_DIR}/poplar-drm/xf86drm.h" "${SRC}/src/darwin-drm/"
cp "${SCRIPT_DIR}/poplar-drm/poplar_drm.c" "${SRC}/src/darwin-drm/darwin_drm.c"

SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
cat > "${WORK}/cross-metal.ini" <<EOF
[binaries]
c = ['xcrun', '--sdk', 'iphoneos', 'clang']
cpp = ['xcrun', '--sdk', 'iphoneos', 'clang++']
objc = ['xcrun', '--sdk', 'iphoneos', 'clang']
ar = '$(xcrun -f ar)'
ranlib = '$(xcrun -f ranlib)'
strip = '$(xcrun -f strip)'
pkg-config = 'false'

[built-in options]
c_args = ['-target', 'arm64-apple-ios16.0', '-isysroot', '${SDK}', '-mcpu=cortex-a53', '-mno-outline-atomics', '-I${USERLAND_DIR}/include']
cpp_args = ['-target', 'arm64-apple-ios16.0', '-isysroot', '${SDK}', '-mcpu=cortex-a53', '-mno-outline-atomics', '-I${USERLAND_DIR}/include']
objc_args = ['-target', 'arm64-apple-ios16.0', '-isysroot', '${SDK}', '-mcpu=cortex-a53', '-mno-outline-atomics', '-I${USERLAND_DIR}/include']
c_link_args = ['-target', 'arm64-apple-ios16.0', '-isysroot', '${SDK}', '-F${WORK}/fw']
cpp_link_args = ['-target', 'arm64-apple-ios16.0', '-isysroot', '${SDK}', '-F${WORK}/fw']
objc_link_args = ['-target', 'arm64-apple-ios16.0', '-isysroot', '${SDK}', '-F${WORK}/fw']

[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'

[properties]
needs_exe_wrapper = true
EOF
if [ ! -f "${BUILD}/build.ninja" ]; then
	meson setup "${BUILD}" "${SRC}" --cross-file "${WORK}/cross-metal.ini" --wrap-mode=nofallback \
		--prefix=/poplar --libdir=lib --buildtype=release -Db_ndebug=true \
		-Dplatforms= -Dgallium-drivers=softpipe,freedreno -Dfreedreno-kmds=msm -Dvulkan-drivers= \
		-Dglx=disabled -Degl=disabled -Dgbm=disabled -Dllvm=disabled -Dgles1=disabled -Dgles2=disabled -Dopengl=false \
		-Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dshader-cache=disabled -Dvalgrind=disabled \
		-Dlibunwind=disabled -Dglvnd=disabled -Dvideo-codecs= -Dtools= -Dgallium-va=disabled -Dlmsensors=disabled \
		-Dbuild-tests=false
fi
TARGET=src/gallium/drivers/freedreno/libhakios-air.dylib
ninja -C "${BUILD}" "${TARGET}"
LIB="${OUT}/poplar/lib/libpoplar-metal-air.dylib"
"$(xcrun -f strip)" -x -o "${LIB}" "${BUILD}/${TARGET}"
install_name_tool -id /poplar/lib/libpoplar-metal-air.dylib "${LIB}"
codesign -f -s - "${LIB}"
nm -gU "${LIB}" > "${WORK}/metal-symbols.txt"
for symbol in rwa_device_open rwa_render_create rwa_render_draw rwa_texture_from_surface rwa_dispatch rwa_submit rwa_submit_wait rwa_submit_drop rwa_buffer_settle; do
	grep -q " _${symbol}$" "${WORK}/metal-symbols.txt"
done
python3 "${USERLAND_DIR}/verify_macho_armv80.py" --expect-id "${LIB}=/poplar/lib/libpoplar-metal-air.dylib" "${LIB}"
