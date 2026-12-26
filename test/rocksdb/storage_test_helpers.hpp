#pragma once

#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/rocksdb/storage_domain.hpp"
#include "test_helpers.hpp"

#include <array>

namespace duckdb {
namespace rocks_storage {
namespace test_support {
inline constexpr std::array<uint32_t, 2> BOTH {1, 2};
inline constexpr std::array<uint32_t, 1> VALUE_ONLY {2};

inline StorageTableDefinition Definition(bool two_tablets = false) {
	return {{{1, LogicalType::BIGINT, false}, {2, LogicalType::BIGINT, true}},
	        1,
	        two_tablets ? vector<TabletId> {1, 2} : vector<TabletId> {1}};
}

inline void Rows(DataChunk &chunk, Allocator &allocator,
                 std::initializer_list<std::pair<int64_t, std::optional<int64_t>>> rows) {
	chunk.Initialize(allocator, {LogicalType::BIGINT, LogicalType::BIGINT}, MaxValue<idx_t>(rows.size(), 1));
	{
		auto writer = FlatVector::Writer<int64_t>(chunk.data[0], rows.size());
		for (const auto &row : rows) {
			writer.WriteValue(row.first);
		}
	}
	{
		auto writer = FlatVector::Writer<int64_t>(chunk.data[1], rows.size());
		for (const auto &row : rows) {
			if (row.second) {
				writer.WriteValue(*row.second);
			} else {
				writer.WriteNull();
			}
		}
	}
}

inline CommitOutcome Commit(StorageTransaction &transaction) {
	auto prepared = transaction.PrepareCommit();
	const auto result = transaction.Commit(*prepared);
	ValidateCommitOutcome(result);
	return result;
}

// Include shared synopsis cache entries in the baseline before measuring transient memory.
inline void WarmGroupSynopses(StorageDomain &domain, TableId table, TabletId tablet, uint32_t group) {
	StatsOptions options;
	options.collect_synopsis = true;
	options.after_group_id = group - 1;
	options.through_group_id = group;
	REQUIRE(domain.CaptureSnapshot()->GetStats(table, tablet, options).group_count == 1);
}

inline void FlushBase(StorageDomain &domain, TableId table, TabletId tablet = 1, RowGroupId group = 0) {
	const auto groups = group ? vector<RowGroupId> {group} : domain.CaptureSnapshot()->RowGroups(table, tablet);
	if (groups.empty()) {
		return;
	}
	CompactionOptions options;
	options.max_groups = uint32_t(groups.size());
	auto flush = domain.Begin();
	flush->BeginStatement();
	flush->StageBaseFlush(table, tablet, groups, options);
	flush->FinishStatement();
	if (flush->HasWrites()) {
		REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
	} else {
		flush->FinishRead();
	}
}

inline TableId Seed(StorageDomain &domain, bool two_tablets = false) {
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	const auto table = transaction->CreateTable(Definition(two_tablets));
	transaction->FinishStatement();
	REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	return table;
}
} // namespace test_support
} // namespace rocks_storage
} // namespace duckdb
