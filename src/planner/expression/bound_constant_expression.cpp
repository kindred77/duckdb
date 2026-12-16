#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/value_operations/value_operations.hpp"
#include <algorithm>
#include <cstring>

namespace duckdb {

BoundConstantExpression::BoundConstantExpression(Value value_p)
    : Expression(ExpressionType::VALUE_CONSTANT, ExpressionClass::BOUND_CONSTANT, value_p.type()),
      value(std::move(value_p)) {
}

BoundConstantExpression::BoundConstantExpression(Value value_p, Identifier alias_p, QueryLocation location)
    : BoundConstantExpression(std::move(value_p)) {
	alias = std::move(alias_p);
	query_location = location;
}

unique_ptr<Expression> BoundConstantExpression::WithValue(Value new_value) const {
	return make_uniq<BoundConstantExpression>(std::move(new_value), alias, query_location);
}

void BoundConstantExpression::SetReturnType(LogicalType type) {
	D_ASSERT(value.type() == type);
	value = value.WithType(type);
	return_type = std::move(type);
}

string BoundConstantExpression::ToString() const {
	return value.ToSQLString();
}

template <class T>
static bool SameFloatBits(T left, T right) {
	return std::memcmp(&left, &right, sizeof(T)) == 0;
}

// SQL equality can hide observable differences such as signed zeros, interval fields and VARIANT tags.
static bool SameRepresentation(const Value &left, const Value &right) {
	if (left.IsNull() || right.IsNull()) {
		return left.IsNull() == right.IsNull();
	}
	auto same_children = [](const vector<Value> &lhs, const vector<Value> &rhs) {
		return lhs.size() == rhs.size() && std::equal(lhs.begin(), lhs.end(), rhs.begin(), SameRepresentation);
	};
	switch (left.type().InternalType()) {
	case PhysicalType::FLOAT:
		return SameFloatBits(FloatValue::Get(left), FloatValue::Get(right));
	case PhysicalType::DOUBLE:
		return SameFloatBits(DoubleValue::Get(left), DoubleValue::Get(right));
	case PhysicalType::INTERVAL:
		return IntervalValue::Get(left).SameFields(IntervalValue::Get(right));
	case PhysicalType::STRUCT:
		return same_children(StructValue::GetChildren(left), StructValue::GetChildren(right));
	case PhysicalType::LIST:
		return same_children(ListValue::GetChildren(left), ListValue::GetChildren(right));
	case PhysicalType::ARRAY:
		return same_children(ArrayValue::GetChildren(left), ArrayValue::GetChildren(right));
	default:
		return !ValueOperations::DistinctFrom(left, right);
	}
}

bool BoundConstantExpression::Equals(const BaseExpression &other_p) const {
	if (!Expression::Equals(other_p)) {
		return false;
	}
	auto &other = other_p.Cast<BoundConstantExpression>();
	if (value.type() != other.value.type()) {
		return false;
	}
	return SameRepresentation(value, other.value);
}

hash_t BoundConstantExpression::Hash() const {
	hash_t result = Expression::Hash();
	if (value.type().id() == LogicalTypeId::INTERVAL && !value.IsNull()) {
		// Hash by the raw (months, days, micros) fields: Value::Hash normalizes first, which would put intervals
		// that are only equal after normalization in the same bucket and make Equals the deciding factor
		auto interval = value.GetValueUnsafe<interval_t>();
		return CombineHash(duckdb::Hash(interval.months) ^ duckdb::Hash(interval.days) ^ duckdb::Hash(interval.micros),
		                   result);
	}
	return CombineHash(value.Hash(), result);
}

unique_ptr<Expression> BoundConstantExpression::Copy() const {
	auto copy = make_uniq<BoundConstantExpression>(value);
	copy->CopyProperties(*this);
	return std::move(copy);
}

} // namespace duckdb
