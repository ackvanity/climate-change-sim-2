# Run once to build the SuiteSparse binaries

SS=SuiteSparse
OUT=build
PYINC=$(python3 -c 'import sysconfig; print(sysconfig.get_paths()["include"])')
EXT=$(python3 -c 'import sysconfig; print(sysconfig.get_config_var("EXT_SUFFIX"))')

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
OBJS=""
for f in $SRCS; do
  # prefix with the library folder so equal names cannot collide
  o="$OUT/$(basename "$(dirname "$(dirname "$f")")")_$(basename "${f%.c}").o"
  if [ ! -f "$o" ] || [ "$f" -nt "$o" ]; then
    cc $CFLAGS -c "$f" -o "$o"
  fi
  OBJS="$OBJS $o"
done