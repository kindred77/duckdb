#pragma once

#include "duckdb/common/constants.hpp"

namespace duckdb {

static constexpr const idx_t PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS = 32;
static constexpr const idx_t PIPELINE_BROADCAST_LOW_WATERMARK_CHUNKS = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS / 2;

enum class PipelineBroadcastExchangeConsumerMode : uint8_t { UNRESOLVED, BUFFERED, DIRECT, MATERIALIZED };

struct PipelineBroadcastExchangeConsumerSummary {
	idx_t unresolved = 0;
	idx_t buffered = 0;
	idx_t direct = 0;
	idx_t materialized = 0;

	idx_t ExchangeConsumerCount() const {
		return buffered + direct;
	}
};

inline bool BroadcastFanoutNeedsSpool(idx_t direct, idx_t buffered) {
	return direct > 0 || buffered > 1;
}

} // namespace duckdb
