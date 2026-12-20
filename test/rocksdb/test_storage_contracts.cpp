#include "catch.hpp"
#include "duckdb/rocksdb/storage_contracts.hpp"
#include "duckdb/rocksdb/row_target_codec.hpp"

#include <limits>
#include <stdexcept>
#include <vector>

using namespace duckdb::rocks_storage;

TEST_CASE("Row target buffer encoding preserves canonical bytes and rejects before writing",
          "[rocks_contracts][rocks_row_target_buffer]") {
	const std::vector<std::string> keys {std::string(), EncodePrimaryKey(int64_t(-42)), std::string(1024, 'x'),
	                                     std::string("中") + std::string(1, '\0') + "tail"};
	for (const auto &key : keys) {
		for (uint64_t ordinal : {uint64_t(0), UINT64_MAX - 1}) {
			RowTarget target {{1, UINT64_MAX - 1, key}, {3, 4, ordinal}};
			const auto expected = EncodeRowTarget(target);
			std::string output(expected.size() + 8, '\x7f');
			EncodeRowTargetInto(target, std::span<char>(output.data() + 3, expected.size()));
			REQUIRE(output.substr(3, expected.size()) == expected);
			REQUIRE(DecodeRowTarget(std::string_view(output).substr(3, expected.size())) == target);
			REQUIRE(output.substr(0, 3) == std::string(3, '\x7f'));
			REQUIRE(output.substr(3 + expected.size()) == std::string(5, '\x7f'));
			std::string short_output(expected.size() - 1, '\x7f');
			const auto before = short_output;
			REQUIRE_THROWS_AS(EncodeRowTargetInto(target, std::span<char>(short_output.data(), short_output.size())),
			                  std::invalid_argument);
			REQUIRE(short_output == before);
			EncodeRowTargetInto(target.identity.catalog_id, target.identity.table_id,
			                    target.identity.encoded_primary_key, target.location,
			                    std::span<char>(output.data() + 3, expected.size()));
			REQUIRE(output.substr(3, expected.size()) == expected);
		}
	}
	for (uint64_t bad : {uint64_t(0), UINT64_MAX}) {
		const RowTarget invalid[] = {{{bad, 2, "key"}, {3, 4, 5}},
		                             {{1, bad, "key"}, {3, 4, 5}},
		                             {{1, 2, "key"}, {bad, 4, 5}},
		                             {{1, 2, "key"}, {3, bad, 5}}};
		for (const auto &target : invalid) {
			std::string output(2048, '\x7f');
			const auto before = output;
			REQUIRE_THROWS_AS(EncodeRowTargetInto(target, std::span<char>(output.data(), output.size())),
			                  std::invalid_argument);
			REQUIRE(output == before);
		}
	}
	for (const auto &target :
	     {RowTarget {{1, 2, "key"}, {3, 4, UINT64_MAX}}, RowTarget {{1, 2, std::string(1025, 'x')}, {3, 4, 5}}}) {
		std::string output(2048, '\x7f');
		const auto before = output;
		REQUIRE_THROWS_AS(EncodeRowTargetInto(target, std::span<char>(output.data(), output.size())),
		                  std::invalid_argument);
		REQUIRE(output == before);
	}
}

TEST_CASE("Positional row targets are distinct from empty primary keys", "[rocks_contracts]") {
	RowTarget target {{1, 2, {}}, {3, 4, 5}, std::string(POSITION_PROOF_BYTES, 'x')};
	const auto encoded = EncodeRowTarget(target);
	REQUIRE(DecodeRowTarget(encoded) == target);
	for (uint32_t i = 0; i < encoded.size(); ++i) {
		REQUIRE_THROWS(DecodeRowTarget(std::string_view(encoded).substr(0, i)));
	}
	REQUIRE_THROWS(DecodeRowTarget(encoded + 'x'));
	target.identity.encoded_primary_key = "x";
	REQUIRE_THROWS(EncodeRowTarget(target));
	target.identity.encoded_primary_key.clear();
	target.position_proof.clear();
	REQUIRE(DecodeRowTarget(EncodeRowTarget(target)) == target);
	REQUIRE(EncodeRowTarget(target) != encoded);
}

TEST_CASE("Original Delta keys reject the physical primary column", "[rocks_original_primary_schema]") {
	const DeltaKey key {{KeyDomain::DELTA, 1, 2, 3}, 1, 0, 0};
	REQUIRE_THROWS(EncodeDeltaKey(key));
	auto positional = key;
	positional.has_primary_key = false;
	const auto encoded = EncodeDeltaKey(positional);
	REQUIRE(DecodeTableDeltaKey(encoded, false) == positional);
	REQUIRE_THROWS(DecodeDeltaKey(encoded));
}

TEST_CASE("Primary keys retain the original untagged bytes and 1024 byte string limit",
          "[rocks_original_primary_key]") {
	SECTION("index namespace and binary suffix") {
		const KeyNamespace pk {KeyDomain::PRIMARY_KEY, 1, 2, 3};
		for (const auto &key : {std::string(), EncodePrimaryKey(int64_t(-1)), std::string(1024, '\0')}) {
			REQUIRE(EncodePrimaryIndexKey(pk, key) == EncodeNamespace(pk) + key);
		}
		REQUIRE_THROWS(EncodePrimaryIndexKey(pk, std::string(1025, 'x')));
		REQUIRE_THROWS(EncodePrimaryIndexKey({KeyDomain::PRIMARY_KEY, 1, 2, 0}, "key"));
	}
	SECTION("integer golden") {
		REQUIRE(bool(EncodePrimaryKey(int64_t(0)) == std::string("\x80\0\0\0\0\0\0\0", 8)));
		REQUIRE(EncodedPrimaryKeySize(int64_t(0)) == 8);
	}
	SECTION("binary strings") {
		const std::string binary("\1\2\0\xff\0", 5);
		REQUIRE(bool(EncodePrimaryKey(binary) == binary));
		REQUIRE(EncodedPrimaryKeySize(binary) == binary.size());
		REQUIRE(EncodePrimaryKey("").empty());
	}
	SECTION("limit") {
		const std::string key(1024, '\0');
		REQUIRE(EncodePrimaryKey(key) == key);
	}
	SECTION("oversized") {
		const std::string key(1025, 'x');
		REQUIRE_THROWS(EncodedPrimaryKeySize(key));
		REQUIRE_THROWS(EncodePrimaryKey(key));
	}
}

TEST_CASE("Table key ranges cover all tablets without crossing table or catalog boundaries", "[rocks_contracts]") {
	for (auto kind : {KeyDomain::TABLE_METADATA, KeyDomain::PRIMARY_KEY, KeyDomain::DELTA, KeyDomain::MANIFEST}) {
		const auto range = TableDomainRange(kind, 1, 7);
		for (auto candidate : std::array<TabletId, 3> {1, 256, UINT64_MAX - 1}) {
			const auto tablet = kind == KeyDomain::TABLE_METADATA ? TabletId(0) : candidate;
			const auto own = EncodeNamespace({kind, 1, 7, tablet});
			REQUIRE(range.lower <= own);
			REQUIRE(own < range.upper);
			for (const auto &other : {EncodeNamespace({kind, 1, 6, tablet}), EncodeNamespace({kind, 1, 8, tablet}),
			                          EncodeNamespace({kind, 2, 7, tablet})}) {
				REQUIRE_FALSE((range.lower <= other && other < range.upper));
			}
		}
	}
	REQUIRE_THROWS(TableDomainRange(KeyDomain::CATALOG, 1, 7));
	REQUIRE_THROWS(TableDomainRange(KeyDomain::DELTA, 1, 0));
}

TEST_CASE("Rocks primary keys preserve numeric and binary order", "[rocks_contracts]") {
	std::vector<int64_t> integers {INT64_MIN, -1, 0, 1, INT64_MAX};
	for (size_t i = 0; i < integers.size(); ++i) {
		auto key = EncodePrimaryKey(integers[i]);
		REQUIRE(DecodeBigIntPrimaryKey(key) == integers[i]);
		if (i)
			REQUIRE(EncodePrimaryKey(integers[i - 1]) < key);
	}
	std::vector<std::string> strings {"",   std::string("\0", 1),  std::string("\0x", 2), "a", std::string("a\0", 2),
	                                  "aa", std::string("\xff", 1)};
	for (size_t i = 0; i < strings.size(); ++i) {
		auto key = EncodePrimaryKey(strings[i]);
		REQUIRE(DecodeStringPrimaryKey(key) == strings[i]);
		if (i)
			REQUIRE(EncodePrimaryKey(strings[i - 1]) < key);
	}
	REQUIRE(DecodeStringPrimaryKey(EncodePrimaryKey(int64_t(1))) == EncodePrimaryKey(int64_t(1)));
	REQUIRE_THROWS_AS(DecodeBigIntPrimaryKey(EncodePrimaryKey("a")), std::invalid_argument);
}

TEST_CASE("Rocks row handles preserve namespaces and stable locations", "[rocks_contracts]") {
	RowIdentity row {1, 2, EncodePrimaryKey(int64_t(42))};
	REQUIRE(DecodeRowIdentity(EncodeRowIdentity(row)) == row);
	RowLocation first {1, 3, 0}, moved {2, 5, 100};
	ValidateRowLocation(first);
	for (const auto &bad : {RowLocation {0, 3, 0}, RowLocation {1, UINT64_MAX, 0}, RowLocation {1, 3, UINT64_MAX}}) {
		REQUIRE_THROWS_AS(ValidateRowLocation(bad), std::invalid_argument);
		REQUIRE_THROWS_AS(EncodeRowLocation(bad), std::invalid_argument);
	}
	REQUIRE(DecodeRowLocation(EncodeRowLocation(first)) == first);
	REQUIRE(DecodeRowLocation(EncodeRowLocation(moved)) == moved);
	REQUIRE(EncodeRowLocation(first) != EncodeRowLocation(moved));
	REQUIRE(DecodeRowIdentity(EncodeRowIdentity(row)) == row);
}

TEST_CASE("Rocks row targets preserve identity and location in one bounded versioned handle",
          "[rocks_contracts][rocks_row_target]") {
	const RowTarget integer_target {{1, 2, EncodePrimaryKey(int64_t(42))}, {3, 4, 6}};
	const std::string integer_golden("YHP1\0\5"
	                                 "\0\0\0\x22"
	                                 "YRI1\0\5"
	                                 "\0\0\0\0\0\0\0\1"
	                                 "\0\0\0\0\0\0\0\2"
	                                 "\0\0\0\10"
	                                 "\x80\0\0\0\0\0\0\x2a"
	                                 "YRL1\0\5"
	                                 "\0\0\0\0\0\0\0\3"
	                                 "\0\0\0\0\0\0\0\4"
	                                 "\0\0\0\0\0\0\0\6",
	                                 ROW_TARGET_FIXED_BYTES + 8);
	REQUIRE(EncodeRowTarget(integer_target) == integer_golden);
	REQUIRE(DecodeRowTarget(integer_golden) == integer_target);
	RowTarget target {{1, 2, EncodePrimaryKey(std::string("a\0b", 3))}, {3, 4, 6}};
	const auto encoded = EncodeRowTarget(target);
	REQUIRE(encoded.substr(0, 6) == std::string("YHP1\0\5", 6));
	REQUIRE(encoded.size() == ROW_TARGET_FIXED_BYTES + target.identity.encoded_primary_key.size());
	REQUIRE(DecodeRowTarget(encoded) == target);
	auto relocated = target;
	relocated.location = {7, 8, 10};
	REQUIRE(EncodeRowTarget(relocated) != encoded);
	REQUIRE(DecodeRowTarget(EncodeRowTarget(relocated)).identity == target.identity);
	for (size_t size = 0; size < encoded.size(); ++size) {
		REQUIRE_THROWS_AS(DecodeRowTarget(std::string_view(encoded).substr(0, size)), std::invalid_argument);
	}
	REQUIRE_THROWS_AS(DecodeRowTarget(encoded + "tail"), std::invalid_argument);
	auto unknown = encoded;
	unknown[5] = 6;
	REQUIRE_THROWS_AS(DecodeRowTarget(unknown), std::invalid_argument);
	auto oversized = encoded;
	for (size_t offset = 6; offset < 10; ++offset) {
		oversized[offset] = char(0xff);
	}
	REQUIRE_THROWS_AS(DecodeRowTarget(oversized), std::invalid_argument);
	target.location.row_group_id = 0;
	REQUIRE_THROWS_AS(EncodeRowTarget(target), std::invalid_argument);
}

TEST_CASE("Rocks namespace ranges isolate catalogs tables tablets and record domains", "[rocks_contracts]") {
	KeyNamespace name {KeyDomain::PRIMARY_KEY, 1, 2, 3};
	auto range = NamespaceRange(name);
	auto key = EncodePrimaryIndexKey(name, EncodePrimaryKey(std::string("\xff\0", 2)));
	REQUIRE(key >= range.lower);
	REQUIRE(key < range.upper);
	REQUIRE(KeyBelongsToNamespace(key, name));
	REQUIRE(DecodeNamespace(EncodeNamespace(name)) == name);
	for (auto other : {KeyNamespace {name.domain, 2, 2, 3}, KeyNamespace {name.domain, 1, 3, 3},
	                   KeyNamespace {name.domain, 1, 2, 4}, KeyNamespace {KeyDomain::DELTA, 1, 2, 3}}) {
		auto foreign = EncodeNamespace(other) + "tail";
		REQUIRE_FALSE(KeyBelongsToNamespace(foreign, name));
		REQUIRE_FALSE((foreign >= range.lower && foreign < range.upper));
	}
	REQUIRE_THROWS_AS(EncodeNamespace({KeyDomain::DELTA, 1, 0, 1}), std::invalid_argument);
	REQUIRE_THROWS_AS(EncodeNamespace({KeyDomain::CATALOG, 1, 1, 0}), std::invalid_argument);
	REQUIRE_THROWS_AS(EncodePrimaryIndexKey({KeyDomain::DELTA, 1, 2, 3}, EncodePrimaryKey(int64_t(1))),
	                  std::invalid_argument);
	KeyNamespace catalog {KeyDomain::CATALOG, 1, 0, 0};
	REQUIRE(DecodeNamespace(EncodeNamespace(catalog)) == catalog);
}

TEST_CASE("Original Delta keys contain only bounded group column and chunk coordinates", "[rocks_contracts]") {
	DeltaKey key {{KeyDomain::DELTA, 1, 2, 3}, 4, 5, 0};
	const auto encoded = EncodeDeltaKey(key);
	REQUIRE(encoded.size() == STORAGE_NAMESPACE_BYTES + 12);
	REQUIRE(encoded.substr(STORAGE_NAMESPACE_BYTES) == std::string("\0\0\0\4\0\0\0\5\0\0\0\0", 12));
	REQUIRE(DecodeDeltaKey(encoded) == key);
	const auto range = DeltaRange(key.name_space, key.row_group_id, key.column_id, key.row_range);
	REQUIRE(encoded == range.lower);
	REQUIRE(encoded < range.upper);
	REQUIRE_THROWS(DecodeDeltaKey(encoded + std::string(16, '\0')));
	auto later = key;
	later.row_range++;
	REQUIRE(EncodeDeltaKey(later) > encoded);
	REQUIRE(EncodeDeltaKey(later) >= range.upper);
	later = key;
	later.row_group_id = UINT32_MAX;
	REQUIRE_THROWS(EncodeDeltaKey(later));
	later = key;
	later.row_range = uint64_t(UINT32_MAX) + 1;
	REQUIRE_THROWS(EncodeDeltaKey(later));
	key.name_space.domain = KeyDomain::DELETE;
	REQUIRE_THROWS(EncodeDeltaKey(key));
}

TEST_CASE("Rocks descriptors are portable values and Base objects have canonical relative locators",
          "[rocks_contracts]") {
	SnapshotDescriptor snapshot {1, 2, 3, 4};
	REQUIRE(DecodeSnapshot(EncodeSnapshot(snapshot)) == snapshot);
	SnapshotDescriptor empty {1, 1, 0, 0};
	REQUIRE(DecodeSnapshot(EncodeSnapshot(empty)) == empty);
	BaseFileRef file {1, 2, 3, 4, BASE_FORMAT_VERSION, 1024, {}, BaseObjectLocator(3)};
	file.footer_sha256[0] = 42;
	REQUIRE(file.relative_locator == "base/0000000000000003.yhb");
	ValidateBaseFileRef(file);
	REQUIRE(DecodeBaseFileRef(EncodeBaseFileRef(file)) == file);
	for (auto path : {"../outside", "C:/data/base", "base/../file", "base\\file", "/absolute"}) {
		file.relative_locator = path;
		REQUIRE_THROWS_AS(ValidateBaseFileRef(file), std::invalid_argument);
		REQUIRE_THROWS_AS(EncodeBaseFileRef(file), std::invalid_argument);
	}
	ValidateCommitOutcome({CommitState::COMMITTED, 1, 1});
	ValidateCommitOutcome({CommitState::UNKNOWN, 1, 0});
	ValidateCommitOutcome({CommitState::REJECTED, 1, 0});
	REQUIRE_THROWS_AS(ValidateCommitOutcome({CommitState::COMMITTED, 1, 0}), std::invalid_argument);
	REQUIRE_THROWS_AS(ValidateCommitOutcome({CommitState::UNKNOWN, 1, 4}), std::invalid_argument);
}

TEST_CASE("Rocks contract decoders fail closed on unknown truncated overflowing and noncanonical values",
          "[rocks_contracts]") {
	RowIdentity row {1, 2, EncodePrimaryKey("key")};
	auto encoded = EncodeRowIdentity(row);
	for (size_t length = 0; length < encoded.size(); ++length)
		REQUIRE_THROWS_AS(DecodeRowIdentity(std::string_view(encoded).substr(0, length)), std::invalid_argument);
	REQUIRE_THROWS_AS(DecodeRowIdentity(encoded + "tail"), std::invalid_argument);
	auto unknown = encoded;
	unknown[5] = 6;
	REQUIRE_THROWS_AS(DecodeRowIdentity(unknown), std::invalid_argument);
	auto overflow = encoded;
	for (size_t i = 22; i < 26; ++i)
		overflow[i] = char(0xff); // PK byte length, before any allocation
	REQUIRE_THROWS_AS(DecodeRowIdentity(overflow), std::invalid_argument);
	REQUIRE_THROWS_AS(DecodeStringPrimaryKey(std::string(1025, 'x')), std::invalid_argument);
	REQUIRE(NextVersion(0) == 1);
	REQUIRE(NextVersion(UINT64_MAX - 2) == UINT64_MAX - 1);
	REQUIRE_THROWS_AS(NextVersion(UINT64_MAX - 1), std::invalid_argument);
	REQUIRE(NextOrdinal(0) == 1);
	REQUIRE(NextOrdinal(UINT32_MAX - 2) == UINT32_MAX - 1);
	REQUIRE_THROWS_AS(NextOrdinal(UINT32_MAX - 1), std::invalid_argument);
	REQUIRE_THROWS_AS(EncodeNamespace({KeyDomain::DELTA, UINT64_MAX, 1, 1}), std::invalid_argument);
	REQUIRE_THROWS_AS(EncodeNamespace({static_cast<KeyDomain>(255), 1, 1, 1}), std::invalid_argument);
}

TEST_CASE("Rocks serialized descriptors have a fixed portable byte contract", "[rocks_contracts]") {
	const std::string golden("YRS1\0\5"
	                         "\0\0\0\0\0\0\0\1"
	                         "\0\0\0\0\0\0\0\2"
	                         "\0\0\0\0\0\0\0\3"
	                         "\0\0\0\0\0\0\0\4",
	                         38);
	REQUIRE(EncodeSnapshot({1, 2, 3, 4}) == golden);
	REQUIRE(DecodeSnapshot(golden) == SnapshotDescriptor {1, 2, 3, 4});
}

TEST_CASE("Rocks catalog domain ranges cover exactly one validated domain and catalog", "[rocks_contracts]") {
	for (const auto &ns :
	     {KeyNamespace {KeyDomain::CATALOG, 1, 0, 0}, KeyNamespace {KeyDomain::TABLE_METADATA, 1, 2, 0},
	      KeyNamespace {KeyDomain::TABLET_METADATA, 1, 2, 3}, KeyNamespace {KeyDomain::PRIMARY_KEY, 1, 2, 3},
	      KeyNamespace {KeyDomain::DELTA, 1, 2, 3}, KeyNamespace {KeyDomain::DELETE, 1, 2, 3},
	      KeyNamespace {KeyDomain::COMMIT_RECEIPT, 1, 0, 0}, KeyNamespace {KeyDomain::MANIFEST, 1, 2, 3},
	      KeyNamespace {KeyDomain::ROW_GROUP_INDEX, 1, 2, 3}, KeyNamespace {KeyDomain::PENDING_BASE, 1, 2, 3}}) {
		const auto range = CatalogDomainRange(ns.domain, ns.catalog_id);
		const auto key = EncodeNamespace(ns) + "record";
		REQUIRE(range.lower.size() == 15);
		REQUIRE(range.lower <= key);
		REQUIRE(key < range.upper);
		auto foreign = ns;
		foreign.catalog_id = 2;
		REQUIRE(EncodeNamespace(foreign) >= range.upper);
		for (const auto other : {KeyDomain::CATALOG, KeyDomain::TABLE_METADATA, KeyDomain::DELTA}) {
			if (other != ns.domain) {
				const auto unrelated = CatalogDomainRange(other, ns.catalog_id).lower;
				REQUIRE((unrelated < range.lower || unrelated >= range.upper));
			}
		}
	}
	REQUIRE_THROWS_AS(CatalogDomainRange(KeyDomain(0), 1), std::invalid_argument);
	REQUIRE_THROWS_AS(CatalogDomainRange(KeyDomain::DELTA, 0), std::invalid_argument);
	REQUIRE_THROWS_AS(CatalogDomainRange(KeyDomain::DELTA, UINT64_MAX), std::invalid_argument);
}

TEST_CASE("Rocks every descriptor family rejects truncation trailing data and unknown formats", "[rocks_contracts]") {
	auto reject = [](const std::string &bytes, auto decode) {
		for (size_t length = 0; length < bytes.size(); ++length)
			REQUIRE_THROWS_AS(decode(std::string_view(bytes).substr(0, length)), std::invalid_argument);
		REQUIRE_THROWS_AS(decode(bytes + "x"), std::invalid_argument);
		auto changed = bytes;
		changed[5] = uint8_t(STORAGE_FORMAT_VERSION + 1);
		REQUIRE_THROWS_AS(decode(changed), std::invalid_argument);
		changed = bytes;
		changed[0] = '?';
		REQUIRE_THROWS_AS(decode(changed), std::invalid_argument);
	};
	KeyNamespace ns {KeyDomain::DELTA, 1, 2, 3};
	reject(EncodeNamespace(ns), DecodeNamespace);
	reject(EncodeRowIdentity({1, 2, EncodePrimaryKey("a")}), DecodeRowIdentity);
	reject(EncodeRowLocation({1, 2, 0}), DecodeRowLocation);
	reject(EncodeDeltaKey({ns, 2, 3, 0}), DecodeDeltaKey);
	reject(EncodeSnapshot({1, 2, 3, 4}), DecodeSnapshot);
	BaseFileRef file {1, 2, 3, 4, BASE_FORMAT_VERSION, 1024, {}, BaseObjectLocator(3)};
	reject(EncodeBaseFileRef(file), DecodeBaseFileRef);
	auto bad_algorithm = EncodeBaseFileRef(file);
	bad_algorithm[48] = 2;
	REQUIRE_THROWS_AS(DecodeBaseFileRef(bad_algorithm), std::invalid_argument);
	file.file_size = uint64_t(INT64_MAX) + 1;
	REQUIRE_THROWS_AS(EncodeBaseFileRef(file), std::invalid_argument);
	file.file_size = 111;
	REQUIRE_THROWS_AS(EncodeBaseFileRef(file), std::invalid_argument);
}
