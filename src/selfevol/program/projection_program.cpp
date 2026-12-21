#include "duckdb/selfevol/program/projection_program.hpp"
#include "duckdb/common/exception.hpp"

namespace duckdb {
namespace selfevol {

Program ProjectionPlan::Graph() const {
	switch (kind) {
	case ProjectionKind::PAIRED_BANDS:
	case ProjectionKind::TEXT_EQUAL:
	case ProjectionKind::REGION:
		return region.value();
	case ProjectionKind::PRODUCT:
		return ProjectionPrograms::Product();
	case ProjectionKind::QUARTER:
		return ProjectionPrograms::Quarter();
	case ProjectionKind::MONTH:
		return ProjectionPrograms::Month();
	case ProjectionKind::WIDEN:
		return ProjectionPrograms::Widen();
	case ProjectionKind::DATE_DIFFERENCE:
		return ProjectionPrograms::DateDifference();
	default:
		throw InternalException("Unknown projection kind");
	}
}
Program ProjectionPrograms::Widen() {
	ProgramBuilder b;
	auto input = b.LoadColumn(0, LogicalType::INTEGER);
	auto value = b.Append({SuboperatorType::INTEGER_TO_BIGINT, {input}});
	b.Append({SuboperatorType::EMIT_VALUES, {value}});
	return std::move(b).FinishProjection().value();
}
Program ProjectionPrograms::DateDifference() {
	ProgramBuilder b;
	auto left = b.LoadColumn(0, LogicalType::DATE);
	auto right = b.LoadColumn(1, LogicalType::DATE);
	auto value = b.Append({SuboperatorType::DATE_DIFFERENCE, {left, right}});
	b.Append({SuboperatorType::EMIT_VALUES, {value}});
	return std::move(b).FinishProjection().value();
}

static Program UnaryDateGraph(SuboperatorType kind) {
	ProgramBuilder b;
	auto input = b.LoadColumn(0, LogicalType::DATE);
	auto value = b.Append({kind, {input}});
	b.Append({SuboperatorType::EMIT_VALUES, {value}});
	return std::move(b).FinishProjection().value();
}

Program ProjectionPrograms::Month() {
	return UnaryDateGraph(SuboperatorType::DATE_TRUNC_MONTH);
}
Program ProjectionPrograms::Quarter() {
	return UnaryDateGraph(SuboperatorType::DATE_TRUNC_QUARTER);
}

Program ProjectionPrograms::DayOfWeek() {
	return UnaryDateGraph(SuboperatorType::DAY_OF_WEEK);
}
Program ProjectionPrograms::PackedBands(LogicalTypeId input_type, idx_t count) {
	if ((input_type != LogicalTypeId::BIGINT && input_type != LogicalTypeId::DOUBLE &&
	     input_type != LogicalTypeId::DATE) ||
	    (count != 3 && !(count == 4 && input_type == LogicalTypeId::BIGINT))) {
		throw InvalidInputException("Unsupported packed key configuration");
	}
	ProgramBuilder b;
	const auto comparison = input_type != LogicalTypeId::BIGINT ? ExpressionType::COMPARE_LESSTHAN
	                                                            : ExpressionType::COMPARE_LESSTHANOREQUALTO;
	auto input = b.LoadColumn(0, input_type);
	vector<std::pair<IUId, IUId>> checks;
	for (idx_t j = 0; j < count; j++) {
		auto threshold = b.LoadConstant(2 * j, input_type);
		auto cmp = b.Append({SuboperatorType::COMPARE, {input, threshold}, 0, comparison});
		checks.emplace_back(cmp, b.LoadConstant(2 * j + 1, LogicalType::UHUGEINT));
	}
	auto result = b.LoadConstant(2 * count, LogicalType::UHUGEINT);
	for (auto it = checks.rbegin(); it != checks.rend(); ++it) {
		result = b.Append({SuboperatorType::CASE_WHEN, {it->first, it->second, result}});
	}
	b.Append({SuboperatorType::EMIT_VALUES, {result}});
	return std::move(b).FinishProjection().value();
}
Program ProjectionPrograms::WideProduct() {
	ProgramBuilder b;
	auto x = b.LoadColumn(0, LogicalType::BIGINT);
	auto n = b.LoadColumn(1, LogicalType::BIGINT);
	auto left = b.Append({SuboperatorType::MULTIPLY_SIGNED, {x, n}});
	left = b.Append({SuboperatorType::BIGINT_TO_HUGEINT, {left}});
	auto total = b.LoadColumn(2, LogicalType::HUGEINT);
	auto scale = b.LoadConstant(0, LogicalType::HUGEINT);
	total = b.Append({SuboperatorType::HUGEINT_TO_BIGINT, {total}});
	scale = b.Append({SuboperatorType::HUGEINT_TO_BIGINT, {scale}});
	auto right = b.Append({SuboperatorType::MULTIPLY_SIGNED, {total, scale}});
	right = b.Append({SuboperatorType::BIGINT_TO_HUGEINT, {right}});
	left = b.Append({SuboperatorType::HUGEINT_TO_BIGINT, {left}});
	right = b.Append({SuboperatorType::HUGEINT_TO_BIGINT, {right}});
	auto result = b.Append({SuboperatorType::COMPARE, {left, right}, 0, ExpressionType::COMPARE_GREATERTHAN});
	b.Append({SuboperatorType::EMIT_VALUES, {result}});
	return std::move(b).FinishProjection().value();
}
Program ProjectionPrograms::PairedBands() {
	ProgramBuilder builder;
	vector<IUId> values;
	for (idx_t col = 0; col < 2; col++) {
		auto type = col ? LogicalTypeId::DOUBLE : LogicalTypeId::INTEGER;
		auto label = col ? LogicalTypeId::UHUGEINT : LogicalTypeId::UBIGINT;
		auto input = builder.LoadColumn(col, type);
		vector<std::pair<IUId, IUId>> checks;
		for (idx_t j = 0; j < 3; j++) {
			auto threshold = builder.LoadConstant(7 * col + 2 * j, type);
			auto op = col ? ExpressionType::COMPARE_LESSTHAN
			          : j ? ExpressionType::COMPARE_LESSTHANOREQUALTO
			              : ExpressionType::COMPARE_EQUAL;
			auto test = builder.Append({SuboperatorType::COMPARE, {input, threshold}, 0, op});
			checks.emplace_back(test, builder.LoadConstant(7 * col + 2 * j + 1, label));
		}
		auto result = builder.LoadConstant(7 * col + 6, label);
		for (auto it = checks.rbegin(); it != checks.rend(); ++it) {
			result = builder.Append({SuboperatorType::CASE_WHEN, {it->first, it->second, result}});
		}
		values.push_back(result);
	}
	builder.Append({SuboperatorType::EMIT_VALUES, std::move(values)});
	return std::move(builder).FinishProjection().value();
}
Program ProjectionPrograms::TextEqual() {
	ProgramBuilder builder;
	auto col = builder.LoadColumn(0, LogicalTypeId::VARCHAR);
	auto constant = builder.LoadConstant(0, LogicalTypeId::VARCHAR);
	auto equal = builder.Append({SuboperatorType::TEXT_EQUAL, {col, constant}});
	builder.Append({SuboperatorType::EMIT_VALUES, {equal}});
	return std::move(builder).FinishProjection().value();
}
ProjectionKind ProjectionPrograms::Classify(const Program &graph) {
	if (graph.GetRegion().constant_count == 14 && graph.GetRegion().column_count == 2 && graph.Matches(PairedBands())) {
		return ProjectionKind::PAIRED_BANDS;
	}
	if (graph.GetRegion().column_count == 1 && graph.GetRegion().constant_count == 1 && graph.Matches(TextEqual())) {
		return ProjectionKind::TEXT_EQUAL;
	}
	if (graph.GetRegion().column_count == 3 && graph.GetRegion().constant_count == 1 && graph.Matches(WideProduct())) {
		return ProjectionKind::WIDE_PRODUCT;
	}
	if (graph.GetRegion().constant_count == 7 && graph.GetRegion().column_count == 1) {
		if (graph.Matches(PackedBands(LogicalTypeId::DOUBLE, 3))) {
			return ProjectionKind::DOUBLE_BANDS;
		}
		if (graph.Matches(PackedBands(LogicalTypeId::DATE, 3))) {
			return ProjectionKind::DATE_BANDS;
		}
		if (graph.Matches(PackedBands(LogicalTypeId::BIGINT, 3))) {
			return ProjectionKind::PACKED_BANDS;
		}
	}
	if (graph.GetRegion().constant_count == 9 && graph.Matches(PackedBands())) {
		return ProjectionKind::PACKED_BANDS;
	}
	if (graph.Matches(DayOfWeek())) {
		return ProjectionKind::DAY_OF_WEEK;
	}
	if (graph.Matches(Month())) {
		return ProjectionKind::MONTH;
	}
	if (graph.Matches(Quarter())) {
		return ProjectionKind::QUARTER;
	}
	if (graph.Matches(Product())) {
		return ProjectionKind::PRODUCT;
	}
	if (graph.Matches(Widen())) {
		return ProjectionKind::WIDEN;
	}
	if (graph.Matches(DateDifference())) {
		return ProjectionKind::DATE_DIFFERENCE;
	}
	return ProjectionKind::REGION;
}

Program ProjectionPrograms::Product() {
	ProgramBuilder b;
	auto left = b.LoadColumn(0, LogicalType::BIGINT);
	auto right = b.LoadColumn(1, LogicalType::DOUBLE);
	auto converted = b.Append({SuboperatorType::BIGINT_TO_DOUBLE, {left}});
	auto product = b.Append({SuboperatorType::MULTIPLY_DOUBLE, {converted, right}});
	b.Append({SuboperatorType::EMIT_VALUES, {product}});
	return std::move(b).FinishProjection().value();
}

} // namespace selfevol
} // namespace duckdb
