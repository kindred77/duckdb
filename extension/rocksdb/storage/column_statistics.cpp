#include "column_statistics.hpp"
#include "bitmap_codec.h"
#include "duckdb/rocksdb/column_page_codec.hpp"
#include "duckdb/rocksdb/column_page_synopsis.hpp"
#include "duckdb/common/value_operations/value_operations.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "mbedtls_wrapper.hpp"
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory_resource>
#include <set>
#include <type_traits>

namespace duckdb::rocks_storage::statistics {
namespace {
using namespace migration::codec;
constexpr idx_t HEADER = 76, DIGEST = 32;
constexpr uint32_t MAGIC = 0x59484131;
void Require(bool ok, const char *message) {
	if (!ok) {
		throw InvalidInputException(message);
	}
}
std::array<uint8_t, 32> Hash(std::string_view bytes) {
	std::array<uint8_t, 32> digest;
	duckdb_mbedtls::MbedTlsWrapper::ComputeSha256Hash(bytes.data(), bytes.size(),
	                                                  reinterpret_cast<char *>(digest.data()));
	return digest;
}
std::array<uint8_t, 32> SchemaHash(const StorageTableDefinition &schema) {
	string bytes(8, '\0');
	PutLE64(bytes.data(), schema.columns.size());
	for (const auto &column : schema.columns) {
		char identity[7];
		PutLE32(identity, column.column_id);
		identity[4] = char(StoragePhysicalType(column.type));
		identity[5] = char(column.column_id == schema.primary_key_column);
		identity[6] = char(column.nullable);
		bytes.append(identity, sizeof(identity));
	}
	return Hash(bytes);
}
idx_t Width(const LogicalType &type) {
	return type.id() == LogicalTypeId::VARCHAR ? 0 : type.id() == LogicalTypeId::BOOLEAN ? 1 : 8;
}
struct BytesLess {
	using is_transparent = void;
	bool operator()(std::string_view a, std::string_view b) const {
		return a < b;
	}
};
struct ColumnState {
	ColumnState(uint32_t ordinal, uint32_t bytes)
	    : arena(bytes), resource(arena.data(), arena.size(), std::pmr::null_memory_resource()), known(bytes > 0) {
		result.column = ordinal;
		result.bounds_complete = true;
		if (known) {
			try {
				distinct.emplace(&resource);
			} catch (const std::bad_alloc &) {
				known = false;
			}
		}
	}
	void Distinct(std::string_view key) {
		if (known && distinct->find(key) == distinct->end()) {
			try {
				distinct->emplace(key);
			} catch (const std::bad_alloc &) {
				known = false;
				distinct.reset();
			}
		}
	}
	std::vector<std::byte> arena;
	std::pmr::monotonic_buffer_resource resource;
	std::optional<std::pmr::set<std::pmr::string, BytesLess>> distinct;
	ColumnStatistics result;
	bool known;
};
} // namespace
struct Accumulator::State {
	const StorageTableDefinition &schema;
	uint64_t rows = 0;
	vector<unique_ptr<ColumnState>> columns;
	explicit State(const StorageTableDefinition &schema) : schema(schema) {
	}
};
Accumulator::Accumulator(const StorageTableDefinition &schema, uint32_t distinct_bytes)
    : state(make_uniq<State>(schema)) {
	for (idx_t i = 0; i < schema.columns.size(); ++i) {
		StoragePhysicalType(schema.columns[i].type);
		state->columns.push_back(make_uniq<ColumnState>(uint32_t(i), distinct_bytes));
	}
}
Accumulator::~Accumulator() = default;
void Accumulator::Add(const DataChunk &batch) {
	Require(batch.ColumnCount() == state->columns.size() && batch.size() <= UINT64_MAX - state->rows,
	        "Invalid statistics input dimensions");
	for (idx_t i = 0; i < state->columns.size(); ++i) {
		auto &column = *state->columns[i];
		auto &result = column.result;
		const auto &schema = state->schema.columns[i];
		Require(batch.data[i].GetType() == schema.type && batch.data[i].size() == batch.size(),
		        "Invalid statistics input type/size");
		auto visit = [&]<class T>() {
			auto values = batch.data[i].Values<T>();
			for (auto entry : values) {
				if (!entry.IsValid()) {
					Require(schema.nullable, "NULL in nonnullable statistics column");
					++result.null_count;
					continue;
				}
				const auto value = entry.GetValue();
				uint64_t bytes = Width(schema.type);
				char fixed[8];
				std::string_view key;
				std::optional<Value> scalar;
				if constexpr (std::is_same_v<T, string_t>) {
					bytes = value.GetSize();
					key = std::string_view(value.GetData(), bytes);
					if (bytes <= synopsis::STRING_BYTES) {
						scalar = Value(value.GetString());
					} else {
						result.bounds_complete = false;
						result.minimum.reset();
						result.maximum.reset();
					}
				} else if constexpr (std::is_same_v<T, bool>) {
					fixed[0] = value ? 1 : 0;
					key = {fixed, 1};
					scalar = Value::BOOLEAN(value);
				} else {
					uint64_t bits;
					if constexpr (std::is_same_v<T, double>) {
						bits = std::isnan(value) ? UINT64_C(0x7ff8000000000000)
						       : value == 0      ? 0
						                         : std::bit_cast<uint64_t>(value);
						scalar = Value::DOUBLE(value);
					} else {
						bits = uint64_t(value);
						scalar = Value::BIGINT(value);
					}
					PutLE64(fixed, bits);
					key = {fixed, 8};
				}
				Require(bytes <= UINT64_MAX - result.value_bytes, "Statistics value byte capacity");
				result.value_bytes += bytes;
				if (result.bounds_complete && scalar) {
					if (!result.minimum || ValueOperations::LessThan(*scalar, *result.minimum)) {
						result.minimum = *scalar;
					}
					if (!result.maximum || ValueOperations::GreaterThan(*scalar, *result.maximum)) {
						result.maximum = *scalar;
					}
				}
				column.Distinct(key);
			}
		};
		switch (schema.type.id()) {
		case LogicalTypeId::VARCHAR:
			visit.template operator()<string_t>();
			break;
		case LogicalTypeId::BIGINT:
			visit.template operator()<int64_t>();
			break;
		case LogicalTypeId::DOUBLE:
			visit.template operator()<double>();
			break;
		case LogicalTypeId::BOOLEAN:
			visit.template operator()<bool>();
			break;
		default:
			throw InvalidInputException("Unsupported statistics column type");
		}
	}
	state->rows += batch.size();
}
Values Accumulator::Finish() {
	Values out;
	out.row_count = state->rows;
	for (auto &column : state->columns) {
		if (column->known || column->result.null_count == state->rows) {
			column->result.distinct_count = column->distinct ? column->distinct->size() : 0;
		}
		out.columns.push_back(std::move(column->result));
	}
	return out;
}
string Encode(const StorageTableDefinition &schema, const Values &stats, Allocator &allocator) {
	Require(stats.columns.size() == schema.columns.size() && stats.source_sequence != UINT64_MAX &&
	            stats.snapshot_sequence == stats.source_sequence + 1,
	        "Statistics publication identity");
	string out(HEADER, '\0');
	PutLE32(out.data(), MAGIC);
	PutLE32(out.data() + 4, 1);
	PutLE64(out.data() + 8, stats.snapshot_sequence);
	PutLE64(out.data() + 16, stats.source_sequence);
	PutLE64(out.data() + 24, stats.publication_revision);
	PutLE64(out.data() + 32, stats.row_count);
	PutLE32(out.data() + 40, uint32_t(stats.columns.size()));
	const auto schema_hash = SchemaHash(schema);
	memcpy(out.data() + 44, schema_hash.data(), DIGEST);
	for (idx_t i = 0; i < stats.columns.size(); ++i) {
		const auto &column = stats.columns[i];
		Require(column.column == i && bool(column.minimum) == bool(column.maximum),
		        "Invalid statistics column identity");
		string page;
		if (column.minimum) {
			Vector endpoints(schema.columns[i].type, 2);
			endpoints.SetValue(0, *column.minimum);
			endpoints.SetValue(1, *column.maximum);
			FlatVector::SetSize(endpoints, 2);
			auto values = EncodeColumnPage(endpoints, 0, 2, allocator, 2048, false);
			page.resize(64 + values.decoded_length);
			WriteOriginalColumnPage(page, 1, uint32_t(i), 0, values);
		}
		const auto at = out.size();
		out.resize(at + 36);
		PutLE32(out.data() + at, uint32_t(i));
		PutLE32(out.data() + at + 4,
		        (column.distinct_count ? 1 : 0) | (column.bounds_complete ? 2 : 0) | (!page.empty() ? 4 : 0));
		PutLE64(out.data() + at + 8, column.null_count);
		PutLE64(out.data() + at + 16, column.value_bytes);
		PutLE64(out.data() + at + 24, column.distinct_count.value_or(0));
		PutLE32(out.data() + at + 32, uint32_t(page.size()));
		out += page;
	}
	const auto digest = Hash(out);
	out.append(reinterpret_cast<const char *>(digest.data()), DIGEST);
	return out;
}
Values Decode(const StorageTableDefinition &schema, std::string_view bytes, Allocator &allocator) {
	Require(bytes.size() >= HEADER + DIGEST && bytes.size() <= HEADER + DIGEST + schema.columns.size() * 2048,
	        "Statistics envelope size");
	const auto digest = Hash(bytes.substr(0, bytes.size() - DIGEST)), schema_hash = SchemaHash(schema);
	Require(!memcmp(digest.data(), bytes.data() + bytes.size() - DIGEST, DIGEST) && GetLE32(bytes.data()) == MAGIC &&
	            GetLE32(bytes.data() + 4) == 1 && GetLE32(bytes.data() + 40) == schema.columns.size() &&
	            !memcmp(schema_hash.data(), bytes.data() + 44, DIGEST),
	        "Statistics envelope identity/checksum");
	Values out;
	out.snapshot_sequence = GetLE64(bytes.data() + 8);
	out.source_sequence = GetLE64(bytes.data() + 16);
	out.publication_revision = GetLE64(bytes.data() + 24);
	out.row_count = GetLE64(bytes.data() + 32);
	Require(out.source_sequence != UINT64_MAX && out.snapshot_sequence == out.source_sequence + 1,
	        "Statistics sequence identity");
	idx_t at = HEADER;
	for (idx_t i = 0; i < schema.columns.size(); ++i) {
		Require(at <= bytes.size() - DIGEST && bytes.size() - DIGEST - at >= 36, "Statistics column truncated");
		const auto flags = GetLE32(bytes.data() + at + 4), length = GetLE32(bytes.data() + at + 32);
		ColumnStatistics column;
		column.column = uint32_t(i);
		column.null_count = GetLE64(bytes.data() + at + 8);
		column.value_bytes = GetLE64(bytes.data() + at + 16);
		const auto ndv = GetLE64(bytes.data() + at + 24);
		column.bounds_complete = flags & 2;
		Require(GetLE32(bytes.data() + at) == i && !(flags & ~7U) && column.null_count <= out.row_count &&
		            ((flags & 1) ? (ndv <= out.row_count - column.null_count &&
		                            ((ndv == 0) == (column.null_count == out.row_count)))
		                         : ndv == 0) &&
		            bool(flags & 4) == (length != 0) && (!(flags & 4) || (flags & 2)),
		        "Statistics column declaration");
		if (flags & 1) {
			column.distinct_count = ndv;
		}
		const auto non_null = out.row_count - column.null_count, width = Width(schema.columns[i].type);
		Require((non_null || !column.value_bytes) &&
		            (!width || (non_null <= UINT64_MAX / width && column.value_bytes == non_null * width)),
		        "Statistics value byte count");
		at += 36;
		Require(length <= 2048 && length <= bytes.size() - DIGEST - at, "Statistics endpoint length");
		if (length) {
			auto page = ReadOriginalColumnPage(bytes.substr(at, length), 1, uint32_t(i), 0, 2, 2048);
			Require(page.physical_type == StoragePhysicalType(schema.columns[i].type), "Statistics endpoint type");
			Vector values(schema.columns[i].type, nullptr);
			DecodeColumnPage(page, allocator, values, 2048);
			column.minimum = values.GetValue(0);
			column.maximum = values.GetValue(1);
			Require(!column.minimum->IsNull() && !column.maximum->IsNull() &&
			            ValueOperations::LessThanEquals(*column.minimum, *column.maximum) &&
			            (!column.distinct_count ||
			             (Value::NotDistinctFrom(*column.minimum, *column.maximum) == (*column.distinct_count == 1))),
			        "Statistics endpoint order/domain");
		}
		Require(!column.bounds_complete || (column.minimum.has_value() == (column.null_count < out.row_count)),
		        "Statistics endpoint presence");
		at += length;
		out.columns.push_back(std::move(column));
	}
	Require(at == bytes.size() - DIGEST, "Statistics trailing data");
	return out;
}
} // namespace duckdb::rocks_storage::statistics
