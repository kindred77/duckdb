#pragma once

#include "duckdb/common/reference_map.hpp"
#include "duckdb/optimizer/cbo/engine/search_engine.hpp"

namespace duckdb {
namespace cbo {
struct SelectedLayout {
	shared_ptr<const CostContext> owner;
	vector<idx_t> positions;
};

struct SelectedLayouts {
	reference_map_t<const CostContext, unique_ptr<SelectedLayout>> values;
	void Clear() {
		values.clear();
	}
};
} // namespace cbo
} // namespace duckdb
