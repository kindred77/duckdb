#pragma once

#include "duckdb/common/optional_idx.hpp"
#include "duckdb/planner/column_binding.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {
class ClientContext;
class LogicalOperator;

//! Planning identity and source metadata only; no execution state or borrowed owners.
class NativeFrozenPlanScope {
public:
	NativeFrozenPlanScope(ClientContext &context, const LogicalOperator &logical);
	void ValidateContext(ClientContext &context) const;
	void Validate(ClientContext &context, const LogicalOperator &logical) const;

private:
	struct CatalogStamp {
		TableIndex table;
		idx_t catalog_oid;
		idx_t table_oid;
		optional_idx version;
	};
	static vector<CatalogStamp> Catalogs(ClientContext &context, const LogicalOperator &logical);

	idx_t context_id;
	idx_t statement_epoch;
	idx_t transaction_id;
	idx_t query_id;
	idx_t threads;
	idx_t memory_limit;
	bool preserve_order;
	string default_collation;
	vector<CatalogStamp> catalogs;
};
} // namespace duckdb
