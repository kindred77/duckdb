#pragma once
#include <rocksdb/db.h>
#include <rocksdb/merge_operator.h>
#include <rocksdb/options.h>
#include <vector>

#include <memory>

#include "position_set_codec.h"
namespace duckdb::rocks_storage::migration {
class NativeResources;
std::shared_ptr<rocksdb::MergeOperator> MakeBitmapMergeOperator(
    PositionSetResourceLimits limits = {},
    std::shared_ptr<NativeResources> native = {});
std::vector<rocksdb::ColumnFamilyDescriptor> ColumnFamilyDescriptors(
    std::shared_ptr<NativeResources> native = {});
}  // namespace duckdb::rocks_storage::migration
