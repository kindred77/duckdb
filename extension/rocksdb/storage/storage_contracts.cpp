#include "duckdb/rocksdb/storage_contracts.hpp"
#include "duckdb/rocksdb/storage_encoding.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <stdexcept>

namespace duckdb {
namespace rocks_storage {
namespace {
constexpr uint64_t RESERVED_ID = UINT64_MAX;
constexpr size_t NAMESPACE_SIZE = 31;

void Require(bool valid, const char *message) {
	if (!valid)
		throw std::invalid_argument(message);
}
void Id(uint64_t value) {
	Require(value > 0 && value != RESERVED_ID, "invalid storage ID");
}
void Version(uint64_t value) {
	Require(value != RESERVED_ID, "reserved storage version");
}
// Only this fixed v1 codec owns byte order and key prefixes. It is not a
// second general serializer; ordered RocksDB keys cannot use native TLV fields.
void Put(std::string &output, uint64_t value, size_t width) {
	detail::AppendStorageUInt<detail::StorageByteOrder::BIG>(output, value, width);
}
void Header(std::string &output, std::string_view magic) {
	output.append(magic);
	Put(output, STORAGE_FORMAT_VERSION, 2);
}
using Reader = detail::StorageRecordReader<detail::StorageByteOrder::BIG>;

std::string StringKey(std::string_view input, bool materialize) {
	Require(input.size() >= 3 && input[0] == 2, "not a VARCHAR primary key");
	std::string result;
	if (materialize)
		result.reserve(input.size() - 3);
	for (size_t offset = 1; offset < input.size();) {
		auto byte = static_cast<unsigned char>(input[offset++]);
		if (!byte) {
			Require(offset < input.size(), "truncated primary key escape");
			auto escape = static_cast<unsigned char>(input[offset++]);
			if (!escape) {
				Require(offset == input.size(), "trailing primary key bytes");
				return result;
			}
			Require(escape == 255, "noncanonical primary key escape");
		}
		if (materialize)
			result.push_back(char(byte));
	}
	throw std::invalid_argument("unterminated primary key");
}
void PrimaryKey(std::string_view encoded) {
	Require(encoded.size() <= UINT32_MAX, "primary key exceeds v1 length");
	if (!encoded.empty() && encoded[0] == 1) {
		Require(encoded.size() == 9, "invalid BIGINT primary key length");
	} else {
		StringKey(encoded, false);
	}
}
uint8_t DomainScope(KeyDomain domain) {
	switch (domain) {
	case KeyDomain::CATALOG:
	case KeyDomain::COMMIT_RECEIPT:
		return 0;
	case KeyDomain::TABLE_METADATA:
		return 1;
	case KeyDomain::TABLET_METADATA:
	case KeyDomain::PRIMARY_KEY:
	case KeyDomain::DELTA:
	case KeyDomain::DELETE:
	case KeyDomain::MANIFEST:
	case KeyDomain::ROW_GROUP_INDEX:
		return 2;
	}
	throw std::invalid_argument("unknown storage key domain");
}
void NameSpace(const KeyNamespace &value) {
	Id(value.catalog_id);
	const auto scope = DomainScope(value.domain);
	if (scope > 0) {
		Id(value.table_id);
	} else {
		Require(!value.table_id, "catalog key has table coordinates");
	}
	if (scope > 1) {
		Id(value.tablet_id);
	} else {
		Require(!value.tablet_id, "key has unexpected tablet coordinates");
	}
}
void IdentityFields(const RowIdentity &value) {
	Id(value.catalog_id);
	Id(value.table_id);
	Id(value.incarnation.creation_transaction);
	Version(value.incarnation.creation_ordinal);
}
void Identity(const RowIdentity &value) {
	IdentityFields(value);
	PrimaryKey(value.encoded_primary_key);
}
void Location(const RowLocation &value) {
	Id(value.tablet_id);
	Id(value.row_group_id);
	Version(value.ordinal);
}
void Snapshot(const SnapshotDescriptor &value) {
	Id(value.catalog_id);
	Id(value.schema_version);
	Version(value.manifest_version);
	Version(value.commit_version);
}
std::string Successor(std::string value) {
	for (size_t i = value.size(); i > 0; --i) {
		auto byte = static_cast<unsigned char>(value[i - 1]);
		if (byte != 255) {
			value[i - 1] = char(byte + 1);
			value.resize(i);
			return value;
		}
	}
	throw std::invalid_argument("storage prefix has no finite successor");
}
void DeltaCoordinates(const KeyNamespace &value, RowGroupId row_group, uint32_t column, uint64_t range) {
	NameSpace(value);
	Require(value.domain == KeyDomain::DELTA || value.domain == KeyDomain::DELETE, "not a Delta namespace");
	Require(value.domain != KeyDomain::DELETE || column == 0, "delete record must address the system column");
	Require(column != UINT32_MAX, "reserved column ID");
	Id(row_group);
	Version(range);
}
void DeltaOrder(const DeltaKey &value) {
	Id(value.commit_version);
	Require(value.statement_ordinal != UINT32_MAX && value.piece_ordinal != UINT32_MAX, "reserved Delta ordinal");
}
std::string DeltaPrefix(const KeyNamespace &value, RowGroupId row_group, uint32_t column, uint64_t range) {
	DeltaCoordinates(value, row_group, column, range);
	auto result = EncodeNamespace(value);
	Put(result, row_group, 8);
	Put(result, column, 4);
	Put(result, range, 8);
	return result;
}
void Base(const BaseFileRef &value) {
	Id(value.catalog_id);
	Id(value.table_id);
	Id(value.object_id);
	Id(value.schema_version);
	Require(value.format_version == BASE_FORMAT_VERSION, "unknown Base file format");
	Require(value.file_size >= 112 && value.file_size <= uint64_t(INT64_MAX), "invalid Base file length");
	Require(value.relative_locator == BaseObjectLocator(value.object_id), "noncanonical Base object locator");
}
} // namespace

size_t EncodedPrimaryKeySize(int64_t) {
	return 9;
}
size_t EncodedPrimaryKeySize(std::string_view value) {
	const auto zeros = size_t(std::count(value.begin(), value.end(), '\0'));
	Require(zeros <= UINT32_MAX - 3 && value.size() <= UINT32_MAX - 3 - zeros, "primary key exceeds v1 length");
	return value.size() + zeros + 3;
}
std::string EncodePrimaryKey(int64_t value) {
	std::string result(1, char(1));
	Put(result, std::bit_cast<uint64_t>(value) ^ (uint64_t(1) << 63), 8);
	return result;
}
int64_t DecodeBigIntPrimaryKey(std::string_view encoded) {
	Require(encoded.size() == 9 && encoded[0] == 1, "not a BIGINT primary key");
	Reader input(encoded.substr(1));
	return std::bit_cast<int64_t>(input.Get(8) ^ (uint64_t(1) << 63));
}
std::string EncodePrimaryKey(std::string_view value) {
	const auto size = EncodedPrimaryKeySize(value);
	std::string result(1, char(2));
	result.reserve(size);
	for (char byte : value) {
		result.push_back(byte);
		if (!byte)
			result.push_back(char(255));
	}
	result.append(2, '\0');
	return result;
}
std::string DecodeStringPrimaryKey(std::string_view encoded) {
	return StringKey(encoded, true);
}
std::string EncodeRowIdentity(const RowIdentity &value) {
	Identity(value);
	std::string result;
	Header(result, "YRI1");
	Put(result, value.catalog_id, 8);
	Put(result, value.table_id, 8);
	Put(result, value.encoded_primary_key.size(), 4);
	result += value.encoded_primary_key;
	Put(result, value.incarnation.creation_transaction, 8);
	Put(result, value.incarnation.creation_ordinal, 8);
	return result;
}
RowIdentity DecodeRowIdentity(std::string_view encoded) {
	Reader input(encoded);
	input.ReadHeader("YRI1", STORAGE_FORMAT_VERSION);
	RowIdentity value;
	value.catalog_id = input.Get(8);
	value.table_id = input.Get(8);
	const auto length = input.Get(4);
	auto key = input.Take(size_t(length));
	value.incarnation = {input.Get(8), input.Get(8)};
	input.End();
	IdentityFields(value);
	PrimaryKey(key);
	value.encoded_primary_key = std::string(key);
	return value;
}
std::string EncodeRowLocation(const RowLocation &value) {
	Location(value);
	std::string result;
	Header(result, "YRL1");
	for (auto coordinate : {value.tablet_id, value.row_group_id, value.ordinal})
		Put(result, coordinate, 8);
	return result;
}
std::string EncodeRowTarget(const RowTarget &value) {
	Identity(value.identity);
	Location(value.location);
	Require(value.identity.encoded_primary_key.size() <= UINT32_MAX - 42, "row target exceeds v1 length");
	const auto identity = EncodeRowIdentity(value.identity);
	std::string result;
	result.reserve(ROW_TARGET_FIXED_BYTES + value.identity.encoded_primary_key.size());
	Header(result, "YHP1");
	Put(result, identity.size(), 4);
	result.append(identity);
	result.append(EncodeRowLocation(value.location));
	return result;
}
RowTarget DecodeRowTarget(std::string_view encoded) {
	Reader input(encoded);
	input.ReadHeader("YHP1", STORAGE_FORMAT_VERSION);
	const auto identity = input.Take(size_t(input.Get(4)));
	const auto location = input.Take(30);
	input.End();
	const auto decoded_location = DecodeRowLocation(location);
	return {DecodeRowIdentity(identity), decoded_location};
}
RowLocation DecodeRowLocation(std::string_view encoded) {
	Reader input(encoded);
	input.ReadHeader("YRL1", STORAGE_FORMAT_VERSION);
	RowLocation value {input.Get(8), input.Get(8), input.Get(8)};
	input.End();
	Location(value);
	return value;
}
std::string EncodeNamespace(const KeyNamespace &value) {
	NameSpace(value);
	std::string result;
	Header(result, "YRK1");
	Put(result, uint8_t(value.domain), 1);
	for (auto coordinate : {value.catalog_id, value.table_id, value.tablet_id})
		Put(result, coordinate, 8);
	return result;
}
KeyNamespace DecodeNamespace(std::string_view encoded) {
	Reader input(encoded);
	input.ReadHeader("YRK1", STORAGE_FORMAT_VERSION);
	KeyNamespace value {KeyDomain(input.Get(1)), input.Get(8), input.Get(8), input.Get(8)};
	input.End();
	NameSpace(value);
	return value;
}
KeyRange NamespaceRange(const KeyNamespace &value) {
	auto prefix = EncodeNamespace(value);
	return {prefix, Successor(prefix)};
}
KeyRange CatalogDomainRange(KeyDomain domain, CatalogId catalog) {
	const auto scope = DomainScope(domain);
	auto prefix = EncodeNamespace({domain, catalog, scope > 0 ? 1ULL : 0ULL, scope > 1 ? 1ULL : 0ULL});
	prefix.resize(NAMESPACE_SIZE - 16);
	return {prefix, Successor(prefix)};
}
KeyRange TableDomainRange(KeyDomain domain, CatalogId catalog, TableId table) {
	const auto scope = DomainScope(domain);
	Require(scope > 0, "storage domain has no table scope");
	auto prefix = EncodeNamespace({domain, catalog, table, scope > 1 ? 1ULL : 0ULL});
	prefix.resize(NAMESPACE_SIZE - 8);
	return {prefix, Successor(prefix)};
}
bool KeyBelongsToNamespace(std::string_view key, const KeyNamespace &value) {
	NameSpace(value);
	if (key.size() < NAMESPACE_SIZE)
		return false;
	try {
		return DecodeNamespace(key.substr(0, NAMESPACE_SIZE)) == value;
	} catch (const std::invalid_argument &) {
		return false;
	}
}
std::string EncodePrimaryIndexKey(const KeyNamespace &value, std::string_view encoded_primary_key) {
	Require(value.domain == KeyDomain::PRIMARY_KEY, "not a primary index namespace");
	PrimaryKey(encoded_primary_key);
	auto result = EncodeNamespace(value);
	result.append(encoded_primary_key);
	return result;
}
std::string EncodeDeltaKey(const DeltaKey &value) {
	DeltaOrder(value);
	auto result = DeltaPrefix(value.name_space, value.row_group_id, value.column_id, value.row_range);
	Put(result, value.commit_version, 8);
	Put(result, value.statement_ordinal, 4);
	Put(result, value.piece_ordinal, 4);
	return result;
}
void ValidateDeltaKey(const DeltaKey &value) {
	DeltaCoordinates(value.name_space, value.row_group_id, value.column_id, value.row_range);
	DeltaOrder(value);
}
DeltaKey DecodeDeltaKey(std::string_view encoded) {
	Reader input(encoded);
	DeltaKey value;
	value.name_space = DecodeNamespace(input.Take(NAMESPACE_SIZE));
	value.row_group_id = input.Get(8);
	value.column_id = uint32_t(input.Get(4));
	value.row_range = input.Get(8);
	value.commit_version = input.Get(8);
	value.statement_ordinal = uint32_t(input.Get(4));
	value.piece_ordinal = uint32_t(input.Get(4));
	input.End();
	// Use the same semantic validator for every producer and consumer.
	DeltaCoordinates(value.name_space, value.row_group_id, value.column_id, value.row_range);
	DeltaOrder(value);
	return value;
}
KeyRange DeltaRange(const KeyNamespace &value, RowGroupId row_group, uint32_t column, uint64_t row_range) {
	auto prefix = DeltaPrefix(value, row_group, column, row_range);
	return {prefix, Successor(prefix)};
}
std::string EncodeSnapshot(const SnapshotDescriptor &value) {
	Snapshot(value);
	std::string result;
	Header(result, "YRS1");
	for (auto coordinate : {value.catalog_id, value.schema_version, value.manifest_version, value.commit_version})
		Put(result, coordinate, 8);
	return result;
}
SnapshotDescriptor DecodeSnapshot(std::string_view encoded) {
	Reader input(encoded);
	input.ReadHeader("YRS1", STORAGE_FORMAT_VERSION);
	SnapshotDescriptor value {input.Get(8), input.Get(8), input.Get(8), input.Get(8)};
	input.End();
	Snapshot(value);
	return value;
}
std::string BaseObjectLocator(ObjectId object_id) {
	Id(object_id);
	constexpr char HEX[] = "0123456789abcdef";
	std::string result = "base/0000000000000000.yhb";
	for (size_t i = 0; i < 16; ++i)
		result[5 + i] = HEX[(object_id >> ((15 - i) * 4)) & 15];
	return result;
}
std::string EncodeBaseFileRef(const BaseFileRef &value) {
	Base(value);
	std::string result;
	Header(result, "YRF1");
	for (auto coordinate : {value.catalog_id, value.table_id, value.object_id, value.schema_version})
		Put(result, coordinate, 8);
	Put(result, value.format_version, 2);
	Put(result, value.file_size, 8);
	Put(result, 1, 1); // SHA256; digest is the footer root, not a forced full-file read.
	for (auto byte : value.footer_sha256)
		result.push_back(char(byte));
	Put(result, value.relative_locator.size(), 4);
	result += value.relative_locator;
	return result;
}
BaseFileRef DecodeBaseFileRef(std::string_view encoded) {
	Reader input(encoded);
	input.ReadHeader("YRF1", STORAGE_FORMAT_VERSION);
	BaseFileRef value;
	value.catalog_id = input.Get(8);
	value.table_id = input.Get(8);
	value.object_id = input.Get(8);
	value.schema_version = input.Get(8);
	value.format_version = uint16_t(input.Get(2));
	value.file_size = input.Get(8);
	Require(input.Get(1) == 1, "unknown Base checksum algorithm");
	auto digest = input.Take(32);
	std::copy(digest.begin(), digest.end(), value.footer_sha256.begin());
	auto length = input.Get(4);
	Require(length == 25, "invalid Base locator length");
	value.relative_locator = std::string(input.Take(size_t(length)));
	input.End();
	Base(value);
	return value;
}
void ValidateCommitOutcome(const CommitOutcome &value) {
	Id(value.transaction_id);
	switch (value.state) {
	case CommitState::COMMITTED:
		Id(value.commit_version);
		return;
	case CommitState::REJECTED:
	case CommitState::UNKNOWN:
		Require(value.commit_version == 0, "unconfirmed commit cannot claim a commit version");
		return;
	}
	throw std::invalid_argument("unknown commit outcome");
}
uint64_t NextVersion(uint64_t value) {
	Require(value < UINT64_MAX - 1, "storage version exhausted");
	return value + 1;
}
uint32_t NextOrdinal(uint32_t value) {
	Require(value < UINT32_MAX - 1, "storage ordinal exhausted");
	return value + 1;
}

} // namespace rocks_storage
} // namespace duckdb
