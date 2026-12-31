#!/bin/bash
# Build all Stage 9C (d14c) userland GPU artifacts for Sony Xperia XZ1 (poplar / Adreno 540):
#   /poplar/lib/libOSMesa.8.dylib
#   /poplar/lib/libpoplar-gl.dylib
#   /poplar/lib/libpoplar-inject.dylib
#   /poplar/bin/gl_test
# and package them into poplar-stage9c.tar (ustar format, no symlinks, no xattrs).
set -euo pipefail

USERLAND_DIR="$(cd "$(dirname "$0")" && pwd)"
WORK="${WORK:-${USERLAND_DIR}/.work-mesa}"
OUT="${OUT:-${USERLAND_DIR}/.out}"
DIST="${DIST:-${USERLAND_DIR}/.dist}"

mkdir -p "${WORK}" "${OUT}/poplar/lib" "${OUT}/poplar/bin" "${DIST}"

# 1. Build Mesa 25.0.7 (libOSMesa.8.dylib, exported-gl.txt, gl.xml)
WORK="${WORK}" OUT="${OUT}" bash "${USERLAND_DIR}/mesa/mk-mesa.sh"

WORK="${WORK}" OUT="${OUT}" bash "${USERLAND_DIR}/mesa/mk-metal-air.sh"

SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
CLANG="$(xcrun --sdk iphoneos -f clang)"
STRIP_BIN="$(xcrun -f strip)"

EXTRA_INC=()
if [ ! -f "${SDK}/System/Library/Frameworks/IOKit.framework/Headers/IOKitLib.h" ]; then
	EXTRA_INC+=("-I${USERLAND_DIR}/include")
fi

EXTRA_FW=()
if [ -d "${WORK}/fw/IOKit.framework" ]; then
	EXTRA_FW+=("-F${WORK}/fw")
fi

COMMON_FLAGS=(
	-target arm64-apple-ios16.0
	-isysroot "${SDK}"
	-iframework "${SDK}/System/Library/Frameworks"
	${EXTRA_INC[@]+"${EXTRA_INC[@]}"}
	${EXTRA_FW[@]+"${EXTRA_FW[@]}"}
	-mcpu=cortex-a53
	-mno-outline-atomics
	-D_DARWIN_C_SOURCE
	-O2
	-Wall
	-Wextra
)

# 2. Generate eagl_gen.h from Mesa gl.xml + exported-gl.txt + eagl_slots.txt
python3 "${USERLAND_DIR}/gpu/mkeagl.py" \
	"${USERLAND_DIR}/gpu/eagl_slots.txt" \
	"${OUT}/gl.xml" \
	"${OUT}/exported-gl.txt" \
	"${USERLAND_DIR}/gpu/eagl.c" > "${WORK}/eagl_gen.h"

# 3. Build libpoplar-gl.dylib
"${CLANG}" "${COMMON_FLAGS[@]}" \
	-dynamiclib \
	-install_name /poplar/lib/libpoplar-gl.dylib \
	-I"${WORK}" \
	-I"${USERLAND_DIR}/gpu" \
	-Wno-unused-parameter \
	-framework CoreFoundation \
	-framework IOKit \
	-framework IOSurface \
	-lobjc \
	"${OUT}/poplar/lib/libOSMesa.8.dylib" \
	-o "${OUT}/poplar/lib/libpoplar-gl.dylib" \
	"${USERLAND_DIR}/gpu/eagl.c" \
	"${USERLAND_DIR}/gpu/screen_copy.c" \
	"${USERLAND_DIR}/gpu/gl_osmesa.c"
nm "${OUT}/poplar/lib/libpoplar-gl.dylib" > "${OUT}/gl-raw-syms.txt"
"${STRIP_BIN}" -x "${OUT}/poplar/lib/libpoplar-gl.dylib"
/usr/bin/codesign -f -s - "${OUT}/poplar/lib/libpoplar-gl.dylib"

# 4. Build libpoplar-inject.dylib
"${CLANG}" "${COMMON_FLAGS[@]}" \
	-dynamiclib \
	-framework CoreMedia -install_name /poplar/lib/libpoplar-inject.dylib \
	-framework CoreFoundation \
	-framework IOKit \
	-framework IOSurface \
	-lobjc \
	-o "${OUT}/poplar/lib/libpoplar-inject.dylib" \
	"-I${USERLAND_DIR}/video" -Wno-four-char-constants \
	"${USERLAND_DIR}/gpu/poplar_inject.c" \
	"${USERLAND_DIR}/gpu/poplar_downloads.m" \
	"${USERLAND_DIR}/video/poplar_decoder.c" \
	"${USERLAND_DIR}/video/poplar_encoder.c"
"${STRIP_BIN}" -x "${OUT}/poplar/lib/libpoplar-inject.dylib"
/usr/bin/codesign -f -s - "${OUT}/poplar/lib/libpoplar-inject.dylib"

# 4b. Build libpoplar-tweaks.dylib and the test tweak it opens in Settings
mkdir -p "${OUT}/poplar/lib/TweakInject"
WORK="${WORK}" OUT="${OUT}" bash "${USERLAND_DIR}/tweaks/mk-ellekit.sh"
python3 "${USERLAND_DIR}/verify_macho_armv80.py" "${OUT}/poplar/lib/libellekit.dylib"
"${CLANG}" "${COMMON_FLAGS[@]}" \
	-dynamiclib \
	-install_name /poplar/lib/libpoplar-tweaks.dylib \
	-framework CoreFoundation \
	-lobjc \
	-o "${OUT}/poplar/lib/libpoplar-tweaks.dylib" \
	"${USERLAND_DIR}/tweaks/poplar_tweaks.c" \
	"${USERLAND_DIR}/tweaks/app_errors.c"
"${CLANG}" "${COMMON_FLAGS[@]}" \
	-dynamiclib \
	-install_name /poplar/lib/TweakInject/poplar-tweaktest.dylib \
	-framework CoreFoundation \
	-lobjc \
	-o "${OUT}/poplar/lib/TweakInject/poplar-tweaktest.dylib" \
	"${USERLAND_DIR}/tweaks/poplar_tweaktest.c"
cp "${USERLAND_DIR}/tweaks/poplar-tweaktest.plist" "${OUT}/poplar/lib/TweakInject/"
for f in "${OUT}/poplar/lib/libpoplar-tweaks.dylib" "${OUT}/poplar/lib/TweakInject/poplar-tweaktest.dylib"; do
	"${STRIP_BIN}" -x "$f"
	/usr/bin/codesign -f -s - "$f"
	chmod 0755 "$f"
	python3 "${USERLAND_DIR}/verify_macho_armv80.py" "$f"
done

# 4c. Build poplar-jb, which installs the package manager (tools/mk-jb.py makes what it installs)
"${CLANG}" "${COMMON_FLAGS[@]}" \
	-lcompression \
	-o "${OUT}/poplar/bin/poplar-jb" \
	"${USERLAND_DIR}/tweaks/poplar_jb.c"
"${STRIP_BIN}" -x "${OUT}/poplar/bin/poplar-jb"
/usr/bin/codesign -f -s - --entitlements "${USERLAND_DIR}/gpu/gl_test.entitlements" "${OUT}/poplar/bin/poplar-jb"
python3 "${USERLAND_DIR}/verify_macho_armv80.py" "${OUT}/poplar/bin/poplar-jb"

# 5. Build gl_test
"${CLANG}" "${COMMON_FLAGS[@]}" \
	-framework CoreFoundation \
	-framework IOKit \
	-framework IOSurface \
	"${OUT}/poplar/lib/libOSMesa.8.dylib" \
	-o "${OUT}/poplar/bin/gl_test" \
	"${USERLAND_DIR}/gpu/gl_test.c" "${USERLAND_DIR}/gpu/metal_surface_test.c" \
	-framework Foundation -framework Metal "${USERLAND_DIR}/gpu/metal_device_test.m" \
	-framework QuartzCore -framework CoreGraphics "${USERLAND_DIR}/gpu/ca_compare.m" \
	-framework VideoToolbox -framework CoreMedia -framework CoreVideo -Wno-four-char-constants \
	-lz "-I${USERLAND_DIR}/video" "${USERLAND_DIR}/video/video_test.c"
"${STRIP_BIN}" -x "${OUT}/poplar/bin/gl_test"
/usr/bin/codesign -f -s - --entitlements "${USERLAND_DIR}/gpu/gl_test.entitlements" "${OUT}/poplar/bin/gl_test"

# 5b. Build PoplarAudio.driver (CoreAudio AudioServerPlugIn bundle)
rm -rf "${OUT}/poplar/lib/PoplarAudio.driver"
mkdir -p "${OUT}/poplar/lib/PoplarAudio.driver"
"${CLANG}" "${COMMON_FLAGS[@]}" \
	-bundle \
	-Wno-unused-parameter \
	-Wno-four-char-constants \
	-framework CoreFoundation \
	-o "${OUT}/poplar/lib/PoplarAudio.driver/PoplarAudio" \
	"${USERLAND_DIR}/audio/audio_plugin.c"
"${STRIP_BIN}" -x "${OUT}/poplar/lib/PoplarAudio.driver/PoplarAudio"
cp "${USERLAND_DIR}/audio/audio_plugin.plist" "${OUT}/poplar/lib/PoplarAudio.driver/Info.plist"
chmod 0755 "${OUT}/poplar/lib/PoplarAudio.driver" "${OUT}/poplar/lib/PoplarAudio.driver/PoplarAudio"
chmod 0644 "${OUT}/poplar/lib/PoplarAudio.driver/Info.plist"
xattr -cr "${OUT}/poplar/lib/PoplarAudio.driver" 2>/dev/null || true
/usr/bin/codesign -f -s - "${OUT}/poplar/lib/PoplarAudio.driver"

METAL_BUNDLE="${OUT}/poplar/lib/PoplarMetal.bundle"
mkdir -p "${METAL_BUNDLE}"
"${CLANG}" "${COMMON_FLAGS[@]}" -bundle -fno-objc-arc -fblocks \
	-framework Foundation -framework IOKit -framework Metal -framework IOSurface -lobjc \
	-Wl,-undefined,dynamic_lookup "${USERLAND_DIR}/gpu/metal/"*.m \
	"${OUT}/poplar/lib/libOSMesa.8.dylib" \
	-o "${METAL_BUNDLE}/PoplarMetal" "${USERLAND_DIR}/gpu/poplar_metal_probe.c"
"${STRIP_BIN}" -x "${METAL_BUNDLE}/PoplarMetal"
cp "${USERLAND_DIR}/gpu/poplar_metal_probe.plist" "${METAL_BUNDLE}/Info.plist"
/usr/bin/codesign -f -s - "${METAL_BUNDLE}"
python3 "${USERLAND_DIR}/verify_macho_armv80.py" "${METAL_BUNDLE}/PoplarMetal"

chmod 0755 \
	"${OUT}/poplar/lib/libOSMesa.8.dylib" \
	"${OUT}/poplar/lib/libpoplar-gl.dylib" \
	"${OUT}/poplar/lib/libpoplar-inject.dylib" \
	"${OUT}/poplar/bin/gl_test" \
	"${OUT}/poplar/lib/PoplarAudio.driver" \
	"${OUT}/poplar/lib/PoplarAudio.driver/PoplarAudio"

# 6. Audit all 5 binaries: ARMv8.0-A (0 LSE / 0 LDAPR), codesign, and install names
python3 "${USERLAND_DIR}/verify_macho_armv80.py" \
	--expect-id "${OUT}/poplar/lib/libOSMesa.8.dylib=/poplar/lib/libOSMesa.8.dylib" \
	--expect-id "${OUT}/poplar/lib/libpoplar-gl.dylib=/poplar/lib/libpoplar-gl.dylib" \
	--expect-id "${OUT}/poplar/lib/libpoplar-inject.dylib=/poplar/lib/libpoplar-inject.dylib" \
	"${OUT}/poplar/lib/libOSMesa.8.dylib" \
	"${OUT}/poplar/lib/libpoplar-gl.dylib" \
	"${OUT}/poplar/lib/libpoplar-inject.dylib" \
	"${OUT}/poplar/bin/gl_test" \
	"${OUT}/poplar/lib/PoplarAudio.driver/PoplarAudio"

for f in \
	"${OUT}/poplar/lib/libOSMesa.8.dylib" \
	"${OUT}/poplar/lib/libpoplar-gl.dylib" \
	"${OUT}/poplar/lib/libpoplar-inject.dylib" \
	"${OUT}/poplar/bin/gl_test" \
	"${OUT}/poplar/lib/PoplarAudio.driver/PoplarAudio"; do
	echo "=== otool -L $(basename "$f") ==="
	otool -L "$f"
	echo "=== codesign -dv $(basename "$f") ==="
	/usr/bin/codesign -dv "$f" 2>&1 || true
done
echo "=== codesign -dv PoplarAudio.driver ==="
/usr/bin/codesign -dv "${OUT}/poplar/lib/PoplarAudio.driver" 2>&1 || true

# 7. Pack deterministic ustar archive (no macOS AppleDouble ._ files or xattrs)
STAGE="${WORK}/tar-stage"
rm -rf "${STAGE}"
mkdir -p "${STAGE}/poplar/lib" "${STAGE}/poplar/bin"
cp "${OUT}/poplar/lib/libOSMesa.8.dylib" "${STAGE}/poplar/lib/libOSMesa.8.dylib"
cp "${OUT}/poplar/lib/libpoplar-gl.dylib" "${STAGE}/poplar/lib/libpoplar-gl.dylib"
cp "${OUT}/poplar/lib/libpoplar-inject.dylib" "${STAGE}/poplar/lib/libpoplar-inject.dylib"
cp "${OUT}/poplar/bin/gl_test" "${STAGE}/poplar/bin/gl_test"
cp "${OUT}/poplar/bin/poplar-jb" "${STAGE}/poplar/bin/"
cp "${OUT}/poplar/lib/libpoplar-tweaks.dylib" "${STAGE}/poplar/lib/"
cp -R "${OUT}/poplar/lib/TweakInject" "${STAGE}/poplar/lib/TweakInject"
cp "${OUT}/poplar/lib/libellekit.dylib" "${OUT}/poplar/lib/libellekit.LICENSE" "${STAGE}/poplar/lib/"
chmod 0644 "${STAGE}/poplar/lib/libellekit.LICENSE"
chmod 0755 "${STAGE}/poplar/lib/TweakInject" "${STAGE}/poplar/lib/TweakInject/"*.dylib
chmod 0644 "${STAGE}/poplar/lib/TweakInject/"*.plist
mkdir -p "${STAGE}/poplar/lib/air"
cp "${USERLAND_DIR}/mesa/air/"*.bc "${STAGE}/poplar/lib/air/"
cp -R "${OUT}/poplar/lib/PoplarAudio.driver" "${STAGE}/poplar/lib/PoplarAudio.driver"
cp "${OUT}/poplar/lib/libpoplar-metal-air.dylib" "${STAGE}/poplar/lib/"
cp -R "${METAL_BUNDLE}" "${STAGE}/poplar/lib/PoplarMetal.bundle"
chmod 0755 "${STAGE}/poplar" "${STAGE}/poplar/lib" "${STAGE}/poplar/bin" \
	"${STAGE}/poplar/lib/"*.dylib "${STAGE}/poplar/bin/gl_test" "${STAGE}/poplar/bin/poplar-jb" \
	"${STAGE}/poplar/lib/PoplarAudio.driver" \
	"${STAGE}/poplar/lib/PoplarAudio.driver/PoplarAudio"
chmod 0644 "${STAGE}/poplar/lib/PoplarAudio.driver/Info.plist"
if [ -d "${STAGE}/poplar/lib/PoplarAudio.driver/_CodeSignature" ]; then
	chmod 0755 "${STAGE}/poplar/lib/PoplarAudio.driver/_CodeSignature"
	chmod 0644 "${STAGE}/poplar/lib/PoplarAudio.driver/_CodeSignature/"*
fi
xattr -cr "${STAGE}" 2>/dev/null || true

COPYFILE_DISABLE=1 tar --format ustar -cf "${DIST}/poplar-stage9c.tar" -C "${STAGE}" \
	poplar/lib/libOSMesa.8.dylib \
	poplar/lib/libpoplar-gl.dylib \
	poplar/lib/libpoplar-inject.dylib \
	poplar/lib/libpoplar-tweaks.dylib \
	poplar/lib/libellekit.dylib \
	poplar/lib/libellekit.LICENSE \
	poplar/lib/TweakInject \
	poplar/bin/gl_test \
	poplar/bin/poplar-jb \
	poplar/lib/air \
	poplar/lib/PoplarAudio.driver \
	poplar/lib/libpoplar-metal-air.dylib \
	poplar/lib/PoplarMetal.bundle

cp "${OUT}/exported-gl.txt" "${DIST}/exported-gl.txt"
cp "${OUT}/osmesa-raw-syms.txt" "${OUT}/gl-raw-syms.txt" "${DIST}/"
cp "${OUT}/poplar/lib/libOSMesa.8.dylib" "${DIST}/libOSMesa.8.dylib"
cp "${OUT}/poplar/lib/libpoplar-gl.dylib" "${DIST}/libpoplar-gl.dylib"
cp "${OUT}/poplar/lib/libpoplar-inject.dylib" "${DIST}/libpoplar-inject.dylib"
cp "${OUT}/poplar/bin/gl_test" "${DIST}/gl_test"
cp "${OUT}/poplar/lib/PoplarAudio.driver/PoplarAudio" "${DIST}/PoplarAudio"

echo "=== tar listing ==="
tar -tvf "${DIST}/poplar-stage9c.tar"
ls -lh "${DIST}/poplar-stage9c.tar"
TAR_BYTES="$(stat -f%z "${DIST}/poplar-stage9c.tar")"
echo "poplar-stage9c.tar size: ${TAR_BYTES} bytes"
# Keep a release budget below the 64 MiB limit of the XNU stage unpacker.
TAR_LIMIT_BYTES=$((32 * 1024 * 1024))
if [ "${TAR_BYTES}" -gt "${TAR_LIMIT_BYTES}" ]; then
	echo "poplar-stage9c.tar exceeds the ${TAR_LIMIT_BYTES}-byte build budget" >&2
	exit 1
fi
