#!/usr/bin/env bash
# Compiles the grid EMT engine (compute/grid, header-only) plus its C ABI (src/grid_wasm.cpp) and the KLU sparse solver
# to WASM. Requires the Emscripten SDK (em++/emcc on PATH). Output goes to public/wasm/grid/, which Next.js serves
# statically (gitignored). Rebuild whenever compute/grid changes.
#
# KLU is the same subset build_sparse_suite.sh compiles for the native build (int/double only, no CHOLMOD); its objects
# are cached in interface/grid/.build/ (gitignored) and only recompiled when a source is newer.
# Dependencies come through the project's symlinks (compute/grid/SuiteSparse, compute/grid/mp-units; pinned to
# mp-units v2.5.0, the newer development commits do not compile with clang). -Iinterface/grid/shim provides
# <bits/stdc++.h>, which emt.h includes and Emscripten's libc++ does not have.
set -euo pipefail

cd "$(dirname "$0")/../.."
OUT=public/wasm/grid
OBJ=interface/grid/.build
SS=compute/grid/SuiteSparse
mkdir -p "$OUT" "$OBJ"

INCS="-I$SS/KLU/Include -I$SS/AMD/Include -I$SS/COLAMD/Include -I$SS/BTF/Include -I$SS/SuiteSparse_config"

SRCS="$SS/SuiteSparse_config/SuiteSparse_config.c"
for f in $SS/KLU/Source/klu*.c $SS/AMD/Source/amd*.c $SS/COLAMD/Source/colamd*.c $SS/BTF/Source/btf*.c; do
  case "$(basename "$f")" in
    klu_l*|klu_z*|amd_l*|btf_l*|colamd_l.c) ;;
    *) SRCS="$SRCS $f" ;;
  esac
done

OBJS=""
for f in $SRCS; do
  o="$OBJ/$(basename "$(dirname "$(dirname "$f")")")_$(basename "${f%.c}").o"
  if [ ! -f "$o" ] || [ "$f" -nt "$o" ]; then
    emcc -O3 -DNCHOLMOD $INCS -c "$f" -o "$o"
  fi
  OBJS="$OBJS $o"
done

# -fexceptions: the engine reports bad parameters by throwing; grid_wasm.cpp catches and returns an error code
em++ interface/grid/src/grid_wasm.cpp $OBJS \
  -std=c++20 -O3 -fexceptions -DNCHOLMOD $INCS -Iinterface/grid/shim -Icompute/grid \
  -Icompute/grid/mp-units/src/core/include -Icompute/grid/mp-units/src/systems/include \
  -sMODULARIZE -sEXPORT_ES6 -sEXPORT_NAME=createGrid \
  -sENVIRONMENT=web,worker \
  -sALLOW_MEMORY_GROWTH \
  -sEXPORTED_FUNCTIONS=_gr_create,_gr_describe,_gr_error,_gr_prop_count,_gr_dt,_gr_time,_gr_step,_gr_read,_gr_set,_gr_save,_gr_load,_gr_edit,_malloc,_free \
  -sEXPORTED_RUNTIME_METHODS=HEAPF64,UTF8ToString,stringToNewUTF8 \
  -o "$OUT/grid.js"

echo "Built $OUT/grid.{js,wasm}"
