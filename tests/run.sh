#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# The module's checks. Optional parts run when their inputs are there:
#   FM1_DIR=<fm1-tonic checkout>     the reference test against upstream's engine.c
#   SCHWUNG_DIR=<schwung checkout>   Schwung's own chain key lookup (C), contract validator / page planner (node)
#   qemu-aarch64 + aarch64 gcc       module_test on the Move build, under emulation
set -e
cd "$(dirname "$0")/.."
FM1_DIR=${FM1_DIR:-../fm1-tonic}
SCHWUNG_DIR=${SCHWUNG_DIR:-../schwung}
CROSS=${CROSS_PREFIX:-aarch64-linux-gnu-}
mkdir -p build/test

./scripts/build.sh host
CFLAGS="-O2 -std=gnu11 -Wall -Isrc/dsp"
# FM1's source of factory kit 1: Load Kit must turn it into that kit's 8 drums
ROSTOMA="$FM1_DIR/tests/fixtures/Rostoma_Hieroglycepha__121_.mtpreset"
[ -f "$ROSTOMA" ] || ROSTOMA=

echo "== kitfile (.mtpreset -> voices)"
# shellcheck disable=SC2086
${CC:-cc} $CFLAGS -Ivendor/fm1-tonic/dsp/po32 tests/kitfile_test.c src/dsp/kitfile.c vendor/libpo32/po32_patch_import.c \
    -lm -o build/test/kitfile_test
./build/test/kitfile_test
if [ -n "$ROSTOMA" ]; then
    ./build/test/kitfile_test "$ROSTOMA" vendor/fm1-tonic/presets/01_Marchiav.tnp
else
    echo "(FM1 packing check skipped: no $FM1_DIR/tests/fixtures)"
fi

echo "== module_test (host)"
# shellcheck disable=SC2086
${CC:-cc} $CFLAGS -rdynamic tests/module_test.c -o build/test/module_test -ldl -pthread
./build/test/module_test build/host/dsp.so build/test/contract.json $ROSTOMA

echo "== module.json carries what the module serves"
python3 scripts/gen_module_json.py build/test/contract.json --check

if [ -f "$FM1_DIR/firmware/src/app/engine.c" ]; then
    echo "== ref_equivalence vs $FM1_DIR ($(git -C "$FM1_DIR" rev-parse --short HEAD 2>/dev/null))"
    F="$FM1_DIR/firmware/src"
    ${CC:-cc} -O2 -std=gnu11 -ffp-contract=off -DX0X_HOST -D_DEFAULT_SOURCE -w -I"$F" -I"$F/dsp" -Ibuild/gen -Isrc/dsp \
        tests/ref_equivalence.c "$F/dsp/tonic.c" "$F/dsp/po32/po32_synth.c" "$F/dsp/drum_tables.c" "$F/dsp/breaks.c" \
        "$F/dsp/fxbus.c" "$F/dsp/master.c" "$F/seq/sequencer.c" "$F/seq/pattern.c" "$F/seq/motion.c" "$F/app/engine.c" \
        -o build/test/ref_equivalence -ldl -lm
    ./build/test/ref_equivalence build/host/dsp.so vendor/fm1-tonic/presets/*.tnp
else
    echo "== ref_equivalence: skipped (FM1_DIR=$FM1_DIR has no firmware/src/app/engine.c)"
fi

CHAIN="$SCHWUNG_DIR/src/modules/chain/dsp"
if [ -f "$CHAIN/chain_params.c" ]; then
    echo "== chain key lookup: Schwung's chain_params.c over src/module.json"
    mkdir -p build/test/shim && printf '#include <stdlib.h>\n' > build/test/shim/malloc.h   # chain_internal.h wants glibc's
    python3 -c 'import json, sys
for p in json.load(open(sys.argv[1]))["chainParams"]:
    if p["type"] != "filepath":   # the chain keeps no knob for a file (chain_params.c: "a filepath is not a knob")
        print(p["key"], p["type"], p.get("min", 0), p.get("max", 0), len(p.get("options", [])))' build/test/contract.json \
        > build/test/chain_keys.txt
    ${CC:-cc} -std=gnu11 -w -Ibuild/test/shim -I"$SCHWUNG_DIR/src" -I"$SCHWUNG_DIR/src/host" -I"$CHAIN" \
        tests/chain_keys.c "$CHAIN/chain_params.c" "$CHAIN/chain_json.c" -lm -o build/test/chain_keys
    ./build/test/chain_keys src build/test/chain_keys.txt
else
    echo "== chain key lookup: skipped (SCHWUNG_DIR=$SCHWUNG_DIR has no chain_params.c)"
fi

if [ -d "$SCHWUNG_DIR/src/shared/param_pages" ] && command -v node >/dev/null 2>&1; then
    echo "== Schwung contract check ($SCHWUNG_DIR)"
    node tests/check_contract.mjs "$SCHWUNG_DIR" build/test/contract.json
else
    echo "== contract check: skipped (no SCHWUNG_DIR or node)"
fi

if command -v qemu-aarch64 >/dev/null 2>&1 && command -v "${CROSS}gcc" >/dev/null 2>&1; then
    echo "== module_test (aarch64 under qemu)"
    ./scripts/build.sh >/dev/null
    # shellcheck disable=SC2086
    ${CROSS}gcc $CFLAGS -rdynamic tests/module_test.c -o build/test/module_test.arm64 -ldl -pthread
    QEMU_LD_PREFIX=${QEMU_LD_PREFIX:-/usr/aarch64-linux-gnu} qemu-aarch64 build/test/module_test.arm64 build/dsp.so build/test/contract.arm64.json $ROSTOMA | grep -v '^render'
else
    echo "== aarch64 run: skipped (no qemu-aarch64 / ${CROSS}gcc)"
fi
echo "== all checks passed"
