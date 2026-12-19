#include "duckdb/selfevol/maintenance/filter_reference.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/date.hpp"

namespace duckdb {
namespace selfevol {
namespace {
Value CompareValues(ExpressionType operation, const Value &lhs, const Value &rhs) {
	if (lhs.IsNull() || rhs.IsNull()) {
		return Value(LogicalType::BOOLEAN);
	}
	switch (operation) {
	case ExpressionType::COMPARE_EQUAL:
		return Value::BOOLEAN(lhs == rhs);
	case ExpressionType::COMPARE_LESSTHAN:
		return Value::BOOLEAN(lhs < rhs);
	case ExpressionType::COMPARE_GREATERTHAN:
		return Value::BOOLEAN(lhs > rhs);
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		return Value::BOOLEAN(lhs <= rhs);
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		return Value::BOOLEAN(lhs >= rhs);
	default:
		throw InternalException("Invalid verified filter comparison");
	}
}

Value EvaluateNode(const Suboperator &node, const vector<Value> &values, const vector<Value> &columns,
                   const vector<Value> &constants) {
	auto arg = [&](idx_t i) -> const Value & {
		return values[node.inputs[i].index];
	};
	switch (node.kind) {
	case SuboperatorType::LOAD_COLUMN:
		return columns[node.slot];
	case SuboperatorType::LOAD_CONSTANT:
		return constants[node.slot];
	case SuboperatorType::CHECKED_INT32_CAST:
		return arg(0).DefaultCastAs(LogicalType::INTEGER);
	case SuboperatorType::BIGINT_TO_DOUBLE:
		return arg(0).DefaultCastAs(LogicalType::DOUBLE);
	case SuboperatorType::INTEGER_TO_BIGINT:
		return arg(0).DefaultCastAs(LogicalType::BIGINT);
	case SuboperatorType::DATE_DIFFERENCE:
		if (arg(0).IsNull() || arg(1).IsNull()) {
			return Value(LogicalType::BIGINT);
		}
		return Value::BIGINT(int64_t(arg(0).GetValue<date_t>().days) - int64_t(arg(1).GetValue<date_t>().days));
	case SuboperatorType::MULTIPLY_DOUBLE:
		if (arg(0).IsNull() || arg(1).IsNull()) {
			return Value(LogicalType::DOUBLE);
		}
		return Value::DOUBLE(arg(0).GetValue<double>() * arg(1).GetValue<double>());
	case SuboperatorType::DATE_TRUNC_MONTH: {
		if (arg(0).IsNull()) {
			return Value(LogicalType::TIMESTAMP);
		}
		auto date = arg(0).GetValue<date_t>();
		if (!date.IsFinite()) {
			return arg(0).DefaultCastAs(LogicalType::TIMESTAMP);
		}
		int32_t year, month, day;
		Date::Convert(date, year, month, day);
		return Value::DATE(Date::FromDate(year, month, 1)).DefaultCastAs(LogicalType::TIMESTAMP);
	}
	case SuboperatorType::COMPARE:
		return CompareValues(node.operation, arg(0), arg(1));
	case SuboperatorType::IS_NULL:
		return Value::BOOLEAN(arg(0).IsNull());
	case SuboperatorType::IS_NOT_NULL:
		return Value::BOOLEAN(!arg(0).IsNull());
	case SuboperatorType::CONJUNCTION: {
		const bool decisive = node.operation == ExpressionType::CONJUNCTION_OR;
		bool unknown = false;
		for (auto id : node.inputs) {
			auto &v = values[id.index];
			if (v.IsNull()) {
				unknown = true;
			} else if (v.GetValue<bool>() == decisive) {
				return Value::BOOLEAN(decisive);
			}
		}
		return unknown ? Value(LogicalType::BOOLEAN) : Value::BOOLEAN(!decisive);
	}
	case SuboperatorType::SET_CONTAINS: {
		if (arg(0).IsNull()) {
			return Value(LogicalType::BOOLEAN);
		}
		bool unknown = false;
		for (idx_t i = 1; i < node.inputs.size(); i++) {
			if (arg(i).IsNull()) {
				unknown = true;
			} else if (arg(0) == arg(i)) {
				return Value::BOOLEAN(true);
			}
		}
		return unknown ? Value(LogicalType::BOOLEAN) : Value::BOOLEAN(false);
	}
	default:
		throw InternalException("Invalid verified filter node");
	}
}

std::optional<vector<Value>> EvaluateRegion(const Program &program, const vector<Value> &columns,
                                            const vector<Value> &constants) {
	vector<LogicalType> types;
	for (auto &column : columns) {
		types.push_back(column.type());
	}
	if (!program.AcceptsBindings(types, constants)) {
		return std::nullopt;
	}
	const auto &nodes = program.GetRegion().nodes;
	vector<Value> values;
	values.reserve(program.Values().size());
	for (idx_t i = 0; i + 1 < nodes.size(); i++) {
		values.push_back(EvaluateNode(nodes[i], values, columns, constants));
	}
	return values;
}
} // namespace

std::optional<Value> EvaluateFilterReference(const Program &program, const vector<Value> &columns,
                                             const vector<Value> &constants) {
	if (!program.EmitsSelection()) {
		return std::nullopt;
	}
	auto result = EvaluateRegion(program, columns, constants);
	if (!result) {
		return std::nullopt;
	}
	return result->back();
}

std::optional<vector<Value>> EvaluateProjectionReference(const Program &program, const vector<Value> &columns,
                                                         const vector<Value> &constants) {
	if (program.EmitsSelection()) {
		return std::nullopt;
	}
	auto result = EvaluateRegion(program, columns, constants);
	if (!result) {
		return std::nullopt;
	}
	vector<Value> output;
	for (auto id : program.GetRegion().nodes.back().inputs) {
		output.push_back((*result)[id.index]);
	}
	return output;
}
} // namespace selfevol
} // namespace duckdb
