#!/usr/bin/env bash
# Builds one program from a .cpp file of this folder (the simulation code is
# header-only). Needs the KLU objects in build/ (run build_sparse_suite.sh
# once). Usage: ./build_script.sh <name without .cpp> [extra compiler flags]
# The program lands in build/<name>, e.g.
#   ./build_script.sh performance_test && ./build/performance_test 1000 20000
set -euo pipefail
cd "$(dirname "$0")"

if [ $# -lt 1 ]; then
  echo "usage: $0 <name without .cpp> [extra compiler flags]" >&2
  exit 1
fi

SS=SuiteSparse
INCS="-I$SS/KLU/Include -I$SS/AMD/Include -I$SS/COLAMD/Include -I$SS/BTF/Include -I$SS/SuiteSparse_config"
# only the klu/amd/colamd/btf/config objects, not the Python module
OBJS=$(ls build/*.o)

echo "Building simulation code"

c++ -O3 -std=c++20 -DNCHOLMOD $INCS \
  -Imp-units/src/core/include -Imp-units/src/systems/include \
  $1.cpp $OBJS -o build/$1 ${@:2}
