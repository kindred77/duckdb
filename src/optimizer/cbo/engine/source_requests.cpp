#include "duckdb/optimizer/cbo/engine/source_requests.hpp"
#include "../metadata/cost_metadata.hpp"
#include "../base/source_properties.hpp"

namespace duckdb {
namespace cbo {
static RequiredProperties NativeSourceRequest(const RequiredProperties &required) {
	RequiredProperties result;
	result.source_batch_index = required.source_batch_index;
	result.preserve_source_order = required.preserve_source_order;
	result.native_source_order = required.native_source_order;
	result.native_source_batch_index = required.native_source_batch_index;
	result.native_single_source = required.native_single_source;
	return result;
}

bool SourceRequests::Satisfies(PhysicalSourceCapabilities capabilities, bool single) const {
	DerivedProperties facts;
	SetNativeSourceProperties(facts, capabilities, preserve_insertion_order);
	facts.single_source = single;
	facts.native_single_source = single;
	return facts.Satisfies(NativeSourceRequest(required), environment.topology);
}

void SourceRequests::Forward(idx_t, const RequiredProperties &parent, RequiredProperties &child) {
	child.single_source = child.single_source || parent.single_source;
	child.source_batch_index = parent.source_batch_index;
	child.preserve_source_order = parent.preserve_source_order;
	child.native_source_order = parent.native_source_order;
	child.native_source_batch_index = parent.native_source_batch_index;
	child.native_single_source = parent.native_single_source;
}

void PhysicalOperator::EnumerateSources(SourceRequests &requests) const {
	const auto policy = SourceProperties();
	if (HasContextualOrder()) {
		requests.Add();
		return;
	}
	if (policy.routing == SourceRouting::INPUT) {
		requests.Add(SourceRequests::Forward);
		return;
	}
	if (policy.routing == SourceRouting::OWN) {
		if (requests.Satisfies(policy.capabilities, Sources() == SourceBehavior::SINGLE)) {
			requests.Add();
		}
		return;
	}
	const auto &required = requests.required;
	const bool all = policy.routing == SourceRouting::ALL;
	if (all && required.native_single_source.value_or(false)) {
		return;
	}
	auto &work = requests.work;
	const auto arity = requests.metadata.memo.GetChildGroups(requests.expression).size();
	auto add = [&](optional<OrderPreservationType> order, optional_idx first) {
		const bool negative = required.native_source_batch_index && !*required.native_source_batch_index;
		const idx_t branches = negative && all ? arity : idx_t(1);
		for (idx_t branch = 0; branch < branches; branch++) {
			requests.Add([all, order, first, negative, branch](idx_t slot, const RequiredProperties &parent,
			                                                   RequiredProperties &child) {
				bool batch = parent.source_batch_index || parent.native_source_batch_index.value_or(false);
				bool relevant = all || slot == 0;
				child.source_batch_index = batch && relevant;
				if (batch && relevant && parent.native_source_batch_index) {
					child.native_source_batch_index = true;
				}
				if (!all && slot == 0) {
					child.native_single_source = parent.native_single_source;
				}
				if (order && (!first.IsValid() || slot <= first.GetIndex())) {
					child.native_source_order =
					    first.IsValid() && slot == first.GetIndex() ? *order : OrderPreservationType::INSERTION_ORDER;
				}
				if (negative && slot == branch) {
					child.native_source_batch_index = false;
				}
			});
		}
	};
	vector<OrderPreservationType> orders;
	if (required.native_source_order) {
		orders.push_back(*required.native_source_order);
	} else if (required.preserve_source_order) {
		orders.push_back(OrderPreservationType::FIXED_ORDER);
		if (requests.preserve_insertion_order) {
			orders.push_back(OrderPreservationType::INSERTION_ORDER);
		}
	} else {
		add(nullopt, optional_idx());
		return;
	}
	auto check = NativeSourceRequest(required);
	check.native_source_batch_index = nullopt;
	check.native_single_source = nullopt;
	for (auto order : orders) {
		work.Step();
		DerivedProperties facts;
		SetNativeSourceProperties(facts, {order, true}, requests.preserve_insertion_order);
		if (!facts.Satisfies(check, requests.environment.topology)) {
			continue;
		}
		if (order == OrderPreservationType::INSERTION_ORDER) {
			add(order, optional_idx());
		} else {
			for (idx_t i = 0; i < arity; i++) {
				work.Step();
				add(order, optional_idx(i));
			}
		}
	}
}
PhysicalSourceCapabilities DescribeSources(const cbo::PhysicalOperator &definition,
                                           const vector<PhysicalSourceCapabilities> &children) {
	const auto policy = definition.SourceProperties();
	if (policy.routing == cbo::SourceRouting::OWN) {
		return policy.capabilities;
	}
	if (policy.routing == cbo::SourceRouting::INPUT) {
		return children.at(definition.SourceChild());
	}
	PhysicalSourceCapabilities result {OrderPreservationType::INSERTION_ORDER, true};
	for (auto &child : children) {
		if (result.source_order == OrderPreservationType::INSERTION_ORDER) {
			result.source_order = child.source_order;
		}
		result.supports_batch_index = result.supports_batch_index && child.supports_batch_index;
	}
	if (policy.routing == cbo::SourceRouting::PROBE) {
		result.supports_batch_index = children.at(definition.SourceChild()).supports_batch_index;
	}
	return result;
}

PhysicalSourceCapabilities PhysicalOperator::SelectedSources(const shared_ptr<const FamilyParameters> &parameters,
                                                             const vector<PhysicalSourceCapabilities> &children,
                                                             NativeCandidateWork &work) const {
	return DescribeSources(*this, children);
}
} // namespace cbo
} // namespace duckdb
