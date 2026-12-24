#pragma once

#include "duckdb/optimizer/cbo/engine/search_engine.hpp"
#include "duckdb/optimizer/cbo/search/search_scheduler.hpp"
#include "duckdb/optimizer/cbo/operators/native_operator_view.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics.hpp"

#include <cmath>
#include <limits>

namespace duckdb {

struct NativeCandidateWork {
	SearchBudget &budget;
	bool mandatory;

	optional<GroupExpressionId> NextMember(const Memo &memo, GroupId group, idx_t &position) {
		auto member = memo.NextLogicalGroupExpression(group, position, budget,
		                                              mandatory ? nullopt : optional<SearchWork>(SearchWork::GENERATE));
		if (!member && !mandatory && budget.IsExhausted()) {
			throw NativeCandidateBudgetExhausted();
		}
		return member;
	}

	void Step() {
		if (mandatory) {
			budget.RecordMandatoryWork();
		} else if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			throw NativeCandidateBudgetExhausted();
		}
	}
};

inline double NativeCandidateAdd(double left, double right) {
	return MinValue(std::numeric_limits<double>::max(), left + right);
}

inline double EstimateProjectionExpressionWork(const CostBatchWork &input, double expressions,
                                               double vector_expressions) {
	return NativeCandidateAdd((expressions - vector_expressions) * input.rows, vector_expressions * input.chunks);
}

inline idx_t NativeCandidateEstimatedRows(double rows) {
	if (!std::isfinite(rows) || rows < 0) {
		throw InternalException("Invalid selected native row estimate");
	}
	const auto maximum = std::numeric_limits<idx_t>::max();
	return rows >= double(maximum) ? maximum : idx_t(std::ceil(rows));
}

namespace cbo {

class FamilyParameters;
struct CostMetadata;
struct SelectedLayouts;
struct SourceStatistics;

struct RequestCostInputs {
	ClientContext &context;
	const Memo &memo;
	NativeStatisticsProvider &statistics;
	SourceStatistics &sources;
	GroupExpressionId expression;
	CostMetadata &metadata;
	const NativeScalarProperties &scalar;
	const RequiredProperties &required;
	const SearchEnvironment &environment;
	NativeCandidateWork &work;
	std::function<void()> validate;
	const PhysicalOperator &definition;
	const MemoSlotMapping &outputs;
	const optional<MemoSlotMapping> &last_input;
	const shared_ptr<const NativeStatisticsSnapshot> &representative_input;
};

class RequestCostTask {
public:
	virtual ~RequestCostTask() = default;
	virtual bool Derive(const RequestCostInputs &inputs, const MemoSlotMapping &outputs,
	                    DerivedProperties &properties) {
		return true;
	}
	virtual bool RequireInputs(const RequestCostInputs &, vector<RequiredProperties> &) {
		return true;
	}
	virtual bool RequestsPartitions() const {
		return false;
	}
	virtual bool NeedsColumns() const {
		return false;
	}
	virtual shared_ptr<const CostProgram> Bind() const {
		return nullptr;
	}
	virtual bool Quote(const RequestCostInputs &inputs, CostInput &cost,
	                   shared_ptr<const FamilyParameters> &parameters) = 0;
};

//! Borrowed during one call. A suspended task retains only its own progress.
struct SelectedCostInputs {
	ClientContext &context;
	const LogicalOperator &logical;
	NativeCandidateWork &work;
	const Memo &memo;
	const CostContext &owner;
	SourceStatistics &sources;
	CostMetadata &metadata;
	FinalizedCandidate &selection;
	const shared_ptr<const FamilyParameters> &initial;
	SelectedLayouts &layouts;
	const SearchEnvironment &environment;
	std::function<NativeStatisticsColumns(idx_t, Memo::SlotMappingProgress &)> columns;
	shared_ptr<const FamilyParameters> &parameters;
	std::function<PhysicalOperatorId(const CostContext &)> family;
	std::function<RelationStats(idx_t, Memo::SlotMappingProgress &)> relation;
	std::function<void()> validate;
};

class CostPreparationTask {
public:
	virtual ~CostPreparationTask() = default;
	virtual bool Apply(const SelectedCostInputs &inputs, CostInput &cost) = 0;
};

//! Immutable work description shared by all choices of children for a request.
class CostProgram {
public:
	virtual ~CostProgram() = default;
	virtual bool DerivesStatistics() const {
		return false;
	}
	virtual double ExpressionWork(const CostInput &cost) const = 0;
	virtual unique_ptr<RequestCostTask> StartRequest() const {
		return nullptr;
	}
	virtual unique_ptr<CostPreparationTask> Start() const {
		return nullptr;
	}
};

} // namespace cbo
} // namespace duckdb
