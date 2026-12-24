add_library_unity(duckdb_optimizer_cbo_optimizer OBJECT
                  cost_based_optimizer.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_optimizer_cbo_optimizer>
    PARENT_SCOPE)
