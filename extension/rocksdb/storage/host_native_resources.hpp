#pragma once

#include "native_resources.h"
#include "storage_reservation.hpp"

namespace duckdb {
namespace rocks_storage {
namespace domain_detail {

// The original native owner provisions capacity through the host's existing reservation.
class HostNativeAdmission final : public migration::storage_common::WorkspaceMemoryAdmission {
public:
	explicit HostNativeAdmission(BufferManager &manager) : reservation(manager, 0) {
	}
	migration::storage_common::StorageStatus
	reserveWorkspaceMemory(uint64_t bytes, const migration::storage_common::OperationContext &context) override {
		return tryReserveWorkspaceMemory(bytes, context);
	}
	migration::storage_common::StorageStatus
	tryReserveWorkspaceMemory(uint64_t bytes, const migration::storage_common::OperationContext &context) override {
		using namespace migration::storage_common;
		if (context.stopToken.stop_requested()) {
			return {StorageError::kCancelled, "native provision cancelled"};
		}
		std::lock_guard<std::mutex> guard(mutex);
		if (bytes == 0 || bytes > UINT64_MAX - reservation.bytes) {
			return {StorageError::kNoSpace, "native provision exceeds host capacity"};
		}
		try {
			reservation.Resize(reservation.bytes + bytes);
		} catch (const OutOfMemoryException &) {
			return {StorageError::kNoSpace, "native provision exceeds host capacity"};
		}
		peak = MaxValue<idx_t>(peak, reservation.bytes);
		return StorageStatus::ok();
	}
	migration::storage_common::StorageStatus releaseWorkspaceMemory(uint64_t bytes) override {
		using namespace migration::storage_common;
		std::lock_guard<std::mutex> guard(mutex);
		if (bytes > reservation.bytes) {
			return {StorageError::kCorruption, "native provision accounting underflow"};
		}
		reservation.Resize(reservation.bytes - bytes);
		return StorageStatus::ok();
	}
	uint64_t workspaceMemoryBytes() const override {
		std::lock_guard<std::mutex> guard(mutex);
		return reservation.bytes;
	}
	uint64_t peakWorkspaceMemoryBytes() const override {
		std::lock_guard<std::mutex> guard(mutex);
		return peak;
	}
	uint64_t maximumWorkspaceMemoryBytes() const override {
		return reservation.manager.GetMaxMemory();
	}

private:
	mutable std::mutex mutex;
	StorageReservation reservation;
	idx_t peak = 0;
};

inline std::shared_ptr<migration::NativeResources>
CreateHostNativeResources(BufferManager &manager, const migration::NativeResourceOptions &options = {}) {
	auto result = migration::NativeResources::Create(std::make_shared<HostNativeAdmission>(manager), options);
	if (!result.ok()) {
		if (result.error().code == migration::ErrorCode::kCapacityExceeded) {
			throw OutOfMemoryException("%s", result.error().message);
		}
		throw InvalidInputException("%s", result.error().message);
	}
	return std::move(result.value());
}

} // namespace domain_detail
} // namespace rocks_storage
} // namespace duckdb
