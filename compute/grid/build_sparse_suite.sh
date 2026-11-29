#!/usr/bin/env bash
# Run once to build the SuiteSparse objects (build/*.o) that the other build
# scripts link. Only the real-valued, 32-bit-index (int/double) KLU + AMD +
# COLAMD + BTF + SuiteSparse_config sources are compiled, without CHOLMOD
# (-DNCHOLMOD, the only KLU option that pulls in BLAS/LAPACK).
set -euo pipefail
cd "$(dirname "$0")"

SS=SuiteSparse
OUT=build

INCS="-I$SS/KLU/Include -I$SS/AMD/Include -I$SS/COLAMD/Include -I$SS/BTF/Include -I$SS/SuiteSparse_config"
CFLAGS="-O3 -fPIC -DNCHOLMOD $INCS"

# keep only the int/double variants
SRCS="$SS/SuiteSparse_config/SuiteSparse_config.c"
for f in $SS/KLU/Source/klu*.c $SS/AMD/Source/amd*.c $SS/COLAMD/Source/colamd*.c $SS/BTF/Source/btf*.c; do
  case "$(basename "$f")" in
    klu_l*|klu_z*|amd_l*|btf_l*|colamd_l.c) ;;
    *) SRCS="$SRCS $f" ;;
  esac
done

mkdir -p "$OUT"
for f in $SRCS; do
  # prefix with the library folder so equal names cannot collide
  o="$OUT/$(basename "$(dirname "$(dirname "$f")")")_$(basename "${f%.c}").o"
  if [ ! -f "$o" ] || [ "$f" -nt "$o" ]; then
    cc $CFLAGS -c "$f" -o "$o"
  fi
done
echo "KLU objects are in $OUT/"
