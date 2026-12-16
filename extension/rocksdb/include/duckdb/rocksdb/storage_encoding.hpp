#pragma once

#include "duckdb/rocksdb/storage_contracts.hpp"
#include "duckdb/common/helper.hpp"

#include <stdexcept>
#include <string>
#include <string_view>

namespace duckdb {
namespace rocks_storage {
namespace detail {

enum class StorageByteOrder { BIG, LITTLE };

inline void StorageWidth(size_t width) {
	if (width == 0 || width > sizeof(uint64_t)) {
		throw std::invalid_argument("invalid storage integer width");
	}
}

template <StorageByteOrder ORDER>
uint64_t LoadStorageUInt(const uint8_t *data, size_t width) {
	StorageWidth(width);
	switch (width) {
	case 1:
		return data[0];
	case 2:
		return ORDER == StorageByteOrder::LITTLE ? duckdb::LoadLE<uint16_t>(data) : BSwapIfLE(Load<uint16_t>(data));
	case 4:
		return ORDER == StorageByteOrder::LITTLE ? duckdb::LoadLE<uint32_t>(data) : BSwapIfLE(Load<uint32_t>(data));
	case 8:
		return ORDER == StorageByteOrder::LITTLE ? duckdb::LoadLE<uint64_t>(data) : BSwapIfLE(Load<uint64_t>(data));
	default:
		break;
	}
	uint64_t value = 0;
	for (size_t i = 0; i < width; ++i) {
		const auto shift = ORDER == StorageByteOrder::BIG ? width - i - 1 : i;
		value |= uint64_t(data[i]) << (shift * 8);
	}
	return value;
}
template <StorageByteOrder ORDER>
void StoreStorageUInt(uint8_t *data, uint64_t value, size_t width) {
	StorageWidth(width);
	if (width < sizeof(value) && value >= (uint64_t(1) << (width * 8))) {
		throw std::invalid_argument("storage integer does not fit its field");
	}
	switch (width) {
	case 1:
		data[0] = uint8_t(value);
		return;
	case 2:
		Store<uint16_t>(ORDER == StorageByteOrder::LITTLE ? BSwapIfBE(uint16_t(value)) : BSwapIfLE(uint16_t(value)),
		                data);
		return;
	case 4:
		Store<uint32_t>(ORDER == StorageByteOrder::LITTLE ? BSwapIfBE(uint32_t(value)) : BSwapIfLE(uint32_t(value)),
		                data);
		return;
	case 8:
		Store<uint64_t>(ORDER == StorageByteOrder::LITTLE ? BSwapIfBE(value) : BSwapIfLE(value), data);
		return;
	default:
		break;
	}
	for (size_t i = 0; i < width; ++i) {
		const auto shift = ORDER == StorageByteOrder::BIG ? width - i - 1 : i;
		data[i] = uint8_t(value >> (shift * 8));
	}
}
template <StorageByteOrder ORDER>
void AppendStorageUInt(std::string &output, uint64_t value, size_t width) {
	uint8_t bytes[sizeof(uint64_t)];
	StoreStorageUInt<ORDER>(bytes, value, width);
	output.append(reinterpret_cast<const char *>(bytes), width);
}

template <StorageByteOrder ORDER>
class StorageRecordReader {
public:
	explicit StorageRecordReader(std::string_view input) : remaining(input) {
	}
	std::string_view Take(size_t size) {
		if (size > remaining.size()) {
			throw std::invalid_argument("truncated storage record");
		}
		auto result = remaining.substr(0, size);
		remaining.remove_prefix(size);
		return result;
	}
	uint64_t Get(size_t width) {
		StorageWidth(width);
		auto bytes = Take(width);
		return LoadStorageUInt<ORDER>(reinterpret_cast<const uint8_t *>(bytes.data()), width);
	}
	void ReadHeader(std::string_view magic, uint16_t version = STORAGE_FORMAT_VERSION) {
		if (Take(magic.size()) != magic || Get(2) != version) {
			throw std::invalid_argument("unknown storage record magic or version");
		}
	}
	void End() const {
		if (!remaining.empty()) {
			throw std::invalid_argument("trailing storage record bytes");
		}
	}

private:
	std::string_view remaining;
};

} // namespace detail
} // namespace rocks_storage
} // namespace duckdb
