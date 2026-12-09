#include "duckdb/rocksdb/storage_domain.hpp"
#include "duckdb/common/exception.hpp"
#include "utf8proc_wrapper.hpp"

namespace duckdb {
namespace rocks_storage {
namespace {
void Require(bool condition, const char *message) {
	if (!condition) {
		throw InvalidInputException(message);
	}
}
} // namespace
void ValidateColumnPredicate(const StorageColumn &column, const ColumnPredicate &predicate) {
	Require(column.column_id == predicate.column_id, "Invalid scan predicate column");
	switch (predicate.operation) {
	case PredicateOperator::EQUAL:
	case PredicateOperator::LESS:
	case PredicateOperator::LESS_OR_EQUAL:
	case PredicateOperator::GREATER:
	case PredicateOperator::GREATER_OR_EQUAL:
	case PredicateOperator::IS_NULL:
	case PredicateOperator::IS_NOT_NULL:
		break;
	default:
		throw InvalidInputException("Invalid scan predicate operator");
	}
	const bool null_test =
	    predicate.operation == PredicateOperator::IS_NULL || predicate.operation == PredicateOperator::IS_NOT_NULL;
	Require(null_test == !predicate.value.has_value(), "Scan predicate value does not match its operator");
	if (predicate.value) {
		Require(!predicate.value->IsNull() && predicate.value->type().EqualsIncludingCollation(column.type),
		        "Scan predicate has an invalid typed scalar value");
		if (column.type.id() == LogicalTypeId::VARCHAR) {
			const auto &text = StringValue::Get(*predicate.value);
			Require(Utf8Proc::IsValid(text.data(), text.size()), "Scan predicate has invalid UTF8 text");
		}
	}
	Require(null_test || column.type.id() != LogicalTypeId::VARCHAR || StringType::GetCollation(column.type).empty(),
	        "Storage predicates require bytewise string comparison");
}
} // namespace rocks_storage
} // namespace duckdb
