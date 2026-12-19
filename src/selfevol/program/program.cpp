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

bool SourceType(LogicalTypeId id) {
	switch (id) {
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
		if (node.inputs.size() > max_inputs || (!load && (node.slot || node.source_type != LogicalTypeId::INVALID)) ||
		    (!has_operation && node.operation != ExpressionType::INVALID)) {
			return false;
		}
		Mix(hash, static_cast<uint8_t>(node.kind));
		Mix(hash, node.slot);
		Mix(hash, static_cast<uint64_t>(node.operation));
		Mix(hash, static_cast<uint64_t>(node.source_type));
		Mix(hash, node.inputs.size());
		for (auto id : node.inputs) {
			if (id.index >= i) {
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
			if (sink == SuboperatorType::EMIT_SELECTION &&
			    (node.inputs.size() != 1 || node.inputs[0].index != i - 1 || type(0) != LogicalTypeId::BOOLEAN)) {
				return false;
			}
			continue;
		}
		auto result_type = LogicalTypeId::BOOLEAN;
		switch (node.kind) {
		case SuboperatorType::LOAD_COLUMN:
		case SuboperatorType::LOAD_CONSTANT: {
			auto &count = node.kind == SuboperatorType::LOAD_COLUMN ? region.column_count : region.constant_count;
			if (!node.inputs.empty() || node.slot != count++ || !SourceType(node.source_type)) {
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
		case SuboperatorType::MULTIPLY_DOUBLE:
			if (node.inputs.size() != 2 || type(0) != LogicalTypeId::DOUBLE || type(1) != LogicalTypeId::DOUBLE) {
				return false;
			}
			result_type = LogicalTypeId::DOUBLE;
			break;
		case SuboperatorType::DATE_TRUNC_MONTH:
			if (node.inputs.size() != 1 || type(0) != LogicalTypeId::DATE) {
				return false;
			}
			result_type = LogicalTypeId::TIMESTAMP;
			break;
		case SuboperatorType::COMPARE:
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
			if (node.inputs.size() < 2) {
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
		values.push_back({{i}, LogicalType(result_type)});
	}
	for (idx_t i = 0; i < values.size(); i++) {
		if (!used[i]) {
			return false;
		}
	}
	return region.column_count > 0 && region.column_count + region.constant_count <= Program::MAX_INPUTS;
}
} // namespace

IUId ProgramBuilder::Append(Suboperator node) {
	nodes.push_back(std::move(node));
	return {nodes.size() - 1};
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
	for (auto &node : region.nodes) {
		if (node.kind == SuboperatorType::LOAD_COLUMN && columns[node.slot] != LogicalType(node.source_type)) {
			return false;
		}
		if (node.kind == SuboperatorType::LOAD_CONSTANT &&
		    constants[node.slot].type() != LogicalType(node.source_type)) {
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
		    a.inputs.size() != b.inputs.size()) {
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
