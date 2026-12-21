#include "region_emitter.hpp"

namespace duckdb {
namespace selfevol {
namespace llvm_backend {

bool RegionEmitter::ValidRequest(const Request &r) {
	if (r.small_direct > 1 || (r.small_direct && (!CanChain(r) || r.nodes[0].bytes != 4)) || r.selection > 1 ||
	    (r.selection && r.outputs != 1)) {
		return false;
	}
	if (!r.count || r.count > sizeof(r.nodes) / sizeof(r.nodes[0]) || !r.inputs || r.inputs > Program::MAX_INPUTS ||
	    !r.outputs || r.outputs > Program::MAX_OUTPUTS) {
		return false;
	}
	// CASE is expanded into branches. Bound expansion even for a shared DAG.
	idx_t cost[Program::MAX_TERMS * 3 + 1] = {};
	for (idx_t i = 0; i < r.count; i++) {
		auto &node = r.nodes[i];
		if (node.double_compare && (node.double_compare != 1 || node.kind != Kind::COMPARE)) {
			return false;
		}
		if (!node.bytes && node.kind != Kind::LOAD_COLUMN && node.kind != Kind::LOAD_CONSTANT &&
		    node.kind != Kind::DECOMPRESS_TEXT && node.kind != Kind::CASE_WHEN) {
			return false;
		}
		if (node.bytes && node.bytes != 1 && node.bytes != 2 && node.bytes != 4 && node.bytes != 8 &&
		    node.bytes != 16) {
			return false;
		}
		if (node.label && (node.label != 1 || r.selection || node.bytes != 16 ||
		                   (node.kind != Kind::LOAD_CONSTANT && node.kind != Kind::CASE_WHEN))) {
			return false;
		}
		if (node.bytes == 16 && !node.label && node.kind != Kind::BIGINT_TO_HUGEINT && node.kind != Kind::CASE_WHEN &&
		    node.kind != Kind::LOAD_COLUMN && node.kind != Kind::LOAD_CONSTANT) {
			return false;
		}
		cost[i] = 1;
		idx_t arity = 0;
		switch (node.kind) {
		case Kind::LOAD_COLUMN:
		case Kind::LOAD_CONSTANT:
			if (node.args[0] >= r.inputs) {
				return false;
			}
			break;
		case Kind::COMPRESS_TEXT:
		case Kind::DECOMPRESS_TEXT:
			if (r.selection || node.args[0] >= i) {
				return false;
			}
			if (node.kind == Kind::COMPRESS_TEXT
			        ? (r.nodes[node.args[0]].bytes || (node.bytes != 4 && node.bytes != 8))
			        : (node.bytes || (r.nodes[node.args[0]].bytes != 4 && r.nodes[node.args[0]].bytes != 8))) {
				return false;
			}
			arity = 1;
			break;
		case Kind::COMPRESS_INTEGER:
		case Kind::DECOMPRESS_INTEGER:
			if (r.selection || node.args[0] >= i || node.args[1] >= i || r.nodes[node.args[1]].bytes != 8 ||
			    (node.kind == Kind::COMPRESS_INTEGER
			         ? (r.nodes[node.args[0]].bytes != 8 || (node.bytes != 1 && node.bytes != 2))
			         : (node.bytes != 8 || (r.nodes[node.args[0]].bytes != 1 && r.nodes[node.args[0]].bytes != 2)))) {
				return false;
			}
			arity = 2;
			break;
		case Kind::SCALE_DECIMAL:
			if (!node.width || node.width > 18 || node.args[2] > 2 || (node.args[2] != 1 && !node.args[1]) ||
			    node.args[1] > (node.args[2] == 2 ? 18 : node.width)) {
				return false;
			}
			arity = 1;
			break;
		case Kind::BOOLEAN_NOT:
		case Kind::FLOAT_TO_DOUBLE:
		case Kind::BIGINT_TO_HUGEINT:
		case Kind::HUGEINT_TO_BIGINT:
		case Kind::SIGNED_CAST:
		case Kind::TIMESTAMP_TO_DATE:
		case Kind::CHECKED_INT32_CAST:
		case Kind::WIDEN_DECIMAL:
		case Kind::INTEGER_TO_BIGINT:
		case Kind::BIGINT_TO_DOUBLE:
		case Kind::IS_NULL:
		case Kind::IS_NOT_NULL:
		case Kind::TEXT_BYTES:
		case Kind::INTEGER_SIGN:
		case Kind::DATE_YEAR:
		case Kind::DATE_MONTH:
		case Kind::DATE_DAY:
		case Kind::DAY_OF_WEEK:
		case Kind::DATE_TRUNC_MONTH:
		case Kind::DATE_TRUNC_QUARTER:
			arity = 1;
			break;
		case Kind::CASE_WHEN:
			arity = 3;
			break;
		case Kind::COMPARE:
			if (!Predicate(node.op)) {
				return false;
			}
			arity = 2;
			break;
		case Kind::CONJUNCTION:
			if (node.op != ExpressionType::CONJUNCTION_AND && node.op != ExpressionType::CONJUNCTION_OR) {
				return false;
			}
			arity = 2;
			break;
		case Kind::ADD_DECIMAL:
		case Kind::SUBTRACT_DECIMAL:
		case Kind::MULTIPLY_DECIMAL:
			if (!node.width || node.width > 18) {
				return false;
			}
			arity = 2;
			break;
		case Kind::TEXT_CONTAINS:
		case Kind::TEXT_EQUAL:
		case Kind::TEXT_PREFIX:
		case Kind::ADD_SIGNED:
		case Kind::SUBTRACT_SIGNED:
		case Kind::MULTIPLY_SIGNED:
		case Kind::DATE_DIFFERENCE:
		case Kind::MULTIPLY_DOUBLE:
		case Kind::ADD_DOUBLE:
		case Kind::SUBTRACT_DOUBLE:
		case Kind::DIVIDE_DOUBLE:
			arity = 2;
			break;
		default:
			return false;
		}
		for (idx_t j = 0; j < arity; j++) {
			if (node.args[j] >= i) {
				return false;
			}
			auto want_label = node.label && node.kind == Kind::CASE_WHEN && j > 0;
			if (bool(r.nodes[node.args[j]].label) != want_label) {
				return false;
			}
			cost[i] += cost[node.args[j]];
		}
		if ((node.kind == Kind::TEXT_CONTAINS || (node.kind == Kind::COMPARE && !r.nodes[node.args[0]].bytes)) &&
		    ((!r.selection && node.kind != Kind::TEXT_CONTAINS) || r.nodes[node.args[0]].kind != Kind::LOAD_COLUMN ||
		     r.nodes[node.args[1]].kind != Kind::LOAD_CONSTANT)) {
			return false;
		}
		if (cost[i] > 256) {
			return false;
		}
	}
	idx_t total = 0;
	for (idx_t i = 0; i < r.outputs; i++) {
		if (r.roots[i] >= r.count) {
			return false;
		}
		total += cost[r.roots[i]];
	}
	return total <= 256;
}

bool RegionEmitter::CheckedComparison(const Request &r) {
	if (r.selection || r.outputs != 1 || r.nodes[r.roots[0]].kind != Kind::COMPARE) {
		return false;
	}
	bool product = false;
	for (idx_t i = 0; i < r.count; i++) {
		auto &node = r.nodes[i];
		switch (node.kind) {
		case Kind::LOAD_COLUMN:
		case Kind::LOAD_CONSTANT:
			if (node.bytes != 8 && node.bytes != 16) {
				return false;
			}
			break;
		case Kind::BIGINT_TO_HUGEINT:
		case Kind::HUGEINT_TO_BIGINT:
		case Kind::COMPARE:
			break;
		case Kind::MULTIPLY_SIGNED:
			product = true;
			break;
		default:
			return false;
		}
	}
	return product;
}

bool RegionEmitter::Direct(const Request &r) {
	for (idx_t i = 0; i < r.count; i++) {
		if (!r.nodes[i].bytes ||
		    (r.nodes[i].bytes == 16 && !r.nodes[i].label && r.nodes[i].kind != Kind::BIGINT_TO_HUGEINT)) {
			return false;
		}
		switch (r.nodes[i].kind) {
		case Kind::COMPRESS_INTEGER:
		case Kind::DECOMPRESS_INTEGER:
		case Kind::COMPRESS_TEXT:
		case Kind::DECOMPRESS_TEXT:
		case Kind::TEXT_CONTAINS:
		case Kind::TEXT_EQUAL:
		case Kind::TEXT_PREFIX:
		case Kind::ADD_SIGNED:
		case Kind::SUBTRACT_SIGNED:
		case Kind::MULTIPLY_SIGNED:
		case Kind::SCALE_DECIMAL:
		case Kind::HUGEINT_TO_BIGINT:
		case Kind::SIGNED_CAST:
		case Kind::CHECKED_INT32_CAST:
		case Kind::DIVIDE_DOUBLE:
		case Kind::ADD_DECIMAL:
		case Kind::SUBTRACT_DECIMAL:
		case Kind::MULTIPLY_DECIMAL:
		case Kind::TEXT_BYTES:
		case Kind::INTEGER_SIGN:
		case Kind::DATE_YEAR:
		case Kind::DATE_MONTH:
		case Kind::DATE_DAY:
		case Kind::DAY_OF_WEEK:
		case Kind::DATE_TRUNC_MONTH:
		case Kind::DATE_TRUNC_QUARTER:
			return false;
		default:
			break;
		}
	}
	return true;
}

bool RegionEmitter::Narrow(const Request &r) {
	for (idx_t i = 0; i < r.outputs; i++) {
		auto &root = r.nodes[r.roots[i]];
		if ((root.kind != Kind::CHECKED_INT32_CAST && root.kind != Kind::HUGEINT_TO_BIGINT) ||
		    r.nodes[root.args[0]].kind != Kind::LOAD_COLUMN ||
		    r.nodes[root.args[0]].bytes != (root.kind == Kind::HUGEINT_TO_BIGINT ? 16 : 8)) {
			return false;
		}
	}
	return true;
}

bool RegionEmitter::CanChain(const Request &r) {
	return r.selection && r.count == 3 && r.inputs == 2 && r.roots[0] == 2 && r.nodes[0].kind == Kind::LOAD_COLUMN &&
	       r.nodes[1].kind == Kind::LOAD_COLUMN && r.nodes[0].args[0] == 0 && r.nodes[1].args[0] == 1 &&
	       r.nodes[2].kind == Kind::COMPARE && r.nodes[2].args[0] == 0 && r.nodes[2].args[1] == 1 &&
	       (r.nodes[0].bytes == 4 || r.nodes[0].bytes == 8) && r.nodes[1].bytes == r.nodes[0].bytes;
}

bool RegionEmitter::Residual(const Request &r) {
	if (r.selection || r.outputs != 1) {
		return false;
	}
	auto kind = r.nodes[r.roots[0]].kind;
	return kind == Kind::COMPARE || kind == Kind::CONJUNCTION;
}

bool RegionEmitter::StringCase(const Request &r) {
	return !r.selection && r.outputs == 1 && r.nodes[r.roots[0]].kind == Kind::TEXT_EQUAL;
}

bool RegionEmitter::CanPack(const Request &r) {
#if defined(__x86_64__) || defined(_M_X64)
	for (idx_t i = 0; i < r.count; i++) {
		auto &x = r.nodes[i];
		if (x.kind == Kind::LOAD_COLUMN || x.kind == Kind::LOAD_CONSTANT) {
			if (x.bytes != 4 && x.bytes != 8) {
				return false;
			}
		} else if (x.kind == Kind::COMPARE) {
			auto &a = r.nodes[x.args[0]], &c = r.nodes[x.args[1]];
			if (a.kind != Kind::LOAD_COLUMN || c.kind != Kind::LOAD_CONSTANT || a.bytes != c.bytes ||
			    (x.double_compare && a.bytes != 8)) {
				return false;
			}
		} else if (x.kind == Kind::CONJUNCTION) {
			for (idx_t j = 0; j < 2; j++) {
				auto k = r.nodes[x.args[j]].kind;
				if (k != Kind::COMPARE && k != Kind::CONJUNCTION) {
					return false;
				}
			}
		} else {
			return false;
		}
	}
	auto root = r.nodes[r.roots[0]].kind;
	return root == Kind::COMPARE || root == Kind::CONJUNCTION;
#else
	return false;
#endif
}

} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
