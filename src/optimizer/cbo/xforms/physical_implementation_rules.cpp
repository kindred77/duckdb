#include "../engine/recursive_probe.hpp"
#include "duckdb/execution/top_n_bucket.hpp"
#include "../metadata/cost_metadata.hpp"
#include "join_rules.hpp"
#include "duckdb/optimizer/cbo/operators/physical_scope.hpp"
#include "duckdb/optimizer/cbo/operators/physical_multi.hpp"
#include "duckdb/optimizer/cbo/operators/physical_pipeline.hpp"
#include "duckdb/optimizer/cbo/operators/physical_access.hpp"
#include "duckdb/optimizer/cbo/operators/published.hpp"
#include "duckdb/optimizer/cbo/operators/physical_blocking.hpp"
#include "duckdb/optimizer/cbo/operators/physical_join.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "duckdb/planner/operator/logical_pivot.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/optimizer/cbo/operators/native_relational.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/planner/operator/logical_top_key_filter.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_sample.hpp"
#include "duckdb/planner/operator/logical_explain.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/optimizer/cbo/operators/native_family.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/list.hpp"
namespace duckdb {

NativePhysicalImplementation NativeImplementation(PhysicalOperatorId family) {
	auto definition = DefaultImplementationRules().FindFamily(family);
	if (!definition || !definition->native) {
		throw InternalException("Unknown native operator family");
	}
	return definition->native->implementation;
}

namespace {

template <class OP>
void RegisterPhysicalRule(NativeRuleRegistry &registry, string name, NativePhysicalImplementation implementation,
                          MemoPattern pattern, std::function<bool(const LogicalOperator &, idx_t)> legal,
                          PhysicalOperatorId family = PhysicalOperatorId(),
                          cbo::NativeFamilyDefinition::Rejection reject = {},
                          cbo::ImplementationRule::ChildPredicate child = {}) {
	cbo::ImplementationRule rule;
	rule.name = std::move(name);
	rule.family = family.IsValid() ? family : NativeFamily(implementation);
	rule.pattern = std::move(pattern);
	if constexpr (std::is_same<OP, cbo::PhysicalRecursiveKeyJoin>::value) {
		rule.eligible = [](const cbo::CostMetadata &metadata, GroupExpressionId expression, NativeCandidateWork &work) {
			return metadata.statistics.HasRecursiveCTE() && bool(cbo::MatchRecursiveKeys(metadata, expression, work));
		};
	} else if constexpr (std::is_same<OP, cbo::PhysicalIEJoin>::value) {
		rule.eligible = [](const cbo::CostMetadata &metadata, GroupExpressionId, NativeCandidateWork &) {
			return !metadata.statistics.HasRecursiveCTE();
		};
	}
	rule.first_input = std::move(child);
	rule.requires_staged_input = std::is_same<OP, cbo::PhysicalStagedFilter>::value;
	rule.definition = make_shared_ptr<const cbo::NativeFamilyDefinition>(implementation, std::move(reject));
	rule.legal = std::move(legal);
	rule.standalone = !family.IsValid() && implementation != NativePhysicalImplementation::RECURSIVE_KEY_JOIN &&
	                  implementation != NativePhysicalImplementation::STAGED_FILTER;
	if (rule.standalone && !rule.definition->reject) {
		rule.preflight = [implementation](const LogicalOperator &op, idx_t count) {
			return NativeAdmission::IsSupported(op, implementation, count);
		};
	}
	rule.generate = [family = rule.family](const Memo &memo, const MemoBinding &binding,
	                                       idx_t) -> cbo::ImplementationResult {
		const auto expression = binding.expression;
		ImplementationTemplate result;
		result.physical.op = make_shared_ptr<OP>(family, memo.GetLogicalExpressionIdentity(expression),
		                                         memo.GetOperatorSnapshotOwner(expression));
		result.children = memo.GetChildGroups(expression);
		return {std::move(result), false};
	};
	registry.RegisterBuiltin(std::move(rule));
}

template <class OP, class LOGICAL>
void RegisterShapeRule(NativeRuleRegistry &registry, string name, NativePhysicalImplementation implementation,
                       idx_t arity) {
	auto pattern = MemoPattern::CreateOperatorPattern(LOGICAL::TYPE,
	                                                  vector<MemoPattern>(arity, MemoPattern::CreateGroupPattern()));
	auto reject = [arity](const LogicalOperator &op, idx_t count) -> const char * {
		if (op.type != LOGICAL::TYPE || count != arity) {
			return "Native physical implementation does not match logical operator";
		}
		if constexpr (std::is_same<OP, cbo::PhysicalTableInOut>::value) {
			auto &get = op.Cast<LogicalGet>();
			if (!get.function.in_out_function || (!get.projected_input.empty() && get.function.in_out_function_final)) {
				return "Native table-in-out requires an input callback and a supported finalize layout";
			}
		}
		if constexpr (LOGICAL::TYPE == LogicalTopKeyFilter::TYPE) {
			auto &filter = op.Cast<LogicalTopKeyFilter>();
			if (filter.orders.empty() || !filter.limit) {
				return "Native physical TopKey requires keys and a nonzero key capacity";
			}
		}

		if constexpr (LOGICAL::TYPE == LogicalTopN::TYPE) {
			auto &topn = op.Cast<LogicalTopN>();
			if (topn.orders.empty() || topn.limit > std::numeric_limits<idx_t>::max() - topn.offset) {
				return "Native physical TopN recipe requires sort keys and a non-overflowing heap size";
			}
		}
		if constexpr (LOGICAL::TYPE == LogicalLimit::TYPE) {
			const auto type = op.Cast<LogicalLimit>().limit_val.Type();
			if (type == LimitNodeType::CONSTANT_PERCENTAGE || type == LimitNodeType::EXPRESSION_PERCENTAGE) {
				return "Native physical streaming limit recipe does not support percentage";
			}
		}
		return nullptr;
	};
	auto legal = [reject](const LogicalOperator &op, idx_t count) {
		if (reject(op, count)) {
			return false;
		}
		if constexpr (std::is_same<OP, cbo::PhysicalLookupScan>::value ||
		              std::is_same<OP, cbo::PhysicalStagedScan>::value) {
			return OP::Supports(op.Cast<LogicalGet>());
		}
		return true;
	};
	cbo::ImplementationRule::ChildPredicate child;
	if constexpr (std::is_same<OP, cbo::PhysicalRuntimeValues>::value) {
		child = [](const LogicalOperator &op, const LogicalOperator &input) {
			auto &values = op.Cast<LogicalExpressionGet>();
			if (input.type != LogicalDummyScan::TYPE) {
				return true;
			}
			// Foldable expressions can move to execution only if the entire matrix is literal.
			bool literals = true;
			for (auto &row : values.expressions) {
				for (auto &entry : row) {
					if (entry->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
						continue;
					}
					if (!entry->IsFoldable()) {
						return true;
					}
					literals = false;
				}
			}
			return literals;
		};
	}
	RegisterPhysicalRule<OP>(registry, std::move(name), implementation, std::move(pattern), std::move(legal),
	                         PhysicalOperatorId(), std::move(reject), std::move(child));
}

template <class OP>
void RegisterAsOf(NativeRuleRegistry &registry, string name, NativePhysicalImplementation implementation) {
	auto reject = [implementation](const LogicalOperator &op, idx_t count) {
		return cbo::RejectAsOf(op, count, implementation);
	};
	auto pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_ASOF_JOIN,
	                                                  vector<MemoPattern>(2, MemoPattern::CreateGroupPattern()));
	RegisterPhysicalRule<OP>(
	    registry, std::move(name), implementation, std::move(pattern),
	    [reject](const LogicalOperator &op, idx_t count) { return !reject(op, count); }, PhysicalOperatorId(), reject);
}
template <class OP>
void RegisterComparison(NativeRuleRegistry &registry, string name, NativePhysicalImplementation implementation,
                        LogicalOperatorType root = LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
	auto pattern = MemoPattern::CreateOperatorPattern(root, vector<MemoPattern>(2, MemoPattern::CreateGroupPattern()));
	auto reject = [implementation](const LogicalOperator &op, idx_t count) {
		return cbo::RejectComparison(op, count, implementation);
	};
	RegisterPhysicalRule<OP>(
	    registry, std::move(name), implementation, std::move(pattern),
	    [reject](const LogicalOperator &op, idx_t count) { return !reject(op, count); }, PhysicalOperatorId(), reject);
}
template <class OP>
void RegisterAggregate(NativeRuleRegistry &registry, string name, NativePhysicalImplementation implementation) {
	const bool scalar = implementation == NativePhysicalImplementation::UNGROUPED_AGGREGATE;
	auto reject = [scalar](const LogicalOperator &op, idx_t count) -> const char * {
		if (op.type != LogicalAggregate::TYPE || count != 1) {
			return "Native physical implementation does not match logical operator";
		}
		auto &aggregate = op.Cast<LogicalAggregate>();
		auto ungrouped = aggregate.groups.empty() && aggregate.grouping_sets.size() <= 1;
		if (ungrouped != scalar) {
			return "Native physical aggregate implementation does not match grouping";
		}
		return nullptr;
	};
	auto pattern = MemoPattern::CreateOperatorPattern(LogicalAggregate::TYPE, {MemoPattern::CreateGroupPattern()});
	RegisterPhysicalRule<OP>(
	    registry, std::move(name), implementation, std::move(pattern),
	    [reject](const LogicalOperator &op, idx_t count) { return !reject(op, count); }, PhysicalOperatorId(), reject);
}

template <CostOperation OP>
void RegisterSet(NativeRuleRegistry &registry, string name, NativePhysicalImplementation implementation,
                 LogicalOperatorType root, bool all) {
	auto reject = [root, all](const LogicalOperator &op, idx_t child_count) -> const char * {
		if (op.type != root || (root != LogicalOperatorType::LOGICAL_UNION && child_count != 2)) {
			return "Native physical implementation does not match logical operator";
		}
		auto &setop = op.Cast<LogicalSetOperation>();

		if (child_count < 2 || !setop.column_count || (!op.types.empty() && setop.column_count != op.types.size()) ||
		    setop.setop_all != all || setop.correlated_column_count > setop.column_count ||
		    (!setop.comparison_types.empty() && setop.comparison_types.size() != setop.column_count)) {
			return "Native set operation recipe has invalid arity, layout or semantics";
		}
		return nullptr;
	};
	auto leaf = MemoPattern::CreateGroupPattern();
	auto pattern = root == LogicalOperatorType::LOGICAL_UNION ? MemoPattern::CreateVariadicPattern(root, {leaf}, 0, 2)
	                                                          : MemoPattern::CreateOperatorPattern(root, {leaf, leaf});
	RegisterPhysicalRule<cbo::PhysicalSetOperation<OP>>(
	    registry, std::move(name), implementation, std::move(pattern),
	    [reject](const LogicalOperator &op, idx_t count) { return !reject(op, count); }, PhysicalOperatorId(), reject);
}

static void RegisterSampleRule(NativeRuleRegistry &registry, bool pushed) {
	cbo::ImplementationRule rule;
	rule.name = pushed ? "SampleToScan" : "SampleToOperator";
	const auto implementation =
	    pushed ? NativePhysicalImplementation::SAMPLE_SCAN : NativePhysicalImplementation::SAMPLE;
	rule.family = NativeFamily(implementation);
	rule.additional_families.push_back(OrderedSampleFamily(implementation));
	auto reject = [pushed](const LogicalOperator &op, idx_t count) -> const char * {
		if (op.type != LogicalSample::TYPE || count != 1) {
			return "Native physical implementation does not match logical operator";
		}
		auto &sample = op.Cast<LogicalSample>();
		if (!sample.sample_options || sample.sample_options->method == SampleMethod::INVALID ||
		    (sample.sample_options->method == SampleMethod::BERNOULLI_SAMPLE &&
		     !sample.sample_options->is_percentage)) {
			return "Native physical SAMPLE requires valid options";
		}
		if (pushed && sample.sample_options->method != SampleMethod::SYSTEM_SAMPLE) {
			return "Native sampling scan requires SYSTEM sampling";
		}
		return nullptr;
	};
	rule.definition = make_shared_ptr<const cbo::NativeFamilyDefinition>(implementation, reject);
	rule.legal = [reject](const LogicalOperator &op, idx_t count) {
		return !reject(op, count);
	};
	rule.standalone = true;
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalSample::TYPE, {MemoPattern::CreateGroupPattern()});
	rule.generate = [implementation, pushed](const Memo &memo, const MemoBinding &binding,
	                                         idx_t position) -> cbo::ImplementationResult {
		const bool ordered = position == 1;
		const auto family = ordered ? OrderedSampleFamily(implementation) : NativeFamily(implementation);
		const auto expression = binding.expression;
		ImplementationTemplate result;
		result.physical.op =
		    make_shared_ptr<cbo::PhysicalSample>(family, memo.GetLogicalExpressionIdentity(expression),
		                                         memo.GetOperatorSnapshotOwner(expression), pushed, ordered);
		result.children = memo.GetChildGroups(expression);
		return {std::move(result), !ordered};
	};
	registry.RegisterBuiltin(std::move(rule));
}

static void RegisterColumnDataRule(NativeRuleRegistry &registry) {
	cbo::ImplementationRule rule;
	rule.standalone = true;
	rule.name = "ColumnDataToScan";
	rule.preflight = [](const LogicalOperator &op, idx_t count) {
		return op.type != LogicalExpressionGet::TYPE &&
		       NativeAdmission::IsSupported(op, NativePhysicalImplementation::COLUMN_DATA_SCAN, count);
	};
	auto reject = [](const LogicalOperator &op, idx_t count) -> const char * {
		if (!((op.type == LogicalExpressionGet::TYPE && count == 1) ||
		      (!count && (op.type == LogicalCTERef::TYPE || op.type == LogicalColumnDataGet::TYPE)))) {
			return "Native physical implementation does not match logical operator";
		}
		if (op.type == LogicalCTERef::TYPE) {
			auto &reference = op.Cast<LogicalCTERef>();
			if (reference.chunk_types.empty() || reference.correlated_columns > reference.chunk_types.size()) {
				return "Native CTE scan requires a reference with a valid layout";
			}
		}
		return nullptr;
	};
	rule.definition =
	    make_shared_ptr<const cbo::NativeFamilyDefinition>(NativePhysicalImplementation::COLUMN_DATA_SCAN, reject);
	rule.first_input = [](const LogicalOperator &, const LogicalOperator &input) {
		return input.type == LogicalDummyScan::TYPE;
	};
	rule.family = NativeFamily(NativePhysicalImplementation::COLUMN_DATA_SCAN);
	rule.pattern = MemoPattern::CreateGroupPattern();
	rule.legal = [](const LogicalOperator &op, idx_t arity) {
		return (!arity && (op.type == LogicalColumnDataGet::TYPE || op.type == LogicalCTERef::TYPE)) ||
		       (arity == 1 && op.type == LogicalExpressionGet::TYPE && op.Cast<LogicalExpressionGet>().IsFoldable());
	};
	rule.generate = [family = rule.family](const Memo &memo, const MemoBinding &binding,
	                                       idx_t) -> cbo::ImplementationResult {
		const auto expression = binding.expression;
		ImplementationTemplate result;
		auto identity = memo.GetLogicalExpressionIdentity(expression);
		const auto &parameters = memo.GetOperatorSnapshotOwner(expression);
		switch (parameters->GetOperator().type) {
		case LogicalColumnDataGet::TYPE:
			result.physical.op = make_shared_ptr<cbo::PhysicalColumnScan>(family, identity, parameters);
			break;
		case LogicalCTERef::TYPE:
			result.physical.op = make_shared_ptr<cbo::PhysicalCTEReference>(family, identity, parameters);
			break;
		case LogicalExpressionGet::TYPE:
			result.physical.op = make_shared_ptr<cbo::PhysicalFoldedValues>(family, identity, parameters);
			break;
		default:
			throw InternalException("Invalid column data scan source");
		}
		result.children = memo.GetChildGroups(expression);
		return {std::move(result), false};
	};
	registry.RegisterBuiltin(std::move(rule));
}

} // namespace
void RegisterNativeImplementationRules(NativeRuleRegistry &registry) {
	RegisterShapeRule<cbo::PhysicalScan, LogicalGet>(registry, "GetToScan", NativePhysicalImplementation::TABLE_SCAN,
	                                                 0);
	RegisterShapeRule<cbo::PhysicalFilter, LogicalFilter>(registry, "FilterToFilter",
	                                                      NativePhysicalImplementation::FILTER, 1);
	RegisterShapeRule<cbo::PhysicalProjection, LogicalProjection>(registry, "ProjectToProjection",
	                                                              NativePhysicalImplementation::PROJECTION, 1);
	RegisterComparison<cbo::PhysicalHashJoin>(registry, "ComparisonToHashJoin",
	                                          NativePhysicalImplementation::HASH_JOIN);
	RegisterComparison<cbo::PhysicalNestedLoopJoin>(registry, "ComparisonToNestedLoopJoin",
	                                                NativePhysicalImplementation::NESTED_LOOP_JOIN);
	using Impl = NativePhysicalImplementation;
	using Logical = LogicalOperatorType;
	auto binary = [](Logical root) {
		return MemoPattern::CreateOperatorPattern(root, vector<MemoPattern>(2, MemoPattern::CreateGroupPattern()));
	};
	RegisterPhysicalRule<cbo::PhysicalAdaptiveCTE>(registry, "CTEToAdaptive", Impl::MATERIALIZED_CTE,
	                                               binary(Logical::LOGICAL_MATERIALIZED_CTE),
	                                               [](const LogicalOperator &, idx_t) { return true; });
	RegisterPhysicalRule<cbo::PhysicalMaterializedCTE>(
	    registry, "CTEToMaterialized", Impl::MATERIALIZED_CTE, binary(Logical::LOGICAL_MATERIALIZED_CTE),
	    [](const LogicalOperator &, idx_t) { return true; }, PhysicalOperatorId(native_family::MATERIALIZED));
	RegisterPhysicalRule<cbo::PhysicalCTE<LogicalRecursiveCTE, CostOperation::RECURSIVE_UNION_ALL>>(
	    registry, "RecursiveToUnionAll", Impl::RECURSIVE_UNION_ALL, binary(Logical::LOGICAL_RECURSIVE_CTE),
	    [](const LogicalOperator &op, idx_t) { return op.Cast<LogicalRecursiveCTE>().union_all; });
	RegisterPhysicalRule<cbo::PhysicalCTE<LogicalRecursiveCTE, CostOperation::RECURSIVE_UNION>>(
	    registry, "RecursiveToUnion", Impl::RECURSIVE_UNION, binary(Logical::LOGICAL_RECURSIVE_CTE),
	    [](const LogicalOperator &op, idx_t) { return !op.Cast<LogicalRecursiveCTE>().union_all; });
	RegisterComparison<cbo::PhysicalDelimJoin>(registry, "DelimToHash", Impl::DELIM_HASH_JOIN,
	                                           Logical::LOGICAL_DELIM_JOIN);
	RegisterShapeRule<cbo::PhysicalDelimScan, LogicalDelimGet>(registry, "DelimGetToScan", Impl::DELIM_SCAN, 0);
	RegisterComparison<cbo::PhysicalPiecewiseMergeJoin>(registry, "ComparisonToPiecewiseMerge",
	                                                    Impl::PIECEWISE_MERGE_JOIN);
	RegisterComparison<cbo::PhysicalIEJoin>(registry, "ComparisonToIEJoin", Impl::IE_JOIN);
	RegisterPhysicalRule<cbo::PhysicalBlockwiseJoin>(
	    registry, "JoinToBlockwise", Impl::BLOCKWISE_NL_JOIN, MemoPattern::CreateGroupPattern(),
	    [](const LogicalOperator &op, idx_t count) {
		    return !cbo::RejectBlockwise(op, count) &&
		           (op.type == Logical::LOGICAL_ANY_JOIN || (cbo::RejectComparison(op, count, Impl::NESTED_LOOP_JOIN) &&
		                                                     cbo::RejectComparison(op, count, Impl::HASH_JOIN)));
	    },
	    PhysicalOperatorId(), cbo::RejectBlockwise);
	RegisterComparison<cbo::PhysicalRecursiveKeyJoin>(registry, "ComparisonToRecursiveKey", Impl::RECURSIVE_KEY_JOIN);
	RegisterAsOf<cbo::PhysicalAsOfJoin>(registry, "AsOfToSorted", Impl::ASOF_JOIN);
	RegisterAsOf<cbo::PhysicalAsOfLoopJoin>(registry, "AsOfToLoop", Impl::ASOF_LOOP_JOIN);
	RegisterShapeRule<cbo::PhysicalPositionalScan, LogicalPositionalJoin>(registry, "PositionalToScan",
	                                                                      Impl::POSITIONAL_SCAN, 2);
	RegisterShapeRule<cbo::PhysicalPositionalJoin, LogicalPositionalJoin>(registry, "PositionalToJoin",
	                                                                      Impl::POSITIONAL_JOIN, 2);
	RegisterShapeRule<cbo::PhysicalCrossProduct, LogicalCrossProduct>(registry, "CrossToProduct", Impl::CROSS_PRODUCT,
	                                                                  2);
	RegisterAggregate<cbo::PhysicalLimitedDistinct>(registry, "AggregateToLimitedDistinct", Impl::LIMITED_DISTINCT);
	RegisterAggregate<cbo::PhysicalHashAggregate>(registry, "AggregateToHashAggregate", Impl::HASH_AGGREGATE);
	RegisterAggregate<cbo::PhysicalUngroupedAggregate>(registry, "AggregateToUngroupedAggregate",
	                                                   Impl::UNGROUPED_AGGREGATE);
	RegisterAggregate<cbo::PhysicalPerfectHashAggregate>(registry, "AggregateToPerfectHashAggregate",
	                                                     Impl::PERFECT_HASH_AGGREGATE);
	RegisterAggregate<cbo::PhysicalPartitionedAggregate>(registry, "AggregateToPartitionedAggregate",
	                                                     Impl::PARTITIONED_AGGREGATE);
	RegisterSet<CostOperation::UNION_ALL>(registry, "UnionToAll", Impl::UNION_ALL, Logical::LOGICAL_UNION, true);
	RegisterSet<CostOperation::UNION_DISTINCT>(registry, "UnionToDistinct", Impl::UNION_DISTINCT,
	                                           Logical::LOGICAL_UNION, false);
	RegisterSet<CostOperation::EXCEPT_ALL>(registry, "ExceptToAll", Impl::EXCEPT_ALL, Logical::LOGICAL_EXCEPT, true);
	RegisterSet<CostOperation::EXCEPT_DISTINCT>(registry, "ExceptToDistinct", Impl::EXCEPT_DISTINCT,
	                                            Logical::LOGICAL_EXCEPT, false);
	RegisterSet<CostOperation::INTERSECT_ALL>(registry, "IntersectToAll", Impl::INTERSECT_ALL,
	                                          Logical::LOGICAL_INTERSECT, true);
	RegisterSet<CostOperation::INTERSECT_DISTINCT>(registry, "IntersectToDistinct", Impl::INTERSECT_DISTINCT,
	                                               Logical::LOGICAL_INTERSECT, false);
	RegisterShapeRule<cbo::PhysicalStagedScan, LogicalGet>(registry, "GetToStagedScan",
	                                                       NativePhysicalImplementation::STAGED_TABLE_SCAN, 0);
	RegisterShapeRule<cbo::PhysicalLookupScan, LogicalGet>(registry, "GetToLookupScan",
	                                                       NativePhysicalImplementation::LOOKUP_TABLE_SCAN, 0);
	RegisterShapeRule<cbo::PhysicalDummyScan, LogicalDummyScan>(registry, "DummyScanToDummyScan",
	                                                            NativePhysicalImplementation::DUMMY_SCAN, 0);
	RegisterShapeRule<cbo::PhysicalEmptyResult, LogicalEmptyResult>(registry, "EmptyResultToEmptyResult",
	                                                                NativePhysicalImplementation::EMPTY_RESULT, 0);
	RegisterShapeRule<cbo::PhysicalStagedFilter, LogicalFilter>(registry, "FilterToStagedFilter",
	                                                            NativePhysicalImplementation::STAGED_FILTER, 1);
	RegisterShapeRule<cbo::PhysicalOrder, LogicalOrder>(registry, "OrderToOrder", NativePhysicalImplementation::ORDER,
	                                                    1);
	RegisterShapeRule<cbo::PhysicalTopN, LogicalTopN>(registry, "TopNToTopN", NativePhysicalImplementation::TOP_N, 1);
	RegisterPhysicalRule<cbo::PhysicalBucketTopN>(
	    registry, "TopNToBucketTopN", NativePhysicalImplementation::TOP_N,
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_TOP_N, {MemoPattern::CreateGroupPattern()}),
	    [](const LogicalOperator &op, idx_t arity) {
		    const auto &top = op.Cast<LogicalTopN>();
		    const auto count = top.orders.size();
		    if (arity != 1 || count < 2 || count > 3 || top.types.size() != count ||
		        top.offset < STANDARD_VECTOR_SIZE || !top.limit ||
		        top.limit > NumericLimits<idx_t>::Maximum() - top.offset) {
			    return false;
		    }
		    for (idx_t i = 0; i < count; i++) {
			    const auto &order = top.orders[i];
			    if (!TopNBucket::Supports(order.expression->GetReturnType()) ||
			        order.expression->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
			        order.expression->Cast<BoundColumnRefExpression>().Depth() ||
			        (order.type != OrderType::ASCENDING && order.type != OrderType::DESCENDING) ||
			        (order.null_order != OrderByNullType::NULLS_FIRST &&
			         order.null_order != OrderByNullType::NULLS_LAST)) {
				    return false;
			    }
			    const auto binding = order.expression->Cast<BoundColumnRefExpression>().Binding();
			    for (idx_t j = 0; j < i; j++) {
				    if (top.orders[j].expression->Cast<BoundColumnRefExpression>().Binding() == binding) {
					    return false;
				    }
			    }
		    }
		    return true;
	    },
	    PhysicalOperatorId(native_family::BUCKET_TOP_N));
	RegisterShapeRule<cbo::PhysicalTopKeyFilter, LogicalTopKeyFilter>(registry, "TopKeyFilterToTopKeyFilter",
	                                                                  NativePhysicalImplementation::TOP_KEY_FILTER, 1);
	RegisterShapeRule<cbo::PhysicalStreamingLimit, LogicalLimit>(registry, "LimitToStreamingLimit",
	                                                             NativePhysicalImplementation::STREAMING_LIMIT, 1);
	RegisterColumnDataRule(registry);
	for (bool pushed : {true, false}) {
		RegisterSampleRule(registry, pushed);
	}
	RegisterShapeRule<cbo::PhysicalWindow, LogicalWindow>(registry, "WindowToWindow",
	                                                      NativePhysicalImplementation::WINDOW, 1);
	RegisterShapeRule<cbo::PhysicalTableInOut, LogicalGet>(registry, "GetToTableInOut",
	                                                       NativePhysicalImplementation::TABLE_IN_OUT, 1);
	RegisterShapeRule<cbo::PhysicalPivot, LogicalPivot>(registry, "PivotToPivot", NativePhysicalImplementation::PIVOT,
	                                                    1);
	RegisterShapeRule<cbo::PhysicalSecureView, LogicalSecureView>(registry, "SecureViewToSecureView",
	                                                              NativePhysicalImplementation::SECURE_VIEW, 1);
	RegisterShapeRule<cbo::PhysicalUnnest, LogicalUnnest>(registry, "UnnestToUnnest",
	                                                      NativePhysicalImplementation::UNNEST, 1);
	RegisterShapeRule<cbo::PhysicalRuntimeValues, LogicalExpressionGet>(
	    registry, "ExpressionGetToRuntimeValues", NativePhysicalImplementation::EXPRESSION_SCAN, 1);
}

} // namespace duckdb
