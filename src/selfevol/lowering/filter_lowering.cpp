#include "duckdb/selfevol/program/numeric_cast.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/function/scalar/string_common.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"

namespace duckdb {
namespace selfevol {

std::optional<FilterBinding> FilterBinding::Lower(const Expression &expr) {
	FilterRejection reason;
	return Lower(expr, reason);
}

bool FilterBinding::PruningOnly(const Expression &expr) {
	return ExpressionFilter::IsPruningOnlyExpression(expr);
}
bool FilterBinding::SearchText(const Vector &input, idx_t key, vector<int8_t> &matches) const {
	if (input.GetType() != LogicalType::VARCHAR || input.size() > STANDARD_VECTOR_SIZE || key >= scan_keys.size() ||
	    scan_keys[key].type() != LogicalType::VARCHAR || scan_keys[key].IsNull()) {
		return false;
	}
	auto &str = StringValue::Get(scan_keys[key]);

	bool contains = false;
	auto &nodes = Graph().GetRegion().nodes;
	for (auto &node : nodes) {
		if (node.kind == SuboperatorType::TEXT_CONTAINS && nodes[node.inputs[1].index].slot == key) {
			contains = true;
			break;
		}
	}
	return MatchText(input, str, contains, matches);
}
bool FilterBinding::MatchText(const Vector &input, const string &str, bool contains, vector<int8_t> &matches) {
	if (input.GetType() != LogicalType::VARCHAR || !input.GetBufferRef() || input.size() > STANDARD_VECTOR_SIZE) {
		return false;
	}
	string_t needle(str);
	matches.resize(input.size());
	auto search = [&](const Vector &source, vector<int8_t> &out) {
		for (auto entry : source.Values<string_t>()) {
			auto &result = out[entry.GetIndex()];
			if (!entry.IsValid()) {
				result = -2;
				continue;
			}
			auto &value = entry.GetValue();
			if (contains) {
				result = FindStrInStr(value, needle) != DConstants::INVALID_INDEX;
			} else {
				result = value == needle ? 0 : value < needle ? -1 : 1;
			}
		}
	};
	if (input.GetVectorType() == VectorType::DICTIONARY_VECTOR) {
		auto &dict = DictionaryVector::Child(input);
		if (dict.size() && dict.size() <= 256 && dict.size() * 2 < input.size() &&
		    dict.GetVectorType() == VectorType::FLAT_VECTOR) {
			auto &sel = DictionaryVector::SelVector(input);
			if (!sel.data() || sel.Capacity() < input.size()) {
				return false;
			}
			vector<int8_t> unique(dict.size());
			search(dict, unique);
			for (idx_t i = 0; i < input.size(); i++) {
				auto id = sel.get_index(i);
				if (id >= dict.size()) {
					return false;
				}
				matches[i] = unique[id];
			}
			return true;
		}
	}
	search(input, matches);
	return true;
}
namespace {
struct PredicateBuilder {
	explicit PredicateBuilder(bool scan_p = false, bool row_p = false) : scan(scan_p), row(row_p) {
	}
	bool scan;
	bool row;
	LogicalTypeId type = LogicalTypeId::BIGINT;
	vector<Value> keys;
	ProgramBuilder builder;
	vector<idx_t> columns;
	vector<int64_t> constants;
	idx_t terms = 0;

	vector<IUId> inputs;
	vector<LogicalTypeId> types;
	std::optional<IUId> Column(const Expression &expr) {
		if (expr.GetExpressionClass() != ExpressionClass::BOUND_REF) {
			return std::nullopt;
		}
		if (scan && (row || columns.empty())) {
			auto &t = expr.GetReturnType();
			if (t != LogicalType::BIGINT && t != LogicalType::INTEGER && t != LogicalType::SMALLINT &&
			    t != LogicalType::DATE && t != LogicalType::DOUBLE && t != LogicalType::TINYINT &&
			    t != LogicalType::TIMESTAMP && t != LogicalType::VARCHAR) {
				return std::nullopt;
			}
			type = t.id();
		}
		if (expr.GetReturnType() != LogicalType(type) ||
		    (scan && !row && expr.Cast<BoundReferenceExpression>().Index() != 0)) {
			return std::nullopt;
		}
		auto index = expr.Cast<BoundReferenceExpression>().Index();
		for (idx_t i = 0; i < columns.size(); i++) {
			if (columns[i] == index) {
				if (types[i] != type) {
					return std::nullopt;
				}
				return inputs[i];
			}
		}
		if (row && !columns.empty() && type == LogicalTypeId::VARCHAR) {
			return std::nullopt;
		}
		types.push_back(type);
		inputs.push_back(builder.LoadColumn(columns.size(), type));
		columns.push_back(index);
		return inputs.back();
	}

	std::optional<IUId> Lower(const Expression &expr) {
		if (expr.GetReturnType() != LogicalType::BOOLEAN || ++terms > Program::MAX_TERMS) {
			return std::nullopt;
		}
		auto op = expr.GetExpressionType();
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION) {
			auto &args = expr.Cast<BoundConjunctionExpression>().GetChildren();
			if (args.size() < 2 || args.size() > Program::MAX_TERMS ||
			    (op != ExpressionType::CONJUNCTION_AND && op != ExpressionType::CONJUNCTION_OR)) {
				return std::nullopt;
			}
			// Binary nodes keep the worker request bounded even for n-ary SQL terms.
			terms += args.size() - 2;
			std::optional<IUId> result;
			for (auto &child : args) {
				if (scan && !row && op == ExpressionType::CONJUNCTION_AND && FilterBinding::PruningOnly(*child)) {
					continue;
				}
				auto next = Lower(*child);
				if (!next) {
					return std::nullopt;
				}
				if (!result) {
					result = next;
				} else {
					result = builder.Append({SuboperatorType::CONJUNCTION, {*result, *next}, 0, op});
				}
			}
			return result;
		}
		if (scan && expr.GetExpressionClass() == ExpressionClass::BOUND_OPERATOR &&
		    (op == ExpressionType::OPERATOR_NOT || op == ExpressionType::COMPARE_IN ||
		     op == ExpressionType::COMPARE_NOT_IN)) {
			auto &args = expr.Cast<BoundOperatorExpression>().GetChildren();
			if (op == ExpressionType::OPERATOR_NOT) {
				if (args.size() != 1) {
					return std::nullopt;
				}
				auto child = Lower(*args.front());
				if (!child) {
					return std::nullopt;
				}
				return builder.Append({SuboperatorType::BOOLEAN_NOT, {*child}});
			}
			if (args.size() < 2 || args.size() > Program::MAX_TERMS ||
			    args[0]->GetReturnType() != LogicalType::SMALLINT) {
				return std::nullopt;
			}
			auto column = Column(*args[0]);
			if (!column) {
				return std::nullopt;
			}
			std::optional<IUId> match;
			for (idx_t j = 1; j < args.size(); j++) {
				if (args[j]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
				    args[j]->GetReturnType() != LogicalType::SMALLINT || ++terms > Program::MAX_TERMS) {
					return std::nullopt;
				}
				auto &value = args[j]->Cast<BoundConstantExpression>().GetValue();
				if (value.IsNull()) {
					return std::nullopt;
				}
				auto rhs = builder.LoadConstant(keys.size(), type);
				keys.push_back(value);
				auto eq = builder.Append({SuboperatorType::COMPARE, {*column, rhs}, 0, ExpressionType::COMPARE_EQUAL});
				match = match ? builder.Append(
				                    {SuboperatorType::CONJUNCTION, {*match, eq}, 0, ExpressionType::CONJUNCTION_OR})
				              : eq;
			}
			return op == ExpressionType::COMPARE_NOT_IN ? builder.Append({SuboperatorType::BOOLEAN_NOT, {*match}})
			                                            : match;
		}
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_OPERATOR &&
		    (op == ExpressionType::OPERATOR_IS_NULL || op == ExpressionType::OPERATOR_IS_NOT_NULL)) {
			auto &args = expr.Cast<BoundOperatorExpression>().GetChildren();
			if (args.size() != 1) {
				return std::nullopt;
			}
			auto column = Column(*args[0]);
			if (!column) {
				return std::nullopt;
			}
			auto kind =
			    op == ExpressionType::OPERATOR_IS_NULL ? SuboperatorType::IS_NULL : SuboperatorType::IS_NOT_NULL;
			return builder.Append({kind, {*column}});
		}
		if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
			return std::nullopt;
		}
		auto &cmp = expr.Cast<BoundFunctionExpression>();
		auto &args = cmp.GetChildren();
		if (args.size() != 2 || args[1]->GetReturnType() != args[0]->GetReturnType()) {
			return std::nullopt;
		}
		auto left = Column(*args[0]);
		if (scan && left && type == LogicalTypeId::VARCHAR && !BoundComparisonExpression::IsComparison(expr)) {
			if (cmp.Function().GetName() != "contains" || cmp.BindInfo() ||
			    args[1]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
				return std::nullopt;
			}
			auto builtin = GetStringContains();
			using Callback = void (*)(DataChunk &, ExpressionState &, Vector &);
			auto cb = cmp.Function().GetFunctionCallback();
			auto ref = builtin.GetFunctionCallback();
			auto actual = cb.target<Callback>();
			auto expected = ref.target<Callback>();
			if (!actual || !expected || *actual != *expected) {
				return std::nullopt;
			}
			auto &key = args[1]->Cast<BoundConstantExpression>().GetValue();
			if (key.IsNull() || StringValue::Get(key).size() > 64) {
				return std::nullopt;
			}
			auto id = builder.LoadConstant(keys.size(), type);
			keys.push_back(key);
			return builder.Append({SuboperatorType::TEXT_CONTAINS, {*left, id}});
		}
		if (!left || !BoundComparisonExpression::IsComparison(expr) ||
		    (args[1]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT &&
		     args[1]->GetExpressionClass() != ExpressionClass::BOUND_REF) ||
		    !cmp.Equals(*BoundComparisonExpression::Create(op, args[0]->Copy(), args[1]->Copy()))) {
			return std::nullopt;
		}
		if (args[1]->GetExpressionClass() == ExpressionClass::BOUND_REF) {
			if (scan && (!row || (type != LogicalTypeId::DATE && type != LogicalTypeId::DOUBLE &&
			                      type != LogicalTypeId::BIGINT &&
			                      !(type == LogicalTypeId::INTEGER && op == ExpressionType::COMPARE_EQUAL)))) {
				return std::nullopt;
			}
			auto right = Column(*args[1]);
			if (!right) {
				return std::nullopt;
			}
			return builder.Append({SuboperatorType::COMPARE, {*left, *right}, 0, op});
		}
		auto &value = args[1]->Cast<BoundConstantExpression>().GetValue();
		if (value.IsNull()) {
			return std::nullopt;
		}
		if (scan) {
			if (type == LogicalTypeId::VARCHAR && StringValue::Get(value).size() > 64) {
				return std::nullopt;
			}
			auto id = builder.LoadConstant(keys.size(), type);
			keys.push_back(value);
			// Discrete scan bounds share one inclusive comparison shape.
			if (!row && type == LogicalTypeId::DATE) {
				auto days = value.GetValueUnsafe<date_t>().days;
				if (op == ExpressionType::COMPARE_GREATERTHAN && days < INT32_MAX) {
					keys.back() = Value::DATE(date_t(days + 1));
					op = ExpressionType::COMPARE_GREATERTHANOREQUALTO;
				} else if (op == ExpressionType::COMPARE_LESSTHAN && days > INT32_MIN) {
					keys.back() = Value::DATE(date_t(days - 1));
					op = ExpressionType::COMPARE_LESSTHANOREQUALTO;
				}
			}
			bool negate = op == ExpressionType::COMPARE_NOTEQUAL;
			auto cmp_id =
			    builder.Append({SuboperatorType::COMPARE, {*left, id}, 0, negate ? ExpressionType::COMPARE_EQUAL : op});
			return negate ? builder.Append({SuboperatorType::BOOLEAN_NOT, {cmp_id}}) : cmp_id;
		}
		auto id = builder.LoadConstant(constants.size(), LogicalType::BIGINT);
		constants.push_back(value.GetValue<int64_t>());
		return builder.Append({SuboperatorType::COMPARE, {*left, id}, 0, op});
	}
};
} // namespace

unique_ptr<Expression> FilterBinding::ContainsPredicate(const string &key) {
	vector<unique_ptr<Expression>> args;
	args.push_back(make_uniq<BoundReferenceExpression>(LogicalType::VARCHAR, 0));
	args.push_back(make_uniq<BoundConstantExpression>(Value(key)));
	return make_uniq<BoundFunctionExpression>(BoundScalarFunction(GetStringContains()), std::move(args), nullptr);
}
std::optional<FilterBinding> FilterBinding::LowerScan(const Expression &expr) {
	auto regular = Lower(expr);
	if (regular) {
		for (auto col : regular->Columns()) {
			if (col != 0) {
				return std::nullopt;
			}
		}
		return regular;
	}
	return LowerTyped(expr, false);
}
std::optional<FilterBinding> FilterBinding::LowerRow(const Expression &expr) {
	auto regular = Lower(expr);
	if (regular) {
		return regular;
	}
	return LowerTyped(expr, true);
}
std::optional<FilterBinding> FilterBinding::LowerTyped(const Expression &expr, bool row) {
	PredicateBuilder predicate(true, row);
	auto result = predicate.Lower(expr);
	if (!result || predicate.columns.empty() || predicate.columns.size() > (row ? 4U : 1U)) {
		return std::nullopt;
	}
	if (predicate.columns.size() > 2 && !predicate.keys.empty()) {
		return std::nullopt;
	}
	if (predicate.columns.size() > 1 && predicate.keys.empty()) {
		if (predicate.columns.size() % 2) {
			return std::nullopt;
		}
		for (idx_t j = 0; j < predicate.types.size(); j += 2) {
			auto type = predicate.types[j];
			if (type != predicate.types[j + 1] ||
			    (type != LogicalTypeId::DATE && type != LogicalTypeId::DOUBLE && type != LogicalTypeId::BIGINT &&
			     !(type == LogicalTypeId::INTEGER && expr.GetExpressionType() == ExpressionType::COMPARE_EQUAL))) {
				return std::nullopt;
			}
		}
	}
	predicate.builder.Append({SuboperatorType::EMIT_SELECTION, {*result}});
	auto program = std::move(predicate.builder).FinishFilter();
	if (!program) {
		return std::nullopt;
	}
	FilterBinding binding;
	binding.graph = make_shared_ptr<Program>(std::move(*program));
	binding.columns = std::move(predicate.columns);
	if (binding.Graph().IsBigIntPredicate()) {
		for (auto &value : predicate.keys) {
			binding.bigint_keys.push_back(value.GetValue<int64_t>());
		}
	} else {
		binding.scan_keys = std::move(predicate.keys);
	}
	return binding;
}
std::optional<FilterBinding> FilterBinding::Lower(const Expression &expr, FilterRejection &reason) {
	auto fixed = LowerFixed(expr, reason);
	if (fixed) {
		return fixed;
	}
	PredicateBuilder predicate;
	auto result = predicate.Lower(expr);
	if (!result) {
		return std::nullopt;
	}
	predicate.builder.Append({SuboperatorType::EMIT_SELECTION, {*result}});
	auto program = std::move(predicate.builder).FinishFilter();
	if (!program || (!program->IsBigIntPredicate() && !program->IsMultiBigIntPredicate())) {
		return std::nullopt;
	}
	FilterBinding binding;
	binding.graph = make_shared_ptr<Program>(std::move(*program));
	binding.columns = std::move(predicate.columns);
	binding.bigint_keys = std::move(predicate.constants);
	reason = FilterRejection::NONE;
	return binding;
}

bool FilterBinding::PadSmallSet(const Program &target) {
	auto count = target.GetRegion().constant_count;
	if (!IsSmallIntSet() || !Graph().IsIntegerSet(LogicalTypeId::SMALLINT) ||
	    !target.IsIntegerSet(LogicalTypeId::SMALLINT) || count <= constants.size() || constants.empty()) {
		return false;
	}
	// Repeating a non-null member preserves membership even for null inputs.
	auto last = constants.back();
	constants.resize(count, last);
	graph = make_shared_ptr<Program>(target);
	return true;
}

std::optional<FilterBinding> FilterBinding::LowerFixed(const Expression &expr, FilterRejection &reason) {
	reason = FilterRejection::NONE;
	auto reject = [&](FilterRejection why) {
		reason = why;
		return std::nullopt;
	};
	// The native optimizer retains short IN lists. Share the exact equality contract.
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_OPERATOR &&
	    expr.GetExpressionType() == ExpressionType::COMPARE_IN) {
		const auto &args = expr.Cast<BoundOperatorExpression>().GetChildren();
		if (args.size() < 3 || args.size() > Program::MAX_TERMS ||
		    args.front()->GetExpressionClass() != ExpressionClass::BOUND_REF ||
		    args.front()->GetReturnType() != LogicalType::SMALLINT) {
			return reject(FilterRejection::OPERAND);
		}
		vector<unique_ptr<Expression>> terms;
		for (idx_t j = 1; j < args.size(); j++) {
			if (args[j]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
			    args[j]->GetReturnType() != LogicalType::SMALLINT) {
				return reject(FilterRejection::OPERAND);
			}
			terms.push_back(BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL, args.front()->Copy(),
			                                                  args[j]->Copy()));
		}
		auto expanded = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR, std::move(terms));
		return LowerFixed(*expanded, reason);
	}
	if (BoundComparisonExpression::IsComparison(expr)) {
		auto &cmp = expr.Cast<BoundFunctionExpression>();
		if (cmp.GetChildren().size() != 2) {
			return reject(FilterRejection::ARITY);
		}
		auto &left = BoundComparisonExpression::Left(cmp);
		auto &right = BoundComparisonExpression::Right(cmp);
		if (!BoundCastExpression::IsCast(left)) {
			return reject(FilterRejection::ROOT);
		}
		auto &cast = left.Cast<BoundFunctionExpression>();
		if (!BoundCastExpression::HasValidBindData(cast) || BoundCastExpression::IsTryCast(cast)) {
			return reject(FilterRejection::IMPLEMENTATION);
		}
		auto &source = BoundCastExpression::Child(cast);
		if (source.GetReturnType() != LogicalType::BIGINT || left.GetReturnType() != LogicalType::INTEGER ||
		    right.GetReturnType() != LogicalType::INTEGER) {
			return reject(FilterRejection::TYPE);
		}
		if (source.GetExpressionClass() != ExpressionClass::BOUND_REF ||
		    right.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
		    right.Cast<BoundConstantExpression>().GetValue().IsNull()) {
			return reject(FilterRejection::OPERAND);
		}
		auto canonical = CanonicalNumericCast(cast, source, LogicalType::INTEGER);
		if (!canonical) {
			return reject(FilterRejection::IMPLEMENTATION);
		}
		auto op = expr.GetExpressionType();
		if (!cmp.Equals(*BoundComparisonExpression::Create(op, std::move(canonical), right.Copy()))) {
			return reject(FilterRejection::IMPLEMENTATION);
		}
		ProgramBuilder checked;
		auto col = checked.LoadColumn(0, LogicalType::BIGINT);
		auto converted = checked.Append({SuboperatorType::CHECKED_INT32_CAST, {col}});
		auto literal = checked.LoadConstant(0, LogicalType::INTEGER);
		auto result = checked.Append({SuboperatorType::COMPARE, {converted, literal}, 0, op});
		checked.Append({SuboperatorType::EMIT_SELECTION, {result}});
		auto graph = std::move(checked).FinishFilter();
		if (!graph || !graph->IsCheckedCastComparison()) {
			return reject(FilterRejection::PROGRAM);
		}
		FilterBinding bound;
		bound.columns.push_back(source.Cast<BoundReferenceExpression>().Index());
		bound.constants.push_back(right.Cast<BoundConstantExpression>().GetValue().GetValue<int32_t>());
		bound.graph = make_shared_ptr<Program>(std::move(*graph));
		return bound;
	}
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_CONJUNCTION ||
	    (expr.GetExpressionType() != ExpressionType::CONJUNCTION_AND &&
	     expr.GetExpressionType() != ExpressionType::CONJUNCTION_OR)) {
		return reject(FilterRejection::ROOT);
	}
	const auto &children = expr.Cast<BoundConjunctionExpression>().GetChildren();
	// Bound code growth for the experimental compiler.
	if (children.size() < 2 || children.size() > Program::MAX_TERMS) {
		return reject(FilterRejection::TERM_COUNT);
	}
	FilterBinding binding;
	ProgramBuilder builder;
	if (expr.GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
		for (auto &term : children) {
			if (term->GetExpressionType() != ExpressionType::COMPARE_IN) {
				continue;
			}
			auto binding = LowerFixed(*term, reason);
			if (!binding || !binding->IsSmallIntSet()) {
				return reject(FilterRejection::OPERAND);
			}
			// Every member must imply each remaining comparison, including its exact implementation.
			for (auto &other : children) {
				if (other.get() == term.get()) {
					continue;
				}
				auto op = other->GetExpressionType();
				if ((op != ExpressionType::COMPARE_GREATERTHANOREQUALTO &&
				     op != ExpressionType::COMPARE_LESSTHANOREQUALTO) ||
				    !BoundComparisonExpression::IsComparison(*other)) {
					return reject(FilterRejection::COMPARISON);
				}
				auto &cmp = other->Cast<BoundFunctionExpression>();
				auto &left = BoundComparisonExpression::Left(cmp);
				auto &right = BoundComparisonExpression::Right(cmp);
				if (left.GetExpressionClass() != ExpressionClass::BOUND_REF ||
				    left.GetReturnType() != LogicalType::SMALLINT ||
				    left.Cast<BoundReferenceExpression>().Index() != binding->columns.front() ||
				    right.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
				    right.GetReturnType() != LogicalType::SMALLINT ||
				    !cmp.Equals(*BoundComparisonExpression::Create(op, left.Copy(), right.Copy()))) {
					return reject(FilterRejection::OPERAND);
				}
				auto &value = right.Cast<BoundConstantExpression>().GetValue();
				if (value.IsNull()) {
					return reject(FilterRejection::OPERAND);
				}
				auto limit = value.GetValue<int16_t>();
				for (auto key : binding->constants) {
					if (op == ExpressionType::COMPARE_GREATERTHANOREQUALTO ? key < limit : key > limit) {
						return reject(FilterRejection::OPERAND);
					}
				}
			}
			return binding;
		}
	}
	if (expr.GetExpressionType() == ExpressionType::CONJUNCTION_OR) {
		vector<IUId> args;
		for (auto &child : children) {
			if (child->GetExpressionType() != ExpressionType::COMPARE_EQUAL ||
			    !BoundComparisonExpression::IsComparison(*child)) {
				return reject(FilterRejection::COMPARISON);
			}
			auto &cmp = child->Cast<BoundFunctionExpression>();
			if (cmp.GetChildren().size() != 2) {
				return reject(FilterRejection::ARITY);
			}
			auto &left = BoundComparisonExpression::Left(cmp);
			auto &right = BoundComparisonExpression::Right(cmp);
			auto &type = left.GetReturnType();
			if ((type != LogicalType::BIGINT && type != LogicalType::SMALLINT) || right.GetReturnType() != type ||
			    (!args.empty() && binding.set_type != type.id())) {
				return reject(FilterRejection::TYPE);
			}
			auto col = &left;
			auto literal = &right;
			if (col->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
				std::swap(col, literal);
			}
			if (col->GetExpressionClass() != ExpressionClass::BOUND_REF ||
			    literal->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
			    literal->Cast<BoundConstantExpression>().GetValue().IsNull()) {
				return reject(FilterRejection::OPERAND);
			}
			auto index = col->Cast<BoundReferenceExpression>().Index();
			if (args.empty()) {
				binding.columns.push_back(index);
				binding.set_type = type.id();
				args.push_back(builder.LoadColumn(0, type.id()));
			} else if (index != binding.columns.front()) {
				return reject(FilterRejection::OPERAND);
			}
			auto canonical =
			    BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL, left.Copy(), right.Copy());
			if (!cmp.Equals(*canonical)) {
				return reject(FilterRejection::IMPLEMENTATION);
			}
			args.push_back(builder.LoadConstant(args.size() - 1, type.id()));
			auto &key = literal->Cast<BoundConstantExpression>().GetValue();
			if (binding.IsBigIntSet()) {
				binding.bigint_keys.push_back(key.GetValue<int64_t>());
			} else {
				binding.constants.push_back(key.GetValue<int16_t>());
			}
		}
		auto result = builder.Append({SuboperatorType::SET_CONTAINS, std::move(args)});
		builder.Append({SuboperatorType::EMIT_SELECTION, {result}});
		auto program = std::move(builder).FinishFilter();
		if (!program || !program->IsIntegerSet(binding.set_type)) {
			return reject(FilterRejection::PROGRAM);
		}

		binding.graph = make_shared_ptr<Program>(std::move(*program));
		return binding;
	}
	vector<IUId> column_ids;
	vector<IUId> comparisons;
	auto load = [&](const Expression &value) {
		if (value.GetExpressionClass() == ExpressionClass::BOUND_REF) {
			auto column = value.Cast<BoundReferenceExpression>().Index();
			for (idx_t slot = 0; slot < binding.columns.size(); slot++) {
				if (binding.columns[slot] == column) {
					return column_ids[slot];
				}
			}
			auto id = builder.LoadColumn(binding.columns.size(), LogicalTypeId::INTEGER);
			binding.columns.push_back(column);
			column_ids.push_back(id);
			return id;
		}
		auto id = builder.LoadConstant(binding.constants.size(), LogicalTypeId::INTEGER);
		binding.constants.push_back(value.Cast<BoundConstantExpression>().GetValue().GetValue<int32_t>());
		return id;
	};
	for (auto &child : children) {
		if (!BoundComparisonExpression::IsComparison(*child)) {
			return reject(FilterRejection::COMPARISON);
		}
		auto type = child->GetExpressionType();
		auto &cmp = child->Cast<BoundFunctionExpression>();
		if (cmp.GetChildren().size() != 2) {
			return reject(FilterRejection::ARITY);
		}
		for (auto &arg : cmp.GetChildren()) {
			if (arg->GetReturnType() != LogicalType::INTEGER) {
				return reject(FilterRejection::TYPE);
			}
			if (arg->GetExpressionClass() == ExpressionClass::BOUND_REF) {
				continue;
			}
			if (arg->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
			    arg->Cast<BoundConstantExpression>().GetValue().IsNull()) {
				return reject(FilterRejection::OPERAND);
			}
		}
		const auto &left = BoundComparisonExpression::Left(cmp);
		const auto &right = BoundComparisonExpression::Right(cmp);
		// Confirm the canonical built-in implementation and binding, not just the
		// opcode.
		auto canonical = BoundComparisonExpression::Create(type, left.Copy(), right.Copy());
		if (!cmp.Equals(*canonical)) {
			return reject(FilterRejection::IMPLEMENTATION);
		}
		auto lhs = load(left);
		auto rhs = load(right);
		comparisons.push_back(builder.Append({SuboperatorType::COMPARE, {lhs, rhs}, 0, type}));
	}
	auto result =
	    builder.Append({SuboperatorType::CONJUNCTION, std::move(comparisons), 0, ExpressionType::CONJUNCTION_AND});
	builder.Append({SuboperatorType::EMIT_SELECTION, {result}});
	auto program = std::move(builder).Finish(children.size());
	if (!program) {
		return reject(FilterRejection::PROGRAM);
	}
	binding.graph = make_shared_ptr<Program>(std::move(*program));
	return binding;
}

} // namespace selfevol
} // namespace duckdb
