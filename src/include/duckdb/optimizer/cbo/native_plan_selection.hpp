#pragma once
#include "duckdb/execution/aggregate_plan.hpp"

#include "duckdb/optimizer/cbo/physical_candidate.hpp"
#include "duckdb/optimizer/cbo/operators/published.hpp"

#include "duckdb/execution/cbo_plan_translator.hpp"
#include "duckdb/execution/native_scan_binding.hpp"
#include "duckdb/execution/native_filter_binding.hpp"

#include <functional>
#include <variant>

namespace duckdb {
class Binder;

struct PerfectHashLayout {
	vector<idx_t> bits;
};

using NativeSelectedProgram =
    std::variant<std::monostate, PerfectHashLayout, shared_ptr<const TableScanPlan>,
                 shared_ptr<const NativeCTEParameters>, shared_ptr<const NativeWindowRecipe>,
                 shared_ptr<const NativeSampleRecipe>, shared_ptr<const NativeAsOfLoopPlan>,
                 shared_ptr<const NativeTableInOutInputPlan>, shared_ptr<const NativeLimitedDistinctPlan>,
                 shared_ptr<const NativeTopNRecipe>, shared_ptr<const NativeTopKeyRecipe>,
                 shared_ptr<const cbo::FilterImplementation>>;

struct NativePlanBinding final : public cbo::TypedPhysicalBinding<NativePlanBinding> {
	NativePhysicalImplementation implementation;
	PhysicalOperatorId physical_operator;
	unique_ptr<LogicalOperator> local_operator;
	vector<BoundOrderByNode> enforced_keys;
	NativeSelectedProgram program;
	vector<unique_ptr<LogicalOperator>> covered;
	cbo::UnaryFactory factory;
	unique_ptr<NativeScanBinding> scan;
	optional<bool> omit_projection;
	optional<NativeFilterBinding> filter;
	cbo::ExecutionRegistration register_operator;
	struct AggregateInput {
		AggregateProjection projection;
		cbo::ExecutionRegistration register_projection;
	};
	unique_ptr<AggregateInput> aggregate_input;
};

inline NativePlanBinding &NativeBinding(cbo::PhysicalExpression &expression) {
	return expression.Binding<NativePlanBinding>();
}

inline const NativePlanBinding &NativeBinding(const cbo::PhysicalExpression &expression) {
	return expression.Binding<NativePlanBinding>();
}

inline unique_ptr<cbo::PhysicalExpression> MakeNativeExpression(shared_ptr<const cbo::PhysicalOperator> op = nullptr,
                                                                idx_t version = 0) {
	return make_uniq<cbo::PhysicalExpression>(std::move(op), make_uniq<NativePlanBinding>(), version);
}

enum class NativeSelectionPurpose : uint8_t { EXECUTION, LOGICAL_INSPECTION };

//! Materializes one fixed selection for logical inspection or native physical construction.
class NativePlanSelection {
public:
	static cbo::SealedPhysicalPlan Seal(ClientContext &context, cbo::PhysicalPlan plan);

	static unique_ptr<cbo::PhysicalExpression>
	ExtractPhysicalTree(const Memo &memo, GroupId root, const CostContext &selected,
	                    const NativePhysicalCandidateProvider &provider, SearchBudget &budget,
	                    optional_ptr<Binder> binder = nullptr,
	                    NativeSelectionPurpose purpose = NativeSelectionPurpose::EXECUTION);

	//! Consume the node-local semantics as an ordinary logical tree for inspection.
	static unique_ptr<LogicalOperator> ConsumeLogicalTree(unique_ptr<cbo::PhysicalExpression> root,
	                                                      const std::function<void()> &checkpoint);
	//! Run a native whole-tree operation that preserves each node and child slot.
	static unique_ptr<cbo::PhysicalExpression> WithLogicalView(unique_ptr<cbo::PhysicalExpression> root,
	                                                           const std::function<void(LogicalOperator &)> &inspect,
	                                                           const std::function<void()> &checkpoint);
	//! Prepare an assembled subtree while its selected root is still owned.
	static unique_ptr<cbo::PhysicalExpression>
	WithLogicalView(unique_ptr<cbo::PhysicalExpression> root,
	                const std::function<void(cbo::PhysicalExpression &, LogicalOperator &)> &inspect,
	                const std::function<void()> &checkpoint);
};
} // namespace duckdb
