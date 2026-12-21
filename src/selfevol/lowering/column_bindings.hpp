#pragma once

#include "duckdb/selfevol/program/program.hpp"

namespace duckdb {
namespace selfevol {

//! Repeated references to one physical column share an IU only for identical logical types.
class ColumnBindings {
public:
	std::optional<IUId> Bind(ProgramBuilder &builder, vector<idx_t> &slots, idx_t column, const LogicalType &type,
	                         bool allow_new = true) {
		D_ASSERT(slots.size() == entries.size());
		for (idx_t i = 0; i < slots.size(); i++) {
			if (slots[i] == column) {
				if (entries[i].type != type) {
					return std::nullopt;
				}
				return entries[i].id;
			}
		}
		if (!allow_new) {
			return std::nullopt;
		}
		Suboperator op {SuboperatorType::LOAD_COLUMN, {}, slots.size(), ExpressionType::INVALID, type.id()};
		if (type.id() == LogicalTypeId::DECIMAL) {
			op.width = DecimalType::GetWidth(type);
			op.scale = DecimalType::GetScale(type);
		}
		auto id = builder.Append(std::move(op));
		entries.push_back({id, type});
		slots.push_back(column);
		return id;
	}

	LogicalTypeId Type(idx_t index) const {
		return entries[index].type.id();
	}

private:
	vector<IU> entries;
};

} // namespace selfevol
} // namespace duckdb
