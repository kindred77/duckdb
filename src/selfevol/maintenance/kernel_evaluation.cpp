#include "duckdb/selfevol/discovery/native_hotspots.hpp"
#include "duckdb/selfevol/maintenance/set_cost.hpp"
#include "duckdb/selfevol/compiler/jit_page_budget.hpp"
#include "duckdb/selfevol/maintenance/kernel_evaluation.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/selfevol/runtime/dictionary_selection.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <random>

namespace duckdb {
namespace selfevol {
namespace {
// Three comparisons on six different columns. For independent binary
// columns one strict, one inclusive and one equality yield 3/32 hits.
bool HasValidationCorpus(const Program &graph) {
	const auto &region = graph.GetRegion();
	if (graph.IsDirectProbe() || graph.IsSmallIntSet() || graph.IsBigIntSet() || graph.IsBigIntPredicate() ||
	    graph.IsOrderedPair() || graph.IsDictionaryPredicate() || graph.IsDoubleThreshold() ||
	    graph.IsCheckedCastComparison()) {
		return true;
	}
	if (!graph.IsInt32Conjunction() || region.constant_count || region.column_count != 6) {
		return false;
	}
	idx_t strict = 0, inclusive = 0, equal = 0;
	for (auto &node : region.nodes) {
		if (node.kind != SuboperatorType::COMPARE) {
			continue;
		}
		switch (node.operation) {
		case ExpressionType::COMPARE_EQUAL:
			++equal;
			break;
		case ExpressionType::COMPARE_LESSTHAN:
		case ExpressionType::COMPARE_GREATERTHAN:
			++strict;
			break;
		case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
			++inclusive;
			break;
		default:
			return false;
		}
	}
	return strict == 1 && inclusive == 1 && equal == 1;
}

// Rebuild a tree with synthetic parameters. Never retain literals from the observed query.
unique_ptr<Expression> ComparisonTree(const Program &graph) {
	auto &nodes = graph.GetRegion().nodes;
	const auto type = LogicalType(nodes[0].source_type);
	vector<unique_ptr<Expression>> expressions(nodes.size());
	for (idx_t i = 1; i + 1 < nodes.size(); i++) {
		auto &node = nodes[i];
		switch (node.kind) {
		case SuboperatorType::LOAD_COLUMN:
			break;
		case SuboperatorType::LOAD_CONSTANT:
			if (type == LogicalType::DATE) {
				expressions[i] = make_uniq<BoundConstantExpression>(Value::DATE(date_t(node.slot ? 1 : -1)));
			} else if (type == LogicalType::SMALLINT) {
				expressions[i] = make_uniq<BoundConstantExpression>(Value::SMALLINT(node.slot ? 3 : 2));
			} else if (type == LogicalType::VARCHAR) {
				expressions[i] = make_uniq<BoundConstantExpression>(Value("middle"));
			} else {
				expressions[i] = make_uniq<BoundConstantExpression>(
				    Value::BIGINT(graph.IsOrderedPair() ? 0 : int64_t(node.slot) - 1));
			}
			break;
		case SuboperatorType::COMPARE: {
			auto &key = expressions[node.inputs[1].index];
			if (!key) {
				return nullptr;
			}
			expressions[i] = BoundComparisonExpression::Create(
			    node.operation, make_uniq<BoundReferenceExpression>(type, nodes[node.inputs[0].index].slot),
			    std::move(key));
			break;
		}
		case SuboperatorType::IS_NULL:
		case SuboperatorType::IS_NOT_NULL: {
			auto op = node.kind == SuboperatorType::IS_NULL ? ExpressionType::OPERATOR_IS_NULL
			                                                : ExpressionType::OPERATOR_IS_NOT_NULL;
			expressions[i] = make_uniq<BoundOperatorExpression>(op, LogicalType::BOOLEAN,
			                                                    make_uniq<BoundReferenceExpression>(type, 0));
			break;
		}
		case SuboperatorType::BOOLEAN_NOT:
			if (!expressions[node.inputs[0].index]) {
				return nullptr;
			}
			expressions[i] = make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_NOT, LogicalType::BOOLEAN,
			                                                    std::move(expressions[node.inputs[0].index]));
			break;
		case SuboperatorType::CONJUNCTION: {
			vector<unique_ptr<Expression>> terms;
			for (auto id : node.inputs) {
				if (!expressions[id.index]) {
					return nullptr;
				}
				terms.push_back(std::move(expressions[id.index]));
			}
			expressions[i] = BoundConjunctionExpression::Create(node.operation, std::move(terms));
			break;
		}
		default:
			return nullptr;
		}
	}
	return std::move(expressions[nodes.size() - 2]);
}

unique_ptr<Expression> EvaluationPredicate(ClientContext &context, const Program &graph) {
	const auto &nodes = graph.GetRegion().nodes;
	vector<unique_ptr<Expression>> terms;
	if (graph.IsDoubleThreshold()) {
		return BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHAN,
		                                         make_uniq<BoundReferenceExpression>(LogicalType::DOUBLE, 0),
		                                         make_uniq<BoundConstantExpression>(Value::DOUBLE(0)));
	}
	if (graph.IsVarcharEquality()) {
		return BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL,
		                                         make_uniq<BoundReferenceExpression>(LogicalType::VARCHAR, 0),
		                                         make_uniq<BoundConstantExpression>(Value("a needle in hay")));
	}
	if (graph.IsContains()) {
		return FilterBinding::ContainsPredicate("needle");
	}
	if (graph.IsBigIntPredicate() || graph.IsOrderedPair() || graph.IsDateRange() || graph.IsIndexedComparison()) {
		return ComparisonTree(graph);
	}
	if (graph.IsCheckedCastComparison()) {
		auto source = make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0);
		auto cast = BoundCastExpression::AddCastToType(context, std::move(source), LogicalType::INTEGER);
		return BoundComparisonExpression::Create(nodes[nodes.size() - 2].operation, std::move(cast),
		                                         make_uniq<BoundConstantExpression>(Value::INTEGER(0)));
	}
	if (graph.IsSmallIntSet() || graph.IsBigIntSet()) {
		for (idx_t j = 0; j < graph.GetRegion().constant_count; j++) {
			auto key =
			    graph.IsBigIntSet() ? Value::BIGINT(int64_t(j) - 1) : Value::SMALLINT(static_cast<int16_t>(int(j) - 1));
			terms.push_back(BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL,
			                                                  make_uniq<BoundReferenceExpression>(key.type(), 0),
			                                                  make_uniq<BoundConstantExpression>(key)));
		}
		return BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR, std::move(terms));
	}
	for (auto &node : nodes) {
		if (node.kind != SuboperatorType::COMPARE) {
			continue;
		}
		auto left = nodes[node.inputs[0].index].slot;
		auto right = nodes[node.inputs[1].index].slot;
		terms.push_back(BoundComparisonExpression::CreateOnColumns(context, node.operation, LogicalType::INTEGER, left,
		                                                           LogicalType::INTEGER, right));
	}
	return BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(terms));
}
} // namespace

const ObservedProjection *SelectHotProjection(const ProjectionWindow &window) {
	return NativeHotspots::Rank(window).best;
}

const HotFilter *SelectHotFilter(const WorkloadProfile &profile, MaintenanceReport &report) {
	report.observed_graphs = profile.Entries().size();
	auto ranked = NativeHotspots::Rank(profile, [&](const HotFilter &entry) {
		const auto &graph = entry.graph;
		if (!HasValidationCorpus(graph) && !(report.dictionary_scan && graph.IsIndexedComparison()) &&
		    !graph.IsGroupedReduction() && !graph.IsRankedKeys() && !graph.IsDictionarySummary()) {
			return false;
		}
		const auto selectivity = double(entry.work.hits) / entry.work.rows;
		return !graph.IsInt32Conjunction() || (selectivity >= 0.08 && selectivity <= 0.11);
	});
	report.rejected_graphs += ranked.Count(HotspotReason::REJECTED_BY_POLICY);
	return ranked.best;
}

shared_ptr<BigIntAggregateKernel> EvaluateSummary(bool text, MaintenanceReport &report,
                                                  const shared_ptr<JitPageBudget> &pages) {
	using Clock = std::chrono::steady_clock;
	auto start = Clock::now();
	auto code = CompileBigIntAggregate(text ? BigIntReduction::MIN : BigIntReduction::SUM, pages);
	report.compilation_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
	report.status = MaintenanceStatus::INVALID;
	constexpr idx_t n = STANDARD_VECTOR_SIZE;
	double min_gain = 1;
	if (text) {
		for (idx_t width : {7, 32, 64}) {
			Vector child(LogicalType::VARCHAR, width);
			{
				auto writer = FlatVector::Writer<string_t>(child, width);
				for (idx_t j = 0; j < width; j++) {
					if (j % 17 == 0) {
						writer.WriteNull();
					} else {
						writer.WriteValue(string_t("dictionary-item-" + std::to_string((j * 37) % 71)));
					}
				}
			}
			SelectionVector ids(n);
			for (idx_t j = 0; j < n; j++) {
				ids.set_index(j, (j * 13 + 1) % (width - 1));
			}
			DataChunk input;
			input.InitializeEmpty({LogicalType::VARCHAR});
			input.data[0].Slice(child, ids, n);
			input.CheckCardinality(n);
			AggregatePartial part;
			part.column = 0;
			part.code = code;
			part.selected = n;
			part.partial.Initialize(Allocator::DefaultAllocator(), {LogicalType::VARCHAR});
			for (auto op : {BigIntReduction::MIN, BigIntReduction::MAX}) {
				part.operation = op;
				auto native = [&]() {
					std::optional<string_t> best;
					for (auto item : input.data[0].ValidValues<string_t>()) {
						auto value = item.GetValue();
						if (!best || (op == BigIntReduction::MIN ? value < *best : value > *best)) {
							best = value;
						}
					}
					return Value(best->GetString());
				};
				auto expected = native();
				double elapsed[2] = {};
				for (bool fixed : {false, true, true, false}) {
					auto before = Clock::now();
					for (idx_t r = 0; r < 32; r++) {
						if (fixed && part.PreparePartial(input) != 1) {
							return nullptr;
						}
						auto value = fixed ? part.partial.data[0].GetValue(0) : native();
						if (!Value::NotDistinctFrom(expected, value)) {
							return nullptr;
						}
					}
					elapsed[fixed] += std::chrono::duration<double, std::nano>(Clock::now() - before).count();
				}
				if (!elapsed[0] || !elapsed[1]) {
					return nullptr;
				}
				report.validation_rows += 64 * n;
				report.native_ns += elapsed[0];
				report.fixed_ns += elapsed[1];
				min_gain = std::min(min_gain, 1 - elapsed[1] / elapsed[0]);
			}
		}
		report.savings_ns = report.forecast.Estimate(min_gain);
		return code;
	}
	for (idx_t width : {7, 32, 64}) {
		Vector child(LogicalType::BIGINT);
		{
			auto writer = FlatVector::Writer<int64_t>(child, width);
			for (idx_t i = 0; i < width; i++) {
				if (i % 17 == 0) {
					writer.WriteNull();
				} else {
					writer.WriteValue(int64_t(i * 13 % 53) - 27);
				}
			}
		}
		SelectionVector ids(n);
		for (bool grouped : {false, true}) {
			for (idx_t i = 0; i < n; i++) {
				ids.set_index(i, grouped ? (i * width / n) : ((i * 37 + 3) % width));
			}
			Vector input(child, ids, n);
			auto native = [&]() {
				DictionarySummary summary;
				for (auto x : input.ValidValues<int64_t>()) {
					auto value = x.GetValue();
					summary.sum += value;
					summary.count++;
					summary.minimum = MinValue(summary.minimum, value);
					summary.maximum = MaxValue(summary.maximum, value);
				}
				return summary;
			};
			auto expected = native();
			auto run = [&](bool fixed) {
				auto before = Clock::now();
				for (idx_t j = 0; j < 32; j++) {
					auto actual = fixed ? code->Summarize(input) : std::optional<DictionarySummary>(native());
					if (!actual || actual->sum != expected.sum || actual->count != expected.count ||
					    actual->minimum != expected.minimum || actual->maximum != expected.maximum) {
						return 0.;
					}
				}
				return std::chrono::duration<double, std::nano>(Clock::now() - before).count();
			};
			auto a = run(false), b = run(true), c = run(true), d = run(false);
			if (!a || !b || !c || !d) {
				return nullptr;
			}
			report.validation_rows += 64 * n;
			report.native_ns += a + d;
			report.fixed_ns += b + c;
			min_gain = std::min(min_gain, 1 - (b + c) / (a + d));
		}
	}
	report.savings_ns = report.forecast.Estimate(min_gain);
	return code;
}

static unique_ptr<CompiledFilter> EvaluateProbe(const HotFilter &hot, MaintenanceReport &report,
                                                const shared_ptr<JitPageBudget> &pages) {
	auto expr = FilterExperiment::DirectPredicate();
	auto binding = FilterBinding::LowerRow(*expr);
	report.status = MaintenanceStatus::INVALID;
	if (!binding || !hot.graph.Matches(binding->Graph())) {
		return nullptr;
	}
	auto start = std::chrono::steady_clock::now();
	auto code = make_uniq<CompiledFilter>(*binding, true, SetVariant::LINEAR, pages, report.small_direct);
	report.compilation_ns =
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
	constexpr idx_t size = 4096;
	constexpr int32_t lower = -173;
	std::array<uint64_t, size + 1> directory {};
	Vector keys(LogicalType::INTEGER), ptrs(LogicalType::POINTER), control(LogicalType::POINTER);
	SelectionVector matches(STANDARD_VECTOR_SIZE), expected(STANDARD_VECTOR_SIZE);
	for (bool holes : {false, true}) {
		for (idx_t j = 0; j < size; j++) {
			directory[j] =
			    (holes && j % 5 == 0) ? 0 : cast_pointer_to_uint64(reinterpret_cast<data_ptr_t>(&directory[j]));
		}
		for (idx_t n : {idx_t(256), idx_t(STANDARD_VECTOR_SIZE)}) {
			{
				auto writer = FlatVector::Writer<int32_t>(keys, n);
				for (idx_t j = 0; j < n; j++) {
					writer.WriteValue(j == 0 ? INT32_MIN : j == 1 ? INT32_MAX : int32_t((j * 1193) % 4609) + lower);
				}
			}
			auto native = [&] {
				auto input = keys.Values<int32_t>();
				FlatVector::SetSize(control, n);
				auto pointers = FlatVector::ScatterWriter<data_ptr_t>(control);
				idx_t count = 0;
				for (auto entry : input) {
					auto slot = entry.IsValid() ? uint64_t(int64_t(entry.GetValue()) - lower) : size;
					auto value = slot < size ? directory[slot] : 0;
					pointers[entry.GetIndex()] = cast_uint64_to_pointer(value);
					if (value) {
						expected.set_index(count++, entry.GetIndex());
					}
				}
				return count;
			};
			auto fixed = [&] {
				return code->TryDirect(keys, {directory.data(), directory.size()}, lower, ptrs, matches, nullptr);
			};
			auto count = native();
			if (fixed() != count) {
				return nullptr;
			}
			auto a = ptrs.Values<data_ptr_t>();
			auto b = control.Values<data_ptr_t>();
			for (idx_t j = 0; j < n; j++) {
				if (a[j].GetValue() != b[j].GetValue() ||
				    (j < count && matches.get_index(j) != expected.get_index(j))) {
					return nullptr;
				}
			}
			report.validation_rows += n;
		}
	}
	return code;
}
unique_ptr<CompiledFilter> EvaluateFilter(ClientContext &context, const HotFilter &hot, MaintenanceReport &report,
                                          const shared_ptr<JitPageBudget> &pages, unique_ptr<SetCostModel> &model) {
	if (!HasValidationCorpus(hot.graph) && !(report.dictionary_scan && hot.graph.IsIndexedComparison())) {
		report.status = MaintenanceStatus::UNSUPPORTED;
		return nullptr;
	}
	if (hot.graph.IsDirectProbe()) {
		return EvaluateProbe(hot, report, pages);
	}
	auto predicate = EvaluationPredicate(context, hot.graph);
	if (!predicate) {
		report.status = MaintenanceStatus::UNSUPPORTED;
		return nullptr;
	}
	auto binding = (report.dictionary_scan || hot.graph.IsDictionaryPredicate() || hot.graph.IsDoubleThreshold())
	                   ? FilterBinding::LowerScan(*predicate)
	                   : FilterBinding::Lower(*predicate);
	if (!binding || !binding->Graph().Matches(hot.graph)) {
		report.status = MaintenanceStatus::UNSUPPORTED;
		return nullptr;
	}
	auto started = std::chrono::steady_clock::now();
	auto code = make_uniq<CompiledFilter>(std::move(*binding), true, SetVariant::LINEAR, pages);
	auto calibration = std::chrono::steady_clock::now();
	report.compilation_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(calibration - started).count();
	ExpressionExecutor native(context, *predicate);
	SelectionVector reference(STANDARD_VECTOR_SIZE), result(STANDARD_VECTOR_SIZE);
	report.status = MaintenanceStatus::INVALID;
	double min_gain = 1;
	double contrast_gain = 1;
	bool reuse_contrast = false;
#ifdef SELFEVOL_JITLINK_BUDGET
	// EvaluationPredicate fixes the SMALLINT literals by arity. Only the second seed is independent of workload.
	auto batch = pages && hot.graph.IsSmallIntSet() ? pages->ContrastBatch() : nullptr;
	if (batch) {
		reuse_contrast = JitPageBudget::TakeContrast(*batch, hot.graph.GetRegion().constant_count, contrast_gain);
	}
#endif
	auto validate = [&](DataChunk &input, bool contrast = false) {
		auto hits = native.SelectExpression(input, reference);
		if (code->TrySelect(input, result, true) != hits ||
		    (hot.graph.IsSmallIntSet() && (code->TryCount(input) != hits || code->GenericCount(input) != hits))) {
			return false;
		}
		for (idx_t i = 0; i < hits; i++) {
			if (reference.get_index(i) != result.get_index(i)) {
				return false;
			}
		}
		if (contrast && reuse_contrast) {
			min_gain = std::min(min_gain, contrast_gain);
			return true;
		}
		constexpr idx_t repeats = 32;
		auto time = [&](bool fixed, bool cardinality = false) {
			auto start = std::chrono::steady_clock::now();
			for (idx_t i = 0; i < repeats; i++) {
				auto count = cardinality ? code->TryCount(input).value()
				             : fixed     ? code->TrySelect(input, result, true).value()
				                         : native.SelectExpression(input, reference);
				if (count != hits) {
					throw InternalException("Inconsistent filter output");
				}
			}
			return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
		};
		const bool both = hot.graph.IsSmallIntSet();
		// Pair both entry points with the same baseline. Use the slower entry and the median per layout.
		std::array<double, 3> gains {};
		const idx_t rounds = both ? gains.size() : 1;
		for (idx_t round = 0; round < rounds; round++) {
			auto base = time(false);
			auto compiled = time(true);
			if (both) {
				auto count_cost = time(true, true);
				count_cost += time(true, true);
				compiled = std::max(compiled + time(true), count_cost);
			} else {
				compiled += time(true);
			}
			base += time(false);
			report.validation_rows += (both ? 4 : 2) * repeats * input.size();
			report.native_ns += base;
			report.fixed_ns += compiled;
			gains[round] = base > 0 ? 1 - compiled / base : 0.;
		}
		if (both) {
			std::sort(gains.begin(), gains.end());
		}
		if (contrast) {
			contrast_gain = std::min(contrast_gain, gains[rounds / 2]);
		}
		min_gain = std::min(min_gain, gains[rounds / 2]);
		return true;
	};
	if (report.dictionary_scan || hot.graph.IsDictionaryPredicate()) {
		// This replay measures indexed selection only. Validate the compiled dictionary predicate separately.
		if (!SparseSelection::Available()) {
			report.status = MaintenanceStatus::UNSUPPORTED;
			return nullptr;
		}
		constexpr idx_t n = STANDARD_VECTOR_SIZE;
		for (auto seed : {42, 907}) {
			std::mt19937 rng(seed);
			DataChunk input;
			auto type = hot.graph.GetRegion().nodes[0].source_type;
			if (type == LogicalTypeId::SMALLINT) {
				input.Initialize(context, {LogicalType::SMALLINT});
				auto writer = FlatVector::Writer<int16_t>(input.data[0], n);
				for (idx_t j = 0; j < n; j++) {
					if (j % 19 == 0) {
						writer.WriteNull();
					} else {
						auto inclusive =
						    hot.graph.GetRegion().nodes[2].operation == ExpressionType::COMPARE_GREATERTHANOREQUALTO;
						writer.WriteValue(j <= 3 ? 4 : inclusive ? 1 : 2);
					}
				}
			} else if (type == LogicalTypeId::BIGINT) {
				input.Initialize(context, {LogicalType::BIGINT});
				auto writer = FlatVector::Writer<int64_t>(input.data[0], n);
				for (idx_t j = 0; j < n; j++) {
					if (j % 19 == 0) {
						writer.WriteNull();
					} else {
						writer.WriteValue(int64_t(j) - 65);
					}
				}
			} else if (type == LogicalTypeId::VARCHAR && report.dictionary_scan) {
				input.Initialize(context, {LogicalType::VARCHAR});
				auto writer = FlatVector::Writer<string_t>(input.data[0], n);
				auto null_check = hot.graph.GetRegion().nodes[1].kind == SuboperatorType::IS_NOT_NULL;
				for (idx_t j = 0; j < n; j++) {
					if (j % 19 == 0 || (null_check && j > 3)) {
						writer.WriteNull();
					} else {
						writer.WriteValue(j <= 3 ? string_t("first") : string_t("other"));
					}
				}
			} else if (hot.graph.IsContains() || hot.graph.IsVarcharEquality()) {
				input.Initialize(context, {LogicalType::VARCHAR});
				auto writer = FlatVector::Writer<string_t>(input.data[0], n);
				for (idx_t j = 0; j < n; j++) {
					if (j % 19 == 0) {
						writer.WriteNull();
					} else {
						writer.WriteValue(j == 4 ? string_t("a needle in hay") : string_t("other"));
					}
				}
			} else {
				input.Initialize(context, {LogicalType::DATE});
				auto writer = FlatVector::Writer<date_t>(input.data[0], n);
				for (idx_t j = 0; j < n; j++) {
					if (j % 19 == 0) {
						writer.WriteNull();
					} else {
						writer.WriteValue(date_t(static_cast<int32_t>(j) - 65));
					}
				}
			}
			input.CheckCardinality(n);
			auto hits = native.SelectExpression(input, reference);
			const idx_t expected = type == LogicalTypeId::BIGINT ? 2
			                       : (hot.graph.IsContains() || hot.graph.IsVarcharEquality() ||
			                          (type == LogicalTypeId::DATE && report.dictionary_scan))
			                           ? 1
			                           : 3;
			if (hits != expected || hits > SparseSelection::CAPACITY || code->TrySelect(input, result, true) != hits) {
				return nullptr;
			}
			SparseSelection sparse;
			std::array<bool, n> mask {};
			for (idx_t j = 0; j < hits; j++) {
				if (reference.get_index(j) != result.get_index(j)) {
					return nullptr;
				}
				mask[result.get_index(j)] = true;
				sparse.keys[j] = result.get_index(j);
			}
			for (idx_t i = hits; i < sparse.keys.size(); i++) {
				sparse.keys[i] = sparse.keys.front();
			}
			SelectionVector ids(n);
			for (idx_t j = 0; j < n; j++) {
				ids.set_index(j, rng() % ((hot.graph.IsContains() || hot.graph.IsVarcharEquality()) ? 23 : n));
			}
			for (bool grouped : {false, true}) {
				if (grouped) {
					std::sort(ids.data(), ids.data() + n);
				}
				auto run = [&](bool fixed, idx_t count) {
					return fixed ? sparse.Select(ids, result, count)
					             : SelectionVector::SelectFromBoolean(mask.data(), &ids, count,
					                                                  array_ptr<sel_t>(reference.data(), n));
				};
				for (auto count : {n - 1, n}) {
					auto expected = run(false, count);
					if (run(true, count) != expected ||
					    !std::equal(reference.data(), reference.data() + expected, result.data())) {
						return nullptr;
					}
				}
				auto expected_hits = run(false, n);
				auto time = [&](bool fixed) {
					auto start = std::chrono::steady_clock::now();
					idx_t selected = 0;
					for (idx_t j = 0; j < 64; j++) {
						selected += run(fixed, n);
					}
					if (selected != 64 * expected_hits) {
						throw InternalException("Dictionary selection changed during calibration");
					}
					return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
				};
				auto base = time(false);
				auto compiled = time(true);
				compiled += time(true);
				base += time(false);
				report.validation_rows += 128 * n;
				report.native_ns += base;
				report.fixed_ns += compiled;
				min_gain = std::min(min_gain, base > 0 ? 1 - compiled / base : 0.);
			}
		}
		report.savings_ns = report.forecast.Estimate(min_gain);
		return code;
	}
	const bool small_set = hot.graph.IsSmallIntSet();
	// Independent seeds, each in random and grouped order. All cases must pass.
	for (auto seed : {42, 907}) {
		for (bool grouped : {false, true}) {
			std::mt19937 rng(seed);
			if (report.flat_scan) {
				for (idx_t n : {idx_t(256), idx_t(STANDARD_VECTOR_SIZE)}) {
					DataChunk input;
					input.Initialize(context, {LogicalType::BIGINT});
					vector<int64_t> values(n);
					for (auto &v : values) {
						v = int64_t(rng() % 100) - (grouped ? 20 : 40);
					}
					values[0] = INT64_MIN;
					values[1] = INT64_MAX;
					if (grouped) {
						std::sort(values.begin(), values.end());
					}
					{
						auto writer = FlatVector::Writer<int64_t>(input.data[0], n);
						for (auto v : values) {
							writer.WriteValue(v);
						}
					}
					input.CheckCardinality(n);
					if (!validate(input)) {
						return nullptr;
					}
				}
				continue;
			}
			if (hot.graph.IsDoubleThreshold()) {
				for (idx_t n : {idx_t(256), idx_t(STANDARD_VECTOR_SIZE)}) {
					DataChunk input;
					input.Initialize(context, {LogicalType::DOUBLE});
					vector<double> values(n);
					for (auto &v : values) {
						v = static_cast<double>(rng() % 100) - (grouped ? 20 : 40);
					}
					if (grouped) {
						std::sort(values.begin(), values.end());
					}
					values.front() = -0.0;
					values.back() = std::numeric_limits<double>::quiet_NaN();
					{
						auto writer = FlatVector::Writer<double>(input.data[0], n);
						for (auto v : values) {
							writer.WriteValue(v);
						}
					}
					input.CheckCardinality(n);
					if (!validate(input)) {
						return nullptr;
					}
				}
				continue;
			}
			if (hot.graph.IsOrderedPair()) {
				DataChunk input;
				input.Initialize(context, {LogicalType::BIGINT, LogicalType::BIGINT});
				constexpr idx_t n = STANDARD_VECTOR_SIZE;
				for (idx_t col = 0; col < 2; col++) {
					vector<int64_t> values(n);
					for (auto &v : values) {
						v = int64_t(rng() % (col ? 127 : 5)) - (col ? 63 : 2);
					}
					values.front() = INT64_MIN;
					values.back() = INT64_MAX;
					if (grouped && !col) {
						std::sort(values.begin(), values.end());
					}
					auto writer = FlatVector::Writer<int64_t>(input.data[col], n);
					for (auto v : values) {
						writer.WriteValue(v);
					}
				}
				input.CheckCardinality(n);
				if (!validate(input)) {
					return nullptr;
				}
				SelectionVector ids(n);
				for (idx_t j = 0; j < n; j++) {
					ids.set_index(j, (j * 31) % (n / 2));
				}
				input.data[0].Slice(ids, n);
				if (!validate(input)) {
					return nullptr;
				}
				auto &validity = FlatVector::ValidityMutable(input.data[1]);
				for (idx_t j = 0; j < n; j += 13) {
					validity.SetInvalid(j);
				}
				if (!validate(input)) {
					return nullptr;
				}
				continue;
			}
			if (hot.graph.IsBigIntPredicate()) {
				vector<int64_t> values(STANDARD_VECTOR_SIZE);
				const auto width = hot.graph.GetRegion().constant_count + 3;
				for (auto &value : values) {
					value = int64_t(rng() % width) - 2;
				}
				values.front() = INT64_MIN;
				values.back() = INT64_MAX;
				if (grouped) {
					std::sort(values.begin(), values.end());
				}
				DataChunk input;
				input.Initialize(context, {LogicalType::BIGINT});
				{
					auto writer = FlatVector::Writer<int64_t>(input.data[0], values.size());
					for (auto value : values) {
						writer.WriteValue(value);
					}
				}
				input.CheckCardinality(values.size());
				if (!validate(input)) {
					return nullptr;
				}
				auto &mask = FlatVector::ValidityMutable(input.data[0]);
				for (idx_t i = 3; i < values.size(); i += 17) {
					mask.SetInvalid(i);
				}
				if (!validate(input)) {
					return nullptr;
				}
				SelectionVector ids(values.size());
				for (idx_t i = 0; i < values.size(); i++) {
					ids.set_index(i, (i * 31) % (values.size() / 2));
				}
				input.Slice(ids, values.size());
				if (!validate(input)) {
					return nullptr;
				}
				Vector constant(grouped ? Value(LogicalType::BIGINT) : Value::BIGINT(0), count_t(values.size()));
				input.data[0].Reference(constant);
				if (!validate(input)) {
					return nullptr;
				}
				continue;
			}
			if (hot.graph.IsCheckedCastComparison()) {
				// Choose values on either side of the synthetic threshold, including equality for inclusive predicates.
				auto &nodes = hot.graph.GetRegion().nodes;
				auto op = nodes[nodes.size() - 2].operation;
				auto hit = op == ExpressionType::COMPARE_GREATERTHAN ? INT32_MAX
				           : op == ExpressionType::COMPARE_LESSTHAN  ? INT32_MIN
				                                                     : 0;
				auto miss =
				    op == ExpressionType::COMPARE_GREATERTHAN || op == ExpressionType::COMPARE_GREATERTHANOREQUALTO
				        ? INT32_MIN
				        : INT32_MAX;
				auto rate = seed == 42 ? double(hot.work.hits) / hot.work.rows : 0.5;
				vector<int64_t> values(STANDARD_VECTOR_SIZE);
				for (auto &value : values) {
					value = std::generate_canonical<double, 32>(rng) < rate ? hit : miss;
				}
				if (grouped) {
					std::sort(values.begin(), values.end());
				}
				DataChunk input;
				input.Initialize(context, {LogicalType::BIGINT});
				{
					auto writer = FlatVector::Writer<int64_t>(input.data[0], values.size());
					for (auto value : values) {
						writer.WriteValue(value);
					}
				}
				input.CheckCardinality(values.size());
				if (!validate(input)) {
					return nullptr;
				}
				auto &mask = FlatVector::ValidityMutable(input.data[0]);
				for (idx_t i = 0; i < values.size(); i += 17) {
					mask.SetInvalid(i);
				}
				if (!validate(input) ||
				    !std::equal(values.begin(), values.end(), FlatVector::GetData<int64_t>(input.data[0]))) {
					return nullptr;
				}
				SelectionVector selection(values.size());
				for (idx_t j = 0; j < values.size(); j++) {
					selection.set_index(j, (j * 31) % (values.size() / 2));
				}
				input.Slice(selection, values.size());
				if (!validate(input)) {
					return nullptr;
				}
				continue;
			}
			if (small_set || hot.graph.IsBigIntSet()) {
				auto validate_set = [&](auto sample, const LogicalType &type) {
					using T = decltype(sample);
					// Use synthetic bindings only. Exercise both observed and contrasting hit rates.
					const auto arity = hot.graph.GetRegion().constant_count;
					const auto rate = seed == 42 ? double(hot.work.hits) / hot.work.rows : 0.5;
					vector<T> values(STANDARD_VECTOR_SIZE);
					for (auto &value : values) {
						value = std::generate_canonical<double, 32>(rng) < rate
						            ? static_cast<T>(int(rng() % arity) - 1)
						            : static_cast<T>(-2 - int(rng() % 1024));
					}
					if (grouped) {
						std::sort(values.begin(), values.end());
					}
					DataChunk input;
					input.Initialize(context, {type});
					{
						auto writer = FlatVector::Writer<T>(input.data[0], values.size());
						for (auto value : values) {
							writer.WriteValue(value);
						}
					}
					input.CheckCardinality(values.size());
					if (!validate(input, small_set && seed == 907) ||
					    !std::equal(values.begin(), values.end(), FlatVector::GetData<T>(input.data[0]))) {
						return false;
					}
					// Verify nullable dictionary entries and non-monotone row mappings too.
					Vector child(type);
					{
						auto writer = FlatVector::Writer<T>(child, arity + 2);
						for (idx_t j = 0; j < arity + 2; j++) {
							writer.WriteValue(static_cast<T>(int(j) - 1));
						}
					}
					FlatVector::ValidityMutable(child).SetInvalid(arity + 1);
					SelectionVector ids(values.size());
					for (idx_t j = 0; j < values.size(); j++) {
						auto v = values[j];
						ids.set_index(j, v >= -1 ? idx_t(v + 1) : arity + (j % 2));
					}
					input.data[0].Slice(child, ids, values.size());
					if (input.data[0].GetVectorType() != VectorType::DICTIONARY_VECTOR ||
					    !validate(input, small_set && seed == 907)) {
						return false;
					}
					return true;
				};
				if (!(small_set ? validate_set(int16_t(0), LogicalType::SMALLINT)
				                : validate_set(int64_t(0), LogicalType::BIGINT))) {
					return nullptr;
				}
				continue;
			}
			using Row = std::array<int32_t, 6>;
			vector<Row> rows(STANDARD_VECTOR_SIZE);
			for (auto &r : rows) {
				for (auto &v : r) {
					v = int32_t(rng() % 2);
				}
			}
			if (grouped) {
				std::sort(rows.begin(), rows.end());
			}
			DataChunk input;
			input.Initialize(context, vector<LogicalType>(6, LogicalType::INTEGER));
			for (idx_t col = 0; col < 6; col++) {
				auto writer = FlatVector::Writer<int32_t>(input.data[col], rows.size());
				for (auto &row : rows) {
					writer.WriteValue(row[col]);
				}
			}
			input.CheckCardinality(rows.size());
			if (!validate(input)) {
				return nullptr;
			}
			for (idx_t col = 0; col < 6; col++) {
				auto data = FlatVector::GetData<int32_t>(input.data[col]);
				for (idx_t i = 0; i < rows.size(); i++) {
					if (data[i] != rows[i][col]) {
						return nullptr;
					}
				}
			}
		}
	}
	if (small_set) {
		model = make_uniq<SetCostModel>(hot.graph);
		using Samples = SetCostModel::Samples;
		Samples samples[3][2] {};
		for (bool dense : {false, true}) {
			auto measure = [&](idx_t n, idx_t entries, double Samples::*field) {
				DataChunk input;
				input.Initialize(context, {LogicalType::SMALLINT});
				auto &column = input.data[0];
				auto count = entries ? entries : n;
				{
					auto writer = FlatVector::Writer<int16_t>(column, count);
					for (idx_t j = 0; j < count; j++) {
						writer.WriteValue(dense ? -1 : -10);
					}
				}
				if (entries) {
					SelectionVector ids(n);
					for (idx_t j = 0; j < n; j++) {
						ids.set_index(j, (j * 37 + 3) % entries);
					}
					Vector dictionary(column, ids, n);
					column.Reference(dictionary);
				}
				input.CheckCardinality(n);
				auto hits = native.SelectExpression(input, reference);
				if (hits != (dense ? n : 0) || code->TryCount(input) != hits) {
					return false;
				}
				constexpr idx_t repeats = 32;
				double elapsed[3] {};
				for (auto fixed : {0U, 1U, 2U, 2U, 1U, 0U}) {
					auto start = std::chrono::steady_clock::now();
					for (idx_t j = 0; j < repeats; j++) {
						auto actual = fixed == 2 ? code->GenericCount(input).value()
						              : fixed    ? code->TryCount(input).value()
						                         : native.SelectExpression(input, reference);
						if (actual != hits) {
							return false;
						}
					}
					elapsed[fixed] +=
					    std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
				}
				for (idx_t arm = 0; arm < 3; arm++) {
					samples[arm][dense].*field = elapsed[arm] / (2 * repeats);
				}
				report.validation_rows += 2 * repeats * n;
				return true;
			};
			if (!measure(SetCostModel::SHORT_ROWS, 0, &Samples::flat_short) ||
			    !measure(STANDARD_VECTOR_SIZE, 0, &Samples::flat_full) ||
			    !measure(SetCostModel::SHORT_ROWS, SetCostModel::SMALL_DICT, &Samples::dict_short) ||
			    !measure(STANDARD_VECTOR_SIZE, SetCostModel::SMALL_DICT, &Samples::dict_full) ||
			    !measure(STANDARD_VECTOR_SIZE, SetCostModel::LARGE_DICT, &Samples::dict_wide)) {
				return nullptr;
			}
		}
		model->Calibrate({}, samples[0][0], samples[0][1]);
		model->Calibrate(SetVariant::LINEAR, samples[1][0], samples[1][1]);
		model->CalibrateGeneric(samples[2][0], samples[2][1]);
#ifdef SELFEVOL_JITLINK_BUDGET
		if (batch && !reuse_contrast) {
			JitPageBudget::StoreContrast(*batch, hot.graph.GetRegion().constant_count, contrast_gain);
		}
#endif
	}
	report.calibration_ns =
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - calibration).count();
	report.savings_ns = report.forecast.Estimate(min_gain);
	return code;
}
} // namespace selfevol
} // namespace duckdb
