#pragma once
#include "duckdb/execution/aggregate_plan.hpp"

#include "duckdb/optimizer/cbo/physical_candidate.hpp"
#include "duckdb/optimizer/cbo/operators/published.hpp"

#include "duckdb/execution/cbo_plan_translator.hpp"
#include "duckdb/execution/native_scan_binding.hpp"
#include "duckdb/execution/native_filter_binding.hpp"

#include <functional>

namespace duckdb {
class Binder;

struct ScanExecution final : cbo::TypedPhysicalBinding<ScanExecution> {
	explicit ScanExecution(LogicalGet &get) : source(get), scan(PrepareNativeScan(get)) {
	}
	reference<LogicalGet> source;
	unique_ptr<NativeScanBinding> scan;
};
struct FilterExecution final : cbo::TypedPhysicalBinding<FilterExecution> {
	NativeFilterBinding filter;
};
struct ProjectionExecution final : cbo::TypedPhysicalBinding<ProjectionExecution> {
	optional<bool> omit;
	cbo::ExecutionRegistration register_operator;
};
struct JoinExecution final : cbo::TypedPhysicalBinding<JoinExecution> {
	cbo::ExecutionRegistration register_operator;
};
struct AggregateExecution final : cbo::TypedPhysicalBinding<AggregateExecution> {
	vector<idx_t> bits;
	vector<column_t> partition_columns;
	AggregateProjection projection;
	cbo::ExecutionRegistration register_projection;
	cbo::ExecutionRegistration register_operator;
};
struct PublishedExecution final : cbo::TypedPhysicalBinding<PublishedExecution> {
	cbo::UnaryFactory factory;
};

struct NativePlanBinding final : public cbo::TypedPhysicalBinding<NativePlanBinding> {
	NativePhysicalImplementation implementation;
	PhysicalOperatorId physical_operator;
	unique_ptr<LogicalOperator> local_operator;
	vector<BoundOrderByNode> enforced_keys;
	vector<unique_ptr<LogicalOperator>> covered;
	unique_ptr<cbo::PhysicalBinding> parameters;
	template <class T>
	void Set(shared_ptr<T> value) {
		using Recipe = typename std::remove_const<T>::type;
		parameters = make_uniq<cbo::SelectedParameters<Recipe>>(std::move(value));
	}
	template <class T>
	optional_ptr<const shared_ptr<const T>> Find() const {
		if (!parameters) {
			return nullptr;
		}
		auto recipe = parameters->TryGet<cbo::SelectedParameters<T>>();
		if (!recipe) {
			return nullptr;
		}
		return recipe->value;
	}
	template <class T>
	const shared_ptr<const T> &Require() const {
		auto found = Find<T>();
		if (!found || !*found) {
			throw InternalException("Missing selected constructor parameters");
		}
		return *found;
	}
	template <class T, class... ARGS>
	T &Prepare(ARGS &&...args) {
		if (!execution) {
			execution = make_uniq<T>(std::forward<ARGS>(args)...);
		}
		return execution->Get<T>();
	}
	template <class T>
	T &Execution() {
		if (!execution) {
			throw InternalException("Missing sealed execution binding");
		}
		return execution->Get<T>();
	}

private:
	unique_ptr<cbo::PhysicalBinding> execution;
};

inline NativePlanBinding &NativeBinding(cbo::PhysicalExpression &expression) {
	return expression.Binding<NativePlanBinding>();
}

inline const NativePlanBinding &NativeBinding(const cbo::PhysicalExpression &expression) {
	return expression.Binding<NativePlanBinding>();
}

inline unique_ptr<cbo::PhysicalExpression> MakeNativeExpression(shared_ptr<const cbo::PhysicalOperator> op,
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
