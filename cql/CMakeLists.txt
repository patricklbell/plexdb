cmake_minimum_required(VERSION 3.28)

# =============================================================================
# Project setup
# =============================================================================
project(cql)

if(CMAKE_PROJECT_NAME STREQUAL PROJECT_NAME)
  add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../core core)
  add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../support/lexy lexy)
  add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../support/openssl openssl)
  add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../support/sodium sodium)
  add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../support/tracy tracy)
endif()

include(${CMAKE_CURRENT_LIST_DIR}/../cmake/compiler_config.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/../cmake/options.cmake)

option(PLEXDB_CQL_ENABLE_SERVER "Build cql server" ON)

add_subdirectory(test_macros)

# =============================================================================
# Third party dependencies
# =============================================================================
if(NOT TARGET lz4::lz4)
  include(FetchContent)
  FetchContent_Declare(
      lz4
      GIT_REPOSITORY https://github.com/lz4/lz4.git
      GIT_TAG        v1.10.0
      GIT_SHALLOW    TRUE
      SOURCE_SUBDIR  build/cmake
  )
  set(LZ4_BUILD_CLI OFF CACHE BOOL "" FORCE)
  set(LZ4_BUILD_LEGACY_LZ4C OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(lz4)
endif()

# =============================================================================
# Library
# =============================================================================
add_library(plexdb_cql)
add_library(plexdb::cql ALIAS plexdb_cql)

target_compile_features(plexdb_cql PUBLIC cxx_std_23)
set_target_properties(plexdb_cql PROPERTIES POSITION_INDEPENDENT_CODE ON)

target_sources(plexdb_cql
    PUBLIC
        FILE_SET CXX_MODULES TYPE CXX_MODULES
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES
            column_types/column_types.cppm
            column_types/twos_complement.cppm
            column_types/vint.cppm
            column_types/big_int.cppm
            column_types/uuid.cppm
            crc/crc.cppm
            password/password.cppm
            engine/database.cppm
            engine/versions.cppm
            language/language.cppm
            engine/engine.cppm
            engine/tracing.cppm
            engine/execute/ddl.cppm
            engine/execute/describe.cppm
            engine/auth/resource.cppm
            engine/auth/roles.cppm
            engine/auth/authorize.cppm
            engine/auth/role_statements.cppm
            engine/mutation/using_parameters.cppm
            engine/mutation/column_updates.cppm
            engine/mutation/write.cppm
            engine/mutation/conditions.cppm
            engine/mutation/conditional.cppm
            engine/mutation/batch_size.cppm
            engine/mutation/mutation.cppm
            engine/execute/name_resolution.cppm
            engine/storage/indexes.cppm
            prepared/prepared.cppm
            engine/result.cppm
            engine/row_sink.cppm
            engine/plan/values.cppm
            engine/plan/relations.cppm
            engine/plan/insert_plan.cppm
            engine/statement_plan.cppm
            engine/plan/where_checks.cppm
            engine/plan/row_locator.cppm
            engine/plan/selection.cppm
            engine/plan/select_plan.cppm
            engine/plan/mutation_plan.cppm
            engine/execute/select.cppm
            engine/execute/paging.cppm
            language/codec.cppm
            language/column_value.cppm
            engine/execute/evaluator.cppm
            engine/execute/functions.cppm
            engine/execute/arithmetic.cppm
            engine/execute/json.cppm
            engine/execute/value_text.cppm
            engine/execute/literal_widen.cppm
            language/recorded_text.cppm
            language/statements.cppm
            language/term_text.cppm
            language/types.cppm
            engine/schema/schema.cppm
            engine/schema/schema.types.cppm
            engine/schema/store.cppm
            engine/schema/generated/builtin.cppm
            engine/execute/generated_tables.cppm
            engine/storage/row_store.cppm
            engine/storage/partition_tree.cppm
            engine/storage/clustering_compare.cppm
            engine/storage/records.cppm
            engine/storage/row_iterator.cppm
            engine/storage/locator.cppm
            engine/storage/io.codec.cppm
            engine/storage/io.cppm
            engine/storage/io.evaluator.cppm
            column_types/io.cppm
            engine/storage/key.cppm
            engine/storage/row_format.cppm
            engine/storage/rows.cppm
            engine/storage/cells.cppm
            engine/storage/partition.cppm
            engine/storage/token.cppm
            log/log.cppm
            parsers/parsers.cppm
            native/native.cppm
            native/request.cppm
            native/request_slots.cppm
            native/tracing.cppm
            native/secure_transport.cppm
            native/session.cppm
            native/protocol.cppm
            native/auth.cppm
            native/connection.cppm
            native/decode.cppm
            native/framing.cppm
            native/encode.cppm
            third_party/lz4/lz4.cppm
            third_party/murmur3/murmur3.cppm

    PRIVATE
        column_types/column_types.cpp
        column_types/twos_complement.cpp
        column_types/vint.cpp
        column_types/big_int.cpp
        column_types/uuid.cpp
        engine/database.cpp
        engine/engine.cpp
        engine/tracing.cpp
        password/password.cpp
        engine/execute/ddl.cpp
        engine/execute/describe.cpp
        engine/auth/resource.cpp
        engine/auth/roles.cpp
        engine/auth/authorize.cpp
        engine/auth/role_statements.cpp
        engine/mutation/using_parameters.cpp
        engine/mutation/column_updates.cpp
        engine/mutation/write.cpp
        engine/mutation/conditions.cpp
        engine/mutation/conditional.cpp
        engine/mutation/batch_size.cpp
        engine/mutation/mutation.cpp
        engine/execute/name_resolution.cpp
        engine/storage/indexes.cpp
        prepared/prepared.cpp
        engine/result.cpp
        engine/plan/values.cpp
        engine/plan/relations.cpp
        engine/plan/insert_plan.cpp
        engine/statement_plan.cpp
        engine/plan/where_checks.cpp
        engine/plan/row_locator.cpp
        engine/plan/selection.cpp
        engine/plan/select_plan.cpp
        engine/plan/mutation_plan.cpp
        engine/execute/select.cpp
        engine/execute/paging.cpp
        engine/row_sink.cpp
        language/codec.cpp
        language/column_value.cpp
        engine/execute/evaluator.cpp
        engine/execute/functions.cpp
        engine/execute/arithmetic.cpp
        engine/execute/json.cpp
        engine/execute/value_text.cpp
        engine/execute/literal_widen.cpp
        language/recorded_text.cpp
        language/statements.cpp
        language/term_text.cpp
        language/types.cpp
        engine/schema/schema.cpp
        engine/schema/schema.types.cpp
        engine/schema/store.cpp
        engine/execute/generated_tables.cpp
        engine/storage/row_store.cpp
        engine/storage/partition_tree.cpp
        engine/storage/clustering_compare.cpp
        engine/storage/records.cpp
        engine/storage/row_iterator.cpp
        engine/storage/io.codec.cpp
        engine/storage/io.evaluator.cpp
        engine/storage/key.cpp
        engine/storage/locator.cpp
        engine/storage/row_format.cpp
        engine/storage/rows.cpp
        engine/storage/cells.cpp
        engine/storage/elements.cpp
        engine/storage/partition.cpp
        engine/storage/token.cpp
        log/log.cpp
        parsers/parsers.cpp
        native/native.cpp
        native/request.cpp
        native/request_slots.cpp
        native/tracing.cpp
        native/secure_transport.cpp
        native/session.cpp
        native/auth.cpp
        native/decode.cpp
        native/framing.cpp
        native/encode.cpp
        third_party/lz4/lz4.cpp
        third_party/murmur3/murmur3.c
)

# Vendored Murmur3 (PeterScott/murmur3) is plain C; isolate it from the C++
# warning set the rest of the library uses.
set_source_files_properties(third_party/murmur3/murmur3.c PROPERTIES
    LANGUAGE C
    COMPILE_OPTIONS "-Wno-implicit-fallthrough;-Wno-unused-variable;-Wno-unused-but-set-variable"
)

target_link_libraries(plexdb_cql
    PUBLIC
        plexdb::core
        plexdb::support::openssl
    PRIVATE
        plexdb::compiler_config
        plexdb::core::macros
        plexdb::support::lexy
        plexdb::support::sodium
        plexdb::support::tracy
        foonathan::lexy::core # @note pulled in by support
        foonathan::lexy::ext
        lz4_static
)

# =============================================================================
# Executables
# =============================================================================
if(PLEXDB_CQL_ENABLE_SERVER)
  add_executable(plexdb_cql_server)

  target_sources(plexdb_cql_server
        PRIVATE
            entry/main.cpp
    )

  target_link_libraries(plexdb_cql_server
        PRIVATE
            plexdb::compiler_config
            plexdb::core::macros
            plexdb::cql
            plexdb::support::tracy
    )
endif()

# =============================================================================
# Tests
# =============================================================================
if(PLEXDB_ENABLE_TESTS)
  find_package(Catch2 3.13.0 QUIET)
  if(NOT TARGET Catch2::Catch2WithMain)
    include(FetchContent)
    FetchContent_Declare(
        Catch2
        GIT_REPOSITORY https://github.com/catchorg/Catch2.git
        GIT_TAG        v3.13.0
    )
    FetchContent_MakeAvailable(Catch2)
  endif()

  add_executable(cql_tests)

  file(GLOB_RECURSE CQL_TEST_SOURCES CONFIGURE_DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/**/*.test.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/../core/test/*.test.cpp"
  )
  file(GLOB_RECURSE CQL_TEST_MODULE_SOURCES CONFIGURE_DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/**/*.test.cppm"
      "${CMAKE_CURRENT_SOURCE_DIR}/../core/test/*.test.cppm"
  )
  target_sources(cql_tests
      PRIVATE
          ${CQL_TEST_SOURCES}
      PUBLIC
          FILE_SET CXX_MODULES TYPE CXX_MODULES
          BASE_DIRS
              ${CMAKE_CURRENT_SOURCE_DIR}
              ${CMAKE_CURRENT_SOURCE_DIR}/../core
          FILES
              ${CQL_TEST_MODULE_SOURCES}
  )

  target_link_libraries(cql_tests
      PRIVATE
          plexdb::compiler_config
          plexdb::core::macros
          plexdb::core::plugin_abi
          plexdb::core::test_macros
          cql::test_macros
          stdc++exp # std::stacktrace may require linking experimental c++ library
          plexdb::cql
          Catch2::Catch2WithMain
  )

  if(PLEXDB_ENABLE_TLS)
    target_compile_definitions(cql_tests PRIVATE PLEXDB_ENABLE_TLS=1)
    target_link_libraries(cql_tests PRIVATE OpenSSL::SSL)
  endif()
endif()
