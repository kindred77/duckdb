#include "../metadata/cost_metadata.hpp"
#include "duckdb/optimizer/cbo/engine/source_requests.hpp"
#include "duckdb/optimizer/cbo/operators/physical_pipeline.hpp"
#include "duckdb/optimizer/cbo/operators/family_parameters.hpp"
#include "duckdb/optimizer/cbo/operators/native_family.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_helper.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "../base/source_properties.hpp"
#include "../metadata/source_statistics.hpp"
namespace duckdb {
namespace cbo {
namespace {
struct SampleLayout {
	SampleLayout(MemoSlotMapping outputs, MemoSlotMapping inputs)
	    : outputs(std::move(outputs)), inputs(std::move(inputs)) {
	}
	MemoSlotMapping outputs;
	MemoSlotMapping inputs;
};

class SampleTask final : public CostPreparationTask {
public:
	SampleTask(shared_ptr<const SampleLayout> layout, bool pushed, bool ordered)
	    : layout(std::move(layout)), pushed(pushed), ordered(ordered) {
	}

private:
	shared_ptr<const SampleLayout> layout;
	const bool pushed;
	const bool ordered;
	struct SampleInputFrame {
		explicit SampleInputFrame(const CostContext &input) : input(input) {
		}
		reference<const CostContext> input;
		unique_ptr<LogicalOperator> node;
	};

	struct SampleCostProgress {
		vector<SampleInputFrame> stack;
		idx_t nodes = 0;
		optional_idx child_rows;
		optional<NativeSamplePlan> program;
		OrderSpec order;
		bool order_complete = false;
		vector<idx_t> mapping;
		idx_t mapped = 0;
		optional<NativeStatisticsView> view;
		idx_t column = 0;
	};

	// Native SAMPLE uses the selected tree's EstimateCardinality, independently of cost selectivity.
	void EstimateSampleInput(const CostContext &root, const SelectedCostInputs &selected, SampleCostProgress &cursor) {
		auto &memo = selected.memo;
		auto &context = selected.context;
		auto &work = selected.work;

		auto &stack = cursor.stack;
		if (stack.empty()) {
			stack.emplace_back(root);
		}
		while (!stack.empty()) {
			auto &frame = stack.back();
			auto &input = frame.input.get();
			if (!frame.node) {
				work.Step();
				if (stack.size() > 1000 || ++cursor.nodes > 100000) {
					throw InvalidInputException("Native sample cardinality description exceeds its limit");
				}
				const auto family = selected.family(input);
				if (input.enforcer) {
					if (input.children.size() != 1 || !input.children[0] ||
					    family != NativeFamily(NativePhysicalImplementation::ORDER)) {
						throw InternalException("Invalid native sample cardinality enforcer");
					}
					stack.emplace_back(*input.children[0]);
					continue;
				}
				if (input.children.size() != memo.GetChildGroups(input.expression).size()) {
					throw InternalException("Native sample cardinality selection has a different expression or arity");
				}
				frame.node = memo.GetOperatorSnapshot(input.expression).CopyOperatorWithoutChildren();
			}
			if (frame.node->children.size() < input.children.size()) {
				auto &child = input.children[frame.node->children.size()];
				if (!child) {
					throw InternalException("Native sample cardinality selection has a missing child");
				}
				stack.emplace_back(*child);
				continue;
			}
			auto node = std::move(frame.node);
			stack.pop_back();
			// Order enforcers have no logical node in the cardinality description.
			while (!stack.empty() && stack.back().input.get().enforcer) {
				stack.pop_back();
			}
			if (stack.empty()) {
				cursor.child_rows = node->EstimateCardinality(context);
			} else {
				stack.back().node->children.push_back(std::move(node));
			}
		}
	}

	SampleCostProgress cursor;

public:
	bool Apply(const SelectedCostInputs &task, CostInput &) override {
		auto &work = task.work;
		auto &result = task.selection;
		auto &owner = task.owner;
		auto &context = task.context;
		auto &memo = task.memo;
		auto expression = owner.expression;
		auto preserve_insertion_order = Settings::Get<PreserveInsertionOrderSetting>(context);
		auto native_threads = task.sources.native_threads;
		const auto &context_key = *owner.key;
		const auto &environment = context_key.environment;
		const auto &selected = owner.children;
		const auto &outputs = layout->outputs;
		const auto &inputs = layout->inputs;
		auto &input = selected[0]->properties;
		if (pushed && (!input.sample_scan_input ||
		               task.family(*selected[0]) != NativeFamily(NativePhysicalImplementation::TABLE_SCAN))) {
			throw InternalException("Native sampling scan selection lost its eligible leaf");
		}
		if (!input.native_source_order || !input.native_source_batch_index) {
			throw InternalException("Native SAMPLE child has unknown source capabilities");
		}
		auto &options = *memo.GetOperatorSnapshot(expression).GetOperator().Cast<LogicalSample>().sample_options;
		if (!cursor.child_rows.IsValid()) {
			EstimateSampleInput(*selected[0], task, cursor);
		}
		if (!cursor.program) {
			const auto child_rows = cursor.child_rows.GetIndex();
			work.Step();
			const bool preserve =
			    *input.native_source_order == OrderPreservationType::FIXED_ORDER ||
			    (*input.native_source_order == OrderPreservationType::INSERTION_ORDER && preserve_insertion_order);
			auto program = CreateNativeSamplePlan(options, child_rows, preserve,
			                                      preserve && native_threads > 1 && *input.native_source_batch_index);
			if (ordered) {
				if (!preserve) {
					return false;
				}
				program.limit_mode = NativeSampleLimitMode::STREAMING_ORDERED;
			}
			program.scan_pushdown = pushed;
			cursor.program.emplace(std::move(program));
		}
		auto &program = *cursor.program;
		const bool blocking = options.method == SampleMethod::RESERVOIR_SAMPLE;
		const bool owned = blocking || program.limit_mode == NativeSampleLimitMode::BATCH;
		SetNativeSourceProperties(
		    result.properties, SampleSources(program, {*input.native_source_order, *input.native_source_batch_index}),
		    preserve_insertion_order);
		result.properties.single_source = owned || input.single_source;
		result.properties.native_single_source = owned ? optional<bool>(true) : NativeSingleSourceProof(input);
		if (!blocking && !cursor.order_complete) {
			cursor.order.scope = input.order.scope;
			while (cursor.order.keys.size() < input.order.keys.size()) {
				work.Step();
				auto key = input.order.keys[cursor.order.keys.size()];
				auto position = inputs.FindSource(key.slot);
				if (!position.IsValid()) {
					break;
				}
				key.slot = outputs.GetTarget(position.GetIndex());
				cursor.order.keys.push_back(std::move(key));
			}
			cursor.order_complete = true;
		}
		auto &mapping = cursor.mapping;
		mapping.resize(outputs.GetColumnCount());
		for (auto &i = cursor.mapped; i < outputs.GetColumnCount(); i++) {
			work.Step();
			mapping[outputs.GetTarget(i)] = inputs.GetTarget(i);
		}
		const auto &bindings = memo.GetOriginalOutputBindings(context_key.group);
		optional<double> physical_rate;
		if (!options.is_percentage && options.method == SampleMethod::SYSTEM_SAMPLE) {
			physical_rate = MinValue(1.0, program.options->sample_rate);
		}
		auto derive_statistics = [&](const shared_ptr<const NativeStatisticsSnapshot> &source,
		                             const shared_ptr<const NativeStatisticsSnapshot> &output,
		                             shared_ptr<const NativeStatisticsSnapshot> &target) {
			if (target) {
				return;
			}
			if (!cursor.view) {
				work.Step();
				auto view = source->CopyDerivationInput(mapping, bindings, work.budget);
				view.grouping_set_rows.clear();
				auto relation =
				    RelationStatisticsHelper::ExtractSampleStats(view.relation, bindings, options, physical_rate);
				if (!relation) {
					throw InternalException("Native SAMPLE statistics lost the selected child domains");
				}
				view.relation = std::move(*relation);
				view.rows = source->rows.IsValid() ? optional_idx(view.GetEstimatedRows()) : optional_idx();
				view.source = view.rows.IsValid() ? StatisticsSource::NATIVE_ESTIMATE : StatisticsSource::UNKNOWN;
				cursor.view.emplace(std::move(view));
			}
			auto &view = *cursor.view;
			for (auto &i = cursor.column; i < view.columns.size(); i++) {
				work.Step();
				const auto &domain = view.relation.columns[i].current_domain;
				view.columns[i].distinct_count = domain.source == DistinctCountSource::CARDINALITY
				                                     ? optional_idx()
				                                     : optional_idx(domain.distinct_count.GetIndex());
			}
			target = make_shared_ptr<const NativeStatisticsSnapshot>(context_key.statistics, context_key.group, view,
			                                                         work.budget, output->group_version,
			                                                         output->dependencies);
			cursor.view.reset();
			cursor.column = 0;
		};
		if (!result.statistics) {
			result.statistics.emplace();
		}
		auto &pair = *result.statistics;
		derive_statistics(selected[0]->baseline_statistics, owner.baseline_statistics, pair.baseline);
		if (selected[0]->statistics == selected[0]->baseline_statistics &&
		    owner.statistics == owner.baseline_statistics) {
			pair.current = pair.baseline;
		} else {
			derive_statistics(selected[0]->statistics, owner.statistics, pair.current);
		}
		result.properties.order = std::move(cursor.order);
		const auto max_rows = selected[0]->statistics->max_cardinality;
		auto &cost = result.cost;
		cost.output = CostRelation::FromSingleHostStatistics(*pair.current);
		const auto local_rows = cost.output.local_rows;
		cost.output.has_unknown_rows = cost.output.has_unknown_rows || selected[0]->cost.statistics_unknown;
		cost.parallel = !blocking && ((options.is_percentage && (pushed || !options.repeatable)) ||
		                              (pushed && (program.limit_mode == NativeSampleLimitMode::BATCH ||
		                                          program.limit_mode == NativeSampleLimitMode::STREAMING_PARALLEL)));
		cost.threads = cost.parallel ? MinValue(native_threads, MinValue(environment.resources.max_threads,
		                                                                 environment.topology.workers_per_host))
		                             : 1;
		cost.sample_blocking = blocking || program.limit_mode == NativeSampleLimitMode::BATCH;
		const auto memory = DescribeNativeSampleMemory(program, cost.inputs[0].local_rows, cost.inputs[0].width_bytes,
		                                               inputs.GetColumnCount(), native_threads,
		                                               max_rows.IsValid() && max_rows.GetIndex() == 0);
		cost.fixed_memory_bytes = memory.initial_bytes;
		cost.sample_memory_bytes = memory.peak_bytes;
		cost.variable_state = true;
		cost.extra_cpu_work = options.method == SampleMethod::SYSTEM_SAMPLE && options.is_percentage
		                          ? std::ceil(cost.inputs[0].local_rows / double(STANDARD_VECTOR_SIZE))
		                          : cost.inputs[0].local_rows;
		if (pushed) {
			cost.extra_cpu_work = 0;
		}
		if (blocking) {
			cost.extra_cpu_work =
			    NativeCandidateAdd(cost.extra_cpu_work, local_rows * (1 + std::log2(MaxValue(2.0, local_rows))));
		}
		task.parameters = FreezeParameters(make_shared_ptr<const NativeSampleRecipe>(std::move(program)));
		return true;
	}
};

class SamplePricing final : public CostProgram {
public:
	SamplePricing(bool pushed, bool ordered, shared_ptr<const SampleLayout> layout = nullptr)
	    : pushed(pushed), ordered(ordered), layout(std::move(layout)) {
	}
	bool DerivesStatistics() const override {
		return true;
	}
	double ExpressionWork(const CostInput &) const override {
		return 0;
	}
	unique_ptr<RequestCostTask> StartRequest() const override;
	unique_ptr<CostPreparationTask> Start() const override {
		return make_uniq<SampleTask>(layout, pushed, ordered);
	}

private:
	const bool pushed;
	const bool ordered;
	shared_ptr<const SampleLayout> layout;
};
class SampleRequest final : public RequestCostTask {
public:
	SampleRequest(bool pushed, bool ordered) : pushed(pushed), ordered(ordered) {
	}
	bool Quote(const RequestCostInputs &inputs, CostInput &, shared_ptr<const FamilyParameters> &) override {
		const auto &sample = *inputs.definition.TryCast<PhysicalSample>();
		if (!sample.Eligible(!Optimizer::OptimizerDisabled(inputs.context, OptimizerType::SAMPLING_PUSHDOWN))) {
			return false;
		}
		layout = make_shared_ptr<const SampleLayout>(inputs.outputs, *inputs.last_input);
		return true;
	}
	shared_ptr<const CostProgram> Bind() const override {
		return make_shared_ptr<const SamplePricing>(pushed, ordered, layout);
	}

private:
	const bool pushed;
	const bool ordered;
	shared_ptr<const SampleLayout> layout;
};
unique_ptr<RequestCostTask> SamplePricing::StartRequest() const {
	return make_uniq<SampleRequest>(pushed, ordered);
}
} // namespace
shared_ptr<const CostProgram> PhysicalSample::PrepareCost(const NativeScalarProperties &) const {
	return make_shared_ptr<const SamplePricing>(pushed, ordered);
}
void PhysicalSample::RefineInput(const InputRequestContext &input, ChildOptimizationRequest &request) const {
	if (SerialInput()) {
		auto serial = input.parent.environment;
		serial.resources.max_threads = 1;
		request.environment = serial;
	}
}
void PhysicalSample::EnumerateSources(SourceRequests &requests) const {
	const auto &options = *Parameters().sample_options;
	if (options.method != SampleMethod::RESERVOIR_SAMPLE && !SystemRows()) {
		requests.Add(SourceRequests::Forward);
		return;
	}
	const bool own = requests.Satisfies({OrderPreservationType::INSERTION_ORDER, false}, true);
	if (options.method == SampleMethod::RESERVOIR_SAMPLE) {
		if (own) {
			requests.Add();
		}
		return;
	}
	if (requests.metadata.sources.native_threads > 1 && own) {
		requests.Add([](idx_t, const RequiredProperties &, RequiredProperties &child) {
			child.preserve_source_order = true;
			child.source_batch_index = true;
			child.native_source_batch_index = true;
		});
	}
	requests.Add(
	    [](idx_t slot, const RequiredProperties &parent, RequiredProperties &child) {
		    SourceRequests::Forward(slot, parent, child);
		    child.preserve_source_order = true;
	    },
	    OrderedSampleFamily(NativeImplementation(family)));
	if (requests.required.preserve_source_order) {
		return;
	}
	for (auto order : {OrderPreservationType::NO_ORDER, OrderPreservationType::INSERTION_ORDER}) {
		if ((order == OrderPreservationType::INSERTION_ORDER && requests.preserve_insertion_order) ||
		    (requests.required.native_source_order && *requests.required.native_source_order != order)) {
			continue;
		}
		requests.Add([order](idx_t slot, const RequiredProperties &parent, RequiredProperties &child) {
			SourceRequests::Forward(slot, parent, child);
			child.native_source_order = order;
		});
	}
}
PhysicalSourceCapabilities PhysicalSample::SelectedSources(const shared_ptr<const FamilyParameters> &parameters,
                                                           const vector<PhysicalSourceCapabilities> &children,
                                                           NativeCandidateWork &work) const {
	auto recipe = ReadParameters<NativeSampleRecipe>(parameters);
	if (!recipe) {
		throw InternalException("Missing selected sample parameters");
	}
	return SampleSources(recipe->Copy(), children.at(0));
}
} // namespace cbo
} // namespace duckdb
