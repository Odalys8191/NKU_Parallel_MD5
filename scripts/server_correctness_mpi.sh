#!/usr/bin/env bash
set -euo pipefail

BIN="${BIN:-./guess_mpi}"
ARGS="${ARGS:-}"
OUTDIR="${OUTDIR:-logs/mpi_correctness}"
mkdir -p "$OUTDIR"

echo "[correctness] binary=$BIN"
echo "[correctness] args=$ARGS"

for n in 1 2 4 8; do
  echo "[correctness] running n=$n"
  # ARGS is intentionally split so callers can pass normal command-line options.
  # shellcheck disable=SC2086
  mpiexec -n "$n" "$BIN" $ARGS > "$OUTDIR/mpi_n${n}.out" 2> "$OUTDIR/mpi_n${n}.err"
done

echo "[correctness] outputs saved in $OUTDIR"
echo "[correctness] please compare global_candidates, global_hashes, global_hits, hit lines, and output files."
