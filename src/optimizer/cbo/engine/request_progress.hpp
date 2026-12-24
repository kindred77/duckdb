#pragma once
#include "recipe_catalog.hpp"
#include "duckdb/optimizer/cbo/cost/cost_preparation.hpp"

namespace duckdb {
namespace cbo {

struct PendingRecipe {
	PendingRecipe(SearchCandidate &&candidate, idx_t estimated_rows)
	    : candidate(std::move(candidate)), estimated_rows(estimated_rows) {
	}

	SearchCandidate candidate;
	shared_ptr<const cbo::FamilyParameters> program;
	RegistrationProgress registration;
	idx_t estimated_rows;
	idx_t expression_count = 0;
	shared_ptr<const cbo::CostProgram> pricing;
	bool cost_ready = false;
};

struct InputLayout {
	optional<MemoSlotMapping> outputs;
	optional<MemoSlotMapping> child_slots;
	vector<optional_idx> partition_slots;
	vector<idx_t> partition_input;
	Memo::SlotMappingProgress walk;
	vector<PropertyColumn> columns;
	vector<RequiredProperties> requests;
	idx_t child = 0;
	InputSlots inputs;
	vector<optional_idx> output_to_input;
	vector<optional_idx> input_to_output;
	idx_t output = 0;
	bool output_paid = false;
};

struct RequestProgress {
	InputLayout slots;
	bool started = false;
	vector<CostRelation> cost_inputs;
	shared_ptr<const NativeStatisticsSnapshot> representative_input;
	unique_ptr<PendingRecipe> completion;
	unique_ptr<cbo::RequestCostTask> request_cost;
};
} // namespace cbo
} // namespace duckdb
