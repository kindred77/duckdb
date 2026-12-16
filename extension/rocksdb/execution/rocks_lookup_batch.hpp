#pragma once

#include "duckdb/rocksdb/storage_domain.hpp"
#include "../storage/storage_reservation.hpp"
#include "duckdb/common/vector/vector_writer.hpp"

namespace duckdb::rocks_storage {

struct PrimaryLookupBatch {
	ColumnLookupResult result;
	idx_t probes = 0;
	idx_t capacity_splits = 0;
};

// The original all-or-error API stays intact; only explicit aggregate workspace exhaustion permits a smaller call.
template <class CHECK>
PrimaryLookupBatch ReadPrimaryLookupBatch(StorageSnapshot &snapshot, BufferManager &manager, TableId table,
                                          TabletId tablet, const vector<Value> &captured, idx_t first, idx_t maximum,
                                          std::span<const uint32_t> projection, const ReadRequestOptions &options,
                                          CHECK &&check) {
	if (first >= captured.size() || !maximum) {
		throw InvalidInputException("Captured PK batch has no probe capacity");
	}
	PrimaryLookupBatch batch;
	batch.probes = MinValue<idx_t>(MinValue<idx_t>(maximum, STANDARD_VECTOR_SIZE), captured.size() - first);
	// Workspace reservations and allocator-owned vectors can both be live. Preserve the original minimum request.
	if (batch.probes > 1) {
		const auto used = manager.GetUsedMemory();
		const auto maximum_memory = manager.GetMaxMemory();
		const auto available = maximum_memory - MinValue<idx_t>(used, maximum_memory);
		const auto preparation_bytes = 512 + batch.probes * 32;
		if (available < preparation_bytes || options.max_workspace_bytes > (available - preparation_bytes) / 2) {
			batch.probes = 1;
		}
	}
	for (;;) {
		check();
		const auto &type = captured[first].type();
		StorageReservation preparation(manager, batch.probes > 1 ? 512 + batch.probes * 32 : 0);
		Vector keys(type, batch.probes);
		if (batch.probes == 1) {
			keys.Reference(captured[first], count_t(1));
		} else {
			for (idx_t row = 0; row < batch.probes; ++row) {
				if (!captured[first + row].type().EqualsIncludingCollation(type)) {
					throw InvalidInputException("Captured PK batch has inconsistent key types");
				}
			}
			if (type.id() == LogicalTypeId::BIGINT) {
				auto writer = FlatVector::Writer<int64_t>(keys, batch.probes);
				for (idx_t row = 0; row < batch.probes; ++row) {
					const auto &value = captured[first + row];
					if (value.IsNull()) {
						writer.WriteNull();
					} else {
						writer.WriteValue(value.GetValue<int64_t>());
					}
				}
			} else if (type.id() == LogicalTypeId::VARCHAR) {
				auto writer = FlatVector::Writer<string_t>(keys, batch.probes);
				for (idx_t row = 0; row < batch.probes; ++row) {
					const auto &value = captured[first + row];
					if (value.IsNull()) {
						writer.WriteNull();
					} else {
						// Captured Values outlive this synchronous call; the result owns its decoded output.
						writer.WriteStringRef(string_t(StringValue::Get(value)));
					}
				}
			} else {
				throw InvalidInputException("Unsupported captured primary key type");
			}
		}
		try {
			batch.result = snapshot.LookupColumns(table, tablet, keys, projection, options);
			return batch;
		} catch (const StorageWorkspaceCapacityException &) {
			if (batch.probes == 1) {
				throw;
			}
			batch.probes /= 2;
			++batch.capacity_splits;
		}
	}
}
} // namespace duckdb::rocks_storage
