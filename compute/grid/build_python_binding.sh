#!/usr/bin/env bash
# Builds the `grid` Python module (pybind11) with a minimal KLU, compiled from source.
#
# Only the real-valued, 32-bit-index (int/double) KLU + AMD + COLAMD + BTF + SuiteSparse_config
# sources are compiled. Excluded on purpose:
#   - klu_l*/klu_z*/klu_zl*, amd_l*, btf_l*, colamd_l*  (long-index and complex variants)
#   - CHOLMOD (-DNCHOLMOD), the only KLU option that pulls in BLAS/LAPACK
# The same source list (SRCS) can be given to `emcc` for the WASM build; only the
# pybind11 part (python_bindings.cpp, last step) is Python-specific.
set -euo pipefail
cd "$(dirname "$0")"

SS=SuiteSparse
INCS="-I$SS/KLU/Include -I$SS/AMD/Include -I$SS/COLAMD/Include -I$SS/BTF/Include -I$SS/SuiteSparse_config"
# only the klu/amd/colamd/btf/config objects, not the Python module
OBJS=$(ls build/*.o)

SS=SuiteSparse
OUT=build
PYINC=$(python3 -c 'import sysconfig; print(sysconfig.get_paths()["include"])')
EXT=$(python3 -c 'import sysconfig; print(sysconfig.get_config_var("EXT_SUFFIX"))')

INCS="-I$SS/KLU/Include -I$SS/AMD/Include -I$SS/COLAMD/Include -I$SS/BTF/Include -I$SS/SuiteSparse_config"
CFLAGS="-O3 -fPIC -DNCHOLMOD $INCS"

c++ -O3 -Wall -shared -std=c++20 -fPIC -DNCHOLMOD $INCS \
  -Imp-units/src/core/include -Imp-units/src/systems/include \
  -I"$PYINC" -Ipybind11/include \
  python_bindings.cpp $OBJS -o "grid$EXT"
echo "built grid$EXT"
