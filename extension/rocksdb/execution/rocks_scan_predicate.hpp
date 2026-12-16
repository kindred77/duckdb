#pragma once

#include "../storage/storage_reservation.hpp"
#include "duckdb/rocksdb/storage_domain.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/bound_parameter_expression.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"

namespace duckdb::rocks_storage {

inline bool AddScanCaptureBytes(idx_t &bytes, idx_t amount) {
	const auto limit = ReadRequestOptions().max_workspace_bytes;
	if (bytes > limit || amount > limit - bytes) {
		return false;
	}
	bytes += amount;
	return true;
}

inline bool MeasureScanValue(const Value &value, idx_t &bytes, idx_t depth) {
	if (depth >= 1000 || !AddScanCaptureBytes(bytes, sizeof(Value) + 128)) {
		return false;
	}
	if (value.IsNull()) {
		return true;
	}
	if (value.type().InternalType() == PhysicalType::VARCHAR) {
		return AddScanCaptureBytes(bytes, StringValue::Get(value).capacity() + 1);
	}
	optional_ptr<const vector<Value>> children;
	switch (value.type().id()) {
	case LogicalTypeId::LIST:
		children = &ListValue::GetChildren(value);
		break;
	case LogicalTypeId::MAP:
		children = &MapValue::GetChildren(value);
		break;
	case LogicalTypeId::STRUCT:
		children = &StructValue::GetChildren(value);
		break;
	case LogicalTypeId::ARRAY:
		children = &ArrayValue::GetChildren(value);
		break;
	case LogicalTypeId::UNION:
		return MeasureScanValue(UnionValue::GetValue(value), bytes, depth + 1);
	default:
		return !value.type().IsNested();
	}
	if (children->capacity() > ReadRequestOptions().max_workspace_bytes / sizeof(Value) ||
	    !AddScanCaptureBytes(bytes, children->capacity() * sizeof(Value))) {
		return false;
	}
	for (const auto &child : *children) {
		if (!MeasureScanValue(child, bytes, depth + 1)) {
			return false;
		}
	}
	return true;
}

inline bool MeasureScanExpression(const Expression &expression, idx_t &bytes, idx_t depth = 0) {
	if (depth >= 1000 || !AddScanCaptureBytes(bytes, 1024)) {
		return false;
	}
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
		return MeasureScanValue(expression.Cast<BoundConstantExpression>().GetValue(), bytes, depth + 1);
	}
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_PARAMETER) {
		const auto &parameter = expression.Cast<BoundParameterExpression>().ParameterData();
		return parameter && parameter->GetValue().type().EqualsIncludingCollation(expression.GetReturnType()) &&
		       MeasureScanValue(parameter->GetValue(), bytes, depth + 1);
	}
	bool valid = true;
	ExpressionIterator::EnumerateChildren(
	    expression, [&](const Expression &child) { valid = valid && MeasureScanExpression(child, bytes, depth + 1); });
	if (auto child = ExpressionFilter::GetOptionalFilterChild(expression)) {
		valid = valid && MeasureScanExpression(*child, bytes, depth + 1);
	}
	return valid;
}

inline unique_ptr<Expression> CopyFrozenScanExpression(const Expression &expression) {
	auto result = expression.Copy();
	ExpressionIterator::VisitExpressionClassMutable(
	    result, ExpressionClass::BOUND_PARAMETER, [&](unique_ptr<Expression> &node) {
		    const auto &parameter = node->Cast<BoundParameterExpression>().ParameterData();
		    if (!parameter || !parameter->GetValue().type().EqualsIncludingCollation(node->GetReturnType())) {
			    throw InvalidInputException("Scan parameter is not bound to its captured type");
		    }
		    node = make_uniq<BoundConstantExpression>(parameter->GetValue());
	    });
	return result;
}

struct FrozenScanPredicate {
	FrozenScanPredicate(ClientContext &context, const vector<ColumnIndex> &input, const Expression &predicate,
	                    idx_t bytes)
	    : reservation(BufferManager::GetBufferManager(*context.db), bytes), columns(input),
	      expression(CopyFrozenScanExpression(predicate)), bytes(bytes) {
		std::function<void(const Expression &)> count = [&](const Expression &node) {
			nodes++;
			ExpressionIterator::EnumerateChildren(node, [&](const Expression &child) { count(child); });
		};
		count(*expression);
	}
	StorageReservation reservation;
	vector<ColumnIndex> columns;
	unique_ptr<Expression> expression;
	idx_t bytes;
	idx_t nodes = 0;
};

struct FrozenScanFilters {
	FrozenScanFilters(ClientContext &context, const LogicalGet &get, idx_t bytes)
	    : reservation(BufferManager::GetBufferManager(*context.db), bytes), filters(make_uniq<TableFilterSet>()) {
		for (const auto &filter : get.table_filters.ColumnFilters()) {
			filters->PushFilter(filter.GetIndex(), make_uniq<ExpressionFilter>(CopyFrozenScanExpression(
			                                           *filter.Filter().Cast<ExpressionFilter>().expr)));
		}
		for (const auto &filter : get.table_filters.GetMultiColumnFilters()) {
			const auto &expression = filter->Cast<ExpressionFilter>();
			filters->PushMultiColumnFilter(
			    make_uniq<ExpressionFilter>(CopyFrozenScanExpression(*expression.expr), expression.column_indexes));
		}
	}
	StorageReservation reservation;
	unique_ptr<TableFilterSet> filters;
};

inline optional_idx ScanReferenceIndex(const BoundColumnRefExpression &reference, LogicalOperator &input,
                                       const LogicalGet &get, idx_t depth = 0) {
	if (depth >= 1000 || reference.Depth()) {
		return {};
	}
	auto bindings = input.GetColumnBindings();
	auto found = std::find(bindings.begin(), bindings.end(), reference.Binding());
	if (found == bindings.end()) {
		return {};
	}
	if (input.type == LogicalOperatorType::LOGICAL_GET && &input == &get) {
		return optional_idx(reference.Binding().column_index.GetIndex());
	}
	if (input.type != LogicalOperatorType::LOGICAL_PROJECTION || input.children.size() != 1) {
		return {};
	}
	const auto &projection = input.Cast<LogicalProjection>();
	const auto &expression = *projection.expressions[idx_t(found - bindings.begin())];
	if (expression.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return {};
	}
	return ScanReferenceIndex(expression.Cast<BoundColumnRefExpression>(), *input.children[0], get, depth + 1);
}

inline unique_ptr<Expression> NormalizeScanFilter(const Expression &expression, LogicalOperator &input,
                                                  const LogicalGet &get) {
	auto result = CopyFrozenScanExpression(expression);
	bool valid = true;
	ExpressionIterator::VisitExpressionClassMutable(
	    result, ExpressionClass::BOUND_COLUMN_REF, [&](unique_ptr<Expression> &node) {
		    const auto &reference = node->Cast<BoundColumnRefExpression>();
		    auto index = ScanReferenceIndex(reference, input, get);
		    if (!index.IsValid()) {
			    valid = false;
			    return;
		    }
		    node = make_uniq<BoundReferenceExpression>(reference.GetReturnType(), index.GetIndex());
	    });
	return valid ? std::move(result) : nullptr;
}

} // namespace duckdb::rocks_storage
