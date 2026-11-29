#!/usr/bin/env bash
# Builds grid_wasm.cpp natively and writes the page's start state (public/data/grid/settled.json) and the tour's
# scenarios (public/data/grid/scenarios/*.json, see src/scenarios.h). Run after changing the demo network, the
# properties or the engine's fields; needs the KLU objects of compute/grid/build_sparse_suite.sh.
set -euo pipefail
cd "$(dirname "$0")/../../compute/grid"
OUT=../../public/data/grid
BIN=$(mktemp -d)/grid_native
c++ -O2 -std=c++20 -DGRID_NATIVE -DNCHOLMOD -I. -Imp-units/src/core/include -Imp-units/src/systems/include \
  -ISuiteSparse/KLU/Include -ISuiteSparse/AMD/Include -ISuiteSparse/COLAMD/Include -ISuiteSparse/BTF/Include \
  -ISuiteSparse/SuiteSparse_config ../../interface/grid/src/grid_wasm.cpp build/*.o -o "$BIN"
mkdir -p "$OUT/scenarios"
"$BIN" --snapshot 15 "$OUT/settled.json"
for s in large blackout solar solar_blackout storage; do
  "$BIN" --scenario "$s" "$OUT/scenarios/$s.json"
done
