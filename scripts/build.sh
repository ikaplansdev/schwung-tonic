#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Build the Tonic module for Move (aarch64) and package dist/tonic/ + dist/tonic-module.tar.gz.
#
#   scripts/build.sh            in Docker (Ubuntu 22.04 cross toolchain), or natively when already in a
#                               container / when CROSS_PREFIX is set (e.g. CROSS_PREFIX=aarch64-linux-gnu-)
#   scripts/build.sh host       also build build/host/dsp.so for this machine (tests)
set -e
cd "$(dirname "$0")/.."
ROOT=$(pwd)
IMAGE=schwung-tonic-builder

if [ -z "$CROSS_PREFIX" ] && [ ! -f /.dockerenv ]; then
    if command -v docker >/dev/null 2>&1 && docker info >/dev/null 2>&1; then
        docker build -q -t "$IMAGE" -f scripts/Dockerfile scripts >/dev/null
        exec docker run --rm -u "$(id -u):$(id -g)" -v "$ROOT:/build" -w /build \
            -e CROSS_PREFIX=aarch64-linux-gnu- "$IMAGE" ./scripts/build.sh "$@"
    fi
    if command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
        CROSS_PREFIX=aarch64-linux-gnu-
    else
        echo "build: need Docker or an aarch64-linux-gnu cross compiler (set CROSS_PREFIX)" >&2
        exit 1
    fi
fi
CROSS_PREFIX=${CROSS_PREFIX:-aarch64-linux-gnu-}

V=vendor/fm1-tonic
GEN=build/gen
mkdir -p "$GEN" build/host dist
python3 $V/tools/gen_drum_tables.py "$GEN/x0x_drum_tables.h" >/dev/null
python3 scripts/gen_kits.py "$GEN/tonic_kits.h" $V/presets/*.tnp

SRC="src/dsp/tonic_plugin.c src/dsp/kitfile.c vendor/libpo32/po32_patch_import.c $V/dsp/tonic.c $V/dsp/po32/po32_synth.c $V/dsp/fxbus.c $V/dsp/master.c $V/dsp/drum_tables.c"
# -ffp-contract=off: no fused multiply-add, as the FM-1 firmware is built (bit-identical across targets)
CFLAGS="-O2 -std=gnu11 -fPIC -shared -ffp-contract=off -fvisibility=hidden -Wall -Wno-unused-function
        -Wl,--no-undefined -pthread -Isrc/dsp -I$V/dsp -I$V/dsp/po32 -I$GEN"

if [ "$1" = host ]; then
    # shellcheck disable=SC2086
    ${CC:-cc} $CFLAGS $SRC -o build/host/dsp.so -lm
    echo "build: build/host/dsp.so"
fi

# shellcheck disable=SC2086
${CROSS_PREFIX}gcc $CFLAGS -mcpu=cortex-a53 $SRC -o build/dsp.so -lm
${CROSS_PREFIX}strip --strip-unneeded build/dsp.so

# Move's glibc is 2.35-era but older devices exist: refuse anything newer than 2.17 symbols need
GLIBC=$(${CROSS_PREFIX}objdump -T build/dsp.so | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1)
case "$GLIBC" in GLIBC_2.1[0-7]|GLIBC_2.[0-9]|"") ;; *) echo "build: dsp.so needs $GLIBC" >&2; exit 1 ;; esac
EXPORTS=$(${CROSS_PREFIX}nm -D --defined-only build/dsp.so | awk '$2=="T"{print $3}')
[ "$EXPORTS" = move_plugin_init_v2 ] || { echo "build: unexpected exports: $EXPORTS" >&2; exit 1; }

rm -rf dist/tonic
mkdir -p dist/tonic
cp src/module.json build/dsp.so LICENSE dist/tonic/
cp README.md dist/tonic/ 2>/dev/null || true
tar -C dist -czf dist/tonic-module.tar.gz tonic
echo "build: dist/tonic-module.tar.gz ($GLIBC)"
