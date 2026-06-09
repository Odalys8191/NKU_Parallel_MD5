#!/usr/bin/env bash
set -euo pipefail

echo "[build] hostname: $(hostname)"
echo "[build] date: $(date)"
echo "[build] uname: $(uname -a)"
echo "[build] mpicxx: $(which mpicxx || true)"
echo "[build] mpiexec: $(which mpiexec || true)"
mpicxx --version || true

make clean || true
make mpi
make mpi-pt

echo "[build] done"
