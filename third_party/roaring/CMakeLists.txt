add_library(duckdb_roaring STATIC
  src/isadetection.c
  src/array_util.c
  src/bitset_util.c
  src/art/art.c
  src/bitset.c
  src/containers/array.c
  src/containers/bitset.c
  src/containers/containers.c
  src/containers/convert.c
  src/containers/mixed_intersection.c
  src/containers/mixed_union.c
  src/containers/mixed_equal.c
  src/containers/mixed_subset.c
  src/containers/mixed_negation.c
  src/containers/mixed_xor.c
  src/containers/mixed_andnot.c
  src/containers/run.c
  src/memory.c
  src/roaring.c
  src/roaring64.c
  src/roaring_priority_queue.c
  src/roaring_array.c
)
target_include_directories(duckdb_roaring PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(duckdb_roaring PRIVATE c_std_11)
set_target_properties(duckdb_roaring PROPERTIES POSITION_INDEPENDENT_CODE ON)
