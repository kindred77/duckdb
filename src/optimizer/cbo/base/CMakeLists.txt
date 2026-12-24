add_library_unity(duckdb_optimizer_cbo_base OBJECT native_filter_properties.cpp
                  properties.cpp unique_keys.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_optimizer_cbo_base>
    PARENT_SCOPE)
