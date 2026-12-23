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
#include "duckdb/optimizer/cbo/native_type_width.hpp"
#include "duckdb/optimizer/cbo/operators/native_relational.hpp"
#include "duckdb/common/map.hpp"
#include "duckdb/optimizer/cbo/native_scalar_walk.hpp"
#include "duckdb/optimizer/projection_batch.hpp"
#include "duckdb/function/aggregate/update_cost.hpp"
#include "duckdb/function/scalar/projection_cost.hpp"
#include "duckdb/function/scalar/string_cost.hpp"
#include "duckdb/function/window/window_aggregate_function.hpp"
#include "duckdb/function/window/window_executor.hpp"
#include "duckdb/function/window/window_shared_expressions.hpp"
#include "duckdb/common/reference_map.hpp"
#include "column_data_cost.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/execution/operator/aggregate/physical_limited_distinct.hpp"
#include "duckdb/execution/top_key_plan.hpp"
#include "duckdb/planner/operator/logical_top_key_filter.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/execution/sample_plan.hpp"
#include "duckdb/planner/operator/logical_sample.hpp"
#include "duckdb/planner/operator/logical_explain.hpp"
#include "duckdb/execution/radix_ht_memory.hpp"
#include "duckdb/execution/radix_partitioned_hashtable.hpp"
#include "duckdb/execution/aggregate_state_spilling.hpp"
#include "duckdb/execution/aggregate_hashtable.hpp"
#include "duckdb/execution/base_aggregate_hashtable.hpp"
#include "duckdb/common/clustered_aggregate.hpp"
#include "duckdb/execution/mark_join_metadata.hpp"
#include "duckdb/execution/ht_entry.hpp"
#include "duckdb/execution/operator/aggregate/distinct_aggregate_data.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/statistics/string_stats.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/execution/aggregate_plan.hpp"
#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_helper.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/execution/window_planner.hpp"
#include "duckdb/execution/operator/aggregate/physical_window.hpp"
#include "duckdb/execution/operator/aggregate/physical_streaming_window.hpp"
#include "duckdb/common/sorting/sort_strategy.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/optimizer/relation_properties.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/optimizer/cbo/binding_prefix_index.hpp"
#include "duckdb/optimizer/cbo/physical_candidate.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/set_operation_plan.hpp"
#include "duckdb/common/types/row/tuple_data_layout.hpp"
#include "duckdb/common/sorting/sort.hpp"
#include "duckdb/execution/column_binding_resolver.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "selected_layouts.hpp"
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

struct NativeWindowSourceProgress {
	idx_t next = 0;
	PhysicalSourceCapabilities result;
};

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

PhysicalSourceCapabilities DescribeWindowSource(const NativeWindowPlan &program, PhysicalSourceCapabilities input,
                                                optional_ptr<NativeCandidateWork> work,
                                                NativeWindowSourceProgress &progress) {
	if (!progress.next) {
		progress.result = input;
	}
	auto &result = progress.result;
	while (progress.next < program.groups.size()) {
		if (work) {
			work->Step();
		}
		auto &group = program.groups[progress.next++];
		if (group.mode == NativeWindowMode::STREAMING) {
			continue;
		}
		if (group.mode != NativeWindowMode::BLOCKING && group.mode != NativeWindowMode::PARTITIONED) {
			throw InternalException("Selected native source has an invalid Window mode");
		}
		auto index = PhysicalWindow::GetOrderIndex(group.expressions);
		auto &expr = group.expressions[index]->Cast<BoundWindowExpression>();
		result.supports_batch_index = expr.Partitions().empty();
		result.source_order = !expr.Partitions().empty() ? OrderPreservationType::NO_ORDER
		                      : expr.OrderBy().empty()   ? OrderPreservationType::INSERTION_ORDER
		                                                 : OrderPreservationType::FIXED_ORDER;
	}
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

PhysicalSourceCapabilities SampleSources(const NativeSamplePlan &program, const PhysicalSourceCapabilities &child) {
	if (!program.options) {
		throw InternalException("Missing sample options");
	}
	if (program.options->method == SampleMethod::RESERVOIR_SAMPLE ||
	    program.limit_mode == NativeSampleLimitMode::BATCH) {
		return {OrderPreservationType::INSERTION_ORDER, false};
	}
	return child;
}

void SetNativeSourceProperties(DerivedProperties &properties, const PhysicalSourceCapabilities &caps,
                               bool preserve_insertion_order) {
	properties.native_source_order = caps.source_order;
	properties.source_batch_index = caps.supports_batch_index;
	properties.native_source_batch_index = caps.supports_batch_index;
	properties.preserve_source_order =
	    caps.source_order == OrderPreservationType::FIXED_ORDER ||
	    (caps.source_order == OrderPreservationType::INSERTION_ORDER && preserve_insertion_order);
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

optional<bool> NativeSingleSourceProof(const DerivedProperties &properties) {
	if (properties.native_single_source) {
		return properties.native_single_source;
	}
	return properties.single_source ? optional<bool>(true) : nullopt;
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
	mutable unordered_map<idx_t, vector<vector<idx_t>>> unique_sets_cache;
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
	      metadata {context, memo, statistics, sources, force_external, [this]() {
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
			unique_sets_cache.clear();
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

	using SlotKeys = vector<vector<idx_t>>;
	struct KeyBindings {
		optional<SlotKeys> keys;
		vector<column_binding_set_t> translated;
		column_binding_set_t columns;
		idx_t next = 0;

		void Translate(const vector<ColumnBinding> &bindings, NativeCandidateWork &work) {
			while (translated.size() < keys->size()) {
				auto &key = (*keys)[translated.size()];
				while (next < key.size()) {
					work.Step();
					auto slot = key[next];
					if (slot >= bindings.size()) {
						throw InternalException("Native unique-set child slot is outside its layout");
					}
					columns.insert(bindings[slot]);
					next++;
				}
				translated.push_back(std::move(columns));
				columns.clear();
				next = 0;
			}
		}
	};

	struct UniqueGroup;
	struct UniqueExpression {
		explicit UniqueExpression(GroupExpressionId expression_p) : expression(expression_p) {
		}
		GroupExpressionId expression;
		bool entered = false;
		optional<vector<column_binding_set_t>> native;
		unique_ptr<UniqueGroup> child;
		KeyBindings input;
		column_binding_map_t<idx_t> outputs;
		idx_t binding = 0;
		SlotKeys result;
		vector<idx_t> slots;
		optional<SlotKeys> keys;
		Memo::SlotMappingProgress walk;
		optional<MemoSlotMapping> mapping;
		idx_t key = 0;
	};
	struct UniqueGroup {
		optional<MemoVersion> version;
		idx_t next = 0;
		unique_ptr<UniqueExpression> current;
		SlotKeys result;
	};
	struct UniqueWalk {
		idx_t nodes = 0;
		unordered_set<idx_t> active;
		UniqueGroup root;
	};

	SlotKeys UniqueSetsForExpression(NativeCandidateWork &work, idx_t depth, UniqueWalk &walk, UniqueExpression &step,
	                                 const MemoVersion &version) {
		const auto expression = step.expression;
		if (!step.entered) {
			if (depth >= 1000) {
				throw InvalidInputException("Native unique-set dependency limit exceeded");
			}
			auto cached = unique_sets_cache.find(expression.index);
			if (cached != unique_sets_cache.end()) {
				return cached->second;
			}
			if (!walk.active.insert(expression.index).second) {
				return {};
			}
			if (++walk.nodes > 100000) {
				throw InvalidInputException("Native unique-set dependency limit exceeded");
			}
			step.entered = true;
		}
		auto &snapshot = memo.GetOperatorSnapshot(expression);
		auto &bindings = snapshot.GetOutputBindings();
		if (!step.native) {
			auto get_child_keys = [&](idx_t i) {
				if (!step.input.keys) {
					if (!step.child) {
						step.child = make_uniq<UniqueGroup>();
					}
					step.input.keys =
					    UniqueSets(memo.GetChildGroups(expression)[i], work, depth + 1, walk, *step.child);
					step.child.reset();
				}
				step.input.Translate(snapshot.GetChildOutputBindings()[i], work);
				return std::move(step.input.translated);
			};
			if (!step.child && !step.input.keys) {
				work.Step();
			}
			step.native = RelationProperties::GetOperatorUniqueSets(snapshot.GetOperator(), bindings,
			                                                        snapshot.GetChildOutputBindings(), get_child_keys);
			step.input = KeyBindings();
		}
		while (step.binding < bindings.size()) {
			work.Step();
			step.outputs.emplace(bindings[step.binding], step.binding);
			step.binding++;
		}
		while (step.result.size() < step.native->size()) {
			auto &key = (*step.native)[step.result.size()];
			while (!key.empty()) {
				work.Step();
				auto found = step.outputs.find(*key.begin());
				if (found == step.outputs.end()) {
					throw InternalException("Native unique-set proof escaped its output layout");
				}
				step.slots.push_back(found->second);
				key.erase(key.begin());
			}
			std::sort(step.slots.begin(), step.slots.end());
			step.slots.erase(std::unique(step.slots.begin(), step.slots.end()), step.slots.end());
			step.result.push_back(std::move(step.slots));
			step.slots.clear();
		}
		work.Step();
		if (GetMemoVersion() != version) {
			throw InternalException("Memo changed during native unique-set derivation");
		}
		walk.active.erase(expression.index);
		auto &result = step.result;
		std::sort(result.begin(), result.end());
		result.erase(std::unique(result.begin(), result.end()), result.end());
		return unique_sets_cache.emplace(expression.index, std::move(result)).first->second;
	}

	SlotKeys UniqueSets(GroupId group, NativeCandidateWork &work, idx_t depth, UniqueWalk &walk, UniqueGroup &frame) {
		if (!frame.version) {
			work.Step();
			frame.version = GetMemoVersion();
		}
		if (*frame.version != GetMemoVersion()) {
			throw InternalException("Memo changed during native unique-set remapping");
		}
		while (true) {
			if (!frame.current) {
				auto member = work.NextMember(memo, group, frame.next);
				if (!member) {
					break;
				}
				frame.current = make_uniq<UniqueExpression>(*member);
			}
			auto &step = *frame.current;
			if (!step.keys) {
				step.keys = UniqueSetsForExpression(work, depth, walk, step, *frame.version);
			}
			if (!step.mapping) {
				step.mapping = Slots(memo.GetExpressionGroup(step.expression), group, work, &step.walk);
			}
			while (step.key < step.keys->size()) {
				auto &key = (*step.keys)[step.key];
				while (step.slots.size() < key.size()) {
					work.Step();
					auto slot = key[step.slots.size()];
					if (slot >= step.mapping->GetColumnCount()) {
						throw InternalException("Native unique-set owner slot is outside its layout");
					}
					step.slots.push_back(step.mapping->GetTarget(slot));
				}
				std::sort(step.slots.begin(), step.slots.end());
				frame.result.push_back(std::move(step.slots));
				step.slots.clear();
				step.key++;
			}
			frame.current.reset();
		}
		work.Step();
		if (GetMemoVersion() != *frame.version) {
			throw InternalException("Memo changed during native unique-set remapping");
		}
		auto &result = frame.result;
		std::sort(result.begin(), result.end());
		result.erase(std::unique(result.begin(), result.end()), result.end());
		return std::move(result);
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

	using StringScanProgress = cbo::StringScanProgress;
	using FunctionMetadataProgress = cbo::FunctionMetadataProgress;
	struct WindowDescriptionProgress {
		unique_ptr<UniqueWalk> walk;
		KeyBindings keys;
		Memo::SlotMappingProgress mapping;
		optional<MemoSlotMapping> child_slots;
		unique_ptr<FunctionMetadataProgress> metadata;
		optional<NativeStatisticsColumns> columns;
		unique_ptr<LogicalOperator> prepared;
		unique_ptr<NativeWindowPlanner> planner;
		vector<idx_t> partition_slots;
		optional<NativeWindowPlan> program;
	};

	NativeWindowPlan DescribeWindow(GroupExpressionId expression, optional_ptr<const CostContext> input,
	                                NativeCandidateWork &work,
	                                optional_ptr<WindowDescriptionProgress> resume = nullptr) {
		if (resume && resume->program) {
			work.Step();
			return std::move(*resume->program);
		}
		auto &snapshot = memo.GetOperatorSnapshot(expression);
		auto child = memo.GetChildGroups(expression)[0];
		auto &bindings = snapshot.GetChildOutputBindings()[0];
		optional<NativeStatisticsColumns> input_columns;
		unique_ptr<LogicalOperator> scratch;
		auto &prepared = resume ? resume->prepared : scratch;
		if (!prepared) {
			if (resume && !resume->metadata) {
				resume->metadata = make_uniq<FunctionMetadataProgress>();
			}
			prepared =
			    metadata.PrepareFunctionMetadata(expression, work, input, resume ? resume->columns : input_columns,
			                                     resume ? resume->metadata.get() : nullptr);
			if (resume) {
				resume->metadata.reset();
			}
		}
		WindowDescriptionProgress local;
		auto &state = resume ? *resume : local;
		if (!state.keys.keys) {
			if (!state.walk) {
				state.walk = make_uniq<UniqueWalk>();
			}
			state.keys.keys = UniqueSets(child, work, 0, *state.walk, state.walk->root);
			state.walk.reset();
		}
		state.keys.Translate(bindings, work);
		auto &unique_sets = state.keys.translated;
		if (!state.child_slots) {
			state.child_slots = Slots(child, memo.ResolveGroup(child), work, &state.mapping);
		}
		auto &child_slots = *state.child_slots;
		if (!state.planner) {
			work.Step();
			ColumnBindingResolver resolver(bindings, snapshot.GetChildOutputTypes()[0]);
			LogicalOperatorVisitor::EnumerateExpressions(
			    *prepared, [&](unique_ptr<Expression> *expr) { resolver.VisitExpression(expr); });
			state.planner = make_uniq<NativeWindowPlanner>(context, prepared->Cast<LogicalWindow>(), bindings.size());
		}
		std::function<void()> checkpoint;
		if (!work.mandatory && work.budget.HasLocalLimit()) {
			checkpoint = [&]() {
				if (work.budget.DeadlineReached()) {
					throw NativeCandidateBudgetExhausted();
				}
			};
		}
		auto result = state.planner->Plan(
		    unique_sets, bindings, input && input->properties.single_source,
		    [&](const vector<unique_ptr<Expression>> &partitions, vector<column_t> &normalized) {
			    if (!input) {
				    return false;
			    }
			    auto &slots = state.partition_slots;
			    while (slots.size() < partitions.size()) {
				    work.Step();
				    auto index = partitions[slots.size()]->Cast<BoundReferenceExpression>().Index();
				    if (index >= child_slots.GetColumnCount()) {
					    slots.clear();
					    return false;
				    }
				    slots.push_back(child_slots.GetTarget(index));
			    }
			    auto columns = metadata.PartitionColumns(*input, slots, work.budget);
			    slots.clear();
			    if (!columns) {
				    return false;
			    }
			    normalized = std::move(*columns);
			    return true;
		    },
		    checkpoint);
		state.planner.reset();
		prepared.reset();
		if (resume) {
			resume->program.emplace(std::move(result));
			work.Step();
			return std::move(*resume->program);
		}
		work.Step();
		return result;
	}

	// Keep expression references only for the current stage of the owned Window program.
	struct WindowCharges {
		enum class Action : uint8_t { COUNT, DEDUCT, PRICE, STREAM, SCAN, FLUSH };
		struct Entry {
			Action action;
			optional_ptr<const Expression> root;
			double factor;
		};
		vector<Entry> entries;
		idx_t next = 0;
		idx_t scalar = 0;
		struct PendingExpression {
			reference<const Expression> expression;
			idx_t depth;
			idx_t case_conversions;
		};
		vector<PendingExpression> pending;
		idx_t nodes = 0;
		vector<idx_t> slots;
		StringScanProgress scans;

		void Reset() {
			D_ASSERT(next == entries.size() && pending.empty() && slots.empty() && nodes == 0);
			entries.clear();
			next = 0;
			scalar = 0;
		}

		void Add(Action action, const Expression &root, double factor = 1) {
			entries.push_back({action, root, factor});
		}
		void Flush(double rows) {
			entries.push_back({Action::FLUSH, nullptr, rows});
		}
	};

	struct WindowCostProgress {
		CostRelation current;
		optional<CostRelation> layout;
		optional<NativeStatisticsColumns> columns;
		Memo::SlotMappingProgress mapping;
		WindowCharges charges;
		bool hoisted = false;
		idx_t group = 0;
		bool entered = false;
		optional<SortStrategyDescription> sort;
		optional_idx order;
		bool packed = false;
		bool sorted = false;
		bool functions = false;
		WindowSharedExpressions shared;
		idx_t function = 0;
		idx_t projection = 0;
		bool projection_started = false;
		bool vector_only = true;
		double projection_work = 0;
		bool complete = false;
	};

	void PriceWindowCharges(GroupExpressionId expression, const CostContext &selected_input, idx_t width,
	                        WindowCostProgress &state, CostInput &stage, NativeCandidateWork &work) {
		using Action = WindowCharges::Action;
		auto &batch = state.charges;
		while (batch.next < batch.entries.size()) {
			auto &entry = batch.entries[batch.next];
			if (entry.action == Action::FLUSH) {
				if (!batch.slots.empty()) {
					if (!state.columns) {
						state.columns.emplace(
						    metadata.GetFunctionInputColumns(expression, work, selected_input, state.mapping));
					}
					auto rows = MinValue(entry.factor, std::numeric_limits<double>::max());
					stage.extra_cpu_work = NativeCandidateAdd(
					    stage.extra_cpu_work, StringScanWork(*state.columns, rows, batch.slots, work, batch.scans));
					batch.slots.clear();
					batch.scans = StringScanProgress();
				}
				batch.next++;
				continue;
			}
			if (batch.pending.empty()) {
				batch.pending.push_back({*entry.root, 0, 0});
			}
			while (!batch.pending.empty()) {
				work.Step();
				auto item = batch.pending.back();
				batch.pending.pop_back();
				if (++batch.nodes > 100000 || item.depth >= 1000) {
					throw InvalidInputException("Native Window cost expression limit exceeded");
				}
				const auto &node = item.expression.get();
				idx_t conversions = 0;
				if (entry.action != Action::COUNT && entry.action != Action::DEDUCT) {
					const auto source = GetStringScanSource<BoundReferenceExpression>(node, item.case_conversions);
					conversions = source.case_conversions;
					if (source.column) {
						const auto slot = source.column->Index();
						if (slot < width) {
							batch.slots.insert(batch.slots.end(), source.ScanCount(), slot);
						}
					}
				}
				ExpressionIterator::EnumerateChildren(node, [&](const Expression &child) {
					batch.pending.push_back({child, item.depth + 1, conversions});
				});
			}
			switch (entry.action) {
			case Action::COUNT:
				batch.scalar += batch.nodes;
				break;
			case Action::DEDUCT:
			case Action::STREAM:
				batch.scalar -= batch.nodes;
				if (entry.action == Action::STREAM) {
					stage.extra_cpu_work = NativeCandidateAdd(stage.extra_cpu_work, double(batch.nodes) * entry.factor);
				}
				break;
			case Action::PRICE:
				stage.extra_cpu_work = NativeCandidateAdd(
				    stage.extra_cpu_work, double(batch.nodes) * stage.inputs[0].local_rows * entry.factor);
				break;
			default:
				break;
			}
			batch.nodes = 0;
			batch.next++;
		}
	}

	void DescribeWindowFunction(const NativeWindowGroup &group, const BoundWindowExpression &window,
	                            WindowCostProgress &state, double rows) {
		using Action = WindowCharges::Action;
		auto &batch = state.charges;
		batch.Add(Action::COUNT, window);
		if (state.sort && (state.sort->partitioned || state.sort->kind == SortStrategyKind::HASHED)) {
			for (auto &key : window.Partitions()) {
				context.FastInterruptCheck();
				batch.Add(Action::DEDUCT, *key);
			}
		}
		if (state.sort && (state.sort->kind == SortStrategyKind::TOP_N || state.sort->kind == SortStrategyKind::FULL ||
		                   state.sort->kind == SortStrategyKind::HASHED)) {
			for (auto &key : window.OrderBy()) {
				context.FastInterruptCheck();
				batch.Add(Action::DEDUCT, *key.expression);
			}
		}
		const bool aggregate = window.GetExpressionType() == ExpressionType::WINDOW_AGGREGATE;
		if (group.mode == NativeWindowMode::STREAMING) {
			if (window.WindowFunction()) {
				auto arguments = WindowExpressionLayout::DescribeStreaming(context, window, rows);
				if (arguments) {
					for (idx_t i = 0; i < arguments->size(); i++) {
						context.FastInterruptCheck();
						batch.Add(Action::STREAM, *window.GetChildren()[i], (*arguments)[i]);
						batch.Flush((*arguments)[i]);
					}
				}
			}
			if (aggregate) {
				for (auto &argument : window.GetChildren()) {
					context.FastInterruptCheck();
					batch.Add(Action::SCAN, *argument);
				}
				if (window.Filter()) {
					batch.Add(Action::SCAN, *window.Filter());
				}
				batch.Flush(rows);
			}
			return;
		}
		auto &shared = state.shared;
		auto frame = shared.RegisterFrame(window);
		if (window.StartExpr()) {
			batch.Add(Action::DEDUCT, *window.StartExpr());
		}
		if (window.EndExpr()) {
			batch.Add(Action::DEDUCT, *window.EndExpr());
		}
		if ((window.WindowFunction() && WindowExpressionLayout::Describe(window, frame.range, shared)) ||
		    (aggregate && WindowAggregateExecutor::DescribeArgumentSharing(window, context, shared))) {
			for (auto &argument : window.GetChildren()) {
				context.FastInterruptCheck();
				batch.Add(Action::DEDUCT, *argument);
			}
			for (auto &order : window.ArgOrders()) {
				context.FastInterruptCheck();
				batch.Add(Action::DEDUCT, *order.expression);
			}
		}
		if (aggregate && window.Filter()) {
			shared.RegisterSink(window.Filter());
			batch.Add(Action::DEDUCT, *window.Filter());
		}
	}
	void WindowCost(GroupExpressionId expression, const NativeWindowPlan &program, const CostContext &selected_input,
	                const SearchEnvironment &environment, NativeCandidateWork &work, WindowCostProgress &state,
	                CostInput &result) {
		if (state.complete) {
			return;
		}
		using Action = WindowCharges::Action;
		auto &current = state.current;
		auto &batch = state.charges;
		if (result.inputs.empty()) {
			result.operation = CostOperation::WINDOW;
			result.inputs = {CostRelation::FromSingleHostStatistics(*selected_input.statistics)};
			result.inputs[0].has_unknown_rows =
			    result.inputs[0].has_unknown_rows || selected_input.cost.statistics_unknown;
			result.topology = environment.topology;
			current = result.inputs[0];
		}
		auto relation = [&](const vector<LogicalType> &schema) {
			if (!state.layout) {
				work.Step();
				TupleDataLayout layout;
				layout.Initialize(schema, TupleDataValidityType::CAN_HAVE_NULL_VALUES);
				state.layout = current;
				state.layout->width_bytes = double(layout.GetRowWidth());
				state.layout->has_variable_width = !layout.AllConstant();
			}
			return *state.layout;
		};
		auto stage = [&](CostOperation operation, const CostRelation &output) -> CostInput & {
			work.Step();
			CostInput next;
			next.operation = operation;
			next.inputs = {current};
			next.output = output;
			next.topology = environment.topology;
			result.window_stages.push_back(std::move(next));
			current = output;
			state.layout.reset();
			return result.window_stages.back();
		};
		auto price = [&]() {
			PriceWindowCharges(expression, selected_input, program.child_types.size(), state,
			                   result.window_stages.back(), work);
		};
		if (!state.hoisted && !program.hoisted.empty()) {
			if (batch.entries.empty()) {
				auto &hoist = stage(CostOperation::PROJECTION, relation(program.input_types));
				for (auto &key : program.hoisted) {
					context.FastInterruptCheck();
					batch.Add(Action::PRICE, *key);
				}
				batch.Flush(hoist.inputs[0].local_rows);
				hoist.fixed_memory_bytes = current.width_bytes * double(STANDARD_VECTOR_SIZE);
				hoist.variable_state = current.has_variable_width;
			}
			price();
			batch.Reset();
			state.hoisted = true;
		}
		while (state.group < program.groups.size()) {
			auto &group = program.groups[state.group];
			if (!state.entered) {
				work.Step();
				if (group.mode != NativeWindowMode::STREAMING) {
					auto &types = state.group ? program.groups[state.group - 1].types : program.input_types;
					state.sort = PhysicalWindow::DescribeSort(
					    context, group.expressions, types, group.partition_columns,
					    selected_input.statistics->GetCardinalityForPlan(), program.partition_limit);
				}
				state.entered = true;
			}
			if (state.sort && !state.sorted) {
				if (!state.order.IsValid()) {
					work.Step();
					state.order = PhysicalWindow::GetOrderIndex(group.expressions);
				}
				const auto &order = group.expressions[state.order.GetIndex()]->Cast<BoundWindowExpression>();
				auto &description = *state.sort;
				if (description.kind == SortStrategyKind::HASHED && !state.packed) {
					if (batch.entries.empty()) {
						auto grouping = current;
						grouping.width_bytes = double(description.grouping_width);
						grouping.has_variable_width = description.variable_grouping;
						auto &packed = stage(CostOperation::MATERIALIZE, grouping);
						packed.can_spill = true;
						packed.extra_cpu_work =
						    2 * current.local_rows * std::ceil(current.width_bytes / double(sizeof(uint64_t)));
						for (auto &key : order.Partitions()) {
							context.FastInterruptCheck();
							batch.Add(Action::PRICE, *key);
						}
						batch.Flush(packed.inputs[0].local_rows);
					}
					price();
					batch.Reset();
					state.packed = true;
				}
				if (batch.entries.empty()) {
					const bool top_n = description.kind == SortStrategyKind::TOP_N;
					if (top_n || description.kind == SortStrategyKind::FULL ||
					    description.kind == SortStrategyKind::HASHED) {
						auto retained_rows = double(description.retained_rows);
						auto sorted_output = current;
						if (top_n && !description.partitioned) {
							sorted_output.global_rows = MinValue(sorted_output.global_rows, retained_rows);
							sorted_output.local_rows = MinValue(sorted_output.local_rows, retained_rows);
						}
						auto &sorted = stage(top_n ? CostOperation::TOP_N : CostOperation::SORT, sorted_output);
						if (top_n) {
							sorted.retained_rows = retained_rows;
							sorted.variable_state = true;
						} else {
							sorted.sort_key_bytes = double(description.key_width);
							sorted.sort_payload_bytes = double(description.payload_width);
							sorted.variable_state = description.variable_sort;
							sorted.can_spill = true;
						}
						if (description.kind == SortStrategyKind::HASHED) {
							for (auto &key : order.Partitions()) {
								context.FastInterruptCheck();
								batch.Add(Action::PRICE, *key);
							}
						}
						for (auto &key : order.OrderBy()) {
							context.FastInterruptCheck();
							batch.Add(Action::PRICE, *key.expression);
						}
						batch.Flush(sorted.inputs[0].local_rows);
					} else {
						stage(CostOperation::MATERIALIZE, current).can_spill = true;
					}
				}
				price();
				batch.Reset();
				state.sorted = true;
			}
			if (!state.functions) {
				auto input_width = current.width_bytes;
				auto &functions = stage(CostOperation::PROJECTION, relation(group.types));
				functions.variable_state = true;
				functions.fixed_memory_bytes = current.width_bytes * double(STANDARD_VECTOR_SIZE);
				if (group.mode == NativeWindowMode::STREAMING) {
					functions.fixed_memory_bytes = NativeCandidateAdd(
					    functions.fixed_memory_bytes,
					    2 * double(PhysicalStreamingWindow::GetMaxBufferSize() + STANDARD_VECTOR_SIZE) * input_width);
				}
				state.functions = true;
			}
			auto &functions = result.window_stages.back();
			while (state.function < group.expressions.size()) {
				auto &window = group.expressions[state.function]->Cast<BoundWindowExpression>();
				if (batch.entries.empty()) {
					DescribeWindowFunction(group, window, state, functions.inputs[0].local_rows);
				}
				price();
				double state_width = double(sizeof(uint64_t));
				if (window.AggregateFunction() && window.AggregateFunction()->HasStateSizeCallback()) {
					work.Step();
					AggregateStateInput input(*window.AggregateFunction(), window.BindInfo().get());
					state_width = double(window.AggregateFunction()->GetStateSizeCallback()(input));
					work.budget.CheckInterrupt();
				}
				functions.extra_cpu_work =
				    NativeCandidateAdd(functions.extra_cpu_work, double(batch.scalar) * current.local_rows);
				auto state_rows = group.mode == NativeWindowMode::STREAMING
				                      ? double(PhysicalStreamingWindow::GetMaxBufferSize())
				                      : current.local_rows;
				functions.fixed_memory_bytes =
				    NativeCandidateAdd(functions.fixed_memory_bytes, state_rows * state_width);
				batch.Reset();
				state.function++;
			}
			if (batch.entries.empty()) {
				auto add_shared = [&](WindowSharedExpressions::Shared &slots, double evaluations) {
					for (auto &item : WindowSharedExpressions::GetSortedExpressions(slots)) {
						context.FastInterruptCheck();
						batch.Add(Action::PRICE, *item, evaluations);
					}
					batch.Flush(functions.inputs[0].local_rows * evaluations);
				};
				add_shared(state.shared.sink_shared, 1);
				add_shared(state.shared.coll_shared, 1);
				add_shared(state.shared.eval_shared, double(group.expressions.size()));
			}
			price();
			batch.Reset();
			state.group++;
			state.entered = state.packed = state.sorted = state.functions = false;
			state.function = 0;
			state.shared = WindowSharedExpressions();
			state.sort.reset();
			state.order = optional_idx();
		}
		auto &original = memo.GetOperatorSnapshot(expression).GetOperator();
		while (state.projection < program.projection.size()) {
			auto i = state.projection;
			if (!state.projection_started) {
				work.Step();
				state.projection_started = true;
			}
			bool direct = program.projection[i]->GetExpressionClass() == ExpressionClass::BOUND_REF;
			state.vector_only = state.vector_only && direct;
			if (!direct && i >= program.child_types.size()) {
				if (batch.entries.empty()) {
					batch.Add(Action::COUNT, *original.expressions[i - program.child_types.size()]);
				}
				PriceWindowCharges(expression, selected_input, program.child_types.size(), state, result, work);
				state.projection_work = NativeCandidateAdd(state.projection_work, double(batch.scalar));
				batch.Reset();
			}
			state.projection++;
			state.projection_started = false;
		}
		auto &projection = stage(state.vector_only ? CostOperation::VECTOR_PROJECTION : CostOperation::PROJECTION,
		                         relation(program.output_types));
		projection.extra_cpu_work = state.projection_work * current.local_rows;
		if (!state.vector_only) {
			projection.fixed_memory_bytes = current.width_bytes * double(STANDARD_VECTOR_SIZE);
			projection.variable_state = true;
		}
		result.output = current;
		state.complete = true;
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

	struct WindowOutputProgress {
		FinalizedCandidate result;
		WindowCostProgress cost;
		NativeWindowSourceProgress source;
		bool initialized = false;
		bool blocking = false;
		idx_t group = 0;
		bool order_complete = false;
		idx_t column = 0;
		vector<idx_t> partitions;
		bool properties_complete = false;
	};
	struct WindowFinalizationProgress {
		CostContextId id;
		optional_ptr<SearchBudget> budget;
		shared_ptr<const NativeStatisticsSnapshot> statistics;
		shared_ptr<const NativeStatisticsSnapshot> baseline;
		shared_ptr<const CostContext> input;
		WindowDescriptionProgress description;
		optional<NativeWindowPlan> program;
		WindowOutputProgress output;
	};

	optional<SearchCandidate> Window(GroupExpressionId expression, shared_ptr<const cbo::PhysicalOperator> definition,
	                                 const RequiredProperties &required, const SearchEnvironment &environment,
	                                 NativeCandidateWork &work, optional_ptr<CandidateLayout> resume) {
		const auto version = GetMemoVersion();
		CandidateLayout scratch;
		auto &layout = resume ? *resume : scratch;
		PrepareOutputLayout(expression, layout, work);
		const auto &children = memo.GetChildGroups(expression);
		PrepareChildRequests(children, layout, work);
		auto &outputs = *layout.outputs;
		auto &inputs = *layout.child_slots;
		auto &request = layout.requests[0];
		if (required.single_source || !required.single_value_partitions.empty()) {
			if (!layout.window_passthrough) {
				if (resume && !layout.window) {
					layout.window = make_uniq<WindowDescriptionProgress>();
				}
				layout.window_passthrough =
				    DescribeWindow(expression, nullptr, work, layout.window.get()).groups.empty();
				layout.window.reset();
			}
			if (*layout.window_passthrough) {
				request.single_source = required.single_source;
				while (request.single_value_partitions.size() < required.single_value_partitions.size()) {
					work.Step();
					auto slot = required.single_value_partitions[request.single_value_partitions.size()];
					auto position = outputs.FindSource(slot);
					if (!position.IsValid() || position.GetIndex() >= inputs.GetColumnCount()) {
						return nullopt;
					}
					request.single_value_partitions.push_back(position.GetIndex());
				}
			} else if (!required.single_value_partitions.empty()) {
				return nullopt;
			}
		}
		auto properties = NativeCandidateProperties(std::move(layout.columns));
		SearchCandidate candidate;
		candidate.derive_plan_statistics = true;
		candidate.op = std::move(definition);
		if (!candidate.op) {
			throw InternalException("Missing pipeline operator definition");
		}
		candidate.physical_operator = candidate.op->family;
		candidate.expression = expression;
		candidate.children = children;
		candidate.child_request = [request](idx_t index, const OptimizationContextKey &,
		                                    const vector<shared_ptr<const CostContext>> &) {
			if (index) {
				throw InternalException("Window candidate has an invalid child index");
			}
			return ChildOptimizationRequest(request);
		};
		candidate.derive = [properties](const RequiredProperties &,
		                                const vector<reference<const DerivedProperties>> &) {
			return properties;
		};
		candidate.finalize = [this, expression, version, suspended = shared_ptr<WindowFinalizationProgress>(),
		                      properties = std::move(properties), outputs = std::move(outputs),
		                      inputs = std::move(inputs),
		                      request = std::move(request)](const CostContext &cost_context, SearchBudget &budget,
		                                                    bool initial) mutable -> optional<FinalizedCandidate> {
			const auto &context_key = cost_context.key;
			const auto &selected = cost_context.children;
			const auto &required = context_key.required;
			const auto &environment = context_key.environment;
			NativeCandidateWork work {budget, initial};
			auto saved = initial ? nullptr : std::move(suspended);
			if (saved &&
			    (saved.use_count() != 1 || saved->id != cost_context.id || saved->budget.get() != &budget ||
			     saved->statistics != cost_context.statistics || saved->baseline != cost_context.baseline_statistics ||
			     selected.size() != 1 || saved->input != selected[0])) {
				saved.reset();
			}
			const bool resumable =
			    !initial && cost_context.id.IsValid() && budget.HasLocalLimit() && !budget.HasThrowingWorkLimit();
			try {
				if (!saved) {
					work.Step();
					if (resumable) {
						saved = make_shared_ptr<WindowFinalizationProgress>();
						saved->id = cost_context.id;
						saved->budget = budget;
						saved->statistics = cost_context.statistics;
						saved->baseline = cost_context.baseline_statistics;
						if (selected.size() == 1) {
							saved->input = selected[0];
						}
					}
				} else {
					budget.CheckInterrupt();
				}
				GetVersion();
				if (version != GetMemoVersion() || !cost_context.statistics || !cost_context.baseline_statistics ||
				    selected.size() != 1 || !selected[0] || !selected[0]->statistics ||
				    !selected[0]->baseline_statistics) {
					throw InternalException("Stale or incomplete Window statistics");
				}
				if (!std::isfinite(selected[0]->cost.global_rows) || selected[0]->cost.global_rows < 0 ||
				    !std::isfinite(selected[0]->cost.local_rows) || selected[0]->cost.local_rows < 0) {
					throw InternalException("Invalid selected child row estimate");
				}
				optional<NativeWindowPlan> scratch;
				auto &description = saved ? saved->program : scratch;
				if (!description) {
					description.emplace(
					    DescribeWindow(expression, *selected[0], work, saved ? &saved->description : nullptr));
				}
				auto &program = *description;
				optional<WindowOutputProgress> scratch_output;
				if (!saved) {
					scratch_output.emplace();
				}
				auto &output = saved ? saved->output : *scratch_output;
				auto &result = output.result;
				if (!output.initialized) {
					result.properties = properties;
					output.initialized = true;
				}
				if (!output.properties_complete) {
					const auto &input = selected[0]->properties;
					if (input.native_source_order && (input.native_source_batch_index || input.source_batch_index)) {
						SetNativeSourceProperties(
						    result.properties,
						    DescribeWindowSource(program, {*input.native_source_order, input.source_batch_index}, work,
						                         output.source),
						    preserve_insertion_order);
					}
					while (output.group < program.groups.size()) {
						work.Step();
						auto &group = program.groups[output.group++];
						output.blocking = output.blocking || group.mode != NativeWindowMode::STREAMING;
					}
					result.properties.single_source = output.blocking || input.single_source;
					result.properties.native_single_source =
					    output.blocking ? optional<bool>(true) : NativeSingleSourceProof(input);
					if (!output.blocking && !output.order_complete) {
						auto &order = result.properties.order;
						order.scope = input.order.scope;
						while (order.keys.size() < input.order.keys.size()) {
							work.Step();
							auto key = input.order.keys[order.keys.size()];
							auto position = inputs.FindSource(key.slot);
							if (!position.IsValid()) {
								break;
							}
							key.slot = outputs.GetTarget(position.GetIndex());
							order.keys.push_back(std::move(key));
						}
						output.order_complete = true;
					}
					if (program.groups.empty()) {
						if (input.partition_source.source.IsValid()) {
							auto &source = result.properties.partition_source;
							source.source = input.partition_source.source;
							source.columns.resize(properties.columns.size());
							while (output.column < inputs.GetColumnCount()) {
								work.Step();
								auto i = output.column++;
								source.columns[outputs.GetTarget(i)] =
								    input.partition_source.columns[inputs.GetTarget(i)];
							}
						}
						while (output.partitions.size() < request.single_value_partitions.size()) {
							work.Step();
							output.partitions.push_back(
							    inputs.GetTarget(request.single_value_partitions[output.partitions.size()]));
						}
						if (input.single_value_partitions == output.partitions) {
							result.properties.single_value_partitions = required.single_value_partitions;
						}
					}
					output.properties_complete = true;
				}
				WindowCost(expression, program, *selected[0], environment, work, output.cost, result.cost);
				auto rows = cost_context.statistics->GetCardinalityForPlan();
				work.Step();
				BindNativeParameters(
				    result, FreezeCandidateParameters(
				                expression, NativePhysicalImplementation::WINDOW, {}, rows,
				                cbo::FreezeParameters(make_shared_ptr<const NativeWindowRecipe>(std::move(program))),
				                NativeFamily(NativePhysicalImplementation::WINDOW)));
				return std::move(result);
			} catch (const NativeCandidateBudgetExhausted &) {
				if (resumable) {
					suspended = std::move(saved);
				}
				return nullopt;
			}
		};
		CandidateCompletion completion(std::move(candidate),
		                               statistics.GetExpressionEstimate(expression).estimated_rows);
		return CompleteCandidate(std::move(completion), NativePhysicalImplementation::WINDOW, required, environment,
		                         work, resume);
	}

	struct SampleLayout {
		SampleLayout(MemoSlotMapping outputs, MemoSlotMapping inputs)
		    : outputs(std::move(outputs)), inputs(std::move(inputs)) {
		}
		MemoSlotMapping outputs;
		MemoSlotMapping inputs;
	};

	struct SampleInputFrame {
		explicit SampleInputFrame(const CostContext &input) : input(input) {
		}
		reference<const CostContext> input;
		unique_ptr<LogicalOperator> node;
	};

	struct SampleCostProgress {
		vector<SampleInputFrame> stack;
		idx_t nodes = 0;
		optional_idx child_rows;
		optional<NativeSamplePlan> program;
		OrderSpec order;
		bool order_complete = false;
		vector<idx_t> mapping;
		idx_t mapped = 0;
		optional<NativeStatisticsView> view;
		idx_t column = 0;
	};

	// Native SAMPLE uses the selected tree's EstimateCardinality, independently of cost selectivity.
	void EstimateSampleInput(const CostContext &root, NativeCandidateWork &work, SampleCostProgress &cursor) {
		auto &stack = cursor.stack;
		if (stack.empty()) {
			stack.emplace_back(root);
		}
		while (!stack.empty()) {
			auto &frame = stack.back();
			auto &input = frame.input.get();
			if (!frame.node) {
				work.Step();
				if (stack.size() > 1000 || ++cursor.nodes > 100000) {
					throw InvalidInputException("Native sample cardinality description exceeds its limit");
				}
				const auto &recipe = Parameters(input);
				if (input.enforcer) {
					if (input.children.size() != 1 || !input.children[0] ||
					    recipe.implementation != NativePhysicalImplementation::ORDER) {
						throw InternalException("Invalid native sample cardinality enforcer");
					}
					stack.emplace_back(*input.children[0]);
					continue;
				}
				if (input.expression != recipe.expression ||
				    input.children.size() != memo.GetChildGroups(recipe.expression).size()) {
					throw InternalException("Native sample cardinality selection has a different expression or arity");
				}
				frame.node = memo.GetOperatorSnapshot(recipe.expression).CopyOperatorWithoutChildren();
			}
			if (frame.node->children.size() < input.children.size()) {
				auto &child = input.children[frame.node->children.size()];
				if (!child) {
					throw InternalException("Native sample cardinality selection has a missing child");
				}
				stack.emplace_back(*child);
				continue;
			}
			auto node = std::move(frame.node);
			stack.pop_back();
			// Order enforcers have no logical node in the cardinality description.
			while (!stack.empty() && stack.back().input.get().enforcer) {
				stack.pop_back();
			}
			if (stack.empty()) {
				cursor.child_rows = node->EstimateCardinality(context);
			} else {
				stack.back().node->children.push_back(std::move(node));
			}
		}
	}

	optional<SearchCandidate> Sample(GroupExpressionId expression, NativePhysicalImplementation implementation,
	                                 const RequiredProperties &required, const SearchEnvironment &environment,
	                                 NativeCandidateWork &work, shared_ptr<const cbo::PhysicalOperator> definition,
	                                 optional_ptr<CandidateLayout> resume) {
		if (!required.single_value_partitions.empty()) {
			return nullopt;
		}
		if (!definition || !definition->TryCast<cbo::PhysicalSample>()) {
			throw InternalException("Missing physical sample definition");
		}
		const auto &sample = *definition->TryCast<cbo::PhysicalSample>();
		if (!sample.Eligible(sample_pushdown_enabled)) {
			return nullopt;
		}
		CandidateLayout scratch;
		auto &layout = resume ? *resume : scratch;
		const auto &children = memo.GetChildGroups(expression);
		PrepareOutputLayout(expression, layout, work);
		PrepareChildRequests(children, layout, work);
		auto &request = layout.requests[0];
		sample.RequireInput(0, required, request);
		if (sample.PreservesOrder()) {
			while (request.order.keys.size() < required.order.keys.size()) {
				auto key = required.order.keys[request.order.keys.size()];
				work.Step();
				auto position = layout.outputs->FindSource(key.slot);
				if (!position.IsValid()) {
					return nullopt;
				}
				key.slot = position.GetIndex();
				request.order.keys.push_back(std::move(key));
			}
			request.order.scope = required.order.scope;
		}
		SearchCandidate candidate;
		candidate.op = std::move(definition);
		if (!candidate.op) {
			throw InternalException("Missing pipeline operator definition");
		}
		candidate.physical_operator = candidate.op->family;
		candidate.expression = expression;
		candidate.children = children;
		candidate.op->ConfigureCost(candidate.cost);
		candidate.cost.inputs = {RepresentativeRelation(children[0])};
		candidate.cost.topology = environment.topology;
		auto properties = NativeCandidateProperties(std::move(layout.columns));
		const bool serial_input = sample.SerialInput();
		candidate.child_request = [request = std::move(request), environment,
		                           serial_input](idx_t index, const OptimizationContextKey &,
		                                         const vector<shared_ptr<const CostContext>> &) {
			if (index) {
				throw InternalException("SAMPLE candidate has an invalid child index");
			}
			ChildOptimizationRequest result(request);
			if (serial_input) {
				auto serial = environment;
				serial.resources.max_threads = 1;
				result.environment = serial;
			}
			return result;
		};
		candidate.derive = [properties = std::move(properties)](const RequiredProperties &,
		                                                        const vector<reference<const DerivedProperties>> &) {
			return properties;
		};
		CandidateCompletion completion(std::move(candidate),
		                               statistics.GetExpressionEstimate(expression).estimated_rows);
		completion.sample =
		    make_shared_ptr<const SampleLayout>(std::move(*layout.outputs), std::move(*layout.child_slots));
		return CompleteCandidate(std::move(completion), implementation, required, environment, work, resume);
	}

	bool PrepareSampleCost(const NativeCandidateParameters &recipe, const SampleLayout &layout,
	                       const CostContext &owner, NativeCandidateWork &work, FinalizedCandidate &result,
	                       SampleCostProgress &cursor) {
		const auto expression = recipe.expression;
		const auto implementation = recipe.implementation;
		const bool pushed = implementation == NativePhysicalImplementation::SAMPLE_SCAN;
		const auto &context_key = owner.key;
		const auto &environment = context_key.environment;
		const auto &selected = owner.children;
		const auto &outputs = layout.outputs;
		const auto &inputs = layout.inputs;
		auto &input = selected[0]->properties;
		if (pushed && (!input.sample_scan_input ||
		               Parameters(*selected[0]).implementation != NativePhysicalImplementation::TABLE_SCAN)) {
			throw InternalException("Native sampling scan selection lost its eligible leaf");
		}
		if (!input.native_source_order || !input.native_source_batch_index) {
			throw InternalException("Native SAMPLE child has unknown source capabilities");
		}
		auto &options = *memo.GetOperatorSnapshot(expression).GetOperator().Cast<LogicalSample>().sample_options;
		if (!cursor.child_rows.IsValid()) {
			EstimateSampleInput(*selected[0], work, cursor);
		}
		if (!cursor.program) {
			const auto child_rows = cursor.child_rows.GetIndex();
			work.Step();
			const bool preserve =
			    *input.native_source_order == OrderPreservationType::FIXED_ORDER ||
			    (*input.native_source_order == OrderPreservationType::INSERTION_ORDER && preserve_insertion_order);
			auto program = CreateNativeSamplePlan(options, child_rows, preserve,
			                                      preserve && native_threads > 1 && *input.native_source_batch_index);
			if (recipe.physical_operator == OrderedSampleFamily(recipe.implementation)) {
				if (!preserve) {
					return false;
				}
				program.limit_mode = NativeSampleLimitMode::STREAMING_ORDERED;
			}
			program.scan_pushdown = pushed;
			cursor.program.emplace(std::move(program));
		}
		auto &program = *cursor.program;
		const bool blocking = options.method == SampleMethod::RESERVOIR_SAMPLE;
		const bool owned = blocking || program.limit_mode == NativeSampleLimitMode::BATCH;
		SetNativeSourceProperties(
		    result.properties, SampleSources(program, {*input.native_source_order, *input.native_source_batch_index}),
		    preserve_insertion_order);
		result.properties.single_source = owned || input.single_source;
		result.properties.native_single_source = owned ? optional<bool>(true) : NativeSingleSourceProof(input);
		if (!blocking && !cursor.order_complete) {
			cursor.order.scope = input.order.scope;
			while (cursor.order.keys.size() < input.order.keys.size()) {
				work.Step();
				auto key = input.order.keys[cursor.order.keys.size()];
				auto position = inputs.FindSource(key.slot);
				if (!position.IsValid()) {
					break;
				}
				key.slot = outputs.GetTarget(position.GetIndex());
				cursor.order.keys.push_back(std::move(key));
			}
			cursor.order_complete = true;
		}
		auto &mapping = cursor.mapping;
		mapping.resize(outputs.GetColumnCount());
		for (auto &i = cursor.mapped; i < outputs.GetColumnCount(); i++) {
			work.Step();
			mapping[outputs.GetTarget(i)] = inputs.GetTarget(i);
		}
		const auto &bindings = memo.GetOriginalOutputBindings(context_key.group);
		optional<double> physical_rate;
		if (!options.is_percentage && options.method == SampleMethod::SYSTEM_SAMPLE) {
			physical_rate = MinValue(1.0, program.options->sample_rate);
		}
		auto derive_statistics = [&](const shared_ptr<const NativeStatisticsSnapshot> &source,
		                             const shared_ptr<const NativeStatisticsSnapshot> &output,
		                             shared_ptr<const NativeStatisticsSnapshot> &target) {
			if (target) {
				return;
			}
			if (!cursor.view) {
				work.Step();
				auto view = source->CopyDerivationInput(mapping, bindings, work.budget);
				view.grouping_set_rows.clear();
				auto relation =
				    RelationStatisticsHelper::ExtractSampleStats(view.relation, bindings, options, physical_rate);
				if (!relation) {
					throw InternalException("Native SAMPLE statistics lost the selected child domains");
				}
				view.relation = std::move(*relation);
				view.rows = source->rows.IsValid() ? optional_idx(view.GetEstimatedRows()) : optional_idx();
				view.source = view.rows.IsValid() ? StatisticsSource::NATIVE_ESTIMATE : StatisticsSource::UNKNOWN;
				cursor.view.emplace(std::move(view));
			}
			auto &view = *cursor.view;
			for (auto &i = cursor.column; i < view.columns.size(); i++) {
				work.Step();
				const auto &domain = view.relation.columns[i].current_domain;
				view.columns[i].distinct_count = domain.source == DistinctCountSource::CARDINALITY
				                                     ? optional_idx()
				                                     : optional_idx(domain.distinct_count.GetIndex());
			}
			target = make_shared_ptr<const NativeStatisticsSnapshot>(context_key.statistics, context_key.group, view,
			                                                         work.budget, output->group_version,
			                                                         output->dependencies);
			cursor.view.reset();
			cursor.column = 0;
		};
		if (!result.statistics) {
			result.statistics.emplace();
		}
		auto &pair = *result.statistics;
		derive_statistics(selected[0]->baseline_statistics, owner.baseline_statistics, pair.baseline);
		if (selected[0]->statistics == selected[0]->baseline_statistics &&
		    owner.statistics == owner.baseline_statistics) {
			pair.current = pair.baseline;
		} else {
			derive_statistics(selected[0]->statistics, owner.statistics, pair.current);
		}
		result.properties.order = std::move(cursor.order);
		const auto max_rows = selected[0]->statistics->max_cardinality;
		auto &cost = result.cost;
		cost.output = CostRelation::FromSingleHostStatistics(*pair.current);
		const auto local_rows = cost.output.local_rows;
		cost.output.has_unknown_rows = cost.output.has_unknown_rows || selected[0]->cost.statistics_unknown;
		cost.parallel = !blocking && ((options.is_percentage && (pushed || !options.repeatable)) ||
		                              (pushed && (program.limit_mode == NativeSampleLimitMode::BATCH ||
		                                          program.limit_mode == NativeSampleLimitMode::STREAMING_PARALLEL)));
		cost.threads = cost.parallel ? MinValue(native_threads, MinValue(environment.resources.max_threads,
		                                                                 environment.topology.workers_per_host))
		                             : 1;
		cost.sample_blocking = blocking || program.limit_mode == NativeSampleLimitMode::BATCH;
		const auto memory = DescribeNativeSampleMemory(program, cost.inputs[0].local_rows, cost.inputs[0].width_bytes,
		                                               inputs.GetColumnCount(), native_threads,
		                                               max_rows.IsValid() && max_rows.GetIndex() == 0);
		cost.fixed_memory_bytes = memory.initial_bytes;
		cost.sample_memory_bytes = memory.peak_bytes;
		cost.variable_state = true;
		cost.extra_cpu_work = options.method == SampleMethod::SYSTEM_SAMPLE && options.is_percentage
		                          ? std::ceil(cost.inputs[0].local_rows / double(STANDARD_VECTOR_SIZE))
		                          : cost.inputs[0].local_rows;
		if (pushed) {
			cost.extra_cpu_work = 0;
		}
		if (blocking) {
			cost.extra_cpu_work =
			    NativeCandidateAdd(cost.extra_cpu_work, local_rows * (1 + std::log2(MaxValue(2.0, local_rows))));
		}
		return true;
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
			SetNativeSourceProperties(properties, {OrderPreservationType::INSERTION_ORDER, false},
			                          preserve_insertion_order);
			return;
		}
		auto &producer = *cte->producer;
		auto sources = NativeChildSourceCapabilities({producer.properties});
		if (!sources) {
			return;
		}
		auto caps = CTESourceCapabilities((*sources)[0], cte->execution_policy);
		SetNativeSourceProperties(properties, caps, preserve_insertion_order);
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
		unique_ptr<SampleCostProgress> sample;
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
	                      shared_ptr<const SampleLayout> sample = nullptr,
	                      shared_ptr<const cbo::CostProgram> pricing = nullptr) {
		work.Step();
		// SAMPLE derives both snapshots from the selected input and its physical sampling rate.
		candidate.derive_plan_statistics = !sample;
		const auto version = GetMemoVersion();
		auto base = NativeParameters(candidate.parameters);
		auto cost = candidate.cost;
		auto derive = candidate.derive;
		candidate.finalize =
		    [this, version, base, cost, derive, implementation, environment, expression_work, pricing,
		     sample = std::move(sample), top_key = std::move(top_key),
		     finalization = shared_ptr<FinalizationProgress>()](const CostContext &owner, SearchBudget &budget,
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
				if (sample) {
					if (!cursor.sample) {
						cursor.sample = make_uniq<SampleCostProgress>();
					}
					if (!PrepareSampleCost(recipe, *sample, owner, work, result, *cursor.sample)) {
						return nullopt;
					}
					program = cbo::FreezeParameters(
					    make_shared_ptr<const NativeSampleRecipe>(std::move(*cursor.sample->program)));
					cursor.ready = true;
					return finish(recipe);
				}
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
		shared_ptr<const SampleLayout> sample;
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
		optional<bool> window_passthrough;
		unique_ptr<WindowDescriptionProgress> window;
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
		if (implementation == NativePhysicalImplementation::WINDOW) {
			return Window(expression, definition, required, environment, work, resume);
		}
		if (required.sample_scan_input && !properties.sample_scan_input) {
			return nullopt;
		}
		if (implementation == NativePhysicalImplementation::SAMPLE ||
		    implementation == NativePhysicalImplementation::SAMPLE_SCAN) {
			return Sample(expression, implementation, required, environment, work, definition, resume);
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
				SetNativeSourceProperties(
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
				derived.native_single_source = NativeSingleSourceProof(selected[source_child]);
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
			// Window supplies its own selected-input cost callback.
			if (!result.finalize) {
				auto units = double(cursor.expression_count);
				FinalizePlanCost(result, implementation, units, environment, work, cursor.top_key, cursor.sample,
				                 cursor.pricing);
			}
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
			SetNativeSourceProperties(facts, {OrderPreservationType::INSERTION_ORDER, false}, preserve_insertion_order);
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
			auto program = DescribeWindow(expression, nullptr, work);
			bool blocking = false;
			for (auto &group : program.groups) {
				work.Step();
				blocking = blocking || group.mode != NativeWindowMode::STREAMING;
			}
			if (!blocking) {
				return {{SourceRequestRouting::PASS, nullopt, optional_idx(), nullopt, optional_idx()}};
			}
			DerivedProperties facts;
			NativeWindowSourceProgress progress;
			SetNativeSourceProperties(facts, DescribeWindowSource(program, {}, work, progress),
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
			SetNativeSourceProperties(facts, DescribeSources(*candidate.op, {}), preserve_insertion_order);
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
			SetNativeSourceProperties(facts, {order, true}, preserve_insertion_order);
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
			SetNativeSourceProperties(properties, {OrderPreservationType::FIXED_ORDER, true}, preserve_insertion_order);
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
	State::UniqueWalk walk;
	return state->UniqueSets(group, work, 0, walk, walk.root);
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
			NativeWindowSourceProgress progress;
			return DescribeWindowSource(program, children.at(0), work, progress);
		}
		if (auto sample = recipe.GetProgram<NativeSampleRecipe>()) {
			auto program = sample->Copy();
			return SampleSources(program, children.at(0));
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
