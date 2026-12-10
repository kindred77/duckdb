#pragma once

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

namespace duckdb {

struct CBOTestTableInOut {
	struct BindData : FunctionData {
		unique_ptr<FunctionData> Copy() const override {
			return make_uniq<BindData>();
		}
		bool Equals(const FunctionData &) const override {
			return true;
		}
	};

	struct CountState : LocalTableFunctionState {
		idx_t count = 0;
		bool finished = false;
	};

	static unique_ptr<FunctionData> BindIdentity(ClientContext &, TableFunctionBindInput &input,
	                                             vector<LogicalType> &types, vector<Identifier> &names) {
		types = input.input_table_types;
		names = input.input_table_names;
		return make_uniq<BindData>();
	}

	static unique_ptr<FunctionData> BindCast(ClientContext &context, TableFunctionBindInput &input,
	                                         vector<LogicalType> &types, vector<Identifier> &names) {
		input.input_table_types[0] = LogicalType::BIGINT;
		return BindIdentity(context, input, types, names);
	}

	static unique_ptr<FunctionData> BindCount(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
	                                          vector<Identifier> &names) {
		types.push_back(LogicalType::BIGINT);
		names.emplace_back("n");
		return make_uniq<BindData>();
	}

	static OperatorResultType Identity(ExecutionContext &, TableFunctionInput &, DataChunk &input, DataChunk &output) {
		for (idx_t col = 0; col < input.ColumnCount(); col++) {
			output.data[col].Reference(input.data[col]);
		}
		output.SetChildCardinality(input.size());
		return OperatorResultType::NEED_MORE_INPUT;
	}

	static unique_ptr<GlobalTableFunctionState> InitGlobal(ClientContext &, TableFunctionInitInput &) {
		return make_uniq<GlobalTableFunctionState>();
	}

	static unique_ptr<LocalTableFunctionState> InitLocal(ExecutionContext &, TableFunctionInitInput &,
	                                                     GlobalTableFunctionState *) {
		return make_uniq<CountState>();
	}

	static OperatorResultType Count(ExecutionContext &, TableFunctionInput &data, DataChunk &input, DataChunk &output) {
		data.local_state->Cast<CountState>().count += input.size();
		output.SetChildCardinality(0);
		return OperatorResultType::NEED_MORE_INPUT;
	}

	static OperatorFinalizeResultType FinalizeCount(ExecutionContext &, TableFunctionInput &data, DataChunk &output) {
		auto &state = data.local_state->Cast<CountState>();
		if (state.finished) {
			output.SetChildCardinality(0);
			return OperatorFinalizeResultType::FINISHED;
		}
		auto writer = FlatVector::Writer<int64_t>(output.data[0], 1);
		writer.WriteValue(NumericCast<int64_t>(state.count));
		state.finished = true;
		return OperatorFinalizeResultType::HAVE_MORE_OUTPUT;
	}

	static void Register(Connection &con) {
		TableFunction identity("cbo_in_out_identity", {LogicalType::TABLE}, nullptr, BindIdentity);
		identity.in_out_function = Identity;
		identity.supports_bind_data_copy = true;
		CreateTableFunctionInfo identity_info(identity);
		TableFunction cast("cbo_in_out_cast", {LogicalType::TABLE}, nullptr, BindCast);
		cast.in_out_function = Identity;
		cast.supports_bind_data_copy = true;
		CreateTableFunctionInfo cast_info(cast);
		TableFunction count("cbo_in_out_count", {LogicalType::TABLE}, nullptr, BindCount, InitGlobal, InitLocal);
		count.in_out_function = Count;
		count.in_out_function_final = FinalizeCount;
		count.supports_bind_data_copy = true;
		CreateTableFunctionInfo count_info(count);
		con.context->RunFunctionInTransaction([&]() {
			auto &catalog = Catalog::GetSystemCatalog(*con.context);
			catalog.CreateTableFunction(*con.context, identity_info);
			catalog.CreateTableFunction(*con.context, cast_info);
			catalog.CreateTableFunction(*con.context, count_info);
		});
	}
};

} // namespace duckdb
