#include "duckdb/rocksdb/column_page_synopsis.hpp"
#include "../io/verified_synopsis.hpp"
#include "duckdb/rocksdb/column_page_codec.hpp"
#include "duckdb/rocksdb/storage_encoding.hpp"
#include "duckdb/common/value_operations/value_operations.hpp"
#include "duckdb/common/operator/comparison_operators.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "utf8proc_wrapper.hpp"
#include "bitmap_codec.h"
#include "mbedtls_wrapper.hpp"
#include <array>
#include <bit>
#include <cstdlib>
#include <cstring>

namespace duckdb {
namespace rocks_storage {
namespace synopsis {
namespace {
using namespace migration::codec;
constexpr uint32_t MAGIC = 0x59485A33;
void Require(bool condition, const char *message) {
	if (!condition) {
		throw InvalidInputException(message);
	}
}
void Unknown(ColumnSynopsis &s, Coverage coverage) {
	s.coverage = coverage;
	s.has_null = s.has_non_null = false;
	s.every_page_has_null = s.every_page_has_non_null = false;
	s.minimum.reset();
	s.maximum.reset();
	s.max_page_minimum.reset();
	s.min_page_maximum.reset();
}
void ValidateCell(const StorageColumn &column, const Value &value) {
	Require(!value.IsNull() && value.type().id() == column.type.id(), "Invalid synopsis typed endpoint");
	if (column.type.id() == LogicalTypeId::VARCHAR) {
		const auto &text = StringValue::Get(value);
		Require(Utf8Proc::IsValid(text.data(), text.size()), "Invalid synopsis UTF8 endpoint");
	}
}
bool Bounded(const Value &value, idx_t bound) {
	return value.type().id() != LogicalTypeId::VARCHAR || StringValue::Get(value).size() <= bound;
}
void Validate(const StorageColumn &column, const ColumnSynopsis &s) {
	StoragePhysicalType(column.type);
	Require(s.group && s.group != UINT32_MAX, "Invalid synopsis group identity");
	if (s.coverage != Coverage::SUPPORTED) {
		Require(s.coverage == Coverage::ABSENT || s.coverage == Coverage::UNSUPPORTED || s.coverage == Coverage::DIRTY,
		        "Invalid synopsis coverage");
		Require(!s.has_null && !s.has_non_null && !s.minimum && !s.maximum && !s.every_page_has_null &&
		            !s.every_page_has_non_null && !s.max_page_minimum && !s.min_page_maximum,
		        "Unknown synopsis coverage carries bounds");
		return;
	}
	Require((s.rows ? s.has_null || s.has_non_null : !s.has_null && !s.has_non_null) &&
	            (column.nullable || !s.has_null) && bool(s.minimum) == s.has_non_null &&
	            bool(s.maximum) == s.has_non_null && (!s.every_page_has_null || s.has_null) &&
	            (!s.every_page_has_non_null || s.has_non_null),
	        "Invalid synopsis coverage flags");
	if (s.has_non_null) {
		ValidateCell(column, *s.minimum);
		ValidateCell(column, *s.maximum);
		Require(Bounded(*s.minimum, STRING_BYTES) && Bounded(*s.maximum, STRING_BYTES) &&
		            ValueOperations::LessThanEquals(*s.minimum, *s.maximum),
		        "Invalid synopsis extrema");
	}
	Require(bool(s.max_page_minimum) == bool(s.min_page_maximum), "Incomplete synopsis Page bounds");
	if (s.max_page_minimum) {
		Require(s.page == GROUP_PAGE && s.rows && s.every_page_has_non_null, "Invalid synopsis Page coverage");
		for (const auto *value : {&*s.max_page_minimum, &*s.min_page_maximum}) {
			ValidateCell(column, *value);
			Require(Bounded(*value, PAGE_CANDIDATE_STRING_BYTES) &&
			            ValueOperations::LessThanEquals(*s.minimum, *value) &&
			            ValueOperations::LessThanEquals(*value, *s.maximum),
			        "Invalid synopsis Page endpoint");
		}
	}
}
bool PageBoundsAdmitted(const ColumnSynopsis &s) {
	return s.coverage == Coverage::SUPPORTED && s.rows && s.has_non_null &&
	       Bounded(*s.minimum, PAGE_CANDIDATE_STRING_BYTES) && Bounded(*s.maximum, PAGE_CANDIDATE_STRING_BYTES);
}
void FinishPagePresence(ColumnSynopsis &s) {
	s.every_page_has_null = s.coverage == Coverage::SUPPORTED && s.rows && s.has_null;
	s.every_page_has_non_null = s.coverage == Coverage::SUPPORTED && s.rows && s.has_non_null;
	if (s.page == GROUP_PAGE && PageBoundsAdmitted(s)) {
		s.max_page_minimum = s.minimum;
		s.min_page_maximum = s.maximum;
	} else {
		s.max_page_minimum.reset();
		s.min_page_maximum.reset();
	}
}
bool EndpointMatches(const Value &value, const ColumnPredicate &p) {
	if (p.operation == PredicateOperator::IS_NULL) {
		return false;
	}
	if (p.operation == PredicateOperator::IS_NOT_NULL) {
		return true;
	}
	switch (p.operation) {
	case PredicateOperator::EQUAL:
		return ValueOperations::Equals(value, *p.value);
	case PredicateOperator::LESS:
		return ValueOperations::LessThan(value, *p.value);
	case PredicateOperator::LESS_OR_EQUAL:
		return ValueOperations::LessThanEquals(value, *p.value);
	case PredicateOperator::GREATER:
		return ValueOperations::GreaterThan(value, *p.value);
	case PredicateOperator::GREATER_OR_EQUAL:
		return ValueOperations::GreaterThanEquals(value, *p.value);
	default:
		throw InternalException("Unvalidated synopsis predicate");
	}
}
bool IntervalMayMatch(const Value &minimum, const Value &maximum, const ColumnPredicate &p) {
	switch (p.operation) {
	case PredicateOperator::EQUAL:
		return ValueOperations::LessThanEquals(minimum, *p.value) &&
		       ValueOperations::GreaterThanEquals(maximum, *p.value);
	case PredicateOperator::LESS:
	case PredicateOperator::LESS_OR_EQUAL:
		return EndpointMatches(minimum, p);
	case PredicateOperator::GREATER:
	case PredicateOperator::GREATER_OR_EQUAL:
		return EndpointMatches(maximum, p);
	default:
		throw InternalException("Unvalidated synopsis range predicate");
	}
}
bool NonNullMatch(const ColumnSynopsis &s, const ColumnPredicate &p) {
	return s.coverage == Coverage::SUPPORTED && s.rows && s.has_non_null && EndpointMatches(*s.minimum, p) &&
	       EndpointMatches(*s.maximum, p);
}
} // namespace
std::array<uint8_t, 32> Digest(std::string_view bytes) {
	std::array<uint8_t, 32> result;
	duckdb_mbedtls::MbedTlsWrapper::ComputeSha256Hash(bytes.data(), bytes.size(),
	                                                  reinterpret_cast<char *>(result.data()));
	return result;
}
bool DecodeScratchEnabled() {
	static const bool enabled = [] {
		const auto *value = std::getenv("YIHUDB_ROCKS_SYNOPSIS_DECODE_SCRATCH");
		return !value || std::strcmp(value, "0") != 0;
	}();
	return enabled;
}
bool GroupPageProofEnabled() {
	static const bool enabled = [] {
		const auto *value = std::getenv("YIHUDB_ROCKS_GROUP_PAGE_PROOF");
		return !value || std::strcmp(value, "0") != 0;
	}();
	return enabled;
}
bool FilterProofEnabled() {
	static const bool enabled = [] {
		const auto *value = std::getenv("YIHUDB_ROCKS_SYNOPSIS_FILTER_PROOF");
		return !value || std::strcmp(value, "0") != 0;
	}();
	return enabled;
}
void MarkDirty(ColumnSynopsis &s) {
	Unknown(s, Coverage::DIRTY);
}
template <class T>
static void BuildTypedBounds(ColumnSynopsis &summary, const Vector &values) {
	T low {}, high {};
	auto input = values.Values<T>();
	for (auto entry : input) {
		if (!entry.IsValid()) {
			summary.has_null = true;
			continue;
		}
		const auto value = entry.GetValue();
		if constexpr (std::is_same_v<T, string_t>) {
			if (value.GetSize() > STRING_BYTES) {
				Unknown(summary, Coverage::UNSUPPORTED);
				return;
			}
			Require(Utf8Proc::IsValid(value.GetData(), value.GetSize()), "Invalid synopsis UTF8 endpoint");
		}
		if (!summary.has_non_null) {
			low = high = value;
			summary.has_non_null = true;
		} else if (LessThan::Operation(value, low)) {
			low = value;
		} else if (GreaterThan::Operation(value, high)) {
			high = value;
		}
	}
	if (summary.has_non_null) {
		// Only the two endpoints outlive the input batch.
		summary.minimum = Value::CreateValue(low);
		summary.maximum = Value::CreateValue(high);
	}
}

ColumnSynopsis Build(const StorageColumn &column, uint32_t group, uint32_t ordinal, uint32_t page, const Vector &values,
                     bool typed) {
	Require(values.GetType().id() == column.type.id() && values.size() <= UINT32_MAX,
	        "Invalid synopsis input type/rows");
	ColumnSynopsis s {group, ordinal, page, uint32_t(values.size())};
	if (!column.nullable) {
		auto validity = values.Validity();
		for (idx_t row = 0; row < values.size(); ++row) {
			Require(validity.IsValid(row), "NULL in nonnullable synopsis input");
		}
	}
	auto add = [&](const Value &value) {
		if (value.IsNull()) {
			s.has_null = true;
			return;
		}
		ValidateCell(column, value);
		if (!s.has_non_null) {
			s.minimum = s.maximum = value;
			s.has_non_null = true;
		} else {
			if (ValueOperations::LessThan(value, *s.minimum)) {
				s.minimum = value;
			}
			if (ValueOperations::GreaterThan(value, *s.maximum)) {
				s.maximum = value;
			}
		}
	};
	if (typed && column.type.id() == LogicalTypeId::BIGINT) {
		BuildTypedBounds<int64_t>(s, values);
	} else if (typed && column.type.id() == LogicalTypeId::VARCHAR) {
		BuildTypedBounds<string_t>(s, values);
	} else if (column.type.id() == LogicalTypeId::VARCHAR) {
		auto strings = values.Values<string_t>();
		for (auto entry : strings) {
			if (!entry.IsValid()) {
				add(Value(column.type));
			} else if (entry.GetValue().GetSize() > STRING_BYTES) {
				Unknown(s, Coverage::UNSUPPORTED);
				break;
			} else {
				add(Value(entry.GetValue().GetString()));
			}
		}
	} else {
		for (idx_t row = 0; row < values.size(); ++row) {
			add(values.GetValue(row));
		}
	}
	FinishPagePresence(s);
	Validate(column, s);
	return s;
}
ColumnSynopsis Union(const StorageColumn &column, const ColumnSynopsis &a, const ColumnSynopsis &b) {
	Validate(column, a);
	Validate(column, b);
	Require(a.group == b.group && a.column == b.column && a.page == GROUP_PAGE &&
	            uint64_t(a.rows) + b.rows <= UINT32_MAX,
	        "Invalid synopsis union identity/range");
	auto result = a;
	result.rows += b.rows;
	if (a.coverage != Coverage::SUPPORTED || b.coverage != Coverage::SUPPORTED) {
		auto coverage = a.coverage == Coverage::DIRTY || b.coverage == Coverage::DIRTY ? Coverage::DIRTY
		                : a.coverage == Coverage::UNSUPPORTED || b.coverage == Coverage::UNSUPPORTED
		                    ? Coverage::UNSUPPORTED
		                    : Coverage::ABSENT;
		Unknown(result, coverage);
		return result;
	}
	result.has_null |= b.has_null;
	if (!a.rows) {
		result.every_page_has_null = b.every_page_has_null;
		result.every_page_has_non_null = b.every_page_has_non_null;
	} else if (b.rows) {
		result.every_page_has_null &= b.every_page_has_null;
		result.every_page_has_non_null &= b.every_page_has_non_null;
	}
	if (b.rows) {
		const auto *low = b.page == GROUP_PAGE ? (b.max_page_minimum ? &*b.max_page_minimum : nullptr)
		                                       : (PageBoundsAdmitted(b) ? &*b.minimum : nullptr);
		const auto *high = b.page == GROUP_PAGE ? (b.min_page_maximum ? &*b.min_page_maximum : nullptr)
		                                        : (low ? &*b.maximum : nullptr);
		if ((!a.rows || result.max_page_minimum) && low) {
			if (!a.rows || ValueOperations::GreaterThan(*low, *result.max_page_minimum)) {
				result.max_page_minimum = *low;
			}
			if (!a.rows || ValueOperations::LessThan(*high, *result.min_page_maximum)) {
				result.min_page_maximum = *high;
			}
		} else {
			result.max_page_minimum.reset();
			result.min_page_maximum.reset();
		}
	}
	if (!b.has_non_null) {
		return result;
	}
	if (!result.has_non_null) {
		result.minimum = b.minimum;
		result.maximum = b.maximum;
		result.has_non_null = true;
		return result;
	}
	if (ValueOperations::LessThan(*b.minimum, *result.minimum)) {
		result.minimum = b.minimum;
	}
	if (ValueOperations::GreaterThan(*b.maximum, *result.maximum)) {
		result.maximum = b.maximum;
	}
	return result;
}
static bool MatchesBounds(const ColumnSynopsis &s, const ColumnPredicate &p) {
	if (s.coverage != Coverage::SUPPORTED) {
		return true;
	}
	if (p.operation == PredicateOperator::IS_NULL) {
		return s.has_null;
	}
	if (p.operation == PredicateOperator::IS_NOT_NULL) {
		return s.has_non_null;
	}
	return s.has_non_null && IntervalMayMatch(*s.minimum, *s.maximum, p);
}
bool MayMatch(const StorageColumn &column, const ColumnSynopsis &s, const ColumnPredicate &p) {
	ValidateColumnPredicate(column, p);
	Validate(column, s);
	return MatchesBounds(s, p);
}
bool MayMatchAll(const StorageColumn &column, const ColumnSynopsis &s, std::span<const ColumnPredicate> predicates) {
	if (predicates.empty()) {
		return true;
	}
	if (!MayMatch(column, s, predicates.front())) {
		return false;
	}
	for (const auto &predicate : predicates.subspan(1)) {
		ValidateColumnPredicate(column, predicate);
		if (!MatchesBounds(s, predicate)) {
			return false;
		}
	}
	return true;
}
bool AllNonNullValuesMatch(const StorageColumn &column, const ColumnSynopsis &s, const ColumnPredicate &p) {
	ValidateColumnPredicate(column, p);
	Validate(column, s);
	return NonNullMatch(s, p);
}
bool EveryPageMayMatch(const StorageColumn &column, const ColumnSynopsis &s, const ColumnPredicate &p) {
	ValidateColumnPredicate(column, p);
	Validate(column, s);
	Require(s.page == GROUP_PAGE, "Page candidate proof requires Group synopsis");
	if (s.coverage != Coverage::SUPPORTED || !s.rows) {
		return false;
	}
	if (p.operation == PredicateOperator::IS_NULL) {
		return s.every_page_has_null;
	}
	if (!s.every_page_has_non_null) {
		return false;
	}
	if (p.operation == PredicateOperator::IS_NOT_NULL) {
		return true;
	}
	return s.max_page_minimum ? IntervalMayMatch(*s.max_page_minimum, *s.min_page_maximum, p) : NonNullMatch(s, p);
}
string Encode(const StorageColumn &column, const ColumnSynopsis &s, Allocator &allocator) {
	Validate(column, s);
	const auto count = (s.has_non_null ? 2u : 0u) + (s.max_page_minimum ? 2u : 0u);
	Vector values(column.type, MaxValue<idx_t>(count, 1));
	FlatVector::SetSize(values, count);
	if (s.has_non_null) {
		values.SetValue(0, *s.minimum);
		values.SetValue(1, *s.maximum);
	}
	if (s.max_page_minimum) {
		values.SetValue(2, *s.max_page_minimum);
		values.SetValue(3, *s.min_page_maximum);
	}
	auto plain = EncodeColumnPage(values, 0, count, allocator, MAX_ENCODED_BYTES, false);
	const auto page_bytes = 64 + plain.decoded_length;
	Require(page_bytes + 64 <= MAX_ENCODED_BYTES, "Synopsis encoding exceeds bound");
	string out(32 + page_bytes, '\0');
	auto *data = out.data();
	PutLE32(data, MAGIC);
	detail::StoreStorageUInt<detail::StorageByteOrder::LITTLE>(reinterpret_cast<data_ptr_t>(data + 4),
	                                                           COLUMN_PAGE_FORMAT_VERSION, 2);
	data[6] = char(s.coverage);
	data[7] = s.page == GROUP_PAGE ? 1 : 2;
	PutLE32(data + 8, s.group);
	PutLE32(data + 12, s.column);
	PutLE32(data + 16, s.page);
	PutLE32(data + 20, s.rows);
	PutLE32(data + 24, uint32_t(page_bytes));
	const auto presence = [](bool has_null, bool has_non_null) {
		return char((has_null ? 1u : 0u) | (has_non_null ? 2u : 0u));
	};
	data[28] = presence(s.has_null, s.has_non_null);
	const bool is_page = s.page != GROUP_PAGE && s.coverage == Coverage::SUPPORTED;
	data[29] = is_page ? data[28] : presence(s.every_page_has_null, s.every_page_has_non_null);
	data[30] = char(s.max_page_minimum.has_value());
	WriteOriginalColumnPage({data + 32, page_bytes}, s.group, s.column, s.page, plain);
	auto digest = Digest(out);
	out.append(reinterpret_cast<const char *>(digest.data()), digest.size());
	return out;
}
ColumnSynopsis Decode(const StorageColumn &column, std::string_view bytes, uint32_t group, uint32_t ordinal,
                      uint32_t page, uint32_t rows, Allocator &allocator, optional_ptr<DataChunk> scratch,
                      std::span<uint8_t> scratch_bytes, optional_ptr<VerifiedBasePages> verified) {
	Require(bytes.size() >= 128 && bytes.size() <= MAX_ENCODED_BYTES, "Invalid synopsis length");
	const auto *in = bytes.data();
	Require(GetLE32(in) == MAGIC &&
	            detail::LoadStorageUInt<detail::StorageByteOrder::LITTLE>(reinterpret_cast<const_data_ptr_t>(in + 4),
	                                                                      2) == COLUMN_PAGE_FORMAT_VERSION &&
	            in[7] == (page == GROUP_PAGE ? 1 : 2) && GetLE32(in + 8) == group && GetLE32(in + 12) == ordinal &&
	            GetLE32(in + 16) == page && GetLE32(in + 20) == rows && GetLE32(in + 24) == bytes.size() - 64 &&
	            !(uint8_t(in[28]) & ~3u) && !(uint8_t(in[29]) & ~3u) && !(uint8_t(in[30]) & ~1u) &&
	            (page == GROUP_PAGE || !in[30]) && !in[31],
	        "Invalid synopsis envelope identity");
	std::array<uint8_t, 32> expected;
	const auto payload = bytes.substr(0, bytes.size() - expected.size());
	memcpy(expected.data(), in + payload.size(), expected.size());
	Require(verified ? VerifyPayload(*verified, payload, expected) : Digest(payload) == expected,
	        "Invalid synopsis checksum");
	ColumnSynopsis s {group, ordinal, page, rows, Coverage(in[6]), bool(in[28] & 1), bool(in[28] & 2)};
	s.every_page_has_null = bool(in[29] & 1);
	s.every_page_has_non_null = bool(in[29] & 2);
	Require(page == GROUP_PAGE || s.coverage != Coverage::SUPPORTED || in[29] == in[28],
	        "Invalid synopsis Page presence");
	Require(!in[30] || s.has_non_null, "Page bounds require synopsis extrema");
	const auto count = (s.has_non_null ? 2u : 0u) + (in[30] ? 2u : 0u);
	auto encoded =
	    ReadOriginalColumnPage(bytes.substr(32, bytes.size() - 64), group, ordinal, page, count, MAX_ENCODED_BYTES);
	Require(encoded.physical_type == StoragePhysicalType(column.type), "Invalid synopsis endpoint physical type");
	if (!count) {
		// ReadOriginalColumnPage already checked the empty payload and any string offset.
		Validate(column, s);
		return s;
	}
	if (scratch && !column.type.HasAlias()) {
		// Original pages have checked lengths, offsets and booleans. All two or four endpoints must be present.
		Require(encoded.bytes[0] == 0, "Invalid synopsis endpoint NULL bitmap");
		const auto data = encoded.bytes.data() + 1;
		auto read = [&](idx_t index) {
			switch (column.type.id()) {
			case LogicalTypeId::BIGINT:
				return Value::BIGINT(std::bit_cast<int64_t>(GetLE64(data + index * 8)));
			case LogicalTypeId::DOUBLE:
				return Value::DOUBLE(std::bit_cast<double>(GetLE64(data + index * 8)));
			case LogicalTypeId::BOOLEAN:
				return Value::BOOLEAN(data[index] != 0);
			case LogicalTypeId::VARCHAR: {
				const auto start = GetLE32(data + index * 4);
				const auto end = GetLE32(data + (index + 1) * 4);
				return Value(string(data + (count + 1) * 4 + start, end - start));
			}
			default:
				throw InvalidInputException("Unknown synopsis endpoint type");
			}
		};
		s.minimum = read(0);
		s.maximum = read(1);
		if (in[30]) {
			s.max_page_minimum = read(2);
			s.min_page_maximum = read(3);
		}
		Validate(column, s);
		return s;
	}
	Vector values(column.type, nullptr);
	if (scratch) {
		DecodeColumnPageInto(encoded, allocator, *scratch, scratch_bytes, MAX_ENCODED_BYTES);
		values.ReferenceAndSetType(scratch->data[0]);
	} else {
		DecodeColumnPage(encoded, allocator, values, MAX_ENCODED_BYTES);
	}
	if (s.has_non_null) {
		s.minimum = values.GetValue(0);
		s.maximum = values.GetValue(1);
	}
	if (in[30]) {
		s.max_page_minimum = values.GetValue(2);
		s.min_page_maximum = values.GetValue(3);
	}
	Validate(column, s);
	return s;
}
} // namespace synopsis
} // namespace rocks_storage
} // namespace duckdb
