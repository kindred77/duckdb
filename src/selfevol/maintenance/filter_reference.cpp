#include "duckdb/selfevol/maintenance/filter_reference.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/hugeint.hpp"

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

hugeint_t Unscaled(const Value &value) {
	switch (value.type().InternalType()) {
	case PhysicalType::INT16:
		return value.GetValueUnsafe<int16_t>();
	case PhysicalType::INT32:
		return value.GetValueUnsafe<int32_t>();
	case PhysicalType::INT64:
		return value.GetValueUnsafe<int64_t>();
	default:
		throw InternalException("Invalid decimal representation");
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
	case SuboperatorType::COMPRESS_INTEGER:
	case SuboperatorType::DECOMPRESS_INTEGER: {
		bool pack = node.kind == SuboperatorType::COMPRESS_INTEGER;
		bool wide = node.source_type == LogicalTypeId::USMALLINT;
		if (arg(0).IsNull() || arg(1).IsNull()) {
			return Value(pack ? (wide ? LogicalType::USMALLINT : LogicalType::UTINYINT) : LogicalType::BIGINT);
		}
		auto value = arg(0).GetValue<int64_t>(), minimum = arg(1).GetValue<int64_t>();
		if (pack) {
			auto delta = uint64_t(value) - uint64_t(minimum);
			if (value < minimum || delta > (wide ? 65535U : 255U)) {
				throw OutOfRangeException("Invalid compressed integer");
			}
			return wide ? Value::USMALLINT(NumericCast<uint16_t>(delta)) : Value::UTINYINT(NumericCast<uint8_t>(delta));
		}
		if (minimum > INT64_MAX - value) {
			throw OutOfRangeException("Invalid decompressed integer");
		}
		return Value::BIGINT(minimum + value);
	}
	case SuboperatorType::COMPRESS_TEXT: {
		auto type = LogicalType(node.source_type);
		if (arg(0).IsNull()) {
			return Value(type);
		}
		auto width = GetTypeIdSize(type.InternalType());
		auto &str = StringValue::Get(arg(0));
		if (str.size() >= width) {
			throw OutOfRangeException("Invalid short string");
		}
		uint64_t bits = str.size();
		for (idx_t i = 0; i < str.size(); i++) {
			bits |= uint64_t(uint8_t(str[i])) << (8 * (width - i - 1));
		}
		return type == LogicalType::UBIGINT ? Value::UBIGINT(bits) : Value::UINTEGER(NumericCast<uint32_t>(bits));
	}
	case SuboperatorType::DECOMPRESS_TEXT: {
		if (arg(0).IsNull()) {
			return Value(LogicalType::VARCHAR);
		}
		auto bits = arg(0).GetValue<uint64_t>();
		auto width = GetTypeIdSize(arg(0).type().InternalType());
		string str;
		if ((bits & 255) >= width) {
			throw OutOfRangeException("Invalid packed length");
		}
		for (idx_t i = 0; i < (bits & 255); i++) {
			str.push_back(static_cast<char>(bits >> (8 * (width - i - 1))));
		}
		return Value(str);
	}
	case SuboperatorType::TEXT_CONTAINS:
		if (arg(0).IsNull() || arg(1).IsNull()) {
			return Value(LogicalType::BOOLEAN);
		}
		return Value::BOOLEAN(StringValue::Get(arg(0)).find(StringValue::Get(arg(1))) != string::npos);
	case SuboperatorType::TEXT_EQUAL:
	case SuboperatorType::TEXT_PREFIX:
		if (arg(0).IsNull() || arg(1).IsNull()) {
			return Value(LogicalType::BOOLEAN);
		}
		return Value::BOOLEAN(node.kind == SuboperatorType::TEXT_EQUAL
		                          ? arg(0) == arg(1)
		                          : StringUtil::StartsWith(StringValue::Get(arg(0)), StringValue::Get(arg(1))));
	case SuboperatorType::BOOLEAN_NOT:
		return arg(0).IsNull() ? Value(LogicalType::BOOLEAN) : Value::BOOLEAN(!arg(0).GetValue<bool>());
	case SuboperatorType::FLOAT_TO_DOUBLE:
		return arg(0).DefaultCastAs(LogicalType::DOUBLE);
	case SuboperatorType::TIMESTAMP_TO_DATE:
		return arg(0).DefaultCastAs(LogicalType::DATE);
	case SuboperatorType::BIGINT_TO_HUGEINT:
		return arg(0).DefaultCastAs(LogicalType::HUGEINT);
	case SuboperatorType::HUGEINT_TO_BIGINT:
		return arg(0).DefaultCastAs(LogicalType::BIGINT);
	case SuboperatorType::SIGNED_CAST:
		return arg(0).DefaultCastAs(LogicalType(node.source_type));
	case SuboperatorType::ADD_SIGNED:
	case SuboperatorType::SUBTRACT_SIGNED:
	case SuboperatorType::MULTIPLY_SIGNED: {
		if (arg(0).IsNull() || arg(1).IsNull()) {
			return Value(arg(0).type());
		}
		auto x = arg(0).GetValue<hugeint_t>(), y = arg(1).GetValue<hugeint_t>();
		return Value::HUGEINT(node.kind == SuboperatorType::ADD_SIGNED        ? x + y
		                      : node.kind == SuboperatorType::SUBTRACT_SIGNED ? x - y
		                                                                      : x * y)
		    .DefaultCastAs(arg(0).type());
	}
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
	case SuboperatorType::SCALE_DECIMAL:
	case SuboperatorType::WIDEN_DECIMAL:
		return arg(0).DefaultCastAs(LogicalType::DECIMAL(node.width, node.scale));
	case SuboperatorType::ADD_DECIMAL:
	case SuboperatorType::SUBTRACT_DECIMAL:
	case SuboperatorType::MULTIPLY_DECIMAL: {
		if (arg(0).IsNull() || arg(1).IsNull()) {
			return Value(LogicalType::DECIMAL(node.width, node.scale));
		}
		auto a = Unscaled(arg(0)), b = Unscaled(arg(1));
		auto result = node.kind == SuboperatorType::ADD_DECIMAL        ? a + b
		              : node.kind == SuboperatorType::SUBTRACT_DECIMAL ? a - b
		                                                               : a * b;
		int64_t limit = 1;
		for (uint8_t i = 0; i < node.width; i++) {
			limit *= 10;
		}
		if (result >= hugeint_t(limit) || result <= hugeint_t(-limit)) {
			throw OutOfRangeException("Decimal result out of range");
		}
		return Value::DECIMAL(static_cast<int64_t>(result), node.width, node.scale);
	}
	case SuboperatorType::TEXT_BYTES:
		return arg(0).IsNull() ? Value(LogicalType::BIGINT)
		                       : Value::BIGINT(NumericCast<int64_t>(StringValue::Get(arg(0)).size()));
	case SuboperatorType::INTEGER_SIGN: {
		if (arg(0).IsNull()) {
			return Value(LogicalType::TINYINT);
		}
		auto x = arg(0).GetValue<int64_t>();
		return Value::TINYINT(x < 0 ? -1 : x > 0 ? 1 : 0);
	}
	case SuboperatorType::DATE_YEAR:
	case SuboperatorType::DATE_MONTH:
	case SuboperatorType::DATE_DAY:
	case SuboperatorType::DAY_OF_WEEK:
		if (arg(0).IsNull() || !arg(0).GetValue<date_t>().IsFinite()) {
			return Value(LogicalType::BIGINT);
		}
		if (node.kind != SuboperatorType::DAY_OF_WEEK) {
			int32_t year, month, day;
			Date::Convert(arg(0).GetValue<date_t>(), year, month, day);
			return Value::BIGINT(node.kind == SuboperatorType::DATE_YEAR    ? year
			                     : node.kind == SuboperatorType::DATE_MONTH ? month
			                                                                : day);
		}
		return Value::BIGINT(Date::ExtractISODayOfTheWeek(arg(0).GetValue<date_t>()) % 7);
	case SuboperatorType::ADD_DOUBLE:
	case SuboperatorType::SUBTRACT_DOUBLE:
	case SuboperatorType::DIVIDE_DOUBLE:
	case SuboperatorType::MULTIPLY_DOUBLE:
		if (arg(0).IsNull() || arg(1).IsNull()) {
			return Value(LogicalType::DOUBLE);
		}
		if (node.kind == SuboperatorType::ADD_DOUBLE) {
			return Value::DOUBLE(arg(0).GetValue<double>() + arg(1).GetValue<double>());
		}
		if (node.kind == SuboperatorType::SUBTRACT_DOUBLE) {
			return Value::DOUBLE(arg(0).GetValue<double>() - arg(1).GetValue<double>());
		}
		if (node.kind == SuboperatorType::DIVIDE_DOUBLE) {
			if (arg(1).GetValue<double>() == 0) {
				throw OutOfRangeException("Division by zero requires host settings");
			}
			return Value::DOUBLE(arg(0).GetValue<double>() / arg(1).GetValue<double>());
		}
		return Value::DOUBLE(arg(0).GetValue<double>() * arg(1).GetValue<double>());
	case SuboperatorType::DATE_TRUNC_QUARTER:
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
		if (node.kind == SuboperatorType::DATE_TRUNC_QUARTER) {
			month = ((month - 1) / 3) * 3 + 1;
		}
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
	vector<Value> values(program.Values().size());
	vector<bool> done(values.size(), false);
	auto evaluate = [&](auto &self, idx_t i) -> void {
		if (done[i]) {
			return;
		}
		auto &node = nodes[i];
		if (node.kind == SuboperatorType::CASE_WHEN) {
			auto condition = node.inputs[0].index;
			self(self, condition);
			auto branch = node.inputs[!values[condition].IsNull() && values[condition].GetValue<bool>() ? 1 : 2].index;
			self(self, branch);
			values[i] = values[branch];
		} else {
			for (auto input : node.inputs) {
				self(self, input.index);
			}
			values[i] = EvaluateNode(node, values, columns, constants);
		}
		done[i] = true;
	};
	for (auto root : nodes.back().inputs) {
		evaluate(evaluate, root.index);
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
