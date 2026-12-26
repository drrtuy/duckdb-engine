INCLUDE(${PROJECT_SOURCE_DIR}/cmake/duckdb_target_setup.cmake)

SET(DUCKDB_RUNTIME_SOURCES
  duckdb_config.cc
  duckdb_direct_dml.cc
  duckdb_manager.cc
  duckdb_autoinc.cc
  duckdb_change_log.cc
  duckdb_foreign_key_tables.cc
  duckdb_checkpoint.cc
  duckdb_commit_order.cc
  duckdb_log_sync.cc
  duckdb_parallel_apply.cc
  duckdb_macro.cc
  duckdb_table_changes.cc
  duckdb_null_order.cc
  duckdb_foreign_key_claims.cc
  duckdb_sequence_usage.cc
  duckdb_time_cast.cc
  duckdb_write_conflicts.cc
  duckdb_query.cc
  duckdb_savepoints.cc
  mariadb_dialect.cc
  mariadb_dialect_expression.cc
  mariadb_dialect_select.cc
  duckdb_context.cc
  dt_checkpointer.cc
  dt_copy_size.cc
  dt_native_stage.cc
  dt_stage_catalog.cc
  delta_appender.cc
  cross_engine_scan.cc
  duckdb_mysql_compat.cc
  duckdb_mariadb_date.cc
  duckdb_unsuitable_text.cc
  duckdb_mariadb_collation.cc
  mariadb_checks.cc
  mariadb_names.cc
  mariadb_statement.cc
  duckdb_mariadb_enum.cc
  duckdb_mariadb_integer.cc
  duckdb_mariadb_json.cc
  duckdb_mariadb_round.cc
  duckdb_mariadb_tz.cc
  duckdb_plan_bounds.cc
  fiber_context.cpp
  fiber_scan.cc
)

ADD_LIBRARY(duckdb_runtime STATIC ${DUCKDB_RUNTIME_SOURCES})
duckdb_setup_target(duckdb_runtime)

TARGET_INCLUDE_DIRECTORIES(duckdb_runtime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
TARGET_INCLUDE_DIRECTORIES(duckdb_runtime PRIVATE
  ${DUCKDB_SUBMODULE_DIR}/third_party/utf8proc/include
  ${DUCKDB_SUBMODULE_DIR}/third_party/fmt/include
  ${DUCKDB_SUBMODULE_DIR}/extension/icu/datetime/include)
TARGET_LINK_LIBRARIES(duckdb_runtime PUBLIC duckdb_convertor duckdb_common)
TARGET_LINK_LIBRARIES(duckdb_runtime PUBLIC quack_guard)
TARGET_LINK_LIBRARIES(duckdb_runtime INTERFACE
  -Wl,-u,__wrap__ZN6duckdb15DuckTransaction17PushSequenceUsageERNS_20SequenceCatalogEntryERKNS_12SequenceDataE
  -Wl,--wrap=_ZN6duckdb15DuckTransaction17PushSequenceUsageERNS_20SequenceCatalogEntryERKNS_12SequenceDataE
  -Wl,-u,__wrap__ZN6duckdb9DataTable6DeleteERNS_16TableDeleteStateERNS_13ClientContextERNS_14DuckTableEntryERNS_6VectorEm
  -Wl,--wrap=_ZN6duckdb9DataTable6DeleteERNS_16TableDeleteStateERNS_13ClientContextERNS_14DuckTableEntryERNS_6VectorEm
  -Wl,--wrap=_ZN6duckdb9DataTable11LocalAppendERNS_14DuckTableEntryERNS_13ClientContextERNS_9DataChunkERKNS_6vectorINS_10unique_ptrINS_15BoundConstraintESt14default_deleteIS9_ELb1EEELb1ESaISC_EEEb
  -Wl,--wrap=_ZN6duckdb9DataTable11LocalAppendERNS_14DuckTableEntryERNS_13ClientContextERNS_9DataChunkERKNS_6vectorINS_10unique_ptrINS_15BoundConstraintESt14default_deleteIS9_ELb1EEELb1ESaISC_EEERNS_6VectorES6_
  -Wl,--wrap=_ZN6duckdb9DataTable11LocalAppendERNS_16LocalAppendStateERNS_14DuckTableEntryERNS_13ClientContextERNS_9DataChunkEb
  -Wl,--wrap=_ZN6duckdb9DataTable23VerifyAppendConstraintsERNS_15ConstraintStateERNS_13ClientContextERNS_9DataChunkENS_12optional_ptrINS_17LocalTableStorageELb1EEENS7_INS_15ConflictManagerELb1EEE
  -Wl,--wrap=_ZN6duckdb9DataTable6UpdateERNS_16TableUpdateStateERNS_13ClientContextERNS_14DuckTableEntryERNS_6VectorERKNS_6vectorINS_13PhysicalIndexELb1ESaISA_EEERNS_9DataChunkE
  -Wl,--wrap=_ZN6duckdb10StringCast9OperationINS_12dtime_base_tILl1000000EEEEENS_8string_tET_RNS_10StringHeapE
  -Wl,--wrap=_ZN6duckdb4Time8ToStringB5cxx11ENS_12dtime_base_tILl1000000EEE
  -Wl,--wrap=_ZN6duckdb29ThrowNonFallibleFunctionErrorERKNS_10IdentifierERSt9exception)

ADD_EXECUTABLE(mariadb_dialect_test EXCLUDE_FROM_ALL
  mariadb_dialect_test.cc mariadb_dialect_expression_test.cc
  mariadb_dialect_select_test.cc duckdb_time_cast.cc
  ${DUCKDB_STATIC_EXTENSION_LOADER})
duckdb_setup_target(mariadb_dialect_test)
TARGET_INCLUDE_DIRECTORIES(mariadb_dialect_test PRIVATE
  ${DUCKDB_SUBMODULE_DIR}/third_party/utf8proc/include
  ${DUCKDB_SUBMODULE_DIR}/third_party/fmt/include)
TARGET_LINK_LIBRARIES(mariadb_dialect_test PRIVATE duckdb_runtime ${DUCKDB_LIBRARY}
  pthread dl
  -Wl,--wrap=_ZN6duckdb21PEGTransformerFactory26TransformTopLevelStatementERNS_13TokenIteratorERNS_13ParserOptionsERKNS_15CompiledGrammarE)

IF(DUCKDB_UNIT_TESTS)
  ADD_EXECUTABLE(dt_checkpointer_test dt_checkpointer_test.cc)
  SET_TARGET_PROPERTIES(dt_checkpointer_test PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON)
  TARGET_INCLUDE_DIRECTORIES(dt_checkpointer_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  ADD_EXECUTABLE(dt_stage_name_test dt_stage_name_test.cc)
  SET_TARGET_PROPERTIES(dt_stage_name_test PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON)
  ADD_EXECUTABLE(fiber_context_test fiber_context_test.cc fiber_context.cpp)
  SET_TARGET_PROPERTIES(fiber_context_test PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON)
  TARGET_INCLUDE_DIRECTORIES(fiber_context_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  TARGET_COMPILE_OPTIONS(fiber_context_test PRIVATE -Wno-frame-larger-than)
  ADD_EXECUTABLE(dt_native_stage_test dt_native_stage_test.cc dt_native_stage.cc dt_stage_catalog.cc
    ${DUCKDB_STATIC_EXTENSION_LOADER})
  duckdb_setup_target(dt_native_stage_test)
  TARGET_INCLUDE_DIRECTORIES(dt_native_stage_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/common ${PROJECT_SOURCE_DIR}/quack_guard/include)
  TARGET_LINK_LIBRARIES(dt_native_stage_test PRIVATE ${DUCKDB_LIBRARY} pthread dl)
  ADD_EXECUTABLE(dt_copy_size_test dt_copy_size_test.cc dt_copy_size.cc
    ${DUCKDB_STATIC_EXTENSION_LOADER})
  duckdb_setup_target(dt_copy_size_test)
  TARGET_INCLUDE_DIRECTORIES(dt_copy_size_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  TARGET_LINK_LIBRARIES(dt_copy_size_test PRIVATE ${DUCKDB_LIBRARY} pthread dl)
ENDIF()
