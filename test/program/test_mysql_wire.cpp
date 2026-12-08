#include "catch.hpp"
#include "common/proto/MySqlAuth.h"
#include "common/proto/MySqlPacket.h"
#include "common/proto/MySqlResultSet.h"

#include <limits>

using namespace dbserver::proto;

TEST_CASE("MySQL text rows distinguish NULL empty and binary values and reject trailing cells", "[mysql_wire]") {
	std::vector<std::optional<std::string>> row {std::nullopt, std::string(), std::string("a\0b", 3)};
	std::vector<uint8_t> payload;
	BuildTextRowPayload(row, &payload);
	std::vector<std::optional<std::string>> decoded;
	REQUIRE(ParseTextRowPayload(payload, row.size(), &decoded));
	REQUIRE(decoded == row);
	payload.push_back(0);
	REQUIRE_FALSE(ParseTextRowPayload(payload, row.size(), &decoded));
}

TEST_CASE("MySQL length encoded boundaries and NULL", "[mysql_wire]") {
	for (uint64_t value : {uint64_t(0), uint64_t(250), uint64_t(251), uint64_t(65535), uint64_t(65536),
	                       uint64_t(0xffffff), uint64_t(0x1000000), std::numeric_limits<uint64_t>::max()}) {
		std::vector<uint8_t> bytes;
		AppendLenencInt(value, &bytes);
		size_t offset = 0;
		uint64_t decoded = 0;
		REQUIRE(ReadLenencInt(bytes, &offset, &decoded));
		REQUIRE(decoded == value);
		REQUIRE(offset == bytes.size());
	}
	size_t offset = 0;
	uint64_t decoded = 0;
	REQUIRE_FALSE(ReadLenencInt({0xfb}, &offset, &decoded));
	std::string text = "unchanged";
	offset = 0;
	REQUIRE(ReadLenencString({0}, &offset, &text));
	REQUIRE(text.empty());
}

TEST_CASE("MySQL rejects impossible string lengths without allocating", "[mysql_wire]") {
	std::vector<uint8_t> bytes(9, 0xff);
	bytes[0] = 0xfe;
	size_t offset = 0;
	std::string text = "unchanged";
	REQUIRE_FALSE(ReadLenencString(bytes, &offset, &text));
	REQUIRE(text == "unchanged");
}

TEST_CASE("MySQL scalar decoders reject out of range offsets", "[mysql_wire]") {
	std::vector<uint8_t> data {1, 2, 0};
	for (size_t initial : {data.size(), std::numeric_limits<size_t>::max()}) {
		size_t offset = initial;
		uint16_t small;
		uint32_t large;
		std::string text;
		REQUIRE_FALSE(ReadUint16LE(data, &offset, &small));
		REQUIRE_FALSE(ReadUint32LE(data, &offset, &large));
		REQUIRE_FALSE(ReadNulString(data, &offset, &text));
	}
}

TEST_CASE("MySQL authentication SHA-1 uses standard golden digests", "[mysql_wire]") {
	const std::array<uint8_t, 20> empty {0xda, 0x39, 0xa3, 0xee, 0x5e, 0x6b, 0x4b, 0x0d, 0x32, 0x55,
	                                     0xbf, 0xef, 0x95, 0x60, 0x18, 0x90, 0xaf, 0xd8, 0x07, 0x09};
	const std::array<uint8_t, 20> abc {0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e,
	                                   0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d};
	REQUIRE(Sha1("") == empty);
	REQUIRE(Sha1("abc") == abc);
}

TEST_CASE("MySQL native authentication always validates its challenge", "[mysql_wire]") {
	auto stored = StoredHashForPassword("");
	REQUIRE_FALSE(VerifyNativePasswordHash(stored, std::string(19, 'x'), ""));
	REQUIRE(VerifyNativePasswordHash(stored, std::string(20, 'x'), ""));
	std::string challenge = "0123456789abcdefghij";
	auto token = ComputeNativeToken("secret", challenge);
	std::string response(reinterpret_cast<const char *>(token.data()), token.size());
	REQUIRE(VerifyNativePassword("secret", challenge, response));
	REQUIRE_FALSE(VerifyNativePassword("wrong", challenge, response));
	response[7] ^= 1;
	REQUIRE_FALSE(VerifyNativePassword("secret", challenge, response));
}

TEST_CASE("MySQL maximum frame has a terminating empty frame", "[mysql_wire]") {
	std::vector<uint8_t> payload(kMaxPayloadPerFrame, 0x5a);
	std::vector<uint8_t> encoded;
	uint8_t sequence = 255;
	EncodePacket(&sequence, payload.data(), payload.size(), &encoded);
	REQUIRE(encoded.size() == payload.size() + 8);
	PacketHeader header {};
	REQUIRE(ParsePacketHeader(encoded.data(), &header));
	REQUIRE(header.length == kMaxPayloadPerFrame);
	REQUIRE(header.seq == 255);
	REQUIRE(ParsePacketHeader(encoded.data() + 4 + payload.size(), &header));
	REQUIRE(header.length == 0);
	REQUIRE(header.seq == 0);
	REQUIRE(sequence == 1);
}
