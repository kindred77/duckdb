#pragma once

#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"

namespace duckdb {
class Binder;
class PhysicalPlan;

enum class CBOAdmission : uint8_t { CLIENT, DIRECT };

struct CostBasedOptimizerOptions {
	idx_t optional_work_limit = 300000;
	SearchEnvironment environment;
	bool enable_pruning = true;
	optional<vector<SearchStage>> stages;
};

struct CostBasedOptimizerStageInfo {
	SearchStageId stage;
	SearchOutcome outcome;
	idx_t optional_work;
	bool had_plan;
	double best_cost;
	vector<bool> exploration_rules;
};

struct CostBasedOptimizerInfo {
	bool had_incumbent = false;
	//! The search call returned; outcome distinguishes complete and limited search.
	bool search_finished = false;
	bool physical_built = false;
	SearchOutcome outcome = SearchOutcome::NO_FEASIBLE_PLAN;
	idx_t logical_candidates = 0;
	idx_t aggregate_candidates = 0;
	idx_t join_candidates = 0;
	idx_t selected_aggregate_alternatives = 0;
	idx_t selected_join_alternatives = 0;
	idx_t groups = 0;
	idx_t expressions = 0;
	idx_t contexts = 0;
	idx_t initial_contexts = 0;
	idx_t pruned_candidates = 0;
	//! Optional work consumed before the stage sequence, included in optional_work.
	idx_t pre_search_work = 0;
	idx_t optional_work = 0;
	idx_t mandatory_work = 0;
	double incumbent_cost = 0;
	double selected_cost = 0;
	double planning_time_ms = 0;
	double native_build_time_ms = 0;
	vector<NativePhysicalImplementation> implementations;
	vector<CostBasedOptimizerStageInfo> stages;
};

//! One native bound tree to one fixed native execution plan.
class CostBasedOptimizer {
public:
	CostBasedOptimizer(Binder &binder, ClientContext &context);
	CostBasedOptimizer(Binder &binder, ClientContext &context, CostBasedOptimizerOptions options);
	CostBasedOptimizer(const CostBasedOptimizer &) = delete;
	CostBasedOptimizer &operator=(const CostBasedOptimizer &) = delete;
	static bool CanOptimize(ClientContext &context, const LogicalOperator &plan, idx_t initial_depth = 0);
	static bool ShouldOptimize(ClientContext &context, const LogicalOperator &plan);
	unique_ptr<PhysicalPlan> Optimize(unique_ptr<LogicalOperator> plan);
	unique_ptr<LogicalOperator> OptimizeLogicalForInspection(unique_ptr<LogicalOperator> plan);
	//! Inspect the completed search while its query-local contexts are still alive.
	using SearchInspection = std::function<void(const Memo &, const SearchEngine &, const CostContext &)>;
	//! Returns the selected nodes for optimizer tests before constructing executable operators.
	cbo::PhysicalPlan OptimizePhysicalSelectionForTesting(unique_ptr<LogicalOperator> plan,
	                                                      const SearchInspection &inspect = {});
	const CostBasedOptimizerInfo &GetInfo() const;

private:
	friend class ClientContext;
	unique_ptr<PhysicalPlan> Optimize(unique_ptr<LogicalOperator> plan, CBOAdmission admission);
	void BeginPlanning(const unique_ptr<LogicalOperator> &plan, CBOAdmission admission);
	cbo::PhysicalPlan SelectPlan(unique_ptr<LogicalOperator> plan, const SearchInspection &inspect,
	                             NativeSelectionPurpose purpose,
	                             optional_ptr<unique_ptr<LogicalOperator>> copy_owner = nullptr);
	cbo::PhysicalPlan SelectStatement(unique_ptr<LogicalOperator> plan, idx_t depth,
	                                  const SearchInspection &inspect = {},
	                                  NativeSelectionPurpose purpose = NativeSelectionPurpose::EXECUTION);
	void CheckCurrent() const;
	void EmitSelectedWarnings(const cbo::PhysicalExpression &node);

private:
	Binder &binder;
	ClientContext &context;
	shared_ptr<const cbo::PublicationSnapshot> publications;
	CostBasedOptimizerOptions options;
	CostBasedOptimizerInfo info;
	bool collect_details = true;
	bool running = false;
	bool failed = false;
	std::function<void()> validate_configuration;
};
} // namespace duckdb
