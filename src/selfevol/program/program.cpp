#include "duckdb/selfevol/program/program.hpp"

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

bool Verify(Region &region, vector<IU> &values, idx_t expected_terms, uint64_t &hash) {
	auto &nodes = region.nodes;
	if (expected_terms < 2 || expected_terms > Program::MAX_TERMS || nodes.size() < expected_terms + 3 ||
	    nodes.size() > expected_terms * 3 + 2) {
		return false;
	}
	hash = 14695981039346656037ULL;
	Mix(hash, 1); // INTEGER filter grammar version
	vector<bool> used(nodes.size(), false);
	vector<IUId> comparisons;
	for (idx_t i = 0; i < nodes.size(); i++) {
		auto &node = nodes[i];
		if (node.inputs.size() > Program::MAX_TERMS) {
			return false;
		}
		Mix(hash, static_cast<uint8_t>(node.kind));
		Mix(hash, node.slot);
		Mix(hash, static_cast<uint64_t>(node.comparison));
		Mix(hash, node.inputs.size());
		for (auto id : node.inputs) {
			if (id.index >= i) {
				return false;
			}
			used[id.index] = true;
			Mix(hash, id.index);
		}
		if (node.kind != SuboperatorType::COMPARE && node.comparison != ExpressionType::INVALID) {
			return false;
		}
		if (node.kind != SuboperatorType::LOAD_COLUMN && node.kind != SuboperatorType::LOAD_CONSTANT &&
		    node.slot != 0) {
			return false;
		}
		if (i + 1 == nodes.size()) {
			if (node.kind != SuboperatorType::EMIT_SELECTION || node.inputs.size() != 1 ||
			    node.inputs[0].index != i - 1) {
				return false;
			}
			continue;
		}
		if (i + 2 == nodes.size()) {
			if (node.kind != SuboperatorType::CONJUNCTION || comparisons.size() != expected_terms ||
			    node.inputs.size() != expected_terms) {
				return false;
			}
			for (idx_t j = 0; j < expected_terms; j++) {
				if (node.inputs[j].index != comparisons[j].index) {
					return false;
				}
			}
			values.push_back({{i}, LogicalType::BOOLEAN});
			continue;
		}
		switch (node.kind) {
		case SuboperatorType::LOAD_COLUMN:
		case SuboperatorType::LOAD_CONSTANT: {
			auto &count = node.kind == SuboperatorType::LOAD_COLUMN ? region.column_count : region.constant_count;
			if (!node.inputs.empty() || node.slot != count++) {
				return false;
			}
			values.push_back({{i}, LogicalType::INTEGER});
			break;
		}
		case SuboperatorType::COMPARE:
			if (!Supported(node.comparison) || node.inputs.size() != 2 ||
			    values[node.inputs[0].index].type != LogicalType::INTEGER ||
			    values[node.inputs[1].index].type != LogicalType::INTEGER) {
				return false;
			}
			comparisons.push_back({i});
			values.push_back({{i}, LogicalType::BOOLEAN});
			break;
		default:
			return false;
		}
	}
	for (idx_t i = 0; i < values.size(); i++) {
		if (!used[i]) {
			return false;
		}
	}
	return region.column_count > 0;
}
} // namespace

IUId ProgramBuilder::Append(Suboperator node) {
	nodes.push_back(std::move(node));
	return {nodes.size() - 1};
}

std::optional<Program> ProgramBuilder::Finish(idx_t expected_terms) && {
	Program result;
	result.region.nodes = std::move(nodes);
	if (!Verify(result.region, result.values, expected_terms, result.fingerprint)) {
		return std::nullopt;
	}
	return result;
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
		if (a.kind != b.kind || a.comparison != b.comparison || a.slot != b.slot ||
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
