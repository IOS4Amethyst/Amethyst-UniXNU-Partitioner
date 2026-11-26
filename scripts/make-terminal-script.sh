#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Package out/partitioner and out/resize.f2fs into the single-file terminal
# script dist/amethyst-unixnu.sh: shell front end, then the helper, then
# resize.f2fs, located from the end of the file.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT"
HELPER=${HELPER:-out/partitioner}
RESIZE=${RESIZE:-out/resize.f2fs}
OUT=${OUT:-dist/amethyst-unixnu.sh}

VERSION=$(sed -n 's/^#define TOOL_VERSION "\(.*\)"/\1/p' src/common.h)
[ -n "$VERSION" ] || { echo "cannot read TOOL_VERSION" >&2; exit 1; }
[ -f "$HELPER" ] || { echo "missing $HELPER; run scripts/build.sh first" >&2; exit 1; }
[ -f "$RESIZE" ] || { echo "missing $RESIZE; run scripts/build-resize-f2fs.sh first" >&2; exit 1; }
for f in "$HELPER" "$RESIZE"; do
    [ "$(od -An -tx1 -j18 -N2 "$f" | tr -d ' \n')" = b700 ] || {
        echo "error: $f is not AArch64" >&2; exit 1; }
done

SHA=$(sha256sum "$HELPER" | cut -d' ' -f1)
SIZE=$(wc -c <"$HELPER" | tr -d ' ')
RSHA=$(sha256sum "$RESIZE" | cut -d' ' -f1)
RSIZE=$(wc -c <"$RESIZE" | tr -d ' ')
mkdir -p "$(dirname "$OUT")"
sed -e "s/@HELPER_SHA256@/$SHA/g" -e "s/@HELPER_SIZE@/$SIZE/g" \
    -e "s/@RESIZE_SHA256@/$RSHA/g" -e "s/@RESIZE_SIZE@/$RSIZE/g" \
    -e "s/@TOOL_VERSION@/$VERSION/g" installer/amethyst-unixnu.sh.in >"$OUT.tmp"
tail -n 1 "$OUT.tmp" | grep -qx '__HELPER_PAYLOAD__' || {
    echo "error: template must end with the __HELPER_PAYLOAD__ line" >&2; exit 1; }
cat "$HELPER" "$RESIZE" >>"$OUT.tmp"
chmod 755 "$OUT.tmp"
mv "$OUT.tmp" "$OUT"
(cd "$(dirname "$OUT")" && sha256sum "$(basename "$OUT")" >SHA256SUMS)
echo "built $OUT (helper $SHA, $SIZE bytes; resize.f2fs $RSHA, $RSIZE bytes)"
