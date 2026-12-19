#pragma once
#include "duckdb/common/common.hpp"
#include <functional>
#include <optional>

namespace duckdb {
struct JoinCondition;
struct BoundOrderByNode;
class ClientContext;
class DataChunk;
class Vector;
class Expression;
struct ExpressionFilterState;
struct SelectionVector;
namespace selfevol {

//! Immutable plan-owned lease. Empty result permits one native evaluation.
class FilterKernel {
public:
	virtual ~FilterKernel() = default;
	virtual idx_t Id() const = 0;
	virtual const char *Implementation() const = 0;
	virtual std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output) const = 0;
	virtual std::optional<idx_t> TryChain(const Vector &, const Vector &, const SelectionVector &, idx_t, idx_t, idx_t,
	                                      SelectionVector &) const {
		return std::nullopt;
	}
	//! When only cardinality survives a constant projection, skip the selection vector.
	virtual std::optional<idx_t> TryCount(const DataChunk &, std::optional<idx_t> = {}) const {
		return std::nullopt;
	}
	//! Optional observation of the native boundary comparison after a declined batch.
	virtual void RecordBoundary(idx_t, idx_t, uint64_t) const {
	}
	//! On success output contains original column indices, in selection order.
	virtual std::optional<idx_t> TryScan(const Vector &, const SelectionVector &, idx_t, SelectionVector &) const {
		return std::nullopt;
	}
};

//! Temporary opt-in bridge for the ordinary planner. No LLVM dependency.
class FilterExperiment {
public:
	using Binder = std::function<unique_ptr<FilterKernel>(const Expression &)>;
	using Capture = std::function<Binder()>;
	DUCKDB_API static void Enable(ClientContext &context, Capture capture, bool scan_only = false);
	DUCKDB_API static void EnableBoundary(ClientContext &context, Capture capture);
	DUCKDB_API static unique_ptr<Expression> ChainPredicate(const vector<JoinCondition> &conditions);
	static Binder BoundaryBinder(ClientContext &context);
	DUCKDB_API static unique_ptr<Expression> BoundaryPredicate(const vector<BoundOrderByNode> &orders,
	                                                           optional_ptr<const DataChunk> bound = nullptr);
	static void BindScan(ClientContext &context, const Expression &expression, ExpressionFilterState &state);
	DUCKDB_API static void Disable(ClientContext &context);
	static unique_ptr<FilterKernel> Bind(ClientContext &context, const Expression &expression);
};
} // namespace selfevol
} // namespace duckdb
