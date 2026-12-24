#include "duckdb/optimizer/cbo/xforms/implementation_offers.hpp"
#include "duckdb/execution/operator/filter/physical_filter.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/selfevol/integration/operator_pricing.hpp"
#include "duckdb/selfevol/common/connection_keys.hpp"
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
#include "duckdb/selfevol/runtime/scan_selection.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"
#include "scan_observation.hpp"

namespace duckdb {
namespace selfevol {

CountDispatch::CountDispatch(const Expression &predicate) {
	auto binding = FilterBinding::Lower(predicate);
	if (!binding || !binding->IsSmallIntSet() || binding->Columns().size() != 1 || binding->Constants().empty()) {
		throw InternalException("Invalid membership count");
	}
	keys = binding->Constants();
	column = binding->Columns()[0];
}

namespace {
constexpr const char *EXPERIMENT_KEY = connection_keys::FILTER_BINDING;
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
#ifdef SELFEVOL_TEST_HOOKS
namespace test_hooks {
DUCKDB_API void PrepareCBOInputs(ClientContext &context, bool enable, bool normalize) {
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
} // namespace test_hooks
#endif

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
#ifdef SELFEVOL_TEST_HOOKS
namespace test_hooks {
DUCKDB_API void EnableResidualBatch(ClientContext &context, shared_ptr<std::atomic<idx_t>> rows) {
	auto state = make_shared_ptr<FilterExperimentState>([] { return FilterExperiment::Binder(); }, false, true, true);
	state->residual_batch = std::move(rows);
	if (!state->residual_batch ||
	    context.GetContext().GetRegisteredState().GetOrInsert(EXPERIMENT_KEY, state) != state) {
		throw InvalidInputException("Missing counter or occupied residual filter slot");
	}
}
} // namespace test_hooks
#endif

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
static OperatorRegistration RegisterSelectedOperator(shared_ptr<ClientContextState> state, PhysicalOperatorType type) {
	return [state = std::move(state), type](ClientContext &client, const PhysicalOperator &op) {
		if (client.GetContext().GetRegisteredState().Get<ClientContextState>(OPERATOR_KEY) != state ||
		    op.type != type) {
			throw InvalidInputException("Selected operator pricing state changed");
		}
		state->Cast<OperatorPrices>().selected.insert(op);
	};
}

OperatorRegistration SelectHashJoin(ClientContext &context, const LogicalComparisonJoin &join,
                                    std::optional<double> rows) {
	auto state = context.GetContext().GetRegisteredState().Get<ClientContextState>(OPERATOR_KEY);
	if (!state || state->GetStateTag() != &OPERATOR_TAG || join.conditions.size() != 1) {
		return {};
	}
	const auto &prices = state->Cast<OperatorPrices>();
	const auto &key = join.conditions.front();
	if (prices.target != FilterExperiment::Target::JOIN || !key.IsComparison() ||
	    key.GetComparisonType() != ExpressionType::COMPARE_EQUAL ||
	    key.GetLHS().GetReturnType() != LogicalType::INTEGER ||
	    !prices.price.Price(rows.value_or(0), rows.value_or(0), !rows)) {
		return {};
	}
	return RegisterSelectedOperator(std::move(state), PhysicalOperatorType::HASH_JOIN);
}

OperatorRegistration SelectProjection(ClientContext &context, const vector<unique_ptr<Expression>> &expressions,
                                      std::optional<double> rows) {
	auto state = context.GetContext().GetRegisteredState().Get<ClientContextState>(OPERATOR_KEY);
	if (!state || state->GetStateTag() != &OPERATOR_TAG) {
		return {};
	}
	auto &prices = state->Cast<OperatorPrices>();
	if (prices.target != FilterExperiment::Target::PROJECTION ||
	    !prices.price.Price(rows.value_or(0), rows.value_or(0), !rows) ||
	    !ProjectionExperiment::Bind(context, expressions)) {
		return {};
	}
	return RegisterSelectedOperator(std::move(state), PhysicalOperatorType::PROJECTION);
}

static OperatorRegistration SelectSummary(ClientContext &context, const vector<unique_ptr<Expression>> &expressions,
                                          std::optional<double> rows) {
	auto state = context.GetContext().GetRegisteredState().Get<ClientContextState>(OPERATOR_KEY);
	if (!state || state->GetStateTag() != &OPERATOR_TAG) {
		return {};
	}
	const auto &prices = state->Cast<OperatorPrices>();
	if (prices.target != FilterExperiment::Target::SUMMARY ||
	    !prices.price.Price(rows.value_or(0), rows.value_or(0), !rows) ||
	    !AggregateExperiment::Bind(context, expressions)) {
		return {};
	}
	return RegisterSelectedOperator(std::move(state), PhysicalOperatorType::UNGROUPED_AGGREGATE);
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
					ObserveScanSelection(*state, std::move(work), dictionary);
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
void FilterExperiment::BindScan(ClientContext &context, const Expression &expression, ExpressionFilterState &state) {
	auto code = BindKernel(context, expression, true, state);
	if (code) {
		InstallScanSelection(state, std::move(code));
	}
}
} // namespace selfevol
} // namespace duckdb

namespace duckdb {
namespace cbo {

class SelectedKernel final : public FilterExecutionBinding {
public:
	explicit SelectedKernel(unique_ptr<selfevol::FilterKernel> kernel) : kernel(std::move(kernel)) {
	}
	void Install(duckdb::PhysicalOperator &op) override {
		if (!kernel) {
			throw InternalException("Filter binding consumed twice");
		}
		op.Cast<PhysicalFilter>().kernel = std::move(kernel);
	}

private:
	unique_ptr<selfevol::FilterKernel> kernel;
};
FilterOffer GetFilterOffer(ClientContext &context) {
	auto offer = selfevol::FilterExperiment::Prices(context);
	if (!offer) {
		return {};
	}
	return [offer = std::move(offer)](const Expression &expression, double work, double rows,
	                                  bool unknown) -> std::optional<FilterImplementation> {
		auto choice = offer(expression);
		if (!choice) {
			return std::nullopt;
		}
		auto price = choice->Price(work, rows, unknown);
		if (!price) {
			return std::nullopt;
		}
		return FilterImplementation {
		    *price,
		    [selected = *choice](ClientContext &client,
		                         const Expression &predicate) -> unique_ptr<FilterExecutionBinding> {
			    return make_uniq<SelectedKernel>(selfevol::FilterExperiment::BindChosen(client, predicate, selected));
		    }};
	};
}

bool PruneInputs(ClientContext &context, bool normalize) {
	return selfevol::FilterExperiment::PruneCBOInputs(context, normalize);
}
ExecutionRegistration BindProjection(ClientContext &context, const vector<unique_ptr<Expression>> &expressions,
                                     std::optional<double> rows) {
	return selfevol::SelectProjection(context, expressions, rows);
}
ExecutionRegistration BindHashJoin(ClientContext &context, const LogicalComparisonJoin &join,
                                   std::optional<double> rows) {
	return selfevol::SelectHashJoin(context, join, rows);
}
ExecutionRegistration BindSummary(ClientContext &context, const vector<unique_ptr<Expression>> &expressions,
                                  std::optional<double> rows) {
	return selfevol::SelectSummary(context, expressions, rows);
}

} // namespace cbo
} // namespace duckdb
