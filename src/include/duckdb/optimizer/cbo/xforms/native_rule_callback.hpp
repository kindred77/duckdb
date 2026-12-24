#pragma once

#include "duckdb/common/exception.hpp"
#include "duckdb/optimizer/cbo/search/memo.hpp"
#include "duckdb/optimizer/cbo/search/search_scheduler.hpp"

namespace duckdb {

//! Rule callbacks may stage candidates, but only the sink can publish them after matching.
template <class CALLBACK>
bool InvokeNativeRuleCallback(const Memo &memo, const CALLBACK &callback) {
	const auto version = memo.GetVersion();
	const auto revision = memo.GetRevision();
	const auto count = memo.GetExpressionCount();
	auto verify = [&]() {
		if (memo.GetVersion() != version || memo.GetRevision() != revision || memo.GetExpressionCount() != count) {
			throw InternalException("Memo changed during native rule matching");
		}
	};
	bool result;
	try {
		result = callback();
	} catch (const SearchBudget::WorkLimitReached &) {
		verify();
		throw;
	}
	verify();
	return result;
}

} // namespace duckdb
