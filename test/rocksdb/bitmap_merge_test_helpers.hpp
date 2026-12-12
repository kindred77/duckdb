#pragma once

#include "../../extension/rocksdb/storage/bitmap_merge.h"
#include <atomic>

namespace duckdb {
namespace rocks_storage {
namespace test_support {

class ObservedBitmapMerge final : public rocksdb::MergeOperator {
public:
	explicit ObservedBitmapMerge(std::shared_ptr<migration::NativeResources> native)
	    : delegate(migration::MakeBitmapMergeOperator({}, std::move(native))) {
	}
	const char *Name() const override {
		return delegate->Name();
	}
	bool FullMergeV2(const MergeOperationInput &input, MergeOperationOutput *output) const override {
		entered.store(true);
		return delegate->FullMergeV2(input, output);
	}
	bool PartialMergeMulti(const rocksdb::Slice &key, const std::deque<rocksdb::Slice> &operands, std::string *output,
	                       rocksdb::Logger *logger) const override {
		entered.store(true);
		return delegate->PartialMergeMulti(key, operands, output, logger);
	}
	mutable std::atomic<bool> entered {false};

private:
	std::shared_ptr<rocksdb::MergeOperator> delegate;
};

} // namespace test_support
} // namespace rocks_storage
} // namespace duckdb
