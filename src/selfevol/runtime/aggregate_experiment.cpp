#include "duckdb/common/bit_utils.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/execution/operator/order/physical_top_n.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/common/row_operations/row_operations.hpp"
#include "duckdb/common/clustered_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/aggregate_object.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"
#include "duckdb/selfevol/kernel/input/nullable_input.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

namespace duckdb {
namespace selfevol {
namespace {
constexpr const char *AGGREGATE_KEY = "selfevol.experimental_aggregate.v2";
const char AGGREGATE_TAG = 0;
class AggregateExperimentState final : public ClientContextState {
public:
	const void *GetStateTag() const override {
		return &AGGREGATE_TAG;
	}
	vector<shared_ptr<BigIntAggregateKernel>> codes;
	bool shared = false, text = false;
	AggregateExperiment::Observer observe;
	AggregateExperiment::RankObserver observe_rank;
	AggregateExperiment::RankMode rank_mode = AggregateExperiment::RankMode::ANY;
	shared_ptr<BigIntAggregateKernel> runs;
	AggregateExperiment::RankStage stage = AggregateExperiment::RankStage::RUN;
	AggregateExperiment::Observer observe_groups;
	std::optional<BigIntReduction> group_operation;
};
} // namespace

void AggregateExperiment::Enable(ClientContext &context, shared_ptr<BigIntAggregateKernel> code) {
	EnableMany(context, {std::move(code)});
}
void AggregateExperiment::ObserveShared(ClientContext &context, Observer observe, bool text) {
	if (!observe) {
		throw InvalidInputException("Missing aggregate observer");
	}
	auto state = make_shared_ptr<AggregateExperimentState>();
	state->observe = std::move(observe);
	state->text = text;
	state->shared = true;
	if (context.GetContext().GetRegisteredState().GetOrInsert(AGGREGATE_KEY, state) != state) {
		throw InvalidInputException("Duplicate aggregate experiment");
	}
}

void AggregateExperiment::EnableShared(ClientContext &context, shared_ptr<BigIntAggregateKernel> code) {
	if (!code || (code->operation != BigIntReduction::SUM && code->operation != BigIntReduction::MIN)) {
		throw InvalidInputException("Dictionary summary requires a sum or extremum kernel");
	}
	auto state = make_shared_ptr<AggregateExperimentState>();
	state->text = code->operation == BigIntReduction::MIN;
	state->codes.push_back(std::move(code));
	state->shared = true;
	if (context.GetContext().GetRegisteredState().GetOrInsert(AGGREGATE_KEY, state) != state) {
		throw InvalidInputException("Duplicate aggregate experiment");
	}
}
void AggregateExperiment::EnableMany(ClientContext &context, vector<shared_ptr<BigIntAggregateKernel>> codes) {
	if (codes.empty() || codes.size() > 8) {
		throw InvalidInputException("Expected one to eight reductions");
	}
	for (auto &kernel : codes) {
		if (!kernel) {
			throw InvalidInputException("Missing reduction");
		}
	}
	auto state = make_shared_ptr<AggregateExperimentState>();
	state->codes = std::move(codes);
	if (context.GetContext().GetRegisteredState().GetOrInsert(AGGREGATE_KEY, state) != state) {
		throw InvalidInputException("Missing or duplicate aggregate experiment");
	}
}
void AggregateExperiment::ObserveGroups(ClientContext &context, Observer observe,
                                        std::optional<BigIntReduction> operation) {
	auto state = make_shared_ptr<AggregateExperimentState>();
	state->observe_groups = std::move(observe);
	state->group_operation = operation;
	if (!state->observe_groups ||
	    context.GetContext().GetRegisteredState().GetOrInsert(AGGREGATE_KEY, state) != state) {
		throw InvalidInputException("Missing or duplicate grouped observation");
	}
}
void AggregateExperiment::EnableRuns(ClientContext &context, shared_ptr<BigIntAggregateKernel> code, RankStage stage) {
	if (!code || code->operation != BigIntReduction::TOP_KEYS) {
		throw InvalidInputException("Expected encoded rank kernel");
	}
	auto state = make_shared_ptr<AggregateExperimentState>();
	state->runs = std::move(code);
	state->stage = stage;
	if (context.GetContext().GetRegisteredState().GetOrInsert(AGGREGATE_KEY, state) != state) {
		throw InvalidInputException("Duplicate aggregate experiment");
	}
}
shared_ptr<BigIntAggregateKernel> AggregateExperiment::ActiveRuns(ClientContext &context, RankStage stage) {
	shared_ptr<BigIntAggregateKernel> code;
	if (!Settings::Get<DebugEnableCboSetting>(context)) {
		context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
			if (s.GetStateTag() == &AGGREGATE_TAG) {
				auto &state = s.Cast<AggregateExperimentState>();
				if (state.stage == stage) {
					code = state.runs;
				}
			}
		});
	}
	return code;
}
void AggregateExperiment::EnableRank(ClientContext &context, shared_ptr<BigIntAggregateKernel> code, RankMode mode) {
	if (mode == RankMode::MERGE_OFFSET) {
		EnableRuns(context, std::move(code), RankStage::MERGE);
		return;
	}
	if (!code || code->operation != BigIntReduction::TOP_KEYS) {
		throw InvalidInputException("Expected rank kernel");
	}
	auto state = make_shared_ptr<AggregateExperimentState>();
	state->rank_mode = mode;
	state->codes.push_back(std::move(code));
	if (context.GetContext().GetRegisteredState().GetOrInsert(AGGREGATE_KEY, state) != state) {
		throw InvalidInputException("Duplicate rank experiment");
	}
}
void AggregateExperiment::ObserveRank(ClientContext &context, RankObserver observe, RankMode mode) {
	auto state = make_shared_ptr<AggregateExperimentState>();
	state->rank_mode = mode;
	state->observe_rank = std::move(observe);
	if (!state->observe_rank || context.GetContext().GetRegisteredState().GetOrInsert(AGGREGATE_KEY, state) != state) {
		throw InvalidInputException("Missing or duplicate Top-N observation");
	}
}

bool AggregateExperiment::CanRank(const PhysicalTopN &op) {
	if (op.orders.size() == 2 || (op.orders.size() == 1 && op.types.size() > 1)) {
		constexpr auto limit = BigIntAggregateKernel::MAX_ENCODED_KEYS;
		if (!op.limit || op.limit > limit || op.offset > limit - op.limit) {
			return false;
		}
		idx_t previous = op.types.size();
		for (auto &order : op.orders) {
			auto &expr = *order.expression;
			if (expr.GetExpressionClass() != ExpressionClass::BOUND_REF ||
			    (order.type != OrderType::ASCENDING && order.type != OrderType::DESCENDING) ||
			    (order.null_order != OrderByNullType::NULLS_FIRST && order.null_order != OrderByNullType::NULLS_LAST)) {
				return false;
			}
			auto col = expr.Cast<BoundReferenceExpression>().Index();
			auto &type = expr.GetReturnType();
			if ((op.orders.size() == 1 && type != LogicalType::BIGINT) || col >= op.types.size() || col == previous ||
			    op.types[col] != type ||
			    (type != LogicalType::BIGINT && type != LogicalType::SMALLINT && type != LogicalType::INTEGER &&
			     type != LogicalType::VARCHAR && type != LogicalType::DATE && type != LogicalType::DOUBLE)) {
				return false;
			}
			previous = col;
		}
		return true;
	}
	constexpr idx_t max_keys = BigIntAggregateKernel::MAX_BUFFERED_KEYS;
	if (!op.limit || op.limit > max_keys || op.offset > max_keys - op.limit || op.orders.size() != 1 ||
	    op.types.size() != 1 || op.types.front() != LogicalType::BIGINT) {
		return false;
	}
	const auto &order = op.orders.front();
	const auto &expr = *order.expression;
	return (order.type == OrderType::ASCENDING || order.type == OrderType::DESCENDING) &&
	       expr.GetExpressionClass() == ExpressionClass::BOUND_REF &&
	       expr.Cast<BoundReferenceExpression>().Index() == 0 && expr.GetReturnType() == LogicalType::BIGINT;
}

shared_ptr<BigIntAggregateKernel> AggregateExperiment::BindRank(ClientContext &context, const PhysicalTopN &op,
                                                                RankObserver &observe) {
	if (!CanRank(op)) {
		return nullptr;
	}
	auto mode = RankMode::ENCODED_TOP;
	if (op.types.size() == 1 && op.orders.size() == 1) {
		mode = op.limit + op.offset > BigIntAggregateKernel::MAX_TOP_KEYS ? RankMode::BUFFERED_KEYS
		                                                                  : RankMode::INLINE_KEYS;
	}
	return ActiveRank(context, observe, mode);
}
shared_ptr<BigIntAggregateKernel> AggregateExperiment::ActiveRank(ClientContext &context, RankObserver &observe,
                                                                  RankMode mode, optional_ptr<RankMode> bound) {
	if (Settings::Get<DebugEnableCboSetting>(context)) {
		return nullptr;
	}
	shared_ptr<BigIntAggregateKernel> code;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &AGGREGATE_TAG) {
			auto &state = s.Cast<AggregateExperimentState>();
			if (state.rank_mode != mode && (state.rank_mode != RankMode::ANY || mode == RankMode::MERGE_OFFSET)) {
				return;
			}
			if (bound) {
				*bound = state.rank_mode;
			}
			observe = state.observe_rank;
			if (state.codes.size() == 1 && state.codes.front()->operation == BigIntReduction::TOP_KEYS) {
				code = state.codes.front();
			}
		}
	});
	return code;
}

void AggregateExperiment::Disable(ClientContext &context) {
	context.GetContext().GetRegisteredState().RemoveIf(
	    AGGREGATE_KEY, [](ClientContextState &s) { return s.GetStateTag() == &AGGREGATE_TAG; });
}
static bool SameCallbacks(const BoundAggregateFunction &fn, const BaseAggregateFunction &expected) {
	return fn.GetStateUpdateCallback() == expected.GetStateUpdateCallback() &&
	       fn.GetStateClusterUpdateCallback() == expected.GetStateClusterUpdateCallback() &&
	       fn.GetStateCombineCallback() == expected.GetStateCombineCallback() &&
	       fn.GetStateFinalizeCallback() == expected.GetStateFinalizeCallback() &&
	       fn.GetStateInitCallback() == expected.GetStateInitCallback() &&
	       fn.GetStateSizeCallback() == expected.GetStateSizeCallback();
}
static std::optional<BigIntReduction> DescribeOne(ClientContext &context, const Expression &expr);

unique_ptr<AggregateExperiment> AggregateExperiment::Bind(ClientContext &context,
                                                          const vector<unique_ptr<Expression>> &aggregates) {
	if (aggregates.empty() || aggregates.size() > 8) {
		return nullptr;
	}
	vector<shared_ptr<BigIntAggregateKernel>> codes;
	bool shared = false, text = false;
	Observer observe;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &AGGREGATE_TAG) {
			codes = s.Cast<AggregateExperimentState>().codes;
			shared = s.Cast<AggregateExperimentState>().shared;
			text = s.Cast<AggregateExperimentState>().text;
			observe = s.Cast<AggregateExperimentState>().observe;
		}
	});
	if (shared) {
		if (!text && aggregates.size() < 2) {
			return nullptr;
		}
		codes.resize(aggregates.size(), observe ? nullptr : codes.front());
	}
	if (codes.size() != aggregates.size()) {
		return nullptr;
	}
	auto operations = DescribeMany(context, aggregates);
	// Preserve the exact native update order of floating-point siblings of integer sums.
	if (!shared && operations.empty() && aggregates.size() >= 3) {
		idx_t integers = 0;
		for (auto &expr : aggregates) {
			auto op = DescribeOne(context, *expr);
			if (op) {
				integers += *op == BigIntReduction::SUM;
				operations.push_back(*op);
				continue;
			}
			auto &agg = expr->Cast<BoundAggregateExpression>();
			auto &args = agg.GetChildren();
			if (agg.IsDistinct() || agg.GetOrderBys() || agg.GetFilter() || agg.BindInfo() || args.size() != 1 ||
			    args.front()->GetExpressionClass() != ExpressionClass::BOUND_REF ||
			    args.front()->GetReturnType() != LogicalType::DOUBLE || agg.GetReturnType() != LogicalType::DOUBLE ||
			    agg.Function().GetDefinition() != GetBuiltinAggregateFunction(context, "sum", {LogicalType::DOUBLE}) ||
			    !SameCallbacks(agg.Function(), *GetBuiltinAggregateFunction(context, "sum", {LogicalType::DOUBLE}))) {
				return nullptr;
			}
			operations.push_back(BigIntReduction::SUM);
		}
		if (integers < 2) {
			return nullptr;
		}
	}
	if (operations.size() != codes.size()) {
		return nullptr;
	}
	auto result = make_uniq<AggregateExperiment>();
	result->observe = std::move(observe);
	result->text_summary = text;
	for (idx_t j = 0; j < codes.size(); j++) {
		auto op = operations[j];
		if (!shared && op != codes[j]->operation) {
			return nullptr;
		}
		auto &args = aggregates[j]->Cast<BoundAggregateExpression>().GetChildren();
		auto part = make_uniq<AggregatePartial>();
		part->code = std::move(codes[j]);
		part->operation = op;
		part->column = args.empty() ? 0 : args.front()->Cast<BoundReferenceExpression>().Index();
		part->filtered = bool(aggregates[j]->Cast<BoundAggregateExpression>().GetFilter());
		auto type = args.empty() ? LogicalType::BIGINT : args.front()->GetReturnType();
		if (text) {
			if (part->filtered) {
				return nullptr;
			}
			if (type == LogicalType::VARCHAR && !result->shared_column.IsValid()) {
				result->shared_column = part->column;
			}
		} else if (shared) {
			if (part->filtered || type != LogicalType::BIGINT) {
				return nullptr;
			}
			if (!args.empty()) {
				if (result->shared_column.IsValid() && result->shared_column.GetIndex() != part->column) {
					return nullptr;
				}
				result->shared_column = part->column;
			}
		}
		part->partial.Initialize(context, {type});
		if (op == BigIntReduction::COUNT || op == BigIntReduction::HOST_COUNT_STAR) {
			ConstantVector::Reference(part->partial.data[0], Value::Numeric(type, int64_t(1)), count_t(1));
		}
		result->parts.push_back(std::move(part));
	}
	if (text && !result->shared_column.IsValid()) {
		return nullptr;
	}
	return result;
}
bool AggregateExperiment::Prepare(DataChunk &chunk, AggregateFilterDataSet &filters) {
	if (text_summary) {
		for (auto &part : parts) {
			part->selected = chunk.size();
			part->count = chunk.size();
			if (part->operation == BigIntReduction::HOST_COUNT_STAR) {
				continue;
			}
			if (part->partial.data[0].GetType() == LogicalType::VARCHAR) {
				auto n = part->PreparePartial(chunk);
				if (!n) {
					return false;
				}
				part->count = *n;
			} else {
				part->partial.data[0].Reference(chunk.data[part->column]);
				part->partial.CheckCardinality(chunk.size());
			}
		}
		return true;
	}
	if (shared_column.IsValid()) {
		auto &column = chunk.data[shared_column.GetIndex()];
		auto summary = parts.front()->code->Summarize(column);
		if (!summary) {
			return false;
		}
		for (auto &part : parts) {
			part->selected = chunk.size();
			int64_t value;
			switch (part->operation) {
			case BigIntReduction::HOST_COUNT_STAR:
				part->count = chunk.size();
				continue;
			case BigIntReduction::MIN:
				value = summary->minimum;
				break;
			case BigIntReduction::MAX:
				value = summary->maximum;
				break;
			case BigIntReduction::COUNT:
				value = NumericCast<int64_t>(summary->count);
				break;
			case BigIntReduction::SUM:
				value = summary->sum;
				break;
			default:
				return false;
			}
			auto count = part->Store(value);
			if (!count) {
				return false;
			}
			part->count = *count;
		}
		return true;
	}
	for (auto &filter : filters.filter_data) {
		filter->Select(chunk);
	}
	for (idx_t i = 0; i < parts.size(); i++) {
		auto &part = *parts[i];
		if (part.filtered) {
			part.filter = filters.GetFilterData(i);
		}
		part.selected = part.filter ? part.filter->selected_count : chunk.size();
		part.valid = 0;
	}
	// Pair adjacent sums only when both consume the same selected rows.
	for (bool counting : {false, true}) {
		for (idx_t i = 0; i < parts.size(); i++) {
			auto &part = parts[i];
			if ((part->code->operation == BigIntReduction::COUNT) != counting) {
				continue;
			}
			if (part->partial.data[0].GetType() == LogicalType::DOUBLE) {
				part->partial.data[0].Reference(chunk.data[part->column]);
				part->count = chunk.size();
				part->partial.CheckCardinality(part->count);
				continue;
			}
			if (part->operation == BigIntReduction::SUM && part->selected && i + 1 < parts.size()) {
				auto &a = *part, &b = *parts[i + 1];
				if (b.operation == BigIntReduction::SUM && a.code == b.code && a.filter == b.filter &&
				    chunk.data[a.column].GetType() == LogicalType::BIGINT &&
				    chunk.data[b.column].GetType() == LogicalType::BIGINT) {
					auto pair = [&](Vector &left, Vector &right) {
						int64_t x, y;
						if (!a.code->Pair(left, right, x, y)) {
							return false;
						}
						auto nx = a.Store(x), ny = b.Store(y);
						if (!nx || !ny) {
							return false;
						}
						a.count = *nx;
						b.count = *ny;
						a.valid = b.valid = a.selected;
						a.code->paired += a.selected;
						return true;
					};
					auto &left = chunk.data[a.column], &right = chunk.data[b.column];
					bool paired;
					if (a.filter && !a.filter->all_selected) {
						Vector l(left, a.filter->true_sel, a.selected), r(right, a.filter->true_sel, a.selected);
						paired = pair(l, r);
					} else {
						paired = pair(left, right);
					}
					if (paired) {
						++i;
						continue;
					}
				}
			}
			std::optional<idx_t> shared_count;
			if (counting) {
				for (auto &other : parts) {
					if (other->filter != part->filter || other->code->operation == BigIntReduction::COUNT ||
					    other->code->operation == BigIntReduction::HOST_COUNT_STAR) {
						continue;
					}
					auto &src = chunk.data[other->column];
					auto &dst = chunk.data[part->column];
					if (other->column == part->column ||
					    (src.GetVectorType() == VectorType::FLAT_VECTOR &&
					     dst.GetVectorType() == VectorType::FLAT_VECTOR && src.GetBufferRef() == dst.GetBufferRef())) {
						shared_count = other->valid;
						break;
					}
				}
			}
			auto n = part->PreparePartial(chunk, shared_count);
			if (!n) {
				return false;
			}
			part->count = *n;
		}
	}
	return true;
}
std::optional<BigIntReduction> AggregateExperiment::Describe(ClientContext &context,
                                                             const vector<unique_ptr<Expression>> &aggregates) {
	if (aggregates.size() != 1) {
		return std::nullopt;
	}
	auto result = DescribeMany(context, aggregates);
	return result.empty() ? std::nullopt : std::optional<BigIntReduction>(result.front());
}
vector<BigIntReduction> AggregateExperiment::DescribeMany(ClientContext &context,
                                                          const vector<unique_ptr<Expression>> &aggregates) {
	if (aggregates.size() > 8) {
		return {};
	}
	vector<BigIntReduction> result;
	bool compiled = false;
	for (auto &expr : aggregates) {
		auto op = DescribeOne(context, *expr);
		if (!op) {
			return {};
		}
		result.push_back(*op);
		compiled |= *op != BigIntReduction::HOST_COUNT_STAR;
	}
	if (!compiled && result.size() == 1) {
		result.front() = BigIntReduction::COUNT_STAR;
		return result;
	}
	return compiled ? result : vector<BigIntReduction> {};
}
static std::optional<BigIntReduction> DescribeOne(ClientContext &context, const Expression &expr) {
	auto &agg = expr.Cast<BoundAggregateExpression>();
	auto &args = agg.GetChildren();
	auto &fn = agg.Function();
	auto &name = fn.GetName();
	if (agg.IsDistinct() || agg.GetOrderBys() || agg.BindInfo() ||
	    (agg.GetFilter() &&
	     (agg.GetFilter()->GetReturnType() != LogicalType::BOOLEAN || agg.GetFilter()->IsVolatile() ||
	      !agg.GetFilter()->IsConsistent() || agg.GetFilter()->CanThrow()))) {
		return std::nullopt;
	}
	if (args.empty() && (name == "count_star" || name == "count") && agg.GetReturnType() == LogicalType::BIGINT) {
		auto builtin = GetBuiltinAggregateFunction(context, "count_star", {});
		if (SameCallbacks(fn, *builtin)) {
			return BigIntReduction::HOST_COUNT_STAR;
		}
		return std::nullopt;
	}
	BigIntReduction op;
	if (name == "sum" || name == "sum_no_overflow") {
		op = BigIntReduction::SUM;
	} else if (name == "min") {
		op = BigIntReduction::MIN;
	} else if (name == "max") {
		op = BigIntReduction::MAX;
	} else if (name == "count") {
		op = BigIntReduction::COUNT;
	} else {
		return std::nullopt;
	}
	if (args.size() != 1) {
		return std::nullopt;
	}
	auto &type = args.front()->GetReturnType();
	if (type != LogicalType::BIGINT && type != LogicalType::INTEGER && type != LogicalType::SMALLINT &&
	    type != LogicalType::TINYINT &&
	    !((op == BigIntReduction::MIN || op == BigIntReduction::MAX) &&
	      (type == LogicalType::DATE || type == LogicalType::VARCHAR))) {
		return std::nullopt;
	}
	auto result_type = op == BigIntReduction::SUM     ? LogicalType::HUGEINT
	                   : op == BigIntReduction::COUNT ? LogicalType::BIGINT
	                                                  : type;
	if (args.front()->GetExpressionClass() != ExpressionClass::BOUND_REF || agg.GetReturnType() != result_type) {
		return std::nullopt;
	}
	auto builtin = TryGetBuiltinAggregateFunction(context, name, {type});
	if (!builtin) {
		return std::nullopt;
	}
	if (name == "sum_no_overflow") {
		// Statistics replace the callbacks while retaining the original SUM definition.
		if (fn.GetDefinition() != GetBuiltinAggregateFunction(context, "sum", {type}) || !SameCallbacks(fn, *builtin)) {
			return std::nullopt;
		}
		return op;
	}
	if (fn.GetDefinition() != builtin) {
		return std::nullopt;
	}
	// MIN and MAX install type-specific callbacks at bind time.
	vector<unique_ptr<Expression>> children;
	children.push_back(args.front()->Copy());
	auto bound = FunctionBinder(context).BindAggregateFunction(builtin, std::move(children));
	auto &expected = bound->Function();
	if (!SameCallbacks(fn, expected)) {
		return std::nullopt;
	}
	return op;
}
shared_ptr<ClusteredReduction> ClusteredReduction::Bind(ClientContext &context,
                                                        const vector<AggregateObject> &aggregates,
                                                        const vector<LogicalType> &payload_types) {
	if (aggregates.size() >= 2 && aggregates.size() <= 4 && !payload_types.empty() &&
	    payload_types[0] == LogicalType::BOOLEAN) {
		shared_ptr<BigIntAggregateKernel> kernel;
		context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
			if (s.GetStateTag() != &AGGREGATE_TAG) {
				return;
			}
			auto &state = s.Cast<AggregateExperimentState>();
			if (!state.shared && state.codes.size() == 2 &&
			    state.codes[0]->operation == BigIntReduction::HOST_COUNT_STAR &&
			    state.codes[1]->operation == BigIntReduction::COUNT) {
				kernel = state.codes[1];
			}
		});
		if (!kernel) {
			return nullptr;
		}
		auto result = make_shared_ptr<ClusteredReduction>();
		for (auto &agg : aggregates) {
			if (agg.child_count || agg.IsDistinct() || agg.GetFunctionData() || agg.payload_size != sizeof(int64_t) ||
			    !agg.filter || agg.filter->GetExpressionClass() != ExpressionClass::BOUND_REF ||
			    !SameCallbacks(agg.function, *GetBuiltinAggregateFunction(context, "count_star", {}))) {
				return nullptr;
			}
			auto slot = agg.filter->Cast<BoundReferenceExpression>().Index();
			if (slot >= payload_types.size() || payload_types[slot] != LogicalType::BOOLEAN) {
				return nullptr;
			}
			result->count_filters.push_back(slot);
		}
		result->filtered = true;
		result->code = std::move(kernel);
		return result;
	}
	if (aggregates.size() <= 1 && payload_types.empty()) {
		shared_ptr<BigIntAggregateKernel> kernel;
		AggregateExperiment::Observer observe;
		context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
			if (s.GetStateTag() == &AGGREGATE_TAG) {
				auto &state = s.Cast<AggregateExperimentState>();
				if (state.group_operation == BigIntReduction::COUNT) {
					observe = state.observe_groups;
				}
				if (!state.shared && state.codes.size() == 2 &&
				    state.codes[0]->operation == BigIntReduction::HOST_COUNT_STAR &&
				    state.codes[1]->operation == BigIntReduction::COUNT) {
					kernel = state.codes[1];
				}
			}
		});
		if (!kernel && !observe) {
			return nullptr;
		}
		auto result = make_shared_ptr<ClusteredReduction>();
		result->observe = std::move(observe);
		if (aggregates.empty()) {
			result->distinct_keys = true;
			result->code = std::move(kernel);
			return result;
		}
		const auto &agg = aggregates[0];
		if (agg.filter || agg.child_count || agg.IsDistinct() || agg.GetFunctionData() ||
		    !agg.function.GetStateClusterUpdateCallback() ||
		    !SameCallbacks(agg.function, *GetBuiltinAggregateFunction(context, "count_star", {}))) {
			return nullptr;
		}
		result->star_only = true;
		result->code = std::move(kernel);
		if (!result->code) {
			return result;
		}
		result->partial.Initialize(context, {LogicalType::BIGINT});
		// COUNT(*) uses the total lane of the compiled count kernel. Every row participates.
		auto writer = FlatVector::Writer<int64_t>(result->partial.data[0], STANDARD_VECTOR_SIZE);
		for (idx_t j = 0; j < STANDARD_VECTOR_SIZE; j++) {
			writer.WriteValue(1);
		}
		return result;
	}
	if (aggregates.size() != 2 || aggregates[0].filter) {
		return nullptr;
	}
	bool filtered = bool(aggregates[1].filter);
	if (payload_types.size() != (filtered ? 2 : 1) || payload_types[0] != LogicalType::BIGINT ||
	    aggregates[0].child_count != 0 || aggregates[1].child_count != 1) {
		return nullptr;
	}
	shared_ptr<BigIntAggregateKernel> kernel;
	AggregateExperiment::Observer observe;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &AGGREGATE_TAG) {
			auto &state = s.Cast<AggregateExperimentState>();
			if (!state.group_operation ||
			    *state.group_operation ==
			        (aggregates[1].function.GetName() == "count" ? BigIntReduction::COUNT : BigIntReduction::SUM)) {
				observe = state.observe_groups;
			}
			if (!state.shared && state.codes.size() == 2 &&
			    state.codes[0]->operation == BigIntReduction::HOST_COUNT_STAR &&
			    (state.codes[1]->operation == BigIntReduction::SUM ||
			     state.codes[1]->operation == BigIntReduction::COUNT)) {
				kernel = state.codes[1];
			}
		}
	});
	if (filtered && (!kernel || payload_types[1] != LogicalType::BOOLEAN ||
	                 aggregates[1].filter->GetExpressionClass() != ExpressionClass::BOUND_REF ||
	                 aggregates[1].filter->Cast<BoundReferenceExpression>().Index() != 1)) {
		return nullptr;
	}
	if (!kernel && !observe) {
		return nullptr;
	}
	for (auto &agg : aggregates) {
		if (agg.GetFunctionData() || agg.IsDistinct() || !agg.function.GetStateClusterUpdateCallback()) {
			return nullptr;
		}
	}
	auto &fn = aggregates[1].function;
	auto &name = fn.GetName();
	bool counting = kernel ? kernel->operation == BigIntReduction::COUNT : name == "count";
	if ((counting ? name != "count" : (name != "sum" && name != "sum_no_overflow")) ||
	    !SameCallbacks(aggregates[0].function, *GetBuiltinAggregateFunction(context, "count_star", {})) ||
	    fn.GetDefinition() != GetBuiltinAggregateFunction(context, counting ? "count" : "sum", {LogicalType::BIGINT}) ||
	    !SameCallbacks(fn, *GetBuiltinAggregateFunction(context, name, {LogicalType::BIGINT}))) {
		return nullptr;
	}
	auto result = make_shared_ptr<ClusteredReduction>();
	result->observe = std::move(observe);
	result->filtered = filtered;
	result->code = std::move(kernel);
	result->partial.Initialize(context, {LogicalType::BIGINT});
	if (counting) {
		ConstantVector::Reference(result->partial.data[0], Value::BIGINT(1), count_t(1));
	}
	return result;
}

shared_ptr<BigIntAggregateKernel> AggregateExperiment::BindGrouped(ClientContext &context,
                                                                   const vector<unique_ptr<Expression>> &aggregates) {
	if (aggregates.size() != 1 || !KeyExperiment::Capture(context)) {
		return nullptr;
	}
	auto &agg = aggregates[0]->Cast<BoundAggregateExpression>();
	if (agg.GetFilter() || agg.GetChildren().size() != 1 ||
	    agg.GetChildren()[0]->GetReturnType() != LogicalType::BIGINT) {
		return nullptr;
	}
	auto bound = Bind(context, aggregates);
	if (!bound || bound->parts.front()->code->operation == BigIntReduction::COUNT) {
		return nullptr;
	}
	return bound->parts.front()->code;
}

} // namespace selfevol
} // namespace duckdb
