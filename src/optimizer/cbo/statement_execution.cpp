#include "binding_validation.hpp"
#include "duckdb/common/no_destructor.hpp"
#include "duckdb/common/tree_renderer.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/write_plan.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/optimizer/cbo/operators/physical_statement.hpp"
#include "duckdb/planner/operator/list.hpp"
#include "duckdb/planner/operator/logical_copy_to_file.hpp"
#include "duckdb/planner/operator/logical_create.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_set.hpp"
#include "duckdb/planner/operator/logical_vacuum.hpp"
#include "duckdb/planner/operator/logical_export.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"

namespace duckdb {
namespace cbo {
namespace {
struct ExplainExecution final : TypedPhysicalBinding<ExplainExecution> {
	bool single = false;
};
class ExplainEmitter final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &preflight, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		auto &binding = NativeBinding(node);
		auto &context = preflight.context;

		if (binding.parameters) {
			throw InternalException("Unexpected frozen program on EXPLAIN");
		}
		auto &explain = logical.Cast<LogicalExplain>();
		auto renderer = TreeRenderer::CreateRenderer(context, explain.format);
		binding.Prepare<ExplainExecution>().single = renderer && renderer->RendersSinglePlan();
		if (!binding.Prepare<ExplainExecution>().single && explain.explain_type != ExplainType::EXPLAIN_ANALYZE &&
		    explain.logical_plan_opt.empty()) {
			explain.logical_plan_opt = explain.children[0]->ToString(context, explain.format);
		}
	}

	void Seal(ClientContext &context, PhysicalExpression &node) const override {
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		auto &local = *binding.local_operator;
		auto &input = inputs.at(0).get();
		auto &explain = local.Cast<LogicalExplain>();
		return BuildNativeExplain(context, generator, explain, input, binding.Execution<ExplainExecution>().single,
		                          std::move(explain.logical_plan_opt));
	}
};

class ExportEmitter final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &preflight, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		auto &binding = NativeBinding(node);

		if (binding.parameters) {
			throw InternalException("Unexpected frozen program on a selected export");
		}
	}

	void Seal(ClientContext &context, PhysicalExpression &node) const override {
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		auto &local = *binding.local_operator;
		auto &input = inputs.at(0).get();
		return BuildNativeExport(generator, local.Cast<LogicalExport>(), input);
	}
};

class SetVariableEmitter final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &preflight, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		auto &binding = NativeBinding(node);

		if (binding.parameters || logical.children[0]->types.size() != 1) {
			throw InternalException("Selected variable assignment requires a single input column");
		}
	}

	void Seal(ClientContext &context, PhysicalExpression &node) const override {
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		auto &local = *binding.local_operator;
		auto &input = inputs.at(0).get();
		return BuildNativeSetVariable(generator, local.Cast<LogicalSet>(), input);
	}
};

class VacuumEmitter final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &preflight, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		auto &binding = NativeBinding(node);
		auto &context = preflight.context;

		auto &vacuum = logical.Cast<LogicalVacuum>();
		const auto &types = logical.children[0]->types;
		if (binding.parameters || types.size() != vacuum.column_id_map.size()) {
			throw InternalException("Invalid selected VACUUM input layout");
		}
		const auto &columns = vacuum.table->GetColumns();
		for (idx_t i = 0; i < types.size(); i++) {
			context.InterruptCheck();
			auto entry = vacuum.column_id_map.find(i);
			if (entry == vacuum.column_id_map.end() || entry->second >= columns.PhysicalColumnCount()) {
				throw InternalException("Invalid selected VACUUM column index");
			}
			const auto &column = columns.GetColumn(PhysicalIndex(entry->second));
			if (column.GetName() != vacuum.info->columns[i] || !types[i].EqualsIncludingCollation(column.Type())) {
				throw InternalException("Selected VACUUM input changed column identity or type");
			}
		}
	}

	void Seal(ClientContext &context, PhysicalExpression &node) const override {
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		auto &local = *binding.local_operator;
		auto &input = inputs.at(0).get();
		return BuildNativeVacuum(generator, local.Cast<LogicalVacuum>(), input);
	}
};

class CreateTypeEmitter final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &preflight, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		auto &binding = NativeBinding(node);

		auto &types = logical.children[0]->types;
		if (binding.parameters || types.size() != 1 || types[0].id() != LogicalTypeId::VARCHAR) {
			throw InternalException("Selected query enum requires a single VARCHAR input");
		}
	}

	void Seal(ClientContext &context, PhysicalExpression &node) const override {
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		auto &local = *binding.local_operator;
		auto &input = inputs.at(0).get();
		return BuildNativeCreateType(generator, local.Cast<LogicalCreate>(), input);
	}
};
static WriteSource WriterInput(ClientContext &context, PhysicalExpression &node) {
	const auto &source = node.children.at(0)->sources;
	if (!source) {
		throw InvalidInputException("Missing selected writer source capabilities");
	}
	return WriteSource::Bind(context, source->source_order, source->supports_batch_index);
}
struct CopyExecution final : TypedPhysicalBinding<CopyExecution> {
	WriteSource source;
	CopyFunctionExecutionMode mode;
};
class CopyEmitter final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &preflight, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		auto &binding = NativeBinding(node);
		auto &context = preflight.context;

		auto &copy = logical.Cast<LogicalCopyToFile>();
		const auto &types = logical.children[0]->types;
		if (binding.parameters || types.size() != copy.expected_types.size() || copy.names.size() != types.size()) {
			throw InternalException("Invalid selected COPY input layout");
		}
		for (idx_t i = 0; i < types.size(); i++) {
			context.InterruptCheck();
			if (!types[i].EqualsIncludingCollation(copy.expected_types[i])) {
				throw InternalException("Selected COPY input changed column type");
			}
		}
	}

	void Seal(ClientContext &context, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);
		auto &fixed = binding.Prepare<CopyExecution>();
		fixed.source = WriterInput(context, node);
		fixed.mode = BindCopyMode(binding.local_operator->Cast<LogicalCopyToFile>(), fixed.source);
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		auto &local = *binding.local_operator;
		auto &input = inputs.at(0).get();
		auto &fixed = binding.Execution<CopyExecution>();
		fixed.source.Verify(input);
		return BuildCopyToFile(context, generator, local.Cast<LogicalCopyToFile>(), input, fixed.mode);
	}
};
static void ValidateMutation(BindingValidation &preflight, PhysicalExpression &node, LogicalOperator &logical) {
	auto &context = preflight.context;
	auto &binding = NativeBinding(node);

	const auto &types = logical.children[0]->types;
	if (binding.parameters || types.empty()) {
		throw InternalException("Invalid selected mutation input");
	}
	if (logical.type == LogicalOperatorType::LOGICAL_DELETE) {
		auto &del = logical.Cast<LogicalDelete>();
		if (del.expressions.front()->GetReturnType() != LogicalType::ROW_TYPE) {
			throw InternalException("Selected DELETE lost its row identifier");
		}
	} else if (types.back() != LogicalType::ROW_TYPE) {
		throw InternalException("Selected mutation lost its trailing row identifier");
	}
	if (logical.type == LogicalOperatorType::LOGICAL_UPDATE) {
		auto &update = logical.Cast<LogicalUpdate>();
		if (update.capture_old_rows) {
			auto &columns = update.table.GetColumns();
			if (update.old_row_columns.size() != columns.PhysicalColumnCount()) {
				throw InternalException("Incomplete selected UPDATE old row");
			}
			idx_t i = 0;
			for (auto &column : columns.Physical()) {
				context.InterruptCheck();
				auto slot = update.old_row_columns[i++];
				if (slot >= types.size() - 1 || !types[slot].EqualsIncludingCollation(column.Type())) {
					throw InternalException("Invalid selected UPDATE old column");
				}
			}
		}
	}
	if (logical.type == LogicalOperatorType::LOGICAL_MERGE_INTO) {
		auto &merge = logical.Cast<LogicalMergeInto>();
		if (merge.row_id_start != types.size() - 1 ||
		    (merge.source_marker.IsValid() && merge.source_marker.GetIndex() >= merge.row_id_start)) {
			throw InternalException("Invalid selected MERGE row identifier or marker");
		}
	}
}
static void ValidateWrite(BindingValidation &preflight, PhysicalExpression &node, LogicalOperator &logical) {
	auto &context = preflight.context;
	auto &binding = NativeBinding(node);

	const auto &columns = logical.type == LogicalOperatorType::LOGICAL_INSERT
	                          ? logical.Cast<LogicalInsert>().table.GetColumns()
	                          : logical.Cast<LogicalCreateTable>().info->Base().columns;
	auto &types = logical.children[0]->types;
	if (binding.parameters || types.size() != columns.PhysicalColumnCount()) {
		throw InternalException("Invalid selected write input layout");
	}
	idx_t slot = 0;
	for (auto &col : columns.Physical()) {
		context.InterruptCheck();
		if (!types[slot++].EqualsIncludingCollation(col.Type())) {
			throw InternalException("Selected write input changed column type");
		}
	}
}

class DeleteEmitter final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &preflight, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		ValidateMutation(preflight, node, logical);
	}

	void Seal(ClientContext &context, PhysicalExpression &node) const override {
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		auto &local = *binding.local_operator;
		auto &input = inputs.at(0).get();
		auto &op = local.Cast<LogicalDelete>();
		generator.dependencies.AddDependency(op.table);
		return op.table.catalog.PlanDelete(context, generator, op, input);
	}
};

class UpdateEmitter final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &preflight, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		ValidateMutation(preflight, node, logical);
	}

	void Seal(ClientContext &context, PhysicalExpression &node) const override {
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		auto &local = *binding.local_operator;
		auto &input = inputs.at(0).get();
		auto &op = local.Cast<LogicalUpdate>();
		generator.dependencies.AddDependency(op.table);
		return op.table.catalog.PlanUpdate(context, generator, op, input);
	}
};
struct MergeExecution final : TypedPhysicalBinding<MergeExecution> {
	DuckMergePlan plan;
};
class MergeEmitter final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &preflight, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		ValidateMutation(preflight, node, logical);
	}

	void Seal(ClientContext &context, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);
		binding.Prepare<MergeExecution>().plan = DuckMergePlan::Bind(binding.local_operator->Cast<LogicalMergeInto>());
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		auto &local = *binding.local_operator;
		auto &input = inputs.at(0).get();
		auto &op = local.Cast<LogicalMergeInto>();
		generator.dependencies.AddDependency(op.table);
		return binding.Execution<MergeExecution>().plan.Build(context, generator, op, input);
	}
};
struct InsertExecution final : TypedPhysicalBinding<InsertExecution> {
	WriteSource source;
	InsertMode mode;
};
class InsertEmitter final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &preflight, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		ValidateWrite(preflight, node, logical);
	}

	void Seal(ClientContext &context, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);
		auto &fixed = binding.Prepare<InsertExecution>();
		fixed.source = WriterInput(context, node);
		fixed.mode = DuckWritePlan::Insert(fixed.source, binding.local_operator->Cast<LogicalInsert>());
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		auto &local = *binding.local_operator;
		auto &input = inputs.at(0).get();
		auto &fixed = binding.Execution<InsertExecution>();
		fixed.source.Verify(input);
		auto &op = local.Cast<LogicalInsert>();
		generator.dependencies.AddDependency(op.table);
		return DuckWritePlan::BuildInsert(generator, op, input, fixed.mode);
	}
};

struct CreateExecution final : TypedPhysicalBinding<CreateExecution> {
	optional<WriteSource> source;
	InsertMode mode = InsertMode::SERIAL;
};
class CreateEmitter final : public ExecutionMapping {
public:
	void Validate(BindingValidation &validation, PhysicalExpression &node, LogicalOperator &logical) const override {
		NativeExecutionMapping::ValidateOrigin(node, logical);
		ValidateWrite(validation, node, logical);
	}
	void Seal(ClientContext &context, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);
		auto &fixed = binding.Prepare<CreateExecution>();
		if (DuckWritePlan::NeedsInput(context, binding.local_operator->Cast<LogicalCreateTable>())) {
			fixed.source = WriterInput(context, node);
			fixed.mode = DuckWritePlan::CreateAs(*fixed.source);
		}
	}
	duckdb::PhysicalOperator &Construct(ClientContext &, PhysicalPlanGenerator &generator, PhysicalBinding &state,
	                                    const TranslationInputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		auto &fixed = binding.Execution<CreateExecution>();
		auto &op = binding.local_operator->Cast<LogicalCreateTable>();
		if (!fixed.source) {
			return DuckWritePlan::BuildCreate(generator, op);
		}
		auto &input = inputs.child(0);
		fixed.source->Verify(input);
		return DuckWritePlan::BuildCreateAs(generator, op, input, fixed.mode);
	}
};

template <class EMITTER>
const ExecutionMapping &StatementMapping() {
	static const NoDestructor<EMITTER> instance;
	return *instance;
}

template <const ExecutionMapping &(&MAPPING)()>
class PhysicalStatement final : public TypedPhysicalOperator<PhysicalStatement<MAPPING>> {
public:
	PhysicalStatement(PhysicalOperatorId family, idx_t inputs)
	    : TypedPhysicalOperator<PhysicalStatement<MAPPING>>(family), inputs(inputs) {
	}
	optional_ptr<const ExecutionMapping> Mapping() const override {
		return MAPPING();
	}
	bool AcceptsArity(idx_t count) const override {
		return count == inputs;
	}
	bool Equals(const PhysicalStatement &other) const {
		return inputs == other.inputs;
	}
	hash_t HashParameters() const override {
		return Hash(inputs);
	}
	static shared_ptr<const PhysicalOperator> Create(PhysicalOperatorId family, idx_t inputs) {
		return make_shared_ptr<PhysicalStatement>(family, inputs);
	}

private:
	const idx_t inputs;
};
} // namespace

optional<StatementRule> StatementRule::Lookup(LogicalOperatorType type) {
	using Impl = NativePhysicalImplementation;
	switch (type) {
	case LogicalOperatorType::LOGICAL_UNION:
		return StatementRule {Impl::UNION_ALL, false, PhysicalStatement<SetOperationMapping>::Create};
	case LogicalOperatorType::LOGICAL_CHUNK_GET:
		return StatementRule {Impl::COLUMN_DATA_SCAN, false, PhysicalStatement<ColumnScanMapping>::Create};
	case LogicalOperatorType::LOGICAL_PROJECTION:
		return StatementRule {Impl::PROJECTION, false, PhysicalStatement<ProjectionMapping>::Create};
	case LogicalOperatorType::LOGICAL_PREPARE:
		return StatementRule {Impl::PREPARE, false, PhysicalStatement<PrepareMapping>::Create};
	case LogicalOperatorType::LOGICAL_EXPLAIN:
		return StatementRule {Impl::EXPLAIN, false, PhysicalStatement<StatementMapping<ExplainEmitter>>::Create};
	case LogicalOperatorType::LOGICAL_EXPORT:
		return StatementRule {Impl::EXPORT_DATABASE, false, PhysicalStatement<StatementMapping<ExportEmitter>>::Create};
	case LogicalOperatorType::LOGICAL_UPDATE:
		return StatementRule {Impl::UPDATE, true, PhysicalStatement<StatementMapping<UpdateEmitter>>::Create};
	case LogicalOperatorType::LOGICAL_DELETE:
		return StatementRule {Impl::DELETE_OPERATOR, true, PhysicalStatement<StatementMapping<DeleteEmitter>>::Create};
	case LogicalOperatorType::LOGICAL_MERGE_INTO:
		return StatementRule {Impl::MERGE_INTO, true, PhysicalStatement<StatementMapping<MergeEmitter>>::Create};
	case LogicalOperatorType::LOGICAL_INSERT:
		return StatementRule {Impl::INSERT, true, PhysicalStatement<StatementMapping<InsertEmitter>>::Create};
	case LogicalOperatorType::LOGICAL_SET:
		return StatementRule {Impl::SET_VARIABLE, true,
		                      PhysicalStatement<StatementMapping<SetVariableEmitter>>::Create};
	case LogicalOperatorType::LOGICAL_VACUUM:
		return StatementRule {Impl::VACUUM, true, PhysicalStatement<StatementMapping<VacuumEmitter>>::Create};
	case LogicalOperatorType::LOGICAL_CREATE_TYPE:
		return StatementRule {Impl::CREATE_TYPE, true, PhysicalStatement<StatementMapping<CreateTypeEmitter>>::Create};
	case LogicalOperatorType::LOGICAL_CREATE_TABLE:
		return StatementRule {Impl::CREATE_TABLE_AS, true, PhysicalStatement<StatementMapping<CreateEmitter>>::Create};
	case LogicalOperatorType::LOGICAL_COPY_TO_FILE:
		return StatementRule {Impl::COPY_TO_FILE, true, PhysicalStatement<StatementMapping<CopyEmitter>>::Create};

	default:
		return nullopt;
	}
}
} // namespace cbo
} // namespace duckdb
