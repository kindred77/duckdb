#include "duckdb/optimizer/cbo/source_requests.hpp"
#include "duckdb/optimizer/cbo/native_family.hpp"
#include "duckdb/optimizer/cbo/operators/physical_scope.hpp"

namespace duckdb {
namespace cbo {
void CTESourceRequests(SourceRequests &requests, bool materialize) {
	auto add = [&](PhysicalOperatorId family, optional<PhysicalSourceCapabilities> producer) {
		requests.Add(
		    [producer](idx_t slot, const RequiredProperties &parent, RequiredProperties &child) {
			    if (slot == 1) {
				    SourceRequests::Forward(slot, parent, child);
			    } else if (producer) {
				    child.native_source_order = producer->source_order;
				    child.native_source_batch_index = producer->supports_batch_index;
			    }
		    },
		    family);
	};
	const auto &required = requests.required;
	for (idx_t i = 0; i < (materialize ? 1U : 2U); i++) {
		auto family = i ? PhysicalOperatorId(native_family::MATERIALIZED) : PhysicalOperatorId();
		add(family, nullopt);
		if (required.native_source_order || required.native_source_batch_index || required.source_batch_index ||
		    required.preserve_source_order) {
			for (auto order : {OrderPreservationType::NO_ORDER, OrderPreservationType::INSERTION_ORDER,
			                   OrderPreservationType::FIXED_ORDER}) {
				for (bool batch : {false, true}) {
					requests.work.Step();
					add(family, PhysicalSourceCapabilities {order, batch});
				}
			}
		}
	}
}
} // namespace cbo
} // namespace duckdb
