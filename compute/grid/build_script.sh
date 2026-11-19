#!/usr/bin/env bash
# Builds and runs performance_test.cpp. Needs the KLU objects in build/ (run
# build_sparse_suite.sh once). Usage: ./performance_test.sh [buses] [steps] [seed]
set -euo pipefail
cd "$(dirname "$0")"

echo "Building SuiteSparse modules"

SS=SuiteSparse
INCS="-I$SS/KLU/Include -I$SS/AMD/Include -I$SS/COLAMD/Include -I$SS/BTF/Include -I$SS/SuiteSparse_config"
# only the klu/amd/colamd/btf/config objects, not the Python module
OBJS=$(ls build/*.o)

echo "Building simulation code"

c++ -O3 -std=c++20 -DNCHOLMOD $INCS \
  -Imp-units/src/core/include -Imp-units/src/systems/include \
  $1.cpp $OBJS -o build/$1 ${@:2}
