#!/usr/bin/env bash
# Build the release binary and print a cache on/off comparison.
# Numbers come only from this run; the README should quote them with this environment.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
make -C "$ROOT" release
BENCH="$ROOT/build/release/fss-bench"

echo "=== environment ==="
uname -srm
gcc --version | head -n 1
awk -F: '/model name/ { gsub(/^[ \t]+/, "", $2); print "cpu:" $2; exit }' /proc/cpuinfo
awk '/MemTotal/ { print "mem:" $2 }' /proc/meminfo
df -T . | tail -n 1
echo

echo "=== benchmark ==="
"$BENCH" --compare --direct \
    --image /tmp/fss-bench.img \
    --size 64M \
    --threads 4 \
    --files 4 \
    --file-mb 4 \
    --cache-mb 32 \
    --io-kb 64
rm -f /tmp/fss-bench.img
