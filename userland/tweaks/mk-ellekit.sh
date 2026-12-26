#!/bin/bash
# Build /poplar/lib/libellekit.dylib: ElleKit's hooking library alone (MSHookFunction, MSHookMessageEx, the
# libhooker calls), from its source at one fixed commit. Its loader, launchd hooks and injector are not built:
# libpoplar-tweaks.dylib opens the tweaks here. ElleKit is (c) 2022 Evelyne Belanger, BSD 3-clause; its LICENSE
# goes into the image beside it.
set -euo pipefail

COMMIT=24033cc3cfa78cfd64908fc9f4b63f1880adeb93         # v1.1.3
SHA256=0452bb1ed3e2208cd53a3e779b86919600632e002639118d51aeeea6e8345c94
SOURCE="${WORK}/ellekit"
OBJECTS="${WORK}/ellekit-objects"
SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
TARGET=arm64-apple-ios16.0

rm -rf "${SOURCE}" "${OBJECTS}"
mkdir -p "${SOURCE}" "${OBJECTS}"
curl -fsSL --retry 3 --max-time 120 -o "${OBJECTS}/ellekit.tar.gz" \
	"https://codeload.github.com/tealbathingsuit/ellekit/tar.gz/${COMMIT}"
echo "${SHA256}  ${OBJECTS}/ellekit.tar.gz" | shasum -a 256 -c -
tar -xzf "${OBJECTS}/ellekit.tar.gz" -C "${SOURCE}" --strip-components=1

for f in ellekitc.c JITLess.c routines.s; do
	xcrun --sdk iphoneos clang -target "${TARGET}" -isysroot "${SDK}" -Os -fvisibility=default -w \
		-I"${SOURCE}/ellekitc/include" -c "${SOURCE}/ellekitc/${f}" -o "${OBJECTS}/${f%.*}.o"
done
# (quoted: one of the names has a space in it)
find "${SOURCE}/ellekit" -name '*.swift' | LC_ALL=C sort | sed 's/.*/"&"/' > "${OBJECTS}/swift.txt"
xcrun --sdk iphoneos swiftc -target "${TARGET}" -sdk "${SDK}" -swift-version 5 -O -whole-module-optimization \
	-parse-as-library -module-name ellekit -emit-library -suppress-warnings \
	-runtime-compatibility-version none \
	-import-objc-header "${SOURCE}/ellekitc/include/ellekit.h" \
	@"${OBJECTS}/swift.txt" "${OBJECTS}/ellekitc.o" "${OBJECTS}/JITLess.o" "${OBJECTS}/routines.o" \
	-Xlinker -install_name -Xlinker /poplar/lib/libellekit.dylib \
	-o "${OUT}/poplar/lib/libellekit.dylib"
cp "${SOURCE}/LICENSE" "${OUT}/poplar/lib/libellekit.LICENSE"
"$(xcrun -f strip)" -x "${OUT}/poplar/lib/libellekit.dylib"
/usr/bin/codesign -f -s - "${OUT}/poplar/lib/libellekit.dylib"
chmod 0755 "${OUT}/poplar/lib/libellekit.dylib"
xcrun nm -gU "${OUT}/poplar/lib/libellekit.dylib" | awk '{ print $3 }' | grep -E '^_(MS|LH|EK)' | LC_ALL=C sort
for name in MSHookFunction MSHookMessageEx MSFindSymbol MSGetImageByName EKEnableThreadSafety; do
	xcrun nm -gU "${OUT}/poplar/lib/libellekit.dylib" | grep -q " _${name}\$"
done
xcrun otool -L "${OUT}/poplar/lib/libellekit.dylib"
if xcrun otool -L "${OUT}/poplar/lib/libellekit.dylib" | tail -n +3 | grep -vE '^[[:space:]]+/(usr/lib|System/Library)/'; then
	echo "libellekit.dylib needs a library the phone does not have" >&2
	exit 1
fi
