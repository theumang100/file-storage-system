#!/usr/bin/env bash
# Show the same image used as a regular file and, when run as root, as a loop device.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
make -C "$ROOT" release
FSS="$ROOT/build/release/fss"

IMG=$(mktemp /tmp/fss-loop.XXXXXX)
IN=$(mktemp)
OUT=$(mktemp)
LOOP=""
cleanup() {
    if [[ -n "$LOOP" ]]; then
        sudo -n losetup -d "$LOOP" 2>/dev/null || losetup -d "$LOOP" 2>/dev/null || true
    fi
    rm -f "$IMG" "$IN" "$OUT"
}
trap cleanup EXIT

printf 'across-devices\n' >"$IN"
"$FSS" format -s 32M -l loopdemo -f "$IMG"
"$FSS" put "$IMG" "$IN" /hello.txt
"$FSS" get "$IMG" /hello.txt "$OUT"
cmp "$IN" "$OUT"
echo "file-backed image ok ($IMG)"

if [[ "$(id -u)" -ne 0 ]]; then
    echo "not root: skipping loop device attach (run this script as root to use losetup)"
    exit 0
fi
if ! command -v losetup >/dev/null 2>&1; then
    echo "losetup is not installed; file-backed demo only"
    exit 0
fi

LOOP=$(losetup --find --show "$IMG")
echo "attached $LOOP"
"$FSS" info "$LOOP"
rm -f "$OUT"
"$FSS" get --direct "$LOOP" /hello.txt "$OUT"
cmp "$IN" "$OUT"
echo "loop device read matched the file-backed image"
