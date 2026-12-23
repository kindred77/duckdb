#pragma once
#include "duckdb/optimizer/cbo/physical_operator.hpp"
#include "duckdb/execution/sample_plan.hpp"

namespace duckdb {
namespace cbo {
inline DerivedProperties SingleHostProperties(vector<PropertyColumn> columns) {
	DerivedProperties result;
	result.columns = std::move(columns);
	result.distribution.type = DistributionType::SINGLE;
	result.distribution.scope = PartitionScope::HOST;
	result.distribution.placements = {0};
	return result;
}

inline PhysicalSourceCapabilities SampleSources(const NativeSamplePlan &program,
                                                const PhysicalSourceCapabilities &child) {
	if (!program.options) {
		throw InternalException("Missing sample options");
	}
	if (program.options->method == SampleMethod::RESERVOIR_SAMPLE ||
	    program.limit_mode == NativeSampleLimitMode::BATCH) {
		return {OrderPreservationType::INSERTION_ORDER, false};
	}
	return child;
}

inline void SetNativeSourceProperties(DerivedProperties &properties, const PhysicalSourceCapabilities &caps,
                                      bool preserve_insertion_order) {
	properties.native_source_order = caps.source_order;
	properties.source_batch_index = caps.supports_batch_index;
	properties.native_source_batch_index = caps.supports_batch_index;
	properties.preserve_source_order =
	    caps.source_order == OrderPreservationType::FIXED_ORDER ||
	    (caps.source_order == OrderPreservationType::INSERTION_ORDER && preserve_insertion_order);
}

inline optional<bool> NativeSingleSourceProof(const DerivedProperties &properties) {
	if (properties.native_single_source) {
		return properties.native_single_source;
	}
	return properties.single_source ? optional<bool>(true) : nullopt;
}

} // namespace cbo
} // namespace duckdb
