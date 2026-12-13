#pragma once

#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include <chrono>

namespace duckdb {
namespace rocks_storage {
namespace test_support {

// Single-caller test instrumentation; native RocksDB IO does not use this filesystem.
class BaseWorkFileSystem final : public LocalFileSystem {
public:
	unique_ptr<FileHandle> OpenFile(Context &context, const string &path, FileOpenFlags flags) override {
		auto handle = LocalFileSystem::OpenFile(context, path, flags);
		if (IsBase(path)) {
			++opens;
		}
		return handle;
	}
	void Read(FileHandle &handle, void *buffer, int64_t bytes, idx_t offset) override {
		const bool base = IsBase(handle.GetPath());
		const auto start = base && collect_timing ? Clock::now() : Clock::time_point();
		LocalFileSystem::Read(handle, buffer, bytes, offset);
		if (base) {
			read_bytes += uint64_t(bytes);
			++reads;
			if (collect_timing) {
				read_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
			}
		}
	}
	void Write(FileHandle &handle, void *buffer, int64_t bytes, idx_t offset) override {
		LocalFileSystem::Write(handle, buffer, bytes, offset);
		if (IsBase(handle.GetPath())) {
			write_bytes += uint64_t(bytes);
			++writes;
		}
	}
	void ResetReadWork() {
		read_bytes = reads = read_ns = opens = 0;
	}
	uint64_t read_bytes = 0, write_bytes = 0, reads = 0, writes = 0, opens = 0, read_ns = 0;
	bool collect_timing = false;

private:
	using Clock = std::chrono::steady_clock;
	static bool IsBase(const string &path) {
		return StringUtil::Replace(path, "\\", "/").find("/base/") != string::npos;
	}
};
} // namespace test_support
} // namespace rocks_storage
} // namespace duckdb
