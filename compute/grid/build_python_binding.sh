#!/usr/bin/env bash
# Builds the `grid` Python module (pybind11) from python_bindings.cpp. The
# simulation code is header-only (emt.h, components_*.h); only KLU is compiled
# separately, so run ./build_sparse_suite.sh once first to get build/*.o.
# Usage: ./build_python_binding.sh
set -euo pipefail
cd "$(dirname "$0")"

if ! ls build/*.o >/dev/null 2>&1; then
  echo "No KLU objects in build/: run ./build_sparse_suite.sh first" >&2
  exit 1
fi

SS=SuiteSparse
INCS="-I$SS/KLU/Include -I$SS/AMD/Include -I$SS/COLAMD/Include -I$SS/BTF/Include -I$SS/SuiteSparse_config"
# only the klu/amd/colamd/btf/config objects, not the Python module
OBJS=$(ls build/*.o)
PYINC=$(python3 -c 'import sysconfig; print(sysconfig.get_paths()["include"])')
EXT=$(python3 -c 'import sysconfig; print(sysconfig.get_config_var("EXT_SUFFIX"))')

c++ -O3 -Wall -shared -std=c++20 -fPIC -DNCHOLMOD $INCS \
  -Imp-units/src/core/include -Imp-units/src/systems/include \
  -I"$PYINC" -Ipybind11/include \
  python_bindings.cpp $OBJS -o "grid$EXT"
echo "built grid$EXT"
