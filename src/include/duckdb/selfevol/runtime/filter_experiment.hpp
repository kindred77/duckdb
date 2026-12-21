#pragma once
#include "duckdb/common/common.hpp"
#include "duckdb/common/array_ptr.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include <array>
#include <functional>
#include <optional>

namespace duckdb {
struct JoinCondition;
struct ht_entry_t;
struct BoundOrderByNode;
class ClientContext;
class DataChunk;
class PhysicalOperator;
class Vector;
class Expression;
class ExpressionExecutor;
struct ExpressionFilterState;
struct SelectionVector;
namespace selfevol {

//! Finalized native directory, valid only during a synchronous probe.
struct JoinDirectory {
	array_ptr<const ht_entry_t> entries;
	idx_t shift;
	idx_t key_offset;
	optional_ptr<const Vector> number = nullptr;
	idx_t number_offset = 0;
};
//! Immutable plan-owned lease. Empty result permits one native evaluation.
class FilterKernel {
public:
	virtual ~FilterKernel() = default;
	virtual idx_t Id() const = 0;
	virtual const char *Implementation() const = 0;
	virtual std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output) const = 0;
	virtual bool ProbeIntegerHeads() const {
		return false;
	}
	virtual bool ExpandDirectDomain() const {
		return true;
	}
	//! With a mapping, domain is the verified prefix length with directory[i] == i + 1. With flags it is the bitmap
	//! domain.
	virtual std::optional<idx_t> TryDirect(const Vector &, array_ptr<const uint64_t>, int32_t, Vector &,
	                                       SelectionVector &, optional_ptr<SelectionVector>,
	                                       std::optional<array_ptr<bool>> flags = std::nullopt,
	                                       idx_t domain = 0) const {
		return std::nullopt;
	}
	virtual std::optional<idx_t> TryHeads(const Vector &, const Vector &, const JoinDirectory &, Vector &,
	                                      SelectionVector &) const {
		return std::nullopt;
	}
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

//! Bounded local measurements for a positive SMALLINT membership count.
class CountDispatch {
public:
	DUCKDB_API explicit CountDispatch(const Expression &predicate);
	DUCKDB_API idx_t Execute(DataChunk &input, ExpressionExecutor &native, SelectionVector &scratch,
	                         const FilterKernel &kernel);
	std::array<idx_t, 3> calls {};
	idx_t samples = 0;

private:
	struct Cost {
		std::array<uint64_t, 3> nanos {};
		idx_t visits = 0;
		idx_t best = 0;
	};
	// Flat, small/large dictionary and constant, each split by nullability, length and selectivity.
	std::array<Cost, 32> costs {};
	idx_t column = 0;
	vector<int32_t> keys;
	idx_t rows = 0, hits = 0;
};
//! Temporary opt-in bridge for the ordinary planner. No LLVM dependency.
struct FilterWork;
struct FilterChoice {
	idx_t version;
	idx_t abi;
	double relative_cost;
	double setup_work;
	DUCKDB_API std::optional<double> Price(double native_work, double rows, bool unknown) const;
};

class FilterExperiment {
public:
	using ScanSampler = std::function<shared_ptr<FilterWork>(const Expression &)>;
	DUCKDB_API static void ObserveScans(ClientContext &context, ScanSampler sample, bool dictionary = false);
	using Binder = std::function<unique_ptr<FilterKernel>(const Expression &)>;
	using Capture = std::function<Binder()>;
	using Offer = std::function<std::optional<FilterChoice>(const Expression &)>;
	using PriceCapture = std::function<std::pair<Offer, Binder>()>;
	DUCKDB_API static void PrepareCBOInputs(ClientContext &context, bool enable, bool normalize = false);
	static bool PruneCBOInputs(ClientContext &context, bool normalize = false);
	DUCKDB_API static void EnableCosting(ClientContext &context, PriceCapture capture);
	static Offer Prices(ClientContext &context);
	static unique_ptr<FilterKernel> BindChosen(ClientContext &context, const Expression &expression,
	                                           const FilterChoice &choice);
	DUCKDB_API static void Enable(ClientContext &context, Capture capture, bool scan_only = false);
	DUCKDB_API static void EnableResidualBatch(ClientContext &context, shared_ptr<std::atomic<idx_t>> rows);
	static shared_ptr<std::atomic<idx_t>> ResidualBatch(ClientContext &context);
	DUCKDB_API static void EnableBoundary(ClientContext &context, Capture capture, bool single_key = false);
	DUCKDB_API static unique_ptr<Expression> ChainPredicate(const vector<JoinCondition> &conditions);
	DUCKDB_API static unique_ptr<Expression> DirectPredicate();
	static Binder BoundaryBinder(ClientContext &context, bool single_key = false,
	                             optional_ptr<const PhysicalOperator> op = nullptr);
	enum class Target : uint8_t { JOIN, PROJECTION, SUMMARY };
	DUCKDB_API static void EnableOperatorPricing(ClientContext &context, Target target, FilterChoice choice);
	DUCKDB_API static void DisableOperatorPricing(ClientContext &context);
	static void PriceOperator(ClientContext &context, const PhysicalOperator &op, std::optional<double> rows);
	static bool Allowed(ClientContext &context, const PhysicalOperator &op, bool required = false);
	DUCKDB_API static unique_ptr<Expression> BoundaryPredicate(const vector<BoundOrderByNode> &orders,
	                                                           optional_ptr<const DataChunk> bound = nullptr);
	static void BindScan(ClientContext &context, const Expression &expression, ExpressionFilterState &state);
	DUCKDB_API static void Disable(ClientContext &context);
	static unique_ptr<FilterKernel> Bind(ClientContext &context, const Expression &expression);
};
} // namespace selfevol
} // namespace duckdb
