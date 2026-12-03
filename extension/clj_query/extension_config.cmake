duckdb_extension_load(clj_query
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
    EXTENSION_VERSION v0.1.0
)
duckdb_extension_statically_link(clj_query)
