#pragma once

#include "duckdb/common/vector_size.hpp"
#include "duckdb/selfevol/program/program.hpp"

namespace duckdb {
namespace selfevol {

enum class KernelOutput : uint8_t { SELECTION, VALUES, DICTIONARY_SUMMARY, RANKED_KEYS, GROUPED_SUM, GROUPED_COUNT };
enum class KernelLayout : uint8_t {
	FLAT_ALL_VALID,
	SMALLINT_FLAT_OR_DICTIONARY,
	FLAT_WITH_VALIDITY,
	BIGINT_FLAT_OR_DICTIONARY,
	DATE_FLAT_DICTIONARY_OR_CONSTANT,
	PRODUCT_FLAT_DICTIONARY_OR_CONSTANT,
	BIGINT_FLAT_DICTIONARY_OR_CONSTANT,
	INTEGER_FLAT_DICTIONARY_OR_CONSTANT,
	DATE_PAIR_FLAT_DICTIONARY_OR_CONSTANT,
	BIGINT_PAIR_FLAT_OR_DICTIONARY,
	VARCHAR_FLAT_DICTIONARY_OR_CONSTANT,
	BIGINT_SMALL_DICTIONARY,
	VARCHAR_SMALL_DICTIONARY,
	WIDE_PRODUCT_FLAT_DICTIONARY_OR_CONSTANT,
	DOUBLE_FLAT_DICTIONARY_OR_CONSTANT,
	BIGINT_RANKED_KEYS,
	BIGINT_GROUPED_SUM,
	VARCHAR_EQUAL,
	MIXED_PACKED_LABELS,
	BIGINT_GROUPED_COUNT,
	SMALLINT_FLAT_DICTIONARY_OR_CONSTANT
};
enum class KernelFallback : uint8_t { NATIVE_BATCH };

//! Logical boundary of a verified region. Does not imply a compiled implementation.
struct KernelContract {
	explicit KernelContract(const Program &graph)
	    : output(graph.IsGroupedCount()        ? KernelOutput::GROUPED_COUNT
	             : graph.IsGroupedReduction()  ? KernelOutput::GROUPED_SUM
	             : graph.IsRankedKeys()        ? KernelOutput::RANKED_KEYS
	             : graph.IsDictionarySummary() ? KernelOutput::DICTIONARY_SUMMARY
	             : graph.EmitsSelection()      ? KernelOutput::SELECTION
	                                           : KernelOutput::VALUES) {
		auto &region = graph.GetRegion();
		for (idx_t i = 0; i < graph.Values().size(); i++) {
			auto &node = region.nodes[i];
			if (node.kind == SuboperatorType::LOAD_COLUMN) {
				columns.emplace_back(graph.Values()[i].type);
			} else if (node.kind == SuboperatorType::LOAD_CONSTANT) {
				constants.emplace_back(graph.Values()[i].type);
			}
		}
		if (output == KernelOutput::VALUES) {
			for (auto id : region.nodes.back().inputs) {
				values.push_back(graph.Values()[id.index].type);
			}
		}
	}

	//! Bind logical column slots to a host schema without recording any physical indices in the graph.
	bool AcceptsInputs(const vector<LogicalType> &host, const vector<idx_t> &slots,
	                   const vector<LogicalType> &parameters) const {
		if (slots.size() != columns.size() || constants != parameters) {
			return false;
		}
		for (idx_t i = 0; i < slots.size(); i++) {
			if (slots[i] >= host.size() || columns[i] != host[slots[i]]) {
				return false;
			}
		}
		return true;
	}

	bool AcceptsSelection(idx_t rows, idx_t capacity) const {
		return output == KernelOutput::SELECTION && rows <= capacity;
	}

	//! Output rows follow input order. The writer must supply validity for every column.
	bool AcceptsValues(const vector<LogicalType> &types, idx_t rows, idx_t capacity) const {
		return output == KernelOutput::VALUES && rows <= capacity && types == values;
	}

	KernelOutput output;
	vector<LogicalType> columns;
	vector<LogicalType> constants;
	vector<LogicalType> values;
};

//! Only published implementations have an ABI. A valid graph alone cannot authorize dispatch.
struct KernelABI {
	static std::optional<KernelABI> PublishedFilter(const Program &graph, bool flat_scan = false) {
		if (flat_scan) {
			if (!graph.IsBigIntThreshold()) {
				return std::nullopt;
			}
			return KernelABI {34, KernelLayout::FLAT_ALL_VALID};
		}
		if (graph.IsDirectProbe()) {
			return KernelABI {41, KernelLayout::FLAT_ALL_VALID};
		}
		if (graph.IsCheckedCastComparison()) {
			return KernelABI {42, KernelLayout::BIGINT_FLAT_OR_DICTIONARY};
		}
		if (graph.IsInt32Conjunction()) {
			return KernelABI {1, KernelLayout::FLAT_ALL_VALID};
		}
		if (graph.IsIndexedComparison()) {
			switch (graph.GetRegion().nodes[0].source_type) {
			case LogicalTypeId::DATE:
				return KernelABI {38, KernelLayout::DATE_FLAT_DICTIONARY_OR_CONSTANT};
			case LogicalTypeId::VARCHAR:
				return KernelABI {39, KernelLayout::VARCHAR_FLAT_DICTIONARY_OR_CONSTANT};
			case LogicalTypeId::SMALLINT:
				return KernelABI {40, KernelLayout::SMALLINT_FLAT_DICTIONARY_OR_CONSTANT};
			default:
				break;
			}
		}
		if (graph.IsVarcharEquality()) {
			return KernelABI {31, KernelLayout::VARCHAR_FLAT_DICTIONARY_OR_CONSTANT};
		}
		if (graph.IsContains()) {
			return KernelABI {20, KernelLayout::VARCHAR_FLAT_DICTIONARY_OR_CONSTANT};
		}
		if (graph.IsDoubleThreshold()) {
			return KernelABI {22, KernelLayout::FLAT_ALL_VALID};
		}
		if (graph.IsDateRange()) {
			return KernelABI {19, KernelLayout::DATE_FLAT_DICTIONARY_OR_CONSTANT};
		}
		if (graph.IsOrderedPair()) {
			return KernelABI {18, KernelLayout::BIGINT_PAIR_FLAT_OR_DICTIONARY};
		}
		if (graph.IsBigIntPredicate()) {
			return KernelABI {8, KernelLayout::BIGINT_FLAT_DICTIONARY_OR_CONSTANT};
		}
		if (graph.IsBigIntSet()) {
			return KernelABI {4, KernelLayout::BIGINT_FLAT_OR_DICTIONARY};
		}
		if (graph.IsSmallIntSet()) {
			return KernelABI {2, KernelLayout::SMALLINT_FLAT_OR_DICTIONARY};
		}
		return std::nullopt;
	}

	bool Matches(const KernelABI &other) const {
		return version == other.version && layout == other.layout && fallback == other.fallback &&
		       max_batch_rows == other.max_batch_rows;
	}

	idx_t version;
	KernelLayout layout;
	KernelFallback fallback = KernelFallback::NATIVE_BATCH;
	idx_t max_batch_rows = STANDARD_VECTOR_SIZE;
};
} // namespace selfevol
} // namespace duckdb
