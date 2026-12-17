#pragma once
#include "duckdb/selfevol/catalog/kernel_catalog.hpp"
namespace duckdb {
namespace selfevol {
//! Only the reviewed six-column rule has a validation corpus.
unique_ptr<Expression> EvaluationPredicate(ClientContext &context);
unique_ptr<CompiledFilter> EvaluateFilter(ClientContext &context, const HotFilter &hot, MaintenanceReport &report);
} // namespace selfevol
} // namespace duckdb
