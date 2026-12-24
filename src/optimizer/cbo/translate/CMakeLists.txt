add_library_unity(
  duckdb_optimizer_cbo_translate
  OBJECT
  access_execution.cpp
  aggregate_execution.cpp
  hash_join_execution.cpp
  join_execution.cpp
  order_execution.cpp
  physical_plan_seal.cpp
  pipeline_execution.cpp
  published_execution.cpp
  scope_execution.cpp
  set_execution.cpp
  statement_execution.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_optimizer_cbo_translate>
    PARENT_SCOPE)
