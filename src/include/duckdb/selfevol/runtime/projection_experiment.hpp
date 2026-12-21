#pragma once
#include <utility>
#include "duckdb/selfevol/kernel/projection.hpp"
#include "duckdb/selfevol/program/projection_program.hpp"

namespace duckdb {
class ClientContext;
class DataChunk;
struct SelectionVector;
class Expression;
class PhysicalOperator;
class PhysicalFilter;
class PhysicalColumnDataScan;
class PhysicalPlanGenerator;
class LogicalProjection;
namespace selfevol {

struct ProjectionBinding : ProjectionPlan {
	ProjectionBinding(ProjectionPlan plan, shared_ptr<const ProjectionKernel> code)
	    : ProjectionPlan(std::move(plan)), kernel(std::move(code)) {
	}
	shared_ptr<const ProjectionKernel> kernel;
	bool TryExecute(const DataChunk &input, DataChunk &result) const;
};

enum class FusionMode : uint8_t { OFF, SPLIT, FUSED, SCAN_COUNT };

class ProjectionExperiment {
public:
	static bool Active(ClientContext &context);
	DUCKDB_API static vector<unique_ptr<Expression>> Singleton(const PhysicalColumnDataScan &scan);
	DUCKDB_API static void EnableFusion(ClientContext &context, FusionMode mode);
	static optional_ptr<PhysicalOperator> TryFuse(ClientContext &context, PhysicalPlanGenerator &generator,
	                                              LogicalProjection &op, PhysicalOperator &child);
	static FusionMode Fusion(ClientContext &context);
	static optional_ptr<PhysicalFilter> ScanCount(ClientContext &context, PhysicalOperator &plan,
	                                              const vector<unique_ptr<Expression>> &aggregates);
	static optional_ptr<PhysicalOperator> TryFuseReduction(ClientContext &context, PhysicalPlanGenerator &generator,
	                                                       PhysicalOperator &plan,
	                                                       const vector<unique_ptr<Expression>> &aggregates);
	DUCKDB_API static void Enable(ClientContext &context, shared_ptr<const ProjectionKernel> code);
	DUCKDB_API static void Disable(ClientContext &context);
	static unique_ptr<ProjectionBinding> BindCounts(ClientContext &context,
	                                                const vector<unique_ptr<Expression>> &aggregates);
	static unique_ptr<ProjectionBinding> BindResidual(ClientContext &context, const Expression &predicate,
	                                                  vector<idx_t> &widen);
	static unique_ptr<ProjectionBinding> Bind(ClientContext &context,
	                                          const vector<unique_ptr<Expression>> &expressions);
};
} // namespace selfevol
} // namespace duckdb
