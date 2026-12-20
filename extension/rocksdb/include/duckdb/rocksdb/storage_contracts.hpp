#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace duckdb {
namespace rocks_storage {

using CatalogId = uint64_t;
using TableId = uint64_t;
using TabletId = uint64_t;
using RowGroupId = uint64_t;
using ObjectId = uint64_t;
using SchemaVersion = uint64_t;
using ManifestVersion = uint64_t;
using CommitVersion = uint64_t;

constexpr uint16_t STORAGE_FORMAT_VERSION = 5;
constexpr uint16_t BASE_FORMAT_VERSION = 2;
constexpr uint32_t STORAGE_NAMESPACE_BYTES = 31;

enum class KeyDomain : uint8_t {
	CATALOG = 1,
	TABLE_METADATA = 2,
	TABLET_METADATA = 3,
	PRIMARY_KEY = 4,
	DELTA = 5,
	DELETE = 6,
	COMMIT_RECEIPT = 7,
	MANIFEST = 8,
	ROW_GROUP_INDEX = 9,
	PENDING_BASE = 10
};

struct KeyNamespace {
	KeyDomain domain;
	CatalogId catalog_id;
	TableId table_id;
	TabletId tablet_id;
	bool operator==(const KeyNamespace &) const = default;
};

struct KeyRange {
	std::string lower;
	std::string upper;
};

struct RowIdentity {
	CatalogId catalog_id;
	TableId table_id;
	std::string encoded_primary_key;
	bool operator==(const RowIdentity &) const = default;
};

// Published group IDs and ordinals are never rebound to another row.
struct RowLocation {
	TabletId tablet_id;
	RowGroupId row_group_id;
	uint64_t ordinal;
	bool operator==(const RowLocation &) const = default;
};

struct RowTarget {
	RowIdentity identity;
	RowLocation location;
	std::string position_proof {};
	uint64_t PayloadBytes() const {
		return identity.encoded_primary_key.size() + position_proof.size();
	}
	bool operator==(const RowTarget &) const = default;
};

constexpr uint32_t POSITION_PROOF_BYTES = 32;
constexpr uint32_t POSITION_TARGET_BYTES = 6 + 16 + 30 + POSITION_PROOF_BYTES;
constexpr uint32_t ROW_TARGET_FIXED_BYTES = 6 + 4 + 26 + 30;

struct DeltaKey {
	KeyNamespace name_space;
	RowGroupId row_group_id;
	uint32_t column_id;
	uint64_t row_range;
	//! Validation context from the schema, not an additional persisted key component.
	bool has_primary_key = true;
	bool operator==(const DeltaKey &) const = default;
};

struct SnapshotDescriptor {
	CatalogId catalog_id;
	SchemaVersion schema_version;
	ManifestVersion manifest_version;
	CommitVersion commit_version;
	bool operator==(const SnapshotDescriptor &) const = default;
};

struct BaseFileRef {
	CatalogId catalog_id;
	TableId table_id;
	ObjectId object_id;
	SchemaVersion schema_version;
	uint16_t format_version = BASE_FORMAT_VERSION;
	uint64_t file_size = 0;
	std::array<uint8_t, 32> footer_sha256 {};
	std::string relative_locator;
	bool operator==(const BaseFileRef &) const = default;
};

enum class CommitState : uint8_t { COMMITTED = 1, REJECTED = 2, UNKNOWN = 3 };

struct CommitOutcome {
	CommitState state;
	uint64_t transaction_id;
	CommitVersion commit_version;
};

constexpr uint32_t MAX_OPERATION_ID_BYTES = 256;

struct OperationRequest {
	std::string operation_id;
	// Digest of the complete logical request, computed before transaction execution.
	std::array<uint8_t, 32> request_digest {};
};

struct OperationReceipt {
	std::array<uint8_t, 32> request_digest {};
	CommitOutcome outcome;
	bool sync_requested;
};

// These codecs accept only current canonical encodings. Invalid input throws std::invalid_argument.
std::string EncodePrimaryKey(int64_t value);
std::string EncodePrimaryKey(std::string_view value);
size_t EncodedPrimaryKeySize(int64_t value);
size_t EncodedPrimaryKeySize(std::string_view value);
int64_t DecodeBigIntPrimaryKey(std::string_view encoded);
std::string DecodeStringPrimaryKey(std::string_view encoded);
std::string EncodeRowIdentity(const RowIdentity &value);
RowIdentity DecodeRowIdentity(std::string_view encoded);
std::string EncodeRowTarget(const RowTarget &value);
RowTarget DecodeRowTarget(std::string_view encoded);
void ValidateRowLocation(const RowLocation &value);
std::string EncodeRowLocation(const RowLocation &value);
RowLocation DecodeRowLocation(std::string_view encoded);
std::string EncodeNamespace(const KeyNamespace &value);
KeyNamespace DecodeNamespace(std::string_view encoded);
KeyRange NamespaceRange(const KeyNamespace &value);
KeyRange CatalogDomainRange(KeyDomain domain, CatalogId catalog);
KeyRange TableDomainRange(KeyDomain domain, CatalogId catalog, TableId table);
bool KeyBelongsToNamespace(std::string_view key, const KeyNamespace &value);
std::string EncodePrimaryIndexKey(const KeyNamespace &value, std::string_view encoded_primary_key);
std::string EncodeDeltaKey(const DeltaKey &value);
void ValidateDeltaKey(const DeltaKey &value);
DeltaKey DecodeDeltaKey(std::string_view encoded);
DeltaKey DecodeTableDeltaKey(std::string_view encoded, bool has_primary_key);
KeyRange DeltaRange(const KeyNamespace &value, RowGroupId row_group, uint32_t column, uint64_t row_range);
std::string EncodeSnapshot(const SnapshotDescriptor &value);
SnapshotDescriptor DecodeSnapshot(std::string_view encoded);
std::string BaseObjectLocator(ObjectId object_id);
void ValidateBaseFileRef(const BaseFileRef &value);
std::string EncodeBaseFileRef(const BaseFileRef &value);
BaseFileRef DecodeBaseFileRef(std::string_view encoded);
void ValidateCommitOutcome(const CommitOutcome &value);
uint64_t NextVersion(uint64_t value);
uint32_t NextOrdinal(uint32_t value);

} // namespace rocks_storage
} // namespace duckdb
