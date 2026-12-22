#include "duckdb/selfevol/maintenance/automatic_maintenance.hpp"
#include "duckdb/selfevol/feedback/filter_observation.hpp"
#include "duckdb/selfevol/feedback/projection_observation.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include "duckdb/execution/perfect_hash_join_table.hpp"
#include "duckdb/planner/expression.hpp"
#include <algorithm>

namespace duckdb {
namespace selfevol {

static void EnableFilterExperiment(ClientContext &context, bool boundary, bool scan,
                                   MaintenanceFamily family = MaintenanceFamily::FILTER) {
	auto catalog = KernelCatalog::Get(context, family);
	FilterExperiment::Capture capture = [catalog, boundary, scan]() {
		auto snapshot = catalog->Capture();
		return [catalog, snapshot, boundary, scan](const Expression &expr) -> unique_ptr<FilterKernel> {
			if (scan && expr.GetExpressionType() != ExpressionType::CONJUNCTION_AND &&
			    expr.GetExpressionType() != ExpressionType::BOUND_FUNCTION &&
			    expr.GetExpressionType() != ExpressionType::COMPARE_EQUAL &&
			    expr.GetExpressionType() != ExpressionType::COMPARE_LESSTHANOREQUALTO &&
			    expr.GetExpressionType() != ExpressionType::COMPARE_LESSTHAN &&
			    expr.GetExpressionType() != ExpressionType::COMPARE_NOTEQUAL &&
			    expr.GetExpressionType() != ExpressionType::COMPARE_GREATERTHANOREQUALTO &&
			    expr.GetExpressionType() != ExpressionType::OPERATOR_NOT &&
			    expr.GetExpressionType() != ExpressionType::OPERATOR_IS_NOT_NULL &&
			    expr.GetExpressionType() != ExpressionType::COMPARE_GREATERTHAN) {
				return nullptr;
			}
			auto binding = scan ? FilterBinding::LowerScan(expr) : FilterBinding::Lower(expr);
			if (!binding || (boundary && !binding->Graph().IsOrderedPair()) ||
			    (scan && !binding->Graph().IsDictionaryPredicate() && !binding->Graph().IsDoubleThreshold() &&
			     !binding->Graph().IsBigIntThreshold() && !binding->Graph().IsIndexedComparison())) {
				return nullptr;
			}
			auto candidate = snapshot.LookupBinding(*binding);
			if (!candidate || (binding->Graph().IsIndexedComparison() && candidate->dictionary_scan != scan)) {
				return nullptr;
			}
			auto lease = catalog->Bind(snapshot, *candidate, std::move(*binding));
			if (!lease) {
				throw InvalidInputException("Selected filter version is unavailable");
			}
			return std::move(lease);
		};
	};
	if (boundary) {
		FilterExperiment::EnableBoundary(context, std::move(capture));
	} else {
		FilterExperiment::Enable(context, std::move(capture), scan);
	}
}

void KernelCatalog::EnableExperiment(ClientContext &context, bool boundary) {
	EnableFilterExperiment(context, boundary, false);
}
void KernelCatalog::EnableCosting(ClientContext &context, double setup_work) {
	auto catalog = Get(context);
	FilterExperiment::EnableCosting(context, [catalog, setup_work] {
		auto snapshot = catalog->Capture();
		FilterExperiment::Offer offer = [snapshot, setup_work](const Expression &expr) -> std::optional<FilterChoice> {
			auto binding = FilterBinding::Lower(expr);
			if (!binding || !binding->IsSmallIntSet()) {
				return std::nullopt;
			}
			auto candidate = snapshot.LookupBinding(*binding);
			if (!candidate) {
				return std::nullopt;
			}
			auto &evidence = candidate->evidence;
			if (!evidence.validation_rows || !(evidence.validation_native_ns > 0) ||
			    !(evidence.validation_fixed_ns > 0)) {
				return std::nullopt;
			}
			return FilterChoice {candidate->version, candidate->abi.version,
			                     evidence.validation_fixed_ns / evidence.validation_native_ns, setup_work};
		};
		FilterExperiment::Binder bind = [snapshot, catalog](const Expression &expr) -> unique_ptr<FilterKernel> {
			auto binding = FilterBinding::Lower(expr);
			if (!binding || !binding->IsSmallIntSet()) {
				return nullptr;
			}
			auto candidate = snapshot.LookupBinding(*binding);
			return candidate ? catalog->Bind(snapshot, *candidate, std::move(*binding)) : nullptr;
		};
		return std::make_pair(std::move(offer), std::move(bind));
	});
}
void KernelCatalog::EnableScanExperiment(ClientContext &context) {
	EnableFilterExperiment(context, false, true);
}

namespace {
// The same probe contract observes native work and calibrates without publishing a lease.
class DirectTrial final : public FilterKernel {
public:
	DirectTrial(FilterWork &sample, mutex &lock, unique_ptr<FilterExecutable> code_p, bool small_p)
	    : work(sample), guard(lock), small(small_p), code(std::move(code_p)) {
	}
	bool ExpandDirectDomain() const override {
		return !small;
	}
	idx_t Id() const override {
		return code ? 1 : 0;
	}
	const char *Implementation() const override {
		return "direct_trial";
	}
	std::optional<idx_t> TrySelect(const DataChunk &, SelectionVector &) const override {
		return std::nullopt;
	}
	std::optional<idx_t> TryDirect(const Vector &keys, array_ptr<const uint64_t> table, int32_t lower, Vector &pointers,
	                               SelectionVector &out, optional_ptr<SelectionVector> mapping,
	                               std::optional<array_ptr<bool>> flags, idx_t domain) const override {
		const bool compact = (!flags ? table.size() : domain) <= PerfectHashJoinTable::DefaultRowCapacity();
		if (!code || compact != small || (small && flags)) {
			return std::nullopt;
		}
		auto result = code->TryDirect(keys, table, lower, pointers, out, mapping, flags, domain);
		if (result) {
			lock_guard<mutex> lock(guard);
			work.Add(keys.size(), *result, true, 0);
		}
		return result;
	}
	void RecordBoundary(idx_t rows, idx_t hits, uint64_t ns) const override {
		if (!code) {
			lock_guard<mutex> lock(guard);
			work.Add(rows, hits, true, ns);
		}
	}

private:
	FilterWork &work;
	mutex &guard;
	const bool small;
	unique_ptr<FilterExecutable> code;
};

void InstallDirect(ClientContext &context, FilterWork &work, mutex &guard, optional_ptr<const FilterExecutable> code,
                   shared_ptr<KernelCatalog> catalog, bool small) {
	FilterExperiment::EnableBoundary(
	    context,
	    [&, code, catalog, small] {
		    std::optional<KernelSnapshot> snapshot;
		    if (catalog) {
			    snapshot = catalog->Capture();
		    }
		    return [&, code, catalog, snapshot, small](const Expression &expr) -> unique_ptr<FilterKernel> {
			    auto binding = FilterBinding::LowerRow(expr);
			    if (!binding || !binding->Graph().IsDirectProbe()) {
				    return nullptr;
			    }
			    if (catalog) {
				    auto match = snapshot->LookupBinding(*binding);
				    return match ? catalog->Bind(*snapshot, *match, std::move(*binding)) : nullptr;
			    }
			    return make_uniq<DirectTrial>(work, guard, code ? code->BindCode(std::move(*binding)) : nullptr, small);
		    };
	    },
	    true);
}
} // namespace
static std::optional<AggregateExperiment::RankMode> RankModeFor(MaintenanceFamily family) {
	using Mode = AggregateExperiment::RankMode;
	switch (family) {
	case MaintenanceFamily::RANK:
		return Mode::ANY;
	case MaintenanceFamily::INLINE_KEYS:
		return Mode::INLINE_KEYS;
	case MaintenanceFamily::BUFFERED_KEYS:
		return Mode::BUFFERED_KEYS;
	case MaintenanceFamily::ENCODED_TOP:
		return Mode::ENCODED_TOP;
	case MaintenanceFamily::SCALAR_ORDER:
		return Mode::SCALAR_ORDER;
	case MaintenanceFamily::PAIR_ORDER:
		return Mode::PAIR_ORDER;
	case MaintenanceFamily::DATE_ORDER:
		return Mode::DATE_ORDER;
	case MaintenanceFamily::WIDE_PAIR:
		return Mode::WIDE_PAIR;
	case MaintenanceFamily::NARROW_SUFFIX:
		return Mode::NARROW_SUFFIX;
	case MaintenanceFamily::BYTE_BUCKET:
		return Mode::BYTE_BUCKET;
	case MaintenanceFamily::TAIL_HEAP:
		return Mode::TAIL_HEAP;
	case MaintenanceFamily::MIXED_RADIX:
		return Mode::MIXED_RADIX;
	case MaintenanceFamily::ORDERED_BIN:
		return Mode::ORDERED_BIN;
	case MaintenanceFamily::NULL_SLICE:
		return Mode::NULL_SLICE;
	case MaintenanceFamily::MONOTONE_SLICE:
		return Mode::MONOTONE_SLICE;
	case MaintenanceFamily::DATE_EDGE:
		return Mode::DATE_EDGE;
	case MaintenanceFamily::REVERSE_BIN:
		return Mode::REVERSE_BIN;
	case MaintenanceFamily::COMPACT_PREFIX:
		return Mode::COMPACT_PREFIX;
	case MaintenanceFamily::TEXT_ORDER:
		return Mode::TEXT_ORDER;
	case MaintenanceFamily::MERGE_OFFSET:
		return Mode::MERGE_OFFSET;
	default:
		return std::nullopt;
	}
}
void AutomaticMaintenance::Install(ClientContext &context) {
	if (IsDirect()) {
		work = {};
		InstallDirect(context, work, work_lock, nullptr, phase == Phase::TRAIN ? nullptr : catalog,
		              family == Family::SMALL_DIRECT_JOIN);
		return;
	}
	if (phase == Phase::TRAIN) {
		if (family == Family::FILTER) {
			FilterObservation::Enable(context);
		} else if (IsScan()) {
			scans.clear();
			// Keep one accumulator per graph. Merge each executor once, including late Parquet row groups.
			struct ScanSample {
				shared_ptr<HotFilter> target;
				shared_ptr<mutex> guard;
				FilterWork work;
				~ScanSample() {
					lock_guard<mutex> lock(*guard);
					target->work.Accumulate(work);
				}
			};
			auto guard = make_shared_ptr<mutex>();
			FilterExperiment::ObserveScans(
			    context,
			    [this, guard](const Expression &expr) -> shared_ptr<FilterWork> {
				    auto binding = FilterBinding::LowerScan(expr);
				    if (!binding) {
					    return nullptr;
				    }
				    auto &graph = binding->Graph();
				    if (family == Family::TEXT_SCAN || family == Family::CONTAINS_SCAN) {
					    if (family == Family::TEXT_SCAN ? !graph.IsVarcharEquality() : !graph.IsContains()) {
						    return nullptr;
					    }
				    } else if (family == Family::DOUBLE_SCAN) {
					    if (!graph.IsDoubleThreshold()) {
						    return nullptr;
					    }
				    } else if (!graph.IsBigIntThreshold() ||
				               graph.GetRegion().nodes[2].operation == ExpressionType::COMPARE_LESSTHAN) {
					    return nullptr;
				    }
				    lock_guard<mutex> lock(*guard);
				    auto found = std::find_if(scans.begin(), scans.end(), [&](const shared_ptr<HotFilter> &entry) {
					    return entry->graph.Matches(binding->Graph());
				    });
				    if (found == scans.end()) {
					    if (scans.size() >= 64) {
						    return nullptr;
					    }
					    scans.push_back(make_shared_ptr<HotFilter>(HotFilter {binding->Graph(), 0, {}}));
					    found = scans.end() - 1;
				    }
				    auto sample = make_shared_ptr<ScanSample>();
				    sample->guard = guard;
				    sample->target = *found;
				    return shared_ptr<FilterWork>(sample, &sample->work);
			    },
			    family == Family::TEXT_SCAN || family == Family::CONTAINS_SCAN);
		} else if (IsProjection()) {
			ProjectionObservation::Enable(context, limits.projection_timed_blocks);
		} else {
			work = {};
			if (RankModeFor(family).has_value()) {
				AggregateExperiment::ObserveRank(
				    context,
				    [this](const FilterWork &local) {
					    lock_guard<mutex> guard(work_lock);
					    work.Accumulate(local);
				    },
				    *RankModeFor(family));
			} else {
				auto observe = [this](idx_t rows, uint64_t ns) {
					lock_guard<mutex> guard(work_lock);
					work.Add(rows, rows, true, ns);
				};
				if (family == Family::GROUP_SUM || family == Family::GROUP_COUNT) {
					AggregateExperiment::ObserveGroups(
					    context, observe, family == Family::GROUP_SUM ? BigIntReduction::SUM : BigIntReduction::COUNT);
				} else {
					AggregateExperiment::ObserveShared(context, observe, family == Family::TEXT_EXTREMA);
				}
			}
		}
	} else if (family == Family::FILTER && limits.filter_setup_work) {
		KernelCatalog::EnableCosting(context, *limits.filter_setup_work);
	} else if (family == Family::FILTER) {
		KernelCatalog::EnableExperiment(context);
	} else if (IsScan()) {
		EnableFilterExperiment(context, false, true, family);
	} else if (IsProjection()) {
		auto code = catalog->AcquireProjection(report.selected->graph);
		if (!code) {
			throw InvalidInputException("Projection version expired");
		}
		ProjectionExperiment::Enable(context, std::move(code));
	} else {
		aggregate = catalog->AcquireSummary(report.version);
		if (!aggregate) {
			throw InvalidInputException("Aggregate or rank version expired");
		}
		if (family == Family::GROUP_SUM || family == Family::GROUP_COUNT) {
			AggregateExperiment::EnableMany(context,
			                                {CompileBigIntAggregate(BigIntReduction::HOST_COUNT_STAR), aggregate});
		} else if (RankModeFor(family).has_value()) {
			AggregateExperiment::EnableRank(context, aggregate, *RankModeFor(family));
		} else {
			AggregateExperiment::EnableShared(context, aggregate);
		}
	}
}
void AutomaticMaintenance::Uninstall(ClientContext &context) {
	if (IsScan() || IsDirect()) {
		FilterExperiment::Disable(context);
	} else if (family != Family::FILTER && !IsProjection()) {
		AggregateExperiment::Disable(context);
	} else if (phase == Phase::TRAIN) {
		if (family == Family::FILTER) {
			FilterObservation::Disable(context);
		} else {
			ProjectionObservation::Disable(context);
		}
	} else if (family == Family::FILTER) {
		FilterExperiment::Disable(context);
	} else {
		ProjectionExperiment::Disable(context);
	}
}

bool AutomaticMaintenance::IsRank() const {
	return RankModeFor(family).has_value();
}

void AutomaticMaintenance::InstallPricing(ClientContext &context) {
	using Target = FilterExperiment::Target;
	if (!IsDirect() && !IsProjection() && family != Family::SUMMARY) {
		throw InvalidInputException("Unsupported operator pricing");
	}
	auto target = IsDirect() ? Target::JOIN : IsProjection() ? Target::PROJECTION : Target::SUMMARY;
	FilterExperiment::EnableOperatorPricing(context, target,
	                                        catalog->OperatorPrice(report, *limits.operator_setup_work));
}

void AutomaticMaintenance::RemovePricing(ClientContext &context) {
	FilterExperiment::DisableOperatorPricing(context);
}

void AutomaticMaintenance::RemoveDirectTrial(ClientContext &context) {
	FilterExperiment::Disable(context);
}

void AutomaticMaintenance::InstallDirectTrial(ClientContext &context, FilterWork &sample,
                                              optional_ptr<const FilterExecutable> code) {
	InstallDirect(context, sample, work_lock, code, nullptr, family == Family::SMALL_DIRECT_JOIN);
}

} // namespace selfevol
} // namespace duckdb
