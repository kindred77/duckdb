#pragma once
#include "request_progress.hpp"

namespace duckdb {
namespace cbo {

inline bool HasSourceRequest(const RequiredProperties &required) {
	return required.filter_scan_input || required.sample_scan_input || required.single_source ||
	       required.source_batch_index || required.preserve_source_order || required.native_source_order ||
	       required.native_source_batch_index || required.native_single_source;
}
struct InputRequirements {
	SearchSnapshot &query;
	MemoSlotMapping Slots(GroupId from, GroupId to, NativeCandidateWork &work,
	                      optional_ptr<Memo::SlotMappingProgress> progress = nullptr) const;
	void AppendColumns(GroupId group, NativeCandidateWork &work, vector<PropertyColumn> &result,
	                   optional_ptr<const MemoSlotMapping> slots = nullptr) const;
	vector<PropertyColumn> Columns(GroupId group, NativeCandidateWork &work) const;
	void PrepareStatisticsRequests(SearchCandidate &candidate, NativeCandidateWork &work,
	                               optional_ptr<Memo::SlotMappingProgress> progress = nullptr);
	void PrepareOutputLayout(GroupExpressionId expression, InputLayout &layout, NativeCandidateWork &work);
	void PrepareChildRequests(const vector<GroupId> &children, InputLayout &layout, NativeCandidateWork &work);
	bool SupportsRequest(GroupId group, const RequiredProperties &required, const SearchEnvironment &environment,
	                     NativeCandidateWork &work, optional_ptr<idx_t> validated = nullptr) const;
};

} // namespace cbo
} // namespace duckdb
