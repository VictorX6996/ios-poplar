#!/bin/bash
# Build air_sweep.exe on Linux with mingw-w64: the phone's Metal shader path for a Windows PC.
set -euo pipefail

VERSION=26.2.5
SHA256=794b3d1729075dae7ebd47c7283b7ca0cdb5dec668f7f11cc0a5d82f6138a0a5
HERE="$(cd "$(dirname "$0")" && pwd)"
AIR="${HERE}/../../userland/mesa/metal-air"
WORK="${WORK:-${HERE}/.work}"
OUT="${OUT:-${WORK}/out}"
SRC="${WORK}/mesa-${VERSION}"
BUILD="${WORK}/build"
TARBALL="${WORK}/cache/mesa-${VERSION}.tar.xz"

mkdir -p "${WORK}/cache" "${OUT}"
if [ ! -f "${TARBALL}" ]; then
	curl --fail --location --retry 3 -o "${TARBALL}.part" "https://archive.mesa3d.org/mesa-${VERSION}.tar.xz"
	mv "${TARBALL}.part" "${TARBALL}"
fi
printf '%s  %s\n' "${SHA256}" "${TARBALL}" | sha256sum -c
rm -rf "${SRC}" "${BUILD}"
tar -xJf "${TARBALL}" -C "${WORK}"
patch -d "${SRC}" -p1 < "${AIR}/darwin.patch"
patch -d "${SRC}" -p1 < "${HERE}/validate-a5xx-stib.patch"
mkdir -p "${SRC}/src/compiler/air"
cp "${AIR}/"*.{c,h} "${AIR}/meson.build" "${HERE}/air_sweep.c" "${SRC}/src/compiler/air/"

# neither the shader cache's build id nor the command-stream writer has a Windows version, and
# ir3 needs neither to compile
sed -i 's/^#ifdef __APPLE__/#if defined(__APPLE__) || defined(_WIN32)/' "${SRC}/src/freedreno/ir3/ir3_disk_cache.c"
sed -i "/freedreno_rd_output\.c/d; /freedreno_uuid\.c/d" "${SRC}/src/freedreno/common/meson.build"
sed -i '0,/^#include/s//#include "util\/strndup.h"\n#include/' "${SRC}/src/compiler/isaspec/isaspec_decode_impl.c"
# (darwin.patch asks for the whole of NIR and the draw module without OpenGL on Darwin alone)
sed -i "s/^  host_machine.system() == 'darwin' and with_gallium_freedreno,/  true,/" "${SRC}/meson.build"
grep -q '^  true,$' "${SRC}/meson.build"
cp "${HERE}/windows_compat.h" "${SRC}/src/"
sed -i '1i #include "windows_compat.h"' "${SRC}/src/freedreno/ir3/ir3_shader.c" "${SRC}/src/freedreno/ir3/ir3_parser_support.c"
sed -i '0,/^%{/s//%{\n#include "windows_compat.h"/' "${SRC}/src/freedreno/ir3/ir3_lexer.l"
cat >> "${SRC}/src/gallium/meson.build" <<'EOF'

executable(
  'air_sweep',
  files('../compiler/air/air_sweep.c'),
  include_directories : [inc_include, inc_src, inc_gallium, inc_gallium_aux, inc_gallium_winsys_sw,
                         inc_gallium_winsys, inc_gallium_drivers, inc_freedreno],
  dependencies : [dep_m, idep_air, idep_nir, idep_mesautil, idep_libir3decode],
  c_args : ['-DGALLIUM_SOFTPIPE'],
  # (users before what they use: the linker reads each archive once)
  link_with : [libfreedreno_ir3, libfreedreno_common, libsoftpipe, libws_null, libgallium],
  link_args : ['-static', '-Wl,--stack,67108864'],
  build_by_default : false,
)
EOF

cat > "${WORK}/cross.ini" <<'EOF'
[binaries]
c = 'x86_64-w64-mingw32-gcc-posix'
cpp = 'x86_64-w64-mingw32-g++-posix'
ar = 'x86_64-w64-mingw32-ar'
strip = 'x86_64-w64-mingw32-strip'
windres = 'x86_64-w64-mingw32-windres'
pkg-config = 'false'

[built-in options]
# (bitfields laid out as on the phone)
c_args = ['-DO_NOCTTY=0', '-mno-ms-bitfields']
cpp_args = ['-mno-ms-bitfields']

[host_machine]
system = 'windows'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'

[properties]
needs_exe_wrapper = true
EOF
# (asserts stay on, unlike the phone's build: here they are findings)
meson setup "${BUILD}" "${SRC}" --cross-file "${WORK}/cross.ini" --wrap-mode=nofallback \
	--buildtype=release -Db_ndebug=false \
	-Dplatforms=windows -Dgallium-drivers=softpipe -Dvulkan-drivers= -Dtools=freedreno \
	-Dglx=disabled -Degl=disabled -Dgbm=disabled -Dllvm=disabled -Dgles1=disabled -Dgles2=disabled \
	-Dopengl=false -Dzlib=disabled -Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled \
	-Dshader-cache=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dglvnd=disabled \
	-Dvideo-codecs= -Dgallium-va=disabled -Dlmsensors=disabled -Dbuild-tests=false
ninja -k 0 -C "${BUILD}" src/gallium/air_sweep.exe
cp "${BUILD}/src/gallium/air_sweep.exe" "${OUT}/"
sha256sum "${OUT}/air_sweep.exe"
