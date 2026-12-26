#include "duckdb/optimizer/cbo/base/properties.hpp"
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

namespace {
struct OutputSlots {
	idx_t prefix = 0;
	unordered_set<idx_t> remaining;

	bool Contains(idx_t slot) const {
		return slot < prefix || remaining.count(slot);
	}
};
} // namespace

static OutputSlots ValidateProperties(const PlanProperties &properties, const LocalTopology &topology) {
	if (properties.allow_distinct_limit_projection && !properties.distinct_limit.IsValid()) {
		throw InvalidInputException("CBO distinct projection permission requires a group stop request");
	}
	properties.distribution.Validate(topology);
	OutputSlots slots;
	for (auto &column : properties.columns) {
		if (slots.remaining.empty() && column.slot == slots.prefix) {
			slots.prefix++;
		} else if (column.slot < slots.prefix || !slots.remaining.insert(column.slot).second) {
			throw InvalidInputException("CBO properties contain a duplicate output slot");
		}
	}
	for (auto &key : properties.order.keys) {
		if ((key.direction != OrderType::ASCENDING && key.direction != OrderType::DESCENDING) ||
		    (key.null_order != OrderByNullType::NULLS_FIRST && key.null_order != OrderByNullType::NULLS_LAST)) {
			throw InvalidInputException("CBO properties require resolved order and NULL direction");
		}
	}
	for (auto &column : properties.correlations) {
		if (!column.depth) {
			throw InvalidInputException("CBO correlated property must have an outer reference depth");
		}
	}
	return slots;
}

void PlanProperties::Validate(const LocalTopology &topology) const {
	ValidateProperties(*this, topology);
}

bool PlanProperties::operator==(const PlanProperties &other) const {
	return columns == other.columns && order == other.order && distribution == other.distribution &&
	       rewindability == other.rewindability && single_source == other.single_source &&
	       sample_scan_input == other.sample_scan_input && filter_scan_input == other.filter_scan_input &&
	       positional_input == other.positional_input && distinct_limit == other.distinct_limit &&
	       allow_distinct_limit_projection == other.allow_distinct_limit_projection &&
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
	auto slots = ValidateProperties(*this, topology);
	if ((native_source_batch_index && *native_source_batch_index != source_batch_index) ||
	    (native_single_source && *native_single_source != single_source)) {
		throw InvalidInputException("Native source declarations contradict their positive proofs");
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
			if (partition_source.columns[i].IsValid() && !slots.Contains(i)) {
				throw InvalidInputException("Native partition source refers to a missing output slot");
			}
		}
	}
	for (auto &key : order.keys) {
		if (!slots.Contains(key.slot)) {
			throw InvalidInputException("Derived order refers to a missing output slot");
		}
	}
	for (auto slot : single_value_partitions) {
		if (!slots.Contains(slot)) {
			throw InvalidInputException("Derived partition refers to a missing output slot");
		}
	}
	for (auto slot : distribution.keys) {
		if (!slots.Contains(slot)) {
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
	return (!distinct_limit.IsValid() ||
	        (required.distinct_limit.IsValid() && distinct_limit.GetIndex() >= required.distinct_limit.GetIndex())) &&
	       (!required.sample_scan_input || sample_scan_input) && (!required.filter_scan_input || filter_scan_input) &&
	       (required.positional_input == PositionalInput::NONE || positional_input == PositionalInput::SCAN ||
	        positional_input == required.positional_input) &&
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

} // namespace duckdb
