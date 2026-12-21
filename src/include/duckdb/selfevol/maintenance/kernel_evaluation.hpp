#pragma once
#include "duckdb/selfevol/catalog/kernel_catalog.hpp"
namespace duckdb {
namespace selfevol {
class SetCostModel;
struct ObservedProjection;
struct ProjectionWindow;
const ObservedProjection *SelectHotProjection(const ProjectionWindow &window);
//! Rank only graphs covered by the synthetic validation corpus.
const HotFilter *SelectHotFilter(const WorkloadProfile &profile, MaintenanceReport &report);
shared_ptr<BigIntAggregateKernel> EvaluateSummary(bool text, MaintenanceReport &report,
                                                  const shared_ptr<JitPageBudget> &pages);
shared_ptr<const ProjectionKernel> EvaluateProjection(ClientContext &context, const HotFilter &hot,
                                                      MaintenanceReport &report,
                                                      const shared_ptr<JitPageBudget> &pages);
unique_ptr<CompiledFilter> EvaluateFilter(ClientContext &context, const HotFilter &hot, MaintenanceReport &report,
                                          const shared_ptr<JitPageBudget> &pages, unique_ptr<SetCostModel> &model);
} // namespace selfevol
} // namespace duckdb
