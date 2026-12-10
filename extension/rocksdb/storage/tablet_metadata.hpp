#pragma once

#include "bitmap_codec.h"
#include "duckdb/rocksdb/storage_domain.hpp"
#include "duckdb/common/exception.hpp"

namespace duckdb::rocks_storage::domain_detail {
inline string EncodeTabletMetadata(const TabletMetadata &head) {
	using namespace migration::codec;
	string out(72, '\0');
	PutLE32(out.data(), 0x59484831);
	PutLE32(out.data() + 4, kFormatVersion);
	PutLE32(out.data() + 8, head.next_group_id);
	PutLE32(out.data() + 12, head.active_group_id);
	PutLE64(out.data() + 16, head.next_row_id);
	PutLE64(out.data() + 24, head.publication_revision);
	PutLE32(out.data() + 32, 1);
	PutLE32(out.data() + 36, head.group_max_rows);
	PutLE64(out.data() + 40, head.group_max_bytes);
	PutLE64(out.data() + 48, head.page_max_bytes);
	PutLE32(out.data() + 56, head.bitmap_merge_max_operands);
	PutLE32(out.data() + 60, head.delta_page_rows);
	PutLE64(out.data() + 64, head.bitmap_merge_max_bytes);
	return out;
}
inline TabletMetadata DecodeTabletMetadata(std::string_view bytes) {
	using namespace migration::codec;
	if (bytes.size() != 72 || GetLE32(bytes.data()) != 0x59484831 || GetLE32(bytes.data() + 4) != kFormatVersion) {
		throw InvalidInputException("Invalid persisted tablet head");
	}
	const auto *data = bytes.data();
	TabletMetadata head;
	head.next_group_id = GetLE32(data + 8);
	head.active_group_id = GetLE32(data + 12);
	head.next_row_id = GetLE64(data + 16);
	head.publication_revision = GetLE64(data + 24);
	head.group_max_rows = GetLE32(data + 36);
	head.group_max_bytes = GetLE64(data + 40);
	head.page_max_bytes = GetLE64(data + 48);
	head.bitmap_merge_max_operands = GetLE32(data + 56);
	head.delta_page_rows = GetLE32(data + 60);
	head.bitmap_merge_max_bytes = GetLE64(data + 64);
	if (!head.next_group_id || !head.group_max_rows || !head.group_max_bytes || !head.page_max_bytes ||
	    !head.delta_page_rows) {
		throw InvalidInputException("Invalid persisted tablet head limits or next group");
	}
	return head;
}
} // namespace duckdb::rocks_storage::domain_detail
