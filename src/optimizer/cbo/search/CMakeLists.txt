add_library_unity(
  duckdb_optimizer_cbo_search OBJECT memo.cpp memo_expression_handle.cpp
  memo_search.cpp search_scheduler.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_optimizer_cbo_search>
    PARENT_SCOPE)
