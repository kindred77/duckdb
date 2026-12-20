duckdb_add_test_bundle(yihudb_selfevol_tests SOURCES filter_baseline.cpp maintenance.cpp
  physical_filter_observation.cpp
  projection_observation.cpp
  fusion.cpp
  workload_coverage.cpp
  workload_inventory.cpp
  opportunity.cpp
  typed_filter.cpp
  kernel_contract.cpp
  checked_cast.cpp
  ../../src/selfevol/maintenance/filter_reference.cpp
  ../../src/selfevol/runtime/kernel_trial.cpp)
if(WIN32)
  link_extension_libraries(yihudb_selfevol_tests_loadable_extension "")
endif()

set(SELFEVOL_LLVM_INCLUDE_DIR "" CACHE PATH "LLVM C headers for the optional filter experiment")
set(SELFEVOL_LLVM_LIBRARY "" CACHE FILEPATH "LLVM C API library for the optional filter experiment")
if(SELFEVOL_LLVM_INCLUDE_DIR OR SELFEVOL_LLVM_LIBRARY)
  if(NOT EXISTS "${SELFEVOL_LLVM_INCLUDE_DIR}/llvm-c/LLJIT.h" OR NOT EXISTS "${SELFEVOL_LLVM_LIBRARY}")
    message(FATAL_ERROR "Set both SELFEVOL_LLVM_INCLUDE_DIR and SELFEVOL_LLVM_LIBRARY")
  endif()
  set(filter_target yihudb_selfevol_tests_loadable_extension)
  target_sources(${filter_target} PRIVATE
    observed_maintenance.cpp
    aggregate_experiment.cpp
    ../../src/selfevol/compiler/llvm/aggregate_compiler.cpp
    experimental_filter.cpp
    experimental_projection.cpp
    ../../src/selfevol/compiler/llvm/projection_compiler.cpp
    set_competition.cpp
    ../../src/selfevol/maintenance/set_cost.cpp
    ../../src/selfevol/catalog/kernel_catalog.cpp
    ../../src/selfevol/maintenance/kernel_evaluation.cpp
    ../../src/selfevol/maintenance/projection_evaluation.cpp
    ../../src/selfevol/compiler/llvm/filter_compiler.cpp)
  target_include_directories(${filter_target} SYSTEM PRIVATE "${SELFEVOL_LLVM_INCLUDE_DIR}")
  target_link_libraries(${filter_target} "${SELFEVOL_LLVM_LIBRARY}")
  target_compile_definitions(${filter_target} PRIVATE SELFEVOL_TEST_LLVM)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND EXISTS "${SELFEVOL_LLVM_INCLUDE_DIR}/llvm/ExecutionEngine/JITLink/JITLinkMemoryManager.h")
    file(STRINGS "${SELFEVOL_LLVM_INCLUDE_DIR}/llvm/Config/llvm-config.h" llvm_major REGEX "^#define LLVM_VERSION_MAJOR 19$")
    if(llvm_major)
      add_executable(selfevol_compiler EXCLUDE_FROM_ALL ../../src/selfevol/compiler/llvm/compiler_worker.cpp
        ../../src/selfevol/compiler/llvm/worker_link.cpp)
      target_include_directories(selfevol_compiler SYSTEM PRIVATE "${SELFEVOL_LLVM_INCLUDE_DIR}")
      set(SELFEVOL_WORKER_LIBRARIES "" CACHE STRING "Optional same-version LLVM component libraries for the isolated worker")
      if(SELFEVOL_WORKER_LIBRARIES)
        target_link_options(selfevol_compiler PRIVATE -Wl,--gc-sections)
        set_target_properties(selfevol_compiler PROPERTIES OUTPUT_NAME selfevol_component_compiler)
        target_link_libraries(selfevol_compiler PRIVATE ${SELFEVOL_WORKER_LIBRARIES})
      else()
        target_link_libraries(selfevol_compiler PRIVATE "${SELFEVOL_LLVM_LIBRARY}")
      endif()
      add_dependencies(${filter_target} selfevol_compiler)
      target_compile_definitions(${filter_target} PRIVATE SELFEVOL_JITLINK_BUDGET
        SELFEVOL_COMPILER_PATH="$<TARGET_FILE:selfevol_compiler>")
      target_sources(${filter_target} PRIVATE ../../src/selfevol/compiler/llvm/compiler_process.cpp)
    endif()
  endif()
endif()
