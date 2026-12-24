#include "order_enforcer.hpp"

namespace duckdb {
namespace cbo {

optional<SearchCandidate> OrderEnforcer::Sort(GroupId group, const RequiredProperties &required,
                                              const SearchEnvironment &environment, NativeCandidateWork &work,
                                              optional_ptr<EnforcementProgress> resume) {
	if (required.order.keys.empty() || !required.single_value_partitions.empty()) {
		return nullopt;
	}

	if (resume && resume->completion) {
		return builder.CompleteCandidate(*resume->completion, NativePhysicalImplementation::ORDER, required,
		                                 environment, work, resume->walk);
	}
	cbo::OrderEnforcement scratch;
	auto &cursor = resume ? resume->sort : scratch;
	inputs.AppendColumns(group, work, cursor.columns);
	if (!cursor.Prepare(query.context, query.memo, query.statistics, group, required, environment, work)) {
		return nullopt;
	}
	PendingRecipe completion(std::move(*cursor.candidate), cursor.estimated_rows);
	completion.expression_count = cursor.collation_functions + cursor.cost.EncodingWork();
	completion.program = cbo::FreezeParameters<false>(cursor.keys);
	return builder.CompleteCandidate(std::move(completion), NativePhysicalImplementation::ORDER, required, environment,
	                                 work, resume ? &resume->completion : nullptr, resume ? &resume->walk : nullptr);
}

} // namespace cbo
} // namespace duckdb
