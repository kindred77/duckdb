#include "storage_domain_internal.hpp"

namespace duckdb::rocks_storage::domain_detail {

migration::DeleteBitmap ReadDeleted(const SnapshotCore &snapshot, const MetadataChanges *overlay, TableId table,
                                    TabletId tablet, const StorageRowGroupInfo &group, Reservation &retained,
                                    bool persisted, const MetadataChanges *pending,
                                    const std::function<void(idx_t)> &charge_input) {
	using namespace migration;
	const auto id = BitmapGroup(group.row_group_id);
	Require(group.row_count <= UINT32_MAX, "Bitmap row bound exceeds original uint32 domain");
	const auto limit = snapshot.domain->options.max_metadata_bytes;
	Reservation scratch(snapshot.domain->manager, limit);
	std::optional<string> stored;
	if (persisted) {
		stored = snapshot.domain->Get(snapshot.Reads(), BitmapKey(snapshot.domain->catalog, table, tablet, id));
	}
	auto inputs = [&](auto consume) {
		if (stored) {
			consume(*stored);
		}
		for (const auto changes : {overlay, pending}) {
			if (!changes) {
				continue;
			}
			const auto found = changes->deleted.find({table, tablet, group.row_group_id});
			if (found != changes->deleted.end()) {
				for (const auto &operand : found->second) {
					consume(*operand);
				}
			}
		}
	};
	PositionSetResourceUsage aggregate;
	uint64_t bytes = 0, count = 0;
	inputs([&](const string &value) {
		auto payload = codec::InspectDeleteBitmapEnvelope(value, id);
		Require(payload.ok(), "Invalid delete bitmap envelope");
		auto usage = InspectPositionSet(payload.value(), uint32_t(group.row_count));
		Require(usage.ok() && AddPositionSetChainInput(aggregate, bytes, count, usage.value(), value.size()),
		        "Delete bitmap union exceeds original resource capability");
	});
	if (charge_input) {
		charge_input(bytes);
	}
	// Encoded input, decoded operands, union copies and returned bitmap remain admitted together.
	Require(bytes <= limit / 2 && aggregate.decoded_bytes <= limit / 3, "Delete bitmap read exceeds metadata budget");
	scratch.Take(Add(bytes * 2, aggregate.decoded_bytes * 3, limit));
	retained.Take(aggregate.decoded_bytes);
	DeleteBitmap result(id, uint32_t(group.row_count));
	inputs([&](const string &value) {
		auto decoded = codec::DecodeDeleteBitmap(value, id, uint32_t(group.row_count));
		Require(decoded.ok() && result.UnionWith(decoded.value()).ok(), "Invalid delete bitmap union");
	});
	return result;
}

} // namespace duckdb::rocks_storage::domain_detail
