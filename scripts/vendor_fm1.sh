#!/bin/sh
# Refresh vendor/fm1-tonic from an fm1-tonic checkout: scripts/vendor_fm1.sh ../fm1-tonic
set -e
SRC="${1:?usage: $0 <fm1-tonic checkout>}"
cd "$(dirname "$0")/.."
D=vendor/fm1-tonic
S="$SRC/firmware/src/dsp"
for f in tonic.c tonic.h fxbus.c fxbus.h master.c master.h drum909_dsp.h drum_tables.c fastmath.h x0x_param.h; do
    cp "$S/$f" "$D/dsp/$f"
done
cp "$S/po32/"* "$D/dsp/po32/"
cp "$SRC/presets/"0[1-8]_*.tnp "$D/presets/"
cp "$SRC/tools/gen_drum_tables.py" "$D/tools/"
echo "vendored $(git -C "$SRC" rev-parse HEAD) ($(cat "$SRC/VERSION")): update VENDOR.md"
