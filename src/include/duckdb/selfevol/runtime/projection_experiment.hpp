#pragma once
#include <utility>
#include "duckdb/selfevol/kernel/projection.hpp"
#include "duckdb/selfevol/program/program.hpp"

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

enum class ProjectionKind : uint8_t {
	PRODUCT = 1,
	MONTH,
	WIDEN,
	DATE_DIFFERENCE,
	REGION,
	QUARTER,
	DAY_OF_WEEK,
	PACKED_BANDS,
	WIDE_PRODUCT,
	DOUBLE_BANDS,
	DATE_BANDS,
	TEXT_EQUAL,
	PAIRED_BANDS
};

struct ProjectionBinding {
	shared_ptr<const ProjectionKernel> kernel;
	vector<idx_t> slots;
	idx_t output = 0;
	optional_idx masked_payload;
	vector<idx_t> native_outputs;
	vector<idx_t> outputs;
	vector<Value> constants;
	std::optional<Program> region;
	ProjectionKind kind = ProjectionKind::PRODUCT;
	DUCKDB_API Program Graph() const;
	vector<std::pair<idx_t, idx_t>> references;
	vector<std::pair<idx_t, Value>> literal_outputs;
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
	DUCKDB_API static Program Product();
	DUCKDB_API static Program Month();
	DUCKDB_API static Program Quarter();
	DUCKDB_API static Program DayOfWeek();
	DUCKDB_API static Program PackedBands(LogicalTypeId input_type = LogicalTypeId::BIGINT, idx_t count = 4);
	DUCKDB_API static Program WideProduct();
	DUCKDB_API static Program TextEqual();
	DUCKDB_API static Program PairedBands();
	DUCKDB_API static vector<unique_ptr<Expression>> ReferenceBands();
	DUCKDB_API static ProjectionKind Classify(const Program &graph);
	DUCKDB_API static Program Widen();
	DUCKDB_API static Program DateDifference();
	DUCKDB_API static void Enable(ClientContext &context, shared_ptr<const ProjectionKernel> code);
	DUCKDB_API static void Disable(ClientContext &context);
	DUCKDB_API static unique_ptr<Expression> ReferenceExpression(ClientContext &context, const Program &graph);
	DUCKDB_API static unique_ptr<ProjectionBinding> Describe(ClientContext &context,
	                                                         const vector<unique_ptr<Expression>> &expressions);
	static unique_ptr<ProjectionBinding> BindCounts(ClientContext &context,
	                                                const vector<unique_ptr<Expression>> &aggregates);
	static unique_ptr<ProjectionBinding> BindResidual(ClientContext &context, const Expression &predicate,
	                                                  vector<idx_t> &widen);
	static unique_ptr<ProjectionBinding> Bind(ClientContext &context,
	                                          const vector<unique_ptr<Expression>> &expressions);
};
} // namespace selfevol
} // namespace duckdb
