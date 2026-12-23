#pragma once
#include "request_progress.hpp"

namespace duckdb {
namespace cbo {

struct RequestProperties {
	SearchSnapshot &query;
	bool PrepareProperties(SearchCandidate &result, DerivedProperties properties, RequestCostInputs &request_inputs,
	                       RequestProgress &progress, bool resume);
};

} // namespace cbo
} // namespace duckdb
