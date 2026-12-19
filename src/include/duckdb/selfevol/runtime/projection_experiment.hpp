#pragma once
#include <utility>
#include "duckdb/selfevol/program/program.hpp"

namespace duckdb {
class ClientContext;
class DataChunk;
class Expression;
class PhysicalOperator;
class PhysicalPlanGenerator;
class LogicalProjection;
namespace selfevol {

//! Only computed values cross this boundary. Reference columns remain owned by the host.
class ProjectionKernel {
public:
	virtual ~ProjectionKernel() = default;
	virtual const Program &Graph() const = 0;
	//! A refusal must leave the output untouched.
	virtual bool TryProject(const DataChunk &input, const vector<idx_t> &slots, Vector &result) const = 0;
};

struct ProjectionBinding {
	shared_ptr<const ProjectionKernel> kernel;
	vector<idx_t> slots;
	idx_t output = 0;
	bool month = false;
	vector<std::pair<idx_t, idx_t>> references;
	bool TryExecute(const DataChunk &input, DataChunk &result) const;
};

enum class FusionMode : uint8_t { OFF, SPLIT, FUSED };

class ProjectionExperiment {
public:
	DUCKDB_API static void EnableFusion(ClientContext &context, FusionMode mode);
	static optional_ptr<PhysicalOperator> TryFuse(ClientContext &context, PhysicalPlanGenerator &generator,
	                                              LogicalProjection &op, PhysicalOperator &child);
	static FusionMode Fusion(ClientContext &context);
	DUCKDB_API static Program Product();
	DUCKDB_API static Program Month();
	DUCKDB_API static void Enable(ClientContext &context, shared_ptr<const ProjectionKernel> code);
	DUCKDB_API static void Disable(ClientContext &context);
	DUCKDB_API static unique_ptr<Expression> ReferenceExpression(ClientContext &context, const Program &graph);
	DUCKDB_API static unique_ptr<ProjectionBinding> Describe(ClientContext &context,
	                                                         const vector<unique_ptr<Expression>> &expressions);
	static unique_ptr<ProjectionBinding> Bind(ClientContext &context,
	                                          const vector<unique_ptr<Expression>> &expressions);
};
} // namespace selfevol
} // namespace duckdb
