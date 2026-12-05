#!/usr/bin/env bash
# Compile with -pg and write a gprof report. Single-threaded so the profile
# is not split across per-thread gmon files.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
make -C "$ROOT" profile
mkdir -p "$ROOT/reports"

cd "$ROOT/build/profile"
rm -f gmon.out
./fss-bench --image /tmp/fss-prof.img --size 32M --threads 1 --files 2 \
    --file-mb 8 --cache-mb 8 --read-passes 2 --direct
gprof ./fss-bench gmon.out >"$ROOT/reports/gprof.txt"
rm -f /tmp/fss-prof.img gmon.out
echo "wrote $ROOT/reports/gprof.txt"
head -n 40 "$ROOT/reports/gprof.txt"
