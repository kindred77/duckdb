#pragma once
#include "duckdb/selfevol/compiler/compiled_filter.hpp"
#include "duckdb/selfevol/discovery/native_hotspots.hpp"
#include "duckdb/selfevol/catalog/publication.hpp"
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
bool EvaluateCandidate(ClientContext &context, MaintenanceSource source, idx_t epoch, const DirectProbeReplay &probe,
                       const shared_ptr<JitPageBudget> &pages, KernelArtifact &artifact, MaintenanceReport &report);
} // namespace selfevol
} // namespace duckdb
