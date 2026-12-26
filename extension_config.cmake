# Use the pinned duck_schema submodule as a static extension dependency.
duckdb_extension_load(duck_schema
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}/external/duckdb_schema_management
)

# Extension from this repo
duckdb_extension_load(agent_trace
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
)
