#pragma once

#include "bitmap_codec.h"
#include "tablet_metadata.hpp"
#include "bitmap_merge.h"
#include "duckdb/rocksdb/storage_contracts.hpp"
#include "duckdb/common/exception.hpp"

namespace duckdb::rocks_storage::domain_detail {

inline uint32_t BitmapGroup(RowGroupId group) {
	if (group == 0 || group >= UINT32_MAX) {
		throw InvalidInputException("Bitmap group exceeds the original uint32 group domain");
	}
	return uint32_t(group);
}

inline string BitmapKey(CatalogId catalog, TableId table, TabletId tablet, RowGroupId group, bool debt = false) {
	return EncodeNamespace({KeyDomain::DELETE, catalog, table, tablet}) +
	       (debt ? migration::codec::MergeDebtKey(BitmapGroup(group))
	             : migration::codec::DeleteBitmapKey(BitmapGroup(group)));
}

// Only the approved catalog namespace is adapted; the original merge sees its original key/value format.
class CatalogBitmapMerge final : public rocksdb::MergeOperator {
public:
	CatalogBitmapMerge(CatalogId catalog, std::shared_ptr<migration::NativeResources> native)
	    : catalog(catalog), original(migration::MakeBitmapMergeOperator({}, std::move(native))) {
	}
	const char *Name() const override {
		return "duckdb.yihudb.BitmapUnion.catalog.v1";
	}
	bool FullMergeV2(const MergeOperationInput &input, MergeOperationOutput *output) const override {
		if (!Valid(input.key)) {
			return false;
		}
		const rocksdb::Slice suffix(input.key.data() + STORAGE_NAMESPACE_BYTES, 5);
		const MergeOperationInput adapted(suffix, input.existing_value, input.operand_list, input.logger);
		return original->FullMergeV2(adapted, output);
	}
	bool PartialMergeMulti(const rocksdb::Slice &key, const std::deque<rocksdb::Slice> &operands, std::string *output,
	                       rocksdb::Logger *logger) const override {
		return Valid(key) && original->PartialMergeMulti(rocksdb::Slice(key.data() + STORAGE_NAMESPACE_BYTES, 5),
		                                                 operands, output, logger);
	}

private:
	bool Valid(const rocksdb::Slice &key) const {
		try {
			if (key.size() != STORAGE_NAMESPACE_BYTES + 5) {
				return false;
			}
			const auto scope = DecodeNamespace(key.ToStringView().substr(0, STORAGE_NAMESPACE_BYTES));
			return scope.domain == KeyDomain::DELETE && scope.catalog_id == catalog;
		} catch (...) {
			return false;
		}
	}
	const CatalogId catalog;
	const std::shared_ptr<rocksdb::MergeOperator> original;
};

} // namespace duckdb::rocks_storage::domain_detail
