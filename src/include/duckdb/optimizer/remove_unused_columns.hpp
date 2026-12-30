//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/remove_unused_columns.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/common/column_index.hpp"
#include "duckdb/common/column_index_map.hpp"

#include "duckdb/common/unordered_set.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/optimizer/column_binding_replacer.hpp"

#include <functional>

namespace duckdb {
class Binder;
class BoundColumnRefExpression;
class ClientContext;
class LogicalAggregate;
class LogicalColumnDataGet;
class LogicalRecursiveCTE;
class LogicalSecureView;
class LogicalUnnest;
class Optimizer;

struct ReferencedExtractComponent {
public:
	explicit ReferencedExtractComponent(unique_ptr<Expression> &extract) : extract(extract) {
	}

public:
	//! The extract expression in the chain of extracts (i.e: s.my_field.my_nested_field has 2 components)
	unique_ptr<Expression> &extract;
	//! (Optionally) the cast on top of the extract
	optional_ptr<unique_ptr<Expression>> cast;
};

struct ReferencedStructExtract {
public:
	ReferencedStructExtract(vector<ReferencedExtractComponent> components, idx_t bindings_idx, ColumnIndex &&path)
	    : bindings_idx(bindings_idx), components(std::move(components)), extract_path(std::move(path)) {
	}

public:
	//! The index into the 'bindings' of the ReferencedColumn that is the child of this struct_extract
	idx_t bindings_idx;
	//! The struct extract components, in order from root to leaf
	vector<ReferencedExtractComponent> components;
	//! The ColumnIndex with a path that matches this struct extract
	ColumnIndex extract_path;
};

enum class PushdownExtractSupport : uint8_t { UNCHECKED, DISABLED, ENABLED };

class ReferencedColumn {
public:
	void AddPath(const ColumnIndex &path);

public:
	//! The slots holding the BoundColumnRefExpressions in the operator that reference the same ColumnBinding
	vector<reference<unique_ptr<Expression>>> bindings;
	vector<ReferencedStructExtract> struct_extracts;
	vector<ColumnIndex> child_columns;
	//! Whether we can create a pushdown extract for the children of this column (if any)
	PushdownExtractSupport supports_pushdown_extract = PushdownExtractSupport::UNCHECKED;
	//! Map from extract path to the binding created for it (if pushdown extract)
	column_index_set unique_paths;
};

enum class BaseColumnPrunerMode : uint8_t {
	DEFAULT,
	//! Any child reference disables PUSHDOWN_EXTRACT for the parent column
	DISABLE_PUSHDOWN_EXTRACT
};

struct MaterializedCTEInfo {
public:
	column_binding_map_t<ReferencedColumn> column_references;
	unordered_set<TableIndex> expected_readers;
	unordered_set<TableIndex> seen_readers;
	bool everything_referenced = true;
};

enum class RemoveUnusedColumnsMode : uint8_t { APPLY, ANALYZE, CHECK_EFFECTS };

class BaseColumnPruner : public LogicalOperatorVisitor {
protected:
	void VisitExpression(unique_ptr<Expression> *expression) override;

	unique_ptr<Expression> VisitReplace(BoundColumnRefExpression &expr, unique_ptr<Expression> *expr_ptr) override;
	unique_ptr<Expression> VisitReplace(BoundReferenceExpression &expr, unique_ptr<Expression> *expr_ptr) override;

protected:
	//! Add a reference to the column in its entirety - col holds a BoundColumnRefExpression
	void AddBinding(unique_ptr<Expression> &col);
	//! Add a reference to a sub-section of the column
	void AddBinding(unique_ptr<Expression> &col, ColumnIndex child_column);
	//! Add a reference to a sub-section of the column used in a struct extract, with the parent expression
	void AddBinding(unique_ptr<Expression> &col, ColumnIndex child_column,
	                const vector<ReferencedExtractComponent> &parent);
	//! Perform a replacement of the ColumnBinding, iterating over all the currently found column references and
	//! replacing the bindings
	//! ret: The amount of bindings created
	idx_t ReplaceBinding(ColumnBinding current_binding, ColumnBinding new_binding);

	bool HandleExtractExpression(unique_ptr<Expression> *expression,
	                             optional_ptr<unique_ptr<Expression>> cast_expression = nullptr);

	bool HandleStructExtract(unique_ptr<Expression> &expr, optional_ptr<unique_ptr<Expression>> &colref,
	                         reference<ColumnIndex> &path_ref, vector<ReferencedExtractComponent> &expressions);
	bool HandleVariantExtract(unique_ptr<Expression> &expr, optional_ptr<unique_ptr<Expression>> &colref,
	                          reference<ColumnIndex> &path_ref, vector<ReferencedExtractComponent> &expressions);
	bool HandleExtractRecursive(unique_ptr<Expression> &expr, optional_ptr<unique_ptr<Expression>> &colref,
	                            reference<ColumnIndex> &path_ref, vector<ReferencedExtractComponent> &expressions);
	void SetMode(BaseColumnPrunerMode mode);
	BaseColumnPrunerMode GetMode() const;

private:
	void MergeChildColumns(vector<ColumnIndex> &current_child_columns, ColumnIndex &new_child_column);

protected:
	//! The map of column references
	column_binding_map_t<ReferencedColumn> column_references;

private:
	//! The current mode of the pruner, enables/disables certain behaviors
	BaseColumnPrunerMode mode = BaseColumnPrunerMode::DEFAULT;
};

//! The RemoveUnusedColumns optimizer traverses the logical operator tree and removes any columns that are not required
class RemoveUnusedColumns : public BaseColumnPruner {
	friend class AggregateOutputPruner;

public:
	explicit RemoveUnusedColumns(Optimizer &optimizer, std::function<void()> checkpoint = {},
	                             optional_ptr<const unordered_set<TableIndex>> preserved = nullptr);
	RemoveUnusedColumns(RemoveUnusedColumns &parent, bool is_root);

	//! An extra evaluation can raise an error or change volatile state.
	static bool HasObservableEffects(const Expression &expr);
	//! Check for unused outputs with these effects without changing bindings.
	static bool HasUnusedOutputWithEffects(Optimizer &optimizer, unique_ptr<LogicalOperator> &plan,
	                                       std::function<void()> checkpoint);

	//! Register an additional input needed by a potential reader before pruning the producer.
	void PreserveCTEColumn(TableIndex producer, ColumnBinding reader_column);

	void VisitOperator(unique_ptr<LogicalOperator> &op) override;

private:
	Optimizer &optimizer;
	Binder &binder;
	ClientContext &context;
	//! Whether or not all the columns are referenced. This happens in the case of the root expression (because the
	//! output implicitly refers all the columns below it)
	bool everything_referenced;
	bool allow_missing_cte_references = false;
	RemoveUnusedColumnsMode mode = RemoveUnusedColumnsMode::APPLY;
	bool unused_output_has_effects = false;

	RemoveUnusedColumns &root;
	optional_ptr<const unordered_set<TableIndex>> preserved;
	std::function<void()> checkpoint;
	unique_ptr<unordered_map<TableIndex, MaterializedCTEInfo>> root_cte_map;
	column_binding_map_t<vector<ColumnBinding>> projection_map_replacements;
	struct PrunedViewColumn {
		ColumnBinding binding;
		//! Expression over the previous binding; nullptr for a rename.
		unique_ptr<Expression> expression;
	};
	vector<reference<LogicalSecureView>> active_secure_views;
	column_binding_map_t<vector<PrunedViewColumn>> secure_view_replacements;

private:
	void Checkpoint() const;
	void VisitExpression(unique_ptr<Expression> *expression) override;
	struct PruneProgress {
		idx_t next = 0;
		idx_t retained = 0;
		idx_t output = 0;
	};
	template <class T>
	void ClearUnusedExpressions(vector<T> &list, TableIndex table_idx, bool replace = true,
	                            optional_ptr<PruneProgress> progress = nullptr);
	void PruneAggregate(LogicalAggregate &aggr, optional_ptr<PruneProgress> progress = nullptr);
	void PruneProjection(LogicalProjection &proj, optional_ptr<PruneProgress> progress = nullptr);
	void RecordSecureViewReplacement(ColumnBinding old_binding, ColumnBinding new_binding,
	                                 unique_ptr<Expression> expression = nullptr);
	void ApplySecureViewReplacements();
	void RemoveColumnsFromLogicalColumnDataGet(LogicalColumnDataGet &get);
	void RemoveColumnsFromLogicalGet(LogicalGet &get, unique_ptr<LogicalOperator> &op_ref);
	void VisitSecureView(LogicalSecureView &view);
	//! Marks the expressions of the UNNEST that cannot be removed without changing its row count as referenced
	void MarkRequiredUnnestExpressions(LogicalUnnest &unnest);
	void CheckPushdownExtract(LogicalOperator &op, bool preserve_effects = false);
	void RewriteExpressions(LogicalProjection &proj, idx_t expression_count);
	void GatherRecursiveDependencies(unique_ptr<LogicalOperator> &bottom, TableIndex cte_index,
	                                 const unordered_set<ProjectionIndex> &required_columns,
	                                 unordered_set<ProjectionIndex> &recursive_dependencies);
	bool ComputeRecursiveRequiredColumns(LogicalRecursiveCTE &rec, unordered_set<ProjectionIndex> &required_columns);
	void ApplyRecursiveProjections(LogicalRecursiveCTE &rec, const unordered_set<ProjectionIndex> &required_columns);
	vector<ReplacementBinding> RewriteRecursiveCTEReferences(LogicalRecursiveCTE &rec,
	                                                         const unordered_set<ProjectionIndex> &required_columns);
	bool TryPruneRecursiveCTE(LogicalRecursiveCTE &rec);
	void VisitPrunableChildren(LogicalOperator &op);
	void WritePushdownExtractColumns(
	    ReferencedColumn &col,
	    const std::function<ProjectionIndex(const ColumnIndex &new_index, optional_ptr<const LogicalType> cast_type)>
	        &callback);
	unordered_map<TableIndex, MaterializedCTEInfo> &GetCTEMap();
	optional_ptr<unordered_map<TableIndex, MaterializedCTEInfo>> TryGetCTEMap();
};

//! One private projection/filter chain above an aggregate with a frozen input.
class AggregateOutputPruner final : public RemoveUnusedColumns {
public:
	AggregateOutputPruner(Optimizer &optimizer, LogicalOperator &plan, std::function<void()> checkpoint);
	bool Prune();

private:
	void VisitExpression(unique_ptr<Expression> *expression) override;
	void PruneNode();

private:
	optional_ptr<LogicalOperator> current;
	idx_t before = 0;
	idx_t after = 0;
	bool entered = false;
	bool prepared = false;
	PruneProgress columns;
	vector<reference<unique_ptr<Expression>>> pending;
	vector<pair<reference<LogicalOperator>, vector<ColumnBinding>>> filters;
};

class ColumnReferenceExtractor : public BaseColumnPruner {
public:
	static column_binding_map_t<ReferencedColumn> GetReferences(unique_ptr<Expression> *expression) {
		ColumnReferenceExtractor extractor;
		extractor.VisitExpression(expression);
		return extractor.column_references;
	}
};

class CTERefPruner : public LogicalOperatorVisitor {
public:
	CTERefPruner(const TableIndex table_index, const unordered_set<ProjectionIndex> &referenced_columns);

	void VisitOperator(LogicalOperator &op) override;

private:
	const TableIndex cte_index;
	const unordered_set<ProjectionIndex> &referenced_columns;
	column_binding_map_t<vector<ColumnBinding>> projection_map_replacements;

public:
	vector<ReplacementBinding> binding_replacements;
};

} // namespace duckdb
