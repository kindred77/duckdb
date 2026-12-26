#include "duckdb/optimizer/cbo/cost/access_cost.hpp"
#include "../metadata/source_statistics.hpp"
#include "duckdb/execution/column_binding_resolver.hpp"
#include "duckdb/optimizer/cbo/search/binding_prefix_index.hpp"
#include "duckdb/optimizer/cbo/operators/family_parameters.hpp"
#include "duckdb/optimizer/cbo/xforms/implementation_offers.hpp"
#include "duckdb/optimizer/cbo/operators/native_family.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"

namespace duckdb {
namespace cbo {
namespace {
struct StagedFilterProgress {
	vector<unique_ptr<Expression>> terms;
	Memo::SlotMappingProgress walk;
	optional<MemoSlotMapping> parent_slots;
	optional<MemoSlotMapping> child_slots;
	BindingPrefixIndex index;
	unique_ptr<Expression> predicate;
	vector<reference<unique_ptr<Expression>>> pending;
	vector<idx_t> final_columns;
};

shared_ptr<const TableScanPlan> PrepareStagedFilter(GroupExpressionId expression, const CostContext &child,
                                                    NativeCandidateWork &work, StagedFilterProgress &cursor,
                                                    const SelectedCostInputs &inputs) {
	auto &memo = inputs.memo;
	auto &sources = inputs.sources;
	auto &context = inputs.context;
	if (child.enforcer || !child.children.empty()) {
		return nullptr;
	}

	if (inputs.family(child) != NativeFamily(NativePhysicalImplementation::TABLE_SCAN) ||
	    child.input.operation != CostOperation::SCAN) {
		return nullptr;
	}
	const auto &scan_snapshot = memo.GetOperatorSnapshot(child.expression);
	const auto &get = scan_snapshot.GetOperator().Cast<LogicalGet>();
	if (!get.function.get_staged_filter || !get.bind_data) {
		return nullptr;
	}
	const auto &parent = memo.GetOperatorSnapshot(expression);
	const auto &filter = parent.GetOperator().Cast<LogicalFilter>();
	const auto group = memo.ResolveGroup(child.key->group);

	if (!cursor.parent_slots) {
		cursor.parent_slots = memo.GetSlotMapping(
		    memo.GetChildGroups(expression)[0], group, [&]() { work.Step(); }, cursor.walk);
	}
	if (!cursor.child_slots) {
		cursor.child_slots = memo.GetSlotMapping(
		    memo.GetExpressionGroup(child.expression), group, [&]() { work.Step(); }, cursor.walk);
	}
	const auto &scan_bindings = scan_snapshot.GetOutputBindings();
	auto scan_column = [&](ColumnBinding binding) -> optional_idx {
		auto at = cursor.index.Find(parent.GetChildOutputBindings().at(0), binding, [&]() { work.Step(); });
		work.Step();
		if (!at.IsValid()) {
			return optional_idx();
		}
		auto source = cursor.child_slots->FindSource(cursor.parent_slots->GetTarget(at.GetIndex()));
		if (!source.IsValid()) {
			return optional_idx();
		}
		return scan_bindings[source.GetIndex()].column_index.GetIndex();
	};
	auto &terms = cursor.terms;
	while (terms.size() < filter.expressions.size()) {
		if (!cursor.predicate) {
			work.Step();
			cursor.predicate = filter.expressions[terms.size()]->Copy();
			cursor.pending.emplace_back(cursor.predicate);
		}
		while (!cursor.pending.empty()) {
			auto &node = cursor.pending.back().get();
			if (node->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
				const auto &ref = node->Cast<BoundColumnRefExpression>();
				if (ref.Depth()) {
					return nullptr;
				}
				auto input = scan_column(ref.Binding());
				if (!input.IsValid()) {
					return nullptr;
				}
				node = make_uniq<BoundReferenceExpression>(ref.GetReturnType(), input.GetIndex());
				cursor.pending.pop_back();
			} else {
				work.Step();
				cursor.pending.pop_back();
				ExpressionIterator::EnumerateChildren(
				    *node, [&](unique_ptr<Expression> &part) { cursor.pending.emplace_back(part); });
			}
		}
		terms.push_back(std::move(cursor.predicate));
	}
	auto &outputs = cursor.final_columns;
	while (outputs.size() < parent.GetOutputBindings().size()) {
		auto input = scan_column(parent.GetOutputBindings()[outputs.size()]);
		if (!input.IsValid()) {
			return nullptr;
		}
		outputs.push_back(input.GetIndex());
	}
	auto &facts = get.function.get_scan_work ? sources.scan_work_states[get.function.get_scan_work]
	                                         : sources.staged_filter_states[get.function.get_staged_filter];
	work.budget.CheckInterrupt();
	auto program = get.function.get_staged_filter(context, get, terms, outputs, facts);
	work.budget.CheckInterrupt();
	inputs.validate();
	return program;
}

class StagedFilterTask final : public CostPreparationTask {
public:
	bool Apply(const SelectedCostInputs &inputs, CostInput &cost) override {
		const auto &child = *inputs.owner.children.at(0);
		auto staged = PrepareStagedFilter(inputs.owner.expression, child, inputs.work, progress, inputs);
		if (!staged) {
			return false;
		}
		cost.operation = CostOperation::FILTER_SCAN;
		cost.scan_work = staged->work;
		cost.extra_cpu_work = child.input.extra_cpu_work;
		inputs.parameters = FreezeParameters(std::move(staged));
		return true;
	}

private:
	StagedFilterProgress progress;
};
class FilterTask final : public CostPreparationTask {
public:
	bool Apply(const SelectedCostInputs &inputs, CostInput &cost) override {
		auto &context = inputs.context;
		auto &memo = inputs.memo;
		auto &owner = inputs.owner;
		auto &work = inputs.work;
		auto offer = cbo::GetFilterOffer(context);
		if (offer) {
			const auto &snapshot = memo.GetOperatorSnapshot(owner.expression);
			const auto &filter = snapshot.GetOperator().Cast<LogicalFilter>();
			if (!filter.expressions.empty() && filter.expressions.size() <= 16) {
				while (terms.size() < filter.expressions.size()) {
					work.Step();
					terms.push_back(filter.expressions[terms.size()]->Copy());
				}
				auto predicate = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(terms));
				auto bindings = snapshot.GetChildOutputBindings()[0];
				ColumnBindingResolver resolver(std::move(bindings), snapshot.GetChildOutputTypes()[0]);
				resolver.VisitExpression(&predicate);
				const auto &input = cost.inputs[0];
				if (auto choice = offer(*predicate, cost.extra_cpu_work, input.local_rows, input.has_unknown_rows)) {
					cost.extra_cpu_work = choice->work;
					inputs.parameters =
					    cbo::FreezeParameters(make_shared_ptr<const cbo::FilterImplementation>(std::move(*choice)));
				}
			}
		}
		return true;
	}

private:
	vector<unique_ptr<Expression>> terms;
};
class StagedFilterRequest final : public RequestCostTask {
public:
	bool Derive(const RequestCostInputs &inputs, const MemoSlotMapping &, DerivedProperties &) override {
		return inputs.environment.topology.hosts == 1;
	}
	bool Quote(const RequestCostInputs &, CostInput &, shared_ptr<const FamilyParameters> &) override {
		return true;
	}
};
class FilterPricing final : public CostProgram {
public:
	FilterPricing(bool staged, idx_t nodes) : staged(staged), nodes(nodes) {
	}
	double ExpressionWork(const CostInput &cost) const override {
		return MinValue(std::numeric_limits<double>::max(), double(nodes) * cost.inputs.at(0).local_rows);
	}
	unique_ptr<RequestCostTask> StartRequest() const override {
		if (staged) {
			return make_uniq<StagedFilterRequest>();
		}
		return nullptr;
	}
	unique_ptr<CostPreparationTask> Start() const override {
		if (staged) {
			return make_uniq<StagedFilterTask>();
		}
		return make_uniq<FilterTask>();
	}

private:
	const bool staged;
	const idx_t nodes;
};
} // namespace
shared_ptr<const CostProgram> FilterCost(bool staged, const NativeScalarProperties &scalar) {
	return make_shared_ptr<const FilterPricing>(staged, scalar.node_count);
}
} // namespace cbo
} // namespace duckdb
