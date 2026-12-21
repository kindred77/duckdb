#include "duckdb/selfevol/suboperator/signature.hpp"

namespace duckdb {
namespace selfevol {

namespace {
bool Supported(ExpressionType type) {
	switch (type) {
	case ExpressionType::COMPARE_EQUAL:
	case ExpressionType::COMPARE_LESSTHAN:
	case ExpressionType::COMPARE_GREATERTHAN:
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		return true;
	default:
		return false;
	}
}

bool SourceType(LogicalTypeId id, SuboperatorType sink) {
	switch (id) {
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UHUGEINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::FLOAT:
		return sink == SuboperatorType::EMIT_VALUES;
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIMESTAMP:
		return true;
	default:
		return false;
	}
}

} // namespace

bool OperatorSignature::IsDecimal() const {
	return kind == SuboperatorType::SCALE_DECIMAL || kind == SuboperatorType::WIDEN_DECIMAL ||
	       ((kind == SuboperatorType::LOAD_COLUMN || kind == SuboperatorType::LOAD_CONSTANT) &&
	        source_type == LogicalTypeId::DECIMAL) ||
	       kind == SuboperatorType::ADD_DECIMAL || kind == SuboperatorType::SUBTRACT_DECIMAL ||
	       kind == SuboperatorType::MULTIPLY_DECIMAL;
}

std::optional<LogicalType> InferResult(const OperatorSignature &node, SuboperatorType sink) {
	const bool decimal_node = node.IsDecimal();
	if (decimal_node ? (!node.width || node.width > 18 || node.scale > node.width) : (node.width || node.scale)) {
		return std::nullopt;
	}
	auto type = [&](idx_t n) {
		return node.inputs[n].type.get().id();
	};
	auto result_type = LogicalTypeId::BOOLEAN;
	LogicalType decimal;

	switch (node.kind) {
	case SuboperatorType::LOAD_COLUMN:
	case SuboperatorType::LOAD_CONSTANT: {
		if (!node.inputs.empty() ||
		    (node.source_type == LogicalTypeId::UHUGEINT && node.kind != SuboperatorType::LOAD_CONSTANT) ||
		    (!decimal_node && !SourceType(node.source_type, sink))) {
			return std::nullopt;
		}
		result_type = node.source_type;
		break;
	}
	case SuboperatorType::CHECKED_INT32_CAST:
	case SuboperatorType::BIGINT_TO_DOUBLE:
		if (node.inputs.size() != 1 || type(0) != LogicalTypeId::BIGINT) {
			return std::nullopt;
		}
		result_type = node.kind == SuboperatorType::CHECKED_INT32_CAST ? LogicalTypeId::INTEGER : LogicalTypeId::DOUBLE;
		break;
	case SuboperatorType::HUGEINT_TO_BIGINT:
	case SuboperatorType::BIGINT_TO_HUGEINT: {
		bool widen = node.kind == SuboperatorType::BIGINT_TO_HUGEINT;
		if (sink != SuboperatorType::EMIT_VALUES || node.inputs.size() != 1 ||
		    type(0) != (widen ? LogicalTypeId::BIGINT : LogicalTypeId::HUGEINT)) {
			return std::nullopt;
		}
		result_type = widen ? LogicalTypeId::HUGEINT : LogicalTypeId::BIGINT;
		break;
	}
	case SuboperatorType::COMPRESS_INTEGER:
	case SuboperatorType::DECOMPRESS_INTEGER: {
		bool compress = node.kind == SuboperatorType::COMPRESS_INTEGER;
		if (node.inputs.size() != 2) {
			return std::nullopt;
		}
		auto packed = compress
		                  ? (node.source_type == LogicalTypeId::INVALID ? LogicalTypeId::UTINYINT : node.source_type)
		                  : type(0);
		if (sink != SuboperatorType::EMIT_VALUES ||
		    (packed != LogicalTypeId::USMALLINT && packed != LogicalTypeId::UTINYINT) ||
		    (compress && type(0) != LogicalTypeId::BIGINT) || type(1) != LogicalTypeId::BIGINT ||
		    node.inputs[1].producer != SuboperatorType::LOAD_CONSTANT) {
			return std::nullopt;
		}
		result_type = compress ? packed : LogicalTypeId::BIGINT;
		break;
	}
	case SuboperatorType::COMPRESS_TEXT:
	case SuboperatorType::DECOMPRESS_TEXT: {
		bool compress = node.kind == SuboperatorType::COMPRESS_TEXT;
		if (sink != SuboperatorType::EMIT_VALUES || node.inputs.size() != 1 ||
		    (compress && type(0) != LogicalTypeId::VARCHAR)) {
			return std::nullopt;
		}
		auto packed = compress ? node.source_type : type(0);
		if (packed != LogicalTypeId::UINTEGER && packed != LogicalTypeId::UBIGINT) {
			return std::nullopt;
		}
		result_type = compress ? packed : LogicalTypeId::VARCHAR;
		break;
	}
	case SuboperatorType::INTEGER_TO_BIGINT:
		if (node.inputs.size() != 1 || type(0) != LogicalTypeId::INTEGER) {
			return std::nullopt;
		}
		result_type = LogicalTypeId::BIGINT;
		break;
	case SuboperatorType::DATE_DIFFERENCE:
		if (node.inputs.size() != 2 || type(0) != LogicalTypeId::DATE || type(1) != LogicalTypeId::DATE) {
			return std::nullopt;
		}
		result_type = LogicalTypeId::BIGINT;
		break;
	case SuboperatorType::CASE_WHEN:
		if (node.inputs.size() != 3 || type(0) != LogicalTypeId::BOOLEAN ||
		    node.inputs[1].type.get() != node.inputs[2].type.get()) {
			return std::nullopt;
		}
		result_type = type(1);
		decimal = node.inputs[1].type.get();
		break;
	case SuboperatorType::TEXT_CONTAINS:
	case SuboperatorType::TEXT_EQUAL:
	case SuboperatorType::TEXT_PREFIX:
		if (node.inputs.size() != 2 || type(0) != LogicalTypeId::VARCHAR || type(1) != LogicalTypeId::VARCHAR ||
		    node.inputs[0].producer != SuboperatorType::LOAD_COLUMN ||
		    node.inputs[1].producer != SuboperatorType::LOAD_CONSTANT) {
			return std::nullopt;
		}
		break;
	case SuboperatorType::BOOLEAN_NOT:
		if (node.inputs.size() != 1 || type(0) != LogicalTypeId::BOOLEAN) {
			return std::nullopt;
		}
		break;
	case SuboperatorType::SIGNED_CAST:
		if (node.inputs.size() != 1 || !IsRegionInteger(type(0)) || !IsRegionInteger(node.source_type)) {
			return std::nullopt;
		}
		result_type = node.source_type;
		break;
	case SuboperatorType::FLOAT_TO_DOUBLE:
		if (node.inputs.size() != 1 || type(0) != LogicalTypeId::FLOAT) {
			return std::nullopt;
		}
		result_type = LogicalTypeId::DOUBLE;
		break;
	case SuboperatorType::TIMESTAMP_TO_DATE:
		if (node.inputs.size() != 1 || type(0) != LogicalTypeId::TIMESTAMP) {
			return std::nullopt;
		}
		result_type = LogicalTypeId::DATE;
		break;
	case SuboperatorType::ADD_SIGNED:
	case SuboperatorType::SUBTRACT_SIGNED:
	case SuboperatorType::MULTIPLY_SIGNED:
		if (node.inputs.size() != 2 || !IsRegionInteger(type(0)) || type(0) != type(1)) {
			return std::nullopt;
		}
		result_type = type(0);
		break;
	case SuboperatorType::SCALE_DECIMAL:
		if (node.inputs.size() != 1 ||
		    (type(0) != LogicalTypeId::DOUBLE &&
		     (type(0) != LogicalTypeId::DECIMAL || DecimalType::GetScale(node.inputs[0].type.get()) == node.scale))) {
			return std::nullopt;
		}
		result_type = LogicalTypeId::DECIMAL;
		break;
	case SuboperatorType::WIDEN_DECIMAL:
		if (node.inputs.size() != 1 || type(0) != LogicalTypeId::DECIMAL ||
		    DecimalType::GetScale(node.inputs[0].type.get()) != node.scale ||
		    DecimalType::GetWidth(node.inputs[0].type.get()) > node.width) {
			return std::nullopt;
		}
		result_type = LogicalTypeId::DECIMAL;
		break;
	case SuboperatorType::ADD_DECIMAL:
	case SuboperatorType::SUBTRACT_DECIMAL:
	case SuboperatorType::MULTIPLY_DECIMAL: {
		if (node.inputs.size() != 2 || type(0) != LogicalTypeId::DECIMAL || type(1) != LogicalTypeId::DECIMAL) {
			return std::nullopt;
		}
		auto a = DecimalType::GetScale(node.inputs[0].type.get());
		auto b = DecimalType::GetScale(node.inputs[1].type.get());
		if (node.kind == SuboperatorType::MULTIPLY_DECIMAL ? a + b != node.scale
		                                                   : (a != node.scale || b != node.scale)) {
			return std::nullopt;
		}
		result_type = LogicalTypeId::DECIMAL;
		break;
	}
	case SuboperatorType::TEXT_BYTES:
	case SuboperatorType::INTEGER_SIGN: {
		bool bytes = node.kind == SuboperatorType::TEXT_BYTES;
		if (sink != SuboperatorType::EMIT_VALUES || node.inputs.size() != 1 ||
		    (bytes ? type(0) != LogicalTypeId::VARCHAR : !IsRegionInteger(type(0)))) {
			return std::nullopt;
		}
		result_type = bytes ? LogicalTypeId::BIGINT : LogicalTypeId::TINYINT;
		break;
	}
	case SuboperatorType::DATE_YEAR:
	case SuboperatorType::DATE_MONTH:
	case SuboperatorType::DATE_DAY:
	case SuboperatorType::DAY_OF_WEEK:
		if (node.inputs.size() != 1 || type(0) != LogicalTypeId::DATE) {
			return std::nullopt;
		}
		result_type = LogicalTypeId::BIGINT;
		break;
	case SuboperatorType::ADD_DOUBLE:
	case SuboperatorType::SUBTRACT_DOUBLE:
	case SuboperatorType::DIVIDE_DOUBLE:
	case SuboperatorType::MULTIPLY_DOUBLE:
		if (node.inputs.size() != 2 || type(0) != LogicalTypeId::DOUBLE || type(1) != LogicalTypeId::DOUBLE) {
			return std::nullopt;
		}
		result_type = LogicalTypeId::DOUBLE;
		break;
	case SuboperatorType::DATE_TRUNC_QUARTER:
	case SuboperatorType::DATE_TRUNC_MONTH:
		if (node.inputs.size() != 1 || type(0) != LogicalTypeId::DATE) {
			return std::nullopt;
		}
		result_type = LogicalTypeId::TIMESTAMP;
		break;
	case SuboperatorType::COMPARE:
		if (node.inputs.size() == 2 && type(0) == LogicalTypeId::VARCHAR &&
		    (sink != SuboperatorType::EMIT_SELECTION || node.inputs[0].producer != SuboperatorType::LOAD_COLUMN ||
		     node.inputs[1].producer != SuboperatorType::LOAD_CONSTANT)) {
			return std::nullopt;
		}
		if (!Supported(node.operation) || node.inputs.size() != 2 || type(0) != type(1)) {
			return std::nullopt;
		}
		break;
	case SuboperatorType::CONJUNCTION:
		if ((node.operation != ExpressionType::CONJUNCTION_AND && node.operation != ExpressionType::CONJUNCTION_OR) ||
		    node.inputs.size() < 2) {
			return std::nullopt;
		}
		for (auto &input : node.inputs) {
			if (input.type.get() != LogicalType::BOOLEAN) {
				return std::nullopt;
			}
		}
		break;
	case SuboperatorType::IS_NULL:
	case SuboperatorType::IS_NOT_NULL:
		if (node.inputs.size() != 1) {
			return std::nullopt;
		}
		break;
	case SuboperatorType::SET_CONTAINS:
		if (node.inputs.size() < 2 || type(0) == LogicalTypeId::TINYINT) {
			return std::nullopt;
		}
		for (idx_t j = 1; j < node.inputs.size(); j++) {
			if (node.inputs[j].producer != SuboperatorType::LOAD_CONSTANT || type(j) != type(0)) {
				return std::nullopt;
			}
		}
		break;
	default:
		return std::nullopt;
	}
	if (decimal_node) {
		decimal = LogicalType::DECIMAL(node.width, node.scale);
	}
	return result_type == LogicalTypeId::DECIMAL ? decimal : LogicalType(result_type);
}

} // namespace selfevol
} // namespace duckdb
