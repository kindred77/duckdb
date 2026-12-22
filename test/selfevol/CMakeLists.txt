duckdb_add_test_bundle(yihudb_selfevol_tests SOURCES session.cpp filter_baseline.cpp maintenance.cpp
  physical_filter_observation.cpp
  projection_observation.cpp
  fusion.cpp
  workload_coverage.cpp
  workload_inventory.cpp
  opportunity.cpp
  typed_filter.cpp
  kernel_contract.cpp
  checked_cast.cpp)
set(selfevol_tests yihudb_selfevol_tests_loadable_extension)
if(WIN32)
  link_extension_libraries(${selfevol_tests} "")
endif()

if(TARGET duckdb_selfevol_llvm)
  target_sources(${selfevol_tests} PRIVATE
    llvm_backend.cpp
    observed_maintenance.cpp
    aggregate_experiment.cpp
    experimental_filter.cpp
    experimental_projection.cpp
    set_competition.cpp)
  # White-box emitter tests include private LLVM headers.
  target_include_directories(${selfevol_tests} SYSTEM PRIVATE "${SELFEVOL_LLVM_INCLUDE_DIR}")
  target_link_libraries(${selfevol_tests} duckdb_selfevol_llvm)
  target_compile_definitions(${selfevol_tests} PRIVATE SELFEVOL_TEST_LLVM)
else()
  target_link_libraries(${selfevol_tests} duckdb_selfevol_support)
endif()
