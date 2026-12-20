#!/bin/bash
# dfbench.sh - generate a scattered small-file tree and benchmark dfind vs GNU find
set -u

ROOT="${1:-./dfbench_root}"
NFILES="${2:-80000}"      # total small files to create
DEPTH="${3:-4}"            # max directory depth

now_ms() { date +%s.%N; }

elapsed() { echo "$2 - $1" | bc; }

echo "==> Cleaning old test tree '$ROOT'"
rm -rf "$ROOT"
mkdir -p "$ROOT"

echo "==> Generating ~$NFILES small files scattered across directories (depth up to $DEPTH)..."
i=0
while [ $i -lt 3000 ]; do
    d="$ROOT"
    ddepth=$((1 + RANDOM % DEPTH))
    for j in $(seq 1 $ddepth); do
        d="$d/dir$RANDOM$RANDOM"
        mkdir -p "$d" 2>/dev/null
    done
    i=$((i + 1))
done

dirs=$(find "$ROOT" -type d)
f=0
for d in $dirs; do
    n=$(( RANDOM % 40 + 1 ))
    k=0
    while [ $k -lt $n ] && [ $f -lt $NFILES ]; do
        : > "$d/file_${f}.dat"
        f=$((f + 1))
        k=$((k + 1))
    done
    [ $f -ge $NFILES ] && break
done
NTOTAL=$(find "$ROOT" -type f | wc -l)
NDIRS=$(find "$ROOT" -type d | wc -l)
echo "    $NTOTAL files in $NDIRS dirs (total entries: $(find "$ROOT" | wc -l))"

run_find () { find "$ROOT" "$@" > /dev/null; }
run_dfind () { ./build/dfind "$ROOT" "$@" 2>/dev/null > /dev/null; }
run_dfind_table () { ./build/dfind "$ROOT" "$@" -table 2>/dev/null > /dev/null; }

bench () {
    local label="$1"; shift
    local tool="$1"; shift
    $tool "$@" > /dev/null 2>&1   # warmup
    local t0=$(now_ms)
    for r in 1 2 3; do $tool "$@" > /dev/null 2>&1; done
    local t1=$(now_ms)
    local sec=$(elapsed $t0 $t1)
    printf "%-44s %10s sec (3 runs)\n" "$label" "$sec"
}

echo ""
echo "============================================================"
echo "  BENCHMARK (lower is better)  tree=$ROOT  files=$NTOTAL"
echo "============================================================"

bench "GNU find   -type f (all files)"        run_find   -type f
bench "dfind  live -type f (all files)"       run_dfind  -type f
echo ""
bench "GNU find   all entries"                run_find
bench "dfind  live all entries"               run_dfind
echo ""
bench "GNU find   -name '*.dat'"              run_find   -name '*.dat'
bench "dfind  live -name '*.dat'"             run_dfind  -name '*.dat'
echo ""
bench "GNU find   -maxdepth 2 -type f"        run_find   -maxdepth 2 -type f
bench "dfind  live -maxdepth 2 -type f"       run_dfind  -maxdepth 2 -type f
echo ""
bench "GNU find   -type d (dirs only)"        run_find   -type d
bench "dfind  live -type d (dirs only)"       run_dfind  -type d

# Table mode (raw ext4/NTFS metadata) — needs root for block device.
echo ""
echo "--- Table mode (-table, raw ext4/NTFS metadata) ---"
echo "  Requires root + ext4/NTFS block device; falls back to live otherwise."
bench "dfind  table -type f (all files)"      run_dfind_table  -type f

echo ""
echo "============================================================"
echo "  CORRECTNESS (output must be identical to GNU find)"
echo "============================================================"
for spec in "" "-type f" "-name '*.dat'" "-maxdepth 2 -type f" "-type d"; do
    eval "diff <(find $ROOT $spec | sort) <(./build/dfind $ROOT $spec 2>/dev/null | sort) > /dev/null"
    if [ $? -eq 0 ]; then
        printf "  OK: dfind %s == find\n" "$spec"
    else
        printf "  MISMATCH: dfind %s != find\n" "$spec"
        diff <(find $ROOT $spec | sort) <(./build/dfind $ROOT $spec 2>/dev/null | sort) | head -5
    fi
done
