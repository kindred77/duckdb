#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/common/reference_map.hpp"
#include <cmath>
#include "duckdb/execution/operator/join/physical_hash_join.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/operator/aggregate/physical_ungrouped_aggregate.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/table_filter_state.hpp"
#include "duckdb/planner/joinside.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/selfevol/runtime/dictionary_selection.hpp"
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#endif
#include <array>
#include <cstring>
#include <chrono>
#include "duckdb/selfevol/feedback/workload_profile.hpp"
#include "duckdb/common/vector/flat_vector.hpp"

namespace duckdb {
namespace selfevol {
namespace {
constexpr const char *EXPERIMENT_KEY = "selfevol.experimental_filter.v1";
const char EXPERIMENT_TAG = 0;

class FilterExperimentState final : public ClientContextState {
public:
	explicit FilterExperimentState(FilterExperiment::Capture capture_p, bool scan, bool boundary_p = false,
	                               bool single_key_p = false)
	    : capture(std::move(capture_p)), scan_only(scan), boundary(boundary_p), single_key(single_key_p) {
	}
	const void *GetStateTag() const override {
		return &EXPERIMENT_TAG;
	}
	void QueryBegin(ClientContext &) override {
		if (prices) {
			auto snapshot = prices();
			offer = std::move(snapshot.first);
			binder = std::move(snapshot.second);
		} else {
			binder = capture();
		}
	}
	void QueryEnd(ClientContext &, optional_ptr<ErrorData>) override {
		binder = nullptr;
		offer = nullptr;
	}
	shared_ptr<std::atomic<idx_t>> residual_batch;
	FilterExperiment::Capture capture;
	FilterExperiment::PriceCapture prices;
	FilterExperiment::Offer offer;
	FilterExperiment::ScanSampler sample;
	bool dictionary = false;
	FilterExperiment::Binder binder;
	const bool scan_only;
	const bool boundary;
	const bool single_key;
};
} // namespace

namespace {
const char PRUNING_TAG = 0;
constexpr const char *PRUNING_KEY = "selfevol.cbo_input.v1";
class PruningScope final : public ClientContextState {
public:
	bool normalize = false;
	const void *GetStateTag() const override {
		return &PRUNING_TAG;
	}
};
} // namespace
void FilterExperiment::PrepareCBOInputs(ClientContext &context, bool enable, bool normalize) {
	auto &states = context.GetContext().GetRegisteredState();
	if (enable) {
		auto scope = make_shared_ptr<PruningScope>();
		scope->normalize = normalize;
		if (states.GetOrInsert(PRUNING_KEY, scope) != scope) {
			throw InvalidInputException("Duplicate input preparation");
		}
	} else {
		states.RemoveIf(PRUNING_KEY, [](ClientContextState &state) { return state.GetStateTag() == &PRUNING_TAG; });
	}
}
bool FilterExperiment::PruneCBOInputs(ClientContext &context, bool normalize) {
	bool enabled = false;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &state) {
		enabled |= state.GetStateTag() == &PRUNING_TAG && (!normalize || state.Cast<PruningScope>().normalize);
	});
	return enabled;
}

std::optional<double> FilterChoice::Price(double native_work, double rows, bool unknown) const {
	if (unknown || !version || !abi || !(rows > 0) || !std::isfinite(rows) || !(native_work > 0) ||
	    !std::isfinite(native_work) || !(relative_cost > 0) || !(setup_work >= 0)) {
		return std::nullopt;
	}
	auto estimate = native_work * relative_cost + setup_work;
	if (!(estimate < native_work)) {
		return std::nullopt;
	}
	return estimate;
}
void FilterExperiment::EnableCosting(ClientContext &context, PriceCapture capture) {
	auto state = make_shared_ptr<FilterExperimentState>(Capture(), false);
	state->prices = std::move(capture);
	if (!state->prices || context.GetContext().GetRegisteredState().GetOrInsert(EXPERIMENT_KEY, state) != state) {
		throw InvalidInputException("Missing or duplicate costed filter experiment");
	}
}
FilterExperiment::Offer FilterExperiment::Prices(ClientContext &context) {
	Offer result;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &EXPERIMENT_TAG) {
			result = s.Cast<FilterExperimentState>().offer;
		}
	});
	return result;
}
unique_ptr<FilterKernel> FilterExperiment::BindChosen(ClientContext &context, const Expression &expr,
                                                      const FilterChoice &choice) {
	unique_ptr<FilterKernel> result;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() != &EXPERIMENT_TAG) {
			return;
		}
		auto &state = s.Cast<FilterExperimentState>();
		if (!state.offer || !state.binder) {
			return;
		}
		auto active = state.offer(expr);
		if (active && active->version == choice.version && active->abi == choice.abi &&
		    active->relative_cost == choice.relative_cost && active->setup_work == choice.setup_work) {
			result = state.binder(expr);
		}
	});
	if (!result || result->Id() != choice.version) {
		throw InvalidInputException("Selected filter version is unavailable");
	}
	return result;
}
void FilterExperiment::Enable(ClientContext &context, Capture capture, bool scan_only) {
	auto &states = context.GetContext().GetRegisteredState();
	auto state =
	    states.GetOrInsert(EXPERIMENT_KEY, make_shared_ptr<FilterExperimentState>(std::move(capture), scan_only));
	if (state->GetStateTag() != &EXPERIMENT_TAG || state->Cast<FilterExperimentState>().boundary) {
		throw InvalidInputException("Filter experiment key already in use");
	}
}

void FilterExperiment::ObserveScans(ClientContext &context, ScanSampler sample, bool dictionary) {
	auto state = make_shared_ptr<FilterExperimentState>([] { return Binder(); }, true);
	state->sample = std::move(sample);
	state->dictionary = dictionary;
	if (!state->sample || context.GetContext().GetRegisteredState().GetOrInsert(EXPERIMENT_KEY, state) != state) {
		throw InvalidInputException("Missing or duplicate scan observer");
	}
}
void FilterExperiment::EnableResidualBatch(ClientContext &context, shared_ptr<std::atomic<idx_t>> rows) {
	auto state = make_shared_ptr<FilterExperimentState>([] { return Binder(); }, false, true, true);
	state->residual_batch = std::move(rows);
	if (!state->residual_batch ||
	    context.GetContext().GetRegisteredState().GetOrInsert(EXPERIMENT_KEY, state) != state) {
		throw InvalidInputException("Missing counter or occupied residual filter slot");
	}
}
shared_ptr<std::atomic<idx_t>> FilterExperiment::ResidualBatch(ClientContext &context) {
	shared_ptr<std::atomic<idx_t>> rows;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &state) {
		if (state.GetStateTag() == &EXPERIMENT_TAG) {
			rows = state.Cast<FilterExperimentState>().residual_batch;
		}
	});
	return rows;
}

void FilterExperiment::EnableBoundary(ClientContext &context, Capture capture, bool single_key) {
	auto state = context.GetContext().GetRegisteredState().GetOrInsert(
	    EXPERIMENT_KEY, make_shared_ptr<FilterExperimentState>(std::move(capture), false, true, single_key));
	if (state->GetStateTag() != &EXPERIMENT_TAG || !state->Cast<FilterExperimentState>().boundary ||
	    state->Cast<FilterExperimentState>().single_key != single_key) {
		throw InvalidInputException("Filter experiment key already in use");
	}
}
namespace {
constexpr const char *OPERATOR_KEY = "selfevol.operator.prices";
const char OPERATOR_TAG = 0;
class OperatorPrices final : public ClientContextState {
public:
	OperatorPrices(FilterExperiment::Target target_p, FilterChoice price_p) : target(target_p), price(price_p) {
	}
	const void *GetStateTag() const override {
		return &OPERATOR_TAG;
	}
	void QueryEnd(ClientContext &, optional_ptr<ErrorData>) override {
		selected.clear();
	}
	const FilterExperiment::Target target;
	const FilterChoice price;
	reference_set_t<const PhysicalOperator> selected;
};
} // namespace
void FilterExperiment::EnableOperatorPricing(ClientContext &context, Target target, FilterChoice price) {
	auto state = make_shared_ptr<OperatorPrices>(target, price);
	if (context.GetContext().GetRegisteredState().GetOrInsert(OPERATOR_KEY, state) != state) {
		throw InvalidInputException("Duplicate operator pricing");
	}
}
void FilterExperiment::DisableOperatorPricing(ClientContext &context) {
	context.GetContext().GetRegisteredState().RemoveIf(
	    OPERATOR_KEY, [](ClientContextState &s) { return s.GetStateTag() == &OPERATOR_TAG; });
}
void FilterExperiment::PriceOperator(ClientContext &context, const PhysicalOperator &op, std::optional<double> rows) {
	optional_ptr<OperatorPrices> prices;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &OPERATOR_TAG) {
			prices = s.Cast<OperatorPrices>();
		}
	});
	// One unit per input row. Only the replaceable local work competes.
	if (!prices || !prices->price.Price(rows.value_or(0), rows.value_or(0), !rows)) {
		return;
	}
	switch (prices->target) {
	case Target::JOIN: {
		if (op.type != PhysicalOperatorType::HASH_JOIN) {
			return;
		}
		auto &join = op.Cast<PhysicalHashJoin>();
		if (join.residual_info || join.conditions.size() != 1 || !join.conditions.front().IsComparison() ||
		    join.conditions.front().GetComparisonType() != ExpressionType::COMPARE_EQUAL ||
		    join.conditions.front().GetLHS().GetReturnType() != LogicalType::INTEGER) {
			return;
		}
		break;
	}
	case Target::PROJECTION:
		if (op.type != PhysicalOperatorType::PROJECTION ||
		    !ProjectionExperiment::Bind(context, op.Cast<PhysicalProjection>().select_list)) {
			return;
		}
		break;
	case Target::SUMMARY:
		if (op.type != PhysicalOperatorType::UNGROUPED_AGGREGATE ||
		    !AggregateExperiment::Bind(context, op.Cast<PhysicalUngroupedAggregate>().aggregates)) {
			return;
		}
		break;
	}
	prices->selected.insert(op);
}
bool FilterExperiment::Allowed(ClientContext &context, const PhysicalOperator &op, bool required) {
	bool allowed = !required;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &OPERATOR_TAG) {
			allowed = s.Cast<OperatorPrices>().selected.count(op) != 0;
		}
	});
	return allowed;
}
FilterExperiment::Binder FilterExperiment::BoundaryBinder(ClientContext &context, bool single_key,
                                                          optional_ptr<const PhysicalOperator> op) {
	const bool allow = !Settings::Get<DebugEnableCboSetting>(context) || (op && Allowed(context, *op, true));
	Binder binder;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &EXPERIMENT_TAG && s.Cast<FilterExperimentState>().boundary &&
		    s.Cast<FilterExperimentState>().single_key == single_key && allow) {
			binder = s.Cast<FilterExperimentState>().binder;
		}
	});
	return binder;
}
unique_ptr<Expression> FilterExperiment::DirectPredicate() {
	return BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL,
	                                         make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0),
	                                         make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 1));
}
unique_ptr<Expression> FilterExperiment::ChainPredicate(const vector<JoinCondition> &conditions) {
	if (conditions.size() < 2) {
		return nullptr;
	}
	unique_ptr<Expression> result;
	idx_t n = 0;
	for (auto &cond : conditions) {
		if (!cond.IsComparison()) {
			return nullptr;
		}
		auto op = cond.GetComparisonType();
		if (op == ExpressionType::COMPARE_EQUAL || op == ExpressionType::COMPARE_NOT_DISTINCT_FROM) {
			if (n) {
				return nullptr;
			}
			continue;
		}
		auto &type = cond.GetLHS().GetReturnType();
		if (n >= 2 || type != cond.GetRHS().GetReturnType() ||
		    (type != LogicalType::DATE && type != LogicalType::DOUBLE && type != LogicalType::BIGINT) ||
		    (op != ExpressionType::COMPARE_GREATERTHAN && op != ExpressionType::COMPARE_LESSTHAN &&
		     op != ExpressionType::COMPARE_GREATERTHANOREQUALTO && op != ExpressionType::COMPARE_LESSTHANOREQUALTO)) {
			return nullptr;
		}
		auto pair = BoundComparisonExpression::Create(op, make_uniq<BoundReferenceExpression>(type, 2 * n),
		                                              make_uniq<BoundReferenceExpression>(type, 2 * n + 1));
		if (result) {
			result = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(result),
			                                               std::move(pair));
		} else {
			result = std::move(pair);
		}
		n++;
	}
	return n < conditions.size() ? std::move(result) : nullptr;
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
		auto &type = order.expression->GetReturnType();
		if ((type != LogicalType::BIGINT && type != LogicalType::INTEGER && type != LogicalType::SMALLINT &&
		     type != LogicalType::DOUBLE && type != LogicalType::DATE && !(i == 0 && type == LogicalType::VARCHAR)) ||
		    (order.type != OrderType::ASCENDING && order.type != OrderType::DESCENDING) ||
		    (order.null_order != OrderByNullType::NULLS_FIRST && order.null_order != OrderByNullType::NULLS_LAST)) {
			return nullptr;
		}
		if (bound &&
		    (!bound->data[i].GetBufferRef() || !bound->data[i].size() ||
		     bound->data[i].GetVectorType() != VectorType::CONSTANT_VECTOR || bound->data[i].GetType() != type)) {
			return nullptr;
		}
		auto value = bound                          ? bound->data[i].GetValue(0)
		             : type == LogicalType::VARCHAR ? Value("")
		                                            : Value::MinimumValue(type);
		if (value.IsNull()) {
			return nullptr;
		}
		auto column = [&]() {
			return make_uniq<BoundReferenceExpression>(type, i);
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

namespace {
class ObservedScan final : public ExpressionFilterExecutor {
public:
	ObservedScan(ExpressionFilterState &state_p, shared_ptr<FilterWork> work_p, bool dictionary_p)
	    : state(state_p), native(std::move(state_p.fast_executor)), work(std::move(work_p)), dictionary(dictionary_p) {
	}
	bool CanCache() const override {
		return dictionary || native->CanCache();
	}
	unique_ptr<TableFilterCache> CreateCache(Vector &values, idx_t n) override {
		return dictionary ? ObserveScanCache(*this, values, n, work) : native->CreateCache(values, n);
	}
	idx_t FilterSelection(SelectionVector &sel, Vector &input, idx_t n, idx_t &approved) override {
		if (dictionary) {
			return native ? native->FilterSelection(sel, input, n, approved)
			              : state.ExecuteGeneric(sel, input, n, approved);
		}
		auto rows = approved;
		bool eligible = rows == n && n == input.size() && n >= 256 && n <= STANDARD_VECTOR_SIZE && n % 16 == 0 &&
		                input.GetVectorType() == VectorType::FLAT_VECTOR &&
		                FlatVector::Validity(input).CannotHaveNull();
		using Clock = std::chrono::steady_clock;
		auto start = eligible ? Clock::now() : Clock::time_point();
		auto hits = native->FilterSelection(sel, input, n, approved);
		auto elapsed =
		    eligible ? std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count() : 0;
		work->Add(rows, approved, eligible, elapsed);
		return hits;
	}

private:
	ExpressionFilterState &state;
	unique_ptr<ExpressionFilterExecutor> native;
	shared_ptr<FilterWork> work;
	const bool dictionary;
};
} // namespace
static unique_ptr<FilterKernel> BindKernel(ClientContext &context, const Expression &expression, bool scan,
                                           optional_ptr<ExpressionFilterState> state = nullptr) {
	unique_ptr<FilterKernel> result;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &EXPERIMENT_TAG) {
			auto &binder = s.Cast<FilterExperimentState>().binder;
			auto &sample = s.Cast<FilterExperimentState>().sample;
			auto dictionary = s.Cast<FilterExperimentState>().dictionary;
			if (state && sample && (dictionary ? state->can_cache_result : bool(state->fast_executor))) {
				auto work = sample(expression);
				if (work) {
					state->fast_executor = make_uniq<ObservedScan>(*state, std::move(work), dictionary);
					if (dictionary) {
						state->can_cache_result = false;
					}
				}
			}
			if (binder && !s.Cast<FilterExperimentState>().prices && !s.Cast<FilterExperimentState>().boundary &&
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
	unique_ptr<TableFilterCache> CreateCache(Vector &values, idx_t count) override {
		return CreateScanCache(*this, values, count);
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
			if (identity) {
				input.data.emplace_back(Vector::Ref(column));
			} else if (sel.IsSet()) {
				input.data.emplace_back(column, sel, approved);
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
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
template <bool SINGLE>
__attribute__((target("avx512f"))) static idx_t SelectSparse(std::array<sel_t, SparseSelection::CAPACITY> keys,
                                                             const SelectionVector &values, SelectionVector &result,
                                                             idx_t count) {
	static_assert(sizeof(sel_t) == 4, "Dictionary positions must be 32 bits");
	auto offsets = _mm512_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
	idx_t selected = 0;
	idx_t i = 0;
	for (; i + 16 <= count; i += 16) {
		auto ids = _mm512_loadu_si512(values.data() + i);
		__mmask16 hits = _mm512_cmpeq_epi32_mask(ids, _mm512_set1_epi32(static_cast<int32_t>(keys[0])));
		if (!SINGLE) {
			for (idx_t k = 1; k < keys.size(); k++) {
				hits =
				    _kor_mask16(hits, _mm512_cmpeq_epi32_mask(ids, _mm512_set1_epi32(static_cast<int32_t>(keys[k]))));
			}
		}
		// A full input group guarantees room for all lanes, even when the mask is empty.
		_mm512_storeu_si512(result.data() + selected, _mm512_maskz_compress_epi32(hits, offsets));
		selected += __builtin_popcount(hits);
		offsets = _mm512_add_epi32(offsets, _mm512_set1_epi32(16));
	}
	for (; i < count; i++) {
		for (auto key : keys) {
			if (values.get_index(i) == key) {
				result.set_index(selected++, i);
				break;
			}
		}
	}
	return selected;
}
#endif

bool SparseSelection::Available() {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
	return __builtin_cpu_supports("avx512f");
#else
	return false;
#endif
}

idx_t SparseSelection::Select(const SelectionVector &values, SelectionVector &result, idx_t count) const {
	if (!values.IsSet() || values.Capacity() < count || !result.IsSet() || result.Capacity() < count ||
	    count > STANDARD_VECTOR_SIZE) {
		throw InternalException("Invalid dictionary selection bounds");
	}
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
	if (Available()) {
		bool single = keys[0] == keys[1] && keys[0] == keys[2] && keys[0] == keys[3];
		return single ? SelectSparse<true>(keys, values, result, count)
		              : SelectSparse<false>(keys, values, result, count);
	}
#endif
	idx_t hits = 0;
	for (idx_t i = 0; i < count; i++) {
		for (auto key : keys) {
			if (values.get_index(i) == key) {
				result.set_index(hits++, i);
				break;
			}
		}
	}
	return hits;
}

void FilterExperiment::BindScan(ClientContext &context, const Expression &expression, ExpressionFilterState &state) {
	auto code = BindKernel(context, expression, true, state);
	if (code) {
		state.fast_executor = make_uniq<ScanSelection>(std::move(code), state);
		// Only pure expressions can replace the native result cache. Adaptive feedback must stay live.
		state.can_cache = state.can_cache_result;
		state.can_cache_result = false;
	}
}
} // namespace selfevol
} // namespace duckdb
