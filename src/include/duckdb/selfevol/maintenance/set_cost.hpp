#pragma once
#include "duckdb/selfevol/compiler/compiled_filter.hpp"

namespace duckdb {
namespace selfevol {

//! One observed or estimated window of eligible batches. Unknown layouts stay native.
struct SetWork {
	idx_t rows = 0;
	idx_t batches = 0;
	idx_t entries = 0;
};

struct SetCost {
	//! Empty variant denotes DuckDB's native expression executor.
	std::optional<SetVariant> variant;
	double ns;
};

//! Experimental, per-Program calibration. No compilation, sampling or mutable optimizer state in Rank.
class SetCostModel {
public:
	explicit SetCostModel(const Program &graph);
	//! Measured per-batch nanoseconds for flat short/full and dictionary short/full/wide.
	static constexpr idx_t SHORT_ROWS = 64;
	static constexpr idx_t SMALL_DICT = 8;
	static constexpr idx_t LARGE_DICT = 128;
	struct Samples {
		double flat_short, flat_full, dict_short, dict_full, dict_wide;
	};
	void Calibrate(std::optional<SetVariant> variant, Samples samples, std::optional<Samples> dense = {});
	enum class Path : uint8_t { NATIVE, GENERIC, LLVM };
	void CalibrateGeneric(Samples sparse, Samples dense);
	Path SelectCount(const FilterBinding &binding, idx_t rows, idx_t entries, std::optional<idx_t> selected) const;
	bool PreferLinearCount(const FilterBinding &binding, idx_t rows, idx_t entries,
	                       std::optional<idx_t> selected) const;
	vector<SetCost> Rank(const FilterBinding &binding, SetWork flat, SetWork dictionary,
	                     std::optional<idx_t> selected = {}) const;

private:
	struct Profile {
		std::optional<SetVariant> variant;
		Samples samples;
		std::optional<Samples> dense;
	};
	static double Estimate(const Profile &p, SetWork flat, SetWork dictionary, std::optional<idx_t> selected);
	Program graph;
	vector<Profile> profiles;
	std::optional<Profile> generic;
};
} // namespace selfevol
} // namespace duckdb
