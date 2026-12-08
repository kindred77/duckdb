#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/execution/reservoir_sample.hpp"
#include <cmath>
#include <limits>
#include "duckdb/execution/sample_plan.hpp"
#include "duckdb/execution/operator/helper/physical_limit.hpp"
#include "duckdb/execution/operator/helper/physical_streaming_limit.hpp"
#include "duckdb/execution/operator/helper/physical_reservoir_sample.hpp"
#include "duckdb/execution/operator/helper/physical_streaming_sample.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/operator/logical_sample.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/random_engine.hpp"
#include "duckdb/common/exception/parser_exception.hpp"

namespace duckdb {
namespace {
void ValidateNativeSampleOptions(const SampleOptions &options) {
	options.Verify();
	switch (options.method) {
	case SampleMethod::RESERVOIR_SAMPLE:
	case SampleMethod::SYSTEM_SAMPLE:
		return;
	case SampleMethod::BERNOULLI_SAMPLE:
		if (!options.is_percentage) {
			throw ParserException("Sample method %s cannot be used with a discrete sample count, either switch to "
			                      "reservoir sampling or use a sample_size",
			                      EnumUtil::ToString(options.method));
		}
		return;
	default:
		throw InternalException("Unimplemented sample method");
	}
}

NativeSampleLimitMode SelectNativeSampleLimitMode(bool preserve_order, bool batch_index) {
	if (!preserve_order) {
		return NativeSampleLimitMode::STREAMING_PARALLEL;
	}
	return batch_index ? NativeSampleLimitMode::BATCH : NativeSampleLimitMode::STREAMING_ORDERED;
}
} // namespace

NativeSampleMemory DescribeNativeSampleMemory(const NativeSamplePlan &plan, double input_rows, double row_width,
                                              idx_t columns, idx_t threads, bool empty_proven) {
	if (!plan.options || !std::isfinite(input_rows) || input_rows < 0 || !std::isfinite(row_width) || row_width < 0 ||
	    !threads) {
		throw InvalidInputException("Invalid native SAMPLE memory description");
	}
	ValidateNativeSampleOptions(*plan.options);
	auto cap = [](double value) {
		return MinValue(std::numeric_limits<double>::max(), value);
	};
	NativeSampleMemory result;
	auto &options = *plan.options;
	if (options.method != SampleMethod::RESERVOIR_SAMPLE) {
		result.peak_bytes = double(threads) * (plan.scan_pushdown ? sizeof(RandomEngine) + 2 * sizeof(idx_t)
		                                                          : PhysicalStreamingSample::GetStateSize());
		if (options.method == SampleMethod::BERNOULLI_SAMPLE || !options.is_percentage) {
			result.peak_bytes = cap(result.peak_bytes + double(threads) * STANDARD_VECTOR_SIZE * sizeof(sel_t));
		}
		if (plan.limit_mode == NativeSampleLimitMode::BATCH) {
			result.peak_bytes =
			    cap(result.peak_bytes +
			        2 * (MinValue(input_rows, double(plan.row_limit)) + double(threads) * STANDARD_VECTOR_SIZE) *
			            row_width);
		}
		return result;
	}
	result.initial_bytes = double(PhysicalReservoirSample::GetStateSize());
	const bool nonzero = options.is_percentage ? options.sample_size.GetValue<double>() > 0
	                                           : options.sample_size.GetValue<int64_t>() > 0;
	if (!nonzero) {
		result.peak_bytes = result.initial_bytes;
		return result;
	}
	auto count = options.is_percentage
	                 ? ReservoirSamplePercentage::GetInitialSampleSize(options.sample_size.GetValue<double>())
	                 : options.sample_size.GetValue<idx_t>();
	auto selection = double(MaxValue<idx_t>(count, 1)) * sizeof(sel_t);
	auto sample_state = double(sizeof(ReservoirSample) + sizeof(BaseReservoirSampling));
	result.initial_bytes = cap(result.initial_bytes + sample_state + selection);
	if (options.is_percentage) {
		result.initial_bytes =
		    cap(result.initial_bytes + sizeof(ReservoirSamplePercentage) + sizeof(BaseReservoirSampling));
	}
	result.peak_bytes = result.initial_bytes;
	if (empty_proven) {
		return result;
	}
	auto capacity = double(ReservoirSample::GetChunkCapacity(count));
	auto payload = cap(capacity * (row_width + double(columns) / 8.0));
	if (!options.is_percentage && input_rows <= double(count)) {
		auto scratch = double(STANDARD_VECTOR_SIZE) * (row_width + 2 * sizeof(sel_t));
		result.peak_bytes = cap(result.initial_bytes + cap(payload + scratch));
		return result;
	}
	auto weights = double(count) * 4 * sizeof(std::pair<double, idx_t>);
	auto blocks = options.is_percentage
	                  ? std::floor(input_rows / double(ReservoirSamplePercentage::GetReservoirThreshold())) + 2
	                  : 2.0;
	result.peak_bytes = cap(result.initial_bytes + cap(blocks * cap(sample_state + selection + payload + weights)));
	return result;
}

NativeSamplePlan NativeSamplePlan::Copy() const {
	if (!options) {
		throw InternalException("Native SAMPLE recipe has no options");
	}
	NativeSamplePlan result;
	result.options = options->Copy();
	result.limit_mode = limit_mode;
	result.row_limit = row_limit;
	result.input_cardinality = input_cardinality;
	result.scan_pushdown = scan_pushdown;
	return result;
}

NativeSamplePlan CreateNativeSamplePlan(SampleOptions &options, idx_t child_cardinality, bool preserve_order,
                                        bool batch_index) {
	ValidateNativeSampleOptions(options);
	NativeSamplePlan result;
	result.options = options.Copy();
	result.input_cardinality = child_cardinality;
	if (options.method == SampleMethod::SYSTEM_SAMPLE && !options.is_percentage) {
		result.row_limit = idx_t(options.sample_size.GetValue<int64_t>());
		result.options->sample_rate =
		    child_cardinality > 0 ? double(result.row_limit) / double(child_cardinality) : 1.0;
		result.limit_mode = SelectNativeSampleLimitMode(preserve_order, batch_index);
	}
	return result;
}

PhysicalOperator &BuildNativeSamplePlan(ClientContext &context, PhysicalPlanGenerator &generator,
                                        PhysicalOperator &child, NativeSamplePlan plan, idx_t estimated_cardinality) {
	if (!plan.options) {
		throw InternalException("Native SAMPLE recipe has no options");
	}
	ValidateNativeSampleOptions(*plan.options);
	if (plan.scan_pushdown) {
		if (plan.options->method != SampleMethod::SYSTEM_SAMPLE ||
		    Optimizer::OptimizerDisabled(context, OptimizerType::SAMPLING_PUSHDOWN) ||
		    child.type != PhysicalOperatorType::TABLE_SCAN) {
			throw InternalException("Native sampling scan recipe is no longer supported");
		}
		auto &scan = child.Cast<PhysicalTableScan>();
		if (!scan.function.sampling_pushdown || (scan.table_filters && scan.table_filters->HasFilters()) ||
		    scan.dynamic_filters || scan.extra_info.sample_options) {
			throw InternalException("Native sampling scan input changed");
		}
	}
	const bool wrapped = plan.options->method == SampleMethod::SYSTEM_SAMPLE && !plan.options->is_percentage;
	if (wrapped) {
		const auto preserve_order = PhysicalPlanGenerator::PreserveInsertionOrder(context, child);
		const auto batch_index = preserve_order && PhysicalPlanGenerator::UseBatchIndex(context, child);
		if (plan.limit_mode != SelectNativeSampleLimitMode(preserve_order, batch_index) &&
		    !(plan.limit_mode == NativeSampleLimitMode::STREAMING_ORDERED && preserve_order)) {
			throw InternalException("Native SAMPLE recipe capabilities changed");
		}
		if (plan.row_limit != idx_t(plan.options->sample_size.GetValue<int64_t>())) {
			throw InternalException("Native SAMPLE recipe row limit changed");
		}
	} else if (plan.limit_mode != NativeSampleLimitMode::NONE || plan.row_limit) {
		throw InternalException("Native SAMPLE recipe has an unexpected limit");
	}
	if (!plan.options->seed.IsValid()) {
		plan.options->SetSeed(RandomEngine::Get(context).NextSeed32());
	}
	if (plan.options->method == SampleMethod::RESERVOIR_SAMPLE) {
		auto &sample =
		    generator.Make<PhysicalReservoirSample>(child.GetTypes(), std::move(plan.options), estimated_cardinality);
		sample.children.push_back(child);
		return sample;
	}
	reference<PhysicalOperator> selected_sample(child);
	if (plan.scan_pushdown) {
		child.Cast<PhysicalTableScan>().extra_info.sample_options = std::move(plan.options);
	} else {
		auto &stream =
		    generator.Make<PhysicalStreamingSample>(child.GetTypes(), std::move(plan.options), estimated_cardinality);
		stream.children.push_back(child);
		selected_sample = stream;
	}
	auto &sample = selected_sample.get();
	if (!wrapped) {
		return sample;
	}
	auto limit_val = BoundLimitNode::ConstantValue(plan.row_limit);
	auto offset_val = BoundLimitNode();
	if (plan.limit_mode == NativeSampleLimitMode::BATCH) {
		auto &limit = generator.Make<PhysicalLimit>(child.GetTypes(), std::move(limit_val), std::move(offset_val),
		                                            estimated_cardinality);
		limit.children.push_back(sample);
		return limit;
	}
	auto &limit = generator.Make<PhysicalStreamingLimit>(child.GetTypes(), std::move(limit_val), std::move(offset_val),
	                                                     estimated_cardinality,
	                                                     plan.limit_mode == NativeSampleLimitMode::STREAMING_PARALLEL);
	limit.children.push_back(sample);
	return limit;
}

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalSample &op) {
	D_ASSERT(op.children.size() == 1);
	const bool wrapped = op.sample_options->method == SampleMethod::SYSTEM_SAMPLE && !op.sample_options->is_percentage;
	// Estimate before physical construction consumes the logical child.
	const auto child_cardinality = wrapped ? op.children[0]->EstimateCardinality(context) : 0;
	auto &child = CreatePlanRecursive(*op.children[0]);
	const auto preserve_order = wrapped && PreserveInsertionOrder(child);
	const auto batch_index = preserve_order && UseBatchIndex(child);
	auto plan = CreateNativeSamplePlan(*op.sample_options, child_cardinality, preserve_order, batch_index);
	return BuildNativeSamplePlan(context, *this, child, std::move(plan), op.estimated_cardinality);
}

} // namespace duckdb
