#include "duckdb/optimizer/cbo/engine/source_requests.hpp"
#include "window_cost.hpp"
#include "../base/unique_keys.hpp"
#include "../base/source_properties.hpp"
#include "duckdb/optimizer/cbo/operators/physical_pipeline.hpp"
#include "duckdb/optimizer/cbo/operators/family_parameters.hpp"
#include "duckdb/optimizer/projection_batch.hpp"
#include "duckdb/function/scalar/string_cost.hpp"
#include "duckdb/function/scalar/projection_cost.hpp"
#include "duckdb/function/window/window_aggregate_function.hpp"
#include "duckdb/function/window/window_executor.hpp"
#include "duckdb/function/window/window_shared_expressions.hpp"
#include "duckdb/execution/window_planner.hpp"
#include "duckdb/execution/operator/aggregate/physical_window.hpp"
#include "duckdb/execution/operator/aggregate/physical_streaming_window.hpp"
#include "duckdb/common/sorting/sort_strategy.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/common/types/row/tuple_data_layout.hpp"
#include "duckdb/common/sorting/sort.hpp"
#include "duckdb/execution/column_binding_resolver.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/main/client_context.hpp"
namespace duckdb {
namespace cbo {
PhysicalSourceCapabilities DescribeWindowSource(const NativeWindowPlan &program, PhysicalSourceCapabilities input,
                                                optional_ptr<NativeCandidateWork> work,
                                                NativeWindowSourceProgress &progress) {
	if (!progress.next) {
		progress.result = input;
	}
	auto &result = progress.result;
	while (progress.next < program.groups.size()) {
		if (work) {
			work->Step();
		}
		auto &group = program.groups[progress.next++];
		if (group.mode == NativeWindowMode::STREAMING) {
			continue;
		}
		if (group.mode != NativeWindowMode::BLOCKING && group.mode != NativeWindowMode::PARTITIONED) {
			throw InternalException("Selected native source has an invalid Window mode");
		}
		auto index = duckdb::PhysicalWindow::GetOrderIndex(group.expressions);
		auto &expr = group.expressions[index]->Cast<BoundWindowExpression>();
		result.supports_batch_index = expr.Partitions().empty();
		result.source_order = !expr.Partitions().empty() ? OrderPreservationType::NO_ORDER
		                      : expr.OrderBy().empty()   ? OrderPreservationType::INSERTION_ORDER
		                                                 : OrderPreservationType::FIXED_ORDER;
	}
	return result;
}

namespace {
struct WindowEstimator {
	explicit WindowEstimator(CostMetadata &metadata)
	    : metadata(metadata), memo(metadata.memo), context(metadata.context) {
	}
	CostMetadata &metadata;
	const Memo &memo;
	ClientContext &context;
	using UniqueWalk = UniqueKeys::UniqueWalk;
	using KeyBindings = UniqueKeys::KeyBindings;
	struct WindowDescriptionProgress {
		unique_ptr<UniqueWalk> walk;
		KeyBindings keys;
		Memo::SlotMappingProgress mapping;
		optional<MemoSlotMapping> child_slots;
		unique_ptr<FunctionMetadataProgress> metadata;
		optional<NativeStatisticsColumns> columns;
		unique_ptr<LogicalOperator> prepared;
		unique_ptr<NativeWindowPlanner> planner;
		vector<idx_t> partition_slots;
		optional<NativeWindowPlan> program;
	};

	NativeWindowPlan DescribeWindow(GroupExpressionId expression, optional_ptr<const CostContext> input,
	                                NativeCandidateWork &work,
	                                optional_ptr<WindowDescriptionProgress> resume = nullptr) {
		if (resume && resume->program) {
			work.Step();
			return std::move(*resume->program);
		}
		auto &snapshot = memo.GetOperatorSnapshot(expression);
		auto child = memo.GetChildGroups(expression)[0];
		auto &bindings = snapshot.GetChildOutputBindings()[0];
		optional<NativeStatisticsColumns> input_columns;
		unique_ptr<LogicalOperator> scratch;
		auto &prepared = resume ? resume->prepared : scratch;
		if (!prepared) {
			if (resume && !resume->metadata) {
				resume->metadata = make_uniq<FunctionMetadataProgress>();
			}
			prepared =
			    metadata.PrepareFunctionMetadata(expression, work, input, resume ? resume->columns : input_columns,
			                                     resume ? resume->metadata.get() : nullptr);
			if (resume) {
				resume->metadata.reset();
			}
		}
		WindowDescriptionProgress local;
		auto &state = resume ? *resume : local;
		if (!state.keys.keys) {
			if (!state.walk) {
				state.walk = make_uniq<UniqueWalk>();
			}
			state.keys.keys = UniqueKeys(metadata).UniqueSets(child, work, 0, *state.walk, state.walk->root);
			state.walk.reset();
		}
		state.keys.Translate(bindings, work);
		auto &unique_sets = state.keys.translated;
		if (!state.child_slots) {
			state.child_slots = UniqueKeys(metadata).Slots(child, memo.ResolveGroup(child), work, &state.mapping);
		}
		auto &child_slots = *state.child_slots;
		if (!state.planner) {
			work.Step();
			ColumnBindingResolver resolver(bindings, snapshot.GetChildOutputTypes()[0]);
			LogicalOperatorVisitor::EnumerateExpressions(
			    *prepared, [&](unique_ptr<Expression> *expr) { resolver.VisitExpression(expr); });
			state.planner = make_uniq<NativeWindowPlanner>(context, prepared->Cast<LogicalWindow>(), bindings.size());
		}
		std::function<void()> checkpoint;
		if (!work.mandatory && work.budget.HasLocalLimit()) {
			checkpoint = [&]() {
				if (work.budget.DeadlineReached()) {
					throw NativeCandidateBudgetExhausted();
				}
			};
		}
		auto result = state.planner->Plan(
		    unique_sets, bindings, input && input->properties.single_source,
		    [&](const vector<unique_ptr<Expression>> &partitions, vector<column_t> &normalized) {
			    if (!input) {
				    return false;
			    }
			    auto &slots = state.partition_slots;
			    while (slots.size() < partitions.size()) {
				    work.Step();
				    auto index = partitions[slots.size()]->Cast<BoundReferenceExpression>().Index();
				    if (index >= child_slots.GetColumnCount()) {
					    slots.clear();
					    return false;
				    }
				    slots.push_back(child_slots.GetTarget(index));
			    }
			    auto columns = metadata.PartitionColumns(*input, slots, work.budget);
			    slots.clear();
			    if (!columns) {
				    return false;
			    }
			    normalized = std::move(*columns);
			    return true;
		    },
		    checkpoint);
		state.planner.reset();
		prepared.reset();
		if (resume) {
			resume->program.emplace(std::move(result));
			work.Step();
			return std::move(*resume->program);
		}
		work.Step();
		return result;
	}

	// Keep expression references only for the current stage of the owned Window program.
	struct WindowCharges {
		enum class Action : uint8_t { COUNT, DEDUCT, PRICE, STREAM, SCAN, FLUSH };
		struct Entry {
			Action action;
			optional_ptr<const Expression> root;
			double factor;
		};
		vector<Entry> entries;
		idx_t next = 0;
		idx_t scalar = 0;
		struct PendingExpression {
			reference<const Expression> expression;
			idx_t depth;
			idx_t case_conversions;
		};
		vector<PendingExpression> pending;
		idx_t nodes = 0;
		vector<idx_t> slots;
		StringScanProgress scans;

		void Reset() {
			D_ASSERT(next == entries.size() && pending.empty() && slots.empty() && nodes == 0);
			entries.clear();
			next = 0;
			scalar = 0;
		}

		void Add(Action action, const Expression &root, double factor = 1) {
			entries.push_back({action, root, factor});
		}
		void Flush(double rows) {
			entries.push_back({Action::FLUSH, nullptr, rows});
		}
	};

	struct WindowCostProgress {
		CostRelation current;
		optional<CostRelation> layout;
		optional<NativeStatisticsColumns> columns;
		Memo::SlotMappingProgress mapping;
		WindowCharges charges;
		bool hoisted = false;
		idx_t group = 0;
		bool entered = false;
		optional<SortStrategyDescription> sort;
		optional_idx order;
		bool packed = false;
		bool sorted = false;
		bool functions = false;
		WindowSharedExpressions shared;
		idx_t function = 0;
		idx_t projection = 0;
		bool projection_started = false;
		bool vector_only = true;
		double projection_work = 0;
		bool complete = false;
	};

	void PriceWindowCharges(GroupExpressionId expression, const CostContext &selected_input, idx_t width,
	                        WindowCostProgress &state, CostInput &stage, NativeCandidateWork &work) {
		using Action = WindowCharges::Action;
		auto &batch = state.charges;
		while (batch.next < batch.entries.size()) {
			auto &entry = batch.entries[batch.next];
			if (entry.action == Action::FLUSH) {
				if (!batch.slots.empty()) {
					if (!state.columns) {
						state.columns.emplace(
						    metadata.GetFunctionInputColumns(expression, work, selected_input, state.mapping));
					}
					auto rows = MinValue(entry.factor, std::numeric_limits<double>::max());
					stage.extra_cpu_work = NativeCandidateAdd(
					    stage.extra_cpu_work, StringScanWork(*state.columns, rows, batch.slots, work, batch.scans));
					batch.slots.clear();
					batch.scans = StringScanProgress();
				}
				batch.next++;
				continue;
			}
			if (batch.pending.empty()) {
				batch.pending.push_back({*entry.root, 0, 0});
			}
			while (!batch.pending.empty()) {
				work.Step();
				auto item = batch.pending.back();
				batch.pending.pop_back();
				if (++batch.nodes > 100000 || item.depth >= 1000) {
					throw InvalidInputException("Native Window cost expression limit exceeded");
				}
				const auto &node = item.expression.get();
				idx_t conversions = 0;
				if (entry.action != Action::COUNT && entry.action != Action::DEDUCT) {
					const auto source = GetStringScanSource<BoundReferenceExpression>(node, item.case_conversions);
					conversions = source.case_conversions;
					if (source.column) {
						const auto slot = source.column->Index();
						if (slot < width) {
							batch.slots.insert(batch.slots.end(), source.ScanCount(), slot);
						}
					}
				}
				ExpressionIterator::EnumerateChildren(node, [&](const Expression &child) {
					batch.pending.push_back({child, item.depth + 1, conversions});
				});
			}
			switch (entry.action) {
			case Action::COUNT:
				batch.scalar += batch.nodes;
				break;
			case Action::DEDUCT:
			case Action::STREAM:
				batch.scalar -= batch.nodes;
				if (entry.action == Action::STREAM) {
					stage.extra_cpu_work = NativeCandidateAdd(stage.extra_cpu_work, double(batch.nodes) * entry.factor);
				}
				break;
			case Action::PRICE:
				stage.extra_cpu_work = NativeCandidateAdd(
				    stage.extra_cpu_work, double(batch.nodes) * stage.inputs[0].local_rows * entry.factor);
				break;
			default:
				break;
			}
			batch.nodes = 0;
			batch.next++;
		}
	}

	void DescribeWindowFunction(const NativeWindowGroup &group, const BoundWindowExpression &window,
	                            WindowCostProgress &state, double rows) {
		using Action = WindowCharges::Action;
		auto &batch = state.charges;
		batch.Add(Action::COUNT, window);
		if (state.sort && (state.sort->partitioned || state.sort->kind == SortStrategyKind::HASHED)) {
			for (auto &key : window.Partitions()) {
				context.FastInterruptCheck();
				batch.Add(Action::DEDUCT, *key);
			}
		}
		if (state.sort && (state.sort->kind == SortStrategyKind::TOP_N || state.sort->kind == SortStrategyKind::FULL ||
		                   state.sort->kind == SortStrategyKind::HASHED)) {
			for (auto &key : window.OrderBy()) {
				context.FastInterruptCheck();
				batch.Add(Action::DEDUCT, *key.expression);
			}
		}
		const bool aggregate = window.GetExpressionType() == ExpressionType::WINDOW_AGGREGATE;
		if (group.mode == NativeWindowMode::STREAMING) {
			if (window.WindowFunction()) {
				auto arguments = WindowExpressionLayout::DescribeStreaming(context, window, rows);
				if (arguments) {
					for (idx_t i = 0; i < arguments->size(); i++) {
						context.FastInterruptCheck();
						batch.Add(Action::STREAM, *window.GetChildren()[i], (*arguments)[i]);
						batch.Flush((*arguments)[i]);
					}
				}
			}
			if (aggregate) {
				for (auto &argument : window.GetChildren()) {
					context.FastInterruptCheck();
					batch.Add(Action::SCAN, *argument);
				}
				if (window.Filter()) {
					batch.Add(Action::SCAN, *window.Filter());
				}
				batch.Flush(rows);
			}
			return;
		}
		auto &shared = state.shared;
		auto frame = shared.RegisterFrame(window);
		if (window.StartExpr()) {
			batch.Add(Action::DEDUCT, *window.StartExpr());
		}
		if (window.EndExpr()) {
			batch.Add(Action::DEDUCT, *window.EndExpr());
		}
		if ((window.WindowFunction() && WindowExpressionLayout::Describe(window, frame.range, shared)) ||
		    (aggregate && WindowAggregateExecutor::DescribeArgumentSharing(window, context, shared))) {
			for (auto &argument : window.GetChildren()) {
				context.FastInterruptCheck();
				batch.Add(Action::DEDUCT, *argument);
			}
			for (auto &order : window.ArgOrders()) {
				context.FastInterruptCheck();
				batch.Add(Action::DEDUCT, *order.expression);
			}
		}
		if (aggregate && window.Filter()) {
			shared.RegisterSink(window.Filter());
			batch.Add(Action::DEDUCT, *window.Filter());
		}
	}
	void WindowCost(GroupExpressionId expression, const NativeWindowPlan &program, const CostContext &selected_input,
	                const SearchEnvironment &environment, NativeCandidateWork &work, WindowCostProgress &state,
	                CostInput &result) {
		if (state.complete) {
			return;
		}
		using Action = WindowCharges::Action;
		auto &current = state.current;
		auto &batch = state.charges;
		if (result.inputs.empty()) {
			result.operation = CostOperation::WINDOW;
			result.inputs = {CostRelation::FromSingleHostStatistics(*selected_input.statistics)};
			result.inputs[0].has_unknown_rows =
			    result.inputs[0].has_unknown_rows || selected_input.cost.statistics_unknown;
			result.topology = environment.topology;
			current = result.inputs[0];
		}
		auto relation = [&](const vector<LogicalType> &schema) {
			if (!state.layout) {
				work.Step();
				TupleDataLayout layout;
				layout.Initialize(schema, TupleDataValidityType::CAN_HAVE_NULL_VALUES);
				state.layout = current;
				state.layout->width_bytes = double(layout.GetRowWidth());
				state.layout->has_variable_width = !layout.AllConstant();
			}
			return *state.layout;
		};
		auto stage = [&](CostOperation operation, const CostRelation &output) -> CostInput & {
			work.Step();
			CostInput next;
			next.operation = operation;
			next.inputs = {current};
			next.output = output;
			next.topology = environment.topology;
			result.window_stages.push_back(std::move(next));
			current = output;
			state.layout.reset();
			return result.window_stages.back();
		};
		auto price = [&]() {
			PriceWindowCharges(expression, selected_input, program.child_types.size(), state,
			                   result.window_stages.back(), work);
		};
		if (!state.hoisted && !program.hoisted.empty()) {
			if (batch.entries.empty()) {
				auto &hoist = stage(CostOperation::PROJECTION, relation(program.input_types));
				for (auto &key : program.hoisted) {
					context.FastInterruptCheck();
					batch.Add(Action::PRICE, *key);
				}
				batch.Flush(hoist.inputs[0].local_rows);
				hoist.fixed_memory_bytes = current.width_bytes * double(STANDARD_VECTOR_SIZE);
				hoist.variable_state = current.has_variable_width;
			}
			price();
			batch.Reset();
			state.hoisted = true;
		}
		while (state.group < program.groups.size()) {
			auto &group = program.groups[state.group];
			if (!state.entered) {
				work.Step();
				if (group.mode != NativeWindowMode::STREAMING) {
					auto &types = state.group ? program.groups[state.group - 1].types : program.input_types;
					state.sort = duckdb::PhysicalWindow::DescribeSort(
					    context, group.expressions, types, group.partition_columns,
					    selected_input.statistics->GetCardinalityForPlan(), program.partition_limit);
				}
				state.entered = true;
			}
			if (state.sort && !state.sorted) {
				if (!state.order.IsValid()) {
					work.Step();
					state.order = duckdb::PhysicalWindow::GetOrderIndex(group.expressions);
				}
				const auto &order = group.expressions[state.order.GetIndex()]->Cast<BoundWindowExpression>();
				auto &description = *state.sort;
				if (description.kind == SortStrategyKind::HASHED && !state.packed) {
					if (batch.entries.empty()) {
						auto grouping = current;
						grouping.width_bytes = double(description.grouping_width);
						grouping.has_variable_width = description.variable_grouping;
						auto &packed = stage(CostOperation::MATERIALIZE, grouping);
						packed.can_spill = true;
						// HashedSort scans the partition collection with UNPIN_AFTER_DONE.
						packed.can_spill_while_scanning = true;
						packed.extra_cpu_work =
						    2 * current.local_rows * std::ceil(current.width_bytes / double(sizeof(uint64_t)));
						for (auto &key : order.Partitions()) {
							context.FastInterruptCheck();
							batch.Add(Action::PRICE, *key);
						}
						batch.Flush(packed.inputs[0].local_rows);
					}
					price();
					batch.Reset();
					state.packed = true;
				}
				if (batch.entries.empty()) {
					const bool top_n = description.kind == SortStrategyKind::TOP_N;
					if (top_n || description.kind == SortStrategyKind::FULL ||
					    description.kind == SortStrategyKind::HASHED) {
						auto retained_rows = double(description.retained_rows);
						auto sorted_output = current;
						if (top_n && !description.partitioned) {
							sorted_output.global_rows = MinValue(sorted_output.global_rows, retained_rows);
							sorted_output.local_rows = MinValue(sorted_output.local_rows, retained_rows);
						}
						auto &sorted = stage(top_n ? CostOperation::TOP_N : CostOperation::SORT, sorted_output);
						if (top_n) {
							sorted.retained_rows = retained_rows;
							sorted.variable_state = true;
						} else {
							sorted.sort_key_bytes = double(description.key_width);
							sorted.sort_payload_bytes = double(description.payload_width);
							sorted.variable_state = description.variable_sort;
							sorted.can_spill = true;
						}
						if (description.kind == SortStrategyKind::HASHED) {
							for (auto &key : order.Partitions()) {
								context.FastInterruptCheck();
								batch.Add(Action::PRICE, *key);
							}
						}
						for (auto &key : order.OrderBy()) {
							context.FastInterruptCheck();
							batch.Add(Action::PRICE, *key.expression);
						}
						batch.Flush(sorted.inputs[0].local_rows);
					} else {
						stage(CostOperation::MATERIALIZE, current).can_spill = true;
					}
				}
				price();
				batch.Reset();
				state.sorted = true;
			}
			if (!state.functions) {
				auto input_width = current.width_bytes;
				auto &functions = stage(CostOperation::PROJECTION, relation(group.types));
				functions.variable_state = true;
				functions.fixed_memory_bytes = current.width_bytes * double(STANDARD_VECTOR_SIZE);
				if (group.mode == NativeWindowMode::STREAMING) {
					functions.fixed_memory_bytes = NativeCandidateAdd(
					    functions.fixed_memory_bytes,
					    2 * double(PhysicalStreamingWindow::GetMaxBufferSize() + STANDARD_VECTOR_SIZE) * input_width);
				}
				state.functions = true;
			}
			auto &functions = result.window_stages.back();
			while (state.function < group.expressions.size()) {
				auto &window = group.expressions[state.function]->Cast<BoundWindowExpression>();
				if (batch.entries.empty()) {
					DescribeWindowFunction(group, window, state, functions.inputs[0].local_rows);
				}
				price();
				double state_width = double(sizeof(uint64_t));
				if (window.AggregateFunction() && window.AggregateFunction()->HasStateSizeCallback()) {
					work.Step();
					AggregateStateInput input(*window.AggregateFunction(), window.BindInfo().get());
					state_width = double(window.AggregateFunction()->GetStateSizeCallback()(input));
					work.budget.CheckInterrupt();
				}
				functions.extra_cpu_work =
				    NativeCandidateAdd(functions.extra_cpu_work, double(batch.scalar) * current.local_rows);
				auto state_rows = group.mode == NativeWindowMode::STREAMING
				                      ? double(PhysicalStreamingWindow::GetMaxBufferSize())
				                      : current.local_rows;
				functions.fixed_memory_bytes =
				    NativeCandidateAdd(functions.fixed_memory_bytes, state_rows * state_width);
				batch.Reset();
				state.function++;
			}
			if (batch.entries.empty()) {
				auto add_shared = [&](WindowSharedExpressions::Shared &slots, double evaluations) {
					for (auto &item : WindowSharedExpressions::GetSortedExpressions(slots)) {
						context.FastInterruptCheck();
						batch.Add(Action::PRICE, *item, evaluations);
					}
					batch.Flush(functions.inputs[0].local_rows * evaluations);
				};
				add_shared(state.shared.sink_shared, 1);
				add_shared(state.shared.coll_shared, 1);
				add_shared(state.shared.eval_shared, double(group.expressions.size()));
			}
			price();
			batch.Reset();
			state.group++;
			state.entered = state.packed = state.sorted = state.functions = false;
			state.function = 0;
			state.shared = WindowSharedExpressions();
			state.sort.reset();
			state.order = optional_idx();
		}
		auto &original = memo.GetOperatorSnapshot(expression).GetOperator();
		while (state.projection < program.projection.size()) {
			auto i = state.projection;
			if (!state.projection_started) {
				work.Step();
				state.projection_started = true;
			}
			bool direct = program.projection[i]->GetExpressionClass() == ExpressionClass::BOUND_REF;
			state.vector_only = state.vector_only && direct;
			if (!direct && i >= program.child_types.size()) {
				if (batch.entries.empty()) {
					batch.Add(Action::COUNT, *original.expressions[i - program.child_types.size()]);
				}
				PriceWindowCharges(expression, selected_input, program.child_types.size(), state, result, work);
				state.projection_work = NativeCandidateAdd(state.projection_work, double(batch.scalar));
				batch.Reset();
			}
			state.projection++;
			state.projection_started = false;
		}
		auto &projection = stage(state.vector_only ? CostOperation::VECTOR_PROJECTION : CostOperation::PROJECTION,
		                         relation(program.output_types));
		projection.extra_cpu_work = state.projection_work * current.local_rows;
		if (!state.vector_only) {
			projection.fixed_memory_bytes = current.width_bytes * double(STANDARD_VECTOR_SIZE);
			projection.variable_state = true;
		}
		result.output = current;
		state.complete = true;
	}
	struct WindowOutputProgress {
		FinalizedCandidate result;
		WindowCostProgress cost;
		NativeWindowSourceProgress source;
		bool initialized = false;
		bool blocking = false;
		idx_t group = 0;
		bool order_complete = false;
		idx_t column = 0;
		vector<idx_t> partitions;
		bool properties_complete = false;
	};
};
struct WindowLayout {
	MemoSlotMapping outputs;
	MemoSlotMapping inputs;
	vector<idx_t> partitions;
};

class WindowTask final : public CostPreparationTask {
public:
	explicit WindowTask(shared_ptr<const WindowLayout> layout) : layout(std::move(layout)) {
	}
	bool Apply(const SelectedCostInputs &task, CostInput &) override {
		const auto &selected = task.owner.children;
		const auto &required = task.owner.key->required;
		const auto &environment = task.environment;
		auto &work = task.work;
		const auto expression = task.owner.expression;
		auto &inputs = layout->inputs;
		auto &outputs = layout->outputs;
		const auto preserve_insertion_order = Settings::Get<PreserveInsertionOrderSetting>(task.context);
		WindowEstimator estimator(task.metadata);
		if (!description) {
			description.emplace(estimator.DescribeWindow(expression, *selected[0], work, progress));
		}
		auto &program = *description;
		auto &result = output.result;
		if (!output.initialized) {
			result.properties.columns = task.selection.properties.columns;
			result.properties.distribution = task.selection.properties.distribution;
			output.initialized = true;
		}
		if (!output.properties_complete) {
			const auto &input = selected[0]->properties;
			if (input.native_source_order && (input.native_source_batch_index || input.source_batch_index)) {
				cbo::SetNativeSourceProperties(
				    result.properties,
				    DescribeWindowSource(program, {*input.native_source_order, input.source_batch_index}, work,
				                         output.source),
				    preserve_insertion_order);
			}
			while (output.group < program.groups.size()) {
				work.Step();
				auto &group = program.groups[output.group++];
				output.blocking = output.blocking || group.mode != NativeWindowMode::STREAMING;
			}
			result.properties.single_source = output.blocking || input.single_source;
			result.properties.native_single_source =
			    output.blocking ? optional<bool>(true) : cbo::NativeSingleSourceProof(input);
			if (!output.blocking && !output.order_complete) {
				auto &order = result.properties.order;
				order.scope = input.order.scope;
				while (order.keys.size() < input.order.keys.size()) {
					work.Step();
					auto key = input.order.keys[order.keys.size()];
					auto position = inputs.FindSource(key.slot);
					if (!position.IsValid()) {
						break;
					}
					key.slot = outputs.GetTarget(position.GetIndex());
					order.keys.push_back(std::move(key));
				}
				output.order_complete = true;
			}
			if (program.groups.empty()) {
				if (input.partition_source.source.IsValid()) {
					auto &source = result.properties.partition_source;
					source.source = input.partition_source.source;
					source.columns.resize(result.properties.columns.size());
					while (output.column < inputs.GetColumnCount()) {
						work.Step();
						auto i = output.column++;
						source.columns[outputs.GetTarget(i)] = input.partition_source.columns[inputs.GetTarget(i)];
					}
				}
				while (output.partitions.size() < layout->partitions.size()) {
					work.Step();
					output.partitions.push_back(inputs.GetTarget(layout->partitions[output.partitions.size()]));
				}
				if (input.single_value_partitions == output.partitions) {
					result.properties.single_value_partitions = required.single_value_partitions;
				}
			}
			output.properties_complete = true;
		}
		estimator.WindowCost(expression, program, *selected[0], environment, work, output.cost, result.cost);

		task.parameters = FreezeParameters(make_shared_ptr<const NativeWindowRecipe>(std::move(program)));
		task.selection.properties = std::move(result.properties);
		task.selection.cost = std::move(result.cost);
		return true;
	}

private:
	shared_ptr<const WindowLayout> layout;
	WindowEstimator::WindowDescriptionProgress progress;
	optional<NativeWindowPlan> description;
	WindowEstimator::WindowOutputProgress output;
};
class WindowRequest final : public RequestCostTask {
public:
	bool RequestsPartitions() const override {
		return true;
	}
	bool RequireInputs(const RequestCostInputs &inputs, vector<RequiredProperties> &requests) override {
		const auto &required = inputs.required;
		auto &work = inputs.work;
		auto &request = requests.at(0);
		if (required.single_source || !required.single_value_partitions.empty()) {
			if (!passthrough) {
				if (!preparation) {
					preparation = make_uniq<WindowEstimator::WindowDescriptionProgress>();
				}
				passthrough = WindowEstimator(inputs.metadata)
				                  .DescribeWindow(inputs.expression, nullptr, work, preparation.get())
				                  .groups.empty();
				preparation.reset();
			}
			if (*passthrough) {
				request.single_source = required.single_source;
				while (request.single_value_partitions.size() < required.single_value_partitions.size()) {
					work.Step();
					auto slot = required.single_value_partitions[request.single_value_partitions.size()];
					auto position = inputs.outputs.FindSource(slot);
					if (!position.IsValid() || position.GetIndex() >= inputs.last_input->GetColumnCount()) {
						return false;
					}
					request.single_value_partitions.push_back(position.GetIndex());
				}
			} else if (!required.single_value_partitions.empty()) {
				return false;
			}
		}

		layout = make_shared_ptr<const WindowLayout>(
		    WindowLayout {inputs.outputs, *inputs.last_input, request.single_value_partitions});
		return true;
	}
	bool Quote(const RequestCostInputs &, CostInput &cost, shared_ptr<const FamilyParameters> &) override {
		cost.memory_check_deferred = true;
		return true;
	}
	shared_ptr<const CostProgram> Bind() const override;

private:
	optional<bool> passthrough;
	unique_ptr<WindowEstimator::WindowDescriptionProgress> preparation;
	shared_ptr<const WindowLayout> layout;
};
class WindowProgram final : public CostProgram {
public:
	explicit WindowProgram(shared_ptr<const WindowLayout> layout = nullptr) : layout(std::move(layout)) {
	}
	unique_ptr<RequestCostTask> StartRequest() const override {
		return make_uniq<WindowRequest>();
	}
	unique_ptr<CostPreparationTask> Start() const override {
		return make_uniq<WindowTask>(layout);
	}
	double ExpressionWork(const CostInput &) const override {
		return 0;
	}

private:
	shared_ptr<const WindowLayout> layout;
};
shared_ptr<const CostProgram> WindowRequest::Bind() const {
	return make_shared_ptr<const WindowProgram>(layout);
}
} // namespace
shared_ptr<const CostProgram> WindowPricing() {
	return make_shared_ptr<const WindowProgram>();
}
NativeWindowPlan DescribeWindow(CostMetadata &metadata, GroupExpressionId expression, NativeCandidateWork &work) {
	return WindowEstimator(metadata).DescribeWindow(expression, nullptr, work);
}
void WindowSourceRequests(SourceRequests &requests) {
	auto &work = requests.work;
	auto program = DescribeWindow(requests.metadata, requests.expression, work);
	bool blocking = false;
	for (auto &group : program.groups) {
		work.Step();
		blocking = blocking || group.mode != NativeWindowMode::STREAMING;
	}
	if (!blocking) {
		requests.Add(SourceRequests::Forward);
		return;
	}
	NativeWindowSourceProgress progress;
	if (requests.Satisfies(DescribeWindowSource(program, {}, work, progress), true)) {
		requests.Add();
		requests.Add(
		    [](idx_t, const RequiredProperties &, RequiredProperties &child) { child.native_single_source = false; });
	}
	requests.Add([](idx_t slot, const RequiredProperties &parent, RequiredProperties &child) {
		SourceRequests::Forward(slot, parent, child);
		child.single_source = true;
		if (!child.native_single_source) {
			child.native_single_source = true;
		}
	});
}
PhysicalSourceCapabilities SelectedWindowSources(const shared_ptr<const FamilyParameters> &parameters,
                                                 const vector<PhysicalSourceCapabilities> &children,
                                                 NativeCandidateWork &work) {
	auto recipe = ReadParameters<NativeWindowRecipe>(parameters);
	if (!recipe) {
		throw InternalException("Missing selected window parameters");
	}
	NativeWindowSourceProgress progress;
	return DescribeWindowSource(recipe->Copy(), children.at(0), work, progress);
}
} // namespace cbo
} // namespace duckdb
