#pragma once

#include "duckdb/common/typedefs.hpp"
#include <functional>

namespace duckdb {
namespace selfevol {

//! The dispatcher must invoke one arm synchronously. Neither the batch nor its input may escape.
class FilterTrial {
public:
	using Invoke = std::function<idx_t(bool eager)>;
	virtual idx_t RunBatch(idx_t rows, const Invoke &invoke) = 0;
	virtual void Skip() = 0;

protected:
	~FilterTrial() = default;
};

} // namespace selfevol
} // namespace duckdb
