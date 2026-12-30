# This file is included by DuckDB's build system
duckdb_extension_load(automatio
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
    LOAD_TESTS
)
# Link it into the test program, so that "require automatio" runs the tests and does not skip them
duckdb_extension_statically_link(automatio)
