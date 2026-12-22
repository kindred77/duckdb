#pragma once

#include "duckdb/common/array_ptr.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include <optional>

namespace duckdb {
struct ht_entry_t;
class DataChunk;
class Vector;
struct SelectionVector;
namespace selfevol {

struct FilterChoice {
	idx_t version;
	idx_t abi;
	double relative_cost;
	double setup_work;
	DUCKDB_API std::optional<double> Price(double native_work, double rows, bool unknown) const;
};

//! Finalized native directory, valid only during a synchronous probe.
struct JoinDirectory {
	array_ptr<const ht_entry_t> entries;
	idx_t shift;
	idx_t key_offset;
	optional_ptr<const Vector> number = nullptr;
	idx_t number_offset = 0;
};

class JoinProbeKernel {
public:
	virtual bool ProbeIntegerHeads() const {
		return false;
	}
	virtual bool ExpandDirectDomain() const {
		return true;
	}
	//! With a mapping, domain is the verified prefix length with directory[i] == i + 1. With flags it is the bitmap
	//! domain.
	virtual std::optional<idx_t> TryDirect(const Vector &, array_ptr<const uint64_t>, int32_t, Vector &,
	                                       SelectionVector &, optional_ptr<SelectionVector>,
	                                       std::optional<array_ptr<bool>> flags = std::nullopt,
	                                       idx_t domain = 0) const {
		return std::nullopt;
	}
	virtual std::optional<idx_t> TryHeads(const Vector &, const Vector &, const JoinDirectory &, Vector &,
	                                      SelectionVector &) const {
		return std::nullopt;
	}
	virtual std::optional<idx_t> TryChain(const Vector &, const Vector &, const SelectionVector &, idx_t, idx_t, idx_t,
	                                      SelectionVector &) const {
		return std::nullopt;
	}

protected:
	~JoinProbeKernel() = default;
};

class CountKernel {
public:
	//! When only cardinality survives a constant projection, skip the selection vector.
	virtual std::optional<idx_t> TryCount(const DataChunk &, std::optional<idx_t> = {}) const {
		return std::nullopt;
	}

	virtual ~CountKernel() = default;
};

class ScanKernel {
public:
	//! On success output contains original column indices, in selection order.
	virtual std::optional<idx_t> TryScan(const Vector &, const SelectionVector &, idx_t, SelectionVector &) const {
		return std::nullopt;
	}

protected:
	~ScanKernel() = default;
};

//! A selection consumer never needs count or join entry points.
class SelectionKernel {
public:
	virtual ~SelectionKernel() = default;
	virtual idx_t Id() const = 0;
	virtual const char *Implementation() const = 0;
	virtual std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output) const = 0;
	//! Optional observation of the native boundary comparison after a declined batch.
	virtual void RecordBoundary(idx_t, idx_t, uint64_t) const {
	}
};

//! The binder owns a single lease. Hosts retain only the role they execute.
class FilterKernel : public SelectionKernel, public JoinProbeKernel, public CountKernel, public ScanKernel {};

} // namespace selfevol
} // namespace duckdb
