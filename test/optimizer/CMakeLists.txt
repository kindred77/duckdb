add_library_unity(
  test_optimizer
  OBJECT
  aggregate_rewrite.cpp
  aggregate_statistics.cpp
  bound_function_identity.cpp
  bounded_partition_statistics.cpp
  build_probe_side_optimizer.cpp
  column_binding_rewrite.cpp
  common_subplan.cpp
  common_subplan_nonserializable.cpp
  dynamic_filter_groups.cpp
  expression_type_serialization.cpp
  filter_combiner.cpp
  filter_pushdown_alias.cpp
  filter_pushdown_existing_filters.cpp
  filter_pushdown_join_projection.cpp
  function_invocation_serialization.cpp
  join_filter_optimizer_hooks.cpp
  join_order_conflict_detector.cpp
  join_order_enumeration.cpp
  join_order_linearized.cpp
  logical_plan_verification.cpp
  multi_file_metadata.cpp
  multi_file_repeatability.cpp
  partition_filter_statistics.cpp
  physical_plan_properties.cpp
  relation_statistics.cpp
  remove_unused_columns.cpp
  runtime_filter_schedule.cpp
  source_cardinality_bounds.cpp
  unchecked_cast.cpp
  union_alls.cpp)

add_library_unity(test_cbo_memo OBJECT cbo_memo.cpp)
add_library_unity(test_cbo_scheduler OBJECT cbo_scheduler.cpp)
add_library_unity(test_cbo_rules OBJECT cbo_rules.cpp)
add_library_unity(test_cbo_aggregate OBJECT cbo_aggregate.cpp)
add_library_unity(test_cbo_candidate_plan OBJECT cbo_candidate_plan.cpp)
add_library_unity(test_cbo_fragments OBJECT cbo_fragments.cpp)
add_library_unity(test_cbo_native_rules OBJECT cbo_native_rules.cpp)
add_library_unity(test_cbo_join_rules OBJECT cbo_join_rules.cpp)
add_library_unity(test_cbo_extraction OBJECT cbo_extraction.cpp)
add_library_unity(test_cbo_sql_driver OBJECT cbo_sql_driver.cpp)
add_library_unity(test_cbo_properties OBJECT cbo_properties.cpp)
add_library_unity(test_cbo_statistics OBJECT cbo_statistics.cpp)
add_library_unity(test_cbo_cost_search OBJECT cbo_cost_search.cpp)
add_library_unity(test_cbo_search_engine OBJECT cbo_search_engine.cpp)
add_library_unity(test_cbo_physical_builder OBJECT cbo_physical_builder.cpp)
add_library_unity(test_cbo_physical_candidates OBJECT
                  cbo_physical_candidates.cpp)
add_library_unity(test_cbo_plan_selection OBJECT cbo_plan_selection.cpp)
add_library_unity(test_cbo_binary_publication OBJECT cbo_binary_publication.cpp)
add_library_unity(test_cbo_optimizer OBJECT cbo_optimizer.cpp)
add_library_unity(test_cbo_top_key_filter OBJECT cbo_top_key_filter.cpp)
add_library_unity(test_cbo_client OBJECT cbo_client.cpp)

set(UNITTEST_OBJECT_FILES
    ${UNITTEST_OBJECT_FILES}
    $<TARGET_OBJECTS:test_cbo_memo>
    $<TARGET_OBJECTS:test_cbo_scheduler>
    $<TARGET_OBJECTS:test_cbo_rules>
    $<TARGET_OBJECTS:test_cbo_aggregate>
    $<TARGET_OBJECTS:test_cbo_candidate_plan>
    $<TARGET_OBJECTS:test_cbo_fragments>
    $<TARGET_OBJECTS:test_cbo_native_rules>
    $<TARGET_OBJECTS:test_cbo_join_rules>
    $<TARGET_OBJECTS:test_cbo_extraction>
    $<TARGET_OBJECTS:test_cbo_sql_driver>
    $<TARGET_OBJECTS:test_cbo_properties>
    $<TARGET_OBJECTS:test_cbo_statistics>
    $<TARGET_OBJECTS:test_cbo_cost_search>
    $<TARGET_OBJECTS:test_cbo_search_engine>
    $<TARGET_OBJECTS:test_cbo_physical_builder>
    $<TARGET_OBJECTS:test_cbo_physical_candidates>
    $<TARGET_OBJECTS:test_cbo_plan_selection>
    $<TARGET_OBJECTS:test_cbo_binary_publication>
    $<TARGET_OBJECTS:test_cbo_optimizer>
    $<TARGET_OBJECTS:test_cbo_top_key_filter>
    $<TARGET_OBJECTS:test_cbo_client>)

set(UNITTEST_OBJECT_FILES
    ${UNITTEST_OBJECT_FILES} $<TARGET_OBJECTS:test_optimizer>
    PARENT_SCOPE)
