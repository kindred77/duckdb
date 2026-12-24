add_library_unity(duckdb_optimizer_cbo_metadata OBJECT cost_metadata.cpp
                  statistics_provider.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_optimizer_cbo_metadata>
    PARENT_SCOPE)
