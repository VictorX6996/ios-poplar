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
	"${USERLAND_DIR}/gpu/gl_osmesa.c"
"${STRIP_BIN}" -x "${OUT}/poplar/lib/libpoplar-gl.dylib"
/usr/bin/codesign -f -s - "${OUT}/poplar/lib/libpoplar-gl.dylib"

# 4. Build libpoplar-inject.dylib
"${CLANG}" "${COMMON_FLAGS[@]}" \
	-dynamiclib \
	-install_name /poplar/lib/libpoplar-inject.dylib \
	-framework CoreFoundation \
	-framework IOKit \
	-lobjc \
	-o "${OUT}/poplar/lib/libpoplar-inject.dylib" \
	"${USERLAND_DIR}/gpu/poplar_inject.c"
"${STRIP_BIN}" -x "${OUT}/poplar/lib/libpoplar-inject.dylib"
/usr/bin/codesign -f -s - "${OUT}/poplar/lib/libpoplar-inject.dylib"

# 5. Build gl_test
"${CLANG}" "${COMMON_FLAGS[@]}" \
	-framework CoreFoundation \
	-framework IOKit \
	"${OUT}/poplar/lib/libOSMesa.8.dylib" \
	-o "${OUT}/poplar/bin/gl_test" \
	"${USERLAND_DIR}/gpu/gl_test.c"
"${STRIP_BIN}" -x "${OUT}/poplar/bin/gl_test"
/usr/bin/codesign -f -s - --entitlements "${USERLAND_DIR}/gpu/gl_test.entitlements" "${OUT}/poplar/bin/gl_test"

chmod 0755 \
	"${OUT}/poplar/lib/libOSMesa.8.dylib" \
	"${OUT}/poplar/lib/libpoplar-gl.dylib" \
	"${OUT}/poplar/lib/libpoplar-inject.dylib" \
	"${OUT}/poplar/bin/gl_test"

# 6. Audit all 4 binaries: ARMv8.0-A (0 LSE / 0 LDAPR), codesign, and install names
python3 "${USERLAND_DIR}/verify_macho_armv80.py" \
	--expect-id "${OUT}/poplar/lib/libOSMesa.8.dylib=/poplar/lib/libOSMesa.8.dylib" \
	--expect-id "${OUT}/poplar/lib/libpoplar-gl.dylib=/poplar/lib/libpoplar-gl.dylib" \
	--expect-id "${OUT}/poplar/lib/libpoplar-inject.dylib=/poplar/lib/libpoplar-inject.dylib" \
	"${OUT}/poplar/lib/libOSMesa.8.dylib" \
	"${OUT}/poplar/lib/libpoplar-gl.dylib" \
	"${OUT}/poplar/lib/libpoplar-inject.dylib" \
	"${OUT}/poplar/bin/gl_test"

for f in \
	"${OUT}/poplar/lib/libOSMesa.8.dylib" \
	"${OUT}/poplar/lib/libpoplar-gl.dylib" \
	"${OUT}/poplar/lib/libpoplar-inject.dylib" \
	"${OUT}/poplar/bin/gl_test"; do
	echo "=== otool -L $(basename "$f") ==="
	otool -L "$f"
	echo "=== codesign -dv $(basename "$f") ==="
	/usr/bin/codesign -dv "$f" 2>&1 || true
done

# 7. Pack deterministic ustar archive (no macOS AppleDouble ._ files or xattrs)
STAGE="${WORK}/tar-stage"
rm -rf "${STAGE}"
mkdir -p "${STAGE}/poplar/lib" "${STAGE}/poplar/bin"
cp "${OUT}/poplar/lib/libOSMesa.8.dylib" "${STAGE}/poplar/lib/libOSMesa.8.dylib"
cp "${OUT}/poplar/lib/libpoplar-gl.dylib" "${STAGE}/poplar/lib/libpoplar-gl.dylib"
cp "${OUT}/poplar/lib/libpoplar-inject.dylib" "${STAGE}/poplar/lib/libpoplar-inject.dylib"
cp "${OUT}/poplar/bin/gl_test" "${STAGE}/poplar/bin/gl_test"
chmod 0755 "${STAGE}/poplar" "${STAGE}/poplar/lib" "${STAGE}/poplar/bin" \
	"${STAGE}/poplar/lib/"*.dylib "${STAGE}/poplar/bin/gl_test"
xattr -cr "${STAGE}" 2>/dev/null || true

COPYFILE_DISABLE=1 tar --format ustar -cf "${DIST}/poplar-stage9c.tar" -C "${STAGE}" \
	poplar/lib/libOSMesa.8.dylib \
	poplar/lib/libpoplar-gl.dylib \
	poplar/lib/libpoplar-inject.dylib \
	poplar/bin/gl_test

cp "${OUT}/exported-gl.txt" "${DIST}/exported-gl.txt"
cp "${OUT}/poplar/lib/libOSMesa.8.dylib" "${DIST}/libOSMesa.8.dylib"
cp "${OUT}/poplar/lib/libpoplar-gl.dylib" "${DIST}/libpoplar-gl.dylib"
cp "${OUT}/poplar/lib/libpoplar-inject.dylib" "${DIST}/libpoplar-inject.dylib"
cp "${OUT}/poplar/bin/gl_test" "${DIST}/gl_test"

echo "=== tar listing ==="
tar -tvf "${DIST}/poplar-stage9c.tar"
ls -lh "${DIST}/poplar-stage9c.tar"
TAR_BYTES="$(stat -f%z "${DIST}/poplar-stage9c.tar")"
echo "poplar-stage9c.tar size: ${TAR_BYTES} bytes"
test "${TAR_BYTES}" -lt 26214400
