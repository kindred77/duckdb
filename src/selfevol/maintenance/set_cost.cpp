#include "duckdb/selfevol/maintenance/set_cost.hpp"
#include "duckdb/selfevol/kernel/input/smallint_set_input.hpp"
#include "duckdb/common/exception.hpp"
#include <algorithm>
#include <cmath>

namespace duckdb {
namespace selfevol {
SetCostModel::SetCostModel(const Program &graph_p) : graph(graph_p) {
	if (!graph.IsSmallIntSet()) {
		throw InvalidInputException("Expected a SMALLINT membership program");
	}
}

void SetCostModel::Calibrate(std::optional<SetVariant> variant, Samples samples, std::optional<Samples> dense) {
	if (variant && *variant != SetVariant::LINEAR && *variant != SetVariant::BITMAP &&
	    *variant != SetVariant::DICTIONARY_LOOKUP) {
		throw InvalidInputException("Invalid membership strategy");
	}
	for (auto &p : profiles) {
		if (p.variant == variant) {
			throw InvalidInputException("Duplicate membership cost profile");
		}
	}
	auto valid = [](double ns) {
		return std::isfinite(ns) && ns > 0;
	};
	auto supported = [&](const Samples &s) {
		return valid(s.dict_short) && valid(s.dict_full) && valid(s.dict_wide) &&
		       (variant == SetVariant::DICTIONARY_LOOKUP || (valid(s.flat_short) && valid(s.flat_full)));
	};
	if (!supported(samples) || (dense && !supported(*dense))) {
		throw InvalidInputException("Expected positive measured membership costs");
	}
	profiles.push_back({variant, samples, dense});
}

double SetCostModel::Estimate(const Profile &p, SetWork flat, SetWork dictionary, std::optional<idx_t> selected) {
	auto predict = [](SetWork w, double small, double full) {
		if (!w.rows) {
			return 0.;
		}
		// Clamp noise-induced negative slopes and setup costs.
		double slope = std::max(0., (full - small) / (STANDARD_VECTOR_SIZE - SHORT_ROWS));
		double setup = std::max(0., full - slope * STANDARD_VECTOR_SIZE);
		return setup * w.batches + slope * w.rows;
	};
	auto cost = [&](const Samples &s) {
		auto extra = std::max(0., double(dictionary.entries) - double(dictionary.batches) * SMALL_DICT);
		return predict(flat, s.flat_short, s.flat_full) + predict(dictionary, s.dict_short, s.dict_full) +
		       extra * std::max(0., s.dict_wide - s.dict_full) / (LARGE_DICT - SMALL_DICT);
	};
	auto ns = cost(p.samples);
	if (p.dense) {
		auto weight = selected ? double(*selected) / (double(flat.rows) + double(dictionary.rows)) : 0.5;
		ns = (1 - weight) * ns + weight * cost(*p.dense);
	}
	return ns;
}

void SetCostModel::CalibrateGeneric(Samples sparse, Samples dense) {
	if (generic) {
		throw InvalidInputException("Duplicate generic count profile");
	}
	SetCostModel checked(graph);
	checked.Calibrate({}, sparse, dense);
	generic = checked.profiles.front();
}
bool SetCostModel::PreferLinearCount(const FilterBinding &binding, idx_t rows, idx_t entries,
                                     std::optional<idx_t> selected) const {
	return SelectCount(binding, rows, entries, selected) == Path::LLVM;
}
SetCostModel::Path SetCostModel::SelectCount(const FilterBinding &binding, idx_t rows, idx_t entries,
                                             std::optional<idx_t> selected) const {
	if (!rows || rows > STANDARD_VECTOR_SIZE || entries > SmallIntSetInput::MAX_ENTRIES ||
	    (selected && *selected > rows) || !graph.Matches(binding.Graph())) {
		return Path::NATIVE;
	}
	SetWork flat, dict;
	if (entries) {
		dict = {rows, 1, entries};
	} else {
		flat = {rows, 1, 0};
	}
	double native = 0, linear = 0;
	for (auto &p : profiles) {
		if (!p.variant) {
			native = Estimate(p, flat, dict, selected);
		} else if (p.variant == SetVariant::LINEAR) {
			linear = Estimate(p, flat, dict, selected);
		}
	}
	if (!std::isfinite(native) || native <= 0) {
		return Path::NATIVE;
	}
	auto fallback = generic ? Estimate(*generic, flat, dict, selected) : native;
	if (linear > 0 && linear < std::min(native, fallback)) {
		return Path::LLVM;
	}
	return fallback < native ? Path::GENERIC : Path::NATIVE;
}

vector<SetCost> SetCostModel::Rank(const FilterBinding &binding, SetWork flat, SetWork dictionary,
                                   std::optional<idx_t> selected) const {
	auto valid = [](SetWork w) {
		return (!w.batches && !w.rows && !w.entries) ||
		       (w.batches && w.rows >= w.batches && double(w.rows) <= double(w.batches) * STANDARD_VECTOR_SIZE);
	};
	if ((selected && *selected > flat.rows && *selected - flat.rows > dictionary.rows) || !valid(flat) ||
	    !valid(dictionary) || flat.entries || dictionary.entries < dictionary.batches ||
	    double(dictionary.entries) > double(dictionary.batches) * SmallIntSetInput::MAX_ENTRIES) {
		throw InvalidInputException("Invalid membership work counts");
	}
	vector<SetCost> result;
	if (!graph.Matches(binding.Graph()) || (!flat.rows && !dictionary.rows)) {
		return result;
	}
	for (auto &p : profiles) {
		if (p.variant && (!CompiledFilter::Supports(binding, *p.variant) ||
		                  (*p.variant == SetVariant::DICTIONARY_LOOKUP && flat.rows))) {
			continue;
		}
		auto ns = Estimate(p, flat, dictionary, selected);
		if (std::isfinite(ns)) {
			result.push_back({p.variant, ns});
		}
	}
	std::stable_sort(result.begin(), result.end(), [](const SetCost &a, const SetCost &b) { return a.ns < b.ns; });
	return result;
}
} // namespace selfevol
} // namespace duckdb
