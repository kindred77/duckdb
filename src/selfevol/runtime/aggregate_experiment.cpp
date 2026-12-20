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
#include "duckdb/selfevol/runtime/nullable_input.hpp"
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
static std::optional<idx_t> TextExtreme(AggregatePartial &part, const Vector &source) {
	using Strings = NullableInput<string_t, LogicalTypeId::VARCHAR>;
	if (source.GetVectorType() != VectorType::DICTIONARY_VECTOR || DictionaryVector::Child(source).size() > 64) {
		return std::nullopt;
	}
	auto view = Strings::TryBorrowIndexed(source, source.size());
	if (!view) {
		return std::nullopt;
	}
	auto mask = part.code->Present(array_ptr<const sel_t>(view->indices, source.size()));
	if (!mask) {
		return std::nullopt;
	}
	auto &child = DictionaryVector::Child(source);
	auto values = child.Values<string_t>();
	optional_idx best;
	for (auto item : values) {
		if (!item.IsValid() || !(*mask & (uint64_t(1) << item.GetIndex()))) {
			continue;
		}
		if (!best.IsValid() ||
		    (part.operation == BigIntReduction::MIN ? item.GetValue() < values[best.GetIndex()].GetValue()
		                                            : item.GetValue() > values[best.GetIndex()].GetValue())) {
			best = item.GetIndex();
		}
	}
	if (!best.IsValid()) {
		return std::nullopt;
	}
	part.partial.data[0].Reference(child.GetValue(best.GetIndex()), count_t(1));
	part.partial.CheckCardinality(1);
	return 1;
}

std::optional<idx_t> AggregatePartial::PreparePartial(DataChunk &chunk, std::optional<idx_t> shared_count) {
	if (!selected || code->operation == BigIntReduction::HOST_COUNT_STAR ||
	    code->operation == BigIntReduction::COUNT_STAR) {
		return selected;
	}
	if (partial.data[0].GetType() == LogicalType::VARCHAR) {
		if (filter && !filter->all_selected) {
			Vector slice(chunk.data[column], filter->true_sel, selected);
			return TextExtreme(*this, slice);
		}
		return TextExtreme(*this, chunk.data[column]);
	}
	auto compute = [&](Vector &source) {
		if (source.GetType() == LogicalType::BIGINT) {
			return code->Partial(source, valid);
		}
		Vector widened(LogicalType::BIGINT, selected);
		if (source.GetType() == LogicalType::DATE) {
			auto writer = FlatVector::Writer<int64_t>(widened, selected);
			for (auto date : source.Values<date_t>()) {
				if (date.IsValid()) {
					writer.WriteValue(date.GetValue().days);
				} else {
					writer.WriteNull();
				}
			}
		} else {
			VectorOperations::DefaultCast(source, widened, selected);
		}
		return code->Partial(widened, valid);
	};
	std::optional<int64_t> value;
	if (shared_count) {
		value = NumericCast<int64_t>(*shared_count);
	} else if (filter && !filter->all_selected) {
		Vector slice(chunk.data[column], filter->true_sel, selected);
		value = compute(slice);
	} else {
		auto &source = chunk.data[column];
		value = compute(source);
	}
	if (!value) {
		return std::nullopt;
	}
	return Store(*value);
}
std::optional<idx_t> AggregatePartial::Store(int64_t value) {
	// COUNT consumes one non-null constant run of exactly the valid input cardinality.
	auto count = operation == BigIntReduction::COUNT ? NumericCast<idx_t>(value) : 1;
	if (count > selected) {
		throw InternalException("Invalid aggregate partial count");
	}
	if (count) {
		if (operation == BigIntReduction::COUNT) {
			partial.data[0].BufferMutable().SetVectorSize(count);
		} else if (partial.data[0].GetType() == LogicalType::DATE) {
			partial.data[0].Reference(Value::DATE(date_t(NumericCast<int32_t>(value))), count_t(1));
		} else if (partial.data[0].GetType() != LogicalType::BIGINT) {
			auto typed = Value::BIGINT(value).DefaultTryCastAs(partial.data[0].GetType());
			if (!typed) {
				return std::nullopt;
			}
			partial.data[0].Reference(*typed, count_t(1));
		} else {
			auto writer = FlatVector::Writer<int64_t>(partial.data[0], 1);
			writer.WriteValue(value);
		}
		partial.CheckCardinality(count);
	}
	return count;
}
// Validate the full batch before updating any group. NULL predicates contribute zero.
bool ClusteredReduction::TryFilteredCounts(const Vector &addresses, const DataChunk &payload,
                                           const unsafe_vector<idx_t> &filter, idx_t count) {
	if (!code || count_filters.empty() || count_filters.size() != filter.size() || !count ||
	    count > STANDARD_VECTOR_SIZE || addresses.size() < count || payload.size() != count) {
		return false;
	}
	uint8_t masks[STANDARD_VECTOR_SIZE] = {};
	for (idx_t k = 0; k < filter.size(); k++) {
		auto col = count_filters[k];
		if (filter[k] != k || col >= payload.ColumnCount() || payload.data[col].GetType() != LogicalType::BOOLEAN ||
		    payload.data[col].size() != count) {
			return false;
		}
		auto values = payload.data[col].Values<bool>();
		if (values.CanHaveNull()) {
			for (idx_t j = 0; j < count; j++) {
				masks[j] |= uint8_t((values[j].IsValid() && values[j].GetValue()) << k);
			}
		} else {
			for (idx_t j = 0; j < count; j++) {
				masks[j] |= uint8_t(values[j].GetValue() << k);
			}
		}
	}
	auto addr = addresses.Values<uintptr_t>();
	for (idx_t j = 0; j < count; j++) {
		auto bits = uint32_t(masks[j]);
		while (bits) {
			auto k = CountZeros<uint64_t>::Trailing(bits);
			auto slot = reinterpret_cast<data_ptr_t>(addr[j].GetValue()) + k * sizeof(uint64_t);
			Store<uint64_t>(Load<uint64_t>(slot) + 1, slot);
			bits &= bits - 1;
		}
	}
	code->accepted += count;
	code->filtered_rows += count;
	return true;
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

bool ClusteredReduction::CanPackKeys(const DataChunk &keys) {
	if (keys.ColumnCount() > 3) {
		return false;
	}
	for (idx_t col = 0; col < keys.ColumnCount(); col++) {
		auto &key = keys.data[col];
		const bool narrow = keys.ColumnCount() == 3 && col < 2;
		if (key.GetVectorType() == VectorType::DICTIONARY_VECTOR) {
			if (narrow && DictionaryVector::Child(key).size() > 65536) {
				return false;
			}
			continue;
		}
		switch (key.GetType().id()) {
		case LogicalTypeId::BIGINT:
			if (keys.ColumnCount() != 1 && (col != 1 || keys.ColumnCount() != 2)) {
				return false;
			}
			continue;
		case LogicalTypeId::DATE:
		case LogicalTypeId::INTEGER:
		case LogicalTypeId::UINTEGER:
			if (narrow) {
				return false;
			}
			break;
		case LogicalTypeId::TINYINT:
		case LogicalTypeId::SMALLINT:
		case LogicalTypeId::UTINYINT:
			break;
		default:
			return false;
		}
		if (key.Validity().CanHaveNull()) {
			return false;
		}
	}
	return true;
}

static inline void StoreLane(uint64_t &token, uint32_t lane, idx_t shift) {
	token = shift ? token | (uint64_t(lane) << shift) : lane;
	if (shift == 16) {
		// Retain the middle lane while mixing it into the bucket index.
		token ^= (lane * 131U) & 65535U;
	}
}

template <class T>
static void PackLane(const Vector &key, array_ptr<uint64_t> tokens, idx_t shift) {
	for (auto entry : key.Values<T>()) {
		auto j = entry.GetIndex();
		auto lane = sizeof(T) <= 2 ? static_cast<uint16_t>(entry.GetValue()) : static_cast<uint32_t>(entry.GetValue());
		StoreLane(tokens[j], lane, shift);
	}
}

static bool PackBigInt(const Vector &key, array_ptr<uint64_t> tokens, idx_t shift) {
	if (!shift && key.GetVectorType() == VectorType::FLAT_VECTOR &&
	    FlatVector::Validity(key).CheckAllValid(key.size())) {
		for (auto entry : key.Values<int64_t>()) {
			tokens[entry.GetIndex()] = static_cast<uint64_t>(entry.GetValue());
		}
		return true;
	}
	// Reserve one code for NULL. A real key at that code sends the entire batch to the native table.
	for (auto entry : key.Values<int64_t>()) {
		auto j = entry.GetIndex();
		if (!shift) {
			if (entry.IsValid() && entry.GetValue() == INT64_MIN) {
				return false;
			}
			tokens[j] = static_cast<uint64_t>(entry.IsValid() ? entry.GetValue() : INT64_MIN);
		} else {
			if (entry.IsValid() && (entry.GetValue() <= INT32_MIN || entry.GetValue() > INT32_MAX)) {
				return false;
			}
			auto lane = static_cast<uint32_t>(entry.IsValid() ? entry.GetValue() : INT32_MIN);
			tokens[j] |= uint64_t(lane) << shift;
		}
	}
	return true;
}

// A dictionary index identifies one value within a batch. Flat keys require a collision check.
// Cache only the most recent representative per bucket. Collisions remain separate native rows.
template <class T>
static idx_t CompactIntegerCounts(const Vector &input, sel_t *representatives, GroupScratch &scratch) {
	constexpr idx_t buckets = 512;
	sel_t index[buckets] = {};
	sel_t missing = 0;
	auto values = input.Values<T>();
	idx_t count = 0;
	scratch.slots.resize(input.size());
	for (auto entry : values) {
		auto &slot = entry.IsValid() ? index[uint64_t(entry.GetValue()) & (buckets - 1)] : missing;
		if (slot && (!entry.IsValid() || values[representatives[slot - 1]].GetValue() == entry.GetValue())) {
			scratch.slots[slot - 1]++;
			continue;
		}
		representatives[count] = entry.GetIndex();
		scratch.slots[count] = 1;
		scratch.active[count] = count;
		slot = ++count;
	}
	return count;
}

bool ClusteredReduction::PrepareKeys(Allocator &allocator, DataChunk &keys, DataChunk &payload,
                                     optional_ptr<Vector> hashes) {
	auto n = keys.size();
	if (!n || n > STANDARD_VECTOR_SIZE || (!distinct_keys && payload.size() != n) ||
	    payload.ColumnCount() != (star_only || distinct_keys ? 0 : 1) || !keys.ColumnCount() ||
	    keys.ColumnCount() > ((star_only || distinct_keys) ? 3 : 2)) {
		return false;
	}
	if (skip_compaction) {
		skip_compaction--;
		return false;
	}
	if ((star_only || distinct_keys) && !hashes && keys.ColumnCount() == 1 && n >= 128 && n <= 4095 &&
	    (keys.data[0].GetType() == LogicalType::BIGINT || keys.data[0].GetType() == LogicalType::INTEGER)) {
		sel_t reps[STANDARD_VECTOR_SIZE];
		auto &key = keys.data[0];
		auto count = key.GetType() == LogicalType::BIGINT ? CompactIntegerCounts<int64_t>(key, reps, scratch)
		                                                  : CompactIntegerCounts<int32_t>(key, reps, scratch);
		if (count * 4 > n * 3) {
			std::fill(scratch.slots.begin(), scratch.slots.end(), 0);
			scratch.used = 0;
			skip_compaction = 31;
			return false;
		}
		if (!compact.ColumnCount()) {
			compact.Initialize(allocator, keys.GetTypes());
		} else {
			compact.Reset();
		}
		SelectionVector selection(reps, n);
		keys.Copy(compact, selection, count);
		scratch.used = count;
		if (distinct_keys) {
			std::fill(scratch.slots.begin(), scratch.slots.end(), 0);
			scratch.used = 0;
		}
		return true;
	}
	// For paired SUM keys, reuse resolved native slots instead of building a second batch-local hash table.
	if (keys.ColumnCount() == 2 && code->operation == BigIntReduction::SUM) {
		return false;
	}
	// A single dense dictionary already has stable slots in the native table.
	if (keys.ColumnCount() == 1 && keys.data[0].GetVectorType() == VectorType::DICTIONARY_VECTOR &&
	    DictionaryVector::Child(keys.data[0]).size() <= 256 && code->operation == BigIntReduction::SUM) {
		return false;
	}
	uint64_t tokens[STANDARD_VECTOR_SIZE];
	bool encoded = !hashes;
	if (!hashes && (star_only || distinct_keys) && keys.ColumnCount() == 3 &&
	    keys.data[0].GetVectorType() == VectorType::DICTIONARY_VECTOR &&
	    keys.data[1].GetVectorType() == VectorType::DICTIONARY_VECTOR &&
	    keys.data[2].GetVectorType() == VectorType::FLAT_VECTOR && keys.data[2].GetType() == LogicalType::INTEGER) {
		auto &first = DictionaryVector::SelVector(keys.data[0]);
		auto &second = DictionaryVector::SelVector(keys.data[1]);
		for (auto entry : keys.data[2].Values<int32_t>()) {
			auto j = entry.GetIndex();
			uint64_t lane = static_cast<uint32_t>(entry.GetValue());
			tokens[j] = (lane << 32) | first.get_index(j);
			StoreLane(tokens[j], second.get_index(j), 16);
		}
	} else if (!hashes && (star_only || distinct_keys)) {
		// Use either two 32-bit lanes or a 16/16/32 layout.
		for (idx_t col = 0; col < keys.ColumnCount(); col++) {
			auto &key = keys.data[col];
			const idx_t shift = keys.ColumnCount() == 3 ? col * 16 : col * 32;
			if (key.GetVectorType() == VectorType::DICTIONARY_VECTOR) {
				auto &sel = DictionaryVector::SelVector(key);
				for (idx_t j = 0; j < n; j++) {
					auto lane = sel.get_index(j);
					StoreLane(tokens[j], lane, shift);
				}
				continue;
			}
			switch (key.GetType().id()) {
			case LogicalTypeId::BIGINT:
				if (!PackBigInt(key, {tokens, n}, shift)) {
					return false;
				}
				break;
			case LogicalTypeId::INTEGER:
				PackLane<int32_t>(key, {tokens, n}, shift);
				break;
			case LogicalTypeId::TINYINT:
				PackLane<int8_t>(key, {tokens, n}, shift);
				break;
			case LogicalTypeId::SMALLINT:
				PackLane<int16_t>(key, {tokens, n}, shift);
				break;
			case LogicalTypeId::UTINYINT:
				PackLane<uint8_t>(key, {tokens, n}, shift);
				break;
			case LogicalTypeId::UINTEGER:
				PackLane<uint32_t>(key, {tokens, n}, shift);
				break;
			case LogicalTypeId::DATE:
				for (auto entry : key.Values<date_t>()) {
					auto j = entry.GetIndex();
					auto lane = static_cast<uint32_t>(entry.GetValue().days);
					StoreLane(tokens[j], lane, shift);
				}
				break;
			default:
				return false;
			}
		}
	} else if (hashes) {
		auto values = hashes->Values<hash_t>();
		for (auto value : values) {
			if (!value.IsValid()) {
				return false;
			}
			tokens[value.GetIndex()] = value.GetValue();
		}
	} else {
		for (auto &column : keys.data) {
			if (column.GetType() != LogicalType::VARCHAR) {
				return false;
			}
			encoded &= column.GetVectorType() == VectorType::DICTIONARY_VECTOR;
		}
		if (encoded) {
			auto &first = DictionaryVector::SelVector(keys.data[0]);
			for (idx_t j = 0; j < n; j++) {
				tokens[j] = first.get_index(j);
			}
			if (keys.ColumnCount() == 2) {
				auto &second = DictionaryVector::SelVector(keys.data[1]);
				for (idx_t j = 0; j < n; j++) {
					tokens[j] |= uint64_t(second.get_index(j)) << 32;
				}
			}
		} else {
			for (idx_t col = 0; col < keys.ColumnCount(); col++) {
				auto values = keys.data[col].Values<string_t>();
				for (auto item : values) {
					auto j = item.GetIndex();
					auto hash = item.IsValid() ? Hash(item.GetValue()) : 0;
					tokens[j] = col ? CombineHash(Hash(tokens[j]), hash) : hash;
				}
			}
		}
	}
	sel_t reps[STANDARD_VECTOR_SIZE], ids[STANDARD_VECTOR_SIZE];
	auto count = code->ProbeGroups({tokens, n}, {reps, n}, {ids, n});
	if (!count || count > n) {
		return false;
	}
	for (idx_t j = 0; j < n; j++) {
		if (ids[j] >= count || reps[ids[j]] > j || tokens[j] != tokens[reps[ids[j]]]) {
			throw InternalException("Invalid group representative");
		}
	}
	// Nearly unique batches cannot repay key validation, copying and a second hash lookup.
	if ((star_only || distinct_keys) && n >= 128 && count * 8 > n * 7) {
		skip_compaction = 31;
		return false;
	}
	if (hashes && count < n) {
		SelectionVector same(STANDARD_VECTOR_SIZE), equal(STANDARD_VECTOR_SIZE);
		for (idx_t j = 0; j < n; j++) {
			same.set_index(j, reps[ids[j]]);
		}
		for (auto &column : keys.data) {
			Vector peers(column, same, n);
			if (VectorOperations::NotDistinctFrom(column, peers, nullptr, n, &equal, nullptr) != n) {
				return false;
			}
		}
	} else if (!hashes && !encoded) {
		for (auto &column : keys.data) {
			auto values = column.Values<string_t>();
			for (auto item : values) {
				auto other = values[reps[ids[item.GetIndex()]]];
				if (item.IsValid() != other.IsValid() || (item.IsValid() && item.GetValue() != other.GetValue())) {
					return false;
				}
			}
		}
	}
	if (!compact.ColumnCount()) {
		compact.Initialize(allocator, keys.GetTypes());
	} else {
		compact.Reset();
	}
	SelectionVector selection(reps, n);
	// Copy the selected values so the chunk cannot retain a stack-backed selection.
	keys.Copy(compact, selection, count);
	if (distinct_keys) {
		return true;
	}
	scratch.slots.resize(count);
	if (star_only) {
		Vector rows(LogicalType::BIGINT, 0);
		rows.Slice(partial.data[0], 0, n);
		return code->Group(rows, ids, nullptr, scratch);
	}
	if (code->Group(payload.data[0], ids, nullptr, scratch)) {
		return true;
	}
	if (payload.data[0].GetVectorType() == VectorType::FLAT_VECTOR) {
		return false;
	}
	Vector flat(LogicalType::BIGINT, n);
	auto values = payload.data[0].Values<int64_t>();
	{
		auto writer = FlatVector::Writer<int64_t>(flat, n);
		for (auto value : values) {
			if (value.IsValid()) {
				writer.WriteValue(value.GetValue());
			} else {
				writer.WriteNull();
			}
		}
	}
	return code->Group(flat, ids, nullptr, scratch);
}
bool ClusteredReduction::Scatter(RowOperationsState &state, vector<AggregateObject> &aggregates, DataChunk &payload,
                                 idx_t capacity, const sel_t *dictionary, const uint64_t *slots,
                                 const std::function<data_ptr_t(idx_t)> &address,
                                 optional_ptr<AggregateFilterData> filter) {
	if (!capacity || capacity > (1 << 18) || filtered != bool(filter) ||
	    payload.ColumnCount() != (star_only  ? 0
	                              : filtered ? 2
	                                         : 1) ||
	    (!payload.size() || (payload.size() < 64 && !dictionary))) {
		return false;
	}
	if (scratch.slots.size() != capacity) {
		scratch.slots.resize(capacity);
	}
	if (star_only) {
		if (!dictionary || payload.size() > STANDARD_VECTOR_SIZE) {
			return false;
		}
		Vector rows(LogicalType::BIGINT, 0);
		rows.Slice(partial.data[0], 0, payload.size());
		if (!code->Group(rows, dictionary, slots, scratch)) {
			return false;
		}
		return Flush(state, aggregates, payload, address);
	}
	auto &input = payload.data[0];
	if (filter && !filter->all_selected) {
		if (input.GetVectorType() != VectorType::FLAT_VECTOR) {
			return false;
		}
		ValidityMask allowed;
		allowed.Initialize(payload.size());
		allowed.SetAllInvalid(payload.size());
		for (idx_t j = 0; j < filter->selected_count; j++) {
			auto row = filter->true_sel.get_index(j);
			if (row >= payload.size()) {
				return false;
			}
			allowed.SetValid(row);
		}
		allowed.Combine(FlatVector::Validity(input), payload.size());
		Vector conditional(LogicalType::BIGINT, 0);
		conditional.Slice(input, 0, payload.size());
		FlatVector::SetValidity(conditional, allowed);
		if (!code->Group(conditional, dictionary, slots, scratch)) {
			return false;
		}
	} else if (!code->Group(input, dictionary, slots, scratch)) {
		return false;
	}
	return Flush(state, aggregates, payload, address);
}
bool ClusteredReduction::Flush(RowOperationsState &state, vector<AggregateObject> &aggregates, DataChunk &payload,
                               const std::function<data_ptr_t(idx_t)> &address) {
	idx_t writes = 0;
	auto counting = code->operation == BigIntReduction::COUNT;
	if (!counting) {
		for (idx_t i = 0; i < scratch.used; i++) {
			writes += ((scratch.slots[scratch.active[i]] >> 12) & 4095) != 0;
		}
	}
	for (idx_t i = 0; i < scratch.used; i++) {
		auto id = scratch.active[i];
		auto packed = scratch.slots[id];
		auto target = address(id);
		ClusteredAggr run;
		run.SetSingleRun(target, packed & 4095);
		RowOperations::UpdateStates(state, aggregates[0], targets, payload, 0, run);
		if (counting) {
			auto valid = star_only ? 0 : (packed >> 12) & 4095;
			if (valid) {
				ClusteredAggr present;
				present.SetSingleRun(target + aggregates[0].payload_size, valid);
				partial.data[0].BufferMutable().SetVectorSize(valid);
				partial.CheckCardinality(valid);
				RowOperations::UpdateStates(state, aggregates[1], targets, partial, 0, present);
			}
			scratch.slots[id] = 0;
		}
	}
	if (!counting) {
		{
			auto values = FlatVector::Writer<int64_t>(partial.data[0], writes);
			auto groups = FlatVector::Writer<data_ptr_t>(targets, writes);
			for (idx_t i = 0; i < scratch.used; i++) {
				auto id = scratch.active[i];
				auto packed = scratch.slots[id];
				scratch.slots[id] = 0;
				if ((packed >> 12) & 4095) {
					values.WriteValue(static_cast<int64_t>(packed) >> 24);
					groups.WriteValue(address(id) + aggregates[0].payload_size);
				}
			}
		}
		if (writes) {
			partial.CheckCardinality(writes);
			RowOperations::UpdateStates(state, aggregates[1], targets, partial, 0);
		}
	}
	code->accepted += payload.size();
	code->grouped += payload.size();
	return true;
}
bool ClusteredReduction::Update(RowOperationsState &state, vector<AggregateObject> &aggregates, Vector &addresses,
                                DataChunk &payload, const ClusteredAggr &clustered) {
	auto n = clustered.runs().size();
	int64_t sums[ClusteredAggr::MAX_RUNS];
	if (!n || n > ClusteredAggr::MAX_RUNS || payload.ColumnCount() != 1 ||
	    !code->PartialRuns(payload.data[0], clustered, array_ptr<int64_t>(sums, n))) {
		return false;
	}
	// All groups must succeed before modifying any host state.
	if (code->operation == BigIntReduction::COUNT) {
		auto runs = clustered.runs();
		for (idx_t i = 0; i < n; i++) {
			if (sums[i] < 0 || static_cast<idx_t>(sums[i]) > runs[i].count) {
				throw InternalException("Invalid clustered count");
			}
		}
		RowOperations::UpdateStates(state, aggregates[0], addresses, payload, 0, clustered);
		for (idx_t i = 0; i < n; i++) {
			if (!sums[i]) {
				continue;
			}
			auto count = NumericCast<idx_t>(sums[i]);
			ClusteredAggr valid;
			valid.SetSingleRun(runs[i].state + aggregates[0].payload_size, count);
			partial.data[0].BufferMutable().SetVectorSize(count);
			partial.CheckCardinality(count);
			RowOperations::UpdateStates(state, aggregates[1], addresses, partial, 0, valid);
		}
		code->accepted += payload.size();
		return true;
	}
	{
		auto values = FlatVector::Writer<int64_t>(partial.data[0], n);
		auto groups = FlatVector::Writer<data_ptr_t>(targets, n);
		idx_t pos = 0;
		for (auto &run : clustered.runs()) {
			values.WriteValue(sums[pos++]);
			groups.WriteValue(run.state + aggregates[0].payload_size);
		}
	}
	partial.CheckCardinality(n);
	RowOperations::UpdateStates(state, aggregates[0], addresses, payload, 0, clustered);
	RowOperations::UpdateStates(state, aggregates[1], targets, partial, 0);
	code->accepted += payload.size();
	return true;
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

// Only associative integer reductions. The host table still owns combine, finalize and NULL groups.
bool AggregateExperiment::CollapseGroups(BigIntAggregateKernel &code, DataChunk &keys, idx_t key_index,
                                         DataChunk &payload) {
	auto n = keys.size();
	if (n < 3 || n > STANDARD_VECTOR_SIZE || payload.ColumnCount() != 1 || payload.size() != n ||
	    payload.data[0].GetType() != LogicalType::BIGINT) {
		return false;
	}
	auto &key = keys.data[key_index];
	switch (key.GetType().id()) {
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
		break;
	default:
		return false;
	}
	Vector encoded(LogicalType::BIGINT, n);
	if (key.GetType() == LogicalType::BIGINT) {
		encoded.Reference(key);
	} else {
		VectorOperations::DefaultCast(key, encoded, n);
	}
	auto distinct = KeyExperiment::Encode(encoded);
	if (!distinct || distinct > 64) {
		return false;
	}
	auto &ids = DictionaryVector::SelVector(encoded);
	idx_t ends[64] = {};
	for (idx_t i = 0; i < n; i++) {
		ends[ids.get_index(i)]++;
	}
	for (idx_t i = 1; i < distinct; i++) {
		ends[i] += ends[i - 1];
	}
	SelectionVector permutation(n), first(distinct);
	for (idx_t i = n; i > 0; i--) {
		auto id = ids.get_index(i - 1);
		permutation.set_index(--ends[id], NumericCast<sel_t>(i - 1));
	}
	int64_t results[64];
	for (idx_t i = 0; i < distinct; i++) {
		auto start = ends[i];
		auto size = (i + 1 == distinct ? n : ends[i + 1]) - start;
		first.set_index(i, permutation.get_index(start));
		SelectionVector run(permutation.data() + start, size);
		Vector input(payload.data[0], run, size);
		auto result = code.Partial(input);
		if (!result) {
			return false;
		}
		results[i] = *result;
	}
	Vector reduced(LogicalType::BIGINT, distinct);
	{
		auto writer = FlatVector::Writer<int64_t>(reduced, distinct);
		for (idx_t i = 0; i < distinct; i++) {
			writer.WriteValue(results[i]);
		}
	}
	keys.Slice(first, distinct);
	keys.CheckCardinality(distinct);
	payload.data[0].Reference(reduced);
	payload.CheckCardinality(distinct);
	return true;
}
namespace {
constexpr const char *KEY_NAME = "selfevol.experimental_keys.v1";
const char KEY_TAG = 0;
class KeyState final : public ClientContextState {
public:
	const void *GetStateTag() const override {
		return &KEY_TAG;
	}
	shared_ptr<KeyExperiment> metrics = make_shared_ptr<KeyExperiment>();
};
} // namespace
shared_ptr<KeyExperiment> KeyExperiment::Enable(ClientContext &context) {
	auto state = make_shared_ptr<KeyState>();
	if (context.GetContext().GetRegisteredState().GetOrInsert(KEY_NAME, state) != state) {
		throw InvalidInputException("Duplicate key experiment");
	}
	return state->metrics;
}
void KeyExperiment::Disable(ClientContext &context) {
	context.GetContext().GetRegisteredState().RemoveIf(
	    KEY_NAME, [](ClientContextState &s) { return s.GetStateTag() == &KEY_TAG; });
}
shared_ptr<KeyExperiment> KeyExperiment::Capture(ClientContext &context) {
	shared_ptr<KeyExperiment> metrics;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &KEY_TAG) {
			metrics = s.Cast<KeyState>().metrics;
		}
	});
	return metrics;
}
idx_t KeyExperiment::Encode(Vector &column) {
	auto n = column.size();
	if (column.GetType() != LogicalType::BIGINT || column.GetVectorType() != VectorType::FLAT_VECTOR || n < 3 ||
	    n > STANDARD_VECTOR_SIZE) {
		return 0;
	}
	constexpr idx_t LIMIT = 256;
	unordered_map<int64_t, idx_t> index;
	int64_t keys[LIMIT];
	optional_idx null_id;
	idx_t count = 0;
	SelectionVector ids(n);
	auto values = column.Values<int64_t>();
	for (idx_t row = 0; row < n; row++) {
		auto entry = values[row];
		idx_t id;
		if (!entry.IsValid()) {
			if (!null_id.IsValid()) {
				null_id = count++;
			}
			id = null_id.GetIndex();
		} else {
			auto inserted = index.emplace(entry.GetValue(), count);
			if (inserted.second) {
				count++;
			}
			id = inserted.first->second;
		}
		if (count > LIMIT || count * 2 >= n) {
			return 0;
		}
		if (entry.IsValid()) {
			keys[id] = entry.GetValue();
		}
		ids.set_index(row, NumericCast<sel_t>(id));
	}
	Vector child(LogicalType::BIGINT, count);
	{
		auto writer = FlatVector::Writer<int64_t>(child, count);
		for (idx_t j = 0; j < count; j++) {
			if (null_id.IsValid() && j == null_id.GetIndex()) {
				writer.WriteNull();
			} else {
				writer.WriteValue(keys[j]);
			}
		}
	}
	// A fresh, anonymous dictionary prevents address reuse across batches.
	column.Dictionary(child, count, ids, n);
	return count;
}
} // namespace selfevol
} // namespace duckdb
