#pragma once
#include "duckdb/selfevol/catalog/kernel_catalog.hpp"
namespace duckdb {
namespace selfevol {
//! Rank only graphs covered by the synthetic validation corpus.
const HotFilter *SelectHotFilter(const WorkloadProfile &profile, MaintenanceReport &report);
shared_ptr<const ProjectionKernel> EvaluateProjection(ClientContext &context, const HotFilter &hot,
                                                      MaintenanceReport &report);
unique_ptr<CompiledFilter> EvaluateFilter(ClientContext &context, const HotFilter &hot, MaintenanceReport &report);
} // namespace selfevol
} // namespace duckdb
