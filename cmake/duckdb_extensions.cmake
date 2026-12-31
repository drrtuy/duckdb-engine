# Extensions required by the DuckDB storage engine plugin for MariaDB.
# This config is passed to DuckDB via DUCKDB_EXTENSION_CONFIGS.
# Keep in sync with _DUCKDB_LINKED_EXTENSIONS in cmake/duckdb.cmake.

duckdb_extension_load(core_functions)
duckdb_extension_statically_link(core_functions)
duckdb_extension_load(icu)
duckdb_extension_statically_link(icu)
duckdb_extension_load(json)
duckdb_extension_statically_link(json)
duckdb_extension_load(parquet)
duckdb_extension_statically_link(parquet)

# httpfs gives read_parquet() and friends https://, http:// and s3:// paths.
# It is out of tree since DuckDB 1.3; the pin is DuckDB v2.0.0's own
# (.github/config/extensions/httpfs.cmake). Linked statically, like the
# extensions above, because mysqld never installs extensions at runtime.
if(WITH_DUCKDB_HTTPFS)
  duckdb_extension_load(httpfs
      GIT_URL https://github.com/duckdb/duckdb-httpfs
      GIT_TAG f71cfdb4bff85b9e15b1f3b842d9aa395aff0167)
  duckdb_extension_statically_link(httpfs)
endif()

# Iceberg lake tables (MDEV-41384): the iceberg extension reads and writes
# tables of an Iceberg REST catalog and needs avro for manifests. The pins
# are DuckDB's own (.github/config/extensions/{avro,iceberg}.cmake), included
# so that they follow DuckDB on every bump. Off unless -DWITH_DUCKDB_LAKE=ON.
if(WITH_DUCKDB_LAKE)
  include("${CMAKE_SOURCE_DIR}/.github/config/extensions/avro.cmake")
  duckdb_extension_statically_link(avro)
  include("${CMAKE_SOURCE_DIR}/.github/config/extensions/iceberg.cmake")
  duckdb_extension_statically_link(iceberg)
endif()

# Quack client/server protocol: third_parties/duckdb-quack (pinned to the
# commit DuckDB itself pins) plus patches/duckdb-quack, staged by
# cmake/duckdb.cmake into MARIADB_QUACK_SOURCE_DIR.
duckdb_extension_load(quack
    SOURCE_DIR ${MARIADB_QUACK_SOURCE_DIR}
    INCLUDE_DIR ${MARIADB_QUACK_SOURCE_DIR}/src/include
)
duckdb_extension_statically_link(quack)
