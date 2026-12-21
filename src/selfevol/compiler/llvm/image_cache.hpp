#pragma once
#include "linked_image.hpp"
#include "duckdb/selfevol/compiler/jit_page_budget.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/exception.hpp"
#include <chrono>

namespace duckdb {
namespace selfevol {
namespace llvm_backend {
// Keep two small images or one large image. Link fixups are specific to the original address.
struct CachedImage {
	LinkTarget location {};
	LinkedImage header;
	idx_t key_size = 0;
	char format[64] {};
};
struct ImageCache {
	struct Contrast {
		idx_t arity = 0;
		double gain = 0;
		std::chrono::steady_clock::time_point sampled;
	};
	Contrast contrasts[2];
	const bool incremental;
	explicit ImageCache(shared_ptr<JitPageBudget> budget, bool incremental_p)
	    : incremental(incremental_p), charge(std::move(budget)) {
		if (!charge.Reserve(sizeof(ImageCache))) {
			throw OutOfMemoryException("JIT cache budget exhausted");
		}
	}
	~ImageCache() {
		charge.Release(sizeof(ImageCache));
	}
	JitPageReservation charge;
	static constexpr idx_t HALF = 16 * 1024;
	CachedImage slots[2];
	char bytes[2 * HALF];
	idx_t victim = 0;

	optional_idx Find(const char *format, const void *request, idx_t size) const {
		for (idx_t i = 0; i < 2; i++) {
			auto &slot = slots[i];
			if (slot.key_size && slot.key_size == size && std::strcmp(format, slot.format) == 0 &&
			    std::memcmp(request, bytes + i * HALF, size) == 0) {
				return i;
			}
		}
		return optional_idx();
	}
	void Remember(const char *format, const void *request, idx_t size, LinkTarget location, const LinkedImage &header,
	              const void *base) {
		if (size > sizeof(bytes) || header.size > sizeof(bytes) - size ||
		    std::strlen(format) >= sizeof(slots[0].format)) {
			return;
		}
		auto match = Find(format, request, size);
		auto index = match.IsValid() ? match.GetIndex() : victim;
		if (size + header.size > HALF) {
			index = 0;
			slots[1].key_size = 0;
			victim = 0;
		} else {
			victim = 1 - index;
		}
		auto &slot = slots[index];
		auto data = bytes + index * HALF;
		std::memcpy(slot.format, format, std::strlen(format) + 1);
		std::memcpy(data, request, size);
		std::memcpy(data + size, base, header.size);
		slot.key_size = size;
		slot.location = location;
		slot.header = header;
	}
};

} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
