#pragma once

#include "duckdb/main/client_context_state.hpp"
#include "duckdb/rocksdb/storage_domain.hpp"
#include <map>
#include <thread>

namespace duckdb {
namespace rocks_storage {

class RocksTransaction;
void RegisterRocksStatementPlanning(DBConfig &config);
struct RocksWriteCoordinator;
struct StorageReservation;

class RocksWriteLease {
public:
	RocksWriteLease(shared_ptr<RocksWriteCoordinator> coordinator, ClientContext &context);
	~RocksWriteLease();
	void AddThread(std::thread::id thread);
	void RemoveThread(std::thread::id thread);

private:
	shared_ptr<RocksWriteCoordinator> coordinator;
};

class RocksStatementState final : public ClientContextState {
public:
	explicit RocksStatementState(BufferManager &manager);
	~RocksStatementState() override;
	void Admit(RocksTransaction &transaction, ClientContext &context);
	void Begin(RocksTransaction &transaction, ClientContext &context);
	RebindQueryInfo OnRebindPreparedStatement(ClientContext &context, BindPreparedStatementCallbackInfo &info,
	                                          RebindQueryInfo current_rebind) override;
	shared_ptr<StorageSnapshot> ReadView(const shared_ptr<StorageTransaction> &owner);
	void RefreshReadView(const shared_ptr<StorageTransaction> &owner);
	void StatementEnd(ClientContext &context, optional_ptr<ErrorData> error) override;
	optional_idx TakeCommitDeadline();
	void OnTaskStart(Context &context) override;
	void OnTaskStop(Context &context) override;
	shared_ptr<StorageTransaction> storage;
	mutex lock;

private:
	struct ReadEntry {
		shared_ptr<StorageTransaction> owner;
		shared_ptr<StorageSnapshot> snapshot;
	};
	optional_idx commit_deadline;
	unique_ptr<StorageReservation> read_metadata;
	vector<ReadEntry> reads;
	unique_ptr<RocksWriteLease> writer;
	shared_ptr<StorageTransaction> admitted;
	unique_ptr<StorageReservation> thread_metadata;
	std::map<std::thread::id, idx_t> task_threads;
};

} // namespace rocks_storage
} // namespace duckdb
