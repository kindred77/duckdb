#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/selfevol/kernel/filter.hpp"

namespace duckdb {
namespace selfevol {

//! A join can probe a native directory or select a materialized residual batch.
//! Both views borrow the same version for the lifetime of this scan.
class JoinProbeBinding {
public:
	void Bind(unique_ptr<FilterKernel> lease_p) {
		lease = std::move(lease_p);
	}
	explicit operator bool() const {
		return bool(lease);
	}
	const JoinProbeKernel &Probe() const {
		return *lease;
	}
	const SelectionKernel &Selection() const {
		return *lease;
	}

private:
	unique_ptr<FilterKernel> lease;
};

} // namespace selfevol
} // namespace duckdb
