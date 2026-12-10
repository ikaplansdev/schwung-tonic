#!/bin/sh
# Dev install: copy dist/tonic to a Move running Schwung. MOVE=ableton@move.local by default.
set -e
cd "$(dirname "$0")/.."
MOVE=${MOVE:-ableton@move.local}
DEST=/data/UserData/schwung/modules/sound_generators/tonic
[ -f dist/tonic/dsp.so ] || ./scripts/build.sh
ssh "$MOVE" "mkdir -p $DEST"
scp dist/tonic/* "$MOVE:$DEST/"
echo "installed to $MOVE:$DEST (reload the slot, or restart Schwung, to pick it up)"
