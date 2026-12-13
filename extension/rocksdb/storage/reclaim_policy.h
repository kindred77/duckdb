// Shared product/benchmark defaults for bounded native maintenance.
#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace duckdb::rocks_storage::migration {
// Accepted owner-local atomic closure submission; exact zero is rollback.
// Capture once per process, shared by product and benchmark reporting.
inline bool AtomicReclaimEnabled() {
	static const bool enabled = [] {
		const char *value = std::getenv("YIHUDB_ROCKS_ATOMIC_RECLAIM");
		return value ? std::strcmp(value, "0") != 0 : true;
	}();
	return enabled;
}
// Experimental physical-maintenance/write overlap. The legacy Pause path
// still requires writer exclusion; report the effective capability centrally.
inline bool ConcurrentReclaimEnabled() {
	static const bool requested = [] {
		const char *value = std::getenv("YIHUDB_ROCKS_CONCURRENT_RECLAIM");
		return value && std::strcmp(value, "0") != 0;
	}();
	return AtomicReclaimEnabled() && requested;
}
inline bool ReclaimNoopProbeEnabled() {
	static const bool enabled = [] {
		const char *value = std::getenv("YIHUDB_ROCKS_RECLAIM_NOOP_PROBE");
		// Accepted combination: avoid empty scheduler drains and bound default
		// continuous closure service. Exact zero restores both baseline defaults.
		return value ? std::strcmp(value, "0") != 0 : true;
	}();
	return enabled;
}

inline std::uint32_t DefaultReclaimMaxClosures() {
	return ReclaimNoopProbeEnabled() ? 1u : 64u;
}
} // namespace duckdb::rocks_storage::migration
