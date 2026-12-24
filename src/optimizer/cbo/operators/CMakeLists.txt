add_library_unity(duckdb_optimizer_cbo_operators OBJECT
                  native_implementation.cpp native_operator_view.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_optimizer_cbo_operators>
    PARENT_SCOPE)
