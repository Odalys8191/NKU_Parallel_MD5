#!/usr/bin/env bash
set -euo pipefail

BIN="${BIN:-./guess_mpi}"
ARGS="${ARGS:-}"
OUTDIR="${OUTDIR:-logs/mpi_perf}"
mkdir -p "$OUTDIR"

echo "[perf] hostname: $(hostname)" | tee "$OUTDIR/env.txt"
echo "[perf] date: $(date)" | tee -a "$OUTDIR/env.txt"
uname -a | tee -a "$OUTDIR/env.txt"
lscpu | tee -a "$OUTDIR/env.txt" || true
nproc | tee -a "$OUTDIR/env.txt" || true
which perf | tee -a "$OUTDIR/env.txt" || true
perf --version | tee -a "$OUTDIR/env.txt" || true
perf list | head -n 80 > "$OUTDIR/perf_list_head.txt" || true

for n in 1 2 4 8; do
  echo "[perf stat] n=$n"
  # ARGS is intentionally split so callers can pass normal command-line options.
  # shellcheck disable=SC2086
  perf stat \
    -e cycles,instructions,cache-references,cache-misses,branches,branch-misses,context-switches,cpu-migrations,page-faults \
    -o "$OUTDIR/perf_stat_n${n}.txt" \
    -- mpiexec -n "$n" "$BIN" $ARGS \
    > "$OUTDIR/run_n${n}.out" \
    2> "$OUTDIR/run_n${n}.err"
done

echo "[perf record] profiling n=4"
# shellcheck disable=SC2086
perf record -g -o "$OUTDIR/perf_n4.data" -- mpiexec -n 4 "$BIN" $ARGS \
  > "$OUTDIR/record_n4.out" \
  2> "$OUTDIR/record_n4.err" || true

perf report -i "$OUTDIR/perf_n4.data" --stdio > "$OUTDIR/perf_report_n4.txt" || true

echo "[perf] done. Results saved in $OUTDIR"
