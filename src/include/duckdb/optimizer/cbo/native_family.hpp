#pragma once

#include "duckdb/optimizer/cbo/native_implementation.hpp"
#include "duckdb/optimizer/cbo/physical_operator.hpp"

namespace duckdb {
// Native family IDs are local to this provider. Published operators supply their own IDs.
namespace native_family {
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

inline NativePhysicalImplementation NativeImplementation(PhysicalOperatorId family) {
	switch (family.index) {
	case native_family::ORDERED_SAMPLE:
		return NativePhysicalImplementation::SAMPLE;
	case native_family::ORDERED_SAMPLE_SCAN:
		return NativePhysicalImplementation::SAMPLE_SCAN;
	case native_family::MATERIALIZED:
		return NativePhysicalImplementation::MATERIALIZED_CTE;
	default:
		if (family.index >= static_cast<idx_t>(NativePhysicalImplementation::PUBLISHED)) {
			throw InternalException("Unknown native operator family");
		}
		return static_cast<NativePhysicalImplementation>(family.index);
	}
}

} // namespace duckdb
