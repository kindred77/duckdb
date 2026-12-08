#pragma once

#include "duckdb/parser/parsed_data/sample_options.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {
class ClientContext;
class PhysicalOperator;
class PhysicalPlanGenerator;

enum class NativeSampleLimitMode : uint8_t { NONE, BATCH, STREAMING_ORDERED, STREAMING_PARALLEL };

struct NativeSamplePlan {
	unique_ptr<SampleOptions> options;
	NativeSampleLimitMode limit_mode = NativeSampleLimitMode::NONE;
	idx_t row_limit = 0;
	//! Native EstimateCardinality of the selected input, separate from cost selectivity.
	idx_t input_cardinality = 0;
	bool scan_pushdown = false;
	NativeSamplePlan Copy() const;
};

class NativeSampleRecipe {
public:
	explicit NativeSampleRecipe(NativeSamplePlan plan_p) : plan(std::move(plan_p)) {
	}
	NativeSamplePlan Copy() const {
		return plan.Copy();
	}

private:
	NativeSamplePlan plan;
};

//! Eager allocation lower bound and retained-state estimate, not a spill guarantee.
struct NativeSampleMemory {
	double initial_bytes = 0;
	double peak_bytes = 0;
};
NativeSampleMemory DescribeNativeSampleMemory(const NativeSamplePlan &plan, double input_rows, double row_width,
                                              idx_t columns, idx_t threads, bool empty_proven);

//! Describes sampling without physical operators, execution state or random draws.
NativeSamplePlan CreateNativeSamplePlan(SampleOptions &options, idx_t child_cardinality, bool preserve_order,
                                        bool batch_index);
//! Builds the frozen lowering after validating actual child capabilities.
PhysicalOperator &BuildNativeSamplePlan(ClientContext &context, PhysicalPlanGenerator &generator,
                                        PhysicalOperator &child, NativeSamplePlan plan, idx_t estimated_cardinality);
} // namespace duckdb
