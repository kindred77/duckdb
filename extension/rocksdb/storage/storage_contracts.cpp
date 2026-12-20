#include "duckdb/rocksdb/storage_contracts.hpp"
#include "duckdb/rocksdb/storage_encoding.hpp"
#include "duckdb/rocksdb/row_target_codec.hpp"

#include <bit>
#include <limits>
#include <stdexcept>
#include <cstring>

namespace duckdb {
namespace rocks_storage {
namespace {
constexpr uint64_t RESERVED_ID = UINT64_MAX;
constexpr size_t NAMESPACE_SIZE = STORAGE_NAMESPACE_BYTES;
constexpr uint32_t ROW_IDENTITY_FIXED_BYTES = 26;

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
class TargetBuffer {
public:
	explicit TargetBuffer(std::span<char> destination) : remaining(destination) {
	}
	void Append(std::string_view bytes) {
		auto destination = Take(bytes.size());
		if (!bytes.empty()) {
			memcpy(destination.data(), bytes.data(), bytes.size());
		}
	}
	void Put(uint64_t value, size_t width) {
		auto destination = Take(width);
		detail::StoreStorageUInt<detail::StorageByteOrder::BIG>(reinterpret_cast<uint8_t *>(destination.data()), value,
		                                                        width);
	}
	void End() const {
		Require(remaining.empty(), "incomplete row target buffer encoding");
	}

private:
	std::span<char> Take(size_t bytes) {
		Require(bytes <= remaining.size(), "row target exceeds destination buffer");
		auto data = remaining.first(bytes);
		remaining = remaining.subspan(bytes);
		return data;
	}
	std::span<char> remaining;
};

void Put(TargetBuffer &output, uint64_t value, size_t width) {
	output.Put(value, width);
}
void Append(std::string &output, std::string_view bytes) {
	output.append(bytes);
}
void Append(TargetBuffer &output, std::string_view bytes) {
	output.Append(bytes);
}
template <class OUTPUT>
void Header(OUTPUT &output, std::string_view magic) {
	Append(output, magic);
	Put(output, STORAGE_FORMAT_VERSION, 2);
}
using Reader = detail::StorageRecordReader<detail::StorageByteOrder::BIG>;

void PrimaryKey(std::string_view encoded) {
	Require(encoded.size() <= 1024, "column-page primary key exceeds 1024 bytes");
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
	case KeyDomain::PENDING_BASE:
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
}
void Identity(const RowIdentity &value) {
	IdentityFields(value);
	PrimaryKey(value.encoded_primary_key);
}
template <class OUTPUT>
void AppendRowIdentity(OUTPUT &output, CatalogId catalog, TableId table, std::string_view key) {
	Header(output, "YRI1");
	Put(output, catalog, 8);
	Put(output, table, 8);
	Put(output, key.size(), 4);
	Append(output, key);
}
template <class OUTPUT>
void AppendRowIdentity(OUTPUT &output, const RowIdentity &value) {
	AppendRowIdentity(output, value.catalog_id, value.table_id, value.encoded_primary_key);
}
template <class OUTPUT>
void AppendRowLocation(OUTPUT &output, const RowLocation &value) {
	Header(output, "YRL1");
	for (auto coordinate : {value.tablet_id, value.row_group_id, value.ordinal}) {
		Put(output, coordinate, 8);
	}
}
size_t RowTargetSize(CatalogId catalog, TableId table, std::string_view key, const RowLocation &location) {
	Id(catalog);
	Id(table);
	PrimaryKey(key);
	ValidateRowLocation(location);
	Require(key.size() <= UINT32_MAX - ROW_IDENTITY_FIXED_BYTES, "row target exceeds v1 length");
	return ROW_TARGET_FIXED_BYTES + key.size();
}
template <class OUTPUT>
void AppendRowTarget(OUTPUT &output, CatalogId catalog, TableId table, std::string_view key,
                     const RowLocation &location) {
	Header(output, "YHP1");
	Put(output, ROW_IDENTITY_FIXED_BYTES + key.size(), 4);
	AppendRowIdentity(output, catalog, table, key);
	AppendRowLocation(output, location);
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
std::string NamespacePrefix(const KeyNamespace &value, size_t suffix_size) {
	std::string result;
	result.reserve(NAMESPACE_SIZE + suffix_size);
	Header(result, "YRK1");
	Put(result, uint8_t(value.domain), 1);
	for (auto coordinate : {value.catalog_id, value.table_id, value.tablet_id}) {
		Put(result, coordinate, 8);
	}
	return result;
}
void DeltaCoordinates(const KeyNamespace &value, RowGroupId row_group, uint32_t column, uint64_t range,
                      bool has_primary_key) {
	NameSpace(value);
	Require(value.domain == KeyDomain::DELTA, "not a Delta namespace");
	Require((column || !has_primary_key) && column != UINT32_MAX, "Invalid Delta user column ordinal");
	Require(row_group > 0 && row_group < UINT32_MAX && range <= UINT32_MAX,
	        "Original Delta coordinate exceeds uint32 domain");
}
std::string DeltaPrefix(const KeyNamespace &value, RowGroupId row_group, uint32_t column, uint64_t range,
                        bool has_primary_key) {
	DeltaCoordinates(value, row_group, column, range, has_primary_key);
	auto result = NamespacePrefix(value, 12);
	Put(result, row_group, 4);
	Put(result, column, 4);
	Put(result, range, 4);
	return result;
}
} // namespace

void ValidateRowLocation(const RowLocation &value) {
	Id(value.tablet_id);
	Id(value.row_group_id);
	Version(value.ordinal);
}

void ValidateBaseFileRef(const BaseFileRef &value) {
	Id(value.catalog_id);
	Id(value.table_id);
	Id(value.object_id);
	Id(value.schema_version);
	Require(value.format_version == BASE_FORMAT_VERSION, "unknown Base file format");
	Require(value.file_size >= 112 && value.file_size <= uint64_t(INT64_MAX), "invalid Base file length");
	Require(value.relative_locator == BaseObjectLocator(value.object_id), "noncanonical Base object locator");
}

size_t EncodedPrimaryKeySize(int64_t) {
	return 8;
}
size_t EncodedPrimaryKeySize(std::string_view value) {
	PrimaryKey(value);
	return value.size();
}
std::string EncodePrimaryKey(int64_t value) {
	std::string result;
	Put(result, std::bit_cast<uint64_t>(value) ^ (uint64_t(1) << 63), 8);
	return result;
}
int64_t DecodeBigIntPrimaryKey(std::string_view encoded) {
	Require(encoded.size() == 8, "not a BIGINT primary key");
	Reader input(encoded);
	return std::bit_cast<int64_t>(input.Get(8) ^ (uint64_t(1) << 63));
}
std::string EncodePrimaryKey(std::string_view value) {
	PrimaryKey(value);
	return std::string(value);
}
std::string DecodeStringPrimaryKey(std::string_view encoded) {
	PrimaryKey(encoded);
	return std::string(encoded);
}
std::string EncodeRowIdentity(const RowIdentity &value) {
	Identity(value);
	std::string result;
	AppendRowIdentity(result, value);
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
	input.End();
	IdentityFields(value);
	PrimaryKey(key);
	value.encoded_primary_key = std::string(key);
	return value;
}
std::string EncodeRowLocation(const RowLocation &value) {
	ValidateRowLocation(value);
	std::string result;
	AppendRowLocation(result, value);
	return result;
}
std::string EncodeRowTarget(const RowTarget &value) {
	const auto &identity = value.identity;
	if (!value.position_proof.empty()) {
		std::string result(POSITION_TARGET_BYTES, '\0');
		EncodeRowTargetInto(value, result);
		return result;
	}
	const auto size =
	    RowTargetSize(identity.catalog_id, identity.table_id, identity.encoded_primary_key, value.location);
	std::string result;
	result.reserve(size);
	AppendRowTarget(result, identity.catalog_id, identity.table_id, identity.encoded_primary_key, value.location);
	return result;
}
void EncodeRowTargetInto(CatalogId catalog, TableId table, std::string_view key, const RowLocation &location,
                         std::span<char> destination) {
	const auto size = RowTargetSize(catalog, table, key, location);
	Require(destination.size() >= size, "row target exceeds destination buffer");
	TargetBuffer output(destination.first(size));
	AppendRowTarget(output, catalog, table, key, location);
	output.End();
}
void EncodeRowTargetInto(const RowTarget &target, std::span<char> destination) {
	if (!target.position_proof.empty()) {
		Id(target.identity.catalog_id);
		Id(target.identity.table_id);
		ValidateRowLocation(target.location);
		Require(target.identity.encoded_primary_key.empty() && target.position_proof.size() == POSITION_PROOF_BYTES,
		        "invalid position proof");
		Require(destination.size() >= POSITION_TARGET_BYTES, "position exceeds destination buffer");
		TargetBuffer output(destination.first(POSITION_TARGET_BYTES));
		Header(output, "YPS1");
		output.Put(target.identity.catalog_id, 8);
		output.Put(target.identity.table_id, 8);
		AppendRowLocation(output, target.location);
		output.Append(target.position_proof);
		output.End();
		return;
	}
	EncodeRowTargetInto(target.identity.catalog_id, target.identity.table_id, target.identity.encoded_primary_key,
	                    target.location, destination);
}
RowTarget DecodeRowTarget(std::string_view encoded) {
	Reader input(encoded);
	if (encoded.starts_with("YPS1")) {
		input.ReadHeader("YPS1", STORAGE_FORMAT_VERSION);
		const auto catalog = input.Get(8);
		const auto table = input.Get(8);
		Id(catalog);
		Id(table);
		const auto location = DecodeRowLocation(input.Take(30));
		const auto proof = input.Take(POSITION_PROOF_BYTES);
		input.End();
		return {{catalog, table, {}}, location, std::string(proof)};
	}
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
	ValidateRowLocation(value);
	return value;
}
std::string EncodeNamespace(const KeyNamespace &value) {
	NameSpace(value);
	return NamespacePrefix(value, 0);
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
	NameSpace(value);
	auto result = NamespacePrefix(value, encoded_primary_key.size());
	result.append(encoded_primary_key);
	return result;
}
std::string EncodeDeltaKey(const DeltaKey &value) {
	return DeltaPrefix(value.name_space, value.row_group_id, value.column_id, value.row_range, value.has_primary_key);
}
void ValidateDeltaKey(const DeltaKey &value) {
	DeltaCoordinates(value.name_space, value.row_group_id, value.column_id, value.row_range, value.has_primary_key);
}
DeltaKey DecodeDeltaKey(std::string_view encoded) {
	return DecodeTableDeltaKey(encoded, true);
}
DeltaKey DecodeTableDeltaKey(std::string_view encoded, bool has_primary_key) {
	Reader input(encoded);
	DeltaKey value;
	value.has_primary_key = has_primary_key;
	value.name_space = DecodeNamespace(input.Take(NAMESPACE_SIZE));
	value.row_group_id = input.Get(4);
	value.column_id = uint32_t(input.Get(4));
	value.row_range = input.Get(4);
	input.End();
	ValidateDeltaKey(value);
	return value;
}
KeyRange DeltaRange(const KeyNamespace &value, RowGroupId row_group, uint32_t column, uint64_t row_range) {
	auto prefix = DeltaPrefix(value, row_group, column, row_range, true);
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
	ValidateBaseFileRef(value);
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
	ValidateBaseFileRef(value);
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
