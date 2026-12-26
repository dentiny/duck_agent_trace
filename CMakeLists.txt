cmake_minimum_required(VERSION 3.15)

set(TARGET_NAME agent_trace)
set(EXTENSION_NAME ${TARGET_NAME}_extension)
set(LOADABLE_EXTENSION_NAME ${TARGET_NAME}_loadable_extension)

project(${TARGET_NAME})

set(CMAKE_CXX_STANDARD
    "17"
    CACHE STRING "C++ standard to enforce")
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Embed paired roll-forward / rollback migration SQL files for duck_schema.
set(EMBEDDED_MIGRATIONS_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/agent_trace_embedded_migrations.hpp")

function(collect_agent_trace_migrations scope_dir var_name out_entries)
  file(GLOB sql_files CONFIGURE_DEPENDS
       "${CMAKE_CURRENT_SOURCE_DIR}/schema/migrations/${scope_dir}/*.sql")
  list(SORT sql_files)
  set_property(
    DIRECTORY
    APPEND
    PROPERTY CMAKE_CONFIGURE_DEPENDS ${sql_files})

  set(entries "")
  foreach(sql_file IN LISTS sql_files)
    get_filename_component(filename "${sql_file}" NAME)
    if(filename MATCHES "^[0-9][0-9][0-9][0-9]\\.rollback\\.sql$")
      continue()
    endif()
    if(NOT filename MATCHES "^([0-9][0-9][0-9][0-9])\\.sql$")
      message(
        FATAL_ERROR
          "Unexpected migration filename in ${scope_dir}: ${filename}")
    endif()
    set(version_str "${CMAKE_MATCH_1}")
    string(REGEX REPLACE "^0+" "" version_num "${version_str}")
    if(version_num STREQUAL "")
      message(FATAL_ERROR "Migration version must be positive: ${filename}")
    endif()

    set(rollback_file
        "${CMAKE_CURRENT_SOURCE_DIR}/schema/migrations/${scope_dir}/${version_str}.rollback.sql"
    )
    if(NOT EXISTS "${rollback_file}")
      message(FATAL_ERROR "Missing rollback migration file: ${rollback_file}")
    endif()

    file(READ "${sql_file}" up_sql)
    file(READ "${rollback_file}" down_sql)
    if(up_sql MATCHES "\\)agent_trace_sql\""
       OR down_sql MATCHES "\\)agent_trace_sql\"")
      message(
        FATAL_ERROR
          "Migration SQL contains C++ raw-string delimiter: ${scope_dir}/${version_str}"
      )
    endif()

    string(
      APPEND
      entries
      "    {${version_num}, \"${scope_dir}/${version_str}\", "
      "R\"agent_trace_sql(${up_sql})agent_trace_sql\", "
      "R\"agent_trace_sql(${down_sql})agent_trace_sql\"},\n")
  endforeach()

  if(NOT entries)
    message(FATAL_ERROR "No numbered migrations found in ${scope_dir}")
  endif()
  set(${out_entries}
      "inline constexpr EmbeddedSchemaMigration ${var_name}[] = {\n${entries}};\n"
      PARENT_SCOPE)
endfunction()

collect_agent_trace_migrations("sync_state" "AGENT_TRACE_SYNC_STATE_MIGRATIONS"
                               sync_state_migration_entries)
collect_agent_trace_migrations("catalog" "AGENT_TRACE_CATALOG_MIGRATIONS"
                               catalog_migration_entries)

file(
  WRITE "${EMBEDDED_MIGRATIONS_HEADER}"
  "#pragma once\n\n"
  "#include <cstdint>\n"
  "#include <string_view>\n\n"
  "namespace duckdb {\n\n"
  "struct EmbeddedSchemaMigration {\n"
  "\tint64_t version;\n"
  "\tstd::string_view description;\n"
  "\tstd::string_view roll_forward_sql;\n"
  "\tstd::string_view rollback_sql;\n"
  "};\n\n"
  "${sync_state_migration_entries}\n"
  "${catalog_migration_entries}\n"
  "} // namespace duckdb\n")

# Embed standalone SQL query templates from sql/*.sql.
set(EMBEDDED_QUERIES_HEADER
    "${CMAKE_CURRENT_BINARY_DIR}/agent_trace_embedded_queries.hpp")

file(GLOB query_sql_files CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/sql/*.sql")
list(SORT query_sql_files)
set_property(
  DIRECTORY
  APPEND
  PROPERTY CMAKE_CONFIGURE_DEPENDS ${query_sql_files})

set(query_entries "")
foreach(sql_file IN LISTS query_sql_files)
  get_filename_component(filename "${sql_file}" NAME)
  if(NOT filename MATCHES "^([a-z0-9_]+)\\.sql$")
    message(FATAL_ERROR "Unexpected SQL query filename: ${filename}")
  endif()
  string(TOUPPER "${CMAKE_MATCH_1}" const_suffix)
  file(READ "${sql_file}" query_sql)
  if(query_sql MATCHES "\\)agent_trace_sql\"")
    message(
      FATAL_ERROR
        "Query SQL contains C++ raw-string delimiter: sql/${filename}")
  endif()
  string(
    APPEND
    query_entries
    "inline constexpr std::string_view AGENT_TRACE_SQL_${const_suffix} =\n"
    "    R\"agent_trace_sql(${query_sql})agent_trace_sql\";\n\n")
endforeach()

file(
  WRITE "${EMBEDDED_QUERIES_HEADER}"
  "#pragma once\n\n"
  "#include <string_view>\n\n"
  "namespace duckdb {\n\n"
  "${query_entries}"
  "} // namespace duckdb\n")

include_directories(
  ${CMAKE_CURRENT_BINARY_DIR} src src/include
  ${CMAKE_SOURCE_DIR}/third_party/mbedtls/include
  ${CMAKE_SOURCE_DIR}/third_party/yyjson/include
  ${DUCKDB_EXTENSION_DUCK_SCHEMA_INCLUDE_PATH})

set(EXTENSION_SOURCES
    src/agent_trace_extension.cpp
    src/harness/antigravity_harness.cpp
    src/harness/claude_code_harness.cpp
    src/harness/codex_harness.cpp
    src/harness/cursor_harness.cpp
    src/harness/generic_jsonl_harness.cpp
    src/harness/jsonl_trace_harness.cpp
    src/json_utils.cpp
    src/schema_migration.cpp
    src/trace_delta_reader.cpp
    src/trace_discovery.cpp
    src/trace_harness_factory.cpp
    src/trace_normalizer.cpp
    src/trace_utils.cpp)

build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES})
build_loadable_extension(${TARGET_NAME} " " ${EXTENSION_SOURCES})

foreach(target ${EXTENSION_NAME} ${LOADABLE_EXTENSION_NAME})
  target_link_libraries(${target} duck_schema_extension duckdb_mbedtls
                        duckdb_yyjson)
endforeach()

install(
  TARGETS ${EXTENSION_NAME}
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
