#include "../engine/recursive_probe.hpp"
#include "duckdb/optimizer/cbo/operators/native_family.hpp"
#include "column_data_cost.hpp"
#include "duckdb/optimizer/cbo/operators/family_parameters.hpp"
#include "duckdb/common/types/column/column_data_collection_segment.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/optimizer/cbo/cost/join_cost.hpp"
#include "duckdb/optimizer/cbo/cost/cost_preparation.hpp"
#include "duckdb/common/types/row/tuple_data_layout.hpp"
#include "duckdb/execution/aggregate_hashtable.hpp"
#include "duckdb/execution/ht_entry.hpp"
#include "duckdb/execution/mark_join_metadata.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_extractor.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_helper.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/storage/buffer_manager.hpp"

namespace duckdb {
namespace cbo {

optional<double> GroupedJoinMemory(ClientContext &context, const TupleDataLayout &layout, double groups, double width,
                                   double result_vectors) {
	auto &buffers = BufferManager::GetBufferManager(context);
	const auto rows_per_block = buffers.GetBlockSize() / layout.GetRowWidth();
	if (!rows_per_block) {
		return nullopt;
	}
	double state_memory = std::numeric_limits<double>::max();
	if (groups < double(uint64_t(1) << 62)) {
		const auto count = NativeCandidateEstimatedRows(groups);
		const auto initial = GroupedAggregateHashTable::InitialCapacity();
		const auto capacity = count <= GroupedAggregateHashTable::ResizeThreshold(initial)
		                          ? initial
		                          : GroupedAggregateHashTable::GetCapacityForCount(count);
		const auto blocks = std::ceil(double(count) / double(rows_per_block));
		state_memory =
		    NativeCandidateAdd(double(capacity) * sizeof(ht_entry_t), blocks * double(buffers.GetBlockAllocSize()));
		state_memory = NativeCandidateAdd(state_memory, result_vectors);
		if (!layout.AllConstant()) {
			state_memory = NativeCandidateAdd(state_memory, groups * width);
		}
	}
	const auto states = double(TaskScheduler::GetScheduler(context).NumberOfThreads()) + 1;
	return NativeCandidateAdd(0, state_memory * states);
}

namespace {
struct CorrelatedMarkProgress {
	Memo::SlotMappingProgress mapping;
	LogicalAggregate grouping {TableIndex(0), TableIndex(1), vector<unique_ptr<Expression>> {}};
	optional<double> groups;
	vector<unique_ptr<BoundAggregateExpression>> aggregates;
	vector<AggregateObject> objects;
	double result_vectors = 0;
};

bool PrepareDelimCost(const SelectedCostInputs &inputs, CostInput &cost, Memo::SlotMappingProgress &mapping) {
	auto &context = inputs.context;
	auto &work = inputs.work;
	auto &join = inputs.logical.Cast<LogicalComparisonJoin>();
	const auto side = cost.delim_producer.GetIndex();
	auto input = inputs.relation(side, mapping);
	RelationStatsExtractor extractor(context);
	auto keys = RelationStatisticsHelper::ExtractDelimKeyStats(join, input, extractor);
	if (!keys) {
		return false;
	}
	vector<LogicalType> types;
	for (auto &key : join.duplicate_eliminated_columns) {
		work.budget.CheckInterrupt();
		types.push_back(key->GetReturnType());
	}
	types.push_back(LogicalType::HASH);
	TupleDataLayout layout;
	layout.Initialize(std::move(types), TupleDataValidityType::CAN_HAVE_NULL_VALUES);
	const auto groups = keys->GetCardinalityForCost().GetDouble();
	auto memory = GroupedJoinMemory(context, layout, groups, cost.inputs[side].width_bytes, 0);
	if (!memory) {
		return false;
	}
	cost.fixed_memory_bytes = *memory;
	cost.extra_cpu_work = NativeCandidateAdd(
	    cost.extra_cpu_work,
	    NativeCandidateAdd(groups, double(join.duplicate_eliminated_columns.size()) * cost.inputs[side].local_rows));
	cost.can_spill = false;
	cost.can_spill_while_scanning = false;
	return true;
}

bool PrepareCorrelatedMarkCost(const SelectedCostInputs &inputs, CostInput &cost,
                               unique_ptr<CorrelatedMarkProgress> &progress) {
	auto &context = inputs.context;
	auto &work = inputs.work;
	auto &join = inputs.logical.Cast<LogicalComparisonJoin>();
	if (join.join_type != JoinType::MARK || join.mark_types.empty() ||
	    join.mark_types.size() + 1 != join.conditions.size()) {
		return true;
	}
	if (!progress) {
		progress = make_uniq<CorrelatedMarkProgress>();
	}
	auto &cursor = *progress;
	if (!cursor.groups) {
		auto &keys = cursor.grouping.groups;
		while (keys.size() < join.mark_types.size()) {
			work.Step();
			keys.push_back(join.conditions[keys.size()].GetRHS().Copy());
		}
		auto input = inputs.relation(1, cursor.mapping);
		auto groups = RelationStatisticsHelper::ExtractAggregationStats(cursor.grouping, input, context);
		if (!groups) {
			throw InternalException("Native MARK grouping lost its selected build domains");
		}
		cursor.groups = MinValue(std::numeric_limits<double>::max(), groups->GetCardinalityForCost().GetDouble());
		cursor.aggregates = BindCorrelatedMarkJoinAggregates(context);
		work.budget.CheckInterrupt();
		inputs.validate();
	}
	cost.groups = *cursor.groups;
	auto &objects = cursor.objects;
	auto &result_vectors = cursor.result_vectors;
	while (objects.size() < cursor.aggregates.size()) {
		work.Step();
		auto &aggregate = cursor.aggregates[objects.size()];
		objects.emplace_back(*aggregate);
		result_vectors = NativeCandidateAdd(
		    result_vectors, double(GetTypeIdSize(aggregate->GetReturnType().InternalType())) * STANDARD_VECTOR_SIZE +
		                        double(ValidityMask::ValidityMaskSize(STANDARD_VECTOR_SIZE)));
	}
	auto types = join.mark_types;
	types.push_back(LogicalType::HASH);
	TupleDataLayout layout;
	layout.Initialize(std::move(types), std::move(objects), TupleDataValidityType::CAN_HAVE_NULL_VALUES);
	work.budget.CheckInterrupt();
	inputs.validate();
	cost.group_state_bytes = double(layout.GetRowWidth());
	auto memory = GroupedJoinMemory(context, layout, cost.groups, cost.inputs[1].width_bytes, result_vectors);
	if (!memory) {
		return false;
	}
	cost.aggregate_memory_bytes = *memory;
	cost.variable_state = true;
	cost.can_spill = false;
	cost.can_spill_while_scanning = false;
	CostInput aggregate_cost;
	aggregate_cost.operation = CostOperation::HASH_AGGREGATE;
	aggregate_cost.topology = cost.topology;
	aggregate_cost.inputs = {cost.inputs[1]};
	aggregate_cost.output = {cost.groups, cost.groups, cost.group_state_bytes, cost.inputs[1].has_unknown_rows,
	                         !layout.AllConstant()};
	aggregate_cost.groups = cost.groups;
	aggregate_cost.group_state_bytes = cost.group_state_bytes;
	aggregate_cost.aggregate_memory_bytes = cost.aggregate_memory_bytes;
	aggregate_cost.extra_cpu_work = NativeCandidateAdd(0, double(join.mark_types.size()) * cost.inputs[1].local_rows);
	auto aggregate_estimate = NativeCostModel().GetLowerBound(aggregate_cost, CostResources());
	if (!aggregate_estimate.feasible) {
		throw InternalException("Native MARK aggregate description is infeasible without resource limits");
	}
	cost.extra_cpu_work = NativeCandidateAdd(cost.extra_cpu_work, aggregate_estimate.cpu_work);
	cost.extra_cpu_work =
	    NativeCandidateAdd(cost.extra_cpu_work, double(join.mark_types.size() + 1) * cost.inputs[0].local_rows);
	return true;
}

class GroupedJoinTask final : public CostPreparationTask {
public:
	bool Apply(const SelectedCostInputs &inputs, CostInput &cost) override {
		if (cost.delim_producer.IsValid() && !cost.delim_producer.GetIndex()) {
			collection.Prepare(inputs.metadata, inputs.owner.expression, 0, *inputs.owner.children.at(0), inputs.work);
		}
		if (cost.delim_producer.IsValid() && !PrepareDelimCost(inputs, cost, mapping)) {
			return false;
		}
		if (!PrepareCorrelatedMarkCost(inputs, cost, mark)) {
			return false;
		}
		if (collection.block) {
			cost.column_data_block = std::move(collection.block);
		}
		return true;
	}

private:
	Memo::SlotMappingProgress mapping;
	ColumnDataProgress collection;
	unique_ptr<CorrelatedMarkProgress> mark;
};

class ComparisonProgram : public CostProgram {
public:
	bool grouped = false;
	idx_t fallback = 0;
	unique_ptr<CostPreparationTask> Start() const override {
		if (grouped) {
			return make_uniq<GroupedJoinTask>();
		}
		return nullptr;
	}
	idx_t probe_nodes = 0;
	idx_t build_nodes = 0;
	idx_t residual_nodes = 0;
	idx_t probe_batch_keys = 0;
	idx_t build_batch_keys = 0;

	void SetKeys(const NativeScalarProperties &scalar) {
		probe_nodes = scalar.left_key_nodes;
		build_nodes = scalar.right_key_nodes;
		probe_batch_keys = scalar.left_batch_keys;
		build_batch_keys = scalar.right_batch_keys;
	}

	double ExpressionWork(const CostInput &input) const override {
		if (input.inputs.size() != 2) {
			throw InternalException("Comparison pricing requires two physical slots");
		}
		if (!probe_nodes && !build_nodes && !residual_nodes) {
			return NativeCandidateAdd(0, double(fallback) * input.inputs[0].local_rows);
		}
		const auto probe = input.inputs[0].local_rows;
		const auto build = input.inputs[1].local_rows;
		const auto keys = NativeCandidateAdd(
		    EstimateProjectionExpressionWork(input.inputs[0].Batches(), double(probe_nodes), double(probe_batch_keys)),
		    EstimateProjectionExpressionWork(input.inputs[1].Batches(), double(build_nodes), double(build_batch_keys)));
		if (!residual_nodes || !build || !probe) {
			return keys;
		}
		if (input.operation == CostOperation::ASOF_LOOP_JOIN) {
			// The inverse loop compares every pair after computing the keys on their respective inputs.
			return NativeCandidateAdd(keys, double(residual_nodes) * probe * build);
		}
		// In the absence of pre-filter hit counts, allow one hit per probe or the estimated fanout.
		const auto pairs = MinValue(probe * build, MaxValue(probe, input.output.local_rows));
		return NativeCandidateAdd(keys, double(residual_nodes) * pairs);
	}
};

class AsOfLoopRequest final : public RequestCostTask {
public:
	bool Quote(const RequestCostInputs &inputs, CostInput &, shared_ptr<const FamilyParameters> &) override {
		const auto &join =
		    inputs.memo.GetOperatorSnapshot(inputs.expression).GetOperator().Cast<LogicalComparisonJoin>();
		return join.HasArbitraryConditions() || Settings::Get<AsofLoopJoinThresholdSetting>(inputs.context);
	}
};

class AsOfLoopTask final : public CostPreparationTask {
public:
	bool Apply(const SelectedCostInputs &inputs, CostInput &cost) override {
		const auto &join = inputs.logical.Cast<LogicalComparisonJoin>();
		const auto &probe = cost.inputs.at(0);
		if (!join.HasArbitraryConditions() &&
		    (probe.has_unknown_rows ||
		     probe.global_rows >= double(Settings::Get<AsofLoopJoinThresholdSetting>(inputs.context)))) {
			return false;
		}
		collection.Materialize(inputs, cost, cost.build_child);
		// The inverse loop numbers each materialized row.
		if (cost.column_data_block && !cost.column_data_block->vector_bytes.empty()) {
			cost.column_data_block->vector_bytes.push_back(ColumnDataCollectionSegment::GetDataSize(sizeof(int64_t)) +
			                                               ValidityMask::STANDARD_MASK_SIZE);
		}
		auto &snapshot = inputs.memo.GetOperatorSnapshot(inputs.owner.expression);
		auto bound =
		    BindAsOfLoopPlan(inputs.context, join, snapshot.GetChildOutputTypes().at(0).size(), cost.group_state_bytes);
		if (!bound) {
			return false;
		}
		inputs.parameters = FreezeParameters(std::move(bound));
		return true;
	}

private:
	ColumnDataProgress collection;
};
class AsOfLoopProgram final : public ComparisonProgram {
public:
	unique_ptr<RequestCostTask> StartRequest() const override {
		return make_uniq<AsOfLoopRequest>();
	}
	unique_ptr<CostPreparationTask> Start() const override {
		return make_uniq<AsOfLoopTask>();
	}
};

class MaterializeJoinTask final : public CostPreparationTask {
public:
	bool Apply(const SelectedCostInputs &inputs, CostInput &cost) override {
		collection.Materialize(inputs, cost, cost.build_child);
		return true;
	}

private:
	ColumnDataProgress collection;
};
template <bool PAIRWISE>
class MaterializeJoinProgram final : public CostProgram {
public:
	explicit MaterializeJoinProgram(idx_t nodes) : nodes(nodes) {
	}
	unique_ptr<CostPreparationTask> Start() const override {
		return make_uniq<MaterializeJoinTask>();
	}
	double ExpressionWork(const CostInput &cost) const override {
		auto work = double(nodes) * cost.inputs.at(0).local_rows;
		if constexpr (PAIRWISE) {
			work *= cost.inputs.at(1).local_rows;
		}
		return MinValue(std::numeric_limits<double>::max(), work);
	}

private:
	const idx_t nodes;
};
} // namespace

shared_ptr<const CostProgram> HashJoinCost(const NativeScalarProperties &scalar, const LogicalComparisonJoin &join) {
	auto program = make_shared_ptr<ComparisonProgram>();
	program->SetKeys(scalar);
	const auto nodes = scalar.left_key_nodes + scalar.right_key_nodes + join.duplicate_eliminated_columns.size();
	if (nodes > scalar.node_count) {
		throw InternalException("Invalid hash join scalar work");
	}
	program->residual_nodes = scalar.node_count - nodes;
	program->fallback = join.duplicate_eliminated_columns.empty() ? join.conditions.size() : scalar.node_count;
	program->grouped =
	    !join.duplicate_eliminated_columns.empty() || (join.join_type == JoinType::MARK && !join.mark_types.empty() &&
	                                                   join.mark_types.size() + 1 == join.conditions.size());
	return program;
}

shared_ptr<const CostProgram> BlockwiseCost(const NativeScalarProperties &scalar) {
	return make_shared_ptr<const MaterializeJoinProgram<true>>(scalar.node_count);
}
shared_ptr<const CostProgram> PositionalCost(const NativeScalarProperties &scalar) {
	return make_shared_ptr<const MaterializeJoinProgram<false>>(scalar.node_count);
}
shared_ptr<const CostProgram> ComparisonCost(const NativeScalarProperties &scalar) {
	auto program = make_shared_ptr<ComparisonProgram>();
	program->SetKeys(scalar);
	return program;
}
shared_ptr<const CostProgram> AsOfLoopCost(const NativeScalarProperties &scalar, idx_t comparisons) {
	auto program = make_shared_ptr<AsOfLoopProgram>();
	program->SetKeys(scalar);
	if (comparisons) {
		program->residual_nodes = scalar.node_count - scalar.left_key_nodes - scalar.right_key_nodes + comparisons;
	}
	return program;
}

namespace {
class ProbeTask final : public CostPreparationTask {
public:
	bool Apply(const SelectedCostInputs &inputs, CostInput &) override {
		const auto &state = *inputs.owner.children.at(1);
		auto group = inputs.memo.GetChildGroups(inputs.owner.expression).at(1);
		return state.expression == inputs.memo.GetRepresentativeExpressionId(group) &&
		       inputs.family(state) == NativeFamily(NativePhysicalImplementation::COLUMN_DATA_SCAN);
	}
};
class BoundProbe final : public ComparisonProgram {
public:
	unique_ptr<CostPreparationTask> Start() const override {
		return make_uniq<ProbeTask>();
	}
};
class ProbeRequest final : public RequestCostTask {
public:
	bool Quote(const RequestCostInputs &inputs, CostInput &cost,
	           shared_ptr<const FamilyParameters> &parameters) override {
		if (inputs.environment.topology.hosts != 1) {
			return false;
		}
		auto match = MatchRecursiveKeys(inputs.metadata, inputs.expression, inputs.work);
		if (!match) {
			return false;
		}
		cost.recursive_partial_key = match->partial;
		auto &scalar = inputs.scalar;
		auto program = make_shared_ptr<BoundProbe>();
		D_ASSERT(scalar.left_batch_keys >= match->residuals);
		program->probe_nodes = scalar.left_key_nodes - match->residuals;
		program->probe_batch_keys = scalar.left_batch_keys - match->residuals;
		program->residual_nodes = match->residuals;
		parameters = FreezeParameters(make_shared_ptr<RecursiveKeyMatch>(std::move(*match)));
		bound = std::move(program);
		return true;
	}
	shared_ptr<const CostProgram> Bind() const override {
		return bound;
	}

private:
	shared_ptr<const CostProgram> bound;
};
class ProbeProgram final : public ComparisonProgram {
public:
	unique_ptr<RequestCostTask> StartRequest() const override {
		return make_uniq<ProbeRequest>();
	}
};
} // namespace
shared_ptr<const CostProgram> RecursiveProbeCost() {
	return make_shared_ptr<const ProbeProgram>();
}

} // namespace cbo
} // namespace duckdb
