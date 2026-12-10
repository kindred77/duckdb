#pragma once

#include "duckdb/rocksdb/storage_domain.hpp"

namespace duckdb::rocks_storage::statistics {
inline constexpr uint64_t COLUMN_WORKSPACE = 8192;
struct Values {
	uint64_t snapshot_sequence = 0, source_sequence = 0, publication_revision = 0, row_count = 0;
	vector<ColumnStatistics> columns;
};
class Accumulator {
public:
	Accumulator(const StorageTableDefinition &schema, uint32_t distinct_bytes);
	~Accumulator();
	void Add(const DataChunk &batch);
	Values Finish();

private:
	struct State;
	unique_ptr<State> state;
};
string Encode(const StorageTableDefinition &schema, const Values &values, Allocator &allocator);
Values Decode(const StorageTableDefinition &schema, std::string_view bytes, Allocator &allocator);
} // namespace duckdb::rocks_storage::statistics
