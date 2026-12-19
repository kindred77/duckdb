#include "duckdb/execution/operator/filter/physical_filter.hpp"
#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include <algorithm>

namespace duckdb {
namespace selfevol {
namespace {
class ProductSelectionState final : public OperatorState {
public:
	SelectionVector selected {STANDARD_VECTOR_SIZE};
};

class FilterProduct final : public PhysicalOperator {
public:
	FilterProduct(PhysicalPlan &plan, LogicalProjection &op, unique_ptr<ProjectionBinding> binding,
	              vector<int64_t> keys, FusionMode mode)
	    : PhysicalOperator(plan, PhysicalOperatorType::EXTENSION, op.types, op.estimated_cardinality),
	      binding(std::move(binding)), keys(std::move(keys)), fused(mode == FusionMode::FUSED) {
	}

	string GetName() const override {
		return fused ? "FUSED_PRODUCT" : "SPLIT_PRODUCT";
	}

	unique_ptr<OperatorState> GetOperatorState(ExecutionContext &) const override {
		return make_uniq<ProductSelectionState>();
	}

	void InitializeOutputChunk(Allocator &allocator, DataChunk &chunk) const override {
		vector<bool> initialize(types.size(), false);
		initialize[binding->output] = true;
		chunk.Initialize(allocator, types, initialize);
	}

	OperatorResultType Execute(ExecutionContext &, DataChunk &input, DataChunk &chunk, GlobalOperatorState &,
	                           OperatorState &state) const override {
		auto &selected = state.Cast<ProductSelectionState>().selected;
		if (input.size() > selected.Capacity() || input.size() > chunk.GetCapacity()) {
			throw InternalException("Filter product input exceeds batch capacity");
		}
		auto left = input.data[binding->slots[0]].Values<int64_t>();
		auto right = input.data[binding->slots[1]].Values<double>();
		auto &out = chunk.data[binding->output];
		idx_t count = 0;
		auto writer = FlatVector::Writer<double>(out, input.size());
		auto emit = [&](idx_t row, int64_t value) {
			auto factor = right[row];
			if (factor.IsValid()) {
				writer.WriteValue(static_cast<double>(value) * factor.GetValue());
			} else {
				writer.WriteNull();
			}
		};
		for (auto entry : left) {
			if (!entry.IsValid() || std::find(keys.begin(), keys.end(), entry.GetValue()) == keys.end()) {
				continue;
			}
			selected.set_index(count++, entry.GetIndex());
			if (fused) {
				emit(entry.GetIndex(), entry.GetValue());
			}
		}
		if (!fused) {
			for (idx_t i = 0; i < count; i++) {
				auto row = selected.get_index(i);
				emit(row, left[row].GetValue());
			}
		}
		writer.Truncate();
		// Truncate closes the writer but does not shrink its preallocated vector.
		FlatVector::SetSize(out, count);
		for (auto &ref : binding->references) {
			chunk.data[ref.first].Slice(input.data[ref.second], selected, count);
		}
		chunk.CheckCardinality(count);
		return OperatorResultType::NEED_MORE_INPUT;
	}

private:
	unique_ptr<ProjectionBinding> binding;
	vector<int64_t> keys;
	bool fused;
};
} // namespace

optional_ptr<PhysicalOperator> ProjectionExperiment::TryFuse(ClientContext &context, PhysicalPlanGenerator &generator,
                                                             LogicalProjection &op, PhysicalOperator &child) {
	if (child.type == PhysicalOperatorType::FILTER) {
		auto mode = ProjectionExperiment::Fusion(context);
		auto &filter = child.Cast<PhysicalFilter>();
		if (mode != FusionMode::OFF && !filter.kernel) {
			auto predicate = FilterBinding::Lower(*filter.expression);
			auto product = ProjectionExperiment::Describe(context, op.expressions);
			if (predicate && predicate->IsBigIntSet() && product && product->kind == ProjectionKind::PRODUCT &&
			    predicate->Columns().front() == product->slots.front()) {
				auto &result = generator.Make<FilterProduct>(op, std::move(product), predicate->BigIntKeys(), mode);
				result.children.push_back(filter.children[0]);
				return result;
			}
		}
	}
	return nullptr;
}
} // namespace selfevol
} // namespace duckdb
