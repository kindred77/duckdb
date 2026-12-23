#include "duckdb.hpp"
#include "duckdb/common/sorting/hashed_sort.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/types/row/tuple_data_collection.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

#include <iostream>

using namespace duckdb;

static void Check(bool condition, const string &message) {
	if (!condition) {
		throw std::runtime_error(message);
	}
}

struct Fixture {
	idx_t rows;
	idx_t groups;
	idx_t width;
	bool constant;

	bool IsNull(idx_t key) const {
		return !constant && key % 13 == 0;
	}
	string Payload(idx_t key) const {
		if (constant) {
			return string(width, 'x');
		}
		auto number = std::to_string(key);
		return string(width - number.size(), '0') + number;
	}
};

static void Inspect(ClientContext &client, const Fixture &fixture, bool force_order, const string &control) {
	const vector<LogicalType> types {LogicalType::INTEGER, LogicalType::VARCHAR};
	vector<unique_ptr<Expression>> partitions;
	for (idx_t column = 0; column < types.size(); column++) {
		partitions.push_back(make_uniq<BoundReferenceExpression>(types[column], column));
	}
	vector<BoundOrderByNode> orders;
	if (force_order) {
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_FIRST,
		                    make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0), nullptr);
	}
	HashedSort sort(client, partitions, orders, types, {}, fixture.rows);
	Check(!sort.integer_partitioning, "unexpected integer partition strategy");
	Check(sort.track_single_keys == !force_order, "native key tracking strategy changed");
	auto global = sort.GetGlobalSinkState(client);
	ThreadContext thread(client);
	ExecutionContext execution(client, thread, nullptr);
	auto local = sort.GetLocalSinkState(execution);
	InterruptState interrupt;
	DataChunk chunk;
	chunk.Initialize(client, types);
	for (idx_t offset = 0; offset < fixture.rows; offset += STANDARD_VECTOR_SIZE) {
		chunk.Reset();
		const auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, fixture.rows - offset);
		{
			auto keys = FlatVector::Writer<int32_t>(chunk.data[0], count);
			auto payloads = FlatVector::Writer<string_t>(chunk.data[1], count);
			for (idx_t i = 0; i < count; i++) {
				const auto key = (offset + i) % fixture.groups;
				keys.WriteValue(int32_t(key));
				const auto payload_key = control == "bad_tuple" ? (key + 1) % fixture.groups : key;
				if (fixture.IsNull(payload_key)) {
					payloads.WriteNull();
				} else {
					auto payload = fixture.Payload(payload_key);
					payloads.WriteValue(string_t(payload));
				}
			}
		}
		chunk.CheckCardinality(count);
		OperatorSinkInput input {*global, *local, interrupt};
		Check(sort.Sink(execution, chunk, input) == SinkResultType::NEED_MORE_INPUT, "sink did not consume input");
	}
	OperatorSinkCombineInput combine {*global, *local, interrupt};
	Check(sort.Combine(execution, combine) == SinkCombineResultType::FINISHED, "combine incomplete");
	OperatorSinkFinalizeInput finalize {*global, interrupt};
	Check(sort.Finalize(client, finalize) ==
	          (fixture.rows ? SinkFinalizeType::READY : SinkFinalizeType::NO_OUTPUT_POSSIBLE),
	      "unexpected finalize result");
	auto source = sort.GetGlobalSourceState(client, *global);
	auto unused = sort.GetLocalSourceState(execution, *source);
	OperatorSourceInput input {*source, *unused, interrupt};
	const auto &groups = sort.GetHashGroups(*source);
	vector<idx_t> counts(MinValue(fixture.rows, fixture.groups), 0);
	idx_t input_rows = 0, output_rows = 0, bypass_rows = 0, sorted_rows = 0, occupied = 0, bypass_bins = 0;
	auto verify = [&](DataChunk &output) {
		Check(output.GetTypes() == types, "output types changed");
		auto keys = output.data[0].Values<int32_t>();
		auto payloads = output.data[1].Values<string_t>();
		for (idx_t row = 0; row < output.size(); row++) {
			Check(keys[row].IsValid(), "NULL key");
			const auto key = keys[row].GetValue();
			Check(key >= 0 && idx_t(key) < counts.size(), "unexpected key");
			if (fixture.IsNull(idx_t(key))) {
				Check(!payloads[row].IsValid(), "complete tuple payload changed");
			} else {
				Check(payloads[row].IsValid() && payloads[row].GetValue().GetString() == fixture.Payload(idx_t(key)),
				      "complete tuple payload changed");
			}
			counts[idx_t(key)]++;
			output_rows++;
		}
	};
	std::cout << "{\"rows\":" << fixture.rows << ",\"groups\":" << fixture.groups << ",\"width\":" << fixture.width
	          << ",\"constant_payload\":" << (fixture.constant ? "true" : "false")
	          << ",\"force_order\":" << (force_order ? "true" : "false") << ",\"bins\":[";
	for (idx_t bin = 0; bin < groups.size(); bin++) {
		const auto count = groups[bin].count;
		input_rows += count;
		const auto before = output_rows;
		bool bypass = false;
		if (count) {
			occupied++;
			auto direct = sort.TryTakeSinglePartition(bin, *source);
			if (direct) {
				bypass = true;
				bypass_bins++;
				bypass_rows += direct->Count();
				TupleDataScanState scan;
				direct->InitializeScan(scan, {0, 1});
				DataChunk output;
				direct->InitializeScanChunk(scan, output);
				while (direct->Scan(scan, output)) {
					verify(output);
				}
			} else {
				sorted_rows += count;
				sort.SortColumnData(execution, bin, finalize);
				Check(sort.MaterializeColumnData(execution, bin, input) == SourceResultType::FINISHED,
				      "materialization incomplete");
				auto data = sort.GetColumnData(bin, input);
				Check(data && data->Count() == count, "sorted bin count changed");
				ColumnDataScanState scan;
				data->InitializeScan(scan);
				DataChunk output;
				data->InitializeScanChunk(output);
				while (data->Scan(scan, output)) {
					verify(output);
				}
			}
		}
		Check(output_rows - before == count, "output bin cardinality changed");
		std::cout << (bin ? "," : "") << "{\"index\":" << bin << ",\"rows\":" << count
		          << ",\"chunks\":" << groups[bin].chunks << ",\"bypass\":" << (bypass ? "true" : "false") << "}";
	}
	if (control == "bad_count") {
		input_rows++;
	}
	Check(input_rows == fixture.rows && output_rows == fixture.rows && bypass_rows + sorted_rows == fixture.rows,
	      "native bin row conservation failed");
	for (idx_t key = 0; key < counts.size(); key++) {
		Check(counts[key] == (fixture.rows - 1 - key) / fixture.groups + 1, "tuple multiplicity changed");
	}
	Check(!force_order || bypass_bins == 0, "ordered control unexpectedly bypassed sorting");
	Check(fixture.groups != 1 || !fixture.rows || force_order || (occupied == 1 && bypass_bins == 1),
	      "single-key control failed to bypass sorting");
	std::cout << "],\"occupied_bins\":" << occupied << ",\"bypass_bins\":" << bypass_bins
	          << ",\"sort_required_bins\":" << occupied - bypass_bins << ",\"bypass_rows\":" << bypass_rows
	          << ",\"sorted_rows\":" << sorted_rows << ",\"verified_rows\":" << output_rows << "}\n";
}

int main(int argc, char **argv) {
	try {
		Check(argc == 6 || (argc == 7 && (string(argv[6]) == "bad_count" || string(argv[6]) == "bad_tuple")),
		      "usage: inspect_window_groups ROWS GROUPS WIDTH keyed|constant ordered|unordered [bad_count|bad_tuple]");
		Fixture fixture {std::stoull(argv[1]), std::stoull(argv[2]), std::stoull(argv[3]),
		                 string(argv[4]) == "constant"};
		Check(fixture.rows <= 262144 && fixture.groups >= 1 && fixture.groups <= 262144 && fixture.width >= 8 &&
		          fixture.width <= 64,
		      "fixture bounds");
		Check(string(argv[4]) == "keyed" || string(argv[4]) == "constant", "unknown payload mode");
		Check(string(argv[5]) == "ordered" || string(argv[5]) == "unordered", "unknown order mode");
		Check(argc != 7 || string(argv[6]) != "bad_tuple" ||
		          (!fixture.constant && fixture.rows && fixture.groups > 1 && fixture.rows % fixture.groups == 0),
		      "tuple control requires equally populated keyed payloads");
		DuckDB db(nullptr);
		Connection con(db);
		auto settings = con.Query("SET threads=1; SET memory_limit='1GB'; SET max_execution_time=30000; "
		                          "SET autoload_known_extensions=false; SET autoinstall_known_extensions=false; "
		                          "SET enable_logging=true; SET warnings_as_errors=true");
		Check(!settings->HasError(), settings->HasError() ? settings->GetError() : "");
		con.BeginTransaction();
		Inspect(*con.context, fixture, string(argv[5]) == "ordered", argc == 7 ? argv[6] : "");
		con.Commit();
		return 0;
	} catch (std::exception &error) {
		std::cerr << error.what() << '\n';
		return 1;
	}
}
