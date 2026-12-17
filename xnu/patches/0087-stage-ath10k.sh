#!/bin/bash
# Stage the poplar Wi-Fi kernel bridge (wifi/xnu) into the XNU tree and build the ath10k object.
# dxb runs patches/*.sh from the XNU source root before applying *.patch.
set -euo pipefail

[[ "${MACHINE_CONFIG:-}" == SWEET ]] || exit 0
[[ -f bsd/kern/bsd_init.c ]] || exit 1

REPO_ROOT="${POPLAR_REPO_ROOT:-$(cd ../.. && pwd)}"
[[ -d "$REPO_ROOT/wifi/xnu" ]] || { echo "0087: $REPO_ROOT/wifi/xnu not found" >&2; exit 1; }

cp "$REPO_ROOT"/wifi/xnu/bsd/sys/*.h bsd/sys/
cp "$REPO_ROOT"/wifi/xnu/bsd/dev/*.c bsd/dev/
cp "$REPO_ROOT"/wifi/xnu/iokit/*.cpp iokit/Kernel/arm/

if [[ "${WIFI_ATH10K:-1}" != "0" ]]; then
    mkdir -p bsd/poplar_ath10k
    python3 "$REPO_ROOT/tools/mk-ath10k.py" --out "$PWD/bsd/poplar_ath10k/ath10k.o"
    ls -l bsd/poplar_ath10k/ath10k.o
    echo "Staged poplar Wi-Fi bridge and ath10k.o for SWEET"
else
    echo "Staged poplar Wi-Fi bridge for SWEET (WIFI_ATH10K=0: no ath10k.o, lx_start() stub)"
fi
