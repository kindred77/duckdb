#pragma once

#include "duckdb/optimizer/cbo/operators/native_implementation.hpp"
#include "duckdb/optimizer/cbo/operators/physical_operator.hpp"

namespace duckdb {
// Native family IDs are stable within the built-in registry. Published operators supply their own IDs.
namespace native_family {
constexpr idx_t BUCKET_TOP_N = 31;
constexpr idx_t ORDERED_SAMPLE = 53;
constexpr idx_t ORDERED_SAMPLE_SCAN = 55;
constexpr idx_t MATERIALIZED = 59;
} // namespace native_family

inline PhysicalOperatorId NativeFamily(NativePhysicalImplementation implementation) {
	return PhysicalOperatorId(static_cast<idx_t>(implementation));
}
inline PhysicalOperatorId OrderedSampleFamily(NativePhysicalImplementation implementation) {
	if (implementation == NativePhysicalImplementation::SAMPLE) {
		return PhysicalOperatorId(native_family::ORDERED_SAMPLE);
	}
	if (implementation == NativePhysicalImplementation::SAMPLE_SCAN) {
		return PhysicalOperatorId(native_family::ORDERED_SAMPLE_SCAN);
	}
	throw InternalException("Invalid ordered sample source");
}

NativePhysicalImplementation NativeImplementation(PhysicalOperatorId family);
} // namespace duckdb
