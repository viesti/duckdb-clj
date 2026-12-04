# The Makefile passes CLJ_QUERY_VERSION from git; a cmake run without it gets a dev version
if(NOT CLJ_QUERY_VERSION)
    set(CLJ_QUERY_VERSION v0.1.0-dev)
endif()

duckdb_extension_load(clj_query
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
    EXTENSION_VERSION ${CLJ_QUERY_VERSION}
)
duckdb_extension_statically_link(clj_query)

# the tests and examples use json_object and from_json
duckdb_extension_load(json)
