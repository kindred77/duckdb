#pragma once

#include "duckdb/rocksdb/storage_domain.hpp"
#include <chrono>

namespace duckdb {
class DatabaseInstance;
namespace rocks_storage {
namespace migration {
class NativeResources;
}
class BaseMaintenanceRegistration;

class BaseMaintenance final : public std::enable_shared_from_this<BaseMaintenance> {
public:
	BaseMaintenance(DatabaseInstance &db, std::shared_ptr<migration::NativeResources> native);
	~BaseMaintenance();
	std::unique_ptr<BaseMaintenanceRegistration> Register(shared_ptr<StorageDomain> domain);

private:
	friend class BaseMaintenanceRegistration;
	struct State;
	std::unique_ptr<State> state;
};

class BaseMaintenanceRegistration final {
public:
	~BaseMaintenanceRegistration();
	void ScheduleMaintenance(TableId table, TabletId tablet, const CompactionOptions &options = {});
	CompactionStats WaitForMaintenance(TableId table, TabletId tablet);
	void StopMaintenance(TableId table, TabletId tablet);
	std::chrono::steady_clock::time_point NextRewriteCheck() const;

private:
	friend class BaseMaintenance;
	struct State;
	explicit BaseMaintenanceRegistration(std::unique_ptr<State> state);
	std::unique_ptr<State> state;
};

} // namespace rocks_storage
} // namespace duckdb
