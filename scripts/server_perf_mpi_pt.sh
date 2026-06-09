#!/usr/bin/env bash
set -euo pipefail

BIN="${BIN:-./guess_mpi_pt}"
TRAIN="${TRAIN:-/guessdata/Rockyou-singleLined-full.txt}"
LIMIT="${LIMIT:-10000000}"
HASH_BATCH="${HASH_BATCH:-4096}"
REPEATS="${REPEATS:-5}"
OUTDIR="${OUTDIR:-logs/mpi_pt_perf}"
mkdir -p "$OUTDIR"

echo "[perf] hostname: $(hostname)" | tee "$OUTDIR/env.txt"
echo "[perf] date: $(date)" | tee -a "$OUTDIR/env.txt"
uname -a | tee -a "$OUTDIR/env.txt"
lscpu | tee -a "$OUTDIR/env.txt" || true
perf --version | tee -a "$OUTDIR/env.txt" || true

for n in 1 2 4 8; do
  for multiplier in 1 2 4; do
    pt_batch=$((n * multiplier))
    for run in $(seq 1 "$REPEATS"); do
      echo "[perf stat] n=$n pt_batch_size=$pt_batch run=$run"
      perf stat \
        -e task-clock,cycles,instructions,cache-references,cache-misses,branches,branch-misses,context-switches,cpu-migrations,page-faults \
        -o "$OUTDIR/perf_pt_n${n}_k${pt_batch}_run${run}.txt" \
        -- mpiexec -n "$n" "$BIN" \
          --mode pt-parallel \
          --train "$TRAIN" \
          --limit "$LIMIT" \
          --batch-size "$HASH_BATCH" \
          --pt-batch-size "$pt_batch" \
          --progress-step 0 \
        > "$OUTDIR/run_pt_n${n}_k${pt_batch}_run${run}.out" \
        2> "$OUTDIR/run_pt_n${n}_k${pt_batch}_run${run}.err"
    done
  done
done

echo "[perf record] n=4 pt_batch_size=8"
perf record -g \
  -o "$OUTDIR/perf_pt_n4_k8.data" \
  -- mpiexec -n 4 "$BIN" \
    --mode pt-parallel \
    --train "$TRAIN" \
    --limit "$LIMIT" \
    --batch-size "$HASH_BATCH" \
    --pt-batch-size 8 \
    --progress-step 0 \
  > "$OUTDIR/record_pt_n4_k8.out" \
  2> "$OUTDIR/record_pt_n4_k8.err" || true

perf report \
  -i "$OUTDIR/perf_pt_n4_k8.data" \
  --stdio \
  > "$OUTDIR/perf_report_pt_n4_k8.txt" || true

echo "[perf] results saved in $OUTDIR"
