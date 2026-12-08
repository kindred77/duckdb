#include "native_environment.hpp"
#include "env/composite_env_wrapper.h"
#include "rocksdb/file_system.h"

namespace duckdb {
namespace rocks_storage {
namespace domain_detail {
namespace {

class DurableDirectory final : public rocksdb::FSDirectoryWrapper {
public:
	DurableDirectory(std::unique_ptr<rocksdb::FSDirectory> target, duckdb::FileSystem &host, string path)
	    : FSDirectoryWrapper(std::move(target)), host(host), path(std::move(path)) {
	}
	rocksdb::IOStatus Fsync(const rocksdb::IOOptions &options, rocksdb::IODebugContext *debug) override {
		return HostSync(FSDirectoryWrapper::Fsync(options, debug));
	}
	rocksdb::IOStatus FsyncWithDirOptions(const rocksdb::IOOptions &options, rocksdb::IODebugContext *debug,
	                                      const rocksdb::DirFsyncOptions &directory_options) override {
		return HostSync(FSDirectoryWrapper::FsyncWithDirOptions(options, debug, directory_options));
	}

private:
	rocksdb::IOStatus HostSync(rocksdb::IOStatus status) {
		if (!status.ok()) {
			return status;
		}
		try {
			host.DirectorySync(path);
			return rocksdb::IOStatus::OK();
		} catch (const std::exception &error) {
			return rocksdb::IOStatus::IOError(error.what());
		}
	}
	duckdb::FileSystem &host;
	string path;
};

class DurableFileSystem final : public rocksdb::FileSystemWrapper {
public:
	DurableFileSystem(const std::shared_ptr<rocksdb::FileSystem> &target, duckdb::FileSystem &host)
	    : FileSystemWrapper(target), host(host) {
	}
	const char *Name() const override {
		return "DuckDBDurableNativeFileSystem";
	}
	rocksdb::IOStatus NewDirectory(const std::string &path, const rocksdb::IOOptions &options,
	                               std::unique_ptr<rocksdb::FSDirectory> *result,
	                               rocksdb::IODebugContext *debug) override {
		auto status = target()->NewDirectory(path, options, result, debug);
		if (status.ok()) {
			*result = std::make_unique<DurableDirectory>(std::move(*result), host, path);
		}
		return status;
	}

private:
	duckdb::FileSystem &host;
};

} // namespace

std::shared_ptr<rocksdb::Env> DurableNativeEnvironment(FileSystem &host, const std::shared_ptr<rocksdb::Env> &source) {
	const auto filesystem = source ? source->GetFileSystem() : rocksdb::Env::Default()->GetFileSystem();
	auto durable = std::make_shared<DurableFileSystem>(filesystem, host);
	if (source) {
		return std::make_shared<rocksdb::CompositeEnvWrapper>(source, durable);
	}
	return std::make_shared<rocksdb::CompositeEnvWrapper>(rocksdb::Env::Default(), durable);
}

} // namespace domain_detail
} // namespace rocks_storage
} // namespace duckdb
