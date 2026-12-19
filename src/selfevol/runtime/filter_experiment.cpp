#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/table_filter_state.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include <array>
#include <cstring>

namespace duckdb {
namespace selfevol {
namespace {
constexpr const char *EXPERIMENT_KEY = "selfevol.experimental_filter.v1";
const char EXPERIMENT_TAG = 0;

class FilterExperimentState final : public ClientContextState {
public:
	explicit FilterExperimentState(FilterExperiment::Capture capture_p, bool scan, bool boundary_p = false)
	    : capture(std::move(capture_p)), scan_only(scan), boundary(boundary_p) {
	}
	const void *GetStateTag() const override {
		return &EXPERIMENT_TAG;
	}
	void QueryBegin(ClientContext &) override {
		binder = capture();
	}
	void QueryEnd(ClientContext &, optional_ptr<ErrorData>) override {
		binder = nullptr;
	}
	FilterExperiment::Capture capture;
	FilterExperiment::Binder binder;
	const bool scan_only;
	const bool boundary;
};
} // namespace

void FilterExperiment::Enable(ClientContext &context, Capture capture, bool scan_only) {
	auto &states = context.GetContext().GetRegisteredState();
	auto state =
	    states.GetOrInsert(EXPERIMENT_KEY, make_shared_ptr<FilterExperimentState>(std::move(capture), scan_only));
	if (state->GetStateTag() != &EXPERIMENT_TAG || state->Cast<FilterExperimentState>().boundary) {
		throw InvalidInputException("Filter experiment key already in use");
	}
}

void FilterExperiment::EnableBoundary(ClientContext &context, Capture capture) {
	auto state = context.GetContext().GetRegisteredState().GetOrInsert(
	    EXPERIMENT_KEY, make_shared_ptr<FilterExperimentState>(std::move(capture), false, true));
	if (state->GetStateTag() != &EXPERIMENT_TAG || !state->Cast<FilterExperimentState>().boundary) {
		throw InvalidInputException("Filter experiment key already in use");
	}
}
FilterExperiment::Binder FilterExperiment::BoundaryBinder(ClientContext &context) {
	Binder binder;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &EXPERIMENT_TAG && s.Cast<FilterExperimentState>().boundary &&
		    !Settings::Get<DebugEnableCboSetting>(context)) {
			binder = s.Cast<FilterExperimentState>().binder;
		}
	});
	return binder;
}
unique_ptr<Expression> FilterExperiment::BoundaryPredicate(const vector<BoundOrderByNode> &orders,
                                                           optional_ptr<const DataChunk> bound) {
	if (orders.empty() || orders.size() > 2 || (bound && bound->ColumnCount() != orders.size())) {
		return nullptr;
	}
	unique_ptr<Expression> after;
	for (idx_t k = orders.size(); k > 0; k--) {
		const auto i = k - 1;
		auto &order = orders[i];
		if (order.expression->GetReturnType() != LogicalType::BIGINT ||
		    (order.type != OrderType::ASCENDING && order.type != OrderType::DESCENDING) ||
		    (order.null_order != OrderByNullType::NULLS_FIRST && order.null_order != OrderByNullType::NULLS_LAST)) {
			return nullptr;
		}
		if (bound && (!bound->data[i].GetBufferRef() || !bound->data[i].size() ||
		              bound->data[i].GetVectorType() != VectorType::CONSTANT_VECTOR ||
		              bound->data[i].GetType() != LogicalType::BIGINT)) {
			return nullptr;
		}
		auto value = bound ? bound->data[i].GetValue(0) : Value::BIGINT(0);
		if (value.IsNull()) {
			return nullptr;
		}
		auto column = [&]() {
			return make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, i);
		};
		auto compare = [&](ExpressionType op) {
			return BoundComparisonExpression::Create(op, column(), make_uniq<BoundConstantExpression>(value));
		};
		unique_ptr<Expression> before =
		    compare(order.type == OrderType::ASCENDING ? ExpressionType::COMPARE_LESSTHAN
		                                               : ExpressionType::COMPARE_GREATERTHAN);
		if (order.null_order == OrderByNullType::NULLS_FIRST) {
			auto missing =
			    make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_IS_NULL, LogicalType::BOOLEAN, column());
			before = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_OR, std::move(missing),
			                                               std::move(before));
		}
		if (after) {
			auto tie = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND,
			                                                 compare(ExpressionType::COMPARE_EQUAL), std::move(after));
			before = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_OR, std::move(before),
			                                               std::move(tie));
		}
		after = std::move(before);
	}
	return after;
}

void FilterExperiment::Disable(ClientContext &context) {
	context.GetContext().GetRegisteredState().RemoveIf(
	    EXPERIMENT_KEY, [](ClientContextState &s) { return s.GetStateTag() == &EXPERIMENT_TAG; });
}

static unique_ptr<FilterKernel> BindKernel(ClientContext &context, const Expression &expression, bool scan) {
	unique_ptr<FilterKernel> result;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &EXPERIMENT_TAG) {
			auto &binder = s.Cast<FilterExperimentState>().binder;
			if (binder && !s.Cast<FilterExperimentState>().boundary &&
			    s.Cast<FilterExperimentState>().scan_only == scan) {
				result = binder(expression);
			}
		}
	});
	return result;
}
unique_ptr<FilterKernel> FilterExperiment::Bind(ClientContext &context, const Expression &expression) {
	return BindKernel(context, expression, false);
}
namespace {
class ScanSelection final : public ExpressionFilterExecutor {
public:
	ScanSelection(unique_ptr<FilterKernel> kernel_p, ExpressionFilterState &state_p)
	    : kernel(std::move(kernel_p)), state(state_p), native(std::move(state_p.fast_executor)) {
	}
	idx_t FilterSelection(SelectionVector &sel, Vector &column, idx_t scanned, idx_t &approved) override {
		auto fallback = [&]() {
			return native ? native->FilterSelection(sel, column, scanned, approved)
			              : state.ExecuteGeneric(sel, column, scanned, approved);
		};
		if (!approved || approved > STANDARD_VECTOR_SIZE || approved > scanned || scanned > column.size() ||
		    (sel.IsSet() && sel.Capacity() < approved)) {
			return fallback();
		}
		static constexpr auto consecutive = [] {
			std::array<sel_t, STANDARD_VECTOR_SIZE> ids {};
			for (sel_t i = 0; i < STANDARD_VECTOR_SIZE; i++) {
				ids[i] = i;
			}
			return ids;
		}();
		bool identity = approved == column.size() &&
		                (!sel.IsSet() || std::memcmp(sel.data(), consecutive.data(), approved * sizeof(sel_t)) == 0);
		if (!identity && sel.IsSet()) {
			sel_t last = 0;
			for (idx_t i = 0; i < approved; i++) {
				last = MaxValue(last, sel.data()[i]);
			}
			if (last >= scanned) {
				return fallback();
			}
		}
		SelectionVector hits(STANDARD_VECTOR_SIZE);
		std::optional<idx_t> count;
		if (!identity && sel.IsSet()) {
			count = kernel->TryScan(column, sel, approved, hits);
		}
		const bool mapped = count.has_value();
		if (!mapped) {
			DataChunk input;
			input.InitializeEmpty({column.GetType()});
			if (identity) {
				input.data[0].Reference(column);
			} else if (sel.IsSet()) {
				input.data[0].Slice(column, sel, approved);
			} else {
				return fallback();
			}
			input.CheckCardinality(approved);

			count = kernel->TrySelect(input, hits);
		}
		if (!count) {
			return fallback();
		}
		if (*count > approved) {
			throw InternalException("Invalid scan selection size");
		}
		sel_t last = 0;
		for (idx_t i = 0; i < *count; i++) {
			last = MaxValue(last, hits.data()[i]);
		}
		if (last >= (mapped ? scanned : approved)) {
			throw InternalException("Invalid scan selection index");
		}
		if (!identity && !mapped && *count != approved) {
			for (idx_t i = 0; i < *count; i++) {
				hits.set_index(i, sel.get_index(hits.get_index(i)));
			}
		}
		if (*count != approved) {
			sel.Initialize(hits);
		}
		approved = *count;
		return approved;
	}

private:
	unique_ptr<FilterKernel> kernel;
	ExpressionFilterState &state;
	unique_ptr<ExpressionFilterExecutor> native;
};
} // namespace
void FilterExperiment::BindScan(ClientContext &context, const Expression &expression, ExpressionFilterState &state) {
	auto code = BindKernel(context, expression, true);
	if (code) {
		state.fast_executor = make_uniq<ScanSelection>(std::move(code), state);
		state.can_cache = false;
	}
}
} // namespace selfevol
} // namespace duckdb
