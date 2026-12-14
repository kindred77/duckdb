#pragma once

#include "duckdb/common/encryption_state.hpp"
#include <atomic>

namespace duckdb::rocks_storage::test_support {
struct SHA256ProbeCounters {
	std::atomic<uint64_t> calls {0}, bytes {0};
};
#ifdef _WIN32
shared_ptr<EncryptionUtil> CreateWindowsSHA256Probe(shared_ptr<SHA256ProbeCounters> counters);
#endif
} // namespace duckdb::rocks_storage::test_support
