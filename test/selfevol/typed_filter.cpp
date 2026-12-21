#include "catch.hpp"
#include "duckdb/selfevol/suboperator/signature.hpp"
#include "duckdb/selfevol/maintenance/filter_reference.hpp"
#include "test_helpers.hpp"

using namespace duckdb;
using namespace duckdb::selfevol;

namespace {
std::optional<Program> FinishPredicate(ProgramBuilder builder, IUId result) {
	builder.Append({SuboperatorType::EMIT_SELECTION, {result}});
	return std::move(builder).FinishFilter();
}

std::optional<Program> Membership(LogicalTypeId type, idx_t count, bool expand = false) {
	ProgramBuilder builder;
	auto col = builder.LoadColumn(0, type);
	vector<IUId> inputs;
	if (!expand) {
		inputs.push_back(col);
	}
	for (idx_t i = 0; i < count; i++) {
		auto literal = builder.LoadConstant(i, type);
		if (expand) {
			inputs.push_back(
			    builder.Append({SuboperatorType::COMPARE, {col, literal}, 0, ExpressionType::COMPARE_EQUAL}));
		} else {
			inputs.push_back(literal);
		}
	}
	auto result =
	    expand ? builder.Append({SuboperatorType::CONJUNCTION, std::move(inputs), 0, ExpressionType::CONJUNCTION_OR})
	           : builder.Append({SuboperatorType::SET_CONTAINS, std::move(inputs)});
	return FinishPredicate(std::move(builder), result);
}

void CheckTruth(const std::optional<Value> &actual, const Value &expected) {
	REQUIRE(actual.has_value());
	REQUIRE(actual->type() == LogicalType::BOOLEAN);
	REQUIRE(actual->IsNull() == expected.IsNull());
	if (!expected.IsNull()) {
		REQUIRE(actual->GetValue<bool>() == expected.GetValue<bool>());
	}
}
} // namespace

TEST_CASE("Self evolution typed filter semantics", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto truth = con.Query("SELECT a,b,a AND b,a OR b,a IS NULL,a IS NOT NULL FROM (VALUES (true),(false),(NULL)) t(a) "
	                       "CROSS JOIN (VALUES (true),(false),(NULL)) u(b)");
	REQUIRE_FALSE(truth->HasError());
	auto rows = truth->Fetch();
	REQUIRE(rows->size() == 9);
	for (idx_t op = 0; op < 4; op++) {
		ProgramBuilder builder;
		auto a = builder.LoadColumn(0, LogicalType::BOOLEAN);
		IUId result;
		if (op < 2) {
			auto b = builder.LoadColumn(1, LogicalType::BOOLEAN);
			result = builder.Append({SuboperatorType::CONJUNCTION,
			                         {a, b},
			                         0,
			                         op == 0 ? ExpressionType::CONJUNCTION_AND : ExpressionType::CONJUNCTION_OR});
		} else {
			result = builder.Append({op == 2 ? SuboperatorType::IS_NULL : SuboperatorType::IS_NOT_NULL, {a}});
		}
		auto graph = FinishPredicate(std::move(builder), result);
		REQUIRE(graph.has_value());
		REQUIRE_FALSE(graph->IsInt32Conjunction());
		for (idx_t i = 0; i < rows->size(); i++) {
			vector<Value> inputs {rows->GetValue(0, i)};
			if (op < 2) {
				inputs.push_back(rows->GetValue(1, i));
			}
			CheckTruth(EvaluateFilterReference(*graph, inputs, {}), rows->GetValue(2 + op, i));
		}
	}
	for (auto type : {LogicalType::SMALLINT, LogicalType::INTEGER, LogicalType::BIGINT}) {
		auto graph = Membership(type, 3);
		auto expanded = Membership(type, 3, true);
		REQUIRE(graph.has_value());
		REQUIRE(expanded.has_value());
		REQUIRE_FALSE(graph->Matches(*expanded));
		REQUIRE_FALSE(graph->IsInt32Conjunction());
		REQUIRE_FALSE(expanded->IsInt32Conjunction());
		REQUIRE(graph->Values().front().type == type);
		REQUIRE(graph->Values().back().type == LogicalType::BOOLEAN);
		string name = LogicalType(type).ToString();
		string low = type == LogicalType::SMALLINT  ? "-32768"
		             : type == LogicalType::INTEGER ? "-2147483648"
		                                            : "-9223372036854775808";
		string high = type == LogicalType::SMALLINT  ? "32767"
		              : type == LogicalType::INTEGER ? "2147483647"
		                                             : "9223372036854775807";
		string cases =
		    "WITH inputs AS (SELECT v::" + name + " AS x FROM (VALUES (NULL),(-1),(0),(2),(" + low + "),(" + high +
		    ")) t(v)), "
		    "bindings AS (SELECT a::" +
		    name + " AS a,b::" + name + " AS b,c::" + name +
		    " AS c FROM (VALUES (NULL,2,2),(-1,0,0),(NULL,NULL,NULL),(" + low + "," + high + ",2)) t(a,b,c)) ";
		auto sql = con.Query(cases + "SELECT x,a,b,c,x IN (a,b,c),x NOT IN (a,b,c) FROM inputs CROSS JOIN bindings");
		REQUIRE_FALSE(sql->HasError());
		auto chunk = sql->Fetch();
		REQUIRE(chunk->size() == 24);
		idx_t hits = 0;
		for (idx_t i = 0; i < chunk->size(); i++) {
			vector<Value> columns {chunk->GetValue(0, i)};
			vector<Value> constants {chunk->GetValue(1, i), chunk->GetValue(2, i), chunk->GetValue(3, i)};
			auto result = EvaluateFilterReference(*graph, columns, constants);
			CheckTruth(result, chunk->GetValue(4, i));
			CheckTruth(EvaluateFilterReference(*expanded, columns, constants), chunk->GetValue(4, i));
			auto negated = result->IsNull() ? Value(LogicalType::BOOLEAN) : Value::BOOLEAN(!result->GetValue<bool>());
			CheckTruth(negated, chunk->GetValue(5, i));
			if (!result->IsNull() && result->GetValue<bool>()) {
				hits++;
			}
		}
		auto filtered = con.Query(cases + "SELECT count(*) FROM inputs CROSS JOIN bindings WHERE x IN (a,b,c)");
		REQUIRE_FALSE(filtered->HasError());
		REQUIRE(filtered->Fetch()->GetValue(0, 0).GetValue<idx_t>() == hits);
	}
}

TEST_CASE("Self evolution typed filter verification", "[.][selfevol]") {
	auto graph = Membership(LogicalType::SMALLINT, 2).value();
	auto other = Membership(LogicalType::INTEGER, 2).value();
	REQUIRE_FALSE(graph.Matches(other));
	REQUIRE(graph.Fingerprint() != other.Fingerprint());
	REQUIRE(graph.Matches(Membership(LogicalType::SMALLINT, 2).value()));
	REQUIRE_FALSE(Membership(LogicalType::SMALLINT, 0).has_value());
	REQUIRE(Membership(LogicalType::SMALLINT, Program::MAX_TERMS).has_value());
	REQUIRE_FALSE(Membership(LogicalType::SMALLINT, Program::MAX_TERMS + 1).has_value());
	REQUIRE_FALSE(Membership(LogicalType::VARCHAR, 2).has_value());
	auto text = Membership(LogicalType::VARCHAR, 2, true);
	REQUIRE(text.has_value());
	REQUIRE_FALSE(text->IsSmallIntSet());
	REQUIRE_FALSE(text->IsBigIntSet());
	REQUIRE_FALSE(Membership(LogicalType::FLOAT, 2).has_value());
	REQUIRE_FALSE(Membership(LogicalType::TINYINT, 2).has_value());
	vector<Value> literals {Value::SMALLINT(-1), Value(LogicalType::SMALLINT)};
	REQUIRE(graph.AcceptsBindings({LogicalType::SMALLINT}, literals));
	REQUIRE_FALSE(graph.AcceptsBindings({LogicalType::INTEGER}, literals));
	REQUIRE_FALSE(graph.AcceptsBindings({LogicalType::SMALLINT}, {Value::INTEGER(32768), literals[1]}));
	REQUIRE_FALSE(graph.AcceptsBindings({LogicalType::SMALLINT}, {literals[0]}));
	REQUIRE_FALSE(EvaluateFilterReference(graph, {Value::INTEGER(1)}, literals).has_value());
	auto invalid = [](vector<Suboperator> nodes) {
		ProgramBuilder builder;
		for (auto &node : nodes) {
			builder.Append(std::move(node));
		}
		return !std::move(builder).FinishFilter().has_value();
	};
	auto original = graph.GetRegion().nodes;
	auto nodes = original;
	nodes[1].source_type = LogicalType::INTEGER;
	REQUIRE(invalid(nodes));
	nodes = original;
	nodes[3].inputs[1] = {0};
	REQUIRE(invalid(nodes));
	nodes = original;
	nodes[3].inputs[0] = {4};
	REQUIRE(invalid(nodes));
	nodes = original;
	nodes[3].kind = SuboperatorType::IS_NULL;
	REQUIRE(invalid(nodes));
	nodes = original;
	nodes[3].kind = SuboperatorType::CONJUNCTION;
	nodes[3].operation = ExpressionType::CONJUNCTION_OR;
	REQUIRE(invalid(nodes));
	nodes = original;
	nodes[3].operation = ExpressionType::COMPARE_EQUAL;
	REQUIRE(invalid(nodes));
	nodes = original;
	nodes[3].inputs.pop_back();
	REQUIRE(invalid(nodes));
	nodes = original;
	nodes[2].slot = 0;
	REQUIRE(invalid(nodes));
	nodes = original;
	nodes[3].source_type = LogicalType::BOOLEAN;
	REQUIRE(invalid(nodes));
	ProgramBuilder builder;
	auto x = builder.LoadColumn(0, LogicalType::INTEGER);
	auto y = builder.LoadColumn(1, LogicalType::INTEGER);
	auto a = builder.Append({SuboperatorType::COMPARE, {x, y}, 0, ExpressionType::COMPARE_EQUAL});
	auto b = builder.Append({SuboperatorType::COMPARE, {a, a}, 0, ExpressionType::COMPARE_EQUAL});
	auto root = builder.Append({SuboperatorType::CONJUNCTION, {a, b}, 0, ExpressionType::CONJUNCTION_AND});
	auto nested = FinishPredicate(std::move(builder), root);
	REQUIRE(nested.has_value());
	REQUIRE_FALSE(nested->IsInt32Conjunction());
}

TEST_CASE("Self evolution suboperator signatures", "[.][selfevol]") {
	using Op = SuboperatorType;
	LogicalType type(LogicalTypeId::BIGINT);
	vector<OperandType> operands = {{Op::LOAD_COLUMN, type}, {Op::LOAD_CONSTANT, type}};
	OperatorSignature membership {
	    Op::SET_CONTAINS, operands, ExpressionType::INVALID, LogicalTypeId::INVALID, 0, 0};
	auto result = InferResult(membership, Op::EMIT_SELECTION);
	REQUIRE(result);
	REQUIRE(*result == LogicalType::BOOLEAN);
	operands[1].producer = Op::LOAD_COLUMN;
	REQUIRE_FALSE(InferResult(membership, Op::EMIT_SELECTION));

	operands.clear();
	OperatorSignature decimal {Op::LOAD_COLUMN, operands, ExpressionType::INVALID, LogicalTypeId::DECIMAL, 12, 3};
	result = InferResult(decimal, Op::EMIT_VALUES);
	REQUIRE(result);
	REQUIRE(*result == LogicalType::DECIMAL(12, 3));
	decimal.scale = 13;
	REQUIRE_FALSE(InferResult(decimal, Op::EMIT_VALUES));
	decimal.scale = 3;
	decimal.width = 19;
	REQUIRE_FALSE(InferResult(decimal, Op::EMIT_VALUES));
}
