add_library_unity(duckdb_optimizer_cbo OBJECT memo.cpp native_operator_view.cpp)
set(ALL_OBJECT_FILES ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_optimizer_cbo> PARENT_SCOPE)
