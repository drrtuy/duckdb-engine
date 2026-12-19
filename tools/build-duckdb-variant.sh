#!/bin/sh
set -eu

usage()
{
  cat <<'EOF'
usage: build-duckdb-variant.sh --name NAME [--vector-size N] [--source DIR] [--out DIR]
                                [--mariadb-prefix DIR] [--jobs N] [--plan]

Builds the engine against a DuckDB with a non-default compile-time setting, into a directory of its
own. The default build, the default data directory and the pinned DuckDB
checkout are not touched.

  --name NAME        variant name, used in the output path (e.g. vec4096)
  --vector-size N    DuckDB STANDARD_VECTOR_SIZE for the variant (optional)
  --source DIR       repository to build (default: the one this script lives in)
  --out DIR          output root (default: SOURCE/build-variants/NAME)
  --mariadb-prefix DIR
                     MariaDB plugin SDK prefix (default: /usr)
  --jobs N           parallel build jobs (default: nproc)
  --plan             print the commands without running them

The variant's data directory must be separate from any existing database: a module built against
a different DuckDB is not a drop-in replacement for the one that wrote the files, and a matrix
fixture root already gives each variant its own copy.
EOF
}

name=
vector=
source=
out=
plan=0
prefix=/usr
jobs=$(nproc)
while [ $# -gt 0 ]; do
  case "$1" in
    --name) name=$2; shift 2 ;;
    --vector-size) vector=$2; shift 2 ;;
    --source) source=$2; shift 2 ;;
    --out) out=$2; shift 2 ;;
    --mariadb-prefix) prefix=$2; shift 2 ;;
    --jobs) jobs=$2; shift 2 ;;
    --plan) plan=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

if [ -z "$name" ]; then
  echo "--name is required" >&2
  usage >&2
  exit 2
fi
if [ -z "$source" ]; then
  source=$(cd "$(dirname "$0")/.." && pwd)
fi
if [ -z "$out" ]; then
  out=$source/build-variants/$name
fi

run()
{
  echo "+ $*"
  if [ "$plan" -eq 0 ]; then
    "$@"
  fi
}

cmake_args=
if command -v ccache >/dev/null 2>&1; then
  cmake_args="-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache"
fi
if [ -n "$vector" ]; then
  cmake_args="$cmake_args -DDUCKDB_EXPERIMENT_VECTOR_SIZE=$vector"
fi

run mkdir -p "$out"
run cmake -S "$source" -B "$out/build" -DCMAKE_BUILD_TYPE=RelWithDebInfo "-DCMAKE_PREFIX_PATH=$prefix" -DWITH_DUCKDB_HTTPFS=ON $cmake_args
run cmake --build "$out/build" -j "$jobs"

echo "engine: $out/build/ha_duckdb.so"
echo "data:   give every fixture root of this variant a directory of its own"
