#include "duckdb/optimizer/cbo/cost_model.hpp"
#include "duckdb/optimizer/cbo/statistics_provider.hpp"
#include "duckdb/common/exception.hpp"

#include <cmath>

namespace duckdb {
namespace {
void ValidateCostNumber(double value) {
	if (!std::isfinite(value) || value < 0) {
		throw InvalidInputException("CBO cost values must be non-negative finite numbers");
	}
}

double AddCost(double left, double right) {
	return MinValue(std::numeric_limits<double>::max(), left + right);
}

double MultiplyCost(double left, double right) {
	return MinValue(std::numeric_limits<double>::max(), left * right);
}

void ValidateRelation(const CostRelation &relation, const LocalTopology &topology) {
	ValidateCostNumber(relation.global_rows);
	ValidateCostNumber(relation.local_rows);
	ValidateCostNumber(relation.width_bytes);
	if (relation.local_rows > relation.global_rows ||
	    (topology.hosts == 1 && relation.local_rows != relation.global_rows)) {
		throw InvalidInputException("CBO cost local rows must describe the explicit host scope");
	}
}

idx_t CostArity(CostOperation operation, idx_t input_count) {
	switch (operation) {
	case CostOperation::UNION_ALL:
	case CostOperation::UNION_DISTINCT:
		return input_count >= 2 ? input_count : 2;
	case CostOperation::EXCEPT_ALL:
	case CostOperation::EXCEPT_DISTINCT:
	case CostOperation::INTERSECT_ALL:
	case CostOperation::INTERSECT_DISTINCT:
		return 2;
	case CostOperation::SCAN:
		return 0;
	case CostOperation::HASH_JOIN:
	case CostOperation::NESTED_LOOP_JOIN:
		return 2;
	case CostOperation::FILTER:
	case CostOperation::PROJECTION:
	case CostOperation::HASH_AGGREGATE:
	case CostOperation::PARTITIONED_AGGREGATE:
	case CostOperation::PERFECT_HASH_AGGREGATE:
	case CostOperation::SORT:
	case CostOperation::TOP_N:
	case CostOperation::UNNEST:
	case CostOperation::LIMIT:
	case CostOperation::MATERIALIZE:
	case CostOperation::PASS_THROUGH:
		return 1;
	default:
		throw InternalException("Unknown CBO cost operation");
	}
}

void RejectCost(CostEstimate &result, CostRejection reason) {
	result.feasible = false;
	result.rejection = reason;
}
} // namespace

CostRelation CostRelation::FromStatistics(const NativeStatisticsView &statistics, double local_rows_p) {
	CostRelation result;
	result.global_rows = double(statistics.GetEstimatedRows());
	result.local_rows = local_rows_p;
	result.width_bytes = statistics.width_bytes;
	result.has_unknown_rows = !statistics.rows.IsValid();
	result.has_variable_width = statistics.has_variable_width;
	return result;
}

bool CostResources::operator==(const CostResources &other) const {
	return memory_limit_bytes == other.memory_limit_bytes && max_threads == other.max_threads &&
	       require_known_memory == other.require_known_memory;
}

CostEstimate NativeCostModel::Estimate(const CostInput &input, const CostResources &resources,
                                       const vector<CostEstimate> &children) const {
	return EstimateInternal(input, resources, children, false);
}

CostEstimate NativeCostModel::GetLowerBound(const CostInput &input, const CostResources &resources) const {
	return EstimateInternal(input, resources, {}, true);
}

CostEstimate NativeCostModel::EstimateInternal(const CostInput &input, const CostResources &resources,
                                               const vector<CostEstimate> &children, bool lower_bound) const {
	input.topology.Validate();
	ValidateRelation(input.output, input.topology);
	ValidateCostNumber(resources.memory_limit_bytes);
	ValidateCostNumber(input.groups);
	ValidateCostNumber(input.allocated_groups);
	ValidateCostNumber(input.retained_rows);
	ValidateCostNumber(input.group_state_bytes);
	ValidateCostNumber(input.sort_key_bytes);
	ValidateCostNumber(input.sort_payload_bytes);
	ValidateCostNumber(input.fixed_memory_bytes);
	ValidateCostNumber(input.extra_cpu_work);
	ValidateCostNumber(input.executions);
	if (!input.executions) {
		throw InvalidInputException("CBO executions must be positive");
	}
	if (input.inputs.size() != CostArity(input.operation, input.inputs.size()) ||
	    (!lower_bound && children.size() != input.inputs.size())) {
		throw InvalidInputException("CBO cost implementation arity mismatch");
	}
	for (auto &relation : input.inputs) {
		ValidateRelation(relation, input.topology);
	}
	if ((input.operation == CostOperation::HASH_JOIN || input.operation == CostOperation::NESTED_LOOP_JOIN) &&
	    input.build_child >= 2) {
		throw InvalidInputException("CBO join cost has an invalid build child");
	}
	if ((input.operation == CostOperation::HASH_AGGREGATE || input.operation == CostOperation::PERFECT_HASH_AGGREGATE ||
	     input.operation == CostOperation::PARTITIONED_AGGREGATE || input.operation == CostOperation::UNION_DISTINCT ||
	     input.operation == CostOperation::EXCEPT_DISTINCT || input.operation == CostOperation::INTERSECT_DISTINCT) &&
	    input.output.local_rows > 0 && (!input.groups || !input.group_state_bytes)) {
		throw InvalidInputException("CBO aggregate state needs explicit groups and state width");
	}
	if (input.operation == CostOperation::PERFECT_HASH_AGGREGATE && input.allocated_groups < 1) {
		throw InvalidInputException("CBO perfect hash aggregate needs explicit dense slots");
	}
	CostEstimate result;
	result.global_rows = input.output.global_rows;
	result.local_rows = input.output.local_rows;
	result.executions = input.executions;
	result.threads = input.threads;
	result.statistics_unknown = input.output.has_unknown_rows;
	if (!input.threads || input.threads > resources.max_threads || input.threads > input.topology.workers_per_host ||
	    (input.threads > 1 && !input.parallel)) {
		RejectCost(result, CostRejection::THREADS);
		return result;
	}
	double child_memory = 0;
	double child_startup = 0;
	for (auto &child : children) {
		ValidateCostNumber(child.total);
		ValidateCostNumber(child.startup);
		ValidateCostNumber(child.cpu_work);
		ValidateCostNumber(child.read_bytes);
		ValidateCostNumber(child.write_bytes);
		ValidateCostNumber(child.peak_memory_bytes);
		ValidateCostNumber(child.spill_bytes);
		if (child.startup > child.total) {
			throw InvalidInputException("CBO child startup exceeds its total cost");
		}
		if (!child.feasible) {
			RejectCost(result, CostRejection::CHILD);
			return result;
		}
		result.child_cost = AddCost(result.child_cost, child.total);
		result.cpu_work = AddCost(result.cpu_work, child.cpu_work);
		result.read_bytes = AddCost(result.read_bytes, child.read_bytes);
		result.write_bytes = AddCost(result.write_bytes, child.write_bytes);
		result.spill_bytes = AddCost(result.spill_bytes, child.spill_bytes);
		child_memory = AddCost(child_memory, child.peak_memory_bytes);
		child_startup = AddCost(child_startup, child.startup);
		result.statistics_unknown = result.statistics_unknown || child.statistics_unknown;
		result.memory_is_estimate = result.memory_is_estimate || child.memory_is_estimate;
	}
	double cpu = input.extra_cpu_work;
	double read_bytes = 0;
	double write_bytes = 0;
	double startup_cpu = 0;
	double startup_bytes = 0;
	double memory = input.fixed_memory_bytes;
	bool variable_memory = input.variable_state;
	bool memory_rows_unknown = false;
	for (auto &relation : input.inputs) {
		result.statistics_unknown = result.statistics_unknown || relation.has_unknown_rows;
		read_bytes = AddCost(read_bytes, MultiplyCost(relation.local_rows, relation.width_bytes));
	}
	switch (input.operation) {
	case CostOperation::PASS_THROUGH:
		read_bytes = 0;
		break;
	case CostOperation::UNION_ALL:
	case CostOperation::UNION_DISTINCT:
	case CostOperation::EXCEPT_ALL:
	case CostOperation::EXCEPT_DISTINCT:
	case CostOperation::INTERSECT_ALL:
	case CostOperation::INTERSECT_DISTINCT: {
		const bool union_all = input.operation == CostOperation::UNION_ALL;
		const bool union_distinct = input.operation == CostOperation::UNION_DISTINCT;
		const bool bag_join =
		    input.operation == CostOperation::EXCEPT_ALL || input.operation == CostOperation::INTERSECT_ALL;
		double rows = 0;
		for (auto &relation : input.inputs) {
			rows = AddCost(rows, relation.local_rows);
			if (bag_join) {
				cpu = AddCost(cpu, MultiplyCost(relation.local_rows, std::log2(MaxValue(2.0, relation.local_rows))));
				memory = AddCost(memory, MultiplyCost(relation.local_rows, AddCost(relation.width_bytes, 8)));
				write_bytes = AddCost(write_bytes, MultiplyCost(relation.local_rows, AddCost(relation.width_bytes, 8)));
			}
			if (!union_all) {
				variable_memory = variable_memory || relation.has_variable_width || relation.has_unknown_rows;
				memory_rows_unknown = memory_rows_unknown || relation.has_unknown_rows;
			}
		}
		cpu = AddCost(cpu, AddCost(rows, input.output.local_rows));
		if (!union_all && !union_distinct) {
			auto &build = input.inputs[1];
			result.build_rows = build.local_rows;
			result.probe_rows = input.inputs[0].local_rows;
			memory = AddCost(memory, MultiplyCost(build.local_rows, AddCost(build.width_bytes, bag_join ? 8 : 0)));
		}
		if (!union_all && !bag_join) {
			result.groups = input.groups;
			result.group_state_bytes = input.group_state_bytes;
			cpu = AddCost(cpu, rows);
			memory = AddCost(memory, MultiplyCost(input.groups, input.group_state_bytes));
		}
		if (!union_all) {
			startup_cpu = cpu;
			startup_bytes = read_bytes;
			child_startup = result.child_cost;
		}
		break;
	}
	case CostOperation::SCAN:
		cpu = AddCost(cpu, input.output.local_rows);
		read_bytes = MultiplyCost(input.output.local_rows, input.output.width_bytes);
		break;
	case CostOperation::FILTER:
	case CostOperation::PROJECTION:
		cpu = AddCost(cpu, input.inputs[0].local_rows);
		break;
	case CostOperation::UNNEST:
		cpu = AddCost(cpu, AddCost(input.inputs[0].local_rows, input.output.local_rows));
		break;
	case CostOperation::HASH_JOIN:
	case CostOperation::NESTED_LOOP_JOIN: {
		auto &build = input.inputs[input.build_child];
		auto &probe = input.inputs[1 - input.build_child];
		result.build_rows = build.local_rows;
		result.probe_rows = probe.local_rows;
		if (input.operation == CostOperation::HASH_JOIN) {
			cpu = AddCost(cpu, AddCost(AddCost(build.local_rows, probe.local_rows), input.output.local_rows));
		} else {
			cpu = AddCost(cpu, AddCost(MultiplyCost(build.local_rows, probe.local_rows), input.output.local_rows));
			read_bytes =
			    AddCost(read_bytes, MultiplyCost(MultiplyCost(build.local_rows, build.width_bytes), probe.local_rows));
		}
		startup_cpu = build.local_rows;
		startup_bytes = MultiplyCost(build.local_rows, build.width_bytes);
		memory = AddCost(memory, MultiplyCost(build.local_rows, build.width_bytes));
		variable_memory = variable_memory || build.has_variable_width || build.has_unknown_rows;
		memory_rows_unknown = build.has_unknown_rows;
		if (!children.empty()) {
			child_startup =
			    AddCost(child_startup, children[input.build_child].total - children[input.build_child].startup);
		}
		break;
	}
	case CostOperation::PARTITIONED_AGGREGATE:
	case CostOperation::PERFECT_HASH_AGGREGATE:
	case CostOperation::HASH_AGGREGATE: {
		const bool perfect = input.operation == CostOperation::PERFECT_HASH_AGGREGATE;
		auto slots = perfect ? input.allocated_groups : input.groups;
		result.groups = input.groups;
		result.group_state_bytes = input.group_state_bytes;
		cpu = AddCost(cpu, AddCost(input.inputs[0].local_rows, input.output.local_rows));
		if (perfect) {
			cpu = AddCost(cpu, slots);
		}
		startup_cpu = AddCost(AddCost(input.inputs[0].local_rows, input.extra_cpu_work), perfect ? slots : 0);
		startup_bytes = read_bytes;
		child_startup = result.child_cost;
		memory = AddCost(memory, MultiplyCost(slots, input.group_state_bytes));
		variable_memory = variable_memory || input.output.has_unknown_rows;
		memory_rows_unknown = input.output.has_unknown_rows;
		break;
	}
	case CostOperation::SORT: {
		auto rows = input.inputs[0].local_rows;
		auto row_width = input.sort_key_bytes ? AddCost(input.sort_key_bytes, input.sort_payload_bytes)
		                                      : input.inputs[0].width_bytes;
		auto key_words = MaxValue(1.0, std::ceil(input.sort_key_bytes / double(sizeof(uint64_t))));
		cpu = AddCost(cpu, MultiplyCost(MultiplyCost(rows, std::log2(MaxValue(2.0, rows))), key_words));
		if (input.sort_key_bytes) {
			// Sink materialization and output gathering touch the packed row once each.
			cpu = AddCost(cpu, MultiplyCost(MultiplyCost(2, rows), std::ceil(row_width / double(sizeof(uint64_t)))));
			write_bytes = MultiplyCost(rows, row_width);
			read_bytes = AddCost(read_bytes, write_bytes);
		}
		startup_cpu = cpu;
		memory = AddCost(memory, MultiplyCost(rows, row_width));
		variable_memory = variable_memory || input.inputs[0].has_variable_width || input.inputs[0].has_unknown_rows;
		memory_rows_unknown = input.inputs[0].has_unknown_rows;
		break;
	}
	case CostOperation::TOP_N: {
		auto retained = MinValue(input.inputs[0].local_rows, input.retained_rows);
		cpu = AddCost(cpu, MultiplyCost(input.inputs[0].local_rows, std::log2(MaxValue(2.0, retained))));
		cpu = AddCost(cpu, MultiplyCost(retained, std::log2(MaxValue(2.0, retained))));
		startup_cpu = cpu;
		memory = AddCost(memory, MultiplyCost(retained, input.inputs[0].width_bytes));
		variable_memory = variable_memory || input.inputs[0].has_variable_width || input.inputs[0].has_unknown_rows;
		memory_rows_unknown = input.inputs[0].has_unknown_rows;
		break;
	}
	case CostOperation::LIMIT:
		cpu = AddCost(cpu, MinValue(input.inputs[0].local_rows, input.output.local_rows));
		break;
	case CostOperation::MATERIALIZE:
		cpu = AddCost(cpu, input.inputs[0].local_rows);
		startup_cpu = cpu;
		write_bytes = MultiplyCost(input.inputs[0].local_rows, input.inputs[0].width_bytes);
		memory = AddCost(memory, write_bytes);
		variable_memory = variable_memory || input.inputs[0].has_variable_width || input.inputs[0].has_unknown_rows;
		memory_rows_unknown = input.inputs[0].has_unknown_rows;
		break;
	default:
		throw InternalException("Unknown CBO cost operation");
	}
	result.memory_is_estimate = result.memory_is_estimate || memory_rows_unknown || (memory > 0 && variable_memory);
	if (resources.require_known_memory && result.memory_is_estimate) {
		RejectCost(result, CostRejection::UNKNOWN_MEMORY);
		return result;
	}
	if (AddCost(child_memory, memory) > resources.memory_limit_bytes) {
		auto resident_floor = AddCost(child_memory, input.fixed_memory_bytes);
		if (!input.can_spill || resources.memory_limit_bytes <= resident_floor) {
			RejectCost(result, CostRejection::MEMORY);
			return result;
		}
		auto spillable = memory - input.fixed_memory_bytes;
		read_bytes = AddCost(read_bytes, spillable);
		write_bytes = AddCost(write_bytes, spillable);
		result.spill_bytes = AddCost(result.spill_bytes, MultiplyCost(MultiplyCost(2, spillable), input.executions));
		startup_bytes = AddCost(startup_bytes, MultiplyCost(2, spillable));
		memory = resources.memory_limit_bytes - child_memory;
	}
	result.peak_memory_bytes = AddCost(child_memory, memory);
	cpu = MultiplyCost(cpu, input.executions);
	read_bytes = MultiplyCost(read_bytes, input.executions);
	write_bytes = MultiplyCost(write_bytes, input.executions);
	startup_cpu = MultiplyCost(startup_cpu, input.executions);
	startup_bytes = MultiplyCost(startup_bytes, input.executions);
	result.cpu_work = AddCost(result.cpu_work, cpu);
	result.read_bytes = AddCost(result.read_bytes, read_bytes);
	result.write_bytes = AddCost(result.write_bytes, write_bytes);
	// One work unit per CPU operation and per 4 KiB of data movement; not a latency calibration.
	const double bytes_per_unit = 4096;
	auto byte_cost = AddCost(read_bytes, write_bytes) / bytes_per_unit;
	result.total = AddCost(result.child_cost, AddCost(cpu / double(input.threads), byte_cost));
	if (input.operation == CostOperation::SORT || input.operation == CostOperation::TOP_N ||
	    input.operation == CostOperation::MATERIALIZE) {
		result.startup = result.total;
	} else {
		result.startup = MinValue(result.total, AddCost(child_startup, AddCost(startup_cpu / double(input.threads),
		                                                                       startup_bytes / bytes_per_unit)));
	}
	return result;
}

} // namespace duckdb
