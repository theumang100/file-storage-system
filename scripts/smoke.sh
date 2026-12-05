#!/usr/bin/env bash
# CLI smoke test against a temporary image.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
make -C "$ROOT" release
FSS="$ROOT/build/release/fss"

IMG=$(mktemp)
IN=$(mktemp)
OUT=$(mktemp)
trap 'rm -f "$IMG" "$IN" "$OUT"' EXIT

printf 'hello fss\n' >"$IN"
"$FSS" format -s 8M -f "$IMG"
"$FSS" mkdir "$IMG" /docs
"$FSS" put "$IMG" "$IN" /docs/hello.txt
"$FSS" get "$IMG" /docs/hello.txt "$OUT"
cmp "$IN" "$OUT"
"$FSS" ls "$IMG" /docs
"$FSS" stat "$IMG" /docs/hello.txt
"$FSS" info "$IMG"
"$FSS" cat "$IMG" /docs/hello.txt
"$FSS" rm "$IMG" /docs/hello.txt
"$FSS" rmdir "$IMG" /docs
echo "smoke ok"
