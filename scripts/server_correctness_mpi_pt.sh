#!/usr/bin/env bash
set -euo pipefail

BIN="${BIN:-./guess_mpi_pt}"
TRAIN="${TRAIN:-/guessdata/Rockyou-singleLined-full.txt}"
LIMIT="${LIMIT:-1000000}"
HASH_BATCH="${HASH_BATCH:-4096}"
OUTDIR="${OUTDIR:-logs/mpi_pt_correctness}"
mkdir -p "$OUTDIR"

for n in 1 2 4 8; do
  for multiplier in 1 2 4; do
    pt_batch=$((n * multiplier))
    echo "[correctness] n=$n pt_batch_size=$pt_batch"
    mpiexec -n "$n" "$BIN" \
      --mode pt-parallel \
      --train "$TRAIN" \
      --limit "$LIMIT" \
      --batch-size "$HASH_BATCH" \
      --pt-batch-size "$pt_batch" \
      --progress-step 0 \
      > "$OUTDIR/pt_n${n}_k${pt_batch}.out" \
      2> "$OUTDIR/pt_n${n}_k${pt_batch}.err"
  done
done

echo "[correctness] compare global_candidates, global_hashes, global_hits, global_pt_tasks, and rank counts."
