#pragma once

#include "duckdb/common/optional_idx.hpp"
#include "duckdb/planner/column_binding_map.hpp"

namespace duckdb {

//! Each instance tracks one immutable layout. Duplicate bindings resolve to their first slot.
class BindingPrefixIndex {
public:
	template <class BindAt, class Checkpoint>
	optional_idx Find(idx_t count, ColumnBinding key, BindAt binding_at, const Checkpoint &checkpoint) {
		if (key.table_index == table && key.column_index < ProjectionIndex(dense_count)) {
			return key.column_index.GetIndex();
		}
		auto found = slots.find(key);
		if (found != slots.end()) {
			return found->second;
		}
		while (next < count) {
			checkpoint();
			auto binding = binding_at(next);
			if (!next) {
				table = binding.table_index;
			}
			// A dense leading projection needs no per-column hash entries.
			if (dense_count == next && binding.table_index == table && binding.column_index == ProjectionIndex(next)) {
				dense_count++;
			} else {
				slots.emplace(binding, next);
			}
			auto index = next++;
			if (binding == key) {
				return index;
			}
		}
		return {};
	}

	template <class Checkpoint>
	optional_idx Find(const vector<ColumnBinding> &bindings, ColumnBinding key, const Checkpoint &checkpoint) {
		return Find(
		    bindings.size(), key, [&](idx_t i) { return bindings[i]; }, checkpoint);
	}

private:
	column_binding_map_t<idx_t> slots;
	TableIndex table;
	idx_t dense_count = 0;
	idx_t next = 0;
};

} // namespace duckdb
