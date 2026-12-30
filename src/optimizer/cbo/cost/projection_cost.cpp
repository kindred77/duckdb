#include "duckdb/optimizer/cbo/cost/access_cost.hpp"
#include "../translate/selected_layouts.hpp"
#include "../metadata/source_statistics.hpp"
#include "duckdb/optimizer/cbo/search/binding_prefix_index.hpp"
#include "duckdb/execution/projection_plan.hpp"
#include "duckdb/function/scalar/projection_cost.hpp"
#include "duckdb/storage/statistics/string_stats.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
namespace duckdb {
namespace cbo {
namespace {
struct ProjectionCostInputs {
	double fixed_result_bytes = 0;
	bool integer_finalize = false;
	idx_t vector_expressions = 0;
	bool can_omit_projection = true;
	vector<idx_t> scans;
	vector<idx_t> materializations;

	struct InputIndex {
		explicit InputIndex(GroupExpressionId expression) : expression(expression) {
		}
		GroupExpressionId expression;
		column_binding_map_t<idx_t> slots;
		vector<pair<idx_t, idx_t>> duplicates;
	};

	// Only the snapshot bindings are common to all child choices for this request.
	const InputIndex &GetInputIndex(GroupExpressionId expression, const vector<ColumnBinding> &bindings,
	                                NativeCandidateWork &work) const {
		if (!index) {
			index = make_uniq<InputIndex>(expression);
		} else if (index->expression != expression) {
			throw InternalException("Native projection input index belongs to another expression");
		}
		for (auto i = index->slots.size() + index->duplicates.size(); i < bindings.size(); i++) {
			work.Step();
			auto inserted = index->slots.emplace(bindings[i], i);
			if (!inserted.second) {
				index->duplicates.emplace_back(inserted.first->second, i);
			}
		}
		return *index;
	}

	void AddExpression(const Expression &expression) {
		can_omit_projection =
		    can_omit_projection && expression.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF;
		if (expression.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
			return;
		}
		const auto &properties = expression.Cast<BoundFunctionExpression>().Function().GetProperties();
		if (properties.GetGenericProperties().empty()) {
			return;
		}
		if (properties.GetBooleanProperty(FIXED_RESULT_VECTOR_PROPERTY)) {
			integer_finalize = integer_finalize || properties.GetBooleanProperty(INTEGER_FINALIZE_PROPERTY);
		}
	}

private:
	mutable unique_ptr<InputIndex> index;
};

struct ProjectionCostProgress {
	StringScanProgress scans;
	unique_ptr<NativeStatisticsColumns> input;
	Memo::SlotMappingProgress mapping;
	idx_t materialization = 0;
	double batch_bytes = 0;
};

void PrepareProjectionWork(CostInput &cost, idx_t native_threads, double expression_work,
                           const ProjectionCostInputs &projection, const SearchEnvironment &environment,
                           NativeCandidateWork &work, optional_ptr<const SelectedCostInputs> selected_input,
                           shared_ptr<const NativeStatisticsSnapshot> representative = nullptr,
                           optional_ptr<ProjectionCostProgress> progress = nullptr) {
	const auto rows = cost.inputs[0].local_rows;
	cost.extra_cpu_work = EstimateProjectionExpressionWork(cost.inputs[0].Batches(), expression_work,
	                                                       double(projection.vector_expressions));
	cost.projection_memory_bytes.reset();
	cost.finalize_source = projection.integer_finalize && rows > 0 && selected_input
	                           ? GetFinalizeSource(selected_input->owner.children.at(0)->input.operation)
	                           : CostFinalizeSource::NONE;
	if (rows == 0) {
		return;
	}
	ProjectionCostProgress scratch;
	auto &cursor = progress ? *progress : scratch;
	auto &batch_bytes = cursor.batch_bytes;
	if (!cursor.materialization) {
		batch_bytes = projection.fixed_result_bytes;
	}
	if (!projection.scans.empty()) {
		if (!cursor.input) {
			if (representative) {
				cursor.input = make_uniq<NativeStatisticsColumns>(std::move(representative));
			} else {
				cursor.input = make_uniq<NativeStatisticsColumns>(selected_input->columns(0, cursor.mapping));
			}
		}
		const auto &input = *cursor.input;
		cost.extra_cpu_work =
		    NativeCandidateAdd(cost.extra_cpu_work, StringScanWork(input, rows, projection.scans, work, cursor.scans));
		const auto batch_rows = idx_t(std::ceil(MinValue(rows, double(STANDARD_VECTOR_SIZE))));
		for (auto &i = cursor.materialization; i < projection.materializations.size(); i++) {
			work.Step();
			const auto slot = projection.materializations[i];
			const auto &stats = input.GetColumn(slot).statistics;
			if (!stats || stats->GetStatsType() != StatisticsType::STRING_STATS ||
			    !StringStats::HasMaxStringLength(*stats)) {
				continue;
			}
			batch_bytes = NativeCandidateAdd(batch_bytes, cbo::ConversionBufferBytes(*stats, batch_rows));
		}
	}
	if (batch_bytes) {
		const auto workers = MinValue(
		    native_threads, MinValue(environment.resources.max_threads, environment.topology.workers_per_host));
		cost.projection_memory_bytes = NativeCandidateAdd(0, batch_bytes * double(workers));
	}
}

struct LayoutReader {
	const Memo &memo;
	SelectedLayouts &layouts;
	struct SelectedInputLayout {
		optional_ptr<const vector<idx_t>> positions;
		MemoSlotMapping mapping;

		idx_t GetColumnCount() const {
			return mapping.GetColumnCount();
		}

		idx_t GetPosition(idx_t slot) const {
			if (slot >= GetColumnCount()) {
				throw InternalException("Selected native input slot is outside its layout");
			}
			const auto target = mapping.GetTarget(slot);
			return positions ? positions->at(target) : target;
		}
	};

	struct SelectedLayoutProgress {
		shared_ptr<const CostContext> owner;
		idx_t depth = 0;
		bool entered = false;
		Memo::SlotMappingProgress walk;
		optional<MemoSlotMapping> mapping;
		unique_ptr<SelectedLayout> pending;
		unique_ptr<SelectedLayoutProgress> first;
		unique_ptr<SelectedLayoutProgress> second;
		optional<SelectedInputLayout> result;
		idx_t position = 0;
		struct TableInputs {
			unordered_map<idx_t, vector<idx_t>> positions;
			unordered_map<idx_t, idx_t> used;
			vector<idx_t> remapped;
			idx_t next = 0;
		};
		unique_ptr<TableInputs> table;
	};

	const SelectedInputLayout &GetSelectedChildLayout(const CostContext &owner, idx_t child_index,
	                                                  NativeCandidateWork &work, idx_t depth,
	                                                  unique_ptr<SelectedLayoutProgress> &progress) {
		if (!progress) {
			work.Step();
			auto &groups = memo.GetChildGroups(owner.expression);
			if (owner.children.size() != groups.size() || child_index >= groups.size()) {
				throw InternalException("Invalid selected native layout graph");
			}
			auto &child = owner.children[child_index];
			if (!child || child->key->group != memo.ResolveGroup(groups[child_index])) {
				throw InternalException("Selected native layout has a foreign child");
			}
			progress = make_uniq<SelectedLayoutProgress>();
			progress->owner = child;
			progress->depth = depth + 1;
		}
		if (!progress->result) {
			auto positions = GetDerivedPositions(*progress, work);
			auto group = memo.GetChildGroups(owner.expression)[child_index];
			// Declared outputs already use the expression's original coordinates.
			auto target =
			    positions ? progress->owner->key->group : memo.GetExpressionGroup(progress->owner->expression);
			auto mapping = memo.GetSlotMapping(
			    group, target, [&]() { work.Step(); }, progress->walk);
			const auto count = positions ? positions->size() : memo.GetOriginalOutputBindings(target).size();
			if (count != mapping.GetColumnCount()) {
				throw InternalException("Selected native child layout arity changed");
			}
			progress->result.emplace(SelectedInputLayout {positions, std::move(mapping)});
		}
		return *progress->result;
	}

	void MapSelectedOutputPositions(const CostContext &owner, const OutputLayout &output, vector<idx_t> &positions,
	                                NativeCandidateWork &work, SelectedLayoutProgress &cursor) {
		switch (output.kind) {
		case OutputLayout::Kind::PREFIX:
		case OutputLayout::Kind::CONCATENATE: {
			const auto first_child = output.input;
			auto &first = GetSelectedChildLayout(owner, first_child, work, cursor.depth, cursor.first);
			const auto first_count = first.GetColumnCount();
			optional_ptr<const SelectedInputLayout> second;
			if (output.kind == OutputLayout::Kind::CONCATENATE) {
				second = GetSelectedChildLayout(owner, 1, work, cursor.depth, cursor.second);
			}
			for (auto &i = cursor.position; i < positions.size(); i++) {
				auto &slot = positions[i];
				work.Step();
				if (slot < first_count) {
					slot = first.GetPosition(slot);
				} else if (second && second->GetColumnCount()) {
					slot = first_count + second->GetPosition(slot - first_count);
				}
			}
			break;
		}
		case OutputLayout::Kind::PROJECTED_SUFFIX: {
			const auto &projected = *output.columns;
			if (projected.empty()) {
				break;
			}
			auto &child = GetSelectedChildLayout(owner, 0, work, cursor.depth, cursor.first);
			if (!cursor.table) {
				cursor.table = make_uniq<SelectedLayoutProgress::TableInputs>();
			}
			auto &projected_positions = cursor.table->positions;
			for (auto &i = cursor.table->next; i < projected.size(); i++) {
				work.Step();
				projected_positions[projected[i]].push_back(i);
			}
			auto &remapped = cursor.table->remapped;
			auto &used = cursor.table->used;
			while (remapped.size() < projected.size()) {
				work.Step();
				auto input = projected[remapped.size()];
				auto actual = child.GetPosition(input);
				auto found = projected_positions.find(actual);
				auto occurrence = used[actual]++;
				if (found == projected_positions.end() || occurrence >= found->second.size()) {
					throw InternalException("Selected native table function lost a projected input binding");
				}
				remapped.push_back(found->second[occurrence]);
			}
			const auto offset = positions.size() - projected.size();
			for (auto &i = cursor.position; i < positions.size(); i++) {
				auto &slot = positions[i];
				work.Step();
				if (slot >= offset) {
					slot = offset + remapped.at(slot - offset);
				}
			}
			break;
		}
		case OutputLayout::Kind::DECLARED:
			throw InternalException("Declared output positions do not depend on selected children");
		}
	}
	optional_ptr<const vector<idx_t>> GetDerivedPositions(SelectedLayoutProgress &cursor, NativeCandidateWork &work) {
		auto &owner = cursor.owner;
		while (!cursor.entered) {
			work.Step();
			if (cursor.depth >= 1000) {
				throw InvalidInputException("Selected native layout depth limit exceeded");
			}
			if (!owner->enforcer) {
				cursor.entered = true;
				break;
			}
			if (owner->children.size() != 1 || !owner->children[0] ||
			    owner->key->group != owner->children[0]->key->group) {
				throw InternalException("Selected native layout has an invalid enforcer");
			}
			owner = owner->children[0];
			cursor.depth++;
		}
		const auto output = memo.GetPhysicalExpression(owner->physical_expression).op->Layout();
		if (output.kind == OutputLayout::Kind::DECLARED) {
			return nullptr;
		}
		auto found = layouts.values.find(*owner);
		if (found != layouts.values.end()) {
			return found->second->positions;
		}
		if (!cursor.mapping) {
			cursor.mapping = memo.GetSlotMapping(
			    owner->key->group, memo.GetExpressionGroup(owner->expression), [&]() { work.Step(); }, cursor.walk);
			cursor.pending = make_uniq<SelectedLayout>();
			cursor.pending->owner = owner;
			cursor.pending->positions.reserve(cursor.mapping->GetColumnCount());
		}
		auto &positions = cursor.pending->positions;
		while (positions.size() < cursor.mapping->GetColumnCount()) {
			work.Step();
			positions.push_back(cursor.mapping->GetTarget(positions.size()));
		}
		MapSelectedOutputPositions(*owner, output, positions, work, cursor);
		auto inserted = layouts.values.emplace(*owner, std::move(cursor.pending));
		return inserted.first->second->positions;
	}

	struct ProjectionLayoutProgress {
		unique_ptr<SelectedLayoutProgress> child;
		idx_t duplicate = 0;
		idx_t column = 0;
		optional<bool> omitted;
	};

	bool OmitsSelectedProjection(const CostContext &owner, const ProjectionCostInputs &inputs,
	                             NativeCandidateWork &work, ProjectionLayoutProgress &cursor) {
		if (cursor.omitted) {
			return *cursor.omitted;
		}
		auto &snapshot = memo.GetOperatorSnapshot(owner.expression);
		auto &projection = snapshot.GetOperator().Cast<LogicalProjection>();
		auto &bindings = snapshot.GetChildOutputBindings()[0];
		auto &types = snapshot.GetChildOutputTypes()[0];
		if (projection.types.size() != bindings.size()) {
			return false;
		}
		auto &layout = GetSelectedChildLayout(owner, 0, work, 0, cursor.child);
		const auto &index = inputs.GetInputIndex(owner.expression, bindings, work);
		for (auto &i = cursor.duplicate; i < index.duplicates.size(); i++) {
			work.Step();
			const auto &duplicate = index.duplicates[i];
			if (layout.GetPosition(duplicate.first) != layout.GetPosition(duplicate.second)) {
				throw InternalException("Ambiguous native projection input binding");
			}
		}
		cursor.omitted = CanOmitNativeProjection(
		    projection.types, layout.GetColumnCount(),
		    [&](idx_t i) -> optional_ptr<const LogicalType> {
			    work.Step();
			    auto &reference = projection.expressions[i]->Cast<BoundColumnRefExpression>();
			    auto found = index.slots.find(reference.Binding());
			    if (reference.Depth() || found == index.slots.end() ||
			        reference.GetReturnType() != types[found->second]) {
				    throw InternalException("Invalid native projection input binding");
			    }
			    return layout.GetPosition(found->second) == i ? optional_ptr<const LogicalType>(types[found->second])
			                                                  : nullptr;
		    },
		    cursor.column);
		return *cursor.omitted;
	}
};
class ProjectionTask final : public CostPreparationTask {
public:
	ProjectionTask(shared_ptr<const ProjectionCostInputs> projection, idx_t nodes,
	               unique_ptr<CostPreparationTask> filter)
	    : projection(std::move(projection)), nodes(nodes), filter(std::move(filter)) {
	}
	bool Apply(const SelectedCostInputs &inputs, CostInput &cost) override {
		if (!filter) {
			const auto &child = cost.inputs.at(0);
			cost.output.batch_rows = child.batch_rows;
			if (cost.output.global_rows == child.local_rows) {
				cost.output.uncached_pipelines = child.uncached_pipelines;
				cost.output.pipelines = child.pipelines;
			}
			if (projection->can_omit_projection) {
				LayoutReader reader {inputs.memo, inputs.layouts};
				if (reader.OmitsSelectedProjection(inputs.owner, *projection, inputs.work, layout)) {
					cost.operation = CostOperation::PASS_THROUGH;
					cost.extra_cpu_work = 0;
					cost.projection_memory_bytes.reset();
					return true;
				}
			}
		}
		if (!filter || !projection->scans.empty()) {
			PrepareProjectionWork(cost, inputs.sources.native_threads, double(nodes), *projection, inputs.environment,
			                      inputs.work, inputs, nullptr, progress);
		}
		return !filter || filter->Apply(inputs, cost);
	}

private:
	shared_ptr<const ProjectionCostInputs> projection;
	const idx_t nodes;
	unique_ptr<CostPreparationTask> filter;
	LayoutReader::ProjectionLayoutProgress layout;
	ProjectionCostProgress progress;
};
class BoundProjectionCost final : public CostProgram {
public:
	BoundProjectionCost(shared_ptr<const ProjectionCostInputs> projection, idx_t nodes,
	                    shared_ptr<const CostProgram> filter)
	    : projection(std::move(projection)), nodes(nodes), filter(std::move(filter)) {
	}
	double ExpressionWork(const CostInput &cost) const override {
		return filter ? filter->ExpressionWork(cost)
		              : EstimateProjectionExpressionWork(cost.inputs.at(0).Batches(), double(nodes),
		                                                 double(projection->vector_expressions));
	}
	unique_ptr<CostPreparationTask> Start() const override {
		return make_uniq<ProjectionTask>(projection, nodes, filter ? filter->Start() : nullptr);
	}

private:
	shared_ptr<const ProjectionCostInputs> projection;
	const idx_t nodes;
	shared_ptr<const CostProgram> filter;
};
class ProjectionRequest final : public RequestCostTask {
public:
	ProjectionRequest(idx_t nodes, shared_ptr<const CostProgram> filter) : nodes(nodes), filter(std::move(filter)) {
	}
	bool Derive(const RequestCostInputs &inputs, const MemoSlotMapping &, DerivedProperties &) override {
		auto &work = inputs.work;
		const auto &snapshot = inputs.memo.GetOperatorSnapshot(inputs.expression);
		const auto &scalar = inputs.scalar;
		while (projection->scans.size() < scalar.string_scan_inputs.size()) {
			const auto &scan = scalar.string_scan_inputs[projection->scans.size()];
			auto slot = index.Find(snapshot.GetChildOutputBindings().at(0), scan.binding, [&]() { work.Step(); });
			work.Step();
			if (!slot.IsValid()) {
				throw InternalException("Projection string input lost its binding");
			}
			projection->scans.push_back(slot.GetIndex());
			if (scan.materializes) {
				projection->materializations.push_back(slot.GetIndex());
			}
		}
		if (snapshot.GetOperator().type == LogicalFilter::TYPE && snapshot.GetOperator().expressions.empty()) {
			// PrepareNativeFilter emits only the output mapping when no predicate remains.
			const auto &op = snapshot.GetOperator().Cast<LogicalFilter>();
			pass_through = !op.HasProjectionMap();
			nodes = op.projection_map.size();
			projection->vector_expressions = nodes;
			projection->can_omit_projection = false;
			filter.reset();
		} else if (!filter) {
			const auto &expressions = snapshot.GetOperator().expressions;
			for (; next < expressions.size(); ++next) {
				work.Step();
				projection->AddExpression(*expressions[next]);
			}
			projection->vector_expressions = scalar.batch_projection_nodes;
			projection->fixed_result_bytes = double(scalar.fixed_projection_width) * STANDARD_VECTOR_SIZE;
		}
		return true;
	}
	bool NeedsColumns() const override {
		return !projection->scans.empty();
	}
	bool Quote(const RequestCostInputs &inputs, CostInput &cost, shared_ptr<const FamilyParameters> &) override {
		if (pass_through) {
			cost.operation = CostOperation::PASS_THROUGH;
		} else if (!filter) {
			cost.operation =
			    projection->vector_expressions == nodes ? CostOperation::VECTOR_PROJECTION : CostOperation::PROJECTION;
		}
		if (!filter || NeedsColumns()) {
			PrepareProjectionWork(cost, inputs.sources.native_threads, double(nodes), *projection, inputs.environment,
			                      inputs.work, nullptr, inputs.representative_input, progress);
		}
		return true;
	}
	shared_ptr<const CostProgram> Bind() const override {
		return make_shared_ptr<const BoundProjectionCost>(projection, nodes, filter);
	}

private:
	idx_t nodes;
	bool pass_through = false;
	shared_ptr<const CostProgram> filter;
	BindingPrefixIndex index;
	idx_t next = 0;
	shared_ptr<ProjectionCostInputs> projection = make_shared_ptr<ProjectionCostInputs>();
	ProjectionCostProgress progress;
};
class ProjectionPricing final : public CostProgram {
public:
	ProjectionPricing(idx_t nodes, shared_ptr<const CostProgram> filter) : nodes(nodes), filter(std::move(filter)) {
	}
	double ExpressionWork(const CostInput &cost) const override {
		return cost.extra_cpu_work;
	}
	unique_ptr<RequestCostTask> StartRequest() const override {
		return make_uniq<ProjectionRequest>(nodes, filter);
	}

private:
	const idx_t nodes;
	shared_ptr<const CostProgram> filter;
};
} // namespace
shared_ptr<const CostProgram> ProjectionCost(const NativeScalarProperties &scalar,
                                             shared_ptr<const CostProgram> filter) {
	return make_shared_ptr<const ProjectionPricing>(scalar.node_count, std::move(filter));
}
} // namespace cbo
} // namespace duckdb
