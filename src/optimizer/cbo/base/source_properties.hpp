#pragma once
#include "duckdb/optimizer/cbo/operators/physical_operator.hpp"
#include "duckdb/execution/sample_plan.hpp"

namespace duckdb {
namespace cbo {
PhysicalSourceCapabilities CTESourceCapabilities(const PhysicalSourceCapabilities &producer, CTEExecutionPolicy policy,
                                                 bool preserve_insertion_order, idx_t native_threads);
inline optional<vector<PhysicalSourceCapabilities>>
NativeChildSourceCapabilities(const vector<reference<const DerivedProperties>> &children) {
	vector<PhysicalSourceCapabilities> result;
	for (auto &child : children) {
		if (!child.get().native_source_order ||
		    (!child.get().native_source_batch_index && !child.get().source_batch_index)) {
			return nullopt;
		}
		result.push_back({*child.get().native_source_order, child.get().source_batch_index});
	}
	return result;
}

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
