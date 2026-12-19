cmake_minimum_required(VERSION 3.12)
project(duckdb LANGUAGES C CXX)
SET(CPACK_SET_DESTDIR ON CACHE BOOL "Stage absolute install paths safely" FORCE)
find_package(mariadb-plugin REQUIRED)
INCLUDE("${CMAKE_CURRENT_SOURCE_DIR}/VERSIONS")
STRING(REGEX MATCH "^[0-9]+\\.[0-9]+\\.[0-9]+" DUCKDB_PLUGIN_CMAKE_VERSION "${DUCKDB_PLUGIN_VERSION}")
INCLUDE("${CMAKE_CURRENT_SOURCE_DIR}/cmake/duckdb-release.cmake")
INCLUDE(CheckCXXCompilerFlag)
OPTION(DUCKDB_CDC_TEST_HOOKS "Compile test hooks into the CDC engine and plugin" OFF)
IF(DUCKDB_CDC_TEST_HOOKS)
  ADD_DEFINITIONS(-DDUCKDB_CDC_TEST_HOOKS)
ENDIF()

IF(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  MESSAGE(STATUS "DuckDB: not Linux, skipping")
  return()
ENDIF()

IF(NOT (CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64" OR
        CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64"))
  MESSAGE(STATUS "DuckDB: not x86_64 or aarch64, skipping")
  return()
ENDIF()

# Catch -m32 / multilib builds (e.g. 32-bit build inside an x86_64 CI
# container): CMAKE_SYSTEM_PROCESSOR still reports x86_64, but the target is
# 32-bit. DuckDB (and its jemalloc extension) is 64-bit only.
IF(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  MESSAGE(STATUS "DuckDB: not a 64-bit build, skipping")
  return()
ENDIF()

# Check C++17 compiler support
CHECK_CXX_COMPILER_FLAG("-std=c++17" have_CXX__std_c__17)
IF(NOT have_CXX__std_c__17)
  MESSAGE(STATUS "DuckDB: C++ compiler does not support -std=c++17, skipping")
  RETURN()
ENDIF()

# libduckdb_bundle.a is built without debug STL wrappers.
# Mismatched _GLIBCXX_DEBUG changes sizeof(std::vector) → SIGSEGV.
SET(CMAKE_CXX_FLAGS_DEBUG
    "${CMAKE_CXX_FLAGS_DEBUG} -U_GLIBCXX_DEBUG -U_GLIBCXX_ASSERTIONS")

IF(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  SET(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O2")
  SET(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O2")
ENDIF()

# Plugin sources (handler layer + UDFs whose extern "C" symbols must be
# in the final .so for dlsym() loading).
SET(DUCKDB_PLUGIN_SOURCES
  ha_duckdb.cc
  ha_duckdb_pushdown.cc
  ha_duckdb_quack.cc
  duckdb_udf.cc
  duckdb_udf_wrappers.cc
  duckdb_plugin_api.cc
  bridge/bridge_test_udf.cc
)

IF(INSTALL_LAYOUT STREQUAL "STANDALONE" AND NOT DEFINED INSTALL_SYSCONF2DIR)
  SET(INSTALL_SYSCONF2DIR "etc/my.cnf.d")
ENDIF()

IF(RPM)
  SET(INSTALL_MYSQLTESTDIR "")
ENDIF()

MARIADB_ADD_PLUGIN(duckdb ${DUCKDB_PLUGIN_SOURCES} STORAGE_ENGINE MODULE_ONLY
                   AUTHOR "drrtuy,lfedorov"
                   VERSION "${DUCKDB_PLUGIN_CMAKE_VERSION}"
                   DESCRIPTION "DuckDB storage engine"
                   CONFIG ${CMAKE_CURRENT_SOURCE_DIR}/duckdb.cnf)
duckdb_apply_release_version(duckdb)

SET(CPACK_RPM_duckdb-engine_PACKAGE_DESCRIPTION "The MariaDB DuckDB storage
engine embeds DuckDB as a pluggable storage engine, enabling fast analytical
(OLAP) query processing directly inside MariaDB.")

IF(TARGET duckdb)

  # Quack (MDEV-41383) serves HTTPS through OpenSSL. Linked dynamically: on
  # distribution builds this is the same libssl/libcrypto mariadbd loads.
  FIND_PACKAGE(OpenSSL)
  IF(NOT OPENSSL_FOUND)
    MESSAGE(FATAL_ERROR "DuckDB: OpenSSL development files are required "
            "(libssl-dev / openssl-devel)")
  ENDIF()

  INCLUDE(${CMAKE_CURRENT_SOURCE_DIR}/cmake/duckdb.cmake)

  IF(DEFINED DUCKDB_EXPERIMENT_VECTOR_SIZE AND NOT DUCKDB_EXPERIMENT_VECTOR_SIZE STREQUAL "")
    ADD_DEFINITIONS(-DSTANDARD_VECTOR_SIZE=${DUCKDB_EXPERIMENT_VECTOR_SIZE})
  ENDIF()
  INCLUDE(${CMAKE_CURRENT_SOURCE_DIR}/cmake/duckdb_target_setup.cmake)

  # DuckDB-side Quack module; added first so it gets no MariaDB headers.
  ADD_SUBDIRECTORY(quack_guard)

  # Provide MariaDB server include paths to sub-libraries.
  # MARIADB_ADD_PLUGIN does this only for the plugin target itself.
  LINK_LIBRARIES(mariadb_private mysqlservices)

  # Build sub-libraries.
  ADD_SUBDIRECTORY(common)
  ADD_SUBDIRECTORY(convertor)
  ADD_SUBDIRECTORY(runtime)
  ADD_SUBDIRECTORY(bridge)

  # atomic: GCC lowers the 16-byte atomic ops of the AUTO_INCREMENT block
  # cache (Duckdb_share::autoinc_range) to libatomic calls.
  target_link_libraries(duckdb duckdb_runtime duckdb_convertor duckdb_common
    quack_bridge quack_guard ${DUCKDB_LIBRARY} atomic
  )
  TARGET_SOURCES(duckdb PRIVATE ${DUCKDB_STATIC_EXTENSION_LOADER})

  ADD_EXECUTABLE(duckdb_plugin_api_test EXCLUDE_FROM_ALL common/plugin_api_test.cc)
  TARGET_COMPILE_DEFINITIONS(duckdb_plugin_api_test PRIVATE PLUGIN_VERSION="${DUCKDB_PLUGIN_VERSION}")
  duckdb_setup_target(duckdb_plugin_api_test)
  ADD_LIBRARY(cdc_api_probe MODULE EXCLUDE_FROM_ALL common/plugin_api_probe.cc)
  SET_TARGET_PROPERTIES(cdc_api_probe PROPERTIES PREFIX "")
  TARGET_LINK_LIBRARIES(cdc_api_probe mariadb_private)
  TARGET_COMPILE_DEFINITIONS(cdc_api_probe PRIVATE PLUGIN_VERSION="${DUCKDB_PLUGIN_VERSION}")
  duckdb_setup_target(cdc_api_probe)
  FOREACH(fixture legacy bad)
    ADD_LIBRARY(cdc_api_${fixture}_engine MODULE EXCLUDE_FROM_ALL common/plugin_api_fake_engine.cc)
    SET_TARGET_PROPERTIES(cdc_api_${fixture}_engine PROPERTIES PREFIX "")
    TARGET_LINK_LIBRARIES(cdc_api_${fixture}_engine mariadb_private)
    TARGET_COMPILE_DEFINITIONS(cdc_api_${fixture}_engine PRIVATE MYSQL_DYNAMIC_PLUGIN
      PLUGIN_VERSION="${DUCKDB_PLUGIN_VERSION}" PLUGIN_HEX_VERSION=0)
    duckdb_setup_target(cdc_api_${fixture}_engine)
  ENDFOREACH()
  TARGET_COMPILE_DEFINITIONS(cdc_api_bad_engine PRIVATE DUCKDB_TEST_BAD_API)

  duckdb_setup_target(duckdb)
  TARGET_INCLUDE_DIRECTORIES(duckdb PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/common
    ${CMAKE_CURRENT_SOURCE_DIR}/convertor
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime
  )
ENDIF()

INCLUDE(CMakePackageConfigHelpers)
SET(DUCKDB_ENGINE_SDK_CMAKE_DIR "share/cmake/duckdb-engine")
CONFIGURE_PACKAGE_CONFIG_FILE(cmake/duckdb-engine-config.cmake.in
  "${CMAKE_CURRENT_BINARY_DIR}/duckdb-engine-config.cmake"
  INSTALL_DESTINATION "${DUCKDB_ENGINE_SDK_CMAKE_DIR}")
INSTALL(FILES duckdb_plugin_api.h DESTINATION include/duckdb-engine COMPONENT duckdb-sdk)
INSTALL(FILES "${CMAKE_CURRENT_BINARY_DIR}/duckdb-engine-config.cmake"
  cmake/duckdb-release.cmake DESTINATION "${DUCKDB_ENGINE_SDK_CMAKE_DIR}" COMPONENT duckdb-sdk)
SET(CPACK_DEBIAN_PACKAGE_RECOMMENDS "tzdata")

include(CPack)
