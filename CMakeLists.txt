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

# Build the Rust FFI staticlib (`agent-trace-tail` + `agent-trace-core` +
# `agent-trace-lance`).
find_program(CARGO_EXECUTABLE cargo REQUIRED)
set(PROTOC_HINTS)
foreach(triplet_var VCPKG_HOST_TRIPLET VCPKG_TARGET_TRIPLET)
  if(DEFINED VCPKG_INSTALLED_DIR AND DEFINED ${triplet_var})
    list(APPEND PROTOC_HINTS
         "${VCPKG_INSTALLED_DIR}/${${triplet_var}}/tools/protobuf")
  endif()
endforeach()
find_program(PROTOC_EXECUTABLE protoc HINTS ${PROTOC_HINTS} REQUIRED)

set(AGENT_TRACE_RUST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/rust/agent_trace_ffi")
set(AGENT_TRACE_CARGO_TARGET_DIR "${CMAKE_CURRENT_BINARY_DIR}/cargo-target")
set(AGENT_TRACE_RUST_LIB_DIR "${AGENT_TRACE_CARGO_TARGET_DIR}")
set(AGENT_TRACE_RUST_TARGET_FLAG)
if(DEFINED Rust_CARGO_TARGET AND NOT "${Rust_CARGO_TARGET}" STREQUAL "")
  set(AGENT_TRACE_RUST_TARGET_FLAG "--target=${Rust_CARGO_TARGET}")
  set(AGENT_TRACE_RUST_LIB_DIR
      "${AGENT_TRACE_RUST_LIB_DIR}/${Rust_CARGO_TARGET}")
endif()

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
  set(AGENT_TRACE_CARGO_PROFILE "debug")
  set(AGENT_TRACE_CARGO_FLAGS "")
else()
  set(AGENT_TRACE_CARGO_PROFILE "release")
  set(AGENT_TRACE_CARGO_FLAGS "--release")
endif()

if(WIN32)
  set(AGENT_TRACE_RUST_LIB
      "${AGENT_TRACE_RUST_LIB_DIR}/${AGENT_TRACE_CARGO_PROFILE}/agent_trace_ffi.lib"
  )
else()
  set(AGENT_TRACE_RUST_LIB
      "${AGENT_TRACE_RUST_LIB_DIR}/${AGENT_TRACE_CARGO_PROFILE}/libagent_trace_ffi.a"
  )
endif()

file(
  GLOB_RECURSE
  AGENT_TRACE_RUST_SOURCES
  CONFIGURE_DEPENDS
  "${AGENT_TRACE_RUST_DIR}/Cargo.toml"
  "${AGENT_TRACE_RUST_DIR}/Cargo.lock"
  "${AGENT_TRACE_RUST_DIR}/src/*.rs"
  "${AGENT_TRACE_RUST_DIR}/include/*.h"
  "${AGENT_TRACE_RUST_DIR}/ui/*")

add_custom_command(
  OUTPUT "${AGENT_TRACE_RUST_LIB}"
  COMMAND
    ${CMAKE_COMMAND} -E env "CARGO_TARGET_DIR=${AGENT_TRACE_CARGO_TARGET_DIR}"
    "PROTOC=${PROTOC_EXECUTABLE}" "${CARGO_EXECUTABLE}" build --locked --lib
    ${AGENT_TRACE_CARGO_FLAGS} ${AGENT_TRACE_RUST_TARGET_FLAG} --manifest-path
    "${AGENT_TRACE_RUST_DIR}/Cargo.toml"
  DEPENDS ${AGENT_TRACE_RUST_SOURCES}
  WORKING_DIRECTORY "${AGENT_TRACE_RUST_DIR}"
  COMMENT
    "Building Rust staticlib agent_trace_ffi (${AGENT_TRACE_CARGO_PROFILE})"
  VERBATIM)

add_custom_target(agent_trace_ffi_build DEPENDS "${AGENT_TRACE_RUST_LIB}")

set(AGENT_TRACE_RUST_SYS_LIBS "")
if(APPLE)
  list(
    APPEND
    AGENT_TRACE_RUST_SYS_LIBS
    "-framework Security"
    "-framework SystemConfiguration"
    "-framework CoreFoundation"
    iconv
    resolv)
elseif(WIN32)
  list(
    APPEND
    AGENT_TRACE_RUST_SYS_LIBS
    ws2_32
    userenv
    bcrypt
    ntdll
    advapi32)
else()
  list(APPEND AGENT_TRACE_RUST_SYS_LIBS pthread dl m resolv)
endif()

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
        FATAL_ERROR "Unexpected migration filename in ${scope_dir}: ${filename}"
      )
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
    if(up_sql MATCHES "\\)agent_trace_sql\"" OR down_sql MATCHES
                                                "\\)agent_trace_sql\"")
      message(
        FATAL_ERROR
          "Migration SQL contains C++ raw-string delimiter: ${scope_dir}/${version_str}"
      )
    endif()

    string(
      APPEND entries "    {${version_num}, \"${scope_dir}/${version_str}\", "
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
      FATAL_ERROR "Query SQL contains C++ raw-string delimiter: sql/${filename}"
    )
  endif()
  string(APPEND query_entries
         "inline constexpr std::string_view AGENT_TRACE_SQL_${const_suffix} =\n"
         "    R\"agent_trace_sql(${query_sql})agent_trace_sql\";\n\n")
endforeach()

file(WRITE "${EMBEDDED_QUERIES_HEADER}"
     "#pragma once\n\n" "#include <string_view>\n\n" "namespace duckdb {\n\n"
     "${query_entries}" "} // namespace duckdb\n")

include_directories(
  ${CMAKE_CURRENT_BINARY_DIR} src src/include "${AGENT_TRACE_RUST_DIR}/include"
  ${DUCKDB_EXTENSION_DUCK_SCHEMA_INCLUDE_PATH})

set(EXTENSION_SOURCES
    src/agent_trace_extension.cpp
    src/rust_ffi.cpp
    src/schema_migration.cpp
    src/scoped_transaction.cpp
    src/secret_resolver.cpp
    src/trace_state_store.cpp
    src/trace_subscription.cpp
    src/trace_sync.cpp
    src/trace_ui.cpp
    src/trace_utils.cpp
    src/trace_worker.cpp)

build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES})
build_loadable_extension(${TARGET_NAME} " " ${EXTENSION_SOURCES})

foreach(target ${EXTENSION_NAME} ${LOADABLE_EXTENSION_NAME})
  add_dependencies(${target} agent_trace_ffi_build)
  target_link_libraries(${target} duck_schema_extension
                        "${AGENT_TRACE_RUST_LIB}" ${AGENT_TRACE_RUST_SYS_LIBS})
endforeach()

install(
  TARGETS ${EXTENSION_NAME}
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
