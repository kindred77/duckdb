#include "duckdb/selfevol/program/program.hpp"
#include "duckdb/common/types/value.hpp"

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

//! FNV-1a over fixed-width little-endian fields. Only a lookup hint, never
//! proof of equality.
void Mix(uint64_t &hash, uint64_t field) {
	for (unsigned i = 0; i < 8; i++) {
		hash ^= field & 255;
		hash *= 1099511628211ULL;
		field >>= 8;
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

bool Verify(Region &region, vector<IU> &values, uint64_t &hash, SuboperatorType sink) {
	auto &nodes = region.nodes;
	if (nodes.size() < 2 || nodes.size() > Program::MAX_TERMS * 3 + 2) {
		return false;
	}
	hash = 14695981039346656037ULL;
	Mix(hash, 2); // New operations have distinct tags. Preserve existing filter fingerprints.
	vector<bool> used(nodes.size(), false);
	for (idx_t i = 0; i < nodes.size(); i++) {
		auto &node = nodes[i];
		const bool load = node.kind == SuboperatorType::LOAD_COLUMN || node.kind == SuboperatorType::LOAD_CONSTANT;
		const bool has_operation = node.kind == SuboperatorType::COMPARE || node.kind == SuboperatorType::CONJUNCTION;
		const idx_t max_inputs = Program::MAX_TERMS + (node.kind == SuboperatorType::SET_CONTAINS ? 1 : 0);
		if (node.inputs.size() > max_inputs ||
		    (!load && (node.slot ||
		               (node.kind != SuboperatorType::SIGNED_CAST && node.kind != SuboperatorType::COMPRESS_INTEGER &&
		                node.kind != SuboperatorType::COMPRESS_TEXT && node.source_type != LogicalTypeId::INVALID))) ||
		    (!has_operation && node.operation != ExpressionType::INVALID)) {
			return false;
		}
		Mix(hash, static_cast<uint8_t>(node.kind));
		Mix(hash, node.slot);
		Mix(hash, static_cast<uint64_t>(node.operation));
		Mix(hash, static_cast<uint64_t>(node.source_type));
		const bool decimal_node =
		    node.kind == SuboperatorType::SCALE_DECIMAL || node.kind == SuboperatorType::WIDEN_DECIMAL ||
		    (load && node.source_type == LogicalTypeId::DECIMAL) || node.kind == SuboperatorType::ADD_DECIMAL ||
		    node.kind == SuboperatorType::SUBTRACT_DECIMAL || node.kind == SuboperatorType::MULTIPLY_DECIMAL;
		if (decimal_node) {
			if (!node.width || node.width > 18 || node.scale > node.width) {
				return false;
			}
			Mix(hash, node.width);
			Mix(hash, node.scale);
		} else if (node.width || node.scale) {
			return false;
		}
		Mix(hash, node.inputs.size());
		for (auto id : node.inputs) {
			if (id.index >= i) {
				return false;
			}
			if (sink == SuboperatorType::EMIT_SELECTION && values[id.index].type == LogicalType::VARCHAR &&
			    node.kind != SuboperatorType::TEXT_CONTAINS && node.kind != SuboperatorType::COMPARE &&
			    node.kind != SuboperatorType::IS_NULL && node.kind != SuboperatorType::IS_NOT_NULL) {
				return false;
			}
			used[id.index] = true;
			Mix(hash, id.index);
		}
		auto type = [&](idx_t n) {
			return values[node.inputs[n].index].type.id();
		};
		if (i + 1 == nodes.size()) {
			if (node.kind != sink || node.inputs.empty()) {
				return false;
			}
			if ((sink == SuboperatorType::RANK_KEYS || sink == SuboperatorType::GROUP_SUM ||
			     sink == SuboperatorType::GROUP_COUNT) &&
			    (i != 1 || node.inputs.size() != 1 || type(0) != LogicalTypeId::BIGINT || region.column_count != 1)) {
				return false;
			}
			if (sink == SuboperatorType::REDUCE_DICTIONARY &&
			    (i != 1 || node.inputs.size() != 1 ||
			     (type(0) != LogicalTypeId::BIGINT && type(0) != LogicalTypeId::VARCHAR) || region.column_count != 1)) {
				return false;
			}
			if (sink == SuboperatorType::EMIT_SELECTION &&
			    (node.inputs.size() != 1 || node.inputs[0].index != i - 1 || type(0) != LogicalTypeId::BOOLEAN)) {
				return false;
			}
			continue;
		}
		auto result_type = LogicalTypeId::BOOLEAN;
		LogicalType decimal;

		switch (node.kind) {
		case SuboperatorType::LOAD_COLUMN:
		case SuboperatorType::LOAD_CONSTANT: {
			auto &count = node.kind == SuboperatorType::LOAD_COLUMN ? region.column_count : region.constant_count;
			if (!node.inputs.empty() || node.slot != count++ ||
			    (node.source_type == LogicalTypeId::UHUGEINT && node.kind != SuboperatorType::LOAD_CONSTANT) ||
			    (!decimal_node && !SourceType(node.source_type, sink))) {
				return false;
			}
			result_type = node.source_type;
			break;
		}
		case SuboperatorType::CHECKED_INT32_CAST:
		case SuboperatorType::BIGINT_TO_DOUBLE:
			if (node.inputs.size() != 1 || type(0) != LogicalTypeId::BIGINT) {
				return false;
			}
			result_type =
			    node.kind == SuboperatorType::CHECKED_INT32_CAST ? LogicalTypeId::INTEGER : LogicalTypeId::DOUBLE;
			break;
		case SuboperatorType::HUGEINT_TO_BIGINT:
		case SuboperatorType::BIGINT_TO_HUGEINT: {
			bool widen = node.kind == SuboperatorType::BIGINT_TO_HUGEINT;
			if (sink != SuboperatorType::EMIT_VALUES || node.inputs.size() != 1 ||
			    type(0) != (widen ? LogicalTypeId::BIGINT : LogicalTypeId::HUGEINT)) {
				return false;
			}
			result_type = widen ? LogicalTypeId::HUGEINT : LogicalTypeId::BIGINT;
			break;
		}
		case SuboperatorType::COMPRESS_INTEGER:
		case SuboperatorType::DECOMPRESS_INTEGER: {
			bool compress = node.kind == SuboperatorType::COMPRESS_INTEGER;
			if (node.inputs.size() != 2) {
				return false;
			}
			auto packed =
			    compress ? (node.source_type == LogicalTypeId::INVALID ? LogicalTypeId::UTINYINT : node.source_type)
			             : type(0);
			if (sink != SuboperatorType::EMIT_VALUES ||
			    (packed != LogicalTypeId::USMALLINT && packed != LogicalTypeId::UTINYINT) ||
			    (compress && type(0) != LogicalTypeId::BIGINT) || type(1) != LogicalTypeId::BIGINT ||
			    nodes[node.inputs[1].index].kind != SuboperatorType::LOAD_CONSTANT) {
				return false;
			}
			result_type = compress ? packed : LogicalTypeId::BIGINT;
			break;
		}
		case SuboperatorType::COMPRESS_TEXT:
		case SuboperatorType::DECOMPRESS_TEXT: {
			bool compress = node.kind == SuboperatorType::COMPRESS_TEXT;
			if (sink != SuboperatorType::EMIT_VALUES || node.inputs.size() != 1 ||
			    (compress && type(0) != LogicalTypeId::VARCHAR)) {
				return false;
			}
			auto packed = compress ? node.source_type : type(0);
			if (packed != LogicalTypeId::UINTEGER && packed != LogicalTypeId::UBIGINT) {
				return false;
			}
			result_type = compress ? packed : LogicalTypeId::VARCHAR;
			break;
		}
		case SuboperatorType::INTEGER_TO_BIGINT:
			if (node.inputs.size() != 1 || type(0) != LogicalTypeId::INTEGER) {
				return false;
			}
			result_type = LogicalTypeId::BIGINT;
			break;
		case SuboperatorType::DATE_DIFFERENCE:
			if (node.inputs.size() != 2 || type(0) != LogicalTypeId::DATE || type(1) != LogicalTypeId::DATE) {
				return false;
			}
			result_type = LogicalTypeId::BIGINT;
			break;
		case SuboperatorType::CASE_WHEN:
			if (node.inputs.size() != 3 || type(0) != LogicalTypeId::BOOLEAN ||
			    values[node.inputs[1].index].type != values[node.inputs[2].index].type) {
				return false;
			}
			result_type = type(1);
			decimal = values[node.inputs[1].index].type;
			break;
		case SuboperatorType::TEXT_CONTAINS:
		case SuboperatorType::TEXT_EQUAL:
		case SuboperatorType::TEXT_PREFIX:
			if (node.inputs.size() != 2 || type(0) != LogicalTypeId::VARCHAR || type(1) != LogicalTypeId::VARCHAR ||
			    nodes[node.inputs[0].index].kind != SuboperatorType::LOAD_COLUMN ||
			    nodes[node.inputs[1].index].kind != SuboperatorType::LOAD_CONSTANT) {
				return false;
			}
			break;
		case SuboperatorType::BOOLEAN_NOT:
			if (node.inputs.size() != 1 || type(0) != LogicalTypeId::BOOLEAN) {
				return false;
			}
			break;
		case SuboperatorType::SIGNED_CAST:
			if (node.inputs.size() != 1 || !IsRegionInteger(type(0)) || !IsRegionInteger(node.source_type)) {
				return false;
			}
			result_type = node.source_type;
			break;
		case SuboperatorType::FLOAT_TO_DOUBLE:
			if (node.inputs.size() != 1 || type(0) != LogicalTypeId::FLOAT) {
				return false;
			}
			result_type = LogicalTypeId::DOUBLE;
			break;
		case SuboperatorType::TIMESTAMP_TO_DATE:
			if (node.inputs.size() != 1 || type(0) != LogicalTypeId::TIMESTAMP) {
				return false;
			}
			result_type = LogicalTypeId::DATE;
			break;
		case SuboperatorType::ADD_SIGNED:
		case SuboperatorType::SUBTRACT_SIGNED:
		case SuboperatorType::MULTIPLY_SIGNED:
			if (node.inputs.size() != 2 || !IsRegionInteger(type(0)) || type(0) != type(1)) {
				return false;
			}
			result_type = type(0);
			break;
		case SuboperatorType::SCALE_DECIMAL:
			if (node.inputs.size() != 1 || (type(0) != LogicalTypeId::DOUBLE &&
			                                (type(0) != LogicalTypeId::DECIMAL ||
			                                 DecimalType::GetScale(values[node.inputs[0].index].type) == node.scale))) {
				return false;
			}
			result_type = LogicalTypeId::DECIMAL;
			break;
		case SuboperatorType::WIDEN_DECIMAL:
			if (node.inputs.size() != 1 || type(0) != LogicalTypeId::DECIMAL ||
			    DecimalType::GetScale(values[node.inputs[0].index].type) != node.scale ||
			    DecimalType::GetWidth(values[node.inputs[0].index].type) > node.width) {
				return false;
			}
			result_type = LogicalTypeId::DECIMAL;
			break;
		case SuboperatorType::ADD_DECIMAL:
		case SuboperatorType::SUBTRACT_DECIMAL:
		case SuboperatorType::MULTIPLY_DECIMAL: {
			if (node.inputs.size() != 2 || type(0) != LogicalTypeId::DECIMAL || type(1) != LogicalTypeId::DECIMAL) {
				return false;
			}
			auto a = DecimalType::GetScale(values[node.inputs[0].index].type);
			auto b = DecimalType::GetScale(values[node.inputs[1].index].type);
			if (node.kind == SuboperatorType::MULTIPLY_DECIMAL ? a + b != node.scale
			                                                   : (a != node.scale || b != node.scale)) {
				return false;
			}
			result_type = LogicalTypeId::DECIMAL;
			break;
		}
		case SuboperatorType::TEXT_BYTES:
		case SuboperatorType::INTEGER_SIGN: {
			bool bytes = node.kind == SuboperatorType::TEXT_BYTES;
			if (sink != SuboperatorType::EMIT_VALUES || node.inputs.size() != 1 ||
			    (bytes ? type(0) != LogicalTypeId::VARCHAR : !IsRegionInteger(type(0)))) {
				return false;
			}
			result_type = bytes ? LogicalTypeId::BIGINT : LogicalTypeId::TINYINT;
			break;
		}
		case SuboperatorType::DATE_YEAR:
		case SuboperatorType::DATE_MONTH:
		case SuboperatorType::DATE_DAY:
		case SuboperatorType::DAY_OF_WEEK:
			if (node.inputs.size() != 1 || type(0) != LogicalTypeId::DATE) {
				return false;
			}
			result_type = LogicalTypeId::BIGINT;
			break;
		case SuboperatorType::ADD_DOUBLE:
		case SuboperatorType::SUBTRACT_DOUBLE:
		case SuboperatorType::DIVIDE_DOUBLE:
		case SuboperatorType::MULTIPLY_DOUBLE:
			if (node.inputs.size() != 2 || type(0) != LogicalTypeId::DOUBLE || type(1) != LogicalTypeId::DOUBLE) {
				return false;
			}
			result_type = LogicalTypeId::DOUBLE;
			break;
		case SuboperatorType::DATE_TRUNC_QUARTER:
		case SuboperatorType::DATE_TRUNC_MONTH:
			if (node.inputs.size() != 1 || type(0) != LogicalTypeId::DATE) {
				return false;
			}
			result_type = LogicalTypeId::TIMESTAMP;
			break;
		case SuboperatorType::COMPARE:
			if (node.inputs.size() == 2 && type(0) == LogicalTypeId::VARCHAR &&
			    (sink != SuboperatorType::EMIT_SELECTION ||
			     nodes[node.inputs[0].index].kind != SuboperatorType::LOAD_COLUMN ||
			     nodes[node.inputs[1].index].kind != SuboperatorType::LOAD_CONSTANT)) {
				return false;
			}
			if (!Supported(node.operation) || node.inputs.size() != 2 || type(0) != type(1)) {
				return false;
			}
			break;
		case SuboperatorType::CONJUNCTION:
			if ((node.operation != ExpressionType::CONJUNCTION_AND &&
			     node.operation != ExpressionType::CONJUNCTION_OR) ||
			    node.inputs.size() < 2) {
				return false;
			}
			for (auto id : node.inputs) {
				if (values[id.index].type != LogicalType::BOOLEAN) {
					return false;
				}
			}
			break;
		case SuboperatorType::IS_NULL:
		case SuboperatorType::IS_NOT_NULL:
			if (node.inputs.size() != 1) {
				return false;
			}
			break;
		case SuboperatorType::SET_CONTAINS:
			if (node.inputs.size() < 2 || type(0) == LogicalTypeId::TINYINT) {
				return false;
			}
			for (idx_t j = 1; j < node.inputs.size(); j++) {
				if (nodes[node.inputs[j].index].kind != SuboperatorType::LOAD_CONSTANT || type(j) != type(0)) {
					return false;
				}
			}
			break;
		default:
			return false;
		}
		if (decimal_node) {
			decimal = LogicalType::DECIMAL(node.width, node.scale);
		}
		values.push_back({{i}, result_type == LogicalTypeId::DECIMAL ? decimal : LogicalType(result_type)});
	}
	for (idx_t i = 0; i < values.size(); i++) {
		if (!used[i]) {
			return false;
		}
	}
	const bool literals =
	    sink == SuboperatorType::EMIT_VALUES && region.constant_count && region.constant_count + 1 == nodes.size();
	return (region.column_count > 0 || literals) && region.column_count + region.constant_count <= Program::MAX_INPUTS;
}
} // namespace

IUId ProgramBuilder::Append(Suboperator node) {
	nodes.push_back(std::move(node));
	return {nodes.size() - 1};
}

Program ProgramBuilder::GroupedCount() {
	ProgramBuilder builder;
	auto column = builder.LoadColumn(0, LogicalTypeId::BIGINT);
	builder.Append({SuboperatorType::GROUP_COUNT, {column}});
	return std::move(builder).FinishWithSink(SuboperatorType::GROUP_COUNT).value();
}
Program ProgramBuilder::GroupedSum() {
	ProgramBuilder builder;
	auto column = builder.LoadColumn(0, LogicalTypeId::BIGINT);
	builder.Append({SuboperatorType::GROUP_SUM, {column}});
	return std::move(builder).FinishWithSink(SuboperatorType::GROUP_SUM).value();
}
Program ProgramBuilder::RankedKeys() {
	ProgramBuilder builder;
	auto column = builder.LoadColumn(0, LogicalTypeId::BIGINT);
	builder.Append({SuboperatorType::RANK_KEYS, {column}});
	return std::move(builder).FinishWithSink(SuboperatorType::RANK_KEYS).value();
}

Program ProgramBuilder::DictionarySummary(LogicalTypeId type) {
	if (type != LogicalTypeId::VARCHAR && type != LogicalTypeId::BIGINT) {
		throw InvalidInputException("Unsupported dictionary summary type");
	}
	ProgramBuilder builder;
	auto column = builder.LoadColumn(0, type);
	builder.Append({SuboperatorType::REDUCE_DICTIONARY, {column}});
	return std::move(builder).FinishWithSink(SuboperatorType::REDUCE_DICTIONARY).value();
}

std::optional<Program> ProgramBuilder::FinishFilter() && {
	return std::move(*this).FinishWithSink(SuboperatorType::EMIT_SELECTION);
}

std::optional<Program> ProgramBuilder::FinishProjection() && {
	return std::move(*this).FinishWithSink(SuboperatorType::EMIT_VALUES);
}

std::optional<Program> ProgramBuilder::FinishWithSink(SuboperatorType sink) && {
	Program result;
	result.region.nodes = std::move(nodes);
	if (!Verify(result.region, result.values, result.fingerprint, sink)) {
		return std::nullopt;
	}
	return result;
}

bool Program::IsScalarRegion() const {
	if (EmitsSelection() || IsGroupedReduction() || IsRankedKeys() || IsDictionarySummary() ||
	    values.size() > MAX_TERMS || region.nodes.back().inputs.size() > MAX_OUTPUTS) {
		return false;
	}
	for (auto &node : region.nodes) {
		for (auto arg : node.inputs) {
			if (values[arg.index].type == LogicalType::UHUGEINT && node.kind != SuboperatorType::CASE_WHEN &&
			    node.kind != SuboperatorType::EMIT_VALUES) {
				return false;
			}
			if (values[arg.index].type == LogicalType::HUGEINT && node.kind != SuboperatorType::HUGEINT_TO_BIGINT &&
			    node.kind != SuboperatorType::IS_NULL && node.kind != SuboperatorType::IS_NOT_NULL &&
			    node.kind != SuboperatorType::CASE_WHEN &&
			    !(node.kind == SuboperatorType::EMIT_VALUES &&
			      (region.nodes[arg.index].kind == SuboperatorType::BIGINT_TO_HUGEINT ||
			       region.nodes[arg.index].kind == SuboperatorType::CASE_WHEN))) {
				return false;
			}
		}
		if (node.kind == SuboperatorType::TEXT_CONTAINS) {
			// A single search mask occupies the literal slot, shared only with NULL checks on its source.
			if (region.column_count != 1 || region.constant_count != 1) {
				return false;
			}
			for (auto &op : region.nodes) {
				switch (op.kind) {
				case SuboperatorType::LOAD_COLUMN:
				case SuboperatorType::LOAD_CONSTANT:
				case SuboperatorType::TEXT_CONTAINS:
				case SuboperatorType::IS_NULL:
				case SuboperatorType::IS_NOT_NULL:
				case SuboperatorType::BOOLEAN_NOT:
				case SuboperatorType::EMIT_VALUES:
					break;
				default:
					return false;
				}
				if ((op.kind == SuboperatorType::IS_NULL || op.kind == SuboperatorType::IS_NOT_NULL) &&
				    region.nodes[op.inputs.front().index].kind == SuboperatorType::LOAD_CONSTANT) {
					return false;
				}
			}
		}
		if (node.kind != SuboperatorType::TEXT_CONTAINS && node.kind != SuboperatorType::TEXT_EQUAL &&
		    node.kind != SuboperatorType::TEXT_PREFIX) {
			for (auto arg : node.inputs) {
				if (values[arg.index].type.id() == LogicalTypeId::VARCHAR &&
				    node.kind != SuboperatorType::COMPRESS_TEXT && node.kind != SuboperatorType::TEXT_BYTES &&
				    node.kind != SuboperatorType::IS_NULL && node.kind != SuboperatorType::IS_NOT_NULL &&
				    node.kind != SuboperatorType::CASE_WHEN &&
				    !(node.kind == SuboperatorType::EMIT_VALUES &&
				      (region.nodes[arg.index].kind == SuboperatorType::DECOMPRESS_TEXT ||
				       (region.column_count == 0 && region.nodes[arg.index].kind == SuboperatorType::LOAD_CONSTANT)))) {
					return false;
				}
			}
		}
		if (node.kind == SuboperatorType::SET_CONTAINS ||
		    (node.kind == SuboperatorType::CONJUNCTION && node.inputs.size() != 2)) {
			return false;
		}
		if (node.kind == SuboperatorType::COMPARE) {
			auto type = values[node.inputs.front().index].type.id();
			if (!IsRegionInteger(type) && type != LogicalTypeId::DOUBLE && type != LogicalTypeId::TIMESTAMP &&
			    type != LogicalTypeId::DATE) {
				return false;
			}
		}
	}
	return true;
}

bool Program::IsMultiBigIntPredicate() const {
	if (!EmitsSelection() || region.column_count < 2 ||
	    values.size() - region.column_count - region.constant_count > MAX_TERMS) {
		return false;
	}
	for (idx_t i = 0; i < values.size(); i++) {
		auto &node = region.nodes[i];
		switch (node.kind) {
		case SuboperatorType::LOAD_COLUMN:
		case SuboperatorType::LOAD_CONSTANT:
			if (node.source_type != LogicalTypeId::BIGINT) {
				return false;
			}
			break;
		case SuboperatorType::COMPARE:
		case SuboperatorType::IS_NULL:
		case SuboperatorType::IS_NOT_NULL:
			if (region.nodes[node.inputs[0].index].kind != SuboperatorType::LOAD_COLUMN) {
				return false;
			}
			break;
		case SuboperatorType::CONJUNCTION:
			if (node.inputs.size() != 2) {
				return false;
			}
			break;
		default:
			return false;
		}
	}
	return true;
}
// a < x OR (a = y AND b < z), with either strict comparison reversible.
bool Program::IsDateRange() const {
	auto &n = region.nodes;
	if (!EmitsSelection() || region.column_count != 1 || region.constant_count != 2 || n.size() != 7 ||
	    n[0].kind != SuboperatorType::LOAD_COLUMN || n[0].source_type != LogicalTypeId::DATE ||
	    n[5].kind != SuboperatorType::CONJUNCTION || n[5].operation != ExpressionType::CONJUNCTION_AND ||
	    n[6].inputs[0].index != 5) {
		return false;
	}
	for (idx_t k = 0; k < 2; k++) {
		auto pos = 2 + 2 * k;
		auto &cmp = n[pos];
		if (n[pos - 1].kind != SuboperatorType::LOAD_CONSTANT || cmp.kind != SuboperatorType::COMPARE ||
		    cmp.inputs[0].index != 0 || cmp.inputs[1].index != pos - 1 || n[5].inputs[k].index != pos ||
		    cmp.operation !=
		        (k ? ExpressionType::COMPARE_LESSTHANOREQUALTO : ExpressionType::COMPARE_GREATERTHANOREQUALTO)) {
			return false;
		}
	}
	return true;
}

bool Program::IsIndexedComparison() const {
	auto &n = region.nodes;
	using K = SuboperatorType;
	if (!EmitsSelection() || region.column_count != 1 || n[0].kind != K::LOAD_COLUMN ||
	    n.back().inputs[0].index != n.size() - 2) {
		return false;
	}
	auto type = n[0].source_type;
	auto compare = [&](idx_t pos, ExpressionType op) {
		return n[pos - 1].kind == K::LOAD_CONSTANT && n[pos - 1].source_type == type && n[pos].kind == K::COMPARE &&
		       n[pos].operation == op && n[pos].inputs[0].index == 0 && n[pos].inputs[1].index == pos - 1;
	};
	if (n.size() == 3) {
		return type == LogicalTypeId::VARCHAR && n[1].kind == K::IS_NOT_NULL && n[1].inputs[0].index == 0;
	}
	if (n.size() == 4) {
		return (type == LogicalTypeId::DATE && compare(2, ExpressionType::COMPARE_EQUAL)) ||
		       (type == LogicalTypeId::VARCHAR && compare(2, ExpressionType::COMPARE_LESSTHAN)) ||
		       (type == LogicalTypeId::SMALLINT && compare(2, ExpressionType::COMPARE_GREATERTHANOREQUALTO));
	}
	if (n.size() == 5) {
		return type == LogicalTypeId::SMALLINT && compare(2, ExpressionType::COMPARE_EQUAL) &&
		       n[3].kind == K::BOOLEAN_NOT && n[3].inputs[0].index == 2;
	}
	if ((n.size() != 7 && n.size() != 8) || n[5].kind != K::CONJUNCTION || n[5].inputs.size() != 2 ||
	    n[5].inputs[0].index != 2 || n[5].inputs[1].index != 4) {
		return false;
	}
	if (n.size() == 7) {
		return type == LogicalTypeId::BIGINT && n[5].operation == ExpressionType::CONJUNCTION_AND &&
		       compare(2, ExpressionType::COMPARE_GREATERTHANOREQUALTO) &&
		       compare(4, ExpressionType::COMPARE_LESSTHANOREQUALTO);
	}
	return type == LogicalTypeId::SMALLINT && n[6].kind == K::BOOLEAN_NOT && n[6].inputs[0].index == 5 &&
	       n[5].operation == ExpressionType::CONJUNCTION_OR && compare(2, ExpressionType::COMPARE_EQUAL) &&
	       compare(4, ExpressionType::COMPARE_EQUAL);
}

bool Program::IsOrderedPair() const {
	if (!IsMultiBigIntPredicate() || region.column_count != 2 || region.constant_count != 3 || values.size() != 10) {
		return false;
	}
	auto &nodes = region.nodes;
	auto &root = nodes[nodes.back().inputs[0].index];
	if (root.kind != SuboperatorType::CONJUNCTION || root.operation != ExpressionType::CONJUNCTION_OR) {
		return false;
	}
	auto &tail = nodes[root.inputs[1].index];
	if (tail.kind != SuboperatorType::CONJUNCTION || tail.operation != ExpressionType::CONJUNCTION_AND) {
		return false;
	}
	auto matches = [&](IUId id, idx_t slot, bool strict) {
		auto &node = nodes[id.index];
		if (node.kind != SuboperatorType::COMPARE || nodes[node.inputs[0].index].slot != slot ||
		    nodes[node.inputs[1].index].kind != SuboperatorType::LOAD_CONSTANT) {
			return false;
		}
		return strict ? (node.operation == ExpressionType::COMPARE_LESSTHAN ||
		                 node.operation == ExpressionType::COMPARE_GREATERTHAN)
		              : node.operation == ExpressionType::COMPARE_EQUAL;
	};
	return matches(root.inputs[0], 0, true) && matches(tail.inputs[0], 0, false) && matches(tail.inputs[1], 1, true);
}

bool Program::IsBigIntPredicate() const {
	auto &nodes = region.nodes;
	if (!EmitsSelection() || region.column_count != 1 || nodes[0].kind != SuboperatorType::LOAD_COLUMN ||
	    nodes[0].source_type != LogicalTypeId::BIGINT || nodes.size() - 2 - region.constant_count > MAX_TERMS) {
		return false;
	}
	for (idx_t i = 1; i + 1 < nodes.size(); i++) {
		auto &node = nodes[i];
		switch (node.kind) {
		case SuboperatorType::LOAD_CONSTANT:
			if (node.source_type != LogicalTypeId::BIGINT) {
				return false;
			}
			break;
		case SuboperatorType::COMPARE:
			if (node.inputs[0].index != 0 || nodes[node.inputs[1].index].kind != SuboperatorType::LOAD_CONSTANT) {
				return false;
			}
			break;
		case SuboperatorType::IS_NULL:
		case SuboperatorType::IS_NOT_NULL:
			if (node.inputs[0].index != 0) {
				return false;
			}
			break;
		case SuboperatorType::CONJUNCTION:
			if (node.inputs.size() != 2) {
				return false;
			}
			break;
		default:
			return false;
		}
	}
	return true;
}

bool Program::IsCheckedCastComparison() const {
	const auto &nodes = region.nodes;
	// The verifier guarantees arities, types, dense slots and a final reference to the last IU.
	return nodes.size() == 5 && EmitsSelection() && nodes[0].kind == SuboperatorType::LOAD_COLUMN &&
	       nodes[1].kind == SuboperatorType::CHECKED_INT32_CAST && nodes[2].kind == SuboperatorType::LOAD_CONSTANT &&
	       nodes[3].kind == SuboperatorType::COMPARE && nodes[3].inputs[0].index == 1 && nodes[3].inputs[1].index == 2;
}

bool Program::IsIntegerSet(LogicalTypeId type) const {
	if (type != LogicalTypeId::BIGINT && type != LogicalTypeId::SMALLINT) {
		return false;
	}
	const auto &nodes = region.nodes;
	if (!EmitsSelection() || region.column_count != 1 || region.constant_count < 2 ||
	    nodes.size() != region.constant_count + 3 || nodes[0].kind != SuboperatorType::LOAD_COLUMN ||
	    nodes[0].source_type != type) {
		return false;
	}
	const auto &root = nodes[nodes.size() - 2];
	if (root.kind != SuboperatorType::SET_CONTAINS || root.inputs.size() != region.constant_count + 1) {
		return false;
	}
	for (idx_t j = 0; j < root.inputs.size(); j++) {
		if (root.inputs[j].index != j) {
			return false;
		}
	}
	return true;
}

bool Program::IsInt32Conjunction() const {
	const auto &nodes = region.nodes;
	if (nodes.size() < 2 || !EmitsSelection()) {
		return false;
	}
	const auto &root = nodes[nodes.size() - 2];
	if (root.kind != SuboperatorType::CONJUNCTION || root.operation != ExpressionType::CONJUNCTION_AND) {
		return false;
	}
	idx_t term = 0;
	for (idx_t i = 0; i + 2 < nodes.size(); i++) {
		if (nodes[i].kind == SuboperatorType::COMPARE) {
			if (term >= root.inputs.size() || root.inputs[term].index != i ||
			    values[nodes[i].inputs[0].index].type != LogicalType::INTEGER) {
				return false;
			}
			term++;
		} else if (nodes[i].source_type != LogicalTypeId::INTEGER) {
			return false;
		}
	}
	return term == root.inputs.size();
}

std::optional<Program> ProgramBuilder::Finish(idx_t expected_terms) && {
	auto program = std::move(*this).FinishFilter();
	if (!program || !program->IsInt32Conjunction()) {
		return std::nullopt;
	}
	auto &nodes = program->region.nodes;
	if (nodes[nodes.size() - 2].inputs.size() != expected_terms) {
		return std::nullopt;
	}
	return program;
}

bool Program::AcceptsBindings(const vector<LogicalType> &columns, const vector<Value> &constants) const {
	if (columns.size() != region.column_count || constants.size() != region.constant_count) {
		return false;
	}
	for (idx_t i = 0; i < values.size(); i++) {
		auto &node = region.nodes[i];
		if (node.kind == SuboperatorType::LOAD_COLUMN && columns[node.slot] != values[i].type) {
			return false;
		}
		if (node.kind == SuboperatorType::LOAD_CONSTANT && constants[node.slot].type() != values[i].type) {
			return false;
		}
	}
	return true;
}

bool Program::Matches(const Program &other) const {
	if (this == &other) {
		return true;
	}
	if (fingerprint != other.fingerprint || region.nodes.size() != other.region.nodes.size()) {
		return false;
	}
	for (idx_t i = 0; i < region.nodes.size(); i++) {
		auto &a = region.nodes[i];
		auto &b = other.region.nodes[i];
		if (a.kind != b.kind || a.operation != b.operation || a.source_type != b.source_type || a.slot != b.slot ||
		    a.width != b.width || a.scale != b.scale || a.inputs.size() != b.inputs.size()) {
			return false;
		}
		for (idx_t j = 0; j < a.inputs.size(); j++) {
			if (a.inputs[j].index != b.inputs[j].index) {
				return false;
			}
		}
	}
	return true;
}
} // namespace selfevol
} // namespace duckdb
