#include "catch.hpp"
#include "common/proto/MySqlFrames.h"
#include "common/proto/MySqlPacket.h"
#include "socket_pair.hpp"
#include <future>
#include <limits>
#include <thread>

using namespace dbserver::proto;

TEST_CASE("MySQL socket timeout is an error distinct from peer EOF", "[mysql_wire]") {
	mysql_test::SocketPair pair;
	pair.server.SetTimeouts(20, 1000);
	char byte;
	REQUIRE_THROWS_AS(pair.server.Read(&byte, 1), std::system_error);
}

TEST_CASE("MySQL socket shutdown releases an idle reader before owner close", "[mysql_wire]") {
	mysql_test::SocketPair pair;
	pair.server.SetTimeouts(0, 1000);
	auto reading = std::async(std::launch::async, [&] {
		try {
			char byte;
			return pair.server.Read(&byte, 1) == 0;
		} catch (const std::system_error &) {
			return true;
		}
	});
	std::this_thread::sleep_for(std::chrono::milliseconds(20));
	pair.server.Shutdown();
	auto state = reading.wait_for(std::chrono::milliseconds(500));
	if (state != std::future_status::ready) {
		pair.client.Close(); // Always unblock the fixture before a failing assertion unwinds its future.
	}
	REQUIRE(reading.get());
	REQUIRE(state == std::future_status::ready);
}

TEST_CASE("MySQL cumulative frame limit is safe above UINT32_MAX", "[mysql_wire]") {
	uint64_t accumulated = std::numeric_limits<uint32_t>::max();
	REQUIRE(FramePayloadFits(accumulated, kMaxPayloadPerFrame, accumulated + kMaxPayloadPerFrame));
	REQUIRE_FALSE(FramePayloadFits(accumulated, kMaxPayloadPerFrame, accumulated + kMaxPayloadPerFrame - 1));
	REQUIRE_FALSE(FramePayloadFits(std::numeric_limits<uint64_t>::max(), 1, std::numeric_limits<uint64_t>::max()));
	REQUIRE_FALSE(FramePayloadFits(100, 0, 99));
}

TEST_CASE("MySQL transport rejects out of sequence frames", "[mysql_wire]") {
	mysql_test::SocketPair pair;
	uint8_t header[] = {0, 0, 0, 7};
	pair.client.WriteAll(header, sizeof(header));
	uint8_t expected = 0;
	REQUIRE_THROWS_AS(FrameReader(pair.server, 1024).Read(expected), FrameError);
}

TEST_CASE("MySQL transport rejects oversized frames before reading payload", "[mysql_wire]") {
	mysql_test::SocketPair pair;
	uint8_t header[] = {0xff, 0xff, 0xff, 0};
	pair.client.WriteAll(header, sizeof(header));
	uint8_t expected = 0;
	REQUIRE_THROWS_AS(FrameReader(pair.server, 1024).Read(expected), FrameError);
}

TEST_CASE("MySQL transport streams exact maximum frame and rolls its sequence", "[mysql_wire]") {
	mysql_test::SocketPair pair;
	std::vector<uint8_t> payload(kMaxPayloadPerFrame, 0x5a);
	auto writing = std::async(std::launch::async, [&] {
		uint8_t sequence = 255;
		FrameWriter(pair.client).Write(payload, sequence);
		return sequence;
	});
	uint8_t expected = 255;
	auto received = FrameReader(pair.server, payload.size()).Read(expected);
	REQUIRE(received == payload);
	REQUIRE(expected == 1);
	REQUIRE(writing.get() == 1);
}
