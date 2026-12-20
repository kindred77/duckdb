#include "duckdb/rocksdb/rocks_catalog.hpp"
#include "duckdb/rocksdb/rocks_statement.hpp"
#include "../storage/storage_reservation.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/types/vector_buffer.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/row_id_deduplicator.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/main/valid_checker.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/parallel/pipeline.hpp"
#include "duckdb/parallel/meta_pipeline.hpp"

namespace duckdb {
namespace rocks_storage {
namespace {

struct WriteGlobalState final : GlobalSinkState {
	WriteGlobalState(ClientContext &context, RocksTableEntry &table, MutationKind kind)
	    : statement(table.Owner().TransactionFor(context).Statement(context)) {
		auto &transaction = table.Owner().TransactionFor(context);
		statement->Begin(transaction, context);
		if (transaction.IsReadOnly()) {
			transaction.SetReadWrite();
		}
		if (kind == MutationKind::INSERT && !table.HasPrimaryKey()) {
			const auto definition = statement->storage->Table(table.oid).definition;
			if (definition.primary_key_column || definition.tablets.size() != 1) {
				throw InvalidInputException("Inserting without a primary key requires an explicit tablet");
			}
			insert_tablet = definition.tablets.front();
		} else if (kind != MutationKind::INSERT) {
			targets = make_uniq<RowIdDeduplicator>(context, vector<LogicalType> {LogicalType::BLOB});
		}
	}
	shared_ptr<RocksStatementState> statement;
	unique_ptr<RowIdDeduplicator> targets;
	TabletId insert_tablet = 1;
	idx_t count = 0;
};

struct WriteLocalState final : LocalSinkState {
	WriteLocalState(ClientContext &context, const vector<LogicalType> &types,
	                const vector<unique_ptr<Expression>> &defaults)
	    : defaults(context, defaults) {
		values.Initialize(BufferManager::GetBufferManager(*context.db).GetBufferAllocator(), types);
	}
	DataChunk values;
	ExpressionExecutor defaults;
};

struct WriteSourceState final : GlobalSourceState {
	bool finished = false;
};

class PhysicalRocksWrite final : public PhysicalOperator {
public:
	PhysicalRocksWrite(PhysicalPlan &plan, vector<LogicalType> types, RocksTableEntry &table, MutationKind kind,
	                   vector<uint32_t> columns, vector<unique_ptr<Expression>> expressions,
	                   vector<unique_ptr<Expression>> defaults, idx_t target_index, bool replace, idx_t cardinality)
	    : PhysicalOperator(plan,
	                       kind == MutationKind::INSERT   ? PhysicalOperatorType::INSERT
	                       : kind == MutationKind::UPDATE ? PhysicalOperatorType::UPDATE
	                                                      : PhysicalOperatorType::DELETE_OPERATOR,
	                       std::move(types), cardinality),
	      table(table.shared_from_this()), kind(kind), columns(std::move(columns)), expressions(std::move(expressions)),
	      defaults(std::move(defaults)), target_index(target_index), replace(replace) {
		for (auto column : this->columns) {
			value_types.push_back(table.GetColumns().GetColumn(PhysicalIndex(column - 1)).Type());
		}
	}

	bool IsSink() const override {
		return true;
	}
	void BuildPipelines(Pipeline &current, MetaPipeline &meta_pipeline) override {
		auto &context = current.GetClientContext();
		auto &transaction = table->Owner().TransactionFor(context);
		transaction.Statement(context)->Begin(transaction, context);
		PhysicalOperator::BuildPipelines(current, meta_pipeline);
	}
	bool IsSource() const override {
		return true;
	}
	bool SinkOrderDependent() const override {
		return true;
	}
	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &context) const override {
		return make_uniq<WriteGlobalState>(context, *table, kind);
	}
	unique_ptr<LocalSinkState> GetLocalSinkState(ExecutionContext &context) const override {
		return make_uniq<WriteLocalState>(context.client, value_types, defaults);
	}
	SinkResultType Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const override {
		auto &global = input.global_state.Cast<WriteGlobalState>();
		auto &local = input.local_state.Cast<WriteLocalState>();
		lock_guard<mutex> guard(global.statement->lock);
		auto &storage = *global.statement->storage;
		context.client.InterruptCheck();
		if (kind == MutationKind::INSERT) {
			storage.Stage(table->oid, global.insert_tablet, kind, chunk, columns);
			global.count += chunk.size();
			return SinkResultType::NEED_MORE_INPUT;
		}
		SelectionVector selection(chunk.size());
		const auto count = global.targets->Register(chunk.data[target_index], chunk.size(), selection);
		if (!count) {
			return SinkResultType::NEED_MORE_INPUT;
		}
		auto target_values = Vector::Ref(chunk.data[target_index]);
		target_values.Slice(selection, count);
		auto encoded = target_values.Values<string_t>();
		StorageReservation scratch(BufferManager::GetBufferManager(*context.client.db),
		                           table->Owner().Domain()->Options().max_metadata_bytes);
		scratch.Take(count * sizeof(RowTarget));
		for (auto entry : encoded) {
			if (!entry.IsValid()) {
				throw InvalidInputException("Rocks mutation target cannot be NULL");
			}
			scratch.Take(entry.GetValue().GetSize());
		}
		vector<RowTarget> targets;
		targets.reserve(count);
		for (auto entry : encoded) {
			auto value = entry.GetValue();
			targets.push_back(DecodeRowTarget(std::string_view(value.GetData(), value.GetSize())));
		}
		auto &values = local.values;
		values.Reset();
		if (kind == MutationKind::UPDATE) {
			local.defaults.SetChunk(chunk);
			for (idx_t index = 0; index < expressions.size(); ++index) {
				auto &expression = *expressions[index];
				if (expression.GetExpressionType() == ExpressionType::VALUE_DEFAULT) {
					local.defaults.ExecuteExpression(columns[index] - 1, values.data[index]);
				} else {
					values.data[index].Reference(chunk.data[expression.Cast<BoundReferenceExpression>().Index()]);
				}
				values.data[index].Slice(selection, count);
			}
			values.CheckCardinality(count);
		}
		auto stage = [&](MutationKind operation, const DataChunk &data, std::span<const uint32_t> current_columns) {
			const std::span<const RowTarget> all_targets(targets);
			for (idx_t first = 0; first < count;) {
				const auto tablet = targets[first].location.tablet_id;
				auto end = first + 1;
				while (end < count && targets[end].location.tablet_id == tablet) {
					++end;
				}
				auto current_targets = [&](idx_t past_last) {
					return operation == MutationKind::INSERT ? std::span<const RowTarget>()
					                                         : all_targets.subspan(first, past_last - first);
				};
				if (operation == MutationKind::DELETE || (first == 0 && end == count)) {
					storage.Stage(table->oid, tablet, operation, data, current_columns, current_targets(end));
				} else {
					const auto control =
					    data.ColumnCount() * (sizeof(Vector) + sizeof(LogicalType) + 4 * sizeof(VectorBuffer));
					const auto per_row = data.ColumnCount() * sizeof(sel_t);
					const auto available = scratch.bytes - scratch.used;
					if (!per_row || control > available || per_row > available - control) {
						throw InvalidInputException("Storage resource budget exceeded");
					}
					end = first + MinValue(end - first, (available - control) / per_row);
					const auto before = scratch.used;
					scratch.Take(control + (end - first) * per_row);
					{
						DataChunk part;
						part.InitializeEmpty(data.GetTypes());
						part.Slice(data, first, end);
						storage.Stage(table->oid, tablet, operation, part, current_columns, current_targets(end));
					}
					scratch.used = before;
				}
				first = end;
			}
		};
		if (replace) {
			DataChunk empty;
			stage(MutationKind::DELETE, empty, {});
			DataChunk reordered;
			vector<LogicalType> types;
			vector<uint32_t> all_columns;
			for (const auto &column : table->GetColumns().Physical()) {
				types.push_back(column.Type());
				all_columns.push_back(uint32_t(column.Physical().index + 1));
			}
			reordered.InitializeEmpty(types);
			for (idx_t index = 0; index < columns.size(); ++index) {
				reordered.data[columns[index] - 1].Reference(values.data[index]);
			}
			reordered.CheckCardinality(count);
			stage(MutationKind::INSERT, reordered, all_columns);
		} else {
			stage(kind, values, columns);
		}
		global.count += count;
		return SinkResultType::NEED_MORE_INPUT;
	}
	SinkFinalizeType Finalize(Pipeline &, Event &, ClientContext &, OperatorSinkFinalizeInput &) const override {
		return SinkFinalizeType::READY;
	}
	unique_ptr<GlobalSourceState> GetGlobalSourceState(ClientContext &) const override {
		return make_uniq<WriteSourceState>();
	}
	SourceResultType GetDataInternal(ExecutionContext &, DataChunk &chunk, OperatorSourceInput &input) const override {
		auto &state = input.global_state.Cast<WriteSourceState>();
		if (!state.finished) {
			chunk.data[0].Append(Value::BIGINT(NumericCast<int64_t>(sink_state->Cast<WriteGlobalState>().count)));
			state.finished = true;
		}
		return SourceResultType::FINISHED;
	}

private:
	shared_ptr<RocksTableEntry> table;
	MutationKind kind;
	vector<uint32_t> columns;
	vector<LogicalType> value_types;
	vector<unique_ptr<Expression>> expressions;
	vector<unique_ptr<Expression>> defaults;
	idx_t target_index;
	bool replace;
};

} // namespace

PhysicalOperator &RocksCatalog::PlanInsert(ClientContext &, PhysicalPlanGenerator &planner, LogicalInsert &op,
                                           optional_ptr<PhysicalOperator> child) {
	if (!child || op.return_chunk || op.on_conflict_info.action_type != OnConflictAction::THROW) {
		throw NotImplementedException(
		    "Rocks INSERT requires a child and does not support RETURNING or legacy conflict actions");
	}
	if (!op.column_index_map.empty()) {
		child = planner.ResolveDefaultsProjection(op, *child);
	}
	vector<uint32_t> columns;
	for (const auto &column : op.table.GetColumns().Physical()) {
		columns.push_back(uint32_t(column.Physical().index + 1));
	}
	auto &result = planner.Make<PhysicalRocksWrite>(
	    op.types, op.table.Cast<RocksTableEntry>(), MutationKind::INSERT, std::move(columns),
	    vector<unique_ptr<Expression>>(), vector<unique_ptr<Expression>>(), 0, false, op.estimated_cardinality);
	result.children.push_back(*child);
	return result;
}

PhysicalOperator &RocksCatalog::PlanDelete(ClientContext &, PhysicalPlanGenerator &planner, LogicalDelete &op,
                                           PhysicalOperator &child) {
	if (op.return_chunk || op.expressions.size() != 1 ||
	    op.expressions[0]->GetExpressionType() != ExpressionType::BOUND_REF) {
		throw NotImplementedException("Rocks DELETE requires one bound target and does not support RETURNING");
	}
	auto &result = planner.Make<PhysicalRocksWrite>(
	    op.types, op.table.Cast<RocksTableEntry>(), MutationKind::DELETE, vector<uint32_t>(),
	    vector<unique_ptr<Expression>>(), vector<unique_ptr<Expression>>(),
	    op.expressions[0]->Cast<BoundReferenceExpression>().Index(), false, op.estimated_cardinality);
	result.children.push_back(child);
	return result;
}

PhysicalOperator &RocksCatalog::PlanUpdate(ClientContext &, PhysicalPlanGenerator &planner, LogicalUpdate &op,
                                           PhysicalOperator &child) {
	if (op.return_chunk || op.capture_old_rows || child.types.empty()) {
		throw NotImplementedException("Rocks UPDATE does not support RETURNING or transition tables");
	}
	vector<uint32_t> columns;
	for (auto column : op.columns) {
		columns.push_back(uint32_t(column.index + 1));
	}
	for (const auto &expression : op.expressions) {
		if (expression->GetExpressionType() != ExpressionType::BOUND_REF &&
		    expression->GetExpressionType() != ExpressionType::VALUE_DEFAULT) {
			throw NotImplementedException("Rocks UPDATE requires native projected expressions");
		}
	}
	if (op.update_is_del_and_insert && columns.size() != op.table.GetColumns().PhysicalColumnCount()) {
		throw NotImplementedException("Rocks replacement UPDATE requires all physical columns");
	}
	auto &result = planner.Make<PhysicalRocksWrite>(
	    op.types, op.table.Cast<RocksTableEntry>(), MutationKind::UPDATE, std::move(columns), std::move(op.expressions),
	    std::move(op.bound_defaults), child.types.size() - 1, op.update_is_del_and_insert, op.estimated_cardinality);
	result.children.push_back(child);
	return result;
}

} // namespace rocks_storage
} // namespace duckdb
