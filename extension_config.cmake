# Fetch duck_schema via DuckDB's CMake FetchContent integration (no checked-in source/submodule).
duckdb_extension_load(duck_schema
    GIT_URL https://github.com/dentiny/duckdb_schema_management.git
    GIT_TAG 4f4c148553fc345be760938fa3e8da5ac1153365
)

# Extension from this repo
duckdb_extension_load(agent_trace
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
)

# Independent Lance reader for round-trip SQL tests; excluded from production builds.
if(BUILD_UNITTESTS AND NOT MINGW AND NOT WASM_ENABLED)
    duckdb_extension_load(lance
        GIT_URL https://github.com/lance-format/lance-duckdb.git
        GIT_TAG daa5b46291543c42428866989e2704285e9cb8a6
    )
endif()
