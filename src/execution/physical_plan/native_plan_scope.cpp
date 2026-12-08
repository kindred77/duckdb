#include "duckdb/execution/native_plan_scope.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include <atomic>

namespace duckdb {
namespace {
idx_t NextNativePlanContextId() {
	static std::atomic<idx_t> next {1};
	return next.fetch_add(1, std::memory_order_relaxed);
}

class NativeFrozenPlanContextState : public ClientContextState {
public:
	NativeFrozenPlanContextState() : id(NextNativePlanContextId()) {
	}
	void StatementBegin(ClientContext &) override {
		statement_epoch.fetch_add(1, std::memory_order_relaxed);
	}
	const idx_t id;
	std::atomic<idx_t> statement_epoch {0};
};

NativeFrozenPlanContextState &FrozenPlanContextState(ClientContext &context) {
	return *context.GetContext().GetRegisteredState().GetOrCreate<NativeFrozenPlanContextState>(
	    "duckdb_native_frozen_plan_context");
}
} // namespace

vector<NativeFrozenPlanScope::CatalogStamp> NativeFrozenPlanScope::Catalogs(ClientContext &context,
                                                                            const LogicalOperator &logical) {
	vector<CatalogStamp> result;
	vector<pair<reference<const LogicalOperator>, idx_t>> pending {{logical, 0}};
	idx_t nodes = 0;
	while (!pending.empty()) {
		context.InterruptCheck();
		auto entry = pending.back();
		pending.pop_back();
		if (++nodes > 100000 || entry.second >= 1000) {
			throw InternalException("Frozen native catalog traversal limit exceeded");
		}
		auto &node = entry.first.get();
		if (node.type == LogicalOperatorType::LOGICAL_GET) {
			auto &get = node.Cast<LogicalGet>();
			auto table = get.GetTable();
			if (table) {
				auto &catalog = table->ParentCatalog();
				result.push_back({get.table_index, catalog.GetOid(), table->oid, catalog.GetCatalogVersion(context)});
			}
		}
		for (auto &child : node.children) {
			pending.emplace_back(*child, entry.second + 1);
		}
	}
	return result;
}

NativeFrozenPlanScope::NativeFrozenPlanScope(ClientContext &context, const LogicalOperator &logical)
    : context_id(FrozenPlanContextState(context).id),
      statement_epoch(FrozenPlanContextState(context).statement_epoch.load(std::memory_order_relaxed)),
      transaction_id(0), query_id(0), threads(TaskScheduler::GetScheduler(context).NumberOfThreads()),
      memory_limit(BufferManager::GetBufferManager(context).GetMaxMemory()),
      preserve_order(Settings::Get<PreserveInsertionOrderSetting>(context)),
      default_collation(Settings::Get<DefaultCollationSetting>(context)) {
	if (!context.transaction.HasActiveTransaction()) {
		throw InternalException("Frozen native plan requires an active planning transaction");
	}
	transaction_id = MetaTransaction::Get(context).global_transaction_id;
	query_id = context.transaction.GetActiveQuery();
	catalogs = Catalogs(context, logical);
}

void NativeFrozenPlanScope::ValidateContext(ClientContext &context) const {
	if (FrozenPlanContextState(context).id != context_id ||
	    FrozenPlanContextState(context).statement_epoch.load(std::memory_order_relaxed) != statement_epoch ||
	    !context.transaction.HasActiveTransaction() ||
	    MetaTransaction::Get(context).global_transaction_id != transaction_id ||
	    context.transaction.GetActiveQuery() != query_id ||
	    TaskScheduler::GetScheduler(context).NumberOfThreads() != threads ||
	    BufferManager::GetBufferManager(context).GetMaxMemory() != memory_limit ||
	    Settings::Get<PreserveInsertionOrderSetting>(context) != preserve_order ||
	    Settings::Get<DefaultCollationSetting>(context) != default_collation) {
		throw InternalException("Frozen native plan context changed");
	}
}

void NativeFrozenPlanScope::Validate(ClientContext &context, const LogicalOperator &logical) const {
	ValidateContext(context);
	auto actual = Catalogs(context, logical);
	if (actual.size() != catalogs.size()) {
		throw InternalException("Frozen native source catalogs changed");
	}
	for (idx_t i = 0; i < actual.size(); i++) {
		if (actual[i].table != catalogs[i].table || actual[i].catalog_oid != catalogs[i].catalog_oid ||
		    actual[i].table_oid != catalogs[i].table_oid || actual[i].version != catalogs[i].version) {
			throw InternalException("Frozen native source catalog identity or version changed");
		}
	}
}
} // namespace duckdb
