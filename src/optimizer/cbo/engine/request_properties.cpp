#include "duckdb/optimizer/cbo/engine/source_requests.hpp"
#include "fixed_request.hpp"
#include "candidate_preparation.hpp"
#include "../base/source_properties.hpp"

namespace duckdb {
namespace cbo {

class MappedProperties final : public PropertyDerivation {
public:
	MappedProperties(bool preserve_insertion_order, shared_ptr<const PhysicalOperator> definition, idx_t arity,
	                 DerivedProperties properties, vector<optional_idx> input_to_output,
	                 vector<optional_idx> output_to_input, vector<idx_t> partition_input,
	                 vector<idx_t> partition_output)
	    : preserve_insertion_order(preserve_insertion_order), definition(std::move(definition)), arity(arity),
	      properties(std::move(properties)), input_to_output(std::move(input_to_output)),
	      output_to_input(std::move(output_to_input)), partition_input(std::move(partition_input)),
	      partition_output(std::move(partition_output)) {
	}
	DerivedProperties Derive(const RequiredProperties &,
	                         const vector<reference<const DerivedProperties>> &selected) const override {
		const auto source_kind = definition->Sources();
		const auto source_child = definition->SourceChild();
		auto derived = properties;
		definition->DeriveProperties(selected, derived);

		auto sources = cbo::NativeChildSourceCapabilities(selected);
		if (!definition->HasContextualOrder() && (sources || source_kind == SourceBehavior::SINGLE) &&
		    selected.size() == arity) {
			cbo::SetNativeSourceProperties(
			    derived, DescribeSources(*definition, sources ? *sources : vector<PhysicalSourceCapabilities>()),
			    preserve_insertion_order);
		}
		if (definition->PreservesPartitions() && !selected.empty() &&
		    selected[0].get().partition_source.source.IsValid()) {
			auto &source = selected[0].get().partition_source;
			derived.partition_source.source = source.source;
			derived.partition_source.columns.resize(properties.columns.size());
			bool mapped = false;
			for (idx_t i = 0; i < output_to_input.size(); i++) {
				if (!output_to_input[i].IsValid()) {
					continue;
				}
				auto input = output_to_input[i].GetIndex();
				if (input >= source.columns.size()) {
					throw InternalException("Native partition source lost an input slot");
				}
				derived.partition_source.columns[i] = source.columns[input];
				mapped = mapped || source.columns[input].IsValid();
			}
			if (!mapped) {
				derived.partition_source = NativePartitionSource();
			}
		}
		derived.single_source = source_kind == SourceBehavior::SINGLE ||
		                        (source_kind == SourceBehavior::PROBE && selected.size() > source_child &&
		                         selected[source_child].get().single_source);
		if (source_kind == SourceBehavior::SINGLE) {
			derived.native_single_source = true;
		} else if (source_kind == SourceBehavior::MULTIPLE) {
			derived.native_single_source = false;
		} else if (selected.size() > source_child) {
			derived.native_single_source = cbo::NativeSingleSourceProof(selected[source_child]);
		}
		if (!partition_input.empty() && !selected.empty() &&
		    selected[0].get().single_value_partitions == partition_input) {
			derived.single_value_partitions = partition_output;
		}
		if (definition->PreservesOrder() && selected.size() > source_child) {
			derived.order.scope = selected[source_child].get().order.scope;
			for (auto key : selected[source_child].get().order.keys) {
				optional_idx output;
				if (key.slot < input_to_output.size()) {
					output = input_to_output[key.slot];
				}
				if (!output.IsValid()) {
					break;
				}
				key.slot = output.GetIndex();
				derived.order.keys.push_back(std::move(key));
			}
		}
		return derived;
	}

private:
	bool preserve_insertion_order;
	shared_ptr<const PhysicalOperator> definition;
	idx_t arity;
	DerivedProperties properties;
	vector<optional_idx> input_to_output;
	vector<optional_idx> output_to_input;

	vector<idx_t> partition_input;

	vector<idx_t> partition_output;
};
bool CandidatePreparation::PrepareProperties(SearchCandidate &result, DerivedProperties properties,
                                             RequestCostInputs &request_inputs, RequestProgress &progress,
                                             bool resume) {
	const auto &definition = result.op;
	const auto &children = result.children;
	const auto &required = request_inputs.required;
	auto &work = request_inputs.work;
	auto &layout = progress.slots;
	const auto &output_slots = *layout.outputs;
	auto &snapshot = query.memo.GetOperatorSnapshot(result.expression);
	auto &op = snapshot.GetOperator();
	const auto source_kind = definition->Sources();
	const auto source_child = definition->SourceChild();
	const bool can_push_order = request_inputs.scalar.can_push_order;
	const bool transparent = definition->PreservesOrder();
	const bool partition_transparent = definition->PreservesPartitions();
	if (!required.single_value_partitions.empty() && !partition_transparent &&
	    !(progress.request_cost && progress.request_cost->RequestsPartitions()) &&
	    properties.single_value_partitions != required.single_value_partitions) {
		return false;
	}
	auto &input_slots = layout.inputs;
	auto &child_slots = layout.child_slots;
	if (transparent && source_child + 1 == children.size()) {
		const auto &outputs = snapshot.GetOutputBindings();
		D_ASSERT(child_slots && source_child + 1 == children.size());
		const bool is_projection = definition->MapsExpressions();
		layout.output_to_input.resize(layout.columns.size());
		layout.input_to_output.resize(layout.requests[source_child].columns.size());
		for (auto &i = layout.output; i < outputs.size(); i++) {
			if (!layout.output_paid) {
				work.Step();
				layout.output_paid = true;
			}
			optional_idx raw;
			if (is_projection) {
				const auto &item = *op.expressions[i];
				raw = input_slots.Resolve(snapshot, item, work);
			} else {
				raw = input_slots.Find(snapshot, source_child, outputs[i], work);
			}
			layout.output_paid = false;
			if (!raw.IsValid()) {
				continue;
			}
			const auto target = output_slots.GetTarget(i);
			layout.output_to_input[target] = raw;
			// Repeated columns use the first canonical output, even after a group permutation.
			auto &output = layout.input_to_output[child_slots->GetTarget(raw.GetIndex())];
			if (!output.IsValid() || target < output.GetIndex()) {
				output = target;
			}
		}
	}

	if (partition_transparent) {
		while (layout.partition_input.size() < required.single_value_partitions.size()) {
			work.Step();
			auto slot = required.single_value_partitions[layout.partition_input.size()];
			if (slot >= layout.output_to_input.size() || !layout.output_to_input[slot].IsValid()) {
				return false;
			}
			const auto raw = layout.output_to_input[slot].GetIndex();
			layout.requests[0].single_value_partitions.push_back(raw);
			layout.partition_input.push_back(child_slots->GetTarget(raw));
		}
	}
	if (progress.request_cost && !progress.request_cost->RequireInputs(request_inputs, layout.requests)) {
		return false;
	}

	// Later costing and statistics work can still pause. Keep the original layout for that retry.
	properties.columns = resume ? layout.columns : std::move(layout.columns);
	auto child_requests = resume ? layout.requests : std::move(layout.requests);
	auto output_to_input = resume ? layout.output_to_input : std::move(layout.output_to_input);
	auto input_to_output = resume ? layout.input_to_output : std::move(layout.input_to_output);
	for (idx_t slot = 0; slot < child_requests.size(); slot++) {
		definition->RequireInput(slot, required, child_requests[slot]);
		if (definition->Role(slot) == cbo::InputRole::BUILD) {
			result.cost.build_child = slot;
		}
	}
	if (source_kind == SourceBehavior::PROBE && definition->Role(source_child) == cbo::InputRole::INPUT) {
		child_requests[source_child].single_source = required.single_source;
	}
	vector<idx_t> partition_input;
	if (partition_transparent) {
		partition_input = resume ? layout.partition_input : std::move(layout.partition_input);
	}
	const bool push_order = transparent && can_push_order;
	vector<optional_idx> order_inputs;
	if (push_order) {
		if (partition_transparent) {
			order_inputs = output_to_input;
		} else {
			order_inputs = std::move(output_to_input);
		}
	}
	// Selected children deliver properties in canonical coordinates.
	if (partition_transparent && child_slots && !child_slots->IsIdentity()) {
		auto &mapped = layout.partition_slots;
		mapped.reserve(output_to_input.size());
		while (mapped.size() < output_to_input.size()) {
			work.Step();
			auto slot = output_to_input[mapped.size()];
			mapped.push_back(slot.IsValid() ? optional_idx(child_slots->GetTarget(slot.GetIndex())) : slot);
		}
		output_to_input = resume ? mapped : std::move(mapped);
	}
	result.properties = make_shared_ptr<MappedProperties>(
	    query.preserve_insertion_order, definition, children.size(), std::move(properties), std::move(input_to_output),
	    std::move(output_to_input), std::move(partition_input), required.single_value_partitions);
	result.inputs = make_shared_ptr<FixedInputs>(
	    std::move(child_requests), push_order ? optional_idx(source_child) : optional_idx(), std::move(order_inputs));
	return true;
}

} // namespace cbo
} // namespace duckdb
