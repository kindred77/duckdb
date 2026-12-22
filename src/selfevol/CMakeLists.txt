add_custom_target(duckdb_selfevol_check
                  COMMAND ${CMAKE_COMMAND} -P "${CMAKE_CURRENT_SOURCE_DIR}/check_dependencies.cmake"
                  VERBATIM)

add_library_unity(duckdb_selfevol OBJECT
                  program/program.cpp
                  suboperator/signature.cpp
                  program/projection_program.cpp
                  lowering/filter_lowering.cpp
                  lowering/projection_lowering.cpp
                  feedback/workload_profile.cpp
                  feedback/computation_pattern.cpp
                  discovery/opportunity.cpp
                  discovery/native_hotspots.cpp
                  feedback/filter_observation.cpp
                  feedback/projection_observation.cpp
                  runtime/aggregate_experiment.cpp
                  runtime/aggregate_partial.cpp
                  runtime/group_keys.cpp
                  runtime/group_update.cpp
                  runtime/key_encoding.cpp
                  runtime/count_dispatch.cpp
                  runtime/dictionary_selection.cpp
                  runtime/scan_selection.cpp
                  integration/scan_observation.cpp
                  integration/filter_binding.cpp
                  integration/filter_product.cpp
                  integration/projection_binding.cpp
                  runtime/scan_decode.cpp
                  runtime/text_match.cpp
                  runtime/projection_experiment.cpp)
add_dependencies(duckdb_selfevol duckdb_selfevol_check)
if(BUILD_UNITTESTS AND ENABLE_UNITTEST_CPP_TESTS)
  target_compile_definitions(duckdb_selfevol PRIVATE SELFEVOL_TEST_HOOKS)
endif()
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_selfevol>
    PARENT_SCOPE)

# Keep the engine objects above in DuckDB. Optional consumers link the same
# support and compiler libraries without compiling a second copy of the engine.
add_library(duckdb_selfevol_support STATIC
            evaluation/filter_reference.cpp
            runtime/kernel_trial.cpp)
add_dependencies(duckdb_selfevol_support duckdb_selfevol_check)
if(WIN32)
  target_compile_definitions(duckdb_selfevol_support PRIVATE DUCKDB_STATIC_BUILD)
endif()

set(SELFEVOL_LLVM_INCLUDE_DIR "" CACHE PATH "LLVM headers for SelfEvolution")
set(SELFEVOL_LLVM_LIBRARY "" CACHE FILEPATH "LLVM C API library for SelfEvolution")
if(SELFEVOL_LLVM_INCLUDE_DIR OR SELFEVOL_LLVM_LIBRARY)
  if(NOT EXISTS "${SELFEVOL_LLVM_INCLUDE_DIR}/llvm-c/LLJIT.h" OR
     NOT EXISTS "${SELFEVOL_LLVM_LIBRARY}" OR IS_DIRECTORY "${SELFEVOL_LLVM_LIBRARY}")
    message(FATAL_ERROR "Set both SELFEVOL_LLVM_INCLUDE_DIR and SELFEVOL_LLVM_LIBRARY")
  endif()
  file(STRINGS "${SELFEVOL_LLVM_INCLUDE_DIR}/llvm-c/Orc.h" context_transfer
       REGEX "LLVMOrcCreateNewThreadSafeContextFromLLVMContext")
  set(selfevol_region_sources
      compiler/llvm/region_request.cpp
      compiler/llvm/region_scalar.cpp
      compiler/llvm/region_probe.cpp
      compiler/llvm/region_selection.cpp
      compiler/llvm/region_emitter.cpp
  )
  add_library(duckdb_selfevol_llvm STATIC
              ${selfevol_region_sources}
              compiler/llvm/image_cache.cpp
              compiler/llvm/aggregate_compiler.cpp
              compiler/llvm/projection_compiler.cpp
              compiler/llvm/filter_compiler.cpp
              evaluation/set_cost.cpp
              maintenance/run_maintenance.cpp
              maintenance/automatic_maintenance.cpp
              evaluation/candidate_evaluation.cpp
              evaluation/kernel_evaluation.cpp
              evaluation/projection_evaluation.cpp
              evaluation/projection_reference.cpp
              integration/maintenance_binding.cpp
              catalog/kernel_catalog.cpp)
  if(WIN32)
    target_compile_definitions(duckdb_selfevol_llvm PRIVATE DUCKDB_STATIC_BUILD)
  endif()
  if(context_transfer)
    target_compile_definitions(duckdb_selfevol_llvm PUBLIC SELFEVOL_LLVM_CONTEXT_TRANSFER)
  endif()
  target_include_directories(duckdb_selfevol_llvm SYSTEM PRIVATE "${SELFEVOL_LLVM_INCLUDE_DIR}")
  target_link_libraries(duckdb_selfevol_llvm PUBLIC duckdb_selfevol_support PRIVATE "${SELFEVOL_LLVM_LIBRARY}")
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND EXISTS "${SELFEVOL_LLVM_INCLUDE_DIR}/llvm/ExecutionEngine/JITLink/JITLinkMemoryManager.h")
    file(STRINGS "${SELFEVOL_LLVM_INCLUDE_DIR}/llvm/Config/llvm-config.h" llvm_major REGEX "^#define LLVM_VERSION_MAJOR 19$")
    if(llvm_major)
      add_executable(selfevol_compiler EXCLUDE_FROM_ALL compiler/llvm/compiler_worker.cpp
        compiler/llvm/worker_link.cpp ${selfevol_region_sources})
      target_include_directories(selfevol_compiler SYSTEM PRIVATE "${SELFEVOL_LLVM_INCLUDE_DIR}")
      set(SELFEVOL_WORKER_LIBRARIES "" CACHE STRING "Optional same-version LLVM component libraries for the isolated worker")
      if(SELFEVOL_WORKER_LIBRARIES)
        target_link_options(selfevol_compiler PRIVATE -Wl,--gc-sections)
        set_target_properties(selfevol_compiler PROPERTIES OUTPUT_NAME selfevol_component_compiler)
        target_link_libraries(selfevol_compiler PRIVATE ${SELFEVOL_WORKER_LIBRARIES})
      else()
        target_link_libraries(selfevol_compiler PRIVATE "${SELFEVOL_LLVM_LIBRARY}")
      endif()
      add_dependencies(duckdb_selfevol_llvm selfevol_compiler)
      target_compile_definitions(duckdb_selfevol_llvm PUBLIC SELFEVOL_JITLINK_BUDGET PRIVATE
        SELFEVOL_COMPILER_PATH="$<TARGET_FILE:selfevol_compiler>")
      target_sources(duckdb_selfevol_llvm PRIVATE compiler/llvm/compiler_process.cpp)
    endif()
  endif()
endif()

# The connection API is linked once, with a native observation-only fallback.
if(TARGET duckdb_selfevol_llvm)
  target_sources(duckdb_selfevol_llvm PRIVATE integration/session.cpp)
  target_compile_definitions(duckdb_selfevol_llvm PRIVATE SELFEVOL_SESSION_LLVM)
else()
  target_sources(duckdb_selfevol_support PRIVATE integration/session.cpp)
endif()
