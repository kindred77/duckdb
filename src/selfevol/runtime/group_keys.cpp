#include "duckdb/common/bit_utils.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "duckdb/execution/operator/aggregate/aggregate_object.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"
#include "duckdb/selfevol/kernel/input/nullable_input.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/vector/vector_writer.hpp"

namespace duckdb {
namespace selfevol {

bool ClusteredReduction::CanPackKeys(const DataChunk &keys) {
	if (keys.ColumnCount() > 3) {
		return false;
	}
	for (idx_t col = 0; col < keys.ColumnCount(); col++) {
		auto &key = keys.data[col];
		const bool narrow = keys.ColumnCount() == 3 && col < 2;
		if (key.GetVectorType() == VectorType::DICTIONARY_VECTOR) {
			if (narrow && DictionaryVector::Child(key).size() > 65536) {
				return false;
			}
			continue;
		}
		switch (key.GetType().id()) {
		case LogicalTypeId::BIGINT:
			if (keys.ColumnCount() != 1 && (col != 1 || keys.ColumnCount() != 2)) {
				return false;
			}
			continue;
		case LogicalTypeId::DATE:
		case LogicalTypeId::INTEGER:
		case LogicalTypeId::UINTEGER:
			if (narrow) {
				return false;
			}
			break;
		case LogicalTypeId::TINYINT:
		case LogicalTypeId::SMALLINT:
		case LogicalTypeId::UTINYINT:
			break;
		default:
			return false;
		}
		if (key.Validity().CanHaveNull()) {
			return false;
		}
	}
	return true;
}

static inline void StoreLane(uint64_t &token, uint32_t lane, idx_t shift) {
	token = shift ? token | (uint64_t(lane) << shift) : lane;
	if (shift == 16) {
		// Retain the middle lane while mixing it into the bucket index.
		token ^= (lane * 131U) & 65535U;
	}
}

template <class T>
static void PackLane(const Vector &key, array_ptr<uint64_t> tokens, idx_t shift) {
	for (auto entry : key.Values<T>()) {
		auto j = entry.GetIndex();
		auto lane = sizeof(T) <= 2 ? static_cast<uint16_t>(entry.GetValue()) : static_cast<uint32_t>(entry.GetValue());
		StoreLane(tokens[j], lane, shift);
	}
}

static bool PackBigInt(const Vector &key, array_ptr<uint64_t> tokens, idx_t shift) {
	if (!shift && key.GetVectorType() == VectorType::FLAT_VECTOR &&
	    FlatVector::Validity(key).CheckAllValid(key.size())) {
		for (auto entry : key.Values<int64_t>()) {
			tokens[entry.GetIndex()] = static_cast<uint64_t>(entry.GetValue());
		}
		return true;
	}
	// Reserve one code for NULL. A real key at that code sends the entire batch to the native table.
	for (auto entry : key.Values<int64_t>()) {
		auto j = entry.GetIndex();
		if (!shift) {
			if (entry.IsValid() && entry.GetValue() == INT64_MIN) {
				return false;
			}
			tokens[j] = static_cast<uint64_t>(entry.IsValid() ? entry.GetValue() : INT64_MIN);
		} else {
			if (entry.IsValid() && (entry.GetValue() <= INT32_MIN || entry.GetValue() > INT32_MAX)) {
				return false;
			}
			auto lane = static_cast<uint32_t>(entry.IsValid() ? entry.GetValue() : INT32_MIN);
			tokens[j] |= uint64_t(lane) << shift;
		}
	}
	return true;
}

// A dictionary index identifies one value within a batch. Flat keys require a collision check.
// Cache only the most recent representative per bucket. Collisions remain separate native rows.
template <class T>
static idx_t CompactIntegerCounts(const Vector &input, sel_t *representatives, GroupScratch &scratch) {
	constexpr idx_t buckets = 512;
	sel_t index[buckets] = {};
	sel_t missing = 0;
	auto values = input.Values<T>();
	idx_t count = 0;
	scratch.slots.resize(input.size());
	for (auto entry : values) {
		auto &slot = entry.IsValid() ? index[uint64_t(entry.GetValue()) & (buckets - 1)] : missing;
		if (slot && (!entry.IsValid() || values[representatives[slot - 1]].GetValue() == entry.GetValue())) {
			scratch.slots[slot - 1]++;
			continue;
		}
		representatives[count] = entry.GetIndex();
		scratch.slots[count] = 1;
		scratch.active[count] = count;
		slot = ++count;
	}
	return count;
}

bool ClusteredReduction::PrepareKeys(Allocator &allocator, DataChunk &keys, DataChunk &payload,
                                     optional_ptr<Vector> hashes) {
	auto n = keys.size();
	if (!n || n > STANDARD_VECTOR_SIZE || (!distinct_keys && payload.size() != n) ||
	    payload.ColumnCount() != (star_only || distinct_keys ? 0 : 1) || !keys.ColumnCount() ||
	    keys.ColumnCount() > ((star_only || distinct_keys) ? 3 : 2)) {
		return false;
	}
	if (skip_compaction) {
		skip_compaction--;
		return false;
	}
	if ((star_only || distinct_keys) && !hashes && keys.ColumnCount() == 1 && n >= 128 && n <= 4095 &&
	    (keys.data[0].GetType() == LogicalType::BIGINT || keys.data[0].GetType() == LogicalType::INTEGER)) {
		sel_t reps[STANDARD_VECTOR_SIZE];
		auto &key = keys.data[0];
		auto count = key.GetType() == LogicalType::BIGINT ? CompactIntegerCounts<int64_t>(key, reps, scratch)
		                                                  : CompactIntegerCounts<int32_t>(key, reps, scratch);
		if (count * 4 > n * 3) {
			std::fill(scratch.slots.begin(), scratch.slots.end(), 0);
			scratch.used = 0;
			skip_compaction = 31;
			return false;
		}
		if (!compact.ColumnCount()) {
			compact.Initialize(allocator, keys.GetTypes());
		} else {
			compact.Reset();
		}
		SelectionVector selection(reps, n);
		keys.Copy(compact, selection, count);
		scratch.used = count;
		if (distinct_keys) {
			std::fill(scratch.slots.begin(), scratch.slots.end(), 0);
			scratch.used = 0;
		}
		return true;
	}
	// For paired SUM keys, reuse resolved native slots instead of building a second batch-local hash table.
	if (keys.ColumnCount() == 2 && code->operation == BigIntReduction::SUM) {
		return false;
	}
	// A single dense dictionary already has stable slots in the native table.
	if (keys.ColumnCount() == 1 && keys.data[0].GetVectorType() == VectorType::DICTIONARY_VECTOR &&
	    DictionaryVector::Child(keys.data[0]).size() <= 256 && code->operation == BigIntReduction::SUM) {
		return false;
	}
	uint64_t tokens[STANDARD_VECTOR_SIZE];
	bool encoded = !hashes;
	if (!hashes && (star_only || distinct_keys) && keys.ColumnCount() == 3 &&
	    keys.data[0].GetVectorType() == VectorType::DICTIONARY_VECTOR &&
	    keys.data[1].GetVectorType() == VectorType::DICTIONARY_VECTOR &&
	    keys.data[2].GetVectorType() == VectorType::FLAT_VECTOR && keys.data[2].GetType() == LogicalType::INTEGER) {
		auto &first = DictionaryVector::SelVector(keys.data[0]);
		auto &second = DictionaryVector::SelVector(keys.data[1]);
		for (auto entry : keys.data[2].Values<int32_t>()) {
			auto j = entry.GetIndex();
			uint64_t lane = static_cast<uint32_t>(entry.GetValue());
			tokens[j] = (lane << 32) | first.get_index(j);
			StoreLane(tokens[j], second.get_index(j), 16);
		}
	} else if (!hashes && (star_only || distinct_keys)) {
		// Use either two 32-bit lanes or a 16/16/32 layout.
		for (idx_t col = 0; col < keys.ColumnCount(); col++) {
			auto &key = keys.data[col];
			const idx_t shift = keys.ColumnCount() == 3 ? col * 16 : col * 32;
			if (key.GetVectorType() == VectorType::DICTIONARY_VECTOR) {
				auto &sel = DictionaryVector::SelVector(key);
				for (idx_t j = 0; j < n; j++) {
					auto lane = sel.get_index(j);
					StoreLane(tokens[j], lane, shift);
				}
				continue;
			}
			switch (key.GetType().id()) {
			case LogicalTypeId::BIGINT:
				if (!PackBigInt(key, {tokens, n}, shift)) {
					return false;
				}
				break;
			case LogicalTypeId::INTEGER:
				PackLane<int32_t>(key, {tokens, n}, shift);
				break;
			case LogicalTypeId::TINYINT:
				PackLane<int8_t>(key, {tokens, n}, shift);
				break;
			case LogicalTypeId::SMALLINT:
				PackLane<int16_t>(key, {tokens, n}, shift);
				break;
			case LogicalTypeId::UTINYINT:
				PackLane<uint8_t>(key, {tokens, n}, shift);
				break;
			case LogicalTypeId::UINTEGER:
				PackLane<uint32_t>(key, {tokens, n}, shift);
				break;
			case LogicalTypeId::DATE:
				for (auto entry : key.Values<date_t>()) {
					auto j = entry.GetIndex();
					auto lane = static_cast<uint32_t>(entry.GetValue().days);
					StoreLane(tokens[j], lane, shift);
				}
				break;
			default:
				return false;
			}
		}
	} else if (hashes) {
		auto values = hashes->Values<hash_t>();
		for (auto value : values) {
			if (!value.IsValid()) {
				return false;
			}
			tokens[value.GetIndex()] = value.GetValue();
		}
	} else {
		for (auto &column : keys.data) {
			if (column.GetType() != LogicalType::VARCHAR) {
				return false;
			}
			encoded &= column.GetVectorType() == VectorType::DICTIONARY_VECTOR;
		}
		if (encoded) {
			auto &first = DictionaryVector::SelVector(keys.data[0]);
			for (idx_t j = 0; j < n; j++) {
				tokens[j] = first.get_index(j);
			}
			if (keys.ColumnCount() == 2) {
				auto &second = DictionaryVector::SelVector(keys.data[1]);
				for (idx_t j = 0; j < n; j++) {
					tokens[j] |= uint64_t(second.get_index(j)) << 32;
				}
			}
		} else {
			for (idx_t col = 0; col < keys.ColumnCount(); col++) {
				auto values = keys.data[col].Values<string_t>();
				for (auto item : values) {
					auto j = item.GetIndex();
					auto hash = item.IsValid() ? Hash(item.GetValue()) : 0;
					tokens[j] = col ? CombineHash(Hash(tokens[j]), hash) : hash;
				}
			}
		}
	}
	sel_t reps[STANDARD_VECTOR_SIZE], ids[STANDARD_VECTOR_SIZE];
	auto count = code->ProbeGroups({tokens, n}, {reps, n}, {ids, n});
	if (!count || count > n) {
		return false;
	}
	for (idx_t j = 0; j < n; j++) {
		if (ids[j] >= count || reps[ids[j]] > j || tokens[j] != tokens[reps[ids[j]]]) {
			throw InternalException("Invalid group representative");
		}
	}
	// Nearly unique batches cannot repay key validation, copying and a second hash lookup.
	if ((star_only || distinct_keys) && n >= 128 && count * 8 > n * 7) {
		skip_compaction = 31;
		return false;
	}
	if (hashes && count < n) {
		SelectionVector same(STANDARD_VECTOR_SIZE), equal(STANDARD_VECTOR_SIZE);
		for (idx_t j = 0; j < n; j++) {
			same.set_index(j, reps[ids[j]]);
		}
		for (auto &column : keys.data) {
			Vector peers(column, same, n);
			if (VectorOperations::NotDistinctFrom(column, peers, nullptr, n, &equal, nullptr) != n) {
				return false;
			}
		}
	} else if (!hashes && !encoded) {
		for (auto &column : keys.data) {
			auto values = column.Values<string_t>();
			for (auto item : values) {
				auto other = values[reps[ids[item.GetIndex()]]];
				if (item.IsValid() != other.IsValid() || (item.IsValid() && item.GetValue() != other.GetValue())) {
					return false;
				}
			}
		}
	}
	if (!compact.ColumnCount()) {
		compact.Initialize(allocator, keys.GetTypes());
	} else {
		compact.Reset();
	}
	SelectionVector selection(reps, n);
	// Copy the selected values so the chunk cannot retain a stack-backed selection.
	keys.Copy(compact, selection, count);
	if (distinct_keys) {
		return true;
	}
	scratch.slots.resize(count);
	if (star_only) {
		Vector rows(LogicalType::BIGINT, 0);
		rows.Slice(partial.data[0], 0, n);
		return code->Group(rows, ids, nullptr, scratch);
	}
	if (code->Group(payload.data[0], ids, nullptr, scratch)) {
		return true;
	}
	if (payload.data[0].GetVectorType() == VectorType::FLAT_VECTOR) {
		return false;
	}
	Vector flat(LogicalType::BIGINT, n);
	auto values = payload.data[0].Values<int64_t>();
	{
		auto writer = FlatVector::Writer<int64_t>(flat, n);
		for (auto value : values) {
			if (value.IsValid()) {
				writer.WriteValue(value.GetValue());
			} else {
				writer.WriteNull();
			}
		}
	}
	return code->Group(flat, ids, nullptr, scratch);
}

// Only associative integer reductions. The host table still owns combine, finalize and NULL groups.
bool AggregateExperiment::CollapseGroups(BigIntAggregateKernel &code, DataChunk &keys, idx_t key_index,
                                         DataChunk &payload) {
	auto n = keys.size();
	if (n < 3 || n > STANDARD_VECTOR_SIZE || payload.ColumnCount() != 1 || payload.size() != n ||
	    payload.data[0].GetType() != LogicalType::BIGINT) {
		return false;
	}
	auto &key = keys.data[key_index];
	switch (key.GetType().id()) {
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
		break;
	default:
		return false;
	}
	Vector encoded(LogicalType::BIGINT, n);
	if (key.GetType() == LogicalType::BIGINT) {
		encoded.Reference(key);
	} else {
		VectorOperations::DefaultCast(key, encoded, n);
	}
	auto distinct = KeyExperiment::Encode(encoded);
	if (!distinct || distinct > 64) {
		return false;
	}
	auto &ids = DictionaryVector::SelVector(encoded);
	idx_t ends[64] = {};
	for (idx_t i = 0; i < n; i++) {
		ends[ids.get_index(i)]++;
	}
	for (idx_t i = 1; i < distinct; i++) {
		ends[i] += ends[i - 1];
	}
	SelectionVector permutation(n), first(distinct);
	for (idx_t i = n; i > 0; i--) {
		auto id = ids.get_index(i - 1);
		permutation.set_index(--ends[id], NumericCast<sel_t>(i - 1));
	}
	int64_t results[64];
	for (idx_t i = 0; i < distinct; i++) {
		auto start = ends[i];
		auto size = (i + 1 == distinct ? n : ends[i + 1]) - start;
		first.set_index(i, permutation.get_index(start));
		SelectionVector run(permutation.data() + start, size);
		Vector input(payload.data[0], run, size);
		auto result = code.Partial(input);
		if (!result) {
			return false;
		}
		results[i] = *result;
	}
	Vector reduced(LogicalType::BIGINT, distinct);
	{
		auto writer = FlatVector::Writer<int64_t>(reduced, distinct);
		for (idx_t i = 0; i < distinct; i++) {
			writer.WriteValue(results[i]);
		}
	}
	keys.Slice(first, distinct);
	keys.CheckCardinality(distinct);
	payload.data[0].Reference(reduced);
	payload.CheckCardinality(distinct);
	return true;
}

} // namespace selfevol
} // namespace duckdb
