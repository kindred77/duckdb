#pragma once

#include "duckdb/common/enums/order_preservation_type.hpp"
#include "duckdb/planner/logical_tokens.hpp"

namespace duckdb {
class PhysicalOperator;
class PhysicalPlanGenerator;
class ClientContext;
enum class CopyFunctionExecutionMode;

struct WriteSource {
	OrderPreservationType order;
	bool preserve;
	bool batch;
	bool parallel;
	static WriteSource Bind(ClientContext &context, OrderPreservationType order, bool supports_batch);
	static WriteSource Inspect(ClientContext &context, PhysicalOperator &input);
	void Verify(PhysicalOperator &input) const;
};

enum class InsertMode : uint8_t { SERIAL, PARALLEL, BATCH };

struct DuckWritePlan {
	static InsertMode Insert(const WriteSource &source, const LogicalInsert &op);
	static InsertMode CreateAs(const WriteSource &source);
	static bool NeedsInput(ClientContext &context, const LogicalCreateTable &op);
	static PhysicalOperator &BuildInsert(PhysicalPlanGenerator &planner, LogicalInsert &op, PhysicalOperator &input,
	                                     InsertMode mode);
	static PhysicalOperator &BuildCreateAs(PhysicalPlanGenerator &planner, LogicalCreateTable &op,
	                                       PhysicalOperator &input, InsertMode mode);
	static PhysicalOperator &BuildCreate(PhysicalPlanGenerator &planner, LogicalCreateTable &op);
};

struct DuckMergePlan {
	bool parallel;
	bool serialize;
	bool parallel_insert;
	static DuckMergePlan Bind(const LogicalMergeInto &op);
	PhysicalOperator &Build(ClientContext &context, PhysicalPlanGenerator &planner, LogicalMergeInto &op,
	                        PhysicalOperator &plan) const;
};

CopyFunctionExecutionMode BindCopyMode(const LogicalCopyToFile &op, const WriteSource &source);
PhysicalOperator &BuildCopyToFile(ClientContext &context, PhysicalPlanGenerator &generator, LogicalCopyToFile &op,
                                  PhysicalOperator &plan, CopyFunctionExecutionMode mode);
} // namespace duckdb
