#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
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
};
} // namespace

void AggregateExperiment::Enable(ClientContext &context, shared_ptr<BigIntAggregateKernel> code) {
	EnableMany(context, {std::move(code)});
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
void AggregateExperiment::Disable(ClientContext &context) {
	context.GetContext().GetRegisteredState().RemoveIf(
	    AGGREGATE_KEY, [](ClientContextState &s) { return s.GetStateTag() == &AGGREGATE_TAG; });
}
static std::optional<BigIntReduction> DescribeOne(ClientContext &context, const Expression &expr);

unique_ptr<AggregateExperiment> AggregateExperiment::Bind(ClientContext &context,
                                                          const vector<unique_ptr<Expression>> &aggregates) {
	if (aggregates.empty() || aggregates.size() > 8) {
		return nullptr;
	}
	vector<shared_ptr<BigIntAggregateKernel>> codes;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &AGGREGATE_TAG) {
			codes = s.Cast<AggregateExperimentState>().codes;
		}
	});
	if (codes.size() != aggregates.size()) {
		return nullptr;
	}
	auto operations = DescribeMany(context, aggregates);
	if (operations.size() != codes.size()) {
		return nullptr;
	}
	auto result = make_uniq<AggregateExperiment>();
	for (idx_t j = 0; j < codes.size(); j++) {
		auto op = operations[j];
		if (op != codes[j]->operation) {
			return nullptr;
		}
		auto &args = aggregates[j]->Cast<BoundAggregateExpression>().GetChildren();
		auto part = make_uniq<AggregatePartial>();
		part->code = std::move(codes[j]);
		part->column = args.empty() ? 0 : args.front()->Cast<BoundReferenceExpression>().Index();
		part->partial.Initialize(context, {LogicalType::BIGINT});
		if (op == BigIntReduction::COUNT || op == BigIntReduction::HOST_COUNT_STAR) {
			ConstantVector::Reference(part->partial.data[0], Value::BIGINT(1), count_t(1));
		}
		result->parts.push_back(std::move(part));
	}
	return result;
}
bool AggregateExperiment::Prepare(const DataChunk &chunk) {
	for (bool counting : {false, true}) {
		for (auto &part : parts) {
			if ((part->code->operation == BigIntReduction::COUNT) != counting) {
				continue;
			}
			std::optional<idx_t> shared_count;
			if (counting) {
				for (auto &other : parts) {
					if (other->code->operation == BigIntReduction::COUNT ||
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
	return compiled ? result : vector<BigIntReduction> {};
}
static std::optional<BigIntReduction> DescribeOne(ClientContext &context, const Expression &expr) {
	auto &agg = expr.Cast<BoundAggregateExpression>();
	auto &args = agg.GetChildren();
	auto &fn = agg.Function();
	auto &name = fn.GetName();
	if (agg.IsDistinct() || agg.GetFilter() || agg.GetOrderBys() || agg.BindInfo()) {
		return std::nullopt;
	}
	auto matches = [&](const BaseAggregateFunction &expected) {
		return fn.GetStateUpdateCallback() == expected.GetStateUpdateCallback() &&
		       fn.GetStateClusterUpdateCallback() == expected.GetStateClusterUpdateCallback() &&
		       fn.GetStateCombineCallback() == expected.GetStateCombineCallback() &&
		       fn.GetStateFinalizeCallback() == expected.GetStateFinalizeCallback() &&
		       fn.GetStateInitCallback() == expected.GetStateInitCallback() &&
		       fn.GetStateSizeCallback() == expected.GetStateSizeCallback();
	};
	if (args.empty() && name == "count_star" && agg.GetReturnType() == LogicalType::BIGINT) {
		auto builtin = GetBuiltinAggregateFunction(context, "count_star", {});
		if (matches(*builtin)) {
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
	auto result_type = op == BigIntReduction::SUM ? LogicalType::HUGEINT : LogicalType::BIGINT;
	if (args.size() != 1 || args.front()->GetExpressionClass() != ExpressionClass::BOUND_REF ||
	    args.front()->GetReturnType() != LogicalType::BIGINT || agg.GetReturnType() != result_type) {
		return std::nullopt;
	}
	auto builtin = GetBuiltinAggregateFunction(context, name, {LogicalType::BIGINT});
	if (name == "sum_no_overflow") {
		// Statistics replace the callbacks while retaining the original SUM definition.
		if (fn.GetDefinition() != GetBuiltinAggregateFunction(context, "sum", {LogicalType::BIGINT}) ||
		    !matches(*builtin)) {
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
	if (!matches(expected)) {
		return std::nullopt;
	}
	return op;
}
std::optional<idx_t> AggregatePartial::PreparePartial(const DataChunk &chunk, std::optional<idx_t> shared_count) {
	if (code->operation == BigIntReduction::HOST_COUNT_STAR) {
		return chunk.size();
	}
	auto value = shared_count ? std::optional<int64_t>(NumericCast<int64_t>(*shared_count))
	                          : code->Partial(chunk.data[column], valid);
	if (!value) {
		return std::nullopt;
	}
	// COUNT consumes one non-null constant run of exactly the valid input cardinality.
	auto count = code->operation == BigIntReduction::COUNT ? NumericCast<idx_t>(*value) : 1;
	if (count > chunk.size()) {
		throw InternalException("Invalid aggregate partial count");
	}
	if (count) {
		if (code->operation == BigIntReduction::COUNT) {
			partial.data[0].BufferMutable().SetVectorSize(count);
		} else {
			auto writer = FlatVector::Writer<int64_t>(partial.data[0], 1);
			writer.WriteValue(*value);
		}
		partial.CheckCardinality(count);
	}
	return count;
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
