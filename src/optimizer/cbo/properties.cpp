#include "duckdb/optimizer/cbo/properties.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/unordered_set.hpp"

#include <algorithm>

namespace duckdb {

void LocalTopology::Validate() const {
	if (!hosts || !workers_per_host || hosts > NumericLimits<idx_t>::Maximum() / workers_per_host) {
		throw InvalidInputException("Invalid CBO topology");
	}
}

idx_t LocalTopology::GetWorkerCount() const {
	Validate();
	return hosts * workers_per_host;
}

bool LocalTopology::operator==(const LocalTopology &other) const {
	return hosts == other.hosts && workers_per_host == other.workers_per_host;
}

bool PropertyColumn::operator==(const PropertyColumn &other) const {
	return slot == other.slot && type.EqualsIncludingCollation(other.type);
}

bool OrderKey::operator==(const OrderKey &other) const {
	return slot == other.slot && direction == other.direction && null_order == other.null_order &&
	       collation == other.collation;
}

bool OrderSpec::Satisfies(const OrderSpec &required) const {
	if (required.keys.empty()) {
		return true;
	}
	if (keys.size() < required.keys.size() ||
	    (scope == PropertyScope::LOCAL && required.scope == PropertyScope::GLOBAL)) {
		return false;
	}
	return std::equal(required.keys.begin(), required.keys.end(), keys.begin());
}

bool OrderSpec::operator==(const OrderSpec &other) const {
	return keys == other.keys && (keys.empty() || scope == other.scope);
}

void DistributionSpec::Validate(const LocalTopology &topology) const {
	topology.Validate();
	if (type == DistributionType::ANY) {
		if (!keys.empty() || !hash_function.empty() || !placements.empty()) {
			throw InvalidInputException("ANY distribution cannot specify partition metadata");
		}
		return;
	}
	if (placements.empty() || (type == DistributionType::SINGLE && placements.size() != 1)) {
		throw InvalidInputException("CBO distribution needs explicit placement");
	}
	if (type == DistributionType::HASH) {
		if (keys.empty() || hash_function.empty()) {
			throw InvalidInputException("Hash distribution needs keys and hash identity");
		}
	} else if (!keys.empty() || !hash_function.empty()) {
		throw InvalidInputException("Only hash distribution accepts partition keys");
	}
	auto maximum = scope == PartitionScope::HOST ? topology.hosts : topology.GetWorkerCount();
	unordered_set<idx_t> seen;
	for (auto placement : placements) {
		if (placement >= maximum || !seen.insert(placement).second) {
			throw InvalidInputException("Invalid CBO distribution placement");
		}
	}
}

bool DistributionSpec::operator==(const DistributionSpec &other) const {
	return type == other.type && (type == DistributionType::ANY ||
	                              (scope == other.scope && keys == other.keys && hash_function == other.hash_function &&
	                               placements == other.placements && nulls_colocated == other.nulls_colocated));
}

bool DistributionSpec::Satisfies(const DistributionSpec &required) const {
	return required.type == DistributionType::ANY || *this == required;
}

bool RewindabilitySpec::Satisfies(const RewindabilitySpec &required) const {
	return (!required.rescan || rescan) && (!required.replay || replay) && (!required.mark_restore || mark_restore);
}

bool RewindabilitySpec::operator==(const RewindabilitySpec &other) const {
	return rescan == other.rescan && replay == other.replay && mark_restore == other.mark_restore;
}

bool CorrelatedColumn::operator==(const CorrelatedColumn &other) const {
	return binding == other.binding && depth == other.depth && type.EqualsIncludingCollation(other.type);
}

void PlanProperties::Validate(const LocalTopology &topology) const {
	topology.Validate();
	distribution.Validate(topology);
	unordered_set<idx_t> slots;
	for (auto &column : columns) {
		if (!slots.insert(column.slot).second) {
			throw InvalidInputException("CBO properties contain a duplicate output slot");
		}
	}
	for (auto &key : order.keys) {
		if ((key.direction != OrderType::ASCENDING && key.direction != OrderType::DESCENDING) ||
		    (key.null_order != OrderByNullType::NULLS_FIRST && key.null_order != OrderByNullType::NULLS_LAST)) {
			throw InvalidInputException("CBO properties require resolved order and NULL direction");
		}
	}
	for (auto &column : correlations) {
		if (!column.depth) {
			throw InvalidInputException("CBO correlated property must have an outer reference depth");
		}
	}
}

bool PlanProperties::operator==(const PlanProperties &other) const {
	return columns == other.columns && order == other.order && distribution == other.distribution &&
	       rewindability == other.rewindability && single_source == other.single_source &&
	       sample_scan_input == other.sample_scan_input && filter_scan_input == other.filter_scan_input &&
	       source_batch_index == other.source_batch_index && preserve_source_order == other.preserve_source_order &&
	       native_source_order == other.native_source_order &&
	       native_source_batch_index == other.native_source_batch_index &&
	       native_single_source == other.native_single_source &&
	       single_value_partitions == other.single_value_partitions && correlations == other.correlations;
}

bool DerivedProperties::operator==(const DerivedProperties &other) const {
	return static_cast<const PlanProperties &>(*this) == static_cast<const PlanProperties &>(other) &&
	       partition_source.source == other.partition_source.source &&
	       partition_source.columns == other.partition_source.columns;
}

void DerivedProperties::Validate(const LocalTopology &topology) const {
	PlanProperties::Validate(topology);
	if ((native_source_batch_index && *native_source_batch_index != source_batch_index) ||
	    (native_single_source && *native_single_source != single_source)) {
		throw InvalidInputException("Native source declarations contradict their positive proofs");
	}
	unordered_set<idx_t> slots;
	for (auto &column : columns) {
		slots.insert(column.slot);
	}
	if (!partition_source.source.IsValid()) {
		if (!partition_source.columns.empty()) {
			throw InvalidInputException("Native partition source columns require a source identity");
		}
	} else {
		for (auto &column : columns) {
			if (column.slot >= partition_source.columns.size()) {
				throw InvalidInputException("Native partition source has an incomplete output layout");
			}
		}
		for (idx_t i = 0; i < partition_source.columns.size(); i++) {
			if (partition_source.columns[i].IsValid() && !slots.count(i)) {
				throw InvalidInputException("Native partition source refers to a missing output slot");
			}
		}
	}
	for (auto &key : order.keys) {
		if (!slots.count(key.slot)) {
			throw InvalidInputException("Derived order refers to a missing output slot");
		}
	}
	for (auto slot : single_value_partitions) {
		if (!slots.count(slot)) {
			throw InvalidInputException("Derived partition refers to a missing output slot");
		}
	}
	for (auto slot : distribution.keys) {
		if (!slots.count(slot)) {
			throw InvalidInputException("Derived distribution refers to a missing output slot");
		}
	}
}

bool DerivedProperties::Satisfies(const RequiredProperties &required, const LocalTopology &topology) const {
	Validate(topology);
	required.Validate(topology);
	for (auto &column : required.columns) {
		if (std::find(columns.begin(), columns.end(), column) == columns.end()) {
			return false;
		}
	}
	for (auto &column : correlations) {
		if (std::find(required.correlations.begin(), required.correlations.end(), column) ==
		    required.correlations.end()) {
			return false;
		}
	}
	return (!required.sample_scan_input || sample_scan_input) && (!required.filter_scan_input || filter_scan_input) &&
	       (!required.single_source || single_source) && (!required.source_batch_index || source_batch_index) &&
	       (!required.preserve_source_order || preserve_source_order) &&
	       (!required.native_source_order || native_source_order == required.native_source_order) &&
	       (!required.native_source_batch_index ||
	        (*required.native_source_batch_index ? source_batch_index
	                                             : native_source_batch_index == required.native_source_batch_index)) &&
	       (!required.native_single_source ||
	        (*required.native_single_source ? single_source : native_single_source == required.native_single_source)) &&
	       order.Satisfies(required.order) && distribution.Satisfies(required.distribution) &&
	       rewindability.Satisfies(required.rewindability) &&
	       (required.single_value_partitions.empty() || single_value_partitions == required.single_value_partitions);
}

PropertyEnforcement EnforceProperties(const RequiredProperties &required, const DerivedProperties &derived,
                                      const LocalTopology &topology, const EnforcerCapabilities &capabilities) {
	PropertyEnforcement result;
	result.properties = derived;
	auto structural = required;
	structural.order = OrderSpec();
	structural.rewindability = RewindabilitySpec();
	structural.single_source = false;
	structural.source_batch_index = false;
	structural.preserve_source_order = false;
	structural.native_source_order = nullopt;
	structural.native_source_batch_index = nullopt;
	structural.native_single_source = nullopt;
	if (!derived.Satisfies(structural, topology)) {
		return result;
	}
	required.Validate(topology);
	if (!derived.order.Satisfies(required.order)) {
		if (!capabilities.sort || (required.order.scope == PropertyScope::GLOBAL && topology.hosts != 1)) {
			return result;
		}
		for (auto &key : required.order.keys) {
			bool found = false;
			for (auto &column : derived.columns) {
				found = found || column.slot == key.slot;
			}
			if (!found) {
				return result;
			}
		}
		result.enforcers.push_back(PropertyEnforcer::SORT);
		result.properties.single_value_partitions.clear();
		result.properties.partition_source = NativePartitionSource();
		result.properties.sample_scan_input = false;
		result.properties.filter_scan_input = false;
		result.properties.order = required.order;
		result.properties.single_source =
		    capabilities.sort_single_source || capabilities.sort_native_single_source.value_or(false);
		result.properties.native_single_source = capabilities.sort_native_single_source;
		result.properties.source_batch_index =
		    capabilities.sort_source_batch_index || capabilities.sort_native_source_batch_index.value_or(false);
		result.properties.native_source_batch_index = capabilities.sort_native_source_batch_index;
		result.properties.preserve_source_order = capabilities.sort_preserve_source_order;
		result.properties.native_source_order = capabilities.sort_native_source_order;
		result.properties.rewindability = capabilities.sort_rewindability;
	}
	if (!result.properties.rewindability.Satisfies(required.rewindability)) {
		if (!capabilities.materialize || required.rewindability.mark_restore) {
			return result;
		}
		result.enforcers.push_back(PropertyEnforcer::MATERIALIZE);
		result.properties.single_value_partitions.clear();
		result.properties.partition_source = NativePartitionSource();
		result.properties.sample_scan_input = false;
		result.properties.filter_scan_input = false;
		result.properties.single_source =
		    capabilities.materialize_single_source || capabilities.materialize_native_single_source.value_or(false);
		result.properties.native_single_source = capabilities.materialize_native_single_source;
		result.properties.source_batch_index = capabilities.materialize_source_batch_index ||
		                                       capabilities.materialize_native_source_batch_index.value_or(false);
		result.properties.native_source_batch_index = capabilities.materialize_native_source_batch_index;
		result.properties.preserve_source_order = capabilities.materialize_preserve_source_order;
		result.properties.native_source_order = capabilities.materialize_native_source_order;
		result.properties.rewindability.rescan = true;
		result.properties.rewindability.replay = true;
	}
	result.feasible = result.properties.Satisfies(required, topology);
	return result;
}

} // namespace duckdb
