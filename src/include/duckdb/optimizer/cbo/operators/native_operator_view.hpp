#pragma once

#include "duckdb/optimizer/cbo/base/properties.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include <functional>

namespace duckdb {

class NativeOperatorSnapshot;
class LogicalGet;

//! Only this stop preserves private derivation cursors. Other exceptions discard them.
struct NativeCandidateBudgetExhausted {};

//! Compare a pushed scan with its frozen invocation when the native pass proves the table filters separately.
bool NativeScanInvocationsEqual(const LogicalGet &left, const LogicalGet &right,
                                const std::function<void()> &checkpoint);

//! Equal frozen scan descriptions; callers also preserve the source evaluation occurrence.
bool NativeScansEqual(const LogicalGet &left, const LogicalGet &right, const std::function<void()> &checkpoint);

struct CapturedNativeOperator {
	unique_ptr<NativeOperatorSnapshot> snapshot;
	vector<unique_ptr<LogicalOperator>> children;
};

//! Scalar reads by child and forwarded columns by original output slot.
struct NativeChildStatisticsColumns {
	using Input = pair<idx_t, PropertyColumn>;
	vector<vector<PropertyColumn>> local;
	vector<vector<Input>> forwarded;
};

struct NativeScalarProperties {
	struct StringScanInput {
		ColumnBinding binding;
		bool materializes;
	};

	idx_t node_count = 0;
	idx_t batch_projection_nodes = 0;
	//! Scalar work on each join input before testing residual predicates.
	idx_t left_key_nodes = 0;
	idx_t right_key_nodes = 0;
	//! Direct keys reference a vector once per input batch.
	idx_t left_batch_keys = 0;
	idx_t right_batch_keys = 0;
	//! Bytes per row of owned fixed-width result and intermediate vectors in this projection.
	idx_t fixed_projection_width = 0;
	bool projection_references_only = true;
	bool has_integer_finalize_output = false;
	bool fixed_literals_only = true;
	bool supported_bindings = true;
	bool can_push_order = true;
	bool has_expression_barrier = false;
	//! PhysicalProjection cannot run in parallel when a scalar function requires ordered execution.
	bool requires_ordered_execution = false;
	//! Input columns consumed by byte-dependent functions, once per evaluation occurrence.
	vector<StringScanInput> string_scan_inputs;

	static bool IsBatchProjection(const Expression &expression);
	static NativeScalarProperties Derive(const LogicalOperator &op, const std::function<void()> &checkpoint,
	                                     optional_ptr<vector<ColumnBinding>> used_columns = nullptr);
};

class NativeOperatorSnapshot {
public:
	NativeOperatorSnapshot();
	~NativeOperatorSnapshot();
	NativeOperatorSnapshot(const NativeOperatorSnapshot &) = delete;
	NativeOperatorSnapshot &operator=(const NativeOperatorSnapshot &) = delete;
	NativeOperatorSnapshot(NativeOperatorSnapshot &&) = delete;
	NativeOperatorSnapshot &operator=(NativeOperatorSnapshot &&) = delete;
	static CapturedNativeOperator CaptureOperator(unique_ptr<LogicalOperator> node);
	//! Freeze a detached column-lifetime candidate using its already derived layouts.
	static unique_ptr<NativeOperatorSnapshot>
	CaptureColumnLifetimeOperator(unique_ptr<LogicalOperator> node, vector<ColumnBinding> bindings,
	                              vector<vector<ColumnBinding>> child_bindings,
	                              vector<vector<LogicalType>> child_types);
	static void ValidateSupportedOperator(const LogicalOperator &node);
	enum class ScanBinding : uint8_t { ISOLATED, COPY_ON_WRITE };
	unique_ptr<LogicalOperator> CopyOperatorWithoutChildren(ScanBinding scan_binding = ScanBinding::ISOLATED) const;
	//! Preserve the snapshot metadata when a rule already owns the rewritten expression list.
	unique_ptr<LogicalOperator> CopyOperatorWithExpressions(vector<unique_ptr<Expression>> expressions,
	                                                        vector<unique_ptr<Expression>> groups,
	                                                        ScanBinding scan_binding = ScanBinding::ISOLATED) const;
	const LogicalOperator &GetOperator() const;
	bool MatchesParameters(const NativeOperatorSnapshot &other) const;
	const vector<ColumnBinding> &GetOutputBindings() const;
	const vector<vector<ColumnBinding>> &GetChildOutputBindings() const;
	const vector<vector<LogicalType>> &GetChildOutputTypes() const;
	const NativeScalarProperties &GetScalarProperties(const std::function<void()> &checkpoint) const;
	shared_ptr<const NativeChildStatisticsColumns>
	GetChildStatisticsColumns(const std::function<void()> &checkpoint) const;
	//! Checks only local expressions and effects. Region and scan repeatability remain caller-owned.
	bool IsLocalRewriteSafe(const std::function<bool()> &checkpoint) const;
	bool RequiresSeparateEvaluation() const;

private:
	unique_ptr<LogicalOperator> node;
	vector<ColumnBinding> bindings;
	vector<vector<ColumnBinding>> child_bindings;
	vector<vector<LogicalType>> child_types;
	mutable optional<bool> local_rewrite_safe;
	//! Only fully checked roots of this immutable snapshot can be skipped on resume.
	mutable idx_t checked_roots = 0;
	mutable unique_ptr<vector<reference<const Expression>>> rewrite_roots;
	struct ScalarProgress;
	struct StatisticsProgress;
	mutable unique_ptr<ScalarProgress> scalar_progress;
	mutable unique_ptr<StatisticsProgress> statistics_progress;
	mutable optional<NativeScalarProperties> scalar_properties;
	mutable vector<ColumnBinding> used_columns;
	mutable shared_ptr<const NativeChildStatisticsColumns> statistics_columns;
};

} // namespace duckdb
