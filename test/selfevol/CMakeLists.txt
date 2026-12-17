duckdb_add_test_bundle(yihudb_selfevol_tests SOURCES filter_baseline.cpp maintenance.cpp
  ../../src/selfevol/feedback/workload_profile.cpp
  ../../src/selfevol/runtime/kernel_trial.cpp
  ../../src/selfevol/program/program.cpp
  ../../src/selfevol/lowering/filter_lowering.cpp)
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
    ../../src/selfevol/catalog/kernel_catalog.cpp
    ../../src/selfevol/maintenance/kernel_evaluation.cpp
    ../../src/selfevol/compiler/llvm/filter_compiler.cpp)
  target_include_directories(${filter_target} SYSTEM PRIVATE "${SELFEVOL_LLVM_INCLUDE_DIR}")
  target_link_libraries(${filter_target} "${SELFEVOL_LLVM_LIBRARY}")
  target_compile_definitions(${filter_target} PRIVATE SELFEVOL_TEST_LLVM)
endif()
