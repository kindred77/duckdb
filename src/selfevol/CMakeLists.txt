add_library_unity(duckdb_selfevol OBJECT
                  program/program.cpp
                  lowering/filter_lowering.cpp
                  feedback/workload_profile.cpp
                  feedback/computation_pattern.cpp
                  feedback/opportunity.cpp
                  feedback/filter_observation.cpp
                  feedback/projection_observation.cpp
                  runtime/aggregate_experiment.cpp
                  runtime/filter_experiment.cpp
                  runtime/filter_product.cpp
                  runtime/scan_decode.cpp
                  runtime/projection_experiment.cpp)
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_selfevol>
    PARENT_SCOPE)
