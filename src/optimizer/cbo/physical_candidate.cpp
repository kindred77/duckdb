#include "duckdb/optimizer/cbo/cost_preparation.hpp"
#include "duckdb/optimizer/cbo/operators/physical_scope.hpp"
#include "duckdb/optimizer/cbo/operators/physical_multi.hpp"
#include "duckdb/optimizer/cbo/operators/physical_pipeline.hpp"
#include "duckdb/optimizer/cbo/operators/physical_access.hpp"
#include "duckdb/optimizer/cbo/operators/published.hpp"
#include "duckdb/optimizer/cbo/operators/physical_blocking.hpp"
#include "duckdb/optimizer/cbo/operators/physical_join.hpp"
#include "duckdb/optimizer/cbo/rule_registry.hpp"
#include "duckdb/planner/operator/logical_pivot.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/optimizer/cbo/implementation_offers.hpp"
#include "duckdb/optimizer/cbo/operators/native_relational.hpp"
#include "duckdb/common/map.hpp"
#include "duckdb/common/reference_map.hpp"
#include "column_data_cost.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/execution/top_key_plan.hpp"
#include "duckdb/planner/operator/logical_top_key_filter.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/execution/sample_plan.hpp"
#include "duckdb/planner/operator/logical_sample.hpp"
#include "duckdb/planner/operator/logical_explain.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/execution/aggregate_plan.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_helper.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/common/sorting/sort_strategy.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/optimizer/cbo/binding_prefix_index.hpp"
#include "duckdb/optimizer/cbo/physical_candidate.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/common/types/row/tuple_data_layout.hpp"
#include "duckdb/common/sorting/sort.hpp"
#include "duckdb/execution/column_binding_resolver.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "selected_layouts.hpp"
#include "source_properties.hpp"
#include "window_cost.hpp"
#include "cost_metadata.hpp"
#include "source_statistics.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_extractor.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"

#include <limits>
#include <atomic>
#include <cmath>

#include "duckdb/planner/operator/logical_set_operation.hpp"

namespace duckdb {

namespace {
idx_t NextNativeProviderVersion() {
	static std::atomic<idx_t> next {1};
	return next.fetch_add(1);
}
DerivedProperties NativeCandidateProperties(vector<PropertyColumn> columns) {
	DerivedProperties result;
	result.columns = std::move(columns);
	result.distribution.type = DistributionType::SINGLE;
	result.distribution.scope = PartitionScope::HOST;
	result.distribution.placements = {0};
	return result;
}

PhysicalSourceCapabilities DescribeSources(const cbo::PhysicalOperator &definition,
                                           const vector<PhysicalSourceCapabilities> &children) {
	const auto policy = definition.SourceProperties();
	if (policy.routing == cbo::SourceRouting::OWN) {
		return policy.capabilities;
	}
	if (policy.routing == cbo::SourceRouting::INPUT) {
		return children.at(definition.SourceChild());
	}
	PhysicalSourceCapabilities result {OrderPreservationType::INSERTION_ORDER, true};
	for (auto &child : children) {
		if (result.source_order == OrderPreservationType::INSERTION_ORDER) {
			result.source_order = child.source_order;
		}
		result.supports_batch_index = result.supports_batch_index && child.supports_batch_index;
	}
	if (policy.routing == cbo::SourceRouting::PROBE) {
		result.supports_batch_index = children.at(definition.SourceChild()).supports_batch_index;
	}
	return result;
}

optional<vector<PhysicalSourceCapabilities>>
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

bool HasNativeSourceRequest(const RequiredProperties &required) {
	return required.filter_scan_input || required.sample_scan_input || required.single_source ||
	       required.source_batch_index || required.preserve_source_order || required.native_source_order ||
	       required.native_source_batch_index || required.native_single_source;
}

RequiredProperties NativeSourceRequest(const RequiredProperties &required) {
	RequiredProperties result;
	result.source_batch_index = required.source_batch_index;
	result.preserve_source_order = required.preserve_source_order;
	result.native_source_order = required.native_source_order;
	result.native_source_batch_index = required.native_source_batch_index;
	result.native_single_source = required.native_single_source;
	return result;
}
using NativeSourceKind = cbo::SourceBehavior;

template <class Selection>
static void BindNativeParameters(Selection &selection, shared_ptr<const NativeCandidateParameters> parameters) {
	selection.implementation = parameters->id;
	selection.parameters = std::move(parameters);
}

} // namespace

struct NativePhysicalCandidateProvider::State {
	const NativeRuleRegistry &registry;
	ClientContext &context;
	const Memo &memo;
	NativeStatisticsProvider &statistics;
	idx_t registered_implementations = 0;
	unordered_map<hash_t, vector<shared_ptr<const NativeCandidateParameters>>> reusable_parameters;
	using MemoVersion = pair<idx_t, idx_t>;
	mutable MemoVersion observed_memo_version;
	mutable idx_t provider_version;
	struct GroupMatch {
		idx_t next = 0;
		optional<bool> supported;
	};
	mutable unordered_map<idx_t, unordered_map<idx_t, GroupMatch>> group_matches;
	mutable cbo::SelectedLayouts selected_layouts;
	string default_collation;
	idx_t perfect_hash_threshold;
	bool enable_optimizer;
	bool statistics_enabled;
	bool preserve_insertion_order;
	bool cache_operators;
	bool sample_pushdown_enabled;
	bool force_external;
	bool verify_parallelism;
	idx_t native_threads;
	cbo::SourceStatistics sources;
	cbo::CostMetadata metadata;

	MemoVersion GetMemoVersion() const {
		return {memo.GetVersion(), memo.GetRevision()};
	}

	State(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics,
	      const NativeRuleRegistry &registry_p)
	    : registry(registry_p), context(context), memo(memo), statistics(statistics),
	      observed_memo_version(GetMemoVersion()), provider_version(NextNativeProviderVersion()),
	      default_collation(Settings::Get<DefaultCollationSetting>(context)),
	      perfect_hash_threshold(Settings::Get<PerfectHtThresholdSetting>(context)),
	      enable_optimizer(Settings::Get<EnableOptimizerSetting>(context)),
	      statistics_enabled(!Optimizer::OptimizerDisabled(context, OptimizerType::STATISTICS_PROPAGATION)),
	      preserve_insertion_order(Settings::Get<PreserveInsertionOrderSetting>(context)),
	      cache_operators(Settings::Get<EnableCachingOperatorsSetting>(context)),
	      sample_pushdown_enabled(!Optimizer::OptimizerDisabled(context, OptimizerType::SAMPLING_PUSHDOWN)),
	      force_external(Settings::Get<DebugForceExternalSetting>(context)),
	      verify_parallelism(ClientConfig::GetConfig(context).verify_parallelism),
	      native_threads(TaskScheduler::GetScheduler(context).NumberOfThreads()),
	      sources(context, native_threads, verify_parallelism, statistics_enabled),
	      metadata {context, memo, statistics, sources, force_external, {}, [this]() {
		                return GetVersion();
	                }} {
	}

	idx_t GetVersion() const {
		if (TaskScheduler::GetScheduler(context).NumberOfThreads() != native_threads ||
		    ClientConfig::GetConfig(context).verify_parallelism != verify_parallelism) {
			throw InternalException("Native thread policy changed during planning");
		}
		if (Settings::Get<EnableCachingOperatorsSetting>(context) != cache_operators) {
			throw InternalException("Native operator caching policy changed during planning");
		}
		if (Settings::Get<PreserveInsertionOrderSetting>(context) != preserve_insertion_order) {
			throw InternalException("Native physical source order policy changed during planning");
		}
		if (statistics_enabled != !Optimizer::OptimizerDisabled(context, OptimizerType::STATISTICS_PROPAGATION)) {
			throw InternalException("Native aggregate statistics policy changed during planning");
		}
		if (Settings::Get<EnableOptimizerSetting>(context) != enable_optimizer) {
			throw InternalException("Native Window optimizer policy changed during planning");
		}
		if (Settings::Get<DefaultCollationSetting>(context) != default_collation) {
			throw InternalException("Native physical candidate collation changed during planning");
		}
		if (Settings::Get<PerfectHtThresholdSetting>(context) != perfect_hash_threshold) {
			throw InternalException("Native physical candidate perfect hash threshold changed during planning");
		}
		if (sample_pushdown_enabled != !Optimizer::OptimizerDisabled(context, OptimizerType::SAMPLING_PUSHDOWN)) {
			throw InternalException("Native sampling pushdown policy changed during planning");
		}
		if (force_external != Settings::Get<DebugForceExternalSetting>(context)) {
			throw InternalException("Native external execution policy changed during planning");
		}
		if (observed_memo_version != GetMemoVersion()) {
			metadata.unique_sets_cache.clear();
			group_matches.clear();
			selected_layouts.Clear();
			observed_memo_version = GetMemoVersion();
			provider_version = NextNativeProviderVersion();
		}
		return provider_version;
	}

	MemoSlotMapping Slots(GroupId from, GroupId to, NativeCandidateWork &work,
	                      optional_ptr<Memo::SlotMappingProgress> progress = nullptr) const {
		return memo.GetSlotMapping(
		    from, to, [&]() { work.Step(); }, progress);
	}

	void AppendColumns(GroupId group, NativeCandidateWork &work, vector<PropertyColumn> &result,
	                   optional_ptr<const MemoSlotMapping> slots = nullptr) const {
		auto layout = memo.GetOutputLayout(group, [&]() { work.Step(); });
		result.reserve(layout.GetColumnCount());
		while (result.size() < layout.GetColumnCount()) {
			work.Step();
			auto slot = result.size();
			result.push_back({slot, layout.GetType(slots ? slots->GetTarget(slot) : slot)});
		}
	}

	vector<PropertyColumn> Columns(GroupId group, NativeCandidateWork &work) const {
		vector<PropertyColumn> result;
		AppendColumns(group, work, result);
		return result;
	}

	void PrepareStatisticsRequests(SearchCandidate &candidate, NativeCandidateWork &work,
	                               optional_ptr<Memo::SlotMappingProgress> progress = nullptr) {
		if (candidate.children.empty()) {
			return;
		}
		const auto version = GetMemoVersion();
		const auto owner = memo.GetExpressionGroup(candidate.expression);
		const auto canonical = memo.ResolveGroup(owner);
		auto layout = memo.GetOutputLayout(canonical, [&]() { work.Step(); });
		shared_ptr<const NativeChildStatisticsColumns> dependencies;
		optional<MemoSlotMapping> output_slots;
		if (!candidate.enforcer) {
			dependencies =
			    memo.GetOperatorSnapshot(candidate.expression).GetChildStatisticsColumns([&]() { work.Step(); });
			D_ASSERT(dependencies->local.size() == candidate.children.size());
			if (owner != canonical) {
				output_slots = memo.GetSlotMapping(
				    canonical, owner, [&]() { work.Step(); }, progress);
			}
		}
		candidate.request_statistics =
		    [this, version, layout = std::move(layout), dependencies = std::move(dependencies),
		     output_slots = std::move(output_slots), children = candidate.children.size()](
		        idx_t child, const OptimizationContextKey &parent, ChildOptimizationRequest &result) {
			    if (version != GetMemoVersion() || child >= children) {
				    throw InternalException("Stale or invalid native statistics child request");
			    }
			    auto inputs = result.inputs ? *result.inputs : parent.inputs;
			    auto columns = result.inputs ? result.inputs->relational.statistics_columns : vector<PropertyColumn>();
			    if (dependencies) {
				    const auto &local = dependencies->local[child];
				    columns.insert(columns.end(), local.begin(), local.end());
			    }
			    for (auto &needed : parent.inputs.relational.statistics_columns) {
				    if (needed.slot >= layout.GetColumnCount() ||
				        !needed.type.EqualsIncludingCollation(layout.GetType(needed.slot))) {
					    throw InvalidInputException("Native statistics request changes an output slot or type");
				    }
				    if (dependencies) {
					    const auto slot = output_slots ? output_slots->GetTarget(needed.slot) : needed.slot;
					    for (auto &dependency : dependencies->forwarded[slot]) {
						    if (dependency.first == child) {
							    columns.push_back(dependency.second);
						    }
					    }
				    } else {
					    columns.push_back(needed);
				    }
			    }
			    if (!dependencies) {
				    for (auto &key : parent.required.order.keys) {
					    columns.push_back({key.slot, layout.GetType(key.slot)});
				    }
			    }
			    std::sort(columns.begin(), columns.end(),
			              [](const PropertyColumn &a, const PropertyColumn &b) { return a.slot < b.slot; });
			    columns.erase(std::unique(columns.begin(), columns.end()), columns.end());
			    inputs.relational.statistics_columns = std::move(columns);
			    result.inputs = std::move(inputs);
		    };
	}

	bool MatchesInputs(const cbo::ImplementationRule &rule, GroupExpressionId expression,
	                   NativeCandidateWork &work) const {
		const auto &children = memo.GetChildGroups(expression);
		if (!rule.first_input || children.empty()) {
			return true;
		}
		const auto &op = memo.GetOperatorSnapshot(expression).GetOperator();
		auto group = memo.ResolveGroup(children[0]);
		if (!rule.any_member) {
			return rule.first_input(op,
			                        memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(group)).GetOperator());
		}
		if (observed_memo_version != GetMemoVersion()) {
			GetVersion();
		}
		auto &check = group_matches[rule.family.index][expression.index];
		if (check.supported.has_value()) {
			return *check.supported;
		}
		while (auto member = work.NextMember(memo, group, check.next)) {
			if (rule.first_input(op, memo.GetOperatorSnapshot(*member).GetOperator())) {
				check.supported = true;
				return true;
			}
		}
		check.supported = false;
		return false;
	}

	bool RequiresCTEMaterialization(const SearchEnvironment &environment) const {
		// A recursive term schedules its events separately. A producer cannot finish a direct consumer across
		// schedules.
		return environment.resources.require_known_memory || statistics.HasRecursiveCTE();
	}

	optional_ptr<const BoundColumnRefExpression> RecursiveKeyColumn(const Expression &expression,
	                                                                NativeCandidateWork &work) const {
		optional_ptr<const Expression> input = expression;
		while (input->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
			work.budget.CheckInterrupt();
			const auto &children = input->Cast<BoundFunctionExpression>().GetChildren();
			if (children.size() != 1) {
				return nullptr;
			}
			input = children.front().get();
		}
		if (input->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return nullptr;
		}
		const auto &column = input->Cast<BoundColumnRefExpression>();
		const auto &type = column.GetReturnType();
		if (column.Depth() != 0 || type.IsNested()) {
			return nullptr;
		}
		if (type.IsIntegral()) {
			if (input.get() != &expression) {
				return nullptr;
			}
			return column;
		}
		unique_ptr<Expression> expected = column.Copy();
		ExpressionBinder::PushCollation(context, expected, type);
		if (!Expression::Equals(expression, *expected)) {
			return nullptr;
		}
		return column;
	}

	struct RecursiveKeyMatch {
		bool partial;
		idx_t residuals;
	};

	optional<RecursiveKeyMatch> MatchRecursiveKeys(GroupExpressionId expression, NativeCandidateWork &work) const {
		const auto &snapshot = memo.GetOperatorSnapshot(expression);
		const auto &join = snapshot.GetOperator().Cast<LogicalComparisonJoin>();
		const auto &children = memo.GetChildGroups(expression);
		if (!NativeAdmission::IsSupported(join, NativePhysicalImplementation::RECURSIVE_KEY_JOIN, children.size())) {
			return nullopt;
		}
		const auto &left = memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(children[0])).GetOperator();
		if (left.type == LogicalOperatorType::LOGICAL_CTE_REF && left.Cast<LogicalCTERef>().is_recurring) {
			return nullopt;
		}
		auto reader = memo.GetRepresentativeExpressionId(children[1]);
		const auto &state = memo.GetOperatorSnapshot(reader);
		if (state.GetOperator().type != LogicalOperatorType::LOGICAL_CTE_REF) {
			return nullopt;
		}
		const auto &ref = state.GetOperator().Cast<LogicalCTERef>();
		if (!ref.is_recurring || ref.correlated_columns || memo.ResolveGroup(children[1]) != children[1] ||
		    state.GetOutputBindings() != memo.GetOriginalOutputBindings(children[1])) {
			return nullopt;
		}
		auto owner = statistics.GetUniqueCTEDefinition(reader);
		if (!owner || !statistics.IsRecursiveCTEReference(reader)) {
			return nullopt;
		}
		const auto &cte = memo.GetOperatorSnapshot(*owner).GetOperator().Cast<LogicalRecursiveCTE>();
		if (cte.key_targets.empty()) {
			return nullopt;
		}
		unordered_set<idx_t> keys;
		for (auto &key : cte.key_targets) {
			work.budget.CheckInterrupt();
			keys.insert(key->Cast<BoundColumnRefExpression>().Binding().column_index.GetIndex());
		}
		const auto &bindings = snapshot.GetChildOutputBindings()[1];
		idx_t residuals = 0;
		for (auto &condition : join.conditions) {
			work.budget.CheckInterrupt();
			auto comparison = condition.GetComparisonType();
			if (comparison != ExpressionType::COMPARE_EQUAL &&
			    comparison != ExpressionType::COMPARE_NOT_DISTINCT_FROM) {
				residuals++;
				continue;
			}
			auto column = RecursiveKeyColumn(condition.GetRHS(), work);
			auto probe = RecursiveKeyColumn(condition.GetLHS(), work);
			if (!column || !probe || !column->GetReturnType().EqualsIncludingCollation(probe->GetReturnType())) {
				return nullopt;
			}
			auto index = column->Binding().column_index;
			if (!index.IsValid() || index.GetIndex() >= bindings.size() ||
			    bindings[index.GetIndex()] != column->Binding() || !keys.erase(index.GetIndex())) {
				return nullopt;
			}
		}
		if (keys.size() == cte.key_targets.size()) {
			return nullopt;
		}
		return RecursiveKeyMatch {!keys.empty(), residuals};
	}

	vector<NativePhysicalImplementation> Implementations(GroupExpressionId expression,
	                                                     NativeCandidateWork &work) const {
		const auto &op = memo.GetOperatorSnapshot(expression).GetOperator();
		const auto &children = memo.GetChildGroups(expression);
		vector<NativePhysicalImplementation> implementations;
		for (const auto &rule : registry.Implementations()) {
			if (rule.publication || rule.family == NativeFamily(NativePhysicalImplementation::RECURSIVE_KEY_JOIN)) {
				continue;
			}
			auto kind = NativeImplementation(rule.family);
			if (rule.family == NativeFamily(kind) && rule.Matches(op, children.size()) &&
			    MatchesInputs(rule, expression, work)) {
				implementations.push_back(kind);
			}
		}
		if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN && statistics.HasRecursiveCTE()) {
			if (MatchRecursiveKeys(expression, work)) {
				implementations.push_back(NativePhysicalImplementation::RECURSIVE_KEY_JOIN);
			}
			implementations.erase(
			    std::remove(implementations.begin(), implementations.end(), NativePhysicalImplementation::IE_JOIN),
			    implementations.end());
		}
		return implementations;
	}

	shared_ptr<const NativeCandidateParameters>
	FreezeCandidateParameters(GroupExpressionId expression, NativePhysicalImplementation implementation,
	                          const OrderSpec &order, idx_t estimated_cardinality,
	                          shared_ptr<const cbo::FamilyParameters> program, PhysicalOperatorId family) {
		if (registered_implementations >= 100000) {
			throw InvalidInputException("Native physical implementation limit exceeded");
		}
		const auto version = GetMemoVersion();
		const auto registration_version = observed_memo_version == version ? provider_version : GetVersion();
		auto parameters = make_shared_ptr<const NativeCandidateParameters>(NativeRegistration {
		    ImplementationId(registered_implementations), expression, implementation, family, order,
		    estimated_cardinality, registration_version, version.first, version.second, std::move(program), nullptr});
		registered_implementations++;
		return parameters;
	}

	struct RegistrationProgress {
		hash_t hash = 0;
		idx_t key = 0;
		idx_t existing = 0;
	};

	shared_ptr<const NativeCandidateParameters>
	Register(GroupExpressionId expression, NativePhysicalImplementation implementation, const OrderSpec &order,
	         idx_t estimated_cardinality, NativeCandidateWork &work, shared_ptr<const cbo::FamilyParameters> &&program,
	         PhysicalOperatorId family, optional_ptr<RegistrationProgress> progress = nullptr) {
		RegistrationProgress scratch;
		auto &cursor = progress ? *progress : scratch;
		auto &hash = cursor.hash;
		if (!cursor.key) {
			hash = CombineHash(Hash(expression.index), Hash(memo.GetVersion()));
			hash = CombineHash(hash, Hash(estimated_cardinality));
			hash = CombineHash(hash, Hash(static_cast<uint8_t>(implementation)));
			hash = CombineHash(hash, Hash(family.index));
		}
		for (; cursor.key < order.keys.size(); cursor.key++) {
			auto &key = order.keys[cursor.key];
			work.Step();
			hash = CombineHash(hash, Hash(key.slot));
			hash = CombineHash(hash, Hash(static_cast<uint8_t>(key.direction)));
			hash = CombineHash(hash, Hash(static_cast<uint8_t>(key.null_order)));
			hash = CombineHash(hash, Hash(key.collation.c_str(), key.collation.size()));
		}
		auto bucket =
		    CombineHash(hash, Hash(static_cast<uint8_t>(order.keys.empty() ? PropertyScope::LOCAL : order.scope)));
		// Reuse identities for parameter-free operators and normalized sort keys.
		const bool reusable = !program || bool(cbo::ReadParameters<vector<BoundOrderByNode>, false>(program));
		auto found = reusable_parameters.find(bucket);
		if (reusable && found != reusable_parameters.end()) {
			for (; cursor.existing < found->second.size(); cursor.existing++) {
				const auto &existing = found->second[cursor.existing];
				work.Step();
				if (existing->expression == expression && existing->implementation == implementation &&
				    existing->physical_operator == family && existing->memo_version == memo.GetVersion() &&
				    existing->memo_revision == memo.GetRevision() && existing->enforced_order == order &&
				    existing->estimated_cardinality == estimated_cardinality) {
					return existing;
				}
			}
		}
		work.Step();
		auto parameters = FreezeCandidateParameters(expression, implementation, order, estimated_cardinality,
		                                            std::move(program), family);
		if (reusable) {
			reusable_parameters[bucket].push_back(parameters);
		}
		return parameters;
	}

	const NativeCandidateParameters &ValidateParameters(const shared_ptr<const NativeCandidateParameters> &parameters,
	                                                    ImplementationId implementation) const {
		if (!implementation.IsValid() || !parameters || parameters->id != implementation) {
			throw InternalException("Missing or mismatched native implementation parameters");
		}
		const auto version = GetVersion();
		statistics.GetVersion();
		if (parameters->provider_version != version || parameters->memo_version != memo.GetVersion() ||
		    parameters->memo_revision != memo.GetRevision()) {
			throw InternalException("Stale native implementation parameters");
		}
		return *parameters;
	}

	const NativeCandidateParameters &Parameters(const CostContext &selected) const {
		const auto &parameters = ValidateParameters(NativeParameters(selected.parameters), selected.implementation);
		if (selected.key.implementations != parameters.provider_version ||
		    selected.expression != parameters.expression) {
			throw InternalException("Native selection belongs to different implementation parameters");
		}
		return parameters;
	}

	// Each preparation cursor owns one frozen child layout. Charge the caller only after lookup can finish.
	using InputSlots = cbo::InputSlots;
	struct SortCostProgress {
		vector<ColumnBinding> bindings;
		vector<idx_t> projections;
		vector<LogicalType> types;
		unique_ptr<ColumnBindingResolver> resolver;
		vector<BoundOrderByNode> orders;
		double key_bytes = 0;
		double payload_bytes = 0;
		bool variable_state = false;
		bool ready = false;
	};

	void PrepareSortCost(const vector<BoundOrderByNode> &orders, const vector<PropertyColumn> &columns,
	                     NativeCandidateWork &work, CostInput &cost, SortCostProgress &cursor) {
		D_ASSERT(!orders.empty());
		if (!cursor.ready) {
			while (cursor.types.size() < columns.size()) {
				work.Step();
				cursor.types.push_back(columns[cursor.types.size()].type);
			}
			if (!cursor.resolver) {
				cursor.resolver = make_uniq<ColumnBindingResolver>(std::move(cursor.bindings), cursor.types);
			}
			while (cursor.orders.size() < orders.size()) {
				work.Step();
				cursor.orders.push_back(orders[cursor.orders.size()].Copy());
				cursor.resolver->VisitExpression(&cursor.orders.back().expression);
			}
			duckdb::Sort sort(context, cursor.orders, cursor.types, std::move(cursor.projections));
			cursor.key_bytes = double(sort.GetKeyLayout().GetRowWidth());
			cursor.payload_bytes = double(sort.GetPayloadLayout().GetRowWidth());
			cursor.variable_state = !sort.GetKeyLayout().AllConstant() || !sort.GetPayloadLayout().AllConstant();
			work.budget.CheckInterrupt();
			cursor.ready = true;
			cursor.resolver.reset();
			cursor.orders.clear();
			cursor.types.clear();
		}
		cost.sort_key_bytes = cursor.key_bytes;
		cost.sort_payload_bytes = cursor.payload_bytes;
		cost.variable_state = cursor.variable_state;
	}

	static CostRelation EstimateRelation(const NativeStatisticsEstimate &estimate) {
		const auto rows = double(estimate.estimated_rows);
		return {rows, rows, estimate.width_bytes, estimate.has_unknown_rows, estimate.has_variable_width};
	}

	CostRelation RepresentativeRelation(GroupId group) {
		// Slot remapping does not change cardinality, total width or variable-width status.
		return EstimateRelation(statistics.GetExpressionEstimate(memo.GetRepresentativeExpressionId(group)));
	}

	struct CandidateLayout;

	void PrepareOutputLayout(GroupExpressionId expression, CandidateLayout &layout, NativeCandidateWork &work) {
		auto canonical = memo.ResolveGroup(memo.GetExpressionGroup(expression));
		if (!layout.outputs) {
			layout.outputs = Slots(memo.GetExpressionGroup(expression), canonical, work, layout.walk);
		}

		AppendColumns(canonical, work, layout.columns);
	}

	void PrepareChildRequests(const vector<GroupId> &children, CandidateLayout &layout, NativeCandidateWork &work) {
		// MakeKey canonicalizes requests once, using the physical expression's declared child groups.
		while (layout.child < children.size()) {
			if (layout.requests.size() == layout.child) {
				work.Step();
				layout.requests.emplace_back();
			}
			const auto child = children[layout.child];
			const auto root = memo.ResolveGroup(child);
			if (!layout.child_slots) {
				layout.child_slots = Slots(child, root, work, layout.walk);
			}
			// Requests use the declared child coordinates. Keep the last mapping for unary and CTE properties.
			AppendColumns(root, work, layout.requests.back().columns, *layout.child_slots);
			if (layout.child + 1 < children.size()) {
				layout.child_slots.reset();
			}
			layout.child++;
		}
	}

	struct CTESafetyFrame {
		enum class Role : uint8_t { PRODUCER, INPUT, QUERY };
		CTESafetyFrame(const CostContext &plan, Role role) : plan(plan), role(role) {
		}
		reference<const CostContext> plan;
		Role role;
		bool entered = false;
		bool checked = false;
		idx_t child = 0;
	};

	struct CTEColumnFrame {
		explicit CTEColumnFrame(const CostContext &plan) : plan(plan) {
		}
		reference<const CostContext> plan;
		bool entered = false;
		optional<MemoSlotMapping> outputs;
		optional<MemoSlotMapping> inputs;
		column_binding_map_t<optional_idx> bindings;
		idx_t child = 0;
		idx_t column = 0;
	};

	struct CTERequestProgress {
		CostContextId id;
		optional_ptr<SearchBudget> budget;
		idx_t version = 0;
		GroupExpressionId physical;
		GroupExpressionId expression;
		vector<shared_ptr<const CostContext>> children;
		vector<CTESafetyFrame> safety;
		reference_set_t<const CostContext> safe_producers;
		idx_t root = 0;
		vector<CTEColumnFrame> path;
		idx_t nodes = 0;
		Memo::SlotMappingProgress walk;
		//! Completed child slots are consumed by the parent before advancing to the next child.
		optional<vector<optional_idx>> columns;
		optional<MemoSlotMapping> output;
		optional<MemoSlotMapping> remap;
		optional<RequiredProperties> required;
		idx_t column = 0;
		idx_t distribution = 0;
		idx_t partition = 0;
		idx_t order = 0;
		OrderSpec requested;
	};
	unique_ptr<CTERequestProgress> cte_request;

	bool CTEReorderSafe(CTERequestProgress &cursor, NativeCandidateWork &work) {
		using Role = CTESafetyFrame::Role;
		auto &stack = cursor.safety;
		while (!stack.empty()) {
			auto &frame = stack.back();
			auto &plan = frame.plan.get();
			if (!frame.entered) {
				work.Step();
				if (stack.size() > 1000 || ++cursor.nodes > 100000) {
					throw InvalidInputException("Native CTE requirement graph exceeds its limit");
				}
				frame.entered = true;
			}
			if (!frame.checked) {
				const auto &snapshot = memo.GetOperatorSnapshot(plan.expression);
				const auto &op = snapshot.GetOperator();
				if (op.HasLocalSideEffects() ||
				    (op.type == LogicalOperatorType::LOGICAL_GET &&
				     op.Cast<LogicalGet>().function.stability == FunctionStability::VOLATILE)) {
					return false;
				}
				if (frame.role == Role::QUERY &&
				    (op.type == LogicalOperatorType::LOGICAL_LIMIT || op.type == LogicalOperatorType::LOGICAL_TOP_N ||
				     op.type == LogicalOperatorType::LOGICAL_SAMPLE || op.type == LogicalOperatorType::LOGICAL_WINDOW ||
				     op.type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER ||
				     op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY)) {
					return false;
				}
				const auto &scalar = snapshot.GetScalarProperties([&]() { work.Step(); });
				if (!scalar.supported_bindings || !scalar.can_push_order) {
					return false;
				}
				frame.checked = true;
				if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
					auto input = CTEBinding(plan);
					if (!input) {
						return false;
					}
					if (!cursor.safe_producers.count(*input->producer)) {
						stack.emplace_back(*input->producer, Role::PRODUCER);
					}
					continue;
				}
			}
			if (frame.child == plan.children.size()) {
				// Only completed producers can be reused. Query paths have stricter order barriers.
				if (frame.role == Role::PRODUCER) {
					cursor.safe_producers.insert(plan);
				}
				stack.pop_back();
				continue;
			}
			auto &child = plan.children[frame.child++];
			if (!child) {
				return false;
			}
			const auto role = frame.role == Role::QUERY ? Role::QUERY : Role::INPUT;
			stack.emplace_back(*child, role);
		}
		return true;
	}

	void CTEOutputColumns(TableIndex cte, NativeCandidateWork &work, CTERequestProgress &cursor) {
		auto &path = cursor.path;
		while (!path.empty()) {
			auto &frame = path.back();
			auto &plan = frame.plan.get();
			if (!frame.entered) {
				work.Step();
				if (path.size() > 1000 || ++cursor.nodes > 100000) {
					throw InvalidInputException("Native CTE column mapping exceeds its limit");
				}
				frame.entered = true;
			}
			if (plan.enforcer) {
				if (plan.children.size() != 1 || plan.children[0]->key.group != plan.key.group) {
					throw InternalException("Native CTE order mapping has an invalid enforcer");
				}
				if (!cursor.columns) {
					path.emplace_back(*plan.children[0]);
				} else {
					path.pop_back();
				}
				continue;
			}
			auto &snapshot = memo.GetOperatorSnapshot(plan.expression);
			auto &op = snapshot.GetOperator();
			if (!frame.outputs) {
				frame.outputs = Slots(memo.GetExpressionGroup(plan.expression), plan.key.group, work, cursor.walk);
			}
			auto &outputs = *frame.outputs;
			const bool ref = op.type == LogicalOperatorType::LOGICAL_CTE_REF;
			if (!ref && memo.GetChildGroups(plan.expression).size() != plan.children.size()) {
				throw InternalException("Native CTE order mapping has an invalid child graph");
			}
			if (!ref && frame.child < plan.children.size()) {
				auto &groups = memo.GetChildGroups(plan.expression);
				auto &child = *plan.children[frame.child];
				if (!cursor.columns) {
					path.emplace_back(child);
					continue;
				}
				if (!frame.inputs) {
					frame.inputs = Slots(groups[frame.child], child.key.group, work, cursor.walk);
				}
				auto &bindings = snapshot.GetChildOutputBindings()[frame.child];
				for (auto &j = frame.column; j < bindings.size(); j++) {
					work.Step();
					auto value = (*cursor.columns)[frame.inputs->GetTarget(j)];
					auto inserted = frame.bindings.emplace(bindings[j], value);
					auto &previous = inserted.first->second;
					if (!inserted.second && (previous.IsValid() != value.IsValid() ||
					                         (previous.IsValid() && previous.GetIndex() != value.GetIndex()))) {
						previous = optional_idx();
					}
				}
				cursor.columns.reset();
				frame.inputs.reset();
				frame.column = 0;
				frame.child++;
				continue;
			}
			if (!cursor.columns) {
				cursor.columns.emplace(outputs.GetColumnCount());
			}
			if (!ref || op.Cast<LogicalCTERef>().cte_index == cte) {
				for (auto &i = frame.column; i < outputs.GetColumnCount(); i++) {
					work.Step();
					if (ref) {
						(*cursor.columns)[outputs.GetTarget(i)] = i;
						continue;
					}
					auto binding = snapshot.GetOutputBindings()[i];
					if (op.type == LogicalOperatorType::LOGICAL_PROJECTION) {
						auto &expression = *op.expressions[i];
						if (expression.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
						    expression.Cast<BoundColumnRefExpression>().Depth()) {
							continue;
						}
						binding = expression.Cast<BoundColumnRefExpression>().Binding();
					}
					auto found = frame.bindings.find(binding);
					if (found != frame.bindings.end()) {
						(*cursor.columns)[outputs.GetTarget(i)] = found->second;
					}
				}
			}
			path.pop_back();
		}
	}

	optional<RequiredProperties> CTEProducerRequest(const CostContext &selected, NativeCandidateWork &work,
	                                                CTERequestProgress &cursor) {
		if (cursor.children.empty()) {
			work.Step();
			if (selected.children.size() != 2 || !selected.IsExecutable()) {
				throw InternalException("Native CTE reoptimization requires a complete selected sequence");
			}
			if (selected.children[1]->properties.order.keys.empty()) {
				return nullopt;
			}
			cursor.children = selected.children;
		}
		auto &producer = *selected.children[0];
		auto &query = *selected.children[1];
		while (cursor.root < cursor.children.size()) {
			if (cursor.safety.empty()) {
				cursor.safety.emplace_back(*cursor.children[cursor.root], cursor.root == 1
				                                                              ? CTESafetyFrame::Role::QUERY
				                                                              : CTESafetyFrame::Role::PRODUCER);
			}
			if (!CTEReorderSafe(cursor, work)) {
				return nullopt;
			}
			cursor.root++;
		}
		if (cursor.path.empty() && !cursor.columns) {
			cursor.nodes = 0;
			cursor.path.emplace_back(query);
		}
		if (!cursor.path.empty()) {
			auto &op = memo.GetOperatorSnapshot(selected.expression).GetOperator().Cast<LogicalMaterializedCTE>();
			CTEOutputColumns(op.table_index, work, cursor);
		}
		auto physical_child = memo.GetChildGroups(selected.physical_expression)[0];
		if (!cursor.output) {
			auto declared = memo.GetChildGroups(selected.expression)[0];
			cursor.output = Slots(declared, physical_child, work, cursor.walk);
		}
		if (!cursor.remap) {
			cursor.remap = Slots(producer.key.group, physical_child, work, cursor.walk);
			cursor.required = producer.key.required;
			cursor.requested.scope = query.properties.order.scope;
		}
		auto &required = *cursor.required;
		auto &remap = *cursor.remap;
		for (auto &i = cursor.column; i < required.columns.size(); i++) {
			work.Step();
			auto &slot = required.columns[i].slot;
			slot = remap.GetTarget(slot);
		}
		for (auto &i = cursor.distribution; i < required.distribution.keys.size(); i++) {
			work.Step();
			auto &key = required.distribution.keys[i];
			key = remap.GetTarget(key);
		}
		for (auto &i = cursor.partition; i < required.single_value_partitions.size(); i++) {
			work.Step();
			auto &key = required.single_value_partitions[i];
			key = remap.GetTarget(key);
		}
		for (auto &i = cursor.order; i < required.order.keys.size(); i++) {
			work.Step();
			auto &slot = required.order.keys[i].slot;
			slot = remap.GetTarget(slot);
		}
		auto &keys = cursor.requested.keys;
		auto &columns = *cursor.columns;
		while (keys.size() < query.properties.order.keys.size()) {
			work.Step();
			auto key = query.properties.order.keys[keys.size()];
			if (key.slot >= columns.size() || !columns[key.slot].IsValid()) {
				break;
			}
			auto source = columns[key.slot].GetIndex();
			if (source >= cursor.output->GetColumnCount()) {
				throw InternalException("Native CTE order mapping changes producer arity");
			}
			key.slot = cursor.output->GetTarget(source);
			keys.push_back(std::move(key));
		}
		if (keys.empty() || cursor.requested == required.order) {
			return nullopt;
		}
		required.order = std::move(cursor.requested);
		return std::move(required);
	}

	PhysicalSourceCapabilities CTESourceCapabilities(const PhysicalSourceCapabilities &producer,
	                                                 CTEExecutionPolicy policy) const {
		const bool preserve =
		    producer.source_order == OrderPreservationType::FIXED_ORDER ||
		    (producer.source_order == OrderPreservationType::INSERTION_ORDER && preserve_insertion_order);
		return {preserve ? producer.source_order : OrderPreservationType::NO_ORDER,
		        policy == CTEExecutionPolicy::MATERIALIZE ||
		            (preserve && native_threads > 1 && producer.supports_batch_index)};
	}

	optional_ptr<const CTEPlanInput> CTEBinding(const CostContext &consumer) {
		auto &ref = memo.GetOperatorSnapshot(consumer.expression).GetOperator().Cast<LogicalCTERef>();
		optional_ptr<const CTEPlanInput> result;
		for (auto &input : consumer.key.inputs.cte_plans) {
			if (input.cte != ref.cte_index) {
				continue;
			}
			if (result || !input.producer || !input.producer->IsExecutable() ||
			    input.producer->key.stage != consumer.key.stage ||
			    input.producer->key.implementations != GetVersion() ||
			    !(input.producer->key.statistics == statistics.GetVersion()) ||
			    memo.ResolveGroup(statistics.GetCTEProducerGroup(consumer.expression)) != input.producer->key.group) {
				throw InvalidInputException("Native CTE physical input does not match its producer");
			}
			result = input;
		}
		return result;
	}

	struct CTEOrderProgress {
		Memo::SlotMappingProgress walk;
		optional<MemoSlotMapping> input;
		optional<MemoSlotMapping> output;
		vector<CTEPlanInput> bindings;
	};

	void DeriveCTEProperties(const CostContext &consumer, DerivedProperties &properties, NativeCandidateWork &work,
	                         CTEOrderProgress &cursor) {
		auto cte = CTEBinding(consumer);
		if (!cte) {
			return;
		}
		if (statistics.IsRecursiveCTEReference(consumer.expression)) {
			cbo::SetNativeSourceProperties(properties, {OrderPreservationType::INSERTION_ORDER, false},
			                               preserve_insertion_order);
			return;
		}
		auto &producer = *cte->producer;
		auto sources = NativeChildSourceCapabilities({producer.properties});
		if (!sources) {
			return;
		}
		auto caps = CTESourceCapabilities((*sources)[0], cte->execution_policy);
		cbo::SetNativeSourceProperties(properties, caps, preserve_insertion_order);
		if (caps.source_order == OrderPreservationType::NO_ORDER) {
			return;
		}
		if (!cursor.input) {
			auto input = statistics.GetCTEProducerGroup(consumer.expression);
			cursor.input = Slots(producer.key.group, input, work, cursor.walk);
		}
		if (!cursor.output) {
			cursor.output = Slots(memo.GetExpressionGroup(consumer.expression), consumer.key.group, work, cursor.walk);
		}
		if (cursor.input->GetColumnCount() != cursor.output->GetColumnCount()) {
			throw InvalidInputException("Native CTE physical input changes its producer layout");
		}
		const auto &order = producer.properties.order;
		properties.order.scope = order.scope;
		auto &keys = properties.order.keys;
		while (keys.size() < order.keys.size()) {
			work.Step();
			auto key = order.keys[keys.size()];
			if (key.slot >= cursor.input->GetColumnCount()) {
				throw InvalidInputException("Native CTE producer order has an invalid output slot");
			}
			key.slot = cursor.output->GetTarget(cursor.input->GetTarget(key.slot));
			keys.push_back(std::move(key));
		}
	}

	struct CTEDeliveryProgress {
		using Mode = PipelineBroadcastExchangeConsumerMode;
		struct Branch {
			reference<const CostContext> node;
			Mode mode;
			bool waits_for_build;
			double prefix = 0;
			idx_t next_child = 0;
			optional_idx references_before = optional_idx();
			optional_ptr<const CostContext> nested_producer = nullptr;
			bool grouped_input = false;
		};

		vector<Branch> pending;
		PipelineBroadcastExchangeConsumerSummary consumers;
		double prefix_rows = 0;
		double gated_prefix_rows = 0;
		idx_t gated_readers = 0;
		idx_t grouped_readers = 0;
		reference_set_t<const CostContext> independent_producers;
		idx_t cte_references = 0;
		bool exhaustive_reader = false;
		bool blocking_sort = false;
		bool started = false;
	};

	PipelineBroadcastExchangeConsumerSummary EstimateCTEDelivery(const CostContext &owner, TableIndex cte,
	                                                             NativeCandidateWork &work,
	                                                             CTEDeliveryProgress &cursor) {
		using Mode = CTEDeliveryProgress::Mode;
		if (!cursor.started) {
			cursor.pending.push_back({*owner.children[1], Mode::UNRESOLVED, false});
			cursor.started = true;
		}
		while (!cursor.pending.empty()) {
			work.Step();
			const auto &node = cursor.pending.back().node.get();
			auto mode = cursor.pending.back().mode;
			const auto &branch = cursor.pending.back();
			const bool depends =
			    branch.references_before.IsValid() && cursor.cte_references != branch.references_before.GetIndex();
			const bool waits_for_build = branch.waits_for_build || (!branch.nested_producer && depends);
			auto prefix = cursor.pending.back().prefix;
			const auto grouped_input = branch.grouped_input;
			const auto next = cursor.pending.back().next_child;
			if (!node.parameters || (node.enforcer && NativeParameters(node.parameters)->implementation !=
			                                              NativePhysicalImplementation::ORDER)) {
				return {};
			}
			const auto &parameters = node.parameters->Get<NativeCandidateParameters>();
			const auto implementation = parameters.implementation;
			const bool aggregate = implementation == NativePhysicalImplementation::HASH_AGGREGATE ||
			                       implementation == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE ||
			                       implementation == NativePhysicalImplementation::UNGROUPED_AGGREGATE;
			if (aggregate || (mode == Mode::DIRECT && implementation == NativePhysicalImplementation::PROJECTION)) {
				// Both explicit projections and the projection extracted below an aggregate must be parallel.
				const auto &snapshot = memo.GetOperatorSnapshot(node.expression);
				if (snapshot.GetScalarProperties([&]() { work.Step(); }).requires_ordered_execution) {
					return {};
				}
			}
			// A nested body follows its producer. Publish independence only after the whole producer was visited.
			if (branch.nested_producer && !depends) {
				cursor.independent_producers.insert(*branch.nested_producer);
			}
			cursor.pending.pop_back();
			switch (implementation) {
			case NativePhysicalImplementation::TABLE_SCAN:
			case NativePhysicalImplementation::STAGED_TABLE_SCAN:
			case NativePhysicalImplementation::LOOKUP_TABLE_SCAN:
			case NativePhysicalImplementation::DUMMY_SCAN:
				if (!node.children.empty()) {
					return {};
				}
				continue;
			case NativePhysicalImplementation::COLUMN_DATA_SCAN: {
				const auto &op = memo.GetOperatorSnapshot(node.expression).GetOperator();
				if (op.type != LogicalOperatorType::LOGICAL_CTE_REF) {
					return {};
				}
				const auto binding = CTEBinding(node);
				if (binding && binding->cte != cte) {
					// Only a dependency propagates across exchanges. The sibling owns its reader and prefix.
					if (!cursor.independent_producers.count(*binding->producer)) {
						cursor.cte_references++;
					}
					continue;
				}
				cursor.cte_references++;
				if (!binding || binding->producer != owner.children[0] ||
				    binding->execution_policy != CTEExecutionPolicy::ADAPTIVE) {
					return {};
				}
				auto &consumers = cursor.consumers;
				if (mode == Mode::DIRECT) {
					consumers.direct++;
					cursor.grouped_readers += idx_t(grouped_input);
				} else if (mode == Mode::BUFFERED) {
					auto &longest = waits_for_build ? cursor.gated_prefix_rows : cursor.prefix_rows;
					longest = MaxValue(longest, prefix);
					consumers.buffered++;
					cursor.gated_readers += idx_t(waits_for_build);
				} else {
					consumers.materialized++;
					cursor.exhaustive_reader = !waits_for_build;
				}
				continue;
			}
			case NativePhysicalImplementation::HASH_AGGREGATE:
			case NativePhysicalImplementation::PERFECT_HASH_AGGREGATE:
			case NativePhysicalImplementation::UNGROUPED_AGGREGATE: {
				const auto &recipe = parameters.AggregateProgram().expressions;
				// A limit above this sink bounds output groups, not the input of its own pipeline.
				if (!recipe || (implementation == NativePhysicalImplementation::UNGROUPED_AGGREGATE &&
				                recipe->IsOrderDependent())) {
					return {};
				}
				mode = Mode::DIRECT;
				prefix = 0;
				break;
			}
			case NativePhysicalImplementation::ORDER:
				// A blocking sort consumes its entire input and does not accept direct external pushes.
				if (node.input.operation == CostOperation::SORT) {
					cursor.blocking_sort = true;
					mode = Mode::UNRESOLVED;
					prefix = 0;
				}
				break;
			case NativePhysicalImplementation::STREAMING_LIMIT: {
				const auto &limit = memo.GetOperatorSnapshot(node.expression).GetOperator().Cast<LogicalLimit>();
				if (mode != Mode::UNRESOLVED || limit.limit_val.Type() != LimitNodeType::CONSTANT_VALUE ||
				    !limit.limit_val.GetConstantValue() ||
				    (limit.offset_val.Type() != LimitNodeType::UNSET &&
				     limit.offset_val.Type() != LimitNodeType::CONSTANT_VALUE)) {
					return {};
				}
				const auto offset = limit.offset_val.Type() == LimitNodeType::CONSTANT_VALUE
				                        ? double(limit.offset_val.GetConstantValue())
				                        : 0;
				prefix = NativeCandidateAdd(double(limit.limit_val.GetConstantValue()), offset);
				mode = Mode::BUFFERED;
				break;
			}
			case NativePhysicalImplementation::MATERIALIZED_CTE:
				if (mode != Mode::UNRESOLVED || node.children.size() != 2) {
					return {};
				}
				// The nested producer starts its own pipeline. Only its body inherits the parent build dependency.
				cursor.pending.push_back(
				    {*node.children[1], mode, waits_for_build, 0, 0, cursor.cte_references, *node.children[0]});
				cursor.pending.push_back({*node.children[0], Mode::UNRESOLVED, false});
				continue;
			case NativePhysicalImplementation::UNION_ALL:
				if (mode != Mode::UNRESOLVED || node.children.size() < 2) {
					return {};
				}
				// Union siblings inherit the same dependency. Keep wide fanouts interruptible.
				if (next + 2 < node.children.size()) {
					cursor.pending.push_back({node, mode, waits_for_build, 0, next + 1});
				} else {
					cursor.pending.push_back({*node.children[next + 1], mode, waits_for_build});
				}
				cursor.pending.push_back({*node.children[next], mode, waits_for_build});
				continue;
			case NativePhysicalImplementation::HASH_JOIN:
			case NativePhysicalImplementation::PIECEWISE_MERGE_JOIN:
			case NativePhysicalImplementation::BLOCKWISE_NL_JOIN:
			case NativePhysicalImplementation::NESTED_LOOP_JOIN:
			case NativePhysicalImplementation::POSITIONAL_JOIN:
			case NativePhysicalImplementation::CROSS_PRODUCT:
				if (mode != Mode::UNRESOLVED || node.children.size() != 2) {
					return {};
				}
				// Visit the build first to distinguish independent inputs from possible exchange dependencies.
				cursor.pending.push_back({*node.children[0], mode, waits_for_build, 0, 0, cursor.cte_references});
				cursor.pending.push_back({*node.children[1], mode, false});
				continue;
			case NativePhysicalImplementation::PROJECTION:
				break;
			case NativePhysicalImplementation::FILTER:
				if (mode == Mode::BUFFERED) {
					return {};
				}
				break;
			default:
				return {};
			}
			if (node.children.size() != 1) {
				return {};
			}
			cursor.pending.push_back({*node.children[0], mode, waits_for_build, prefix});
			// Grouping creates a fresh sink pipeline. Require the scan immediately below it.
			cursor.pending.back().grouped_input =
			    aggregate && implementation != NativePhysicalImplementation::UNGROUPED_AGGREGATE;
		}
		auto consumers = cursor.consumers;
		// Multiple readers behind blocking sorts need the complete pipeline dependency graph.
		if (cursor.blocking_sort && consumers.materialized + consumers.ExchangeConsumerCount() != 1) {
			return {};
		}
		// PhysicalCTE buffers a sole reader even without a stopping limit.
		if (cursor.exhaustive_reader && consumers.materialized == 1 && !consumers.ExchangeConsumerCount()) {
			consumers.materialized = 0;
			consumers.buffered = 1;
			cursor.prefix_rows = owner.children[0]->input.output.local_rows;
		}
		if (consumers.direct) {
			// Direct pushes keep the producer live even when buffered readers cannot start yet.
			cursor.prefix_rows = MaxValue(cursor.prefix_rows, cursor.gated_prefix_rows);
		} else {
			consumers.buffered -= cursor.gated_readers;
			consumers.materialized += cursor.gated_readers;
		}
		return consumers;
	}

	idx_t TopKeyWorkers(const SearchEnvironment &environment) const {
		return MaxValue<idx_t>(1, MinValue(native_threads, MinValue(environment.resources.max_threads,
		                                                            environment.topology.workers_per_host)));
	}

	struct TopKeySourceProgress {
		vector<pair<reference<const CostContext>, idx_t>> pending;
		idx_t nodes = 0;
		idx_t sources = 0;
	};

	idx_t TopKeyStateCapacity(const CostContext &owner, NativeCandidateWork &work, TopKeySourceProgress &cursor) {
		if (owner.children.size() != 1 || !owner.children[0]) {
			throw InternalException("Stale or incomplete selected TopKey input");
		}
		if (!cursor.nodes && cursor.pending.empty()) {
			cursor.pending.emplace_back(*owner.children[0], 0);
		}
		while (!cursor.pending.empty()) {
			auto &entry = cursor.pending.back();
			auto &plan = entry.first.get();
			if (!entry.second) {
				work.Step();
				if (++cursor.nodes > 100000 || cursor.pending.size() > 1000) {
					throw InvalidInputException("Native TopKey source traversal limit exceeded");
				}
				if (plan.children.empty()) {
					cursor.sources++;
				}
			}
			if (entry.second == plan.children.size()) {
				cursor.pending.pop_back();
				continue;
			}
			auto &child = plan.children[entry.second++];
			if (!child) {
				throw InternalException("Selected TopKey input source is missing");
			}
			cursor.pending.emplace_back(*child, 0);
		}
		const auto workers = TopKeyWorkers(owner.key.environment);
		const auto maximum = std::numeric_limits<idx_t>::max();
		return cursor.sources > maximum / workers ? maximum : cursor.sources * workers;
	}

	struct FinalizationProgress {
		CostContextId id;
		optional_ptr<SearchBudget> budget;
		shared_ptr<const NativeCandidateParameters> base;
		shared_ptr<const NativeStatisticsSnapshot> statistics;
		shared_ptr<const NativeStatisticsSnapshot> baseline;
		vector<shared_ptr<const CostContext>> children;
		FinalizedCandidate result;
		unique_ptr<cbo::ColumnDataProgress> collection;
		vector<LogicalType> collection_types;
		unique_ptr<CTEDeliveryProgress> delivery;
		unique_ptr<cbo::CostPreparationTask> pricing;
		unique_ptr<CTEOrderProgress> consumer;
		unique_ptr<TopKeySourceProgress> top_key;
		shared_ptr<vector<BoundOrderByNode>> keys;
		shared_ptr<const cbo::FamilyParameters> program;
		RegistrationProgress registration;
		idx_t next_child = 0;
		bool started = false;
		bool ready = false;
	};

	void FinalizePlanCost(SearchCandidate &candidate, NativePhysicalImplementation implementation,
	                      double expression_work, const SearchEnvironment &environment, NativeCandidateWork &work,
	                      shared_ptr<const NativeTopKeyMemory> top_key = nullptr,
	                      shared_ptr<const cbo::CostProgram> pricing = nullptr) {
		work.Step();
		candidate.derive_plan_statistics = !pricing || !pricing->DerivesStatistics();
		const auto version = GetMemoVersion();
		auto base = NativeParameters(candidate.parameters);
		auto cost = candidate.cost;
		auto derive = candidate.derive;
		candidate.finalize = [this, version, base, cost, derive, implementation, environment, expression_work, pricing,
		                      top_key = std::move(top_key), finalization = shared_ptr<FinalizationProgress>()](
		                         const CostContext &owner, SearchBudget &budget,
		                         bool initial) mutable -> optional<FinalizedCandidate> {
			NativeCandidateWork work {budget, initial};
			const bool resumable =
			    !initial && owner.id.IsValid() && budget.HasLocalLimit() && !budget.HasThrowingWorkLimit();
			auto saved = initial ? nullptr : std::move(finalization);
			if (saved && (saved.use_count() != 1 || saved->id != owner.id || saved->budget.get() != &budget ||
			              saved->base != base || saved->statistics != owner.statistics ||
			              saved->baseline != owner.baseline_statistics || saved->children != owner.children ||
			              (saved->consumer && saved->consumer->bindings != owner.key.inputs.cte_plans))) {
				saved.reset();
			}
			FinalizationProgress scratch;
			auto &cursor = saved ? *saved : scratch;
			auto finish = [&](const NativeCandidateParameters &recipe) {
				auto &result = cursor.result;
				auto &program = cursor.program;
				const auto &estimate = result.statistics ? result.statistics->current : owner.statistics;
				BindNativeParameters(result, Register(recipe.expression, implementation, recipe.enforced_order,
				                                      estimate->GetCardinalityForPlan(), work, std::move(program),
				                                      recipe.physical_operator, cursor.registration));
				if (cursor.collection) {
					result.cost.column_data_block = std::move(cursor.collection->block);

				}
				return std::move(result);
			};
			try {
				if (!cursor.started) {
					work.Step();
					cursor.result.cost = cost;
					cursor.started = true;
				} else {
					budget.CheckInterrupt();
					if (cursor.ready) {
						return finish(ValidateParameters(base, base->id));
					}
					auto inputs = std::move(cursor.result.cost.inputs);
					auto output = cursor.result.cost.output;
					cursor.result.cost = cost;
					cursor.result.cost.inputs = std::move(inputs);
					cursor.result.cost.output = output;
				}
				GetVersion();
				if (version != GetMemoVersion() || !owner.statistics || !owner.baseline_statistics ||
				    owner.children.size() != cost.inputs.size()) {
					throw InternalException("Stale or incomplete native cost statistics");
				}
				auto &result = cursor.result;
				if (!cursor.next_child) {
					result.cost.output = CostRelation::FromSingleHostStatistics(*owner.statistics);
				}
				auto rows = result.cost.output.global_rows;
				for (auto &i = cursor.next_child; i < owner.children.size(); i++) {
					work.Step();
					auto &child = owner.children[i];
					if (!child || !child->statistics || !child->baseline_statistics) {
						throw InternalException("Native cost statistics require the selected child pair");
					}
					if (implementation == NativePhysicalImplementation::RECURSIVE_KEY_JOIN && i == 1 &&
					    (child->expression !=
					         memo.GetRepresentativeExpressionId(memo.GetChildGroups(owner.expression)[1]) ||
					     Parameters(*child).implementation != NativePhysicalImplementation::COLUMN_DATA_SCAN)) {
						return nullopt;
					}
					if (!std::isfinite(child->cost.global_rows) || child->cost.global_rows < 0 ||
					    !std::isfinite(child->cost.local_rows) || child->cost.local_rows < 0) {
						throw InternalException("Invalid selected child row estimate");
					}
					result.cost.inputs[i] = child->SelectedRelation();
					result.cost.output.has_unknown_rows =
					    result.cost.output.has_unknown_rows || result.cost.inputs[i].has_unknown_rows;
				}
				if (!cursor.consumer) {
					vector<reference<const DerivedProperties>> properties;
					for (auto &child : owner.children) {
						properties.push_back(child->properties);
					}
					result.properties = derive(owner.key.required, properties);
					if (implementation == NativePhysicalImplementation::COLUMN_DATA_SCAN &&
					    memo.GetOperatorSnapshot(owner.expression).GetOperator().type ==
					        LogicalOperatorType::LOGICAL_CTE_REF) {
						cursor.consumer = make_uniq<CTEOrderProgress>();
					}
				}
				if (cursor.consumer) {
					DeriveCTEProperties(owner, result.properties, work, *cursor.consumer);
				}
				auto units = result.cost.inputs.empty() ? rows : result.cost.inputs[0].local_rows;
				result.cost.extra_cpu_work =
				    pricing ? pricing->ExpressionWork(result.cost)
				            : MinValue(std::numeric_limits<double>::max(), expression_work * units);
				const bool cache_delim = result.cost.delim_producer.IsValid() && !result.cost.delim_producer.GetIndex();
				if (implementation == NativePhysicalImplementation::RECURSIVE_UNION ||
				    result.cost.recursive_using_key) {
					auto &rec = memo.GetOperatorSnapshot(owner.expression).GetOperator().Cast<LogicalRecursiveCTE>();
					vector<LogicalType> types;
					vector<AggregateObject> aggregates;
					vector<unique_ptr<Expression>> representatives;
					if (result.cost.recursive_using_key) {
						for (auto &payload : rec.payload_aggregates) {
							work.budget.CheckInterrupt();
							aggregates.emplace_back(payload->Cast<BoundAggregateExpression>());
						}
						for (auto &key : rec.key_targets) {
							work.budget.CheckInterrupt();
							unique_ptr<Expression> normalizer;
							auto index = key->Cast<BoundColumnRefExpression>().Binding().column_index.GetIndex();
							auto representative =
							    PrepareRecursiveKey(context, key->GetReturnType(), types.size(), index, normalizer);
							types.push_back(normalizer->GetReturnType());
							if (representative) {
								aggregates.emplace_back(representative->Cast<BoundAggregateExpression>());
								representatives.push_back(std::move(representative));
							}
						}
					} else {
						types = rec.internal_types;
					}
					types.push_back(LogicalType::HASH);
					TupleDataLayout layout;
					layout.Initialize(std::move(types), std::move(aggregates),
					                  TupleDataValidityType::CAN_HAVE_NULL_VALUES);
					auto memory = cbo::GroupedJoinMemory(context, layout, result.cost.output.local_rows,
					                                     result.cost.output.width_bytes, 0);
					if (!memory) {
						return nullopt;
					}
					result.cost.aggregate_memory_bytes = *memory;
				}
				if (cache_delim || implementation == NativePhysicalImplementation::RECURSIVE_UNION ||
				    implementation == NativePhysicalImplementation::RECURSIVE_UNION_ALL) {
					if (!cursor.collection) {
						cursor.collection = make_uniq<cbo::ColumnDataProgress>();
					}
					const auto build = cache_delim ? 0 : result.cost.build_child;
					cursor.collection->Prepare(metadata, owner.expression, build, *owner.children[build], work);
				}
				if (top_key) {
					if (!cursor.top_key) {
						cursor.top_key = make_uniq<TopKeySourceProgress>();
					}
					const auto capacity = TopKeyStateCapacity(owner, work, *cursor.top_key);
					result.cost.top_key_memory_bytes = top_key->PeakBytes(capacity);
				}
				const auto &recipe = ValidateParameters(base, base->id);
				auto &program = cursor.program;
				const auto enforced = recipe.EnforcedKeys();
				if (enforced) {
					if (recipe.estimated_cardinality == owner.statistics->GetCardinalityForPlan()) {
						BindNativeParameters(result, base);
						return std::move(result);
					}
					if (!program) {
						cursor.keys = make_shared_ptr<vector<BoundOrderByNode>>();
						program = cbo::FreezeParameters<false>(cursor.keys);
					}
					auto &keys = *cursor.keys;
					while (keys.size() < enforced->size()) {
						work.Step();
						keys.push_back((*enforced)[keys.size()].Copy());
					}
				}
				if (implementation == NativePhysicalImplementation::MATERIALIZED_CTE) {
					if (!cursor.collection) {
						cursor.collection = make_uniq<cbo::ColumnDataProgress>();
					}
					if (!program) {
						auto &types = cursor.collection_types;
						const auto &outputs = memo.GetOperatorSnapshot(recipe.expression).GetChildOutputTypes()[0];
						while (types.size() < outputs.size()) {
							work.Step();
							types.push_back(outputs[types.size()]);
						}
						cursor.collection->Prepare(metadata, recipe.expression, 0, *owner.children[0], work);
						auto &op =
						    memo.GetOperatorSnapshot(recipe.expression).GetOperator().Cast<LogicalMaterializedCTE>();
						if (result.cost.cte_policy == CTEExecutionPolicy::ADAPTIVE) {
							if (!cursor.delivery) {
								cursor.delivery = make_uniq<CTEDeliveryProgress>();
							}
							result.cost.cte_delivery =
							    EstimateCTEDelivery(owner, op.table_index, work, *cursor.delivery);
							const auto &delivery = result.cost.cte_delivery;
							if (delivery.direct && delivery.direct == cursor.delivery->grouped_readers &&
							    !delivery.buffered && !delivery.materialized) {
								result.cost.direct_grouped_consumers = delivery.direct;
							}
							if (delivery.buffered) {
								result.cost.consumed_rows = cursor.delivery->prefix_rows;
								if (native_threads > 1) {
									auto sources = NativeChildSourceCapabilities({owner.children[0]->properties});
									// Pending batches have their own watermark when the exchange restores order.
									const bool staged =
									    !sources || CTESourceCapabilities((*sources)[0], result.cost.cte_policy)
									                    .supports_batch_index;
									result.cost.cte_read_ahead_chunks =
									    PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * (staged ? 2 : 1);
								}
							}
						}
						auto &producer = owner.children[0]->properties;
						auto batch_index = producer.native_source_batch_index;
						if (!batch_index && producer.source_batch_index) {
							batch_index = true;
						}
						program = cbo::FreezeParameters(NativeCTEParameters::Freeze(
						    context, std::move(types), op.materialize, producer.native_source_order, batch_index,
						    result.cost.cte_policy, result.cost.direct_grouped_consumers));
					}
					result.cost.cte_materialization_rows = owner.children[0]->baseline_statistics->max_cardinality;
				}
				if (pricing && !cursor.pricing) {
					cursor.pricing = pricing->Start();
				}
				if (cursor.pricing) {
					cbo::SelectedCostInputs inputs {
					    context,
					    memo.GetOperatorSnapshot(recipe.expression).GetOperator(),
					    work,
					    memo,
					    owner,
					    sources,
					    metadata,
					    result,
					    recipe.parameters,
					    selected_layouts,
					    environment,
					    [&](idx_t slot, Memo::SlotMappingProgress &mapping) {
						    return metadata.GetFunctionInputColumns(recipe.expression, work, *owner.children.at(slot),
						                                            mapping, slot);
					    },
					    program,
					    [&](const CostContext &child) { return Parameters(child).physical_operator; },
					    [&](idx_t slot, Memo::SlotMappingProgress &mapping) {
						    return metadata.FunctionInputRelation(recipe.expression, work, *owner.children.at(slot),
						                                          slot, mapping);
					    },
					    [&]() {
						    GetVersion();
					    }};
					if (!cursor.pricing->Apply(inputs, result.cost)) {
						return nullopt;
					}
				}
				if (!program) {
					program = recipe.parameters;
				}
				// Registration may suspend after the parameter program has taken ownership of the expressions.
				cursor.ready = true;
				return finish(recipe);
			} catch (const NativeCandidateBudgetExhausted &) {
				if (resumable) {
					if (!saved) {
						saved = make_shared_ptr<FinalizationProgress>(std::move(scratch));
						saved->id = owner.id;
						saved->budget = budget;
						saved->base = base;
						saved->statistics = owner.statistics;
						saved->baseline = owner.baseline_statistics;
						saved->children = owner.children;
					}
					if (saved->consumer && saved->consumer->bindings.empty()) {
						saved->consumer->bindings = owner.key.inputs.cte_plans;
					}
					finalization = std::move(saved);
				}
				return nullopt;
			}
		};
	}

	struct SortProgress {
		vector<PropertyColumn> columns;
		double collation_functions = 0;
		unique_ptr<Expression> expression;
		vector<reference<const Expression>> pending;
		shared_ptr<vector<BoundOrderByNode>> keys = make_shared_ptr<vector<BoundOrderByNode>>();
		shared_ptr<const cbo::FamilyParameters> program;
		SortCostProgress cost;
		RegistrationProgress registration;
		optional<SearchCandidate> candidate;
		idx_t estimated_rows = 0;
	};

	struct OrderProgress {
		BindingPrefixIndex partition_outputs;
		OrderSpec order;
		bool key_paid = false;
		bool prefix_complete = false;
		SortCostProgress cost;
	};

	struct CandidateCompletion {
		CandidateCompletion(SearchCandidate &&candidate, idx_t estimated_rows)
		    : candidate(std::move(candidate)), estimated_rows(estimated_rows) {
		}

		SearchCandidate candidate;
		shared_ptr<const cbo::FamilyParameters> program;
		RegistrationProgress registration;
		idx_t estimated_rows;
		idx_t expression_count = 0;
		shared_ptr<const cbo::CostProgram> pricing;
		shared_ptr<const NativeTopKeyMemory> top_key;
		bool cost_ready = false;
	};

	struct CandidateLayout {
		bool started = false;
		vector<CostRelation> cost_inputs;
		shared_ptr<const NativeStatisticsSnapshot> representative_input;
		unique_ptr<CandidateCompletion> completion;
		unique_ptr<NativeTopKeyMemoryBuilder> top_key;
		unique_ptr<OrderProgress> ordered;
		unique_ptr<SortProgress> sort;
		optional<MemoSlotMapping> outputs;
		optional<MemoSlotMapping> child_slots;
		vector<optional_idx> partition_slots;
		vector<idx_t> partition_input;
		Memo::SlotMappingProgress walk;
		vector<PropertyColumn> columns;
		vector<RequiredProperties> requests;
		idx_t child = 0;
		InputSlots inputs;
		unique_ptr<cbo::RequestCostTask> request_cost;
		vector<optional_idx> output_to_input;
		vector<optional_idx> input_to_output;
		idx_t output = 0;
		bool output_paid = false;
	};

	struct Preparation {
		GroupId group;
		idx_t version;
		GroupExpressionId physical;
		RequiredProperties required;
		SearchEnvironment environment;
		optional_ptr<SearchBudget> budget;
		idx_t validated = 0;
		CandidateLayout layout;
	};
	unique_ptr<Preparation> suspended;

	optional<ImplementationTemplate> Publish(const shared_ptr<const cbo::PhysicalPublication> &snapshot_rule,
	                                         idx_t version_index, GroupExpressionId expression,
	                                         NativeCandidateWork &work) {
		const auto &rule = *snapshot_rule;
		if (!rule.versions[version_index].model) {
			return nullopt;
		}
		vector<GroupExpressionId> path;
		vector<shared_ptr<const NativeOperatorSnapshot>> semantics;
		vector<reference<const LogicalOperator>> operators;
		auto current = expression;
		for (auto type : rule.pattern) {
			auto snapshot = memo.GetOperatorSnapshotOwner(current);
			const auto &logical = snapshot->GetOperator();
			const auto &inputs = memo.GetChildGroups(current);
			if (logical.type != type || inputs.size() != rule.Inputs().size() || logical.HasLocalSideEffects() ||
			    memo.GetExpressionGroup(current) != memo.ResolveGroup(memo.GetExpressionGroup(current))) {
				return nullopt;
			}
			for (auto input : inputs) {
				if (input != memo.ResolveGroup(input)) {
					return nullopt;
				}
			}
			const auto &scalar = snapshot->GetScalarProperties([&]() { work.Step(); });
			if (!scalar.supported_bindings || !scalar.can_push_order || scalar.has_expression_barrier ||
			    scalar.requires_ordered_execution) {
				return nullopt;
			}
			// This ABI accepts transparent interior layouts only.
			if (!path.empty() && (snapshot->GetOutputBindings() != snapshot->GetChildOutputBindings()[0] ||
			                      semantics.back()->GetChildOutputBindings()[0] != snapshot->GetOutputBindings() ||
			                      logical.types != snapshot->GetChildOutputTypes()[0])) {
				return nullopt;
			}
			path.push_back(current);
			semantics.push_back(snapshot);
			operators.emplace_back(logical);
			if (path.size() < rule.pattern.size()) {
				current = memo.GetRepresentativeExpressionId(inputs.at(0));
			}
		}
		if (!rule.supports(operators)) {
			return nullopt;
		}
		auto op = rule.Instantiate({snapshot_rule, version_index, std::move(path), std::move(semantics)});
		if (!op || op->snapshot != snapshot_rule || &op->version != &rule.versions.at(version_index)) {
			throw InternalException("Publication changed its selected snapshot or version");
		}
		ImplementationTemplate result;
		result.children = op->Inputs(memo, expression);
		result.physical.op = op;
		result.physical.origin = expression;
		result.physical.implementation = rule.family;
		result.physical.implementation_version = GetVersion();
		return result;
	}

	SearchCandidate PreparePublication(const PhysicalExpressionDescriptor &descriptor, NativeCandidateWork &work,
	                                   CandidateLayout &layout, const RequiredProperties &required) {
		const auto &op = *descriptor.op->TryCast<cbo::PublishedOperator>();
		const auto group = memo.GetExpressionGroup(descriptor.origin);
		auto inputs = op.Inputs(memo, descriptor.origin);
		const auto &rules = registry.Implementations();
		if (std::none_of(rules.begin(), rules.end(), [&](const cbo::ImplementationRule &rule) {
			    return rule.publication == op.snapshot && rule.family == descriptor.implementation;
		    })) {
			throw InternalException("Foreign published implementation snapshot");
		}
		AppendColumns(group, work, layout.columns);
		PrepareChildRequests(inputs, layout, work);
		SearchCandidate result;
		result.expression = descriptor.origin;
		result.physical_operator = descriptor.implementation;
		result.op = descriptor.op;
		result.executable = true;
		result.children = std::move(inputs);
		result.derive_plan_statistics = true;
		if (!op.UnaryCoverage()) {
			PrepareStatisticsRequests(result, work, layout.walk);
		}
		for (idx_t slot = 0; slot < layout.requests.size(); slot++) {
			op.RequireInput(slot, required, layout.requests[slot]);
		}
		result.child_request = [requests = std::move(layout.requests)](idx_t slot, const OptimizationContextKey &,
		                                                               const vector<shared_ptr<const CostContext>> &) {
			return ChildOptimizationRequest(requests.at(slot));
		};
		auto output = NativeCandidateProperties(std::move(layout.columns));
		if (registered_implementations >= 100000) {
			throw InvalidInputException("Physical implementation limit exceeded");
		}
		const auto estimate = statistics.GetExpressionEstimate(descriptor.origin);
		auto parameters = make_shared_ptr<const NativeCandidateParameters>(
		    NativeRegistration {ImplementationId(registered_implementations++),
		                        descriptor.origin,
		                        NativePhysicalImplementation::PUBLISHED,
		                        descriptor.implementation,
		                        {},
		                        estimate.estimated_rows,
		                        GetVersion(),
		                        memo.GetVersion(),
		                        memo.GetRevision(),
		                        {},
		                        descriptor.op});
		BindNativeParameters(result, parameters);
		result.finalize = [parameters, output](const CostContext &owner, SearchBudget &,
		                                       bool) -> optional<FinalizedCandidate> {
			FinalizedCandidate fixed;
			BindNativeParameters(fixed, parameters);
			fixed.properties = output;
			const auto &definition = *parameters->publication;
			fixed.cost = owner.PrepareLocalInput(definition);
			vector<reference<const DerivedProperties>> inputs;
			for (const auto &child : owner.children) {
				inputs.emplace_back(child->properties);
			}
			definition.DeriveProperties(inputs, fixed.properties);
			return fixed;
		};
		return result;
	}

	ImplementationTemplate Implement(GroupExpressionId expression, PhysicalOperatorId implementation) const {
		for (const auto &rule : registry.Implementations()) {
			if (rule.family == implementation) {
				return rule.Apply(memo, expression);
			}
		}
		throw InternalException("Missing native implementation rule");
	}

	optional<SearchCandidate> Build(GroupExpressionId expression, NativePhysicalImplementation implementation,
	                                const RequiredProperties &required, const SearchEnvironment &environment,
	                                NativeCandidateWork &work,
	                                PhysicalOperatorId requested_family = PhysicalOperatorId(),
	                                optional_ptr<CandidateLayout> resume = nullptr,
	                                GroupExpressionId physical = GroupExpressionId()) {
		if (resume && resume->completion) {
			return CompleteCandidate(*resume->completion, implementation, required, environment, work, resume->walk);
		}
		if (!resume || !resume->started) {
			work.Step();
			if (resume) {
				resume->started = true;
			}
		} else {
			work.budget.CheckInterrupt();
		}
		const auto version = GetMemoVersion();
		const auto &snapshot = memo.GetOperatorSnapshot(expression);
		const auto &op = snapshot.GetOperator();
		ImplementationTemplate seed;
		if (!physical.IsValid()) {
			if (!requested_family.IsValid()) {
				requested_family = implementation == NativePhysicalImplementation::MATERIALIZED_CTE &&
				                           RequiresCTEMaterialization(environment)
				                       ? PhysicalOperatorId(native_family::MATERIALIZED)
				                       : NativeFamily(implementation);
			}
			seed = Implement(expression, requested_family);
		}
		const auto &children = physical.IsValid() ? memo.GetChildGroups(physical) : seed.children;
		auto definition = physical.IsValid() ? memo.GetPhysicalExpression(physical).op : seed.physical.op;
		if (!definition) {
			throw InternalException("Missing native physical definition");
		}
		auto properties = NativeCandidateProperties({});
		if (!definition->AcceptsArity(children.size())) {
			throw InternalException("Invalid native physical input count");
		}
		definition->DeriveLocalProperties(properties);
		const auto &scalar = snapshot.GetScalarProperties([&]() { work.Step(); });
		auto expression_count = scalar.node_count;
		const auto can_push_order = scalar.can_push_order;
		if (!scalar.supported_bindings || !NativeAdmission::IsSupported(op, implementation, children.size())) {
			return nullopt;
		}
		const auto positional = definition->Positional(required.positional_input, scalar);
		if (required.positional_input != PositionalInput::NONE && positional != PositionalInput::SCAN &&
		    positional != required.positional_input) {
			return nullopt;
		}
		if (required.sample_scan_input && !properties.sample_scan_input) {
			return nullopt;
		}
		if (required.filter_scan_input && !properties.filter_scan_input) {
			return nullopt;
		}
		const auto source_kind = definition->Sources();
		const bool cte = implementation == NativePhysicalImplementation::MATERIALIZED_CTE;
		const bool required_materialization = cte && RequiresCTEMaterialization(environment);
		const bool materialize_cte = cte && definition->TryCast<cbo::PhysicalMaterializedCTE>();
		if (required_materialization && !materialize_cte) {
			return nullopt;
		}

		const bool cte_scan = op.type == LogicalOperatorType::LOGICAL_CTE_REF;
		const idx_t source_child = definition->SourceChild();
		if (required.single_source && source_kind == NativeSourceKind::MULTIPLE) {
			return nullopt;
		}
		SearchCandidate result;
		result.physical_operator = definition->family;
		result.expression = expression;
		result.op = definition;
		result.children = children;
		CandidateLayout scratch;
		auto &layout = resume ? *resume : scratch;
		PrepareOutputLayout(expression, layout, work);
		auto &output_slots = *layout.outputs;
		properties.positional_input = positional;
		auto pricing = definition->PrepareCost(scalar);
		cbo::RequestCostInputs request_inputs {context,
		                                       memo,
		                                       statistics,
		                                       sources,
		                                       expression,
		                                       metadata,
		                                       scalar,
		                                       required,
		                                       environment,
		                                       work,
		                                       [&]() { GetVersion(); },
		                                       *definition,
		                                       output_slots,
		                                       layout.child_slots,
		                                       layout.representative_input};
		if (pricing && !layout.request_cost) {
			layout.request_cost = pricing->StartRequest();
		}
		if (layout.request_cost && !layout.request_cost->Derive(request_inputs, output_slots, properties)) {
			return nullopt;
		}
		PrepareChildRequests(children, layout, work);
		const bool transparent = definition->PreservesOrder();
		const bool partition_transparent = definition->PreservesPartitions();
		if (!required.single_value_partitions.empty() && !partition_transparent &&
		    !(layout.request_cost && layout.request_cost->RequestsPartitions()) &&
		    properties.single_value_partitions != required.single_value_partitions) {
			return nullopt;
		}
		const bool ordered = implementation == NativePhysicalImplementation::ORDER ||
		                     implementation == NativePhysicalImplementation::TOP_N;
		auto &input_slots = layout.inputs;
		auto &child_slots = layout.child_slots;
		if ((transparent || ordered) && (children.size() == 1 || cte)) {
			const auto &outputs = snapshot.GetOutputBindings();
			D_ASSERT(child_slots && source_child + 1 == children.size());
			const bool is_projection = definition->MapsExpressions();
			if (transparent) {
				layout.output_to_input.resize(layout.columns.size());
			}
			layout.input_to_output.resize(layout.requests[source_child].columns.size());
			for (auto &i = layout.output; i < outputs.size(); i++) {
				if (!layout.output_paid) {
					work.Step();
					layout.output_paid = true;
				}
				optional_idx raw;
				if (is_projection) {
					const auto &item = *op.expressions[i];
					raw = input_slots.Resolve(snapshot, item, work);
				} else {
					raw = input_slots.Find(snapshot, source_child, outputs[i], work);
				}
				layout.output_paid = false;
				if (!raw.IsValid()) {
					continue;
				}
				const auto target = output_slots.GetTarget(i);
				if (transparent) {
					layout.output_to_input[target] = raw;
				}
				// Repeated columns use the first canonical output, even after a group permutation.
				auto &output = layout.input_to_output[child_slots->GetTarget(raw.GetIndex())];
				if (!output.IsValid() || target < output.GetIndex()) {
					output = target;
				}
			}
		}

		if (partition_transparent) {
			while (layout.partition_input.size() < required.single_value_partitions.size()) {
				work.Step();
				auto slot = required.single_value_partitions[layout.partition_input.size()];
				if (slot >= layout.output_to_input.size() || !layout.output_to_input[slot].IsValid()) {
					return nullopt;
				}
				const auto raw = layout.output_to_input[slot].GetIndex();
				layout.requests[0].single_value_partitions.push_back(raw);
				layout.partition_input.push_back(child_slots->GetTarget(raw));
			}
		}
		if (layout.request_cost && !layout.request_cost->RequireInputs(request_inputs, layout.requests)) {
			return nullopt;
		}

		// Later costing and statistics work can still pause. Keep the original layout for that retry.
		properties.columns = resume ? layout.columns : std::move(layout.columns);
		auto child_requests = resume ? layout.requests : std::move(layout.requests);
		auto output_to_input = resume ? layout.output_to_input : std::move(layout.output_to_input);
		auto input_to_output = resume ? layout.input_to_output : std::move(layout.input_to_output);
		for (idx_t slot = 0; slot < child_requests.size(); slot++) {
			definition->RequireInput(slot, required, child_requests[slot]);
			if (definition->Role(slot) == cbo::InputRole::BUILD) {
				result.cost.build_child = slot;
			}
		}
		if (source_kind == NativeSourceKind::PROBE && definition->Role(source_child) == cbo::InputRole::INPUT) {
			child_requests[source_child].single_source = required.single_source;
		}
		vector<idx_t> partition_input;
		if (partition_transparent) {
			partition_input = resume ? layout.partition_input : std::move(layout.partition_input);
		}
		const auto partition_source = memo.GetPartitionedOrderSource(expression);
		if (ordered || partition_source.IsValid()) {
			if (!layout.ordered) {
				layout.ordered = make_uniq<OrderProgress>();
			}
			auto &cursor = *layout.ordered;
			cursor.order.scope = PropertyScope::GLOBAL;
			const auto &source = partition_source.IsValid() ? memo.GetOperatorSnapshot(partition_source) : snapshot;
			const auto &orders = implementation == NativePhysicalImplementation::TOP_N
			                         ? op.Cast<LogicalTopN>().orders
			                         : source.GetOperator().Cast<LogicalOrder>().orders;
			while (!cursor.prefix_complete && cursor.order.keys.size() < orders.size()) {
				auto &key = orders[cursor.order.keys.size()];
				if (!cursor.key_paid) {
					work.Step();
					cursor.key_paid = true;
				}
				optional_idx output;
				if (partition_source.IsValid()) {
					// The partition UNION inherits the visible prefix of its original ORDER.
					if (key.expression->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
						auto binding = key.expression->Cast<BoundColumnRefExpression>().Binding();
						auto slot =
						    cursor.partition_outputs.Find(source.GetOutputBindings(), binding, [&]() { work.Step(); });
						if (slot.IsValid()) {
							output = output_slots.GetTarget(slot.GetIndex());
						}
					}
				} else {
					auto slot = input_slots.Resolve(snapshot, *key.expression, work);
					if (slot.IsValid() && slot.GetIndex() < input_to_output.size()) {
						output = input_to_output[child_slots->GetTarget(slot.GetIndex())];
					}
				}
				cursor.key_paid = false;
				if (!output.IsValid()) {
					cursor.prefix_complete = true;
					break;
				}
				const auto &type = key.expression->GetReturnType();
				cursor.order.keys.push_back(
				    {output.GetIndex(), key.type, key.null_order,
				     type.id() == LogicalTypeId::VARCHAR ? StringType::GetCollation(type) : ""});
			}
			properties.order = resume ? cursor.order : std::move(cursor.order);
		}
		const bool push_order = transparent && can_push_order;
		vector<optional_idx> order_inputs;
		if (push_order) {
			if (partition_transparent) {
				order_inputs = output_to_input;
			} else {
				order_inputs = std::move(output_to_input);
			}
		}
		// Selected children deliver properties in canonical coordinates.
		if (partition_transparent && child_slots && !child_slots->IsIdentity()) {
			auto &mapped = layout.partition_slots;
			mapped.reserve(output_to_input.size());
			while (mapped.size() < output_to_input.size()) {
				work.Step();
				auto slot = output_to_input[mapped.size()];
				mapped.push_back(slot.IsValid() ? optional_idx(child_slots->GetTarget(slot.GetIndex())) : slot);
			}
			output_to_input = resume ? mapped : std::move(mapped);
		}
		result.derive = [this, definition, arity = children.size(), properties = std::move(properties),
		                 input_to_output = std::move(input_to_output), output_to_input = std::move(output_to_input),
		                 transparent, partition_transparent, partition_input = std::move(partition_input), source_kind,
		                 source_child, cte, cte_scan, partition_output = required.single_value_partitions](
		                    const RequiredProperties &, const vector<reference<const DerivedProperties>> &selected) {
			auto derived = properties;
			definition->DeriveProperties(selected, derived);

			auto sources = NativeChildSourceCapabilities(selected);
			if (!cte && !cte_scan && (sources || source_kind == NativeSourceKind::SINGLE) && selected.size() == arity) {
				cbo::SetNativeSourceProperties(
				    derived, DescribeSources(*definition, sources ? *sources : vector<PhysicalSourceCapabilities>()),
				    preserve_insertion_order);
			}
			if (partition_transparent && !selected.empty() && selected[0].get().partition_source.source.IsValid()) {
				auto &source = selected[0].get().partition_source;
				derived.partition_source.source = source.source;
				derived.partition_source.columns.resize(properties.columns.size());
				bool mapped = false;
				for (idx_t i = 0; i < output_to_input.size(); i++) {
					if (!output_to_input[i].IsValid()) {
						continue;
					}
					auto input = output_to_input[i].GetIndex();
					if (input >= source.columns.size()) {
						throw InternalException("Native partition source lost an input slot");
					}
					derived.partition_source.columns[i] = source.columns[input];
					mapped = mapped || source.columns[input].IsValid();
				}
				if (!mapped) {
					derived.partition_source = NativePartitionSource();
				}
			}
			derived.single_source = source_kind == NativeSourceKind::SINGLE ||
			                        (source_kind == NativeSourceKind::PROBE && selected.size() > source_child &&
			                         selected[source_child].get().single_source);
			if (source_kind == NativeSourceKind::SINGLE) {
				derived.native_single_source = true;
			} else if (source_kind == NativeSourceKind::MULTIPLE) {
				derived.native_single_source = false;
			} else if (selected.size() > source_child) {
				derived.native_single_source = cbo::NativeSingleSourceProof(selected[source_child]);
			}
			if (!partition_input.empty() && !selected.empty() &&
			    selected[0].get().single_value_partitions == partition_input) {
				derived.single_value_partitions = partition_output;
			}
			if (transparent && selected.size() > source_child) {
				derived.order.scope = selected[source_child].get().order.scope;
				for (auto key : selected[source_child].get().order.keys) {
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
		auto estimate = statistics.GetExpressionEstimate(expression);
		result.cost.output = EstimateRelation(estimate);
		const auto rows = result.cost.output.global_rows;
		result.cost.topology = environment.topology;
		auto &cost_inputs = resume ? layout.cost_inputs : result.cost.inputs;
		while (cost_inputs.size() < children.size()) {
			auto child = children[cost_inputs.size()];
			work.Step();
			if (layout.request_cost && layout.request_cost->NeedsColumns()) {
				layout.representative_input = statistics.GetGroupStatisticsSnapshot(child);
				const auto child_rows = double(layout.representative_input->estimated_rows);
				cost_inputs.push_back({child_rows, child_rows, layout.representative_input->width_bytes,
				                       !layout.representative_input->rows.IsValid(),
				                       layout.representative_input->has_variable_width});
			} else {
				cost_inputs.push_back(RepresentativeRelation(child));
			}
		}

		if (resume) {
			result.cost.inputs = cost_inputs;
		}
		result.cost.extra_cpu_work =
		    MinValue(std::numeric_limits<double>::max(),
		             double(expression_count) * (result.cost.inputs.empty() ? result.cost.output.local_rows
		                                                                    : result.cost.inputs[0].local_rows));
		shared_ptr<const NativeTopKeyMemory> top_key;
		definition->ConfigureCost(result.cost);
		shared_ptr<const cbo::FamilyParameters> request_parameters;
		if (layout.request_cost && !layout.request_cost->Quote(request_inputs, result.cost, request_parameters)) {
			return nullopt;
		}
		if (pricing) {
			result.cost.extra_cpu_work = pricing->ExpressionWork(result.cost);
		}
		if (layout.request_cost) {
			if (auto bound = layout.request_cost->Bind()) {
				pricing = std::move(bound);
			}
		}
		// Resolve metadata-dependent work and layouts. The physical definition fixes the algorithm.
		switch (result.cost.operation) {
		case CostOperation::RECURSIVE_KEY_JOIN: {
			auto match = MatchRecursiveKeys(expression, work);
			if (environment.topology.hosts != 1 || !match) {
				return nullopt;
			}
			result.cost.recursive_partial_key = match->partial;
			pricing = cbo::RecursiveProbeCost(scalar, match->residuals);
			result.cost.extra_cpu_work = pricing->ExpressionWork(result.cost);
			break;
		}
		case CostOperation::SORT: {
			auto &order = op.Cast<LogicalOrder>();
			const auto &raw_bindings = snapshot.GetChildOutputBindings()[0];
			auto &cost = layout.ordered->cost;
			if (!cost.ready && !cost.resolver) {
				while (cost.bindings.size() < raw_bindings.size()) {
					work.Step();
					cost.bindings.push_back(raw_bindings[cost.bindings.size()]);
				}
				while (cost.projections.size() < order.projection_map.size()) {
					work.Step();
					cost.projections.push_back(order.projection_map[cost.projections.size()]);
				}
			}
			PrepareSortCost(order.orders, child_requests[0].columns, work, result.cost, cost);
			break;
		}
		case CostOperation::TOP_KEY_FILTER: {
			auto &filter = op.Cast<LogicalTopKeyFilter>();
			if (!layout.top_key) {
				layout.top_key = make_uniq<NativeTopKeyMemoryBuilder>();
			}
			auto &builder = *layout.top_key;
			while (builder.KeyCount() < filter.orders.size()) {
				work.Step();
				builder.AddKey(filter.orders[builder.KeyCount()].expression->GetReturnType());
			}
			top_key = make_shared_ptr<const NativeTopKeyMemory>(
			    builder.Describe(filter.limit, TopKeyWorkers(environment), [&]() { work.Step(); }));
			auto &memory = *top_key;
			result.cost.sort_key_bytes = memory.key_bytes;
			result.cost.fixed_memory_bytes = memory.initial_bytes;
			result.cost.top_key_memory_bytes = memory.peak_bytes;
			result.cost.variable_state = memory.variable_width;
			break;
		}

		default:
			break;
		}
		result.child_request = [child_requests = std::move(child_requests), output_to_input = std::move(order_inputs),
		                        source_child, push_order](idx_t index, const OptimizationContextKey &context_key,
		                                                  const vector<shared_ptr<const CostContext>> &) {
			const auto &required = context_key.required;
			if (index >= child_requests.size()) {
				throw InternalException("Invalid native physical child request");
			}
			auto request = child_requests[index];
			if (push_order && index == source_child) {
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
		if (version != GetMemoVersion()) {
			throw InternalException("Memo changed during native physical candidate registration");
		}
		CandidateCompletion completion(std::move(result), estimate.estimated_rows);
		completion.program = std::move(request_parameters);
		completion.expression_count = expression_count;
		completion.pricing = std::move(pricing);
		completion.top_key = std::move(top_key);
		return CompleteCandidate(std::move(completion), implementation, required, environment, work, resume);
	}

	SearchCandidate CompleteCandidate(CandidateCompletion &&completion, NativePhysicalImplementation implementation,
	                                  const RequiredProperties &required, const SearchEnvironment &environment,
	                                  NativeCandidateWork &work, optional_ptr<CandidateLayout> resume) {
		try {
			return CompleteCandidate(completion, implementation, required, environment, work,
			                         resume ? &resume->walk : nullptr);
		} catch (const NativeCandidateBudgetExhausted &) {
			if (resume) {
				resume->completion = make_uniq<CandidateCompletion>(std::move(completion));
			}
			throw;
		}
	}

	SearchCandidate CompleteCandidate(CandidateCompletion &cursor, NativePhysicalImplementation implementation,
	                                  const RequiredProperties &required, const SearchEnvironment &environment,
	                                  NativeCandidateWork &work, optional_ptr<Memo::SlotMappingProgress> walk) {
		auto &result = cursor.candidate;
		const auto expression = result.expression;
		if (!result.parameters) {
			BindNativeParameters(result,
			                     Register(expression, implementation, {}, cursor.estimated_rows, work,
			                              std::move(cursor.program), result.physical_operator, cursor.registration));
		}
		if (!cursor.cost_ready) {
			FinalizePlanCost(result, implementation, double(cursor.expression_count), environment, work, cursor.top_key,
			                 cursor.pricing);
			cursor.cost_ready = true;
		}
		// All earlier mappings are complete. Reuse the walk for the reverse statistics coordinates.
		PrepareStatisticsRequests(result, work, walk);
		result.complete_for_template = !HasNativeSourceRequest(required) && result.op->ReusesSeed();
		result.executable = true;
		return std::move(result);
	}

	enum class SourceRequestRouting : uint8_t {
		OWN,
		PASS,
		CTE_QUERY,
		ALL,
		PROBE,
		SAMPLE_BATCH,
		SAMPLE_ORDERED,
		SAMPLE_PARALLEL
	};
	struct SourceRequestVariant {
		SourceRequestRouting routing;
		optional<OrderPreservationType> order;
		optional_idx first_non_insertion;
		optional<bool> single_source;
		optional_idx no_batch_child;
		optional<PhysicalSourceCapabilities> cte_producer = nullopt;
		bool materialized_cte = false;
	};

	vector<SourceRequestVariant> SourceVariants(GroupExpressionId expression, const SearchCandidate &candidate,
	                                            NativePhysicalImplementation implementation,
	                                            const RequiredProperties &required,
	                                            const SearchEnvironment &environment, NativeCandidateWork &work) {
		work.Step();
		auto &op = memo.GetOperatorSnapshot(expression).GetOperator();
		auto routing = SourceRequestRouting::OWN;
		switch (implementation) {
		case NativePhysicalImplementation::MATERIALIZED_CTE: {
			vector<SourceRequestVariant> result {
			    {SourceRequestRouting::CTE_QUERY, nullopt, optional_idx(), nullopt, optional_idx()}};
			if (required.native_source_order || required.native_source_batch_index || required.source_batch_index ||
			    required.preserve_source_order) {
				for (auto order : {OrderPreservationType::NO_ORDER, OrderPreservationType::INSERTION_ORDER,
				                   OrderPreservationType::FIXED_ORDER}) {
					for (auto batch : {false, true}) {
						work.Step();
						auto variant = result[0];
						variant.cte_producer = PhysicalSourceCapabilities {order, batch};
						result.push_back(std::move(variant));
					}
				}
			}
			if (!RequiresCTEMaterialization(environment)) {
				const auto adaptive_count = result.size();
				for (idx_t index = 0; index < adaptive_count; index++) {
					work.Step();
					auto variant = result[index];
					variant.materialized_cte = true;
					result.push_back(std::move(variant));
				}
			}
			return result;
		}
		case NativePhysicalImplementation::COLUMN_DATA_SCAN:
			if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
				return {{routing, nullopt, optional_idx(), nullopt, optional_idx()}};
			}
			break;
		case NativePhysicalImplementation::SAMPLE_SCAN:
		case NativePhysicalImplementation::SAMPLE: {
			auto &options = *op.Cast<LogicalSample>().sample_options;
			if (options.method != SampleMethod::RESERVOIR_SAMPLE &&
			    !(options.method == SampleMethod::SYSTEM_SAMPLE && !options.is_percentage)) {
				return {{SourceRequestRouting::PASS, nullopt, optional_idx(), nullopt, optional_idx()}};
			}
			DerivedProperties facts;
			cbo::SetNativeSourceProperties(facts, {OrderPreservationType::INSERTION_ORDER, false},
			                               preserve_insertion_order);
			facts.single_source = true;
			facts.native_single_source = true;
			const bool own_ok = facts.Satisfies(NativeSourceRequest(required), environment.topology);
			if (options.method == SampleMethod::RESERVOIR_SAMPLE) {
				return own_ok ? vector<SourceRequestVariant> {{SourceRequestRouting::OWN, nullopt, optional_idx(),
				                                               nullopt, optional_idx()}}
				              : vector<SourceRequestVariant> {};
			}
			vector<SourceRequestVariant> result;
			if (native_threads > 1 && own_ok) {
				result.push_back(
				    {SourceRequestRouting::SAMPLE_BATCH, nullopt, optional_idx(), nullopt, optional_idx()});
			}
			result.push_back({SourceRequestRouting::SAMPLE_ORDERED, nullopt, optional_idx(), nullopt, optional_idx()});
			if (!required.preserve_source_order) {
				for (auto order : {OrderPreservationType::NO_ORDER, OrderPreservationType::INSERTION_ORDER}) {
					if ((order == OrderPreservationType::INSERTION_ORDER && preserve_insertion_order) ||
					    (required.native_source_order && *required.native_source_order != order)) {
						continue;
					}
					result.push_back(
					    {SourceRequestRouting::SAMPLE_PARALLEL, order, optional_idx(), nullopt, optional_idx()});
				}
			}
			return result;
		}
		case NativePhysicalImplementation::WINDOW: {
			auto program = cbo::DescribeWindow(metadata, expression, work);
			bool blocking = false;
			for (auto &group : program.groups) {
				work.Step();
				blocking = blocking || group.mode != NativeWindowMode::STREAMING;
			}
			if (!blocking) {
				return {{SourceRequestRouting::PASS, nullopt, optional_idx(), nullopt, optional_idx()}};
			}
			DerivedProperties facts;
			cbo::NativeWindowSourceProgress progress;
			cbo::SetNativeSourceProperties(facts, cbo::DescribeWindowSource(program, {}, work, progress),
			                               preserve_insertion_order);
			facts.single_source = true;
			facts.native_single_source = true;
			vector<SourceRequestVariant> result;
			if (facts.Satisfies(NativeSourceRequest(required), environment.topology)) {
				result.push_back({SourceRequestRouting::OWN, nullopt, optional_idx(), nullopt, optional_idx()});
				result.push_back({SourceRequestRouting::OWN, nullopt, optional_idx(), false, optional_idx()});
			}
			result.push_back({SourceRequestRouting::PASS, nullopt, optional_idx(), true, optional_idx()});
			return result;
		}
		default:
			break;
		}
		switch (candidate.op->SourceProperties().routing) {
		case cbo::SourceRouting::ALL:
			routing = SourceRequestRouting::ALL;
			break;
		case cbo::SourceRouting::INPUT:
			routing = SourceRequestRouting::PASS;
			break;
		case cbo::SourceRouting::PROBE:
			routing = SourceRequestRouting::PROBE;
			break;
		case cbo::SourceRouting::OWN:
			break;
		}
		if (routing == SourceRequestRouting::PASS) {
			return {{routing, nullopt, optional_idx(), nullopt, optional_idx()}};
		}
		if (routing == SourceRequestRouting::OWN) {
			DerivedProperties facts;
			cbo::SetNativeSourceProperties(facts, DescribeSources(*candidate.op, {}), preserve_insertion_order);
			facts.single_source = candidate.op->Sources() == NativeSourceKind::SINGLE;
			facts.native_single_source = facts.single_source;
			return facts.Satisfies(NativeSourceRequest(required), environment.topology)
			           ? vector<SourceRequestVariant> {{routing, nullopt, optional_idx(), nullopt, optional_idx()}}
			           : vector<SourceRequestVariant> {};
		}
		if (routing == SourceRequestRouting::ALL && required.native_single_source && *required.native_single_source) {
			return {};
		}
		vector<OrderPreservationType> orders;
		if (required.native_source_order) {
			orders.push_back(*required.native_source_order);
		} else if (required.preserve_source_order) {
			orders.push_back(OrderPreservationType::FIXED_ORDER);
			if (preserve_insertion_order) {
				orders.push_back(OrderPreservationType::INSERTION_ORDER);
			}
		} else {
			return {{routing, nullopt, optional_idx(), nullopt, optional_idx()}};
		}
		vector<SourceRequestVariant> result;
		auto order_request = NativeSourceRequest(required);
		order_request.native_source_batch_index = nullopt;
		order_request.native_single_source = nullopt;
		for (auto order : orders) {
			work.Step();
			DerivedProperties facts;
			cbo::SetNativeSourceProperties(facts, {order, true}, preserve_insertion_order);
			if (!facts.Satisfies(order_request, environment.topology)) {
				continue;
			}
			if (order == OrderPreservationType::INSERTION_ORDER) {
				result.push_back({routing, order, optional_idx(), nullopt, optional_idx()});
			} else {
				for (idx_t i = 0; i < memo.GetChildGroups(expression).size(); i++) {
					work.Step();
					result.push_back({routing, order, optional_idx(i), nullopt, optional_idx()});
				}
			}
		}
		return result;
	}

	vector<SearchCandidate> SourceSeedCandidates(GroupId group, const RequiredProperties &required,
	                                             const SearchEnvironment &environment, NativeCandidateWork &work) {
		vector<SearchCandidate> result;
		if (!SupportsRequest(group, required, environment, work)) {
			return result;
		}
		idx_t descriptors = 0;
		idx_t position = 0;
		while (auto member = work.NextMember(memo, group, position)) {
			const auto expression = *member;
			for (auto implementation : Implementations(expression, work)) {
				idx_t optimization_requests[] = {1, 1};
				auto candidate = Build(expression, implementation, required, environment, work);
				if (!candidate) {
					continue;
				}
				optional<SearchCandidate> materialized_cte;
				if (implementation == NativePhysicalImplementation::MATERIALIZED_CTE &&
				    !RequiresCTEMaterialization(environment)) {
					materialized_cte = Build(expression, implementation, required, environment, work,
					                         PhysicalOperatorId(native_family::MATERIALIZED));
				}
				for (const auto &variant :
				     SourceVariants(expression, *candidate, implementation, required, environment, work)) {
					const auto &base = variant.materialized_cte ? materialized_cte : candidate;
					if (!base) {
						continue;
					}
					const bool negative_batch =
					    required.native_source_batch_index && !*required.native_source_batch_index;
					auto branches = negative_batch && variant.routing == SourceRequestRouting::ALL
					                    ? base->children.size()
					                    : idx_t(1);
					for (idx_t branch = 0; branch < branches; branch++) {
						work.Step();
						auto size = MaxValue<idx_t>(base->children.size(), 1);
						if (size > 100000 - descriptors) {
							throw InvalidInputException("Native source request alternatives exceed their limit");
						}
						descriptors += size;
						auto selection = variant;
						if (negative_batch && (variant.routing == SourceRequestRouting::ALL ||
						                       variant.routing == SourceRequestRouting::PROBE)) {
							selection.no_batch_child =
							    optional_idx(variant.routing == SourceRequestRouting::ALL ? branch : 0);
						}
						auto choice = *base;
						if (variant.routing == SourceRequestRouting::SAMPLE_ORDERED) {
							auto streaming = Build(expression, implementation, required, environment, work,
							                       OrderedSampleFamily(implementation));
							if (!streaming) {
								continue;
							}
							choice = std::move(*streaming);
						}
						auto child_request = choice.child_request;
						choice.child_request = [child_request,
						                        selection](idx_t index, const OptimizationContextKey &context_key,
						                                   const vector<shared_ptr<const CostContext>> &previous) {
							const auto &required = context_key.required;
							auto result = child_request(index, context_key, previous);
							auto &request = result.required;
							if (selection.cte_producer && index == 0) {
								request.native_source_order = selection.cte_producer->source_order;
								request.native_source_batch_index = selection.cte_producer->supports_batch_index;
							} else if (selection.routing == SourceRequestRouting::SAMPLE_BATCH) {
								request.preserve_source_order = true;
								request.source_batch_index = true;
								request.native_source_batch_index = true;
							} else if (selection.routing == SourceRequestRouting::SAMPLE_ORDERED ||
							           selection.routing == SourceRequestRouting::SAMPLE_PARALLEL) {
								request.single_source = required.single_source;
								request.source_batch_index = required.source_batch_index;
								request.native_source_batch_index = required.native_source_batch_index;
								request.native_single_source = required.native_single_source;
								request.native_source_order = required.native_source_order;
								if (selection.routing == SourceRequestRouting::SAMPLE_ORDERED) {
									request.preserve_source_order = true;
								} else {
									request.native_source_order = selection.order;
								}
							} else if (selection.routing == SourceRequestRouting::PASS ||
							           (selection.routing == SourceRequestRouting::CTE_QUERY && index == 1)) {
								request.single_source = request.single_source || required.single_source;

								request.source_batch_index = required.source_batch_index;
								request.preserve_source_order = required.preserve_source_order;
								request.native_source_order = required.native_source_order;
								request.native_source_batch_index = required.native_source_batch_index;
								request.native_single_source = required.native_single_source;
							} else if (selection.routing != SourceRequestRouting::OWN &&
							           selection.routing != SourceRequestRouting::CTE_QUERY) {
								const bool batch =
								    required.source_batch_index || required.native_source_batch_index.value_or(false);
								const bool relevant = selection.routing == SourceRequestRouting::ALL || index == 0;
								request.source_batch_index = batch && relevant;
								if (batch && relevant && required.native_source_batch_index) {
									request.native_source_batch_index = true;
								}
								if (selection.routing == SourceRequestRouting::PROBE && index == 0) {
									request.native_single_source = required.native_single_source;
								}
								if (selection.order && (!selection.first_non_insertion.IsValid() ||
								                        index <= selection.first_non_insertion.GetIndex())) {
									request.native_source_order =
									    selection.first_non_insertion.IsValid() &&
									            index == selection.first_non_insertion.GetIndex()
									        ? *selection.order
									        : OrderPreservationType::INSERTION_ORDER;
								}
							}
							if (selection.single_source) {
								if (*selection.single_source) {
									request.single_source = true;
									if (!request.native_single_source) {
										request.native_single_source = true;
									}
								} else {
									request.native_single_source = false;
								}
							}
							if (selection.no_batch_child.IsValid() && index == selection.no_batch_child.GetIndex()) {
								request.native_source_batch_index = false;
							}
							return result;
						};
						choice.optimization_request = optimization_requests[variant.materialized_cte]++;
						result.push_back(std::move(choice));
					}
				}
			}
		}
		auto sort = Sort(group, required, environment, work);
		if (sort) {
			if (descriptors >= 100000) {
				throw InvalidInputException("Native source request alternatives exceed their limit");
			}
			result.push_back(std::move(*sort));
		}
		return result;
	}

	optional<SearchCandidate> Sort(GroupId group, const RequiredProperties &required,
	                               const SearchEnvironment &environment, NativeCandidateWork &work,
	                               optional_ptr<CandidateLayout> resume = nullptr) {
		if (required.order.keys.empty() || !required.single_value_partitions.empty()) {
			return nullopt;
		}

		SortProgress scratch;
		if (resume && !resume->sort)
			resume->sort = make_uniq<SortProgress>();
		auto &cursor = resume ? *resume->sort : scratch;
		auto &columns = cursor.columns;
		auto &collation_functions = cursor.collation_functions;
		if (!cursor.candidate) {
			AppendColumns(group, work, columns);
			auto &enforced_keys = *cursor.keys;
			while (enforced_keys.size() < required.order.keys.size()) {
				auto &key = required.order.keys[enforced_keys.size()];
				auto &expression = cursor.expression;
				auto &pending = cursor.pending;
				if (!expression) {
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
					expression = make_uniq<BoundColumnRefExpression>(
					    columns[key.slot].type, ColumnBinding(TableIndex(0), ProjectionIndex(key.slot)));
					ExpressionBinder::PushCollation(context, expression, comparison_type);
					pending.emplace_back(*expression);
				}
				while (!pending.empty()) {
					work.Step();
					auto &current = pending.back().get();
					pending.pop_back();
					if (current.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
						collation_functions = NativeCandidateAdd(collation_functions, 1);
					}
					ExpressionIterator::EnumerateChildren(
					    current, [&](const Expression &child) { pending.emplace_back(child); });
				}
				enforced_keys.emplace_back(key.direction, key.null_order, std::move(expression));
			}
			auto properties = NativeCandidateProperties(columns);
			auto definition = make_shared_ptr<cbo::PhysicalOrderEnforcer>(
			    NativeFamily(NativePhysicalImplementation::ORDER), required.order);
			definition->DeriveLocalProperties(properties);
			cbo::SetNativeSourceProperties(properties, {OrderPreservationType::FIXED_ORDER, true},
			                               preserve_insertion_order);
			if (!properties.Satisfies(required, environment.topology)) {
				return nullopt;
			}
			cursor.candidate.emplace();
			auto &result = *cursor.candidate;
			result.physical_operator = NativeFamily(NativePhysicalImplementation::ORDER);
			result.expression = memo.GetRepresentativeExpressionId(group);
			result.children = {group};
			result.enforcer = true;
			result.op = definition;
			RequiredProperties child;
			definition->RequireInput(0, required, child);
			child.columns = columns;
			result.child_request = [child](idx_t index, const OptimizationContextKey &,
			                               const vector<shared_ptr<const CostContext>> &) {
				if (index) {
					throw InternalException("Invalid native sort enforcer child");
				}
				return ChildOptimizationRequest(child);
			};
			result.derive = [properties](const RequiredProperties &,
			                             const vector<reference<const DerivedProperties>> &) {
				return properties;
			};
			auto estimate = statistics.GetExpressionEstimate(result.expression);
			result.op->ConfigureCost(result.cost);
			result.cost.output = EstimateRelation(estimate);
			result.cost.extra_cpu_work =
			    MinValue(std::numeric_limits<double>::max(), collation_functions * result.cost.output.global_rows);
			result.cost.inputs = {result.cost.output};

			cursor.estimated_rows = estimate.estimated_rows;
		}
		auto &result = *cursor.candidate;
		if (!cursor.cost.ready) {
			if (!cursor.cost.resolver) {
				while (cursor.cost.bindings.size() < columns.size()) {
					work.Step();
					cursor.cost.bindings.emplace_back(TableIndex(0), ProjectionIndex(cursor.cost.bindings.size()));
				}
			}
			PrepareSortCost(*cursor.keys, columns, work, result.cost, cursor.cost);
			result.cost.topology = environment.topology;
		}
		if (!result.parameters) {
			if (!cursor.program) {
				cursor.program = cbo::FreezeParameters<false>(cursor.keys);
			}
			BindNativeParameters(result,
			                     Register(result.expression, NativePhysicalImplementation::ORDER, required.order,
			                              cursor.estimated_rows, work, std::move(cursor.program),
			                              result.physical_operator, cursor.registration));
		}
		FinalizePlanCost(result, NativePhysicalImplementation::ORDER, collation_functions, environment, work);
		PrepareStatisticsRequests(result, work);
		result.executable = true;
		return std::move(result);
	}

	bool SupportsRequest(GroupId group, const RequiredProperties &required, const SearchEnvironment &environment,
	                     NativeCandidateWork &work, optional_ptr<idx_t> validated = nullptr) const {
		work.budget.CheckInterrupt();
		if (!validated || !*validated) {
			required.Validate(environment.topology);
		}
		const auto properties = NativeCandidateProperties({});
		if (environment.topology.hosts != 1 || !properties.rewindability.Satisfies(required.rewindability) ||
		    !properties.distribution.Satisfies(required.distribution)) {
			return false;
		}
		const auto layout = memo.GetOutputLayout(group, [&] { work.Step(); });
		idx_t local = 0;
		auto &position = validated ? *validated : local;
		for (; position < required.columns.size(); position++) {
			auto &column = required.columns[position];
			work.Step();
			if (column.slot >= layout.GetColumnCount() ||
			    !column.type.EqualsIncludingCollation(layout.GetType(column.slot))) {
				return false;
			}
		}
		return true;
	}
	SearchCandidateBatch Prepare(GroupId group, GroupExpressionId physical_expression,
	                             const RequiredProperties &required, const SearchEnvironment &environment,
	                             SearchBudget &budget);
};

NativePhysicalCandidateProvider::NativePhysicalCandidateProvider(ClientContext &context, const Memo &memo,
                                                                 NativeStatisticsProvider &statistics)
    : NativePhysicalCandidateProvider(context, memo, statistics, DefaultImplementationRules()) {
}

NativePhysicalCandidateProvider::NativePhysicalCandidateProvider(ClientContext &context, const Memo &memo,
                                                                 NativeStatisticsProvider &statistics,
                                                                 const NativeRuleRegistry &registry)
    : state(make_uniq<State>(context, memo, statistics, registry)) {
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
const NativeCandidateParameters &
NativePhysicalCandidateProvider::GetParameters(const SearchCandidate &candidate) const {
	const auto &parameters =
	    state->ValidateParameters(NativeParameters(candidate.parameters), candidate.implementation);
	if (parameters.expression != candidate.expression || parameters.physical_operator != candidate.physical_operator) {
		throw InternalException("Native candidate belongs to different implementation parameters");
	}
	return parameters;
}

const NativeCandidateParameters &
NativePhysicalCandidateProvider::GetParameters(const FinalizedCandidate &candidate) const {
	return state->ValidateParameters(NativeParameters(candidate.parameters), candidate.implementation);
}

const NativeCandidateParameters &NativePhysicalCandidateProvider::GetParameters(const CostContext &selected) const {
	return state->Parameters(selected);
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
	if (HasNativeSourceRequest(required)) {
		auto candidates = state->SourceSeedCandidates(group, required, environment, work);
		return candidates.empty() ? nullopt : optional<SearchCandidate>(std::move(candidates[0]));
	}
	auto expression = state->memo.GetRepresentativeExpressionId(group);
	for (auto implementation : state->Implementations(expression, work)) {
		auto candidate = state->Build(expression, implementation, required, environment, work);
		if (candidate &&
		    (state->memo.GetOperatorSnapshot(expression).GetOperator().type == LogicalOperatorType::LOGICAL_CTE_REF ||
		     required.order.keys.empty() ||
		     candidate->derive(required, {}).Satisfies(required, environment.topology))) {
			return candidate;
		}
	}
	return state->Sort(group, required, environment, work);
}
vector<SearchCandidate> NativePhysicalCandidateProvider::GetSeedCandidates(GroupId group,
                                                                           const RequiredProperties &required,
                                                                           const SearchEnvironment &environment,
                                                                           SearchBudget &budget) {
	vector<SearchCandidate> result;
	if (HasNativeSourceRequest(required)) {
		NativeCandidateWork work {budget, true};
		return state->SourceSeedCandidates(state->memo.ResolveGroup(group), required, environment, work);
	}
	auto first = GetSeedCandidate(group, required, environment, budget);
	if (!first) {
		return result;
	}
	const auto first_kind = GetParameters(*first).implementation;
	const auto first_expression = state->memo.GetRepresentativeExpressionId(state->memo.ResolveGroup(group));
	if (state->memo.GetOperatorSnapshot(first_expression).GetOperator().type == LogicalOperatorType::LOGICAL_CTE_REF) {
		result.push_back(std::move(*first));
		NativeCandidateWork work {budget, true};
		auto sort = state->Sort(group, required, environment, work);
		if (sort) {
			result.push_back(std::move(*sort));
		}
		return result;
	}
	const bool adaptive_cte = first_kind == NativePhysicalImplementation::MATERIALIZED_CTE &&
	                          first->cost.cte_policy == CTEExecutionPolicy::ADAPTIVE;
	const bool needs_alternatives =
	    first->cost.memory_check_deferred || first_kind == NativePhysicalImplementation::LIMITED_DISTINCT ||
	    first_kind == NativePhysicalImplementation::SAMPLE_SCAN || first_kind == NativePhysicalImplementation::SAMPLE ||
	    first_kind == NativePhysicalImplementation::POSITIONAL_SCAN;
	result.push_back(std::move(*first));
	if (!needs_alternatives) {
		return result;
	}
	NativeCandidateWork work {budget, true};
	group = state->memo.ResolveGroup(group);
	auto expression = state->memo.GetRepresentativeExpressionId(group);
	for (auto implementation : state->Implementations(expression, work)) {
		work.Step();
		if (implementation == NativePhysicalImplementation::SAMPLE ||
		    implementation == NativePhysicalImplementation::SAMPLE_SCAN) {
			auto streaming = state->Build(expression, implementation, required, environment, work,
			                              OrderedSampleFamily(implementation));
			if (streaming) {
				result.push_back(std::move(*streaming));
			}
		}
		const bool materialized_cte = implementation == first_kind && adaptive_cte;
		if (implementation == first_kind && !materialized_cte) {
			continue;
		}
		auto candidate =
		    state->Build(expression, implementation, required, environment, work,
		                 materialized_cte ? PhysicalOperatorId(native_family::MATERIALIZED) : PhysicalOperatorId());
		if (candidate && (required.order.keys.empty() ||
		                  candidate->derive(required, {}).Satisfies(required, environment.topology))) {
			result.push_back(std::move(*candidate));
		}
	}
	return result;
}

bool NativePhysicalCandidateProvider::AppendImplementationTemplates(GroupExpressionId expression, SearchBudget &budget,
                                                                    ImplementationTemplateCursor &cursor) {
	idx_t position = 0;
	NativeCandidateWork work {budget, false};
	try {
		const auto version = state->GetVersion();
		for (auto implementation : state->Implementations(expression, work)) {
			for (const auto &rule : state->registry.Implementations()) {
				if (rule.publication || NativeImplementation(rule.family) != implementation) {
					continue;
				}
				if (position++ < cursor.expressions.size()) {
					continue;
				}
				work.Step();
				auto alternative = rule.Apply(state->memo, expression);
				auto &physical = alternative.physical;
				physical.implementation_version = version;
				cursor.expressions.push_back(std::move(alternative));
			}
		}
		idx_t published = 0;
		for (const auto &rule : state->registry.Implementations()) {
			if (!rule.publication || !rule.Matches(state->memo.GetOperatorSnapshot(expression).GetOperator(),
			                                       state->memo.GetChildGroups(expression).size())) {
				continue;
			}
			for (idx_t index = 0; index < rule.publication->versions.size(); index++) {
				if (published++ < cursor.next_input) {
					continue;
				}
				auto alternative = state->Publish(rule.publication, index, expression, work);
				work.Step();
				if (alternative) {
					cursor.expressions.push_back(std::move(*alternative));
				}
				cursor.next_input++;
			}
		}
	} catch (const NativeCandidateBudgetExhausted &) {
		return false;
	}
	return true;
}

SearchCandidateBatch NativePhysicalCandidateProvider::State::Prepare(GroupId group,
                                                                     GroupExpressionId physical_expression,
                                                                     const RequiredProperties &required,
                                                                     const SearchEnvironment &environment,
                                                                     SearchBudget &budget) {
	NativeCandidateWork work {budget, false};
	SearchCandidateBatch result;
	auto saved = std::move(suspended);
	const auto version = GetVersion();
	if (saved &&
	    (saved->group != group || saved->version != version || saved->physical != physical_expression ||
	     saved->budget.get() != &budget || !(saved->required == required) || !(saved->environment == environment))) {
		saved.reset();
	}
	const bool resumable = budget.HasLocalLimit() && !budget.HasThrowingWorkLimit();
	idx_t validated = saved ? saved->validated : 0;
	optional<CandidateLayout> scratch;
	optional_ptr<CandidateLayout> progress;
	if (saved) {
		progress = saved->layout;
	} else if (resumable) {
		scratch.emplace();
		progress = *scratch;
	}
	try {
		optional_ptr<const PhysicalExpressionDescriptor> physical;
		if (physical_expression.IsValid()) {
			physical = memo.GetPhysicalExpression(physical_expression);
			if (physical->implementation_version != version) {
				throw InternalException("Invalid native implementation template");
			}
		}
		if (!SupportsRequest(group, required, environment, work, validated)) {
			return result;
		}
		optional<SearchCandidate> candidate;

		if (physical && physical->op && physical->op->TryCast<cbo::PublishedOperator>()) {
			CandidateLayout temporary;
			candidate = PreparePublication(*physical, work, progress ? *progress : temporary, required);
		} else if (!physical || physical->enforcer) {
			if (physical && (NativeImplementation(physical->implementation) != NativePhysicalImplementation::ORDER ||
			                 !(physical->order == required.order))) {
				throw InternalException("Foreign native enforcer template");
			}
			candidate = Sort(group, required, environment, work, progress);
			if (candidate && physical) {
				if (!physical->op || !candidate->op->Matches(*physical->op)) {
					throw InternalException("Foreign native order definition");
				}
				candidate->op = physical->op;
			}
		} else {
			auto expression = physical->origin;
			auto implementation = NativeImplementation(physical->implementation);
			auto alternatives = Implementations(expression, work);
			if (std::find(alternatives.begin(), alternatives.end(), implementation) == alternatives.end()) {
				throw InternalException("Foreign native implementation template");
			}
			candidate = Build(expression, implementation, required, environment, work, physical->implementation,
			                  progress, physical_expression);
		}
		if (candidate) {
			if (physical) {
				if (candidate->enforcer != physical->enforcer ||
				    candidate->physical_operator != physical->implementation ||
				    candidate->children != memo.GetChildGroups(physical_expression)) {
					throw InternalException("Native recipe differs from its implementation template");
				}
				candidate->physical_expression = physical_expression;
			}
			result.candidates.push_back(std::move(*candidate));
		}
	} catch (const NativeCandidateBudgetExhausted &) {
		if (resumable) {
			if (!saved) {
				saved = make_uniq<Preparation>();
				saved->group = group;
				saved->version = version;
				saved->physical = physical_expression;
				saved->budget = budget;
				saved->required = required;
				saved->environment = environment;
				saved->layout = std::move(*scratch);
			}
			saved->validated = validated;
			suspended = std::move(saved);
		}
		result.complete = false;
	}
	return result;
}

SearchCandidateBatch NativePhysicalCandidateProvider::PrepareCandidate(GroupExpressionId physical_expression,
                                                                       const RequiredProperties &required,
                                                                       const SearchEnvironment &environment,
                                                                       SearchBudget &budget) {
	auto origin = state->memo.GetPhysicalExpression(physical_expression).origin;
	auto group = state->memo.ResolveGroup(state->memo.GetExpressionGroup(origin));
	return state->Prepare(group, physical_expression, required, environment, budget);
}

SearchCandidateBatch NativePhysicalCandidateProvider::GetEnforcers(const CostContext &selected, SearchBudget &budget) {
	auto group = selected.key.group;
	auto &required = selected.key.required;
	auto &environment = selected.key.environment;
	if (selected.properties.Satisfies(required, environment.topology)) {
		return {};
	}
	return state->Prepare(state->memo.ResolveGroup(group), GroupExpressionId(), required, environment, budget);
}
vector<vector<idx_t>> NativePhysicalCandidateProvider::GetUniqueSets(GroupId group, SearchBudget &budget) {
	state->GetVersion();
	state->statistics.GetVersion();
	NativeCandidateWork work {budget, true};
	return state->metadata.UniqueSets(group, work);
}

optional<vector<column_t>> NativePhysicalCandidateProvider::GetSingleValuePartitionColumns(const CostContext &input,
                                                                                           const vector<idx_t> &columns,
                                                                                           SearchBudget &budget) const {
	return state->metadata.PartitionColumns(input, columns, budget);
}

PhysicalSourceCapabilities NativePhysicalCandidateProvider::GetSourceCapabilities(const CostContext &input,
                                                                                  SearchBudget &budget,
                                                                                  bool initial) const {
	NativeCandidateWork work {budget, initial};
	const auto implementation_version = state->GetVersion();
	const auto statistics_version = state->statistics.GetVersion();
	idx_t nodes = 0;
	std::function<PhysicalSourceCapabilities(const CostContext &, idx_t)> describe;
	describe = [&](const CostContext &selected, idx_t depth) -> PhysicalSourceCapabilities {
		work.Step();
		if (depth >= 1000 || ++nodes > 100000) {
			throw InvalidInputException("Selected native source graph exceeds its limit");
		}
		if (selected.key.implementations != implementation_version ||
		    !(selected.key.statistics == statistics_version)) {
			throw InternalException("Stale native source selection");
		}
		auto &recipe = GetParameters(selected);
		const auto expected_children =
		    selected.enforcer ? idx_t(1) : state->memo.GetChildGroups(recipe.expression).size();
		if (selected.children.size() != expected_children || selected.expression != recipe.expression) {
			throw InternalException("Selected native source graph has a different recipe or arity");
		}
		vector<PhysicalSourceCapabilities> children;
		for (auto &child : selected.children) {
			if (!child) {
				throw InternalException("Selected native source graph has a missing child");
			}
			children.push_back(describe(*child, depth + 1));
		}
		if (selected.enforcer) {
			if (recipe.implementation != NativePhysicalImplementation::ORDER) {
				throw InternalException("Selected native source enforcer is not a sort");
			}
			return {OrderPreservationType::FIXED_ORDER, true};
		}
		auto &op = state->memo.GetOperatorSnapshot(recipe.expression).GetOperator();
		if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			auto cte = state->CTEBinding(selected);
			if (!cte) {
				throw InvalidInputException("Native CTE source capabilities require a selected producer");
			}
			if (state->statistics.IsRecursiveCTEReference(recipe.expression)) {
				return {OrderPreservationType::INSERTION_ORDER, false};
			}
			return state->CTESourceCapabilities(describe(*cte->producer, depth + 1), cte->execution_policy);
		}
		if (auto window = recipe.GetProgram<NativeWindowRecipe>()) {
			auto program = window->Copy();
			cbo::NativeWindowSourceProgress progress;
			return cbo::DescribeWindowSource(program, children.at(0), work, progress);
		}
		if (auto sample = recipe.GetProgram<NativeSampleRecipe>()) {
			auto program = sample->Copy();
			return cbo::SampleSources(program, children.at(0));
		}
		const auto &physical = state->memo.GetPhysicalExpression(selected.physical_expression);
		if (!physical.op || physical.op->family != recipe.physical_operator) {
			throw InternalException("Changed selected source definition");
		}
		return DescribeSources(*physical.op, children);
	};
	auto result = describe(input, 0);
	if (state->GetVersion() != implementation_version || !(state->statistics.GetVersion() == statistics_version)) {
		throw InternalException("Stale native source metadata");
	}
	return result;
}

} // namespace duckdb

namespace duckdb {
optional<RequiredProperties> NativePhysicalCandidateProvider::GetCTEProducerRequest(const CostContext &selected,
                                                                                    SearchBudget &budget) {
	if (selected.enforcer || state->memo.GetOperatorSnapshot(selected.expression).GetOperator().type !=
	                             LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
		return nullopt;
	}
	NativeCandidateWork work {budget, false};
	const auto version = state->GetVersion();
	auto saved = std::move(state->cte_request);
	if (saved && (saved->budget.get() != &budget || saved->version != version || saved->id != selected.id ||
	              saved->expression != selected.expression || saved->physical != selected.physical_expression ||
	              saved->children != selected.children)) {
		saved.reset();
	}
	State::CTERequestProgress scratch;
	try {
		return state->CTEProducerRequest(selected, work, saved ? *saved : scratch);
	} catch (const NativeCandidateBudgetExhausted &) {
		if (selected.id.IsValid() && budget.HasLocalLimit() && !budget.HasThrowingWorkLimit()) {
			if (!saved) {
				saved = make_uniq<State::CTERequestProgress>(std::move(scratch));
				saved->budget = budget;
				saved->version = version;
				saved->id = selected.id;
				saved->expression = selected.expression;
				saved->physical = selected.physical_expression;
			}
			state->cte_request = std::move(saved);
		}
		return nullopt;
	}
}
} // namespace duckdb
