#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build a static AArch64 resize.f2fs from AOSP external/f2fs-tools (1.16.0)
# and libuuid from external/e2fsprogs. It is embedded in the terminal script
# and used only by `grow`, because F2FS_IOC_RESIZE_FS cannot expand.
#
# Environment:
#   AOSP     AOSP/LineageOS-style tree containing external/f2fs-tools and
#            external/e2fsprogs (default: the first ~/AndroidBuilds/*)
#   CLANG    Android clang (default: found under $AOSP/prebuilts)
#   SYSROOT  AArch64 musl sysroot (default: found under $AOSP/prebuilts)
#   OUTPUT   default out/resize.f2fs
#
# The binary is the multi-call fsck.f2fs program; it acts as resize.f2fs
# because grow runs it with argv[0] = "resize.f2fs".
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT"
OUTPUT=${OUTPUT:-out/resize.f2fs}

if [ -z "${AOSP:-}" ]; then
    for d in "$HOME"/AndroidBuilds/*; do
        [ -d "$d/external/f2fs-tools" ] && { AOSP=$d; break; }
    done
fi
[ -n "${AOSP:-}" ] && [ -d "$AOSP/external/f2fs-tools" ] && [ -d "$AOSP/external/e2fsprogs/lib/uuid" ] || {
    echo "error: set AOSP to a tree with external/f2fs-tools and external/e2fsprogs" >&2
    exit 1
}
F="$AOSP/external/f2fs-tools"
U="$AOSP/external/e2fsprogs/lib/uuid"
CLANG=${CLANG:-$(ls -d "$AOSP"/prebuilts/clang/host/linux-x86/clang-r547379/bin/clang 2>/dev/null | head -n 1)}
SYSROOT=${SYSROOT:-$(ls -d "$AOSP"/prebuilts/build-tools/sysroots/aarch64-unknown-linux-musl 2>/dev/null | head -n 1)}
[ -x "$CLANG" ] && [ -d "$SYSROOT" ] || { echo "error: set CLANG and SYSROOT" >&2; exit 1; }
VERSION=$(head -n 1 "$F/VERSION")
[ "$VERSION" = 1.16.0 ] || echo "warning: f2fs-tools is $VERSION, config.h was written for 1.16.0" >&2

INC=${TMPDIR:-/tmp}/amethyst-resize-inc.$$
trap 'rm -rf "$INC"' EXIT INT TERM
mkdir -p "$INC/uuid" "$(dirname "$OUTPUT")"
cp third_party/f2fs-tools/config.h "$INC/config.h"
cp "$U/uuid.h" "$U/uuidP.h" "$U/uuid_types.h" "$INC/uuid/"

# shellcheck disable=SC2046
"$CLANG" --target=aarch64-unknown-linux-musl --sysroot="$SYSROOT" -rtlib=compiler-rt \
    -static -s -O2 -DHAVE_CONFIG_H -D_FILE_OFFSET_BITS=64 -D_GNU_SOURCE \
    -I"$INC" -I"$F/include" -I"$F/fsck" \
    -Wno-pointer-arith -Wno-sign-compare -Wno-macro-redefined \
    $(ls "$F"/fsck/*.c) "$F/lib/libf2fs.c" "$F/lib/libf2fs_io.c" "$F/lib/libf2fs_zoned.c" \
    "$F/lib/nls_utf8.c" \
    "$U/clear.c" "$U/compare.c" "$U/copy.c" "$U/gen_uuid.c" "$U/isnull.c" "$U/pack.c" \
    "$U/parse.c" "$U/unpack.c" "$U/unparse.c" "$U/uuid_time.c" \
    -o "$OUTPUT"
[ "$(od -An -tx1 -j18 -N2 "$OUTPUT" | tr -d ' \n')" = b700 ] || { echo "error: not AArch64" >&2; exit 1; }
echo "built $OUTPUT (f2fs-tools $VERSION, $(sha256sum "$OUTPUT" | cut -d' ' -f1))"
