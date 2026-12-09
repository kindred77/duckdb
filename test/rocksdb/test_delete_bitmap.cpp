#include "catch.hpp"
#include "../../extension/rocksdb/storage/delete_bitmap.h"

#include <array>

using namespace duckdb::rocks_storage::migration;

TEST_CASE("Migrated delete bitmap preserves original group and visible selection semantics",
          "[rocks_bitmap_migration]") {
	DeleteBitmap bitmap(7, 100);
	const std::array<uint32_t, 4> deleted {2, 1, 2, 99};
	REQUIRE(bitmap.AddDeleted(deleted).ok());
	REQUIRE(bitmap.cardinality() == 3);
	const std::array<uint32_t, 4> probes {99, 0, 2, 0};
	const auto visible = bitmap.ProbeVisible(probes);
	REQUIRE(visible.ok());
	REQUIRE(visible.value() == std::vector<uint8_t> {0, 1, 0, 1});
	const auto selected = bitmap.SelectVisible(0, 4);
	REQUIRE(selected.ok());
	REQUIRE(selected.value() == std::vector<uint32_t> {0, 3});
	const std::array<uint32_t, 1> outside {100};
	REQUIRE_FALSE(bitmap.AddDeleted(outside).ok());
	REQUIRE_FALSE(bitmap.ProbeVisible(outside).ok());
	REQUIRE_FALSE(bitmap.SelectVisible(99, 2).ok());
	REQUIRE_FALSE(bitmap.UnionWith(DeleteBitmap(8, 100)).ok());
	const auto bytes = bitmap.SerializePortable();
	auto restored = DeleteBitmap::DeserializePortable(7, 120, bytes);
	REQUIRE(restored.ok());
	REQUIRE(restored.value().Contains(99));
	REQUIRE_FALSE(restored.value().Contains(110));
	REQUIRE_FALSE(DeleteBitmap::DeserializePortable(7, 99, bytes).ok());
}

TEST_CASE("Migrated position codec retains original preflight and bounded union admission",
          "[rocks_bitmap_migration]") {
	roaring::Roaring positions;
	positions.addRange(0, 65536);
	const auto bytes = EncodePositionSet(positions);
	REQUIRE(bytes.size() <= 128);
	const auto inspected = InspectPositionSet(bytes, 65536);
	REQUIRE(inspected.ok());
	REQUIRE(DecodePositionSet(bytes, 65536).ok());
	for (size_t size = 0; size < bytes.size(); ++size) {
		REQUIRE_FALSE(InspectPositionSet(std::string_view(bytes).substr(0, size), 65536).ok());
	}
	REQUIRE_FALSE(InspectPositionSet(bytes + "tail", 65536).ok());
	REQUIRE_FALSE(InspectPositionSet(bytes, 65535).ok());
	PositionSetResourceLimits limits;
	limits.max_decoded_bytes = 8;
	REQUIRE_FALSE(InspectPositionSet(bytes, 65536, limits).ok());
	REQUIRE_FALSE(DecodePositionSet(bytes, 65536, limits).ok());
	PositionSetResourceUsage aggregate;
	uint64_t input_bytes = 0, input_count = 0;
	REQUIRE(AddPositionSetChainInput(aggregate, input_bytes, input_count, inspected.value(), bytes.size()));
	REQUIRE(CanPersistPositionSetChain(aggregate, input_bytes, input_count));
	limits.max_input_bytes = bytes.size();
	REQUIRE_FALSE(
	    AddPositionSetChainInput(aggregate, input_bytes, input_count, inspected.value(), bytes.size(), limits));
	REQUIRE(input_count == 1);
}
