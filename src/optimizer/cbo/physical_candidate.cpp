#include "duckdb/optimizer/cbo/physical_candidate.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_order.hpp"

#include <limits>
#include <atomic>

namespace duckdb {
namespace {
struct NativeCandidateBudgetExhausted {};
idx_t NextNativeProviderVersion() {
	static std::atomic<idx_t> next {1};
	return next.fetch_add(1);
}
struct NativeCandidateWork {
	SearchBudget &budget;
	bool mandatory;
	void Step() {
		if (mandatory) {
			budget.RecordMandatoryWork();
		} else if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			throw NativeCandidateBudgetExhausted();
		}
	}
};

double NativeCandidateAdd(double left, double right) {
	return MinValue(std::numeric_limits<double>::max(), left + right);
}

DerivedProperties NativeCandidateProperties(vector<PropertyColumn> columns) {
	DerivedProperties result;
	result.columns = std::move(columns);
	result.distribution.type = DistributionType::SINGLE;
	result.distribution.scope = PartitionScope::HOST;
	result.distribution.placements = {0};
	return result;
}

vector<NativePhysicalImplementation> NativeImplementations(LogicalOperatorType type) {
	switch (type) {
	case LogicalOperatorType::LOGICAL_GET:
		return {NativePhysicalImplementation::TABLE_SCAN};
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		return {NativePhysicalImplementation::DUMMY_SCAN};
	case LogicalOperatorType::LOGICAL_FILTER:
		return {NativePhysicalImplementation::FILTER};
	case LogicalOperatorType::LOGICAL_PROJECTION:
		return {NativePhysicalImplementation::PROJECTION};
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		return {NativePhysicalImplementation::HASH_JOIN, NativePhysicalImplementation::NESTED_LOOP_JOIN};
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		return {NativePhysicalImplementation::HASH_AGGREGATE, NativePhysicalImplementation::UNGROUPED_AGGREGATE};
	case LogicalOperatorType::LOGICAL_ORDER_BY:
		return {NativePhysicalImplementation::ORDER};
	case LogicalOperatorType::LOGICAL_LIMIT:
		return {NativePhysicalImplementation::STREAMING_LIMIT};
	default:
		return {};
	}
}
} // namespace

struct NativePhysicalCandidateProvider::State {
	ClientContext &context;
	const Memo &memo;
	NativeStatisticsProvider &statistics;
	vector<unique_ptr<const NativePhysicalCandidateRecipe>> recipes;
	unordered_map<hash_t, vector<ImplementationId>> recipe_index;
	mutable idx_t observed_memo_version;
	mutable idx_t provider_version;
	string default_collation;

	State(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics)
	    : context(context), memo(memo), statistics(statistics), observed_memo_version(memo.GetVersion()),
	      provider_version(NextNativeProviderVersion()),
	      default_collation(Settings::Get<DefaultCollationSetting>(context)) {
	}

	idx_t GetVersion() const {
		if (Settings::Get<DefaultCollationSetting>(context) != default_collation) {
			throw InternalException("Native physical candidate collation changed during planning");
		}
		if (observed_memo_version != memo.GetVersion()) {
			observed_memo_version = memo.GetVersion();
			provider_version = NextNativeProviderVersion();
		}
		return provider_version;
	}

	vector<idx_t> Slots(GroupId from, GroupId to, NativeCandidateWork &work) const {
		return memo.GetGroupSlotMapping(from, to, [&]() { work.Step(); });
	}

	vector<PropertyColumn> Columns(GroupId group, NativeCandidateWork &work) const {
		auto expression = memo.GetRepresentativeExpressionId(group);
		const auto &types = memo.GetOperatorSnapshot(expression).GetOperator().types;
		auto slots = Slots(memo.GetExpressionGroup(expression), group, work);
		vector<PropertyColumn> result(types.size());
		for (idx_t i = 0; i < types.size(); i++) {
			work.Step();
			result[slots[i]] = {slots[i], types[i]};
		}
		return result;
	}

	ImplementationId Register(GroupExpressionId expression, NativePhysicalImplementation implementation,
	                          const OrderSpec &order, idx_t estimated_cardinality, NativeCandidateWork &work,
	                          vector<BoundOrderByNode> enforced_keys = {}) {
		auto hash = CombineHash(Hash(expression.index), Hash(memo.GetVersion()));
		hash = CombineHash(hash, Hash(static_cast<uint8_t>(implementation)));
		for (auto &key : order.keys) {
			work.Step();
			hash = CombineHash(hash, Hash(key.slot));
			hash = CombineHash(hash, Hash(static_cast<uint8_t>(key.direction)));
			hash = CombineHash(hash, Hash(static_cast<uint8_t>(key.null_order)));
			hash = CombineHash(hash, Hash(key.collation.c_str(), key.collation.size()));
		}
		hash = CombineHash(hash, Hash(static_cast<uint8_t>(order.keys.empty() ? PropertyScope::LOCAL : order.scope)));
		auto found = recipe_index.find(hash);
		if (found != recipe_index.end()) {
			for (auto id : found->second) {
				work.Step();
				auto &recipe = *recipes[id.index];
				if (recipe.expression == expression && recipe.implementation == implementation &&
				    recipe.memo_version == memo.GetVersion() && recipe.enforced_order == order) {
					return id;
				}
			}
		}
		work.Step();
		if (recipes.size() >= 100000) {
			throw InvalidInputException("Native physical recipe limit exceeded");
		}
		auto id = ImplementationId(recipes.size());
		recipes.push_back(make_uniq<NativePhysicalCandidateRecipe>(NativePhysicalCandidateRecipe {
		    expression, implementation, order, memo.GetVersion(), estimated_cardinality, std::move(enforced_keys)}));
		recipe_index[hash].push_back(id);
		return id;
	}

	bool InspectExpressions(const LogicalOperator &op, NativeCandidateWork &work, idx_t &count,
	                        bool &can_push_order) const {
		bool supported = true;
		vector<pair<reference<const Expression>, idx_t>> pending;
		LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *root) {
			work.Step();
			can_push_order = can_push_order && !(*root)->IsVolatile() && !(*root)->CanThrow();
			pending.emplace_back(**root, 0);
		});
		while (!pending.empty()) {
			work.Step();
			auto entry = pending.back();
			pending.pop_back();
			if (entry.second >= 1000 || ++count > 100000) {
				throw InvalidInputException("Native physical candidate expression limit exceeded");
			}
			auto &expression = entry.first.get();
			if ((expression.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
			     expression.Cast<BoundColumnRefExpression>().Depth()) ||
			    expression.GetExpressionClass() == ExpressionClass::BOUND_REF ||
			    expression.GetExpressionClass() == ExpressionClass::BOUND_SUBQUERY) {
				supported = false;
			}
			ExpressionIterator::EnumerateChildren(
			    expression, [&](const Expression &child) { pending.emplace_back(child, entry.second + 1); });
		}
		return supported;
	}

	optional_idx InputSlot(const column_binding_map_t<idx_t> &inputs, const Expression &key,
	                       NativeCandidateWork &work) const {
		work.Step();
		if (key.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
		    key.Cast<BoundColumnRefExpression>().Depth()) {
			return optional_idx();
		}
		auto entry = inputs.find(key.Cast<BoundColumnRefExpression>().Binding());
		if (entry == inputs.end()) {
			throw InternalException("Native physical order key lost its input binding");
		}
		return entry->second;
	}

	optional<SearchCandidate> Build(GroupExpressionId expression, NativePhysicalImplementation implementation,
	                                const SearchEnvironment &environment, NativeCandidateWork &work) {
		work.Step();
		const auto version = memo.GetVersion();
		const auto &snapshot = memo.GetOperatorSnapshot(expression);
		const auto &op = snapshot.GetOperator();
		const auto &children = memo.GetChildGroups(expression);
		idx_t expression_count = 0;
		bool can_push_order = true;
		if (!InspectExpressions(op, work, expression_count, can_push_order) ||
		    !NativePhysicalPlanBuilder::IsSupported(op, implementation, children.size())) {
			return nullopt;
		}
		SearchCandidate result;
		result.expression = expression;
		result.children = children;
		auto canonical = memo.ResolveGroup(memo.GetExpressionGroup(expression));
		auto output_slots = Slots(memo.GetExpressionGroup(expression), canonical, work);
		auto properties = NativeCandidateProperties(Columns(canonical, work));
		vector<RequiredProperties> child_requests;
		for (auto child : children) {
			work.Step();
			RequiredProperties request;
			request.columns = Columns(memo.ResolveGroup(child), work);
			child_requests.push_back(std::move(request));
		}
		vector<optional_idx> output_to_input(properties.columns.size());
		vector<optional_idx> input_to_output(child_requests.size() == 1 ? child_requests[0].columns.size() : 0);
		column_binding_map_t<idx_t> input_slots;
		const bool transparent = implementation == NativePhysicalImplementation::PROJECTION ||
		                         implementation == NativePhysicalImplementation::FILTER ||
		                         implementation == NativePhysicalImplementation::STREAMING_LIMIT;
		if ((transparent || implementation == NativePhysicalImplementation::ORDER) && children.size() == 1) {
			const auto &outputs = snapshot.GetOutputBindings();
			const auto &inputs = snapshot.GetChildOutputBindings()[0];
			auto child_slots = Slots(children[0], memo.ResolveGroup(children[0]), work);
			for (idx_t i = 0; i < inputs.size(); i++) {
				work.Step();
				input_slots.emplace(inputs[i], child_slots[i]);
			}
			for (idx_t i = 0; i < outputs.size(); i++) {
				work.Step();
				if (implementation == NativePhysicalImplementation::PROJECTION) {
					output_to_input[output_slots[i]] = InputSlot(input_slots, *op.expressions[i], work);
				} else {
					auto input = input_slots.find(outputs[i]);
					if (input != input_slots.end()) {
						output_to_input[output_slots[i]] = input->second;
					}
				}
			}
			for (idx_t i = 0; i < output_to_input.size(); i++) {
				work.Step();
				if (output_to_input[i].IsValid() && !input_to_output[output_to_input[i].GetIndex()].IsValid()) {
					input_to_output[output_to_input[i].GetIndex()] = i;
				}
			}
		}
		if (implementation == NativePhysicalImplementation::ORDER) {
			properties.order.scope = PropertyScope::GLOBAL;
			for (auto &key : op.Cast<LogicalOrder>().orders) {
				work.Step();
				auto slot = InputSlot(input_slots, *key.expression, work);
				optional_idx output;
				if (slot.IsValid() && slot.GetIndex() < input_to_output.size()) {
					output = input_to_output[slot.GetIndex()];
				}
				if (!output.IsValid()) {
					break;
				}
				const auto &type = key.expression->GetReturnType();
				properties.order.keys.push_back(
				    {output.GetIndex(), key.type, key.null_order,
				     type.id() == LogicalTypeId::VARCHAR ? StringType::GetCollation(type) : ""});
			}
		}
		result.child_request = [child_requests, output_to_input, transparent,
		                        can_push_order](idx_t index, const RequiredProperties &required,
		                                        const vector<reference<const DerivedProperties>> &) {
			if (index >= child_requests.size()) {
				throw InternalException("Invalid native physical child request");
			}
			auto request = child_requests[index];
			if (transparent && can_push_order && index == 0) {
				request.order.scope = required.order.scope;
				for (auto key : required.order.keys) {
					if (key.slot >= output_to_input.size() || !output_to_input[key.slot].IsValid()) {
						request.order = OrderSpec();
						break;
					}
					key.slot = output_to_input[key.slot].GetIndex();
					request.order.keys.push_back(std::move(key));
				}
			}
			return ChildOptimizationRequest(std::move(request));
		};
		result.derive = [properties, input_to_output, transparent](
		                    const RequiredProperties &, const vector<reference<const DerivedProperties>> &selected) {
			auto derived = properties;
			if (transparent && !selected.empty()) {
				derived.order.scope = selected[0].get().order.scope;
				for (auto key : selected[0].get().order.keys) {
					optional_idx output;
					if (key.slot < input_to_output.size()) {
						output = input_to_output[key.slot];
					}
					if (!output.IsValid()) {
						break;
					}
					key.slot = output.GetIndex();
					derived.order.keys.push_back(std::move(key));
				}
			}
			return derived;
		};
		auto view = statistics.GetExpressionStatistics(expression);
		result.cost.output = CostRelation::FromStatistics(view, double(view.GetEstimatedRows()));
		result.cost.topology = environment.topology;
		for (auto child : children) {
			work.Step();
			auto child_view = statistics.GetGroupStatistics(child);
			result.cost.inputs.push_back(
			    CostRelation::FromStatistics(child_view, double(child_view.GetEstimatedRows())));
		}
		result.cost.extra_cpu_work =
		    MinValue(std::numeric_limits<double>::max(),
		             double(expression_count) * (result.cost.inputs.empty() ? result.cost.output.local_rows
		                                                                    : result.cost.inputs[0].local_rows));
		switch (implementation) {
		case NativePhysicalImplementation::TABLE_SCAN:
		case NativePhysicalImplementation::DUMMY_SCAN:
			result.cost.operation = CostOperation::SCAN;
			break;
		case NativePhysicalImplementation::FILTER:
			result.cost.operation = CostOperation::FILTER;
			break;
		case NativePhysicalImplementation::PROJECTION:
			result.cost.operation = CostOperation::PROJECTION;
			break;
		case NativePhysicalImplementation::HASH_JOIN:
		case NativePhysicalImplementation::NESTED_LOOP_JOIN:
			result.cost.operation = implementation == NativePhysicalImplementation::HASH_JOIN
			                            ? CostOperation::HASH_JOIN
			                            : CostOperation::NESTED_LOOP_JOIN;
			result.cost.variable_state = true;
			result.cost.extra_cpu_work = NativeCandidateAdd(
			    double(op.Cast<LogicalComparisonJoin>().conditions.size()) * result.cost.inputs[0].local_rows,
			    double(op.Cast<LogicalComparisonJoin>().conditions.size()) * result.cost.inputs[1].local_rows);
			break;
		case NativePhysicalImplementation::HASH_AGGREGATE:
		case NativePhysicalImplementation::UNGROUPED_AGGREGATE: {
			result.cost.operation = CostOperation::HASH_AGGREGATE;
			result.cost.groups = result.cost.output.local_rows;
			result.cost.group_state_bytes = NativeCandidateAdd(64, view.width_bytes);
			result.cost.variable_state = true;
			for (auto &item : op.expressions) {
				work.Step();
				auto &aggregate = item->Cast<BoundAggregateExpression>();
				if (!aggregate.Function().HasStateSizeCallback()) {
					return nullopt;
				}
				AggregateStateInput input(aggregate.Function(), aggregate.BindInfo().get());
				result.cost.group_state_bytes = NativeCandidateAdd(
				    result.cost.group_state_bytes, double(aggregate.Function().GetStateSizeCallback()(input)));
				work.budget.CheckInterrupt();
			}
			break;
		}
		case NativePhysicalImplementation::ORDER:
			result.cost.operation = CostOperation::SORT;
			result.cost.variable_state = true;
			break;
		case NativePhysicalImplementation::STREAMING_LIMIT:
			result.cost.operation = CostOperation::LIMIT;
			break;
		default:
			throw InternalException("Unregistered native physical cost operation");
		}
		if (version != memo.GetVersion()) {
			throw InternalException("Memo changed during native physical candidate registration");
		}
		result.implementation = Register(expression, implementation, {}, view.GetEstimatedRows(), work);
		result.executable = true;
		return result;
	}

	optional<SearchCandidate> Sort(GroupId group, const RequiredProperties &required,
	                               const SearchEnvironment &environment, NativeCandidateWork &work) {
		if (required.order.keys.empty()) {
			return nullopt;
		}
		auto columns = Columns(group, work);
		double collation_functions = 0;
		vector<BoundOrderByNode> enforced_keys;
		for (auto &key : required.order.keys) {
			work.Step();
			if (key.slot >= columns.size()) {
				return nullopt;
			}
			auto comparison_type = columns[key.slot].type;
			if (!key.collation.empty()) {
				if (comparison_type.id() != LogicalTypeId::VARCHAR) {
					return nullopt;
				}
				comparison_type = LogicalType::VARCHAR_COLLATION(key.collation);
			}
			unique_ptr<Expression> expression = make_uniq<BoundColumnRefExpression>(
			    columns[key.slot].type, ColumnBinding(TableIndex(0), ProjectionIndex(key.slot)));
			ExpressionBinder::PushCollation(context, expression, comparison_type);
			vector<reference<const Expression>> pending {*expression};
			while (!pending.empty()) {
				work.Step();
				auto &current = pending.back().get();
				pending.pop_back();
				if (current.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
					collation_functions = NativeCandidateAdd(collation_functions, 1);
				}
				ExpressionIterator::EnumerateChildren(current,
				                                      [&](const Expression &child) { pending.emplace_back(child); });
			}
			enforced_keys.emplace_back(key.direction, key.null_order, std::move(expression));
		}
		auto properties = NativeCandidateProperties(columns);
		properties.order = required.order;
		if (!properties.Satisfies(required, environment.topology)) {
			return nullopt;
		}
		SearchCandidate result;
		result.expression = memo.GetRepresentativeExpressionId(group);
		result.children = {group};
		result.enforcer = true;
		RequiredProperties child;
		child.columns = columns;
		result.child_request = [child](idx_t index, const RequiredProperties &,
		                               const vector<reference<const DerivedProperties>> &) {
			if (index) {
				throw InternalException("Invalid native sort enforcer child");
			}
			return ChildOptimizationRequest(child);
		};
		result.derive = [properties](const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
			return properties;
		};
		auto view = statistics.GetGroupStatistics(group);
		result.cost.operation = CostOperation::SORT;
		result.cost.output = CostRelation::FromStatistics(view, double(view.GetEstimatedRows()));
		result.cost.extra_cpu_work =
		    MinValue(std::numeric_limits<double>::max(), collation_functions * double(view.GetEstimatedRows()));
		result.cost.inputs = {result.cost.output};
		result.cost.variable_state = true;
		result.cost.topology = environment.topology;
		result.implementation = Register(result.expression, NativePhysicalImplementation::ORDER, required.order,
		                                 view.GetEstimatedRows(), work, std::move(enforced_keys));
		result.executable = true;
		return result;
	}

	bool SupportsRequest(GroupId group, const RequiredProperties &required, const SearchEnvironment &environment,
	                     NativeCandidateWork &work) const {
		environment.topology.Validate();
		required.Validate(environment.topology);
		if (environment.topology.hosts != 1 || required.rewindability.rescan || required.rewindability.replay ||
		    required.rewindability.mark_restore) {
			return false;
		}
		auto properties = NativeCandidateProperties(Columns(group, work));
		auto structural = required;
		structural.order = OrderSpec();
		return properties.Satisfies(structural, environment.topology);
	}
};

NativePhysicalCandidateProvider::NativePhysicalCandidateProvider(ClientContext &context, const Memo &memo,
                                                                 NativeStatisticsProvider &statistics)
    : state(make_uniq<State>(context, memo, statistics)) {
}
NativePhysicalCandidateProvider::~NativePhysicalCandidateProvider() {
}
idx_t NativePhysicalCandidateProvider::GetVersion() const {
	return state->GetVersion();
}
StatisticsVersion NativePhysicalCandidateProvider::GetStatisticsVersion() const {
	return state->statistics.GetVersion();
}
vector<PropertyColumn> NativePhysicalCandidateProvider::GetOutputColumns(GroupId group, SearchBudget &budget) {
	NativeCandidateWork work {budget, true};
	return state->Columns(state->memo.ResolveGroup(group), work);
}
const NativePhysicalCandidateRecipe &NativePhysicalCandidateProvider::GetRecipe(ImplementationId implementation) const {
	if (!implementation.IsValid() || implementation.index >= state->recipes.size()) {
		throw InternalException("Unknown native physical recipe ID");
	}
	state->GetVersion();
	state->statistics.GetVersion();
	auto &recipe = *state->recipes[implementation.index];
	if (recipe.memo_version != state->memo.GetVersion()) {
		throw InternalException("Stale native physical recipe");
	}
	return recipe;
}
optional<SearchCandidate> NativePhysicalCandidateProvider::GetSeedCandidate(GroupId group,
                                                                            const RequiredProperties &required,
                                                                            const SearchEnvironment &environment,
                                                                            SearchBudget &budget) {
	NativeCandidateWork work {budget, true};
	group = state->memo.ResolveGroup(group);
	if (!state->SupportsRequest(group, required, environment, work)) {
		return nullopt;
	}
	auto expression = state->memo.GetRepresentativeExpressionId(group);
	for (auto implementation : NativeImplementations(state->memo.GetOperatorSnapshot(expression).GetOperator().type)) {
		auto candidate = state->Build(expression, implementation, environment, work);
		if (candidate && (required.order.keys.empty() ||
		                  candidate->derive(required, {}).Satisfies(required, environment.topology))) {
			return candidate;
		}
	}
	return state->Sort(group, required, environment, work);
}
SearchCandidateBatch NativePhysicalCandidateProvider::GetCandidates(GroupId group, const RequiredProperties &required,
                                                                    const SearchEnvironment &environment,
                                                                    SearchBudget &budget) {
	NativeCandidateWork work {budget, false};
	SearchCandidateBatch result;
	try {
		group = state->memo.ResolveGroup(group);
		if (!state->SupportsRequest(group, required, environment, work)) {
			return result;
		}
		for (auto expression : state->memo.GetGroupExpressions(group)) {
			work.Step();
			for (auto implementation :
			     NativeImplementations(state->memo.GetOperatorSnapshot(expression).GetOperator().type)) {
				auto candidate = state->Build(expression, implementation, environment, work);
				if (candidate) {
					result.candidates.push_back(std::move(*candidate));
				}
			}
		}
		auto sort = state->Sort(group, required, environment, work);
		if (sort) {
			result.candidates.push_back(std::move(*sort));
		}
	} catch (const NativeCandidateBudgetExhausted &) {
		result.complete = false;
	}
	return result;
}
} // namespace duckdb
