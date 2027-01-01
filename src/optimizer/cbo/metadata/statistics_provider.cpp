#include "duckdb/common/multi_file/table_function_multi_file.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/optimizer/cbo/base/native_type_width.hpp"
#include "duckdb/optimizer/cbo/search/binding_prefix_index.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/optimizer/join_order/join_predicate.hpp"
#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/partition_filter_statistics.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/common/uhugeint.hpp"
#include "duckdb/common/types/validity_mask.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_helper.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/storage/statistics/string_stats.hpp"
#include "duckdb/storage/statistics/bignum_stats.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_delim_get.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_extractor.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"

#include "duckdb/common/set.hpp"

#include <atomic>
#include <cmath>
#include <limits>

namespace duckdb {

struct NativeStatisticsProvider::CachedStatistics {
	struct Dependency {
		GroupId group;
		GroupPropertyVersion version;
		shared_ptr<const CachedStatistics> statistics;
		bool auxiliary;
	};
	GroupId group;
	GroupPropertyVersion group_version;
	optional_idx projection_identity;
	optional<GroupPropertyVersion> input_version;
	GroupExpressionId expression;
	GroupId producer_group;
	vector<Dependency> dependencies;
	vector<NativeStatisticsDependency> definitions;
	mutable idx_t validated_generation = 0;
	optional<NativeStatisticsView> statistics;
	//! Borrowed catalog origins stay inside this query-scoped provider.
	vector<optional<TableColumnOrigin>> origins;
};

double NativeStatisticsView::EstimateTypeWidth(const LogicalType &type, bool &variable,
                                               const std::function<void()> &checkpoint, idx_t depth) {
	return NativeTypeWidthWalk().Run(type, variable, checkpoint, depth);
}

double NativeTypeWidthWalk::Run(const LogicalType &root, bool &variable, const std::function<void()> &checkpoint,
                                idx_t depth) {
	return Measure(root, variable, checkpoint, depth, false);
}

double NativeTypeWidthWalk::VectorBytes(const LogicalType &root, const std::function<void()> &checkpoint) {
	bool variable = false;
	return Measure(root, variable, checkpoint, 0, true);
}

double NativeTypeWidthWalk::Measure(const LogicalType &root, bool &variable, const std::function<void()> &checkpoint,
                                    idx_t depth, bool vector_storage) {
	const double mask = vector_storage ? ValidityMask::ValidityMaskSize(STANDARD_VECTOR_SIZE) : 0;
	for (;;) {
		const auto &type = parents.empty() ? root : parents.back().type.get();
		const auto index = parents.empty() ? 0 : parents.back().child;
		const auto &next = parents.empty()                     ? root
		                   : type.id() == LogicalTypeId::ARRAY ? ArrayType::GetChildType(type)
		                                                       : StructType::GetChildType(type, index);
		checkpoint();
		if (depth >= 1000 || parents.size() >= 1000 - depth) {
			throw InvalidInputException("CBO statistics exceeded type depth limit");
		}
		const bool object =
		    vector_storage ? next.InternalType() == PhysicalType::STRUCT : next.id() == LogicalTypeId::STRUCT;
		if (next.id() == LogicalTypeId::ARRAY || (object && !StructType::GetChildTypes(next).empty())) {
			parents.push_back({next, 0, mask});
			continue;
		}
		double width = vector_storage ? mask : 1;
		if (!object) {
			variable = variable || !TypeIsConstantSize(next.InternalType());
			const auto size = GetTypeIdSize(next.InternalType());
			width = vector_storage ? mask + double(size) * STANDARD_VECTOR_SIZE : MaxValue<idx_t>(1, size);
		}
		for (;;) {
			if (parents.empty()) {
				return width;
			}
			auto &frame = parents.back();
			const auto &parent = frame.type.get();
			if (parent.id() == LogicalTypeId::ARRAY) {
				width = MaxValue(1.0, MinValue(std::numeric_limits<double>::max(),
				                               frame.width + width * double(ArrayType::GetSize(parent))));
			} else {
				frame.width = MinValue(std::numeric_limits<double>::max(), frame.width + width);
				if (++frame.child < StructType::GetChildTypes(parent).size()) {
					break;
				}
				width = frame.width;
			}
			parents.pop_back();
		}
	}
}

bool StatisticsVersion::operator==(const StatisticsVersion &other) const {
	return session == other.session && transaction == other.transaction && query == other.query &&
	       parameters == other.parameters && memo == other.memo;
}

idx_t NativeStatisticsView::GetEstimatedRows() const {
	return relation.cardinality.GetIndex();
}

static vector<ColumnBinding> SnapshotBindings(const NativeStatisticsView &statistics, SearchBudget &budget) {
	vector<ColumnBinding> result;
	for (auto &column : statistics.relation.columns) {
		budget.RecordMandatoryWork();
		result.push_back(column.binding);
	}
	return result;
}

static void DetachRelationColumn(RelationColumnStats &column) {
	if (column.list_stats) {
		column.list_stats = make_shared_ptr<BaseStatistics>(column.list_stats->Copy());
	}
	if (column.base_stats) {
		column.base_stats = make_shared_ptr<BaseStatistics>(column.base_stats->Copy());
	}
	if (column.value_bounds) {
		column.value_bounds = make_shared_ptr<const BaseStatistics>(column.value_bounds->Copy());
	}
}

static void FreezeRelationColumns(RelationStats &relation, SearchBudget &budget) {
	for (auto &column : relation.columns) {
		budget.RecordMandatoryWork();
		DetachRelationColumn(column);
	}
}

static void FreezeNativeColumns(vector<NativeColumnStatistics> &columns, SearchBudget &budget) {
	for (auto &column : columns) {
		budget.RecordMandatoryWork();
		if (column.statistics) {
			column.statistics = make_shared_ptr<const BaseStatistics>(column.statistics->Copy());
		}
	}
}

static NativeStatisticsView FreezeSnapshotView(const NativeStatisticsView &statistics, SearchBudget &budget) {
	auto result = statistics;
	FreezeNativeColumns(result.columns, budget);
	FreezeRelationColumns(result.relation, budget);
	return result;
}

namespace {
struct SnapshotEncoder {
	MemoryStream stream;
	BinarySerializer serializer {stream};

	string Encode(const BaseStatistics &metadata) {
		stream.Rewind();
		serializer.Begin();
		metadata.Serialize(serializer);
		serializer.End();
		return string(const_char_ptr_cast(stream.GetData()), stream.GetPosition());
	}
};

struct SnapshotMetadataWriter {
	optional<SnapshotEncoder> encoder;
	vector<string> result;

	void Append(const shared_ptr<const BaseStatistics> &metadata) {
		if (!metadata) {
			result.emplace_back();
			return;
		}
		if (!encoder) {
			encoder.emplace();
		}
		result.push_back(encoder->Encode(*metadata));
	}
};
} // namespace

static vector<string> SnapshotRelationMetadata(const RelationStats &statistics, SearchBudget &budget) {
	SnapshotMetadataWriter writer;
	writer.result.reserve(3 * statistics.columns.size());
	for (auto &column : statistics.columns) {
		budget.RecordMandatoryWork();
		writer.Append(column.list_stats);
		writer.Append(column.base_stats);
		writer.Append(column.value_bounds);
	}
	return std::move(writer.result);
}

static vector<string> SnapshotMetadata(const vector<NativeColumnStatistics> &columns, SearchBudget &budget) {
	SnapshotMetadataWriter writer;
	writer.result.reserve(columns.size());
	for (auto &column : columns) {
		budget.RecordMandatoryWork();
		writer.Append(column.statistics);
	}
	return std::move(writer.result);
}

static bool SnapshotIndexEqual(optional_idx left, optional_idx right) {
	return left.IsValid() == right.IsValid() && (!left.IsValid() || left.GetIndex() == right.GetIndex());
}

NativeStatisticsSnapshot::NativeStatisticsSnapshot(StatisticsVersion version, GroupId group,
                                                   const NativeStatisticsView &input, SearchBudget &budget,
                                                   GroupPropertyVersion group_version,
                                                   vector<NativeStatisticsDependency> dependencies)
    : NativeStatisticsSnapshot(version, group, FrozenInput(FreezeSnapshotView(input, budget)), budget, group_version,
                               std::move(dependencies)) {
}

NativeStatisticsSnapshot::NativeStatisticsSnapshot(StatisticsVersion version, GroupId group, FrozenInput &&input,
                                                   SearchBudget &budget, GroupPropertyVersion group_version,
                                                   vector<NativeStatisticsDependency> dependencies)
    : statistics(std::move(input.view)), relation_metadata(SnapshotRelationMetadata(statistics.relation, budget)),
      version(version), group(group), group_version(group_version), dependencies(std::move(dependencies)),
      source(statistics.source), rows(statistics.rows), estimated_rows(statistics.GetEstimatedRows()),
      cardinality(statistics.relation.cardinality), max_cardinality(statistics.relation.max_cardinality),
      width_bytes(statistics.width_bytes), has_variable_width(statistics.has_variable_width),
      bindings(SnapshotBindings(statistics, budget)), column_metadata(SnapshotMetadata(statistics.columns, budget)),
      hash(ComputeHash()) {
}

NativeStatisticsView NativeStatisticsSnapshot::CopyStatistics(SearchBudget &budget) const {
	budget.RecordMandatoryWork();
	return FreezeSnapshotView(statistics, budget);
}

NativeStatisticsView NativeStatisticsSnapshot::CopyDerivationInput(SearchBudget &budget) const {
	budget.RecordMandatoryWork();
	auto result = statistics;
	FreezeRelationColumns(result.relation, budget);
	return result;
}

const vector<CardinalityValue> &NativeStatisticsSnapshot::GetGroupingSetRows() const {
	return statistics.grouping_set_rows;
}

CardinalityValue NativeStatisticsSnapshot::GetCardinalityForCost() const {
	return statistics.relation.GetCardinalityForCost();
}

idx_t NativeStatisticsSnapshot::GetCardinalityForPlan() const {
	return statistics.relation.GetCardinalityForPlan();
}

static bool SnapshotIdentifierEqual(const Identifier &left, const Identifier &right) {
	return left.IsSet() == right.IsSet() && left.GetIdentifierName() == right.GetIdentifierName();
}

static bool SnapshotDomainEqual(const DistinctCount &left, const DistinctCount &right) {
	return left.source == right.source && left.distinct_count.HasSameRepresentation(right.distinct_count);
}

static bool SnapshotRelationEqual(const RelationStats &left, const RelationStats &right) {
	if (!left.row_retention.HasSameRepresentation(right.row_retention) || left.unique_keys != right.unique_keys ||
	    left.stats_initialized != right.stats_initialized ||
	    !SnapshotIdentifierEqual(left.table_name, right.table_name) || left.columns.size() != right.columns.size()) {
		return false;
	}
	for (idx_t i = 0; i < left.columns.size(); i++) {
		auto &a = left.columns[i];
		auto &b = right.columns[i];
		if (a.binding != b.binding || !SnapshotDomainEqual(a.total_domain, b.total_domain) ||
		    !SnapshotDomainEqual(a.current_domain, b.current_domain) ||
		    !(a.semi_anti_join_domain_evidence == b.semi_anti_join_domain_evidence) ||
		    !SnapshotIdentifierEqual(a.name, b.name)) {
			return false;
		}
	}
	return true;
}

bool NativeStatisticsSnapshot::operator==(const NativeStatisticsSnapshot &other) const {
	const auto &columns = GetColumns();
	const auto &other_columns = other.GetColumns();
	if (!(version == other.version) || group != other.group || !(group_version == other.group_version) ||
	    source != other.source || !SnapshotIndexEqual(rows, other.rows) || estimated_rows != other.estimated_rows ||
	    !cardinality.HasSameRepresentation(other.cardinality) ||
	    !SnapshotIndexEqual(max_cardinality, other.max_cardinality) || width_bytes != other.width_bytes ||
	    has_variable_width != other.has_variable_width || bindings != other.bindings ||
	    columns.size() != other_columns.size() || column_metadata != other.column_metadata ||
	    relation_metadata != other.relation_metadata ||
	    statistics.grouping_set_rows.size() != other.statistics.grouping_set_rows.size() ||
	    !SnapshotRelationEqual(statistics.relation, other.statistics.relation)) {
		return false;
	}
	for (idx_t i = 0; i < statistics.grouping_set_rows.size(); i++) {
		if (!statistics.grouping_set_rows[i].HasSameRepresentation(other.statistics.grouping_set_rows[i])) {
			return false;
		}
	}
	if (dependencies.size() != other.dependencies.size()) {
		return false;
	}
	for (idx_t i = 0; i < dependencies.size(); i++) {
		if (dependencies[i].group != other.dependencies[i].group ||
		    !(dependencies[i].version == other.dependencies[i].version)) {
			return false;
		}
	}
	for (idx_t i = 0; i < columns.size(); i++) {
		if (columns[i].equality_group != other_columns[i].equality_group ||
		    !columns[i].type.EqualsIncludingCollation(other_columns[i].type) ||
		    !SnapshotIndexEqual(columns[i].distinct_count, other_columns[i].distinct_count)) {
			return false;
		}
	}
	return true;
}

hash_t NativeStatisticsSnapshot::ComputeHash() const {
	auto hash = CombineHash(Hash(version.session), Hash(group.index));
	hash = CombineHash(hash, Hash(group_version.group_identity));
	hash = CombineHash(hash, Hash(group_version.revision));
	for (auto &dependency : dependencies) {
		hash = CombineHash(hash, Hash(dependency.group.index));
		hash = CombineHash(hash, Hash(dependency.version.group_identity));
		hash = CombineHash(hash, Hash(dependency.version.revision));
	}
	hash = CombineHash(hash, Hash(estimated_rows));
	for (auto &rows : statistics.grouping_set_rows) {
		hash = CombineHash(hash, Hash(rows.GetIndex()));
	}
	for (auto &column : statistics.columns) {
		hash = CombineHash(hash, Hash(column.equality_group));
	}
	for (auto &metadata : column_metadata) {
		hash = CombineHash(hash, Hash(metadata.c_str(), metadata.size()));
	}
	for (auto &metadata : relation_metadata) {
		hash = CombineHash(hash, Hash(metadata.c_str(), metadata.size()));
	}
	for (auto &column : statistics.relation.columns) {
		hash = CombineHash(hash, Hash(column.total_domain.distinct_count.GetIndex()));
		hash = CombineHash(Hash(hash), Hash(column.current_domain.source));
		hash = CombineHash(hash, Hash(column.current_domain.distinct_count.GetIndex()));
	}
	return hash;
}

template <class Visit>
static bool VisitCurrentDependencies(const NativeStatisticsSnapshot &snapshot, const Memo &memo, SearchBudget &budget,
                                     Visit visit) {
	const auto group = snapshot.group;
	if (!group.IsValid() || group.index >= memo.GetGroupCount() ||
	    !(snapshot.group_version == memo.GetLogicalPropertiesVersion(group))) {
		return false;
	}
	for (auto &dependency : snapshot.dependencies) {
		budget.RecordMandatoryWork();
		if (!dependency.group.IsValid() || dependency.group.index >= memo.GetGroupCount() ||
		    !(dependency.version == memo.GetLogicalPropertiesVersion(dependency.group))) {
			return false;
		}
		visit(dependency.group, dependency.version);
	}
	return true;
}

bool NativeStatisticsSnapshot::HasCurrentGroup(const Memo &memo, SearchBudget &budget) const {
	return VisitCurrentDependencies(*this, memo, budget, [](GroupId, GroupPropertyVersion) {});
}

void NativeStatisticsSnapshot::ValidateLayout(const Memo &memo, SearchBudget &budget, const string &role) const {
	if (!HasCurrentGroup(memo, budget)) {
		throw InvalidInputException("stale %s statistics snapshot group or dependencies", role);
	}
	auto layout = memo.GetOutputLayout(group, [&]() { budget.RecordMandatoryWork(); });
	if (bindings.size() != layout.GetColumnCount() || GetColumns().size() != bindings.size() ||
	    !std::isfinite(width_bytes) || width_bytes < 0 || (rows.IsValid() && rows.GetIndex() != estimated_rows)) {
		throw InvalidInputException("%s statistics snapshot has an invalid output layout or estimate", role);
	}
	for (idx_t i = 0; i < bindings.size(); i++) {
		budget.RecordMandatoryWork();
		if (bindings[i] != layout.GetBinding(i)) {
			throw InvalidInputException("%s statistics snapshot has an invalid output layout", role);
		}
		const auto &column = GetColumns()[i];
		if (!column.type.EqualsIncludingCollation(layout.GetType(i)) ||
		    (column.statistics && !column.statistics->GetType().EqualsIncludingCollation(column.type))) {
			throw InvalidInputException("%s statistics snapshot changes its native column type", role);
		}
	}
}

struct NativeStatisticsProvider::DependencyBuild {
	struct Input {
		GroupId group;
		GroupExpressionId expression;
	};
	struct Visit {
		Input input;
		GroupId canonical;
		optional<MemoSlotMapping> mapping;
		GroupExpressionId expression;
		idx_t next_child = 0;
		bool registered = false;
		bool consumer = false;
		idx_t next_slot = 0;
		idx_t next_definition = 0;
	};
	DependencyEntry entry;
	shared_ptr<NativeStatisticsDependencies> proof;
	vector<Input> pending;
	optional<Visit> visit;
	Memo::SlotMappingProgress slots;
	set<pair<idx_t, idx_t>> visited;
};

NativeStatisticsProvider::NativeStatisticsProvider(ClientContext &context_p, const Memo &memo_p, SearchBudget &budget_p,
                                                   idx_t parameter_version, optional_ptr<bool> repeated_table)
    : context(context_p), memo(memo_p), budget(budget_p) {
	static std::atomic<idx_t> next_session {1};
	auto &transaction = MetaTransaction::Get(context);
	version = {next_session.fetch_add(1), transaction.global_transaction_id, context.transaction.GetActiveQuery(),
	           parameter_version, memo.GetVersion()};
	CaptureSources(repeated_table);
	logical_epoch = memo.GetLogicalPropertiesEpoch();
	source_generation++;
}

NativeStatisticsProvider::~NativeStatisticsProvider() = default;

void NativeStatisticsProvider::CaptureSources(optional_ptr<bool> repeated_table) {
	const auto memo_version = memo.GetVersion();
	const auto properties_epoch = memo.GetLogicalPropertiesEpoch();
	const auto registration_version = memo.GetStatisticsSourcesVersion();
	auto verify = [&]() {
		if (memo.GetVersion() != memo_version || memo.GetLogicalPropertiesEpoch() != properties_epoch ||
		    memo.GetStatisticsSourcesVersion() != registration_version) {
			throw InternalException("Memo changed during CBO source registration");
		}
	};
	vector<GroupExpressionId> sources;
	for (auto expression : memo.GetStatisticsSources()) {
		budget.RecordMandatoryWork();
		sources.push_back(expression);
	}
	reference_set_t<TableCatalogEntry> tables;
	bool repeated = false;
	auto captured_catalogs = catalogs;
	bool recursive = false;
	unordered_map<idx_t, ProducerSource> captured_sources;
	unordered_map<TableIndex, ProducerSource> producers;
	vector<ProducerOwner> captured_owners;
	vector<pair<GroupExpressionId, TableIndex>> consumers;
	vector<GroupExpressionId> delim_scans;
	unordered_map<idx_t, vector<TableIndex>> captured_delim;
	set<pair<idx_t, idx_t>> delim_owners;
	for (auto expression : sources) {
		budget.RecordMandatoryWork();
		auto &node = memo.GetOperatorSnapshot(expression).GetOperator();
		if (node.type == LogicalOperatorType::LOGICAL_DELIM_GET) {
			delim_scans.push_back(expression);
		}
		if (node.type == LogicalOperatorType::LOGICAL_DELIM_JOIN) {
			const auto &join = node.Cast<LogicalComparisonJoin>();
			const auto &inputs = memo.GetChildGroups(expression);
			if (inputs.size() != 2 || join.duplicate_eliminated_columns.empty()) {
				throw InvalidInputException("Invalid native Delim producer layout");
			}
			const auto producer = inputs[join.delim_flipped ? 1 : 0];
			captured_owners.push_back({producer, memo.GetLogicalGroupIdentity(producer),
			                           memo.GetLogicalGroupIdentity(memo.ResolveGroup(producer))});
			vector<GroupId> pending {inputs[join.delim_flipped ? 0 : 1]};
			while (!pending.empty()) {
				budget.RecordMandatoryWork();
				const auto group = pending.back();
				pending.pop_back();
				auto member = memo.GetOriginalRepresentativeExpressionId(group);
				if (!delim_owners.emplace(member.index, expression.index).second) {
					continue;
				}
				auto &child = memo.GetOperatorSnapshot(member).GetOperator();
				auto &children = memo.GetChildGroups(member);
				if (child.type == LogicalOperatorType::LOGICAL_DELIM_GET) {
					auto &scan = child.Cast<LogicalDelimGet>();
					if (scan.chunk_types.size() != join.duplicate_eliminated_columns.size()) {
						throw InvalidInputException("Delim scan does not match the producer key count");
					}
					for (idx_t i = 0; i < scan.chunk_types.size(); i++) {
						budget.RecordMandatoryWork();
						if (!scan.chunk_types[i].EqualsIncludingCollation(
						        join.duplicate_eliminated_columns[i]->GetReturnType())) {
							throw InvalidInputException("Delim scan does not match the producer key type");
						}
					}
					captured_delim[expression.index].push_back(scan.table_index);
					if (!captured_sources.emplace(member.index, ProducerSource {producer, {expression}}).second) {
						throw InvalidInputException("Ambiguous native Delim scan owner");
					}
				} else if (child.type == LogicalOperatorType::LOGICAL_DELIM_JOIN) {
					// A nested Delim consumer belongs to its own scope. Its producer still sees the outer keys.
					pending.push_back(children.at(child.Cast<LogicalComparisonJoin>().delim_flipped ? 1 : 0));
				} else {
					pending.insert(pending.end(), children.begin(), children.end());
				}
			}
		}
		if (node.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE ||
		    node.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
			recursive |= node.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE;
			// Recursive references depend on the seed. Depending on the step would introduce a cycle.
			auto producer = memo.GetChildGroups(expression)[0];
			captured_owners.push_back({producer, memo.GetLogicalGroupIdentity(producer),
			                           memo.GetLogicalGroupIdentity(memo.ResolveGroup(producer))});
			auto inserted = producers.emplace(node.Cast<LogicalCTE>().table_index, ProducerSource {producer, {}});
			if (!inserted.second &&
			    (memo.ResolveGroup(inserted.first->second.group) != memo.ResolveGroup(producer) ||
			     memo.GetOperatorSnapshot(inserted.first->second.definitions.front()).GetOperator().type !=
			         node.type)) {
				throw InvalidInputException("Ambiguous native CTE producer definition");
			}
			inserted.first->second.definitions.push_back(expression);
		}
		if (node.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			consumers.emplace_back(expression, node.Cast<LogicalCTERef>().cte_index);
		}
		if (node.type != LogicalOperatorType::LOGICAL_GET) {
			continue;
		}
		auto table = node.Cast<LogicalGet>().GetTable();
		verify();
		if (!table) {
			continue;
		}
		if (repeated_table && sources.size() > 1 && !repeated) {
			repeated = !tables.insert(*table).second;
		}
		auto &catalog = table->ParentCatalog();
		bool known = false;
		for (auto &entry : captured_catalogs) {
			known = known || &entry.catalog.get() == &catalog;
		}
		if (!known) {
			captured_catalogs.push_back({catalog, catalog.GetCatalogVersion(context)});
		}
		verify();
	}
	for (auto scan : delim_scans) {
		budget.RecordMandatoryWork();
		if (!captured_sources.count(scan.index)) {
			throw InvalidInputException("Native Delim scan has no visible producer");
		}
	}
	for (auto &consumer : consumers) {
		budget.RecordMandatoryWork();
		auto found = producers.find(consumer.second);
		if (found == producers.end()) {
			throw InvalidInputException("Native CTE consumer has no producer definition");
		}
		captured_sources.emplace(consumer.first.index, found->second);
	}
	verify();
	catalogs = std::move(captured_catalogs);
	has_recursive_cte = recursive;
	consumer_sources = std::move(captured_sources);
	delim_consumers = std::move(captured_delim);
	producer_owners = std::move(captured_owners);
	sources_version = registration_version;
	if (repeated_table) {
		*repeated_table = repeated;
	}
}

bool NativeStatisticsProvider::SourcesAreCurrent() {
	if (sources_version != memo.GetStatisticsSourcesVersion()) {
		return false;
	}
	if (logical_epoch == memo.GetLogicalPropertiesEpoch()) {
		return true;
	}
	for (auto &entry : producer_owners) {
		budget.RecordMandatoryWork();
		if (entry.group.index >= memo.GetGroupCount() ||
		    memo.GetLogicalGroupIdentity(entry.group) != entry.group_identity ||
		    memo.GetLogicalGroupIdentity(memo.ResolveGroup(entry.group)) != entry.owner_identity) {
			return false;
		}
	}
	return true;
}

void NativeStatisticsProvider::CheckCurrent() {
	budget.CheckInterrupt();
	if (!context.transaction.HasActiveTransaction()) {
		throw InternalException("stale CBO statistics: transaction ended");
	}
	auto &transaction = MetaTransaction::Get(context);
	if (transaction.global_transaction_id != version.transaction ||
	    context.transaction.GetActiveQuery() != version.query) {
		throw InternalException("stale CBO statistics: query or transaction changed");
	}
	for (auto &entry : catalogs) {
		budget.RecordMandatoryWork();
		if (entry.catalog.get().GetCatalogVersion(context) != entry.version) {
			throw InternalException("stale CBO statistics: catalog changed");
		}
	}
	if (version.memo != memo.GetVersion() || logical_epoch != memo.GetLogicalPropertiesEpoch()) {
		if (!SourcesAreCurrent()) {
			CaptureSources();
		}
		group_statistics.clear();
		dependency_builds.clear();
		version.memo = memo.GetVersion();
		logical_epoch = memo.GetLogicalPropertiesEpoch();
		source_generation++;
	}
}

shared_ptr<NativeStatisticsProvider::CachedStatistics>
NativeStatisticsProvider::BeginStatistics(GroupExpressionId expression) {
	auto entry = make_shared_ptr<CachedStatistics>();
	entry->expression = expression;
	entry->group = memo.GetExpressionGroup(expression);
	entry->group_version = memo.GetLogicalPropertiesVersion(entry->group);
	return entry;
}

void NativeStatisticsProvider::AddDependency(CachedStatistics &entry, GroupId group, bool auxiliary) {
	budget.RecordMandatoryWork();
	auto expression = memo.GetRepresentativeExpressionId(group);
	auto source = cache.at(expression.index);
	if (auxiliary || !source->dependencies.empty() || !source->definitions.empty()) {
		entry.dependencies.push_back({group, memo.GetLogicalPropertiesVersion(group), std::move(source), auxiliary});
	}
}

bool NativeStatisticsProvider::IsCurrent(const CachedStatistics &entry, idx_t depth) {
	budget.RecordMandatoryWork();
	if (depth >= 1000) {
		throw InvalidInputException("CBO statistics exceeded dependency depth limit");
	}
	if (entry.validated_generation == source_generation) {
		return true;
	}
	if (entry.group.index >= memo.GetGroupCount()) {
		return false;
	}
	const auto version = memo.GetLogicalPropertiesVersion(entry.group);
	if (!(entry.group_version == version)) {
		// Publishing a sibling invalidates the group snapshot but can leave the projection inputs unchanged.
		if (!entry.projection_identity.IsValid() || version.group_identity != entry.group_version.group_identity ||
		    !memo.IsCurrentLogicalExpression(entry.expression, entry.projection_identity.GetIndex()) ||
		    memo.GetRepresentativeExpressionId(entry.group) != entry.expression) {
			return false;
		}
		budget.RecordMandatoryWork();
		const auto &inputs = memo.GetChildGroups(entry.expression);
		if (inputs.size() != 1 || !(*entry.input_version == memo.GetLogicalPropertiesVersion(inputs.front()))) {
			return false;
		}
	}
	if (entry.producer_group.IsValid()) {
		auto producer = consumer_sources.find(entry.expression.index);
		if (producer == consumer_sources.end() || producer->second.group != entry.producer_group) {
			return false;
		}
	}
	for (auto &definition : entry.definitions) {
		budget.RecordMandatoryWork();
		if (definition.group.index >= memo.GetGroupCount() ||
		    !(definition.version == memo.GetLogicalPropertiesVersion(definition.group))) {
			return false;
		}
	}
	for (auto &dependency : entry.dependencies) {
		budget.RecordMandatoryWork();
		if (dependency.group.index >= memo.GetGroupCount() ||
		    !(dependency.version == memo.GetLogicalPropertiesVersion(dependency.group)) ||
		    !IsCurrent(*dependency.statistics, depth + 1)) {
			return false;
		}
	}
	entry.validated_generation = source_generation;
	return true;
}

vector<NativeStatisticsDependency> NativeStatisticsProvider::CaptureDependencies(GroupId group) {
	auto expression = memo.GetRepresentativeExpressionId(group);
	auto found = cache.find(expression.index);
	if (found == cache.end() || !IsCurrent(*found->second, 0)) {
		DeriveGroup(group, 0);
	}
	vector<reference<const CachedStatistics>> pending {*cache.at(expression.index)};
	unordered_set<idx_t> seen;
	unordered_map<idx_t, GroupPropertyVersion> groups;
	while (!pending.empty()) {
		budget.RecordMandatoryWork();
		auto &entry = pending.back().get();
		pending.pop_back();
		if (!seen.insert(entry.expression.index).second) {
			continue;
		}
		for (auto &definition : entry.definitions) {
			budget.RecordMandatoryWork();
			groups.emplace(definition.group.index, definition.version);
		}
		for (auto &dependency : entry.dependencies) {
			budget.RecordMandatoryWork();
			if (dependency.auxiliary) {
				groups.emplace(dependency.group.index, dependency.version);
			}
			pending.emplace_back(*dependency.statistics);
		}
	}
	vector<NativeStatisticsDependency> result;
	for (auto &entry : groups) {
		budget.RecordMandatoryWork();
		result.push_back({GroupId(entry.first), entry.second});
	}
	std::sort(result.begin(), result.end(),
	          [](const NativeStatisticsDependency &left, const NativeStatisticsDependency &right) {
		          return left.group.index < right.group.index;
	          });
	return result;
}

shared_ptr<const NativeStatisticsSnapshot> NativeStatisticsProvider::CreateSnapshot(GroupId group,
                                                                                    const NativeStatisticsView &view,
                                                                                    SearchBudget &snapshot_budget) {
	CheckCurrent();
	auto dependencies = CaptureDependencies(group);
	return make_shared_ptr<const NativeStatisticsSnapshot>(
	    version, group, view, snapshot_budget, memo.GetLogicalPropertiesVersion(group), std::move(dependencies));
}

void NativeStatisticsProvider::ValidateSession(const ClientContext &expected_context, const Memo &expected_memo,
                                               const SearchBudget &expected_budget) const {
	if (&expected_context != &context || &expected_memo != &memo || &expected_budget != &budget) {
		throw InvalidInputException("Native statistics provider belongs to another CBO session");
	}
}

StatisticsVersion NativeStatisticsProvider::GetVersion() {
	CheckCurrent();
	return version;
}

optional<bool> NativeStatisticsProvider::ValidateDependencyEntry(DependencyEntry &entry, idx_t epoch) {
	auto &progress = entry.validation;
	if (progress.epoch != epoch) {
		progress = {epoch, 0};
	}
	try {
		for (; progress.next < entry.auxiliary.size(); progress.next++) {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
				return nullopt;
			}
			auto &dependency = entry.auxiliary[progress.next];
			if (dependency.group.index >= memo.GetGroupCount() ||
			    !(dependency.version == memo.GetLogicalPropertiesVersion(dependency.group))) {
				progress = {};
				return false;
			}
		}
		for (; progress.next - entry.auxiliary.size() < entry.consumers.size(); progress.next++) {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
				return nullopt;
			}
			auto &consumer = entry.consumers[progress.next - entry.auxiliary.size()];
			auto found = consumer_sources.find(consumer.first.index);
			if (found == consumer_sources.end() || found->second.group != consumer.second.group ||
			    found->second.definitions != consumer.second.definitions) {
				progress = {};
				return false;
			}
		}
	} catch (...) {
		progress = {};
		throw;
	}
	progress = {};
	entry.checked_epoch = epoch;
	return true;
}

shared_ptr<const NativeStatisticsDependencies> NativeStatisticsProvider::GetDependencies(GroupId root) {
	CheckCurrent();
	const auto epoch = memo.GetLogicalPropertiesEpoch();
	auto cached = dependency_cache.find(root.index);
	const bool resume_validation = cached != dependency_cache.end() && cached->second.dependencies->alive &&
	                               cached->second.validation.epoch == epoch;
	unique_ptr<DependencyBuild> saved;
	auto pending = dependency_builds.find(root.index);
	if (pending != dependency_builds.end()) {
		saved = std::move(pending->second);
		dependency_builds.erase(pending);
	} else if (!resume_validation && !budget.TryConsumeWork(SearchWork::CONTEXT)) {
		return nullptr;
	}
	const auto root_version = memo.GetLogicalPropertiesVersion(root);
	if (!saved && cached != dependency_cache.end() && cached->second.dependencies->alive) {
		auto &entry = cached->second;
		if (entry.root_version == root_version) {
			if (entry.checked_epoch == epoch) {
				return entry.dependencies;
			}
			auto current = ValidateDependencyEntry(entry, epoch);
			if (!current) {
				return nullptr;
			}
			if (*current) {
				return entry.dependencies;
			}
		}
	}
	const auto memo_version = memo.GetVersion();
	DependencyBuild scratch;
	if (!saved) {
		scratch.proof = make_shared_ptr<NativeStatisticsDependencies>();
		scratch.proof->session = version.session;
		scratch.entry.root_version = root_version;
		scratch.entry.checked_epoch = epoch;
		scratch.pending.push_back({root, GroupExpressionId()});
	}
	auto &build = saved ? *saved : scratch;
	if (!BuildDependencies(build)) {
		if (budget.HasLocalLimit()) {
			if (!saved) {
				saved = make_uniq<DependencyBuild>(std::move(scratch));
			}
			dependency_builds.emplace(root.index, std::move(saved));
		}
		return nullptr;
	}
	auto &result = build.proof;
	auto &entry = build.entry;
	CheckCurrent();
	if (memo.GetVersion() != memo_version || memo.GetLogicalPropertiesEpoch() != epoch) {
		throw InternalException("Memo changed during statistics dependency capture");
	}
	for (auto value : result->key) {
		result->hash = CombineHash(result->hash, value);
	}
	auto &bucket = dependency_index[result->hash];
	for (auto &existing : bucket) {
		if (existing->alive && existing->key == result->key) {
			entry.dependencies = existing;
			break;
		}
	}
	if (!entry.dependencies) {
		if (next_dependency_identity == DConstants::INVALID_INDEX) {
			throw InvalidInputException("Statistics dependency identity exhausted");
		}
		result->identity = next_dependency_identity++;
		entry.dependencies = std::move(result);
		bucket.push_back(entry.dependencies);
	}
	auto proof = entry.dependencies;
	dependency_cache.insert_or_assign(root.index, std::move(entry));
	return proof;
}

bool NativeStatisticsProvider::BuildDependencies(DependencyBuild &build) {
	auto &result = *build.proof;
	auto &key = result.key;
	auto &entry = build.entry;
	auto capture_group = [&](GroupId group) {
		auto identity = memo.GetLogicalGroupIdentity(group);
		if (!result.last_group.first.IsValid() || group > result.last_group.first) {
			result.last_group = {group, identity};
		}
		return identity;
	};
	auto capture_expression = [&](GroupExpressionId expression) {
		auto identity = memo.GetLogicalExpressionIdentity(expression);
		if (!result.last_expression.first.IsValid() || expression > result.last_expression.first) {
			result.last_expression = {expression, identity};
		}
		return identity;
	};
	while (build.visit || !build.pending.empty()) {
		if (!build.visit) {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
				return false;
			}
			const auto input = build.pending.back();
			build.pending.pop_back();
			const auto canonical = memo.ResolveGroup(input.group);
			key.push_back(input.expression.index);
			key.push_back(input.group.index);
			key.push_back(capture_group(input.group));
			key.push_back(canonical.index);
			key.push_back(capture_group(canonical));
			build.visit = DependencyBuild::Visit {input, canonical, nullopt, GroupExpressionId()};
		}
		auto &visit = *build.visit;
		if (!visit.mapping) {
			// Each edge records original-to-canonical coordinates. The proof also visits the representative's inputs.
			visit.mapping =
			    memo.TryGetSlotMapping(visit.input.group, visit.canonical, build.slots, budget, SearchWork::CONTEXT);
			if (!visit.mapping) {
				return false;
			}
			key.push_back(visit.mapping->GetColumnCount());
		}
		if (!visit.expression.IsValid()) {
			for (; visit.next_slot < visit.mapping->GetColumnCount(); visit.next_slot++) {
				if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
					return false;
				}
				key.push_back(visit.mapping->GetTarget(visit.next_slot));
			}
			if (!build.visited.emplace(visit.canonical.index, visit.input.expression.index).second) {
				key.push_back(DConstants::INVALID_INDEX);
				build.visit.reset();
				continue;
			}
			auto expression = visit.input.expression;
			if (!expression.IsValid()) {
				expression = memo.GetRepresentativeExpressionId(visit.canonical);
			}
			visit.expression = expression;
			capture_group(memo.GetExpressionGroup(expression));
			auto identity = capture_expression(expression);
			key.push_back(expression.index);
			key.push_back(identity);
			key.push_back(memo.GetChildGroups(expression).size());
		}
		if (!visit.registered) {
			const auto expression = visit.expression;
			const auto &children = memo.GetChildGroups(expression);
			for (; visit.next_child < children.size(); visit.next_child++) {
				if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
					return false;
				}
				auto child = children[visit.next_child];
				key.push_back(child.index);
				build.pending.push_back({child, GroupExpressionId()});
			}
			visit.registered = true;
			const auto type = memo.GetOperatorSnapshot(expression).GetOperator().type;
			visit.consumer =
			    type == LogicalOperatorType::LOGICAL_CTE_REF || type == LogicalOperatorType::LOGICAL_DELIM_GET;
			key.push_back(visit.consumer);
			if (visit.consumer) {
				auto found = consumer_sources.find(expression.index);
				if (found == consumer_sources.end()) {
					throw InvalidInputException("Missing native CTE producer definition");
				}
				auto producer = found->second.group;
				entry.consumers.emplace_back(expression, found->second);
				entry.auxiliary.push_back({producer, memo.GetLogicalPropertiesVersion(producer)});
				result.auxiliary.push_back(producer);
				build.pending.push_back({producer, GroupExpressionId()});
				key.push_back(found->second.definitions.size());
			}
		}
		if (visit.consumer) {
			const auto &definitions = consumer_sources.at(visit.expression.index).definitions;
			for (; visit.next_definition < definitions.size(); visit.next_definition++) {
				if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
					return false;
				}
				auto definition = definitions[visit.next_definition];
				auto owner = memo.GetExpressionGroup(definition);
				auto canonical_owner = memo.ResolveGroup(owner);
				capture_group(owner);
				auto identity = capture_expression(definition);
				key.push_back(definition.index);
				key.push_back(owner.index);
				key.push_back(identity);
				key.push_back(canonical_owner.index);
				key.push_back(capture_group(canonical_owner));
				entry.auxiliary.push_back({owner, memo.GetLogicalPropertiesVersion(owner)});
				result.auxiliary.push_back(owner);
			}
		}
		auto source = memo.GetPartitionedSource(visit.expression);
		key.push_back(source.index);
		if (source.IsValid()) {
			auto source_group = memo.GetExpressionGroup(source);
			entry.auxiliary.push_back({source_group, memo.GetLogicalPropertiesVersion(source_group)});
			result.auxiliary.push_back(source_group);
			build.pending.push_back({source_group, source});
		}
		build.visit.reset();
	}
	return true;
}

optional<bool> NativeStatisticsProvider::DependenciesAreLive(const NativeStatisticsDependencies &dependencies) {
	if (dependencies.session != version.session) {
		throw InvalidInputException("Foreign CBO statistics dependency proof");
	}
	if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
		return nullopt;
	}
	if (!dependencies.alive) {
		return false;
	}
	// Both Memo arrays only append or truncate a suffix. A surviving last slot proves the entire prefix survived.
	const auto &group = dependencies.last_group;
	const auto &expression = dependencies.last_expression;
	const bool alive =
	    group.first.index < memo.GetGroupCount() && memo.GetLogicalGroupIdentity(group.first) == group.second &&
	    expression.first.index < memo.GetExpressionCount() && memo.IsLogicalExpression(expression.first) &&
	    memo.GetLogicalExpressionIdentity(expression.first) == expression.second;
	dependencies.alive = alive;
	if (!alive) {
		auto found = dependency_index.find(dependencies.hash);
		if (found != dependency_index.end()) {
			auto &entries = found->second;
			entries.erase(std::remove_if(entries.begin(), entries.end(),
			                             [&](const shared_ptr<const NativeStatisticsDependencies> &entry) {
				                             return entry.get() == &dependencies;
			                             }),
			              entries.end());
		}
	}
	return alive;
}

bool NativeStatisticsProvider::AppendAuxiliaryDependencies(const NativeStatisticsDependencies &proof,
                                                           map<idx_t, GroupPropertyVersion> &dependencies,
                                                           optional_idx &next) {
	CheckCurrent();
	if (!next.IsValid()) {
		auto live = DependenciesAreLive(proof);
		if (!live) {
			return false;
		}
		if (!*live) {
			throw InvalidInputException("Stale CBO statistics dependency proof");
		}
		next = 0;
	}
	auto position = next.GetIndex();
	for (; position < proof.auxiliary.size(); position++) {
		if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
			next = position;
			return false;
		}
		auto group = proof.auxiliary[position];
		dependencies.emplace(group.index, memo.GetLogicalPropertiesVersion(group));
	}
	return true;
}

const vector<TableIndex> &NativeStatisticsProvider::GetDelimScans(GroupExpressionId owner) {
	CheckCurrent();
	auto found = delim_consumers.find(owner.index);
	if (found == delim_consumers.end()) {
		throw InvalidInputException("Delim join has no visible key scan");
	}
	return found->second;
}

optional<TableIndex> NativeStatisticsProvider::GetSingleCTEReader(GroupId group) {
	CheckCurrent();
	if (has_recursive_cte) {
		return nullopt;
	}
	if (reader_revision != memo.GetRevision()) {
		cte_readers.clear();
		reader_revision = memo.GetRevision();
	}
	return FindSingleCTEReader(group, 0);
}

optional<TableIndex> NativeStatisticsProvider::FindSingleCTEReader(GroupId group, idx_t depth) {
	group = memo.ResolveGroup(group);
	auto cached = cte_readers.find(group.index);
	if (cached != cte_readers.end()) {
		return cached->second;
	}
	if (depth >= memo.GetMaximumDepth()) {
		return nullopt;
	}
	// Keep the full scope on a back edge or across a nested definition.
	cte_readers.emplace(group.index, nullopt);
	TableIndex reader;
	idx_t position = 0;
	while (auto id = memo.NextLogicalGroupExpression(group, position, budget, nullopt)) {
		auto &op = memo.GetOperatorSnapshot(*id).GetOperator();
		if (op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE ||
		    op.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
			return nullopt;
		}
		if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			auto cte = op.Cast<LogicalCTERef>().cte_index;
			if (!cte.IsValid() || (reader.IsValid() && reader != cte)) {
				return nullopt;
			}
			reader = cte;
		}
		for (auto child : memo.GetChildGroups(*id)) {
			budget.RecordMandatoryWork();
			auto input = FindSingleCTEReader(child, depth + 1);
			if (!input || (input->IsValid() && reader.IsValid() && reader != *input)) {
				return nullopt;
			}
			if (input->IsValid()) {
				reader = *input;
			}
		}
	}
	cte_readers.at(group.index) = reader;
	return reader;
}

optional<GroupExpressionId> NativeStatisticsProvider::GetUniqueCTEDefinition(GroupExpressionId consumer) {
	CheckCurrent();
	auto entry = consumer_sources.find(consumer.index);
	if (entry == consumer_sources.end() || entry->second.definitions.size() != 1) {
		return nullopt;
	}
	return entry->second.definitions.front();
}

bool NativeStatisticsProvider::IsRecursiveCTEReference(GroupExpressionId consumer) {
	CheckCurrent();
	auto owner = consumer_sources.at(consumer.index).definitions.front();
	return memo.GetOperatorSnapshot(owner).GetOperator().type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE;
}

GroupId NativeStatisticsProvider::GetCTEProducerGroup(GroupExpressionId consumer) {
	CheckCurrent();
	auto found = consumer_sources.find(consumer.index);
	if (memo.GetOperatorSnapshot(consumer).GetOperator().type != LogicalOperatorType::LOGICAL_CTE_REF ||
	    found == consumer_sources.end() || !found->second.group.IsValid()) {
		throw InvalidInputException("Missing native CTE producer definition");
	}
	return found->second.group;
}

NativeStatisticsColumns::NativeStatisticsColumns(const shared_ptr<const NativeStatisticsSnapshot> &representative)
    : estimated_rows(representative->estimated_rows),
      rows(representative->rows.IsValid() ? optional_idx(estimated_rows) : optional_idx()),
      max_cardinality(representative->max_cardinality), columns(representative, &representative->GetColumns()) {
}

NativeStatisticsColumns::NativeStatisticsColumns(const shared_ptr<const NativeStatisticsSnapshot> &selected,
                                                 MemoSlotMapping mapping_p, bool unknown_rows)
    : NativeStatisticsColumns(
          shared_ptr<const vector<NativeColumnStatistics>>(selected, &selected->GetColumns()), std::move(mapping_p),
          !unknown_rows && selected->rows.IsValid() ? selected->GetCardinalityForPlan() : selected->estimated_rows,
          unknown_rows || !selected->rows.IsValid(), selected->max_cardinality) {
}

NativeStatisticsColumns::NativeStatisticsColumns(shared_ptr<const vector<NativeColumnStatistics>> columns_p,
                                                 MemoSlotMapping mapping_p, idx_t estimated_rows_p, bool unknown_rows,
                                                 optional_idx max_cardinality_p)
    : estimated_rows(estimated_rows_p), rows(unknown_rows ? optional_idx() : optional_idx(estimated_rows)),
      max_cardinality(max_cardinality_p), columns(std::move(columns_p)), mapping(std::move(mapping_p)) {
	if (mapping->GetColumnCount() != columns->size()) {
		throw InvalidInputException("CBO plan statistics have an invalid output layout");
	}
}

NativeStatisticsColumns NativeStatisticsProvider::GetGroupColumns(GroupId group) {
	CheckCurrent();
	const auto expression = memo.GetRepresentativeExpressionId(group);
	if (!FindCurrentStatistics(expression, 0)) {
		DeriveExpression(expression, 0);
	}
	auto &entry = cache.at(expression.index);
	const auto &view = *entry->statistics;
	auto mapping =
	    memo.GetSlotMapping(group, memo.GetExpressionGroup(expression), [&]() { budget.RecordMandatoryWork(); });
	// Keep the frozen columns alive across a suspended rule without exposing mutable relation statistics.
	return NativeStatisticsColumns(shared_ptr<const vector<NativeColumnStatistics>>(entry, &view.columns),
	                               std::move(mapping), view.GetEstimatedRows(), !view.rows.IsValid(),
	                               view.relation.max_cardinality);
}

NativeStatisticsView NativeStatisticsProvider::GetGroupStatistics(GroupId group) {
	CheckCurrent();
	return DeriveGroup(group, 0);
}

template <typename SourceSlot, typename BindColumn>
static void RemapRelationBindings(RelationStats &relation, const vector<ColumnBinding> &bindings, idx_t count,
                                  bool identity, SourceSlot slot, BindColumn bind_column, SearchBudget &budget) {
	if (bindings.size() != count) {
		throw InvalidInputException("CBO plan statistics have an invalid output layout");
	}
	vector<idx_t> inverse;
	if (!identity) {
		inverse.resize(count, DConstants::INVALID_INDEX);
	}
	for (idx_t i = 0; i < count; i++) {
		budget.RecordMandatoryWork();
		const auto input = identity ? i : slot(i);
		if (!identity) {
			if (input >= count || inverse[input] != DConstants::INVALID_INDEX) {
				throw InvalidInputException("CBO plan statistics have an invalid output layout");
			}
			inverse[input] = i;
		}
		bind_column(input, bindings[i]);
	}
	for (auto &key : relation.unique_keys) {
		for (auto &position : key) {
			budget.RecordMandatoryWork();
			if (position >= count) {
				throw InvalidInputException("CBO plan statistics have an invalid selected child key");
			}
			if (!identity) {
				position = inverse[position];
			}
		}
	}
}

template <typename SourceSlot>
static NativeStatisticsView RemapNativeStatistics(NativeStatisticsView source, const vector<ColumnBinding> &bindings,
                                                  idx_t count, bool identity, SourceSlot slot, SearchBudget &budget) {
	if (source.columns.size() != count || source.relation.columns.size() != count) {
		throw InvalidInputException("CBO plan statistics have an invalid output layout");
	}
	vector<NativeColumnStatistics> columns;
	vector<RelationColumnStats> relation_columns;
	if (!identity) {
		columns.swap(source.columns);
		relation_columns.swap(source.relation.columns);
		source.columns.reserve(count);
		source.relation.columns.reserve(count);
	}
	RemapRelationBindings(
	    source.relation, bindings, count, identity, slot,
	    [&](idx_t i, ColumnBinding binding) {
		    if (identity) {
			    source.relation.columns[i].binding = binding;
			    return;
		    }
		    source.columns.push_back(std::move(columns[i]));
		    relation_columns[i].binding = binding;
		    source.relation.columns.push_back(std::move(relation_columns[i]));
	    },
	    budget);
	return source;
}

template <typename SourceSlot>
static RelationStats CopyMappedRelation(const NativeStatisticsView &source, idx_t count, bool identity, SourceSlot slot,
                                        const vector<ColumnBinding> &bindings,
                                        optional_ptr<vector<NativeColumnStatistics>> columns, SearchBudget &budget) {
	budget.RecordMandatoryWork();
	const auto &relation = source.relation;
	if (source.columns.size() != count || relation.columns.size() != count) {
		throw InvalidInputException("CBO plan statistics have an invalid output layout");
	}
	RelationStats result;
	result.cardinality = relation.cardinality;
	result.max_cardinality = relation.max_cardinality;
	result.row_retention = relation.row_retention;
	result.unique_keys = relation.unique_keys;
	result.stats_initialized = relation.stats_initialized;
	result.table_name = relation.table_name;
	result.columns.reserve(count);
	if (columns) {
		columns->reserve(count);
	}
	RemapRelationBindings(
	    result, bindings, count, identity, slot,
	    [&](idx_t input, ColumnBinding binding) {
		    if (columns) {
			    columns->push_back(source.columns[input]);
		    }
		    result.columns.push_back(relation.columns[input]);
		    auto &column = result.columns.back();
		    column.binding = binding;
		    DetachRelationColumn(column);
	    },
	    budget);
	return result;
}

RelationStats NativeStatisticsProvider::CopyGroupRelation(GroupId group) {
	CheckCurrent();
	const auto expression = memo.GetRepresentativeExpressionId(group);
	auto cached = FindCurrentStatistics(expression, 0);
	if (!cached) {
		return DeriveGroup(group, 0).relation;
	}
	auto mapping =
	    memo.GetSlotMapping(group, memo.GetExpressionGroup(expression), [&]() { budget.RecordMandatoryWork(); });
	return CopyMappedRelation(
	    *cached, mapping.GetColumnCount(), mapping.IsIdentity(), [&](idx_t i) { return mapping.GetTarget(i); },
	    memo.GetOriginalOutputBindings(group), nullptr, budget);
}

RelationStats NativeStatisticsSnapshot::CopyRelationStatistics(const MemoSlotMapping &mapping,
                                                               const vector<ColumnBinding> &output_bindings,
                                                               SearchBudget &budget) const {
	return CopyMappedRelation(
	    statistics, mapping.GetColumnCount(), mapping.IsIdentity(), [&](idx_t i) { return mapping.GetTarget(i); },
	    output_bindings, nullptr, budget);
}

static bool IsIdentityMapping(const vector<idx_t> &mapping) {
	idx_t i = 0;
	while (i < mapping.size() && mapping[i] == i) {
		i++;
	}
	return i == mapping.size();
}

template <typename SourceSlot>
static NativeStatisticsView CopyMappedInput(const NativeStatisticsView &statistics, idx_t count, bool identity,
                                            SourceSlot slot, const vector<ColumnBinding> &output_bindings,
                                            SearchBudget &budget) {
	NativeStatisticsView result;
	result.source = statistics.source;
	result.rows = statistics.rows;
	result.width_bytes = statistics.width_bytes;
	result.has_variable_width = statistics.has_variable_width;
	result.grouping_set_rows = statistics.grouping_set_rows;
	result.relation = CopyMappedRelation(statistics, count, identity, slot, output_bindings, &result.columns, budget);
	return result;
}

NativeStatisticsView NativeStatisticsSnapshot::CopyDerivationInput(const MemoSlotMapping &mapping,
                                                                   const vector<ColumnBinding> &output_bindings,
                                                                   SearchBudget &budget) const {
	return CopyMappedInput(
	    statistics, mapping.GetColumnCount(), mapping.IsIdentity(), [&](idx_t i) { return mapping.GetTarget(i); },
	    output_bindings, budget);
}

NativeStatisticsView NativeStatisticsSnapshot::CopyDerivationInput(const vector<idx_t> &mapping,
                                                                   const vector<ColumnBinding> &output_bindings,
                                                                   SearchBudget &budget) const {
	return CopyMappedInput(
	    statistics, mapping.size(), IsIdentityMapping(mapping), [&](idx_t i) { return mapping[i]; }, output_bindings,
	    budget);
}

NativeStatisticsView NativeStatisticsView::Remap(NativeStatisticsView source, const MemoSlotMapping &mapping,
                                                 const vector<ColumnBinding> &bindings, SearchBudget &budget) {
	return RemapNativeStatistics(
	    std::move(source), bindings, mapping.GetColumnCount(), mapping.IsIdentity(),
	    [&](idx_t i) { return mapping.GetTarget(i); }, budget);
}

NativeStatisticsView NativeStatisticsView::Remap(NativeStatisticsView source, const vector<idx_t> &mapping,
                                                 const vector<ColumnBinding> &bindings, SearchBudget &budget) {
	return RemapNativeStatistics(
	    std::move(source), bindings, mapping.size(), IsIdentityMapping(mapping), [&](idx_t i) { return mapping[i]; },
	    budget);
}

static NativeStatisticsView RemapGroupStatistics(const Memo &memo, GroupId group, GroupExpressionId expression,
                                                 NativeStatisticsView result, SearchBudget &budget) {
	auto mapping =
	    memo.GetSlotMapping(group, memo.GetExpressionGroup(expression), [&]() { budget.RecordMandatoryWork(); });
	return NativeStatisticsView::Remap(std::move(result), mapping, memo.GetOriginalOutputBindings(group), budget);
}

template <typename Derive>
static NativeStatisticsView FreezeMappedSnapshot(const Memo &memo, GroupId group, GroupExpressionId expression,
                                                 optional_ptr<const NativeStatisticsView> cached, SearchBudget &budget,
                                                 Derive derive) {
	auto copy = [&](const NativeStatisticsView &input) {
		auto mapping =
		    memo.GetSlotMapping(group, memo.GetExpressionGroup(expression), [&]() { budget.RecordMandatoryWork(); });
		return CopyMappedInput(
		    input, mapping.GetColumnCount(), mapping.IsIdentity(), [&](idx_t i) { return mapping.GetTarget(i); },
		    memo.GetOriginalOutputBindings(group), budget);
	};
	auto result = cached ? copy(*cached) : copy(derive());
	FreezeNativeColumns(result.columns, budget);
	return result;
}

shared_ptr<const NativeStatisticsSnapshot> NativeStatisticsProvider::GetGroupStatisticsSnapshot(GroupId group) {
	CheckCurrent();
	auto found = group_statistics.find(group.index);
	if (found != group_statistics.end()) {
		return found->second;
	}
	const auto expression = memo.GetRepresentativeExpressionId(group);
	auto cached = FindCurrentStatistics(expression, 0);
	NativeStatisticsSnapshot::FrozenInput input(
	    FreezeMappedSnapshot(memo, group, expression, cached, budget, [&] { return DeriveExpression(expression, 0); }));
	CheckCurrent();
	auto dependencies = CaptureDependencies(group);
	auto result = make_shared_ptr<const NativeStatisticsSnapshot>(
	    version, group, std::move(input), budget, memo.GetLogicalPropertiesVersion(group), std::move(dependencies));
	group_statistics.emplace(group.index, result);
	return result;
}

static unordered_map<TableIndex, idx_t> IndexCTEStatistics(const Memo &memo, StatisticsVersion version,
                                                           const vector<NativeCTEStatistics> &ctes,
                                                           SearchBudget &budget) {
	if (ctes.size() > memo.GetMaximumNodes()) {
		throw InvalidInputException("Native CTE statistics input limit exceeded");
	}
	unordered_map<TableIndex, idx_t> result;
	for (idx_t i = 0; i < ctes.size(); i++) {
		budget.RecordMandatoryWork();
		auto &input = ctes[i];
		auto &snapshot = input.statistics;
		if (!input.cte.IsValid() || !snapshot || !(snapshot->version == version) || !snapshot->group.IsValid() ||
		    snapshot->group.index >= memo.GetGroupCount() || !result.emplace(input.cte, i).second) {
			throw InvalidInputException("Invalid, foreign or duplicate native CTE statistics input");
		}
		snapshot->ValidateLayout(memo, budget, "Native CTE");
	}
	return result;
}

static NativeStatisticsView ValidateCTEStatistics(NativeStatisticsView producer, const NativeOperatorSnapshot &consumer,
                                                  SearchBudget &budget) {
	if (!producer.relation.stats_initialized) {
		throw InvalidInputException("Native CTE statistics cannot rebind the producer output");
	}
	const auto &bindings = consumer.GetOutputBindings();
	const auto &ref = consumer.GetOperator().Cast<LogicalCTERef>();
	if (producer.columns.size() != ref.chunk_types.size()) {
		throw InvalidInputException("Native CTE statistics do not match the consumer layout");
	}
	for (idx_t i = 0; i < producer.columns.size(); i++) {
		budget.RecordMandatoryWork();
		if (!producer.columns[i].type.EqualsIncludingCollation(ref.chunk_types[i])) {
			throw InvalidInputException("Native CTE statistics do not match the consumer type");
		}
	}
	producer.relation.Verify(bindings);
	producer.grouping_set_rows.clear();
	return producer;
}

static const vector<ColumnBinding> &ProducerBindings(const NativeOperatorSnapshot &owner,
                                                     const NativeOperatorSnapshot &consumer) {
	if (consumer.GetOperator().type == LogicalOperatorType::LOGICAL_CTE_REF) {
		return consumer.GetOutputBindings();
	}
	auto &join = owner.GetOperator().Cast<LogicalComparisonJoin>();
	return owner.GetChildOutputBindings()[join.delim_flipped ? 1 : 0];
}

static NativeStatisticsView DeriveConsumerStatistics(ClientContext &context, NativeStatisticsView input,
                                                     const NativeOperatorSnapshot &owner,
                                                     const NativeOperatorSnapshot &consumer, SearchBudget &budget) {
	if (owner.GetOperator().type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
		auto &cte = owner.GetOperator().Cast<LogicalRecursiveCTE>();
		auto &ref = consumer.GetOperator().Cast<LogicalCTERef>();
		const auto &types = cte.ReferenceTypes(ref.is_recurring);
		if (input.columns.size() != types.size() || (ref.is_recurring && !cte.ref_recurring)) {
			throw InvalidInputException("Invalid recursive CTE statistics scope");
		}
		NativeStatisticsView result;
		result.relation = RelationStatisticsHelper::RecursiveReferenceStats(input.relation, input.relation.cardinality);
		if (input.rows.IsValid()) {
			result.rows = result.relation.cardinality.GetIndex();
			result.source = StatisticsSource::NATIVE_ESTIMATE;
		}
		for (idx_t i = 0; i < types.size(); i++) {
			budget.RecordMandatoryWork();
			if (!input.columns[i].type.EqualsIncludingCollation(cte.internal_types[i])) {
				throw InvalidInputException("Recursive CTE statistics have an incompatible seed type");
			}
			result.columns.push_back({types[i], {}, nullptr});
			result.width_bytes += NativeStatisticsView::EstimateTypeWidth(types[i], result.has_variable_width,
			                                                              [&]() { budget.RecordMandatoryWork(); });
		}
		return ValidateCTEStatistics(std::move(result), consumer, budget);
	}
	if (consumer.GetOperator().type == LogicalOperatorType::LOGICAL_CTE_REF) {
		return ValidateCTEStatistics(std::move(input), consumer, budget);
	}
	auto &join = owner.GetOperator().Cast<LogicalComparisonJoin>();
	auto &bindings = ProducerBindings(owner, consumer);
	RelationStatsExtractor extractor(context);
	auto keys = RelationStatisticsHelper::ExtractDelimKeyStats(join, input.relation, extractor);
	if (!keys || keys->columns.size() != consumer.GetOutputBindings().size()) {
		throw InvalidInputException("Cannot derive native Delim key statistics");
	}
	NativeStatisticsView result;
	auto scan = consumer.CopyOperatorWithoutChildren();
	auto rebound = RelationStatisticsHelper::RebindOutputStats(*keys, *scan);
	if (!rebound) {
		throw InvalidInputException("Cannot bind native Delim key statistics");
	}
	result.relation = std::move(*rebound);
	if (input.rows.IsValid()) {
		result.source = StatisticsSource::NATIVE_ESTIMATE;
		result.rows = result.relation.cardinality.GetIndex();
	}
	BindingPrefixIndex index;
	auto checkpoint = [&]() {
		budget.RecordMandatoryWork();
	};
	for (idx_t i = 0; i < join.duplicate_eliminated_columns.size(); i++) {
		checkpoint();
		auto &key = *join.duplicate_eliminated_columns[i];
		if (key.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			throw NotImplementedException("Native Delim statistics require bound key columns");
		}
		auto slot = index.Find(bindings, key.Cast<BoundColumnRefExpression>().Binding(), checkpoint);
		if (!slot.IsValid() || !input.columns.at(slot.GetIndex()).type.EqualsIncludingCollation(key.GetReturnType())) {
			throw InvalidInputException("Delim key has no matching producer column");
		}
		auto column = input.columns[slot.GetIndex()];
		auto &relation_column = result.relation.columns[i];
		if (column.statistics) {
			auto metadata = make_shared_ptr<BaseStatistics>(column.statistics->Copy());
			metadata->ResetAdditiveStatistics();
			column.statistics = metadata;
			relation_column.base_stats = metadata;
			relation_column.value_bounds = metadata;
			if (metadata->GetStatsType() == StatisticsType::LIST_STATS) {
				relation_column.list_stats = metadata;
			}
		}
		if (column.distinct_count.IsValid()) {
			column.distinct_count = MinValue(column.distinct_count.GetIndex(), result.relation.cardinality.GetIndex());
		}
		result.width_bytes +=
		    NativeStatisticsView::EstimateTypeWidth(column.type, result.has_variable_width, checkpoint);
		result.columns.push_back(std::move(column));
	}
	return result;
}

static MemoSlotMapping ValidatePlanStatisticsChild(const Memo &memo, SearchBudget &budget, StatisticsVersion current,
                                                   GroupId input, const vector<LogicalType> &types,
                                                   const shared_ptr<const NativeStatisticsSnapshot> &child) {
	budget.RecordMandatoryWork();
	if (!child || !(child->version == current) || !child->group.IsValid() ||
	    child->group.index >= memo.GetGroupCount() || memo.ResolveGroup(child->group) != memo.ResolveGroup(input)) {
		throw InvalidInputException("CBO plan statistics have a foreign or missing child");
	}
	if (!child->HasCurrentGroup(memo, budget)) {
		throw InvalidInputException("stale CBO statistics child group");
	}
	const auto &bindings = memo.GetOriginalOutputBindings(child->group);
	const auto &columns = child->GetColumns();
	auto mapping = memo.GetSlotMapping(input, child->group, [&]() { budget.RecordMandatoryWork(); });
	if (child->bindings != bindings || columns.size() != bindings.size() || mapping.GetColumnCount() != types.size() ||
	    columns.size() != types.size() || !std::isfinite(child->width_bytes) || child->width_bytes < 0 ||
	    (child->rows.IsValid() && child->rows.GetIndex() != child->estimated_rows)) {
		throw InvalidInputException("CBO plan statistics have an invalid child layout or estimate");
	}
	for (idx_t slot = 0; slot < mapping.GetColumnCount(); slot++) {
		budget.RecordMandatoryWork();
		const auto &column = columns[mapping.GetTarget(slot)];
		if (!column.type.EqualsIncludingCollation(types[slot]) ||
		    (column.statistics && !column.statistics->GetType().EqualsIncludingCollation(column.type))) {
			throw InvalidInputException("CBO plan statistics change a selected child type");
		}
	}
	return mapping;
}

shared_ptr<const NativeStatisticsSnapshot> NativeStatisticsProvider::GetPlanStatisticsSnapshot(
    GroupExpressionId expression, GroupId group, const vector<shared_ptr<const NativeStatisticsSnapshot>> &children,
    const vector<NativeStatisticsScope> &outer, const vector<NativeCTEStatistics> &ctes) {
	optional_ptr<const NativeStatisticsView> cached;
	if (outer.empty() && ctes.empty() && group.IsValid() && group.index < memo.GetGroupCount() &&
	    expression.IsValid() && expression.index < memo.GetExpressionCount() && memo.IsLogicalExpression(expression) &&
	    !memo.GetPartitionedSource(expression).IsValid() && !memo.GetPartitionEstimate(expression)) {
		const bool representative = expression == memo.GetRepresentativeExpressionId(group);
		const auto &snapshot = memo.GetOperatorSnapshot(expression);
		const auto type = snapshot.GetOperator().type;
		const auto &inputs = memo.GetChildGroups(expression);
		const bool join = representative && type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN && inputs.size() == 2;
		if (type == LogicalOperatorType::LOGICAL_GET && children.empty() && inputs.empty()) {
			if (representative) {
				return GetGroupStatisticsSnapshot(group);
			}
			// A rewritten scan has its own population. Freeze its cached columns once, after output remapping.
			CheckCurrent();
			cached = FindCurrentStatistics(expression, 0);
		} else if (children.size() == inputs.size() &&
		           (join ||
		            (inputs.size() == 1 &&
		             (type == LogicalOperatorType::LOGICAL_PROJECTION || type == LogicalOperatorType::LOGICAL_FILTER ||
		              type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY ||
		              type == LogicalOperatorType::LOGICAL_ORDER_BY || type == LogicalOperatorType::LOGICAL_WINDOW ||
		              type == LogicalOperatorType::LOGICAL_LIMIT)))) {
			CheckCurrent();
			// Each input must be this provider's canonical population in its original slot.
			auto canonical = [&](idx_t i) {
				auto child = group_statistics.find(inputs[i].index);
				return child != group_statistics.end() && child->second == children[i];
			};
			if (canonical(0) && (!join || canonical(1)) && memo.GetCorrelatedColumns(group).empty()) {
				auto parent = group_statistics.find(group.index);
				if (!representative) {
					// A sibling can reuse its own estimate, but must still remap outputs and inherit child proofs.
					cached = FindCurrentStatistics(expression, 0);
				}
				if (cached || (representative && parent != group_statistics.end())) {
					for (idx_t i = 0; i < inputs.size(); i++) {
						ValidatePlanStatisticsChild(memo, budget, version, inputs[i], snapshot.GetChildOutputTypes()[i],
						                            children[i]);
					}
					if (representative) {
						return parent->second;
					}
				}
			}
		}
	}
	NativeStatisticsSnapshot::FrozenInput input(FreezeMappedSnapshot(
	    memo, group, expression, cached, budget, [&] { return GetPlanStatistics(expression, children, outer, ctes); }));
	const auto current = GetVersion();
	unordered_map<idx_t, GroupPropertyVersion> dependencies;
	auto record = [&](GroupId source, GroupPropertyVersion version) {
		auto found = dependencies.emplace(source.index, version);
		if (!found.second && !(found.first->second == version)) {
			throw InvalidInputException("stale CBO statistics derivation dependencies");
		}
	};
	auto add = [&](GroupId source, GroupPropertyVersion version) {
		budget.RecordMandatoryWork();
		record(source, version);
	};
	auto inherit = [&](const shared_ptr<const NativeStatisticsSnapshot> &source, bool external) {
		budget.RecordMandatoryWork();
		if (!source || !(source->version == current) || !VisitCurrentDependencies(*source, memo, budget, record)) {
			throw InvalidInputException("stale CBO statistics derivation input");
		}
		if (external) {
			add(source->group, source->group_version);
		}
	};
	for (auto &child : children) {
		inherit(child, false);
	}
	for (auto &scope : outer) {
		inherit(scope.statistics, true);
	}
	for (auto &cte : ctes) {
		inherit(cte.statistics, true);
	}
	auto producer = consumer_sources.find(expression.index);
	if (producer != consumer_sources.end()) {
		add(producer->second.group, memo.GetLogicalPropertiesVersion(producer->second.group));
		for (auto definition : producer->second.definitions) {
			auto owner = memo.GetExpressionGroup(definition);
			add(owner, memo.GetLogicalPropertiesVersion(owner));
		}
	}
	auto partition = memo.GetPartitionEstimate(expression);
	if (partition) {
		add(partition->source, memo.GetLogicalPropertiesVersion(partition->source));
		for (auto &dependency : CaptureDependencies(partition->source)) {
			add(dependency.group, dependency.version);
		}
	}
	if (children.empty() && producer == consumer_sources.end()) {
		vector<reference<const CachedStatistics>> pending {*cache.at(expression.index)};
		unordered_set<idx_t> seen;
		while (!pending.empty()) {
			budget.RecordMandatoryWork();
			auto &entry = pending.back().get();
			pending.pop_back();
			if (!seen.insert(entry.expression.index).second) {
				continue;
			}
			for (auto &definition : entry.definitions) {
				add(definition.group, definition.version);
			}
			for (auto &dependency : entry.dependencies) {
				budget.RecordMandatoryWork();
				if (dependency.auxiliary) {
					add(dependency.group, dependency.version);
				}
				pending.emplace_back(*dependency.statistics);
			}
		}
	}
	vector<NativeStatisticsDependency> proof;
	for (auto &dependency : dependencies) {
		budget.RecordMandatoryWork();
		proof.push_back({GroupId(dependency.first), dependency.second});
	}
	std::sort(proof.begin(), proof.end(),
	          [](const NativeStatisticsDependency &left, const NativeStatisticsDependency &right) {
		          return left.group.index < right.group.index;
	          });
	return make_shared_ptr<const NativeStatisticsSnapshot>(current, group, std::move(input), budget,
	                                                       memo.GetLogicalPropertiesVersion(group), std::move(proof));
}

optional_ptr<const NativeStatisticsView> NativeStatisticsProvider::FindCurrentStatistics(GroupExpressionId expression,
                                                                                         idx_t depth) {
	auto found = cache.find(expression.index);
	if (found == cache.end() || !found->second->statistics || !IsCurrent(*found->second, depth)) {
		return nullptr;
	}
	return *found->second->statistics;
}

NativeStatisticsEstimate NativeStatisticsProvider::GetExpressionEstimate(GroupExpressionId expression) {
	CheckCurrent();
	auto estimate = [](const NativeStatisticsView &view) {
		return NativeStatisticsEstimate {view.GetEstimatedRows(), view.width_bytes, !view.rows.IsValid(),
		                                 view.has_variable_width, view.grouping_set_rows};
	};
	auto cached = FindCurrentStatistics(expression, 0);
	if (cached) {
		budget.RecordMandatoryWork();
		return estimate(*cached);
	}
	return estimate(DeriveExpression(expression, 0));
}

NativeStatisticsView NativeStatisticsProvider::GetExpressionStatistics(GroupExpressionId expression) {
	CheckCurrent();
	return DeriveExpression(expression, 0);
}

NativeStatisticsView NativeStatisticsProvider::GetPlanStatistics(
    GroupExpressionId expression, const vector<shared_ptr<const NativeStatisticsSnapshot>> &children,
    const vector<NativeStatisticsScope> &outer, const vector<NativeCTEStatistics> &ctes) {
	const auto current = GetVersion();
	if (!expression.IsValid() || expression.index >= memo.GetExpressionCount() ||
	    !memo.IsLogicalExpression(expression)) {
		throw InvalidInputException("CBO plan statistics require a logical source expression");
	}
	const auto &groups = memo.GetChildGroups(expression);
	const auto &snapshot = memo.GetOperatorSnapshot(expression);
	if (children.size() != groups.size()) {
		throw InvalidInputException("CBO plan statistics require every selected child");
	}
	auto cte_index = IndexCTEStatistics(memo, current, ctes, budget);
	auto &op = snapshot.GetOperator();
	if (op.type == LogicalOperatorType::LOGICAL_CTE_REF || op.type == LogicalOperatorType::LOGICAL_DELIM_GET) {
		const auto id = op.type == LogicalOperatorType::LOGICAL_CTE_REF ? op.Cast<LogicalCTERef>().cte_index
		                                                                : op.Cast<LogicalDelimGet>().table_index;
		auto found = cte_index.find(id);
		if (found == cte_index.end()) {
			throw InvalidInputException("Missing native CTE or Delim producer statistics");
		}
		auto producer = consumer_sources.at(expression.index).group;
		auto &input = ctes[found->second].statistics;
		if (memo.ResolveGroup(input->group) != memo.ResolveGroup(producer)) {
			throw InvalidInputException("Native CTE or Delim statistics belong to a different producer");
		}
		auto mapping = memo.GetSlotMapping(producer, input->group, [&]() { budget.RecordMandatoryWork(); });
		auto &owner = memo.GetOperatorSnapshot(consumer_sources.at(expression.index).definitions.front());
		auto result = DeriveConsumerStatistics(
		    context, input->CopyDerivationInput(mapping, ProducerBindings(owner, snapshot), budget), owner, snapshot,
		    budget);
		CheckCurrent();
		return result;
	}
	vector<NativeStatisticsView> inputs;
	inputs.reserve(children.size());
	for (idx_t i = 0; i < children.size(); i++) {
		const auto &child = children[i];
		auto mapping =
		    ValidatePlanStatisticsChild(memo, budget, current, groups[i], snapshot.GetChildOutputTypes()[i], child);
		auto input = child->CopyDerivationInput(mapping, snapshot.GetChildOutputBindings()[i], budget);
		inputs.push_back(std::move(input));
	}
	if (inputs.empty()) {
		return GetExpressionStatistics(expression);
	}
	return DeriveExpression(expression, 0, std::move(inputs), &outer);
}

bool NativeStatisticsProvider::HasConstantOrderPrefix(const Memo &expected_memo, GroupExpressionId expression,
                                                      idx_t count) {
	CheckCurrent();
	if (&expected_memo != &memo) {
		return false;
	}
	const auto &snapshot = memo.GetOperatorSnapshot(expression);
	const auto &op = snapshot.GetOperator();
	if (op.type != LogicalOperatorType::LOGICAL_ORDER_BY || count >= op.Cast<LogicalOrder>().orders.size()) {
		return false;
	}
	const auto &bindings = snapshot.GetChildOutputBindings()[0];
	auto input = GetGroupColumns(memo.GetChildGroups(expression)[0]);
	if (input.GetColumnCount() != bindings.size()) {
		throw InvalidInputException("CBO plan statistics have an invalid output layout");
	}
	for (idx_t i = 0; i < count; i++) {
		budget.RecordMandatoryWork();
		const auto &key = *op.Cast<LogicalOrder>().orders[i].expression;
		if (key.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
		    key.Cast<BoundColumnRefExpression>().Depth()) {
			return false;
		}
		auto found = std::find(bindings.begin(), bindings.end(), key.Cast<BoundColumnRefExpression>().Binding());
		if (found == bindings.end()) {
			return false;
		}
		const auto &column = input.GetColumn(idx_t(found - bindings.begin()));
		if (!column.type.EqualsIncludingCollation(key.GetReturnType()) || !column.statistics ||
		    column.statistics->CanHaveNull()) {
			return false;
		}
		const auto &stats = *column.statistics;
		bool constant = false;
		if (stats.GetStatsType() == StatisticsType::NUMERIC_STATS) {
			constant = NumericStats::HasMinMax(stats) && NumericStats::Min(stats) == NumericStats::Max(stats);
		} else if (stats.GetStatsType() == StatisticsType::STRING_STATS) {
			constant = StringStats::GetMinType(stats) == StringStatsType::EXACT_STATS &&
			           StringStats::GetMaxType(stats) == StringStatsType::EXACT_STATS &&
			           StringStats::Min(stats) == StringStats::Max(stats);
		} else if (stats.GetStatsType() == StatisticsType::BIGNUM_STATS) {
			constant = BignumStats::HasMinMax(stats) && BignumStats::Min(stats) == BignumStats::Max(stats);
		}
		if (!constant) {
			return false;
		}
	}
	CheckCurrent();
	return true;
}

NativeStatisticsView NativeStatisticsProvider::DeriveGroup(GroupId group, idx_t depth) {
	auto expression = memo.GetRepresentativeExpressionId(group);
	auto result = DeriveExpression(expression, depth);
	return RemapGroupStatistics(memo, group, expression, std::move(result), budget);
}

using NativeScopeIndex = unordered_map<idx_t, column_binding_map_t<pair<idx_t, idx_t>>>;

static NativeScopeIndex IndexOuterStatistics(const Memo &memo, StatisticsVersion version,
                                             const vector<NativeStatisticsScope> &outer, SearchBudget &budget) {
	NativeScopeIndex result;
	for (idx_t i = 0; i < outer.size(); i++) {
		budget.RecordMandatoryWork();
		auto &scope = outer[i];
		auto &snapshot = scope.statistics;
		if (!scope.depth || scope.depth > memo.GetMaximumDepth() || !snapshot || !(snapshot->version == version) ||
		    !snapshot->group.IsValid() || snapshot->group.index >= memo.GetGroupCount()) {
			throw InvalidInputException("Invalid or foreign native outer statistics scope");
		}
		snapshot->ValidateLayout(memo, budget, "Native outer");
		for (idx_t j = 0; j < snapshot->bindings.size(); j++) {
			budget.RecordMandatoryWork();
			if (!result[scope.depth].emplace(snapshot->bindings[j], make_pair(i, j)).second) {
				throw InvalidInputException("Ambiguous native outer statistics binding");
			}
		}
	}
	return result;
}

static shared_ptr<const BaseStatistics> ScaleOuterMetadata(const shared_ptr<const BaseStatistics> &source,
                                                           CardinalityValue from, CardinalityValue to) {
	if (!source || to <= from || from.IsZero()) {
		return source;
	}
	auto copy = make_shared_ptr<BaseStatistics>(source->Copy());
	return RelationStatisticsHelper::ScaleListStats(copy, from, to);
}

static bool HasOuterStatisticsReference(const Expression &expression, const Memo &memo, SearchBudget &budget) {
	vector<reference<const Expression>> pending {expression};
	bool result = false;
	for (idx_t i = 0; i < pending.size(); i++) {
		budget.RecordMandatoryWork();
		if (pending.size() > memo.GetMaximumNodes()) {
			throw InvalidInputException("Native outer statistics exceeded expression limit");
		}
		auto &current = pending[i].get();
		if (current.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
		    current.Cast<BoundColumnRefExpression>().Depth()) {
			result = true;
		}
		ExpressionIterator::EnumerateChildren(current, [&](const Expression &child) { pending.emplace_back(child); });
	}
	return result;
}

static optional_idx GetScopedJoinStatisticsInput(const LogicalOperator &node) {
	if (node.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		return {};
	}
	auto &join = node.Cast<LogicalComparisonJoin>();
	if (!join.expressions.empty() || !join.duplicate_eliminated_columns.empty()) {
		return {};
	}
	switch (join.join_type) {
	case JoinType::LEFT:
	case JoinType::OUTER:
	case JoinType::SEMI:
	case JoinType::ANTI:
	case JoinType::MARK:
	case JoinType::SINGLE:
		return optional_idx(0);
	case JoinType::RIGHT:
	case JoinType::RIGHT_SEMI:
	case JoinType::RIGHT_ANTI:
		return optional_idx(1);
	default:
		return {};
	}
}

static optional<NativeStatisticsView> PrepareOuterJoinStatistics(LogicalComparisonJoin &join,
                                                                 const vector<NativeStatisticsView> &children,
                                                                 ClientContext &context, const Memo &memo,
                                                                 SearchBudget &budget,
                                                                 vector<unique_ptr<Expression>> &predicates) {
	LogicalComparisonJoin local(JoinType::INNER);
	for (auto &condition : join.conditions) {
		budget.RecordMandatoryWork();
		auto predicate = JoinCondition::CreateExpression(condition.Copy());
		if (HasOuterStatisticsReference(*predicate, memo, budget)) {
			predicates.push_back(std::move(predicate));
		} else {
			local.conditions.push_back(condition.Copy());
		}
	}
	if (predicates.empty()) {
		return {};
	}
	if (GetScopedJoinStatisticsInput(join).IsValid() && children.size() == 2) {
		predicates.clear();
		return {};
	}
	if (join.join_type != JoinType::INNER || children.size() != 2 || !join.expressions.empty() ||
	    !join.duplicate_eliminated_columns.empty()) {
		throw NotImplementedException("No native outer statistics service for this Join shape");
	}
	vector<reference<const RelationStats>> child_stats;
	vector<ColumnBinding> bindings;
	for (auto &child : children) {
		vector<LogicalType> types;
		vector<ColumnBinding> child_bindings;
		for (idx_t i = 0; i < child.columns.size(); i++) {
			budget.RecordMandatoryWork();
			types.push_back(child.columns[i].type);
			child_bindings.push_back(child.relation.columns[i].binding);
			bindings.push_back(child.relation.columns[i].binding);
		}
		local.children.push_back(make_uniq<LogicalEmptyResult>(std::move(types), std::move(child_bindings)));
		child_stats.push_back(child.relation);
	}
	optional<RelationStats> relation;
	if (local.conditions.empty()) {
		LogicalCrossProduct cross(std::move(local.children[0]), std::move(local.children[1]));
		relation = RelationStatisticsHelper::ExtractOperatorStats(cross, context, child_stats, bindings);
	} else {
		relation = RelationStatisticsHelper::ExtractOperatorStats(local, context, child_stats, bindings);
	}
	if (!relation) {
		throw NotImplementedException("No native local Join statistics for scoped conditions");
	}
	NativeStatisticsView result;
	result.relation = std::move(*relation);
	for (auto &child : children) {
		for (idx_t i = 0; i < child.columns.size(); i++) {
			budget.RecordMandatoryWork();
			auto metadata = child.columns[i];
			metadata.equality_group = DConstants::INVALID_INDEX;
			auto from = child.relation.cardinality;
			auto to = result.relation.cardinality;
			metadata.statistics = ScaleOuterMetadata(metadata.statistics, from, to);
			auto &column = result.relation.columns[result.columns.size()];
			auto &source = child.relation.columns[i];
			column.base_stats = RelationStatisticsHelper::ScaleListStats(source.base_stats, from, to);
			column.value_bounds = ScaleOuterMetadata(source.value_bounds, from, to);
			// A join can duplicate either input; only genuine domain bounds survive.
			auto domain_bound = source.semi_anti_join_domain_evidence.GetDomainBound();
			if (domain_bound.IsValid()) {
				column.semi_anti_join_domain_evidence.TightenDomainBound(domain_bound.GetIndex());
			}
			result.columns.push_back(std::move(metadata));
		}
	}
	return result;
}

template <typename OuterView>
static bool BindOuterStatistics(LogicalOperator &node, vector<NativeStatisticsView> &children,
                                optional_ptr<const NativeScopeIndex> index, OuterView outer_view, const Memo &memo,
                                SearchBudget &budget, column_binding_set_t &parameters) {
	vector<reference<unique_ptr<Expression>>> scalar;
	LogicalOperatorVisitor::EnumerateExpressions(
	    node, [&](optional_ptr<unique_ptr<Expression>> expression) { scalar.emplace_back(*expression); });
	unordered_set<TableIndex> used;
	vector<idx_t> correlated;
	for (idx_t i = 0; i < scalar.size(); i++) {
		budget.RecordMandatoryWork();
		if (scalar.size() > memo.GetMaximumNodes()) {
			throw InvalidInputException("Native outer statistics exceeded expression limit");
		}
		auto &expression = *scalar[i].get();
		if (expression.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
			auto &column = expression.Cast<BoundColumnRefExpression>();
			used.insert(column.Binding().table_index);
			if (column.Depth()) {
				correlated.push_back(i);
			}
		}
		ExpressionIterator::EnumerateChildren(expression,
		                                      [&](unique_ptr<Expression> &child) { scalar.emplace_back(child); });
	}
	if (correlated.empty()) {
		return false;
	}
	auto join_input = GetScopedJoinStatisticsInput(node);
	if ((!join_input.IsValid() && node.type != LogicalOperatorType::LOGICAL_PROJECTION &&
	     node.type != LogicalOperatorType::LOGICAL_FILTER &&
	     node.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) ||
	    children.size() != (join_input.IsValid() ? 2 : 1)) {
		throw NotImplementedException("No native outer statistics service for %s", node.GetName());
	}
	auto &input = children[join_input.IsValid() ? join_input.GetIndex() : 0];
	for (auto &child : children) {
		for (auto &column : child.relation.columns) {
			budget.RecordMandatoryWork();
			used.insert(column.binding.table_index);
		}
	}
	for (auto &binding : node.GetColumnBindings()) {
		budget.RecordMandatoryWork();
		used.insert(binding.table_index);
	}
	idx_t table = 0;
	while (used.count(TableIndex(table))) {
		budget.RecordMandatoryWork();
		if (++table == DConstants::INVALID_INDEX) {
			throw InvalidInputException("Native outer statistics exhausted temporary bindings");
		}
	}
	unordered_map<idx_t, column_binding_map_t<ColumnBinding>> replacements;
	idx_t columns = 0;
	for (auto position : correlated) {
		budget.RecordMandatoryWork();
		auto &slot = scalar[position].get();
		auto &reference = slot->Cast<BoundColumnRefExpression>();
		auto &scope = replacements[reference.Depth()];
		auto found = scope.find(reference.Binding());
		if (found == scope.end()) {
			ColumnBinding binding(TableIndex(table), ProjectionIndex(columns++));
			auto count = DistinctCount(input.relation.cardinality, DistinctCountSource::CARDINALITY);
			RelationColumnStats column(binding, count, count, Identifier());
			NativeColumnStatistics metadata;
			metadata.type = reference.GetReturnType();
			if (index) {
				auto depth = index->find(reference.Depth());
				if (depth == index->end() || !depth->second.count(reference.Binding())) {
					throw InvalidInputException("Missing native outer statistics binding or depth");
				}
				auto source = depth->second.at(reference.Binding());
				const auto &view = outer_view(source.first);
				metadata = view.columns[source.second];
				metadata.equality_group = DConstants::INVALID_INDEX;
				if (!metadata.type.EqualsIncludingCollation(reference.GetReturnType())) {
					throw InvalidInputException("Native outer statistics do not match the referenced type");
				}
				column = view.relation.columns[source.second];
				budget.RecordMandatoryWork();
				DetachRelationColumn(column);
				column.binding = binding;
				auto from = view.relation.cardinality;
				auto to = input.relation.cardinality;
				// One outer value can repeat across all rows of this invocation.
				auto values = MinValue(to, CardinalityValue(1));
				column.current_domain = DistinctCount(MinValue(column.current_domain.distinct_count, values),
				                                      DistinctCountSource::CARDINALITY);
				if (metadata.distinct_count.IsValid()) {
					metadata.distinct_count = MinValue(metadata.distinct_count.GetIndex(), values.GetIndex());
				}
				auto domain_bound = column.semi_anti_join_domain_evidence.GetDomainBound();
				column.semi_anti_join_domain_evidence.Invalidate();
				if (domain_bound.IsValid()) {
					column.semi_anti_join_domain_evidence.TightenDomainBound(domain_bound.GetIndex());
				}
				column.list_stats = RelationStatisticsHelper::ScaleListStats(column.list_stats, from, to);
				column.base_stats = RelationStatisticsHelper::ScaleListStats(column.base_stats, from, to);
				column.value_bounds = ScaleOuterMetadata(column.value_bounds, from, to);
				metadata.statistics = ScaleOuterMetadata(metadata.statistics, from, to);
			}
			input.relation.columns.push_back(std::move(column));
			input.columns.push_back(std::move(metadata));
			found = scope.emplace(reference.Binding(), binding).first;
		}
		parameters.insert(found->second);
		slot = reference.WithBinding(found->second, 0);
	}
	return true;
}

static void DeriveExtremumDomains(const LogicalAggregate &aggregate, const RelationStats &input, RelationStats &result,
                                  SearchBudget &budget) {
	if (aggregate.groups.empty() || aggregate.grouping_sets.size() > 1 ||
	    (!aggregate.grouping_sets.empty() && aggregate.grouping_sets.front().empty())) {
		return;
	}
	RelationColumnStatsLookup columns(input);
	for (idx_t i = 0; i < aggregate.expressions.size(); i++) {
		budget.RecordMandatoryWork();
		auto &expr = *aggregate.expressions[i];
		if (expr.GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE || !expr.GetReturnType().IsIntegral()) {
			continue;
		}
		auto &agg = expr.Cast<BoundAggregateExpression>();
		auto &name = agg.Function().GetName();
		if ((name != "min" && name != "max") || !agg.Function().HasSingleValueIdentity() || agg.GetFilter() ||
		    agg.GetChildren().size() != 1 || agg.StateExportMode() != AggregateStateExportMode::NONE) {
			continue;
		}
		auto &arg = *agg.GetChildren().front();
		if (arg.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
		    arg.GetReturnType() != expr.GetReturnType()) {
			continue;
		}
		auto source = columns.Find(arg.Cast<BoundColumnRefExpression>().Binding());
		auto &domain = result.columns[aggregate.groups.size() + i].total_domain;
		if (source && source->base_stats && !source->base_stats->CanHaveNull() &&
		    source->total_domain.CanEstimateCoverage() && domain.source == DistinctCountSource::CARDINALITY &&
		    source->total_domain.distinct_count > result.cardinality) {
			// An extremum selects an input value, without proving coverage of its source domain.
			domain = DistinctCount(source->total_domain.distinct_count, DistinctCountSource::COMBINED);
		}
	}
}

// Combining global column domains invents pairs across disjoint row groups.
static void RefineScanGroups(ClientContext &context, const Memo &memo, GroupId input,
                             const vector<ColumnBinding> &bindings, const LogicalAggregate &aggregate,
                             RelationStats &relation, vector<CardinalityValue> &set_rows, SearchBudget &budget) {
	if (aggregate.groups.size() < 2 || aggregate.grouping_sets.size() > 1 ||
	    (!aggregate.grouping_sets.empty() && aggregate.grouping_sets.front().size() != aggregate.groups.size()) ||
	    Optimizer::OptimizerDisabled(context, OptimizerType::STATISTICS_PROPAGATION)) {
		return;
	}
	// A deterministic tuple cannot have more values than its combined input columns.
	vector<reference<const Expression>> pending;
	auto collect = [&](const Expression &root, column_binding_set_t &inputs) {
		pending.emplace_back(root);
		while (!pending.empty()) {
			budget.RecordMandatoryWork();
			auto &expr = pending.back().get();
			pending.pop_back();
			if (expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
				auto &ref = expr.Cast<BoundColumnRefExpression>();
				if (ref.Depth()) {
					return false;
				}
				inputs.insert(ref.Binding());
				continue;
			}
			if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
				continue;
			}
			if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION || ExpressionBarrier::IsBarrier(expr)) {
				return false;
			}
			auto &function = expr.Cast<BoundFunctionExpression>();
			auto &bound = function.Function();
			if (bound.GetStability() != FunctionStability::CONSISTENT || bound.RequiresOrderedExecution() ||
			    bound.HasBindLambdaCallback()) {
				return false;
			}
			if (BoundCastExpression::IsCast(expr)) {
				auto from = BoundCastExpression::SourceType(function);
				auto &to = expr.GetReturnType();
				if (!from.IsIntegral() || !to.IsIntegral() || BoundCastExpression::IsTryCast(function) ||
				    CastFunctionSet::Get(context).CanOverrideDefaultCast(from, to)) {
					return false;
				}
			}
			for (auto &child : function.GetChildren()) {
				pending.emplace_back(*child);
			}
		}
		return true;
	};
	column_binding_set_t keys;
	for (auto &key : aggregate.groups) {
		if (!collect(*key, keys)) {
			return;
		}
	}
	if (keys.empty()) {
		return;
	}
	auto source = memo.GetRepresentativeExpressionId(input);
	if (memo.GetExpressionGroup(source) != input || memo.GetOperatorSnapshot(source).GetOutputBindings() != bindings) {
		return;
	}
	idx_t depth = 0;
	while (memo.GetOperatorSnapshot(source).GetOperator().type == LogicalOperatorType::LOGICAL_PROJECTION) {
		if (++depth > memo.GetGroupCount()) {
			return;
		}
		auto &snapshot = memo.GetOperatorSnapshot(source);
		auto &project = snapshot.GetOperator().Cast<LogicalProjection>();
		if (memo.GetChildGroups(source).size() != 1) {
			return;
		}
		column_binding_set_t inputs;
		for (auto &binding : keys) {
			auto index = binding.column_index.GetIndex();
			if (binding.table_index != project.table_index || index >= project.expressions.size() ||
			    !collect(*project.expressions[index], inputs)) {
				return;
			}
		}
		if (inputs.empty()) {
			return;
		}
		keys = std::move(inputs);
		auto child = memo.GetChildGroups(source).front();
		source = memo.GetRepresentativeExpressionId(child);
		if (memo.GetExpressionGroup(source) != child ||
		    memo.GetOperatorSnapshot(source).GetOutputBindings() != snapshot.GetChildOutputBindings().front()) {
			return;
		}
	}
	auto &scan = memo.GetOperatorSnapshot(source).GetOperator();
	if (scan.type != LogicalOperatorType::LOGICAL_GET || !memo.GetChildGroups(source).empty()) {
		return;
	}
	auto &get = scan.Cast<LogicalGet>();
	if (!get.bind_data || !TableFunctionMultiFileWrapper::SupportsBindDataCopy(get.function, *get.bind_data)) {
		return;
	}
	// Aliases and deterministic casts can refer to the same physical dictionary.
	unordered_set<idx_t> seen;
	vector<idx_t> indices;
	for (auto &binding : keys) {
		if (binding.table_index != get.table_index || binding.column_index.GetIndex() >= get.GetColumnIds().size()) {
			return;
		}
		auto &column = get.GetColumnIndex(binding);
		if (!column.HasPrimaryIndex() || column.HasChildren() || IsVirtualColumn(column.GetPrimaryIndex())) {
			return;
		}
		if (seen.insert(column.GetPrimaryIndex()).second) {
			indices.push_back(column.GetPrimaryIndex());
		}
	}
	auto data = get.bind_data->Copy();
	auto upper = TableFunctionMultiFileWrapper::DistinctUpperBound(context, get.function, *data, indices,
	                                                               [&]() { budget.RecordMandatoryWork(); });
	if (upper.IsValid() && upper.GetIndex() && relation.cardinality > upper.GetIndex()) {
		RelationStatisticsHelper::ApplyCardinality(relation, upper.GetIndex());
		if (set_rows.size() == 1) {
			set_rows.front() = relation.cardinality;
		}
	}
}

// Count result arms without evaluating predicates or assuming that the results are distinct.
static optional_idx CaseResultBound(const Expression &key, SearchBudget &budget) {
	if (key.GetExpressionClass() != ExpressionClass::BOUND_CASE) {
		return optional_idx();
	}
	auto constant_result = [](const Expression &expr) {
		if (!BoundCastExpression::IsCast(expr)) {
			return expr.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT;
		}
		auto &child = BoundCastExpression::Child(expr.Cast<BoundFunctionExpression>());
		return child.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT && expr.IsFoldable();
	};
	auto &branch = key.Cast<BoundCaseExpression>();
	if (!constant_result(branch.Else())) {
		return optional_idx();
	}
	for (auto &check : branch.CaseChecks()) {
		budget.RecordMandatoryWork();
		if (!constant_result(*check.then_expr)) {
			return optional_idx();
		}
	}
	return branch.CaseChecks().size() + 1;
}

static optional_idx GroupKeyBound(const Expression &key, optional_ptr<BaseStatistics> metadata, SearchBudget &budget) {
	if (key.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF || !metadata) {
		return CaseResultBound(key, budget);
	}
	auto range = RelationStatisticsHelper::NumericStatsDistinctCount(*metadata);
	return metadata->CanHaveNull() ? RelationStatisticsHelper::AddCardinalityBounds(range, 1) : range;
}

static vector<unique_ptr<BaseStatistics>>
DeriveAggregateGroupMetadata(ClientContext &context, const LogicalAggregate &source, const NativeStatisticsView &input,
                             SearchBudget &budget, vector<bool> &group_key_nullable) {
	if (source.groups.empty()) {
		return {};
	}
	if (input.columns.size() != input.relation.columns.size()) {
		throw InternalException("Native group metadata requires its complete selected input layout");
	}
	vector<ColumnBinding> bindings;
	vector<LogicalType> types;
	column_binding_set_t required;
	unique_ptr<LogicalOperator> node =
	    make_uniq<LogicalAggregate>(source.group_index, source.aggregate_index, vector<unique_ptr<Expression>> {});
	auto &aggregate = node->Cast<LogicalAggregate>();
	aggregate.grouping_sets = source.grouping_sets;
	for (auto &group : source.groups) {
		budget.RecordMandatoryWork();
		ExpressionIterator::VisitExpression<BoundColumnRefExpression>(*group, [&](const BoundColumnRefExpression &ref) {
			budget.RecordMandatoryWork();
			required.insert(ref.Binding());
		});
		aggregate.groups.push_back(group->Copy());
	}
	column_binding_map_t<unique_ptr<BaseStatistics>> columns;
	bindings.reserve(input.columns.size());
	types.reserve(input.columns.size());
	for (idx_t i = 0; i < input.columns.size(); i++) {
		budget.RecordMandatoryWork();
		const auto binding = input.relation.columns[i].binding;
		const auto &column = input.columns[i];
		bindings.push_back(binding);
		types.push_back(column.type);
		if (column.statistics && !column.statistics->GetType().EqualsIncludingCollation(column.type)) {
			throw InternalException("Native group metadata changed its selected input type");
		}
		// Validate the complete layout, but only isolate statistics consumed by the group expressions.
		if (column.statistics && required.erase(binding)) {
			columns.emplace(binding, column.statistics->ToUnique());
		}
	}
	auto rows =
	    input.rows.IsValid() ? make_uniq<NodeStatistics>(input.GetEstimatedRows()) : make_uniq<NodeStatistics>();
	StatisticsPropagator propagator(context, [&]() { budget.RecordMandatoryWork(); });
	propagator.PropagateOperatorExpressions(*node, bindings, types, std::move(columns), std::move(rows),
	                                        source.grouping_sets.size() > 1 ? &group_key_nullable : nullptr);
	for (idx_t i = 0; i < aggregate.group_stats.size(); i++) {
		budget.RecordMandatoryWork();
		auto &metadata = aggregate.group_stats[i];
		if (metadata && metadata->GetType().EqualsIncludingCollation(source.groups[i]->GetReturnType())) {
			metadata->ResetAdditiveStatistics();
		} else {
			metadata.reset();
		}
	}
	return std::move(aggregate.group_stats);
}

static column_binding_map_t<idx_t> DeriveInnerJoinEqualities(LogicalComparisonJoin &join,
                                                             const vector<NativeStatisticsView> &children,
                                                             SearchBudget &budget) {
	column_binding_map_t<idx_t> members;
	JoinEqualityGroups groups;
	if (join.join_type != JoinType::INNER || !join.expressions.empty() || join.conditions.empty()) {
		return members;
	}
	// Child group numbers are independent even when both inputs use the same slots.
	for (auto &child : children) {
		unordered_map<idx_t, ColumnBinding> first;
		for (idx_t i = 0; i < child.columns.size(); i++) {
			budget.RecordMandatoryWork();
			auto group = child.columns[i].equality_group;
			if (group == DConstants::INVALID_INDEX) {
				continue;
			}
			auto binding = child.relation.columns[i].binding;
			auto entry = first.emplace(group, binding);
			groups.AddEquality(entry.first->second, binding);
			members.emplace(binding, 0);
		}
	}
	auto equivalent = [&](const ColumnBinding &a, const ColumnBinding &b) {
		return a == b || (members.count(a) && members.count(b) && groups.GetGroup(a) == groups.GetGroup(b));
	};
	vector<pair<ColumnBinding, ColumnBinding>> keys;
	bool redundant = true;
	for (auto &condition : join.conditions) {
		budget.RecordMandatoryWork();
		if (!condition.IsComparison() || condition.GetComparisonType() != ExpressionType::COMPARE_EQUAL ||
		    condition.GetLHS().GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
		    condition.GetRHS().GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return {};
		}
		auto &lhs = condition.GetLHS().Cast<BoundColumnRefExpression>();
		auto &rhs = condition.GetRHS().Cast<BoundColumnRefExpression>();
		if (lhs.Depth() || rhs.Depth() || !lhs.GetReturnType().EqualsIncludingCollation(rhs.GetReturnType())) {
			return {};
		}
		keys.emplace_back(lhs.Binding(), rhs.Binding());
		redundant = redundant && equivalent(keys.front().first, lhs.Binding()) &&
		            equivalent(keys.front().second, rhs.Binding());
	}
	// The current predicates prove output equalities only after testing redundancy on the inputs.
	for (auto &key : keys) {
		budget.RecordMandatoryWork();
		groups.AddEquality(key.first, key.second);
		members.emplace(key.first, 0);
		members.emplace(key.second, 0);
	}
	for (auto &member : members) {
		budget.RecordMandatoryWork();
		member.second = groups.GetGroup(member.first);
	}
	if (redundant && keys.size() > 1) {
		// This operator is a private copy used only for estimation.
		join.conditions.erase(join.conditions.begin() + 1, join.conditions.end());
	}
	return members;
}

// A join retains only TRUE. NULL and FALSE both reject a pair.
static optional<bool> UniformJoinMatch(ExpressionType type, optional_ptr<const BaseStatistics> left,
                                       optional_ptr<const BaseStatistics> right) {
	using Propagator = StatisticsPropagator;
	if (type == ExpressionType::COMPARE_DISTINCT_FROM || type == ExpressionType::COMPARE_NOT_DISTINCT_FROM) {
		if (Propagator::HasNoValidValue(left) && Propagator::HasNoValidValue(right)) {
			return type == ExpressionType::COMPARE_NOT_DISTINCT_FROM;
		}
		// Distinctness complements null-safe equality, even when just one side is nullable.
		auto equality = Propagator::SimplifyDistinctComparison(ExpressionType::COMPARE_NOT_DISTINCT_FROM, left, right,
		                                                       Propagator::ComparisonContext::JOIN);
		if (equality != ExpressionType::COMPARE_EQUAL) {
			return nullopt;
		}
		auto match = UniformJoinMatch(equality, left, right);
		if (match && type == ExpressionType::COMPARE_DISTINCT_FROM) {
			return !*match;
		}
		return match;
	}
	if ((left && !left->CanHaveNoNull()) || (right && !right->CanHaveNoNull())) {
		return false;
	}
	if (!left || !right) {
		return nullopt;
	}
	// Inequality recognizes equal constants as well as disjoint ranges.
	const bool equality = type == ExpressionType::COMPARE_EQUAL;
	auto comparison =
	    Propagator::PropagateComparison(*left, *right, equality ? ExpressionType::COMPARE_NOTEQUAL : type);
	if (comparison == FilterPropagateResult::FILTER_ALWAYS_TRUE) {
		return !equality;
	}
	if (comparison == FilterPropagateResult::FILTER_ALWAYS_FALSE) {
		return equality;
	}
	const auto no_match =
	    equality ? FilterPropagateResult::FILTER_TRUE_OR_NULL : FilterPropagateResult::FILTER_FALSE_OR_NULL;
	if (comparison == no_match) {
		return false;
	}
	return nullopt;
}

static void RefineKeyJoin(LogicalComparisonJoin &join, const NativeStatisticsView &lhs_input,
                          const NativeStatisticsView &rhs_input, RelationStats &result) {
	if (join.join_type != JoinType::INNER || join.conditions.size() != 1 || !join.expressions.empty()) {
		return;
	}
	auto &condition = join.conditions.front();
	if (!condition.IsComparison() || !condition.GetLHS().GetReturnType().IsIntegral() ||
	    condition.GetLHS().GetReturnType() != condition.GetRHS().GetReturnType()) {
		return;
	}
	auto &left = lhs_input.relation;
	auto &right = rhs_input.relation;
	optional<BaseStatistics> lhs_constant, rhs_constant;
	auto key = [](const NativeStatisticsView &input, const Expression &expr,
	              optional_ptr<const RelationColumnStats> &column,
	              optional<BaseStatistics> &constant) -> optional_ptr<const BaseStatistics> {
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			constant.emplace(BaseStatistics::FromConstant(expr.Cast<BoundConstantExpression>().GetValue()));
			return *constant;
		}
		if (expr.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return nullptr;
		}
		auto &ref = expr.Cast<BoundColumnRefExpression>();
		if (ref.Depth()) {
			return nullptr;
		}
		auto index = input.relation.FindColumn(ref.Binding());
		if (!index.IsValid()) {
			return nullptr;
		}
		column = input.relation.columns[index.GetIndex()];
		return input.columns.at(index.GetIndex()).statistics;
	};
	optional_ptr<const RelationColumnStats> l, r;
	auto a = key(lhs_input, condition.GetLHS(), l, lhs_constant);
	auto b = key(rhs_input, condition.GetRHS(), r, rhs_constant);
	const auto type = condition.GetComparisonType();
	auto match = UniformJoinMatch(type, a, b);
	if (match) {
		RelationStatisticsHelper::ApplyCardinality(result,
		                                           *match ? left.cardinality * right.cardinality : CardinalityValue(0));
		return;
	}
	if (type != ExpressionType::COMPARE_EQUAL || !l || !r) {
		return;
	}
	const bool left_smaller = left.cardinality < right.cardinality;
	auto &small = left_smaller ? *l : *r;
	auto &large = left_smaller ? *r : *l;
	auto rows = MaxValue(left.cardinality, right.cardinality);
	auto large_domain = large.total_domain.distinct_count;
	// A sparse sample can span the full range even when its distinct count is capped by its row count.
	if ((left_smaller ? right : left).row_retention == 1 && result.cardinality == rows && large_domain == rows &&
	    large.total_domain.source == DistinctCountSource::MIN_MAX &&
	    small.total_domain.source == DistinctCountSource::MIN_MAX &&
	    small.current_domain.distinct_count < large_domain && large.base_stats && small.base_stats &&
	    !large.base_stats->CanHaveNull() && !small.base_stats->CanHaveNull()) {
		auto range = RelationStatisticsHelper::NumericStatsDistinctCount(*large.base_stats);
		if (range.IsValid() && range.GetIndex() == large_domain && NumericStats::HasMinMax(*small.base_stats) &&
		    NumericStats::Min(*small.base_stats) <= NumericStats::Min(*large.base_stats) &&
		    NumericStats::Max(*small.base_stats) >= NumericStats::Max(*large.base_stats)) {
			RelationStatisticsHelper::ApplyCardinality(result, MinValue(left.cardinality, right.cardinality));
			return;
		}
	}
	if (left.row_retention == 1 && right.row_retention == 1) {
		if (result.cardinality == rows && small.total_domain.source == DistinctCountSource::COMBINED &&
		    large.total_domain.CanEstimateCoverage() && large.base_stats && !large.base_stats->CanHaveNull() &&
		    large_domain == small.total_domain.distinct_count &&
		    large_domain > MinValue(left.cardinality, right.cardinality)) {
			RelationStatisticsHelper::ApplyCardinality(result, left.cardinality * right.cardinality / large_domain);
		}
		return;
	}
	if (!l->base_stats || !r->base_stats || l->base_stats->CanHaveNull() || r->base_stats->CanHaveNull() ||
	    !l->total_domain.CanEstimateCoverage() || !r->total_domain.CanEstimateCoverage()) {
		return;
	}
	// The default equality estimate can retain the larger input even after the referencing side shrinks.
	const bool both_filtered = left.row_retention < 1 && right.row_retention < 1;
	const bool lookup = (left.row_retention == 1 && left.cardinality > right.cardinality &&
	                     l->total_domain.distinct_count == left.cardinality) ||
	                    (right.row_retention == 1 && right.cardinality > left.cardinality &&
	                     r->total_domain.distinct_count == right.cardinality);
	const bool left_key = both_filtered ? left.cardinality < right.cardinality : (left.row_retention < 1) != lookup;
	auto &keys = left_key ? left : right;
	auto &probe = left_key ? right : left;
	auto &key_column = left_key ? *l : *r;
	auto &probe_column = left_key ? *r : *l;
	auto domain = key_column.total_domain.distinct_count;
	auto probe_domain = probe_column.total_domain.distinct_count;
	if (keys.row_retention <= 0 || probe.row_retention <= 0 || domain <= 0 || domain > probe_domain ||
	    keys.cardinality != domain * keys.row_retention ||
	    result.cardinality != (lookup ? keys.cardinality : probe.cardinality) ||
	    (!lookup && probe_domain >= probe.cardinality)) {
		return;
	}
	if (lookup || both_filtered || domain < probe_domain) {
		// Require complete integer ranges before applying coverage to an already filtered probe.
		auto &key_stats = *key_column.base_stats;
		auto &probe_stats = *probe_column.base_stats;
		auto key_range = RelationStatisticsHelper::NumericStatsDistinctCount(key_stats);
		auto probe_range = RelationStatisticsHelper::NumericStatsDistinctCount(probe_stats);
		if (!key_range.IsValid() || !probe_range.IsValid() || key_range.GetIndex() != domain ||
		    probe_range.GetIndex() != probe_domain || NumericStats::Min(key_stats) < NumericStats::Min(probe_stats) ||
		    NumericStats::Max(key_stats) > NumericStats::Max(probe_stats)) {
			return;
		}
	}
	auto selectivity = keys.row_retention * (domain / probe_domain);
	RelationStatisticsHelper::ApplyCardinality(result, probe.cardinality * selectivity);
}

static void RefineCrossProductEquality(const Memo &memo, GroupId input, const LogicalOperator &filter,
                                       const RelationStats &source, RelationStats &result, SearchBudget &budget) {
	if (filter.expressions.size() != 1 || filter.expressions[0]->GetExpressionType() != ExpressionType::COMPARE_EQUAL) {
		return;
	}
	auto representative = memo.GetRepresentativeExpressionId(input);
	const auto &product = memo.GetOperatorSnapshot(representative);
	if (product.GetOperator().type != LogicalOperatorType::LOGICAL_CROSS_PRODUCT) {
		return;
	}
	const auto &args = filter.expressions[0]->Cast<BoundFunctionExpression>().GetChildren();
	const idx_t key = args[0]->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF ? 0 : 1;
	const auto &value = *args[1 - key];
	if (args[key]->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
	    value.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION || value.IsVolatile()) {
		return;
	}
	auto &column = args[key]->Cast<BoundColumnRefExpression>();
	const auto slot = source.FindColumn(column.Binding());
	if (column.Depth() || !slot.IsValid()) {
		return;
	}
	const auto &stats = source.columns[slot.GetIndex()];
	if (!stats.total_domain.IsObserved() || stats.current_domain.distinct_count <= 1) {
		return;
	}
	auto checkpoint = [&]() {
		budget.RecordMandatoryWork();
	};
	auto mapping = memo.GetSlotMapping(input, memo.GetExpressionGroup(representative), checkpoint);
	const auto left_count = product.GetChildOutputBindings()[0].size();
	const bool left = mapping.GetTarget(slot.GetIndex()) < left_count;
	BindingPrefixIndex positions;
	bool opposite = true;
	bool found = false;
	ExpressionIterator::VisitExpression<BoundColumnRefExpression>(value, [&](const BoundColumnRefExpression &ref) {
		checkpoint();
		auto index = positions.Find(
		    source.columns.size(), ref.Binding(), [&](idx_t i) { return source.columns[i].binding; }, checkpoint);
		found = true;
		if (ref.Depth() || !index.IsValid() || (mapping.GetTarget(index.GetIndex()) < left_count) == left) {
			opposite = false;
		}
	});
	if (found && opposite) {
		// Each opposite row supplies one lookup value, not a constant for the whole result.
		auto rows = source.cardinality / stats.current_domain.distinct_count;
		if (rows < result.cardinality) {
			RelationStatisticsHelper::ApplyCardinality(result, rows);
		}
	}
}

NativeStatisticsView
NativeStatisticsProvider::DeriveExpression(GroupExpressionId expression, idx_t depth,
                                           vector<NativeStatisticsView> children,
                                           optional_ptr<const vector<NativeStatisticsScope>> outer) {
	budget.RecordMandatoryWork();
	const bool selected = !children.empty();
	const auto memo_version = memo.GetVersion();
	const auto epoch = memo.GetLogicalPropertiesEpoch();
	if (depth >= 1000) {
		throw InvalidInputException("CBO statistics exceeded dependency depth limit");
	}
	if (!selected) {
		auto cached = FindCurrentStatistics(expression, depth);
		if (cached) {
			return FreezeSnapshotView(*cached, budget);
		}
	}
	auto entry = BeginStatistics(expression);
	auto &snapshot = memo.GetOperatorSnapshot(expression);
	if (snapshot.GetOperator().type == LogicalOperatorType::LOGICAL_CTE_REF ||
	    snapshot.GetOperator().type == LogicalOperatorType::LOGICAL_DELIM_GET) {
		auto source = consumer_sources.find(expression.index);
		if (source == consumer_sources.end() || !source->second.group.IsValid()) {
			throw InvalidInputException("Missing native CTE producer definition");
		}
		auto producer = source->second.group;
		auto producer_expression = memo.GetRepresentativeExpressionId(producer);
		auto input = DeriveExpression(producer_expression, depth + 1);
		if (memo.GetVersion() != memo_version || memo.GetLogicalPropertiesEpoch() != epoch) {
			throw InternalException("Memo changed during CBO CTE statistics derivation");
		}
		CheckCurrent();
		auto mapping = memo.GetSlotMapping(producer, memo.GetExpressionGroup(producer_expression),
		                                   [&]() { budget.RecordMandatoryWork(); });
		auto &owner = memo.GetOperatorSnapshot(source->second.definitions.front());
		auto result = DeriveConsumerStatistics(
		    context, NativeStatisticsView::Remap(std::move(input), mapping, ProducerBindings(owner, snapshot), budget),
		    owner, snapshot, budget);
		entry->statistics = FreezeSnapshotView(result, budget);
		entry->producer_group = producer;
		for (auto definition : consumer_sources.at(expression.index).definitions) {
			budget.RecordMandatoryWork();
			auto owner = memo.GetExpressionGroup(definition);
			entry->definitions.push_back({owner, memo.GetLogicalPropertiesVersion(owner)});
		}
		AddDependency(*entry, producer, true);
		cache.insert_or_assign(expression.index, std::move(entry));
		return result;
	}
	auto covered_source = memo.GetPartitionedSource(expression);
	if (!selected && covered_source.IsValid()) {
		auto result = DeriveExpression(covered_source, depth + 1);
		auto &bindings = snapshot.GetOutputBindings();
		D_ASSERT(result.relation.columns.size() == bindings.size());
		for (idx_t i = 0; i < bindings.size(); i++) {
			budget.RecordMandatoryWork();
			result.relation.columns[i].binding = bindings[i];
		}
		if (memo.GetVersion() != memo_version || memo.GetLogicalPropertiesEpoch() != epoch) {
			throw InternalException("Memo changed during CBO statistics derivation");
		}
		CheckCurrent();
		entry->statistics = FreezeSnapshotView(result, budget);
		entry->origins = cache.at(covered_source.index)->origins;
		entry->dependencies.push_back({memo.GetExpressionGroup(covered_source),
		                               memo.GetLogicalPropertiesVersion(memo.GetExpressionGroup(covered_source)),
		                               cache.at(covered_source.index), true});
		cache.insert_or_assign(expression.index, std::move(entry));
		return result;
	}
	auto scope_index = outer ? IndexOuterStatistics(memo, GetVersion(), *outer, budget) : NativeScopeIndex();
	const auto &groups = memo.GetChildGroups(expression);
	const auto &frozen = snapshot.GetOperator();
	if (!selected && frozen.type == LogicalOperatorType::LOGICAL_PROJECTION && groups.size() == 1 &&
	    memo.GetRepresentativeExpressionId(entry->group) == expression) {
		entry->projection_identity = memo.GetLogicalExpressionIdentity(expression);
		entry->input_version = memo.GetLogicalPropertiesVersion(groups.front());
	}
	const bool borrow_scan = frozen.type == LogicalOperatorType::LOGICAL_GET && groups.empty() &&
	                         frozen.expressions.empty() && !frozen.Cast<LogicalGet>().GetColumnIds().empty();
	auto node = borrow_scan ? nullptr : snapshot.CopyOperatorWithoutChildren();
	const auto &shape = node ? *node : frozen;
	unique_ptr<FunctionData> scan_bind;
	if (borrow_scan && shape.Cast<LogicalGet>().bind_data) {
		// Callbacks can hold mutable state even when their input is const.
		scan_bind = shape.Cast<LogicalGet>().bind_data->Copy();
	}
	vector<reference<const RelationStats>> child_stats;
	vector<vector<optional<TableColumnOrigin>>> child_origins;
	bool known_rows = true;
	children.reserve(groups.size());
	child_origins.reserve(groups.size());
	child_stats.reserve(groups.size());
	for (idx_t i = 0; i < groups.size(); i++) {
		const auto &bindings = snapshot.GetChildOutputBindings()[i];
		auto &origins = child_origins.emplace_back();
		if (!selected) {
			const auto group = groups[i];
			const auto representative = memo.GetRepresentativeExpressionId(group);
			auto input = DeriveExpression(representative, depth + 1);
			// The parent consumes group slots under its own bindings. Map both statistics and origins once.
			auto mapping = memo.GetSlotMapping(group, memo.GetExpressionGroup(representative),
			                                   [&]() { budget.RecordMandatoryWork(); });
			children.push_back(NativeStatisticsView::Remap(std::move(input), mapping, bindings, budget));
			AddDependency(*entry, group);
			const auto &source = cache.at(representative.index)->origins;
			if (!source.empty()) {
				origins.reserve(mapping.GetColumnCount());
				for (idx_t position = 0; position < mapping.GetColumnCount(); position++) {
					budget.RecordMandatoryWork();
					origins.push_back(source[mapping.GetTarget(position)]);
				}
			}
		}
		D_ASSERT(children[i].relation.MatchesBindings(bindings));
		known_rows = known_rows && children[i].rows.IsValid();
		child_stats.push_back(children[i].relation);
		// Only node-local helpers below inspect these layouts; they never estimate the carriers.
		node->children.push_back(make_uniq<LogicalEmptyResult>(snapshot.GetChildOutputTypes()[i], bindings));
	}
	if (node) {
		node->ResolveOperatorTypes();
	}
	column_binding_set_t parameters;
	LogicalFilter scoped_join;
	bool bound_outer = false;
	if (shape.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		auto input = PrepareOuterJoinStatistics(node->Cast<LogicalComparisonJoin>(), children, context, memo, budget,
		                                        scoped_join.expressions);
		if (input) {
			child_stats.clear();
			children.clear();
			children.push_back(std::move(*input));
			child_stats.push_back(children[0].relation);
			vector<LogicalType> types;
			for (auto &column : children[0].columns) {
				budget.RecordMandatoryWork();
				types.push_back(column.type);
			}
			scoped_join.children.push_back(
			    make_uniq<LogicalEmptyResult>(std::move(types), SnapshotBindings(children[0], budget)));
		}
	}
	if (!scoped_join.expressions.empty() || node) {
		auto outer_view = [&](idx_t scope) -> const NativeStatisticsView & {
			return (*outer)[scope].statistics->statistics;
		};
		auto &target = scoped_join.expressions.empty() ? *node : scoped_join;
		bound_outer =
		    BindOuterStatistics(target, children, outer ? &scope_index : nullptr, outer_view, memo, budget, parameters);
	}
	column_binding_map_t<idx_t> equalities;
	if (shape.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN && children.size() == 2 && !bound_outer &&
	    scoped_join.expressions.empty()) {
		equalities = DeriveInnerJoinEqualities(node->Cast<LogicalComparisonJoin>(), children, budget);
	}
	NativeStatisticsView result;
	auto partition = memo.GetPartitionEstimate(expression);
	optional_idx partition_rows;
	bool partition_rows_known = false;
	if (partition) {
		auto source = DeriveGroup(partition->source, depth + 1);
		AddDependency(*entry, partition->source, true);
		auto source_rows = source.GetEstimatedRows();
		if (partition->total_rows) {
			auto cumulative_rows = [&](idx_t prefix) -> idx_t {
				if (prefix >= partition->total_rows) {
					return source_rows;
				}
				auto estimate = uhugeint_t(source_rows) * uhugeint_t(prefix) / uhugeint_t(partition->total_rows);
				D_ASSERT(estimate.upper == 0);
				return static_cast<idx_t>(estimate.lower);
			};
			partition_rows = cumulative_rows(partition->upper_rows) - cumulative_rows(partition->lower_rows);
			partition_rows_known = source.rows.IsValid();
		} else {
			partition_rows = source_rows;
		}
	}
	vector<shared_ptr<BaseStatistics>> group_metadata;
	optional<RelationStats> relation;
	optional_ptr<TableCatalogEntry> scan_table;
	if (shape.type == LogicalOperatorType::LOGICAL_SECURE_VIEW) {
		if (!shape.Cast<LogicalSecureView>().propagate_statistics) {
			// A detached input carrier has no meaningful estimate. Use only the pre-rewrite boundary estimate.
			known_rows = shape.has_estimated_cardinality;
			if (!known_rows) {
				node->SetEstimatedCardinality(1);
			}
		}
		relation = RelationStatisticsHelper::ExtractOperatorStats(*node, context, child_stats);
	} else if (shape.type == LogicalOperatorType::LOGICAL_GET && !children.empty()) {
		relation = RelationStatisticsHelper::ExtractOperatorStats(*node, context, child_stats);
		result.source = known_rows ? StatisticsSource::NATIVE_ESTIMATE : StatisticsSource::UNKNOWN;
	} else if (shape.type == LogicalOperatorType::LOGICAL_GET) {
		const auto &get = shape.Cast<LogicalGet>();
		optional_ptr<const FunctionData> bind_data = borrow_scan ? scan_bind.get() : get.bind_data.get();
		NodeStatistics source_stats(1);
		if (get.function.cardinality && bind_data) {
			budget.RecordMandatoryWork();
			auto source = get.function.cardinality(context, bind_data.get());
			if (source) {
				if (source->has_estimated_cardinality) {
					source_stats.estimated_cardinality = source->estimated_cardinality;
					result.rows = source->estimated_cardinality;
				}
				if (source->has_max_cardinality) {
					source_stats.has_max_cardinality = true;
					source_stats.max_cardinality = source->max_cardinality;
				}
			}
		}
		known_rows = result.rows.IsValid();
		if (borrow_scan) {
			if (get.function.get_table_entry) {
				scan_table = get.function.get_table_entry(bind_data.get());
			}
			ScanStatisticsInput input {get, snapshot.GetOutputBindings(), bind_data, scan_table, true};
			relation = RelationStatisticsHelper::ExtractGetStats(input, context, source_stats, partition_rows);
			if (!scan_table && !partition && get.table_filters.ColumnFilterCount() > 0 &&
			    !get.table_filters.HasMultiColumnFilters() && !get.dynamic_filters && !get.extra_info.sample_options &&
			    relation->cardinality > 1 && get.function.get_partition_stats_bounded && bind_data &&
			    TableFunctionMultiFileWrapper::SupportsBindDataCopy(get.function, *bind_data) &&
			    !Optimizer::OptimizerDisabled(context, OptimizerType::STATISTICS_PROPAGATION)) {
				static constexpr idx_t MAX_EXTERNAL_GROUPS = 1024;
				auto bound = PartitionFilterStatistics::EstimateScanBound(input, context, relation->cardinality,
				                                                          MAX_EXTERNAL_GROUPS,
				                                                          [&]() { budget.RecordMandatoryWork(); });
				if (bound.IsValid() && bound.GetIndex() > 0) {
					RelationStatisticsHelper::ApplyCardinality(*relation, bound.GetIndex());
				}
			}
		} else {
			relation = RelationStatisticsHelper::ExtractGetStats(node->Cast<LogicalGet>(), context, source_stats,
			                                                     partition_rows);
		}
		if (bind_data && !get.GetColumnIds().empty()) {
			for (auto &column : relation->columns) {
				auto &domain = column.current_domain;
				if (column.binding.table_index != get.table_index || domain.IsObserved()) {
					continue;
				}
				auto &id = get.GetColumnIndex(column.binding);
				if (!id.HasPrimaryIndex() || id.HasChildren() || IsVirtualColumn(id.GetPrimaryIndex())) {
					continue;
				}
				auto upper = TableFunctionMultiFileWrapper::DistinctUpperBound(
				    context, get.function, *bind_data, {id.GetPrimaryIndex()}, [&]() { budget.RecordMandatoryWork(); });
				if (upper.IsValid() && domain.distinct_count > upper.GetIndex()) {
					domain = DistinctCount(upper.GetIndex(), DistinctCountSource::COMBINED);
				}
			}
		}
		result.source = known_rows ? StatisticsSource::NATIVE_SOURCE : StatisticsSource::UNKNOWN;
	} else if (shape.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		auto &aggregate = node->Cast<LogicalAggregate>();
		vector<bool> group_key_nullable;
		aggregate.group_stats =
		    DeriveAggregateGroupMetadata(context, aggregate, children[0], budget, group_key_nullable);
		// Structural refinements need real children. Derive from supplied column domains only.
		node->children.clear();
		relation = RelationStatisticsHelper::ExtractAggregationStats(aggregate, child_stats[0], context,
		                                                             &result.grouping_set_rows, group_key_nullable);
		// A complete key domain bounds global rows, but partial groups can recur across partitions.
		const auto &sets = aggregate.grouping_sets;
		const bool complete = sets.empty() || (sets.size() == 1 && sets.front().size() == aggregate.groups.size());
		optional_idx bound;
		if (complete && !aggregate.groups.empty() && aggregate.groups.size() == aggregate.group_stats.size()) {
			bound = 1;
		}
		for (auto &metadata : aggregate.group_stats) {
			if (bound.IsValid()) {
				budget.RecordMandatoryWork();
				auto &key = *aggregate.groups[group_metadata.size()];
				bound = RelationStatisticsHelper::MultiplyCardinalityBounds(bound,
				                                                            GroupKeyBound(key, metadata.get(), budget));
			}
			group_metadata.push_back(metadata ? make_shared_ptr<BaseStatistics>(std::move(*metadata)) : nullptr);
		}
		if (relation) {
			if (bound.IsValid()) {
				if (!partition &&
				    (!relation->max_cardinality.IsValid() || bound.GetIndex() < relation->max_cardinality.GetIndex())) {
					relation->max_cardinality = bound;
				}
				if (relation->cardinality > bound.GetIndex()) {
					RelationStatisticsHelper::ApplyCardinality(*relation, bound.GetIndex());
					if (result.grouping_set_rows.size() == 1) {
						result.grouping_set_rows.front() = relation->cardinality;
					}
				}
			}
			if (!partition) {
				RefineScanGroups(context, memo, groups.front(), snapshot.GetChildOutputBindings().front(), aggregate,
				                 *relation, result.grouping_set_rows, budget);
			}
			DeriveExtremumDomains(aggregate, children[0].relation, *relation, budget);
		}
	} else if (bound_outer && (shape.type == LogicalOperatorType::LOGICAL_FILTER || !scoped_join.expressions.empty())) {
		vector<optional_ptr<const BaseStatistics>> metadata;
		for (auto &column : children[0].columns) {
			budget.RecordMandatoryWork();
			metadata.push_back(column.statistics.get());
		}
		relation = RelationStatisticsHelper::ExtractParameterFilterStats(
		    context, child_stats[0], scoped_join.expressions.empty() ? node->expressions : scoped_join.expressions,
		    snapshot.GetOutputBindings(), parameters, metadata);
	} else if (bound_outer) {
		relation =
		    RelationStatisticsHelper::ExtractOperatorStats(*node, context, child_stats, snapshot.GetOutputBindings());
	} else if (shape.type == LogicalOperatorType::LOGICAL_FILTER && partition_rows.IsValid()) {
		relation =
		    RelationStatisticsHelper::ExtractFilterStats(node->Cast<LogicalFilter>(), child_stats[0], partition_rows);
	} else if (shape.type == LogicalOperatorType::LOGICAL_FILTER && !partition) {
		relation = RelationStatisticsHelper::ExtractRangeFilterStats(node->Cast<LogicalFilter>(), child_stats[0]);
	} else if (shape.type == LogicalOperatorType::LOGICAL_UNION || shape.type == LogicalOperatorType::LOGICAL_EXCEPT ||
	           shape.type == LogicalOperatorType::LOGICAL_INTERSECT) {
		relation = RelationStatisticsHelper::ExtractSetOperationStats(node->Cast<LogicalSetOperation>(), child_stats,
		                                                              child_origins);
	} else if (shape.type == LogicalOperatorType::LOGICAL_TOP_N) {
		auto &topn = node->Cast<LogicalTopN>();
		LogicalLimit limit(BoundLimitNode::ConstantValue(topn.limit), BoundLimitNode::ConstantValue(topn.offset));
		limit.children = std::move(node->children);
		relation = RelationStatisticsHelper::ExtractLimitStats(limit, child_stats[0]);
	} else {
		relation = RelationStatisticsHelper::ExtractOperatorStats(*node, context, child_stats);
	}
	if (relation && shape.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN && children.size() == 2 &&
	    !bound_outer && scoped_join.expressions.empty()) {
		RefineKeyJoin(node->Cast<LogicalComparisonJoin>(), children[0], children[1], *relation);
	}
	if (relation && shape.type == LogicalOperatorType::LOGICAL_FILTER && !bound_outer && !partition) {
		RefineCrossProductEquality(memo, groups[0], shape, children[0].relation, *relation, budget);
	}
	if (!relation) {
		throw NotImplementedException("No local native statistics service for %s", shape.GetName());
	}
	result.relation = std::move(*relation);
	for (idx_t i = 0; i < group_metadata.size(); i++) {
		budget.RecordMandatoryWork();
		if (!group_metadata[i]) {
			continue;
		}
		result.relation.columns[i].base_stats = group_metadata[i];
		result.relation.columns[i].value_bounds = group_metadata[i];
		if (group_metadata[i]->GetStatsType() == StatisticsType::LIST_STATS) {
			result.relation.columns[i].list_stats = group_metadata[i];
		}
	}
	if (partition && shape.type != LogicalOperatorType::LOGICAL_EMPTY_RESULT) {
		if (shape.type != LogicalOperatorType::LOGICAL_FILTER && shape.type != LogicalOperatorType::LOGICAL_GET) {
			RelationStatisticsHelper::ApplyCardinality(result.relation, partition_rows.GetIndex());
			result.grouping_set_rows.clear();
		}
		known_rows = partition_rows_known;
		result.rows = optional_idx();
		result.source = known_rows ? StatisticsSource::NATIVE_ESTIMATE : StatisticsSource::UNKNOWN;
	}
	if (known_rows) {
		result.rows = result.relation.cardinality.GetIndex();
		if (result.source == StatisticsSource::UNKNOWN) {
			result.source = StatisticsSource::NATIVE_ESTIMATE;
		}
	}
	vector<optional<TableColumnOrigin>> origins;
	if (shape.type == LogicalOperatorType::LOGICAL_GET && !partition && children.empty()) {
		budget.RecordMandatoryWork();
		if (borrow_scan) {
			for (idx_t slot = 0; slot < snapshot.GetOutputBindings().size(); slot++) {
				origins.push_back(ColumnOriginHelper::GetScanColumnOrigin(shape.Cast<LogicalGet>(), scan_table, slot));
			}
		} else {
			origins = ColumnOriginHelper::GetTableColumnOrigins(*node);
		}
	} else if (shape.type == LogicalOperatorType::LOGICAL_PROJECTION) {
		origins.resize(result.relation.columns.size());
	}
	vector<BindingPrefixIndex> input_indexes;
	for (idx_t i = 0; i < result.relation.columns.size(); i++) {
		budget.RecordMandatoryWork();
		NativeColumnStatistics column;
		column.type = snapshot.GetOperator().types[i];
		auto &relation_column = result.relation.columns[i];
		auto &domain = relation_column.current_domain;
		if (shape.type == LogicalOperatorType::LOGICAL_PROJECTION) {
			auto bound = CaseResultBound(*node->expressions[i], budget);
			if (bound.IsValid()) {
				// A bound on CASE outputs is not evidence for equality coverage.
				auto cap = [&](DistinctCount &estimate) {
					if (estimate.distinct_count > bound.GetIndex()) {
						estimate = DistinctCount(bound.GetIndex(), DistinctCountSource::CARDINALITY);
					}
				};
				cap(domain);
				cap(relation_column.total_domain);
			}
		}
		if (domain.source != DistinctCountSource::CARDINALITY) {
			column.distinct_count = domain.distinct_count.GetIndex();
		}
		optional<ColumnBinding> input_binding;
		bool equality_only = false;
		const bool own_scan_column = shape.type == LogicalOperatorType::LOGICAL_GET &&
		                             relation_column.binding.table_index == shape.Cast<LogicalGet>().table_index;
		if (shape.type == LogicalOperatorType::LOGICAL_GET && !own_scan_column) {
			input_binding = relation_column.binding;
		} else if (shape.type == LogicalOperatorType::LOGICAL_PROJECTION) {
			optional_ptr<const Expression> expression = *node->expressions[i];
			if (BoundCastExpression::IsCast(*expression)) {
				auto &cast = expression->Cast<BoundFunctionExpression>();
				auto source = BoundCastExpression::SourceType(cast);
				auto &target = cast.GetReturnType();
				if (source.IsIntegral() && target.IsIntegral() && !BoundCastExpression::IsTryCast(cast) &&
				    BoundCastExpression::CastIsInvertibleForEquality(source, target) &&
				    !CastFunctionSet::Get(context).CanOverrideDefaultCast(source, target)) {
					expression = BoundCastExpression::Child(cast);
					equality_only = true;
				}
			}
			if (expression->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
				auto &ref = expression->Cast<BoundColumnRefExpression>();
				if (!ref.Depth()) {
					input_binding = ref.Binding();
				}
			}
		} else if ((shape.type == LogicalOperatorType::LOGICAL_SECURE_VIEW &&
		            shape.Cast<LogicalSecureView>().propagate_statistics) ||
		           shape.type == LogicalOperatorType::LOGICAL_FILTER ||
		           shape.type == LogicalOperatorType::LOGICAL_ORDER_BY ||
		           shape.type == LogicalOperatorType::LOGICAL_TOP_N ||
		           shape.type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER ||
		           shape.type == LogicalOperatorType::LOGICAL_UNNEST ||
		           shape.type == LogicalOperatorType::LOGICAL_WINDOW ||
		           shape.type == LogicalOperatorType::LOGICAL_LIMIT ||
		           shape.type == LogicalOperatorType::LOGICAL_SAMPLE ||
		           shape.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT ||
		           ((shape.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
		             shape.type == LogicalOperatorType::LOGICAL_ANY_JOIN) &&
		            node->Cast<LogicalJoin>().join_type == JoinType::INNER)) {
			input_binding = result.relation.columns[i].binding;
		}
		bool inherited = false;
		if (input_binding) {
			for (idx_t child_index = 0; child_index < children.size(); child_index++) {
				auto &child = children[child_index];
				const auto &columns = child.relation.columns;
				optional_idx slot;
				if (columns.size() <= 16 || result.relation.columns.size() <= 16) {
					slot = child.relation.FindColumn(*input_binding);
				} else {
					if (input_indexes.empty()) {
						input_indexes.resize(children.size());
					}
					slot = input_indexes[child_index].Find(
					    columns.size(), *input_binding, [&](idx_t index) { return columns[index].binding; },
					    [&]() { budget.RecordMandatoryWork(); });
				}
				if (!slot.IsValid()) {
					continue;
				}
				auto &source = child.columns[slot.GetIndex()];
				if (children.size() == 1 && !bound_outer && scoped_join.expressions.empty() &&
				    (equality_only || column.type.EqualsIncludingCollation(source.type))) {
					column.equality_group = source.equality_group;
					if (equality_only) {
						relation_column.semi_anti_join_domain_evidence =
						    columns[slot.GetIndex()].semi_anti_join_domain_evidence;
					}
				}
				if (!equality_only && column.type.EqualsIncludingCollation(source.type)) {
					inherited = true;
					column.statistics = source.statistics;
					if (!relation_column.value_bounds && relation_column.base_stats) {
						relation_column.value_bounds = columns[slot.GetIndex()].value_bounds;
					}
					if (!equalities.empty()) {
						auto group = equalities.find(*input_binding);
						if (group != equalities.end()) {
							column.equality_group = group->second;
						}
					}
					if (shape.type == LogicalOperatorType::LOGICAL_PROJECTION &&
					    slot.GetIndex() < child_origins[child_index].size()) {
						origins[i] = child_origins[child_index][slot.GetIndex()];
					}
				}
				if ((equality_only || inherited) && !column.distinct_count.IsValid() &&
				    source.distinct_count.IsValid()) {
					column.distinct_count =
					    MinValue(source.distinct_count.GetIndex(), result.relation.cardinality.GetIndex());
				}
				break;
			}
		}
		// An inherited column may intentionally carry no metadata.
		if (!inherited) {
			if (shape.type == LogicalOperatorType::LOGICAL_PROJECTION &&
			    node->expressions[i]->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
				column.statistics = make_shared_ptr<BaseStatistics>(
				    BaseStatistics::FromConstant(node->expressions[i]->Cast<BoundConstantExpression>().GetValue()));
			} else if (i < group_metadata.size()) {
				column.statistics = group_metadata[i];
			} else if ((own_scan_column || shape.type == LogicalOperatorType::LOGICAL_PROJECTION ||
			            shape.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
			            shape.type == LogicalOperatorType::LOGICAL_DELIM_JOIN ||
			            shape.type == LogicalOperatorType::LOGICAL_ASOF_JOIN ||
			            shape.type == LogicalOperatorType::LOGICAL_ANY_JOIN ||
			            shape.type == LogicalOperatorType::LOGICAL_POSITIONAL_JOIN) &&
			           relation_column.base_stats &&
			           relation_column.base_stats->GetType().EqualsIncludingCollation(column.type)) {
				column.statistics = make_shared_ptr<BaseStatistics>(relation_column.base_stats->Copy());
			}
		}
		auto domain_bound = result.relation.columns[i].semi_anti_join_domain_evidence.GetDomainBound();
		if (column.distinct_count.IsValid() && domain_bound.IsValid()) {
			column.distinct_count = MinValue(column.distinct_count.GetIndex(), domain_bound.GetIndex());
		}
		result.width_bytes = MinValue(
		    std::numeric_limits<double>::max(),
		    result.width_bytes + NativeStatisticsView::EstimateTypeWidth(column.type, result.has_variable_width,
		                                                                 [&]() { budget.RecordMandatoryWork(); }));
		result.columns.push_back(std::move(column));
	}
	if (memo.GetVersion() != memo_version || memo.GetLogicalPropertiesEpoch() != epoch) {
		throw InternalException("Memo changed during CBO statistics derivation");
	}
	CheckCurrent();
	if (!selected) {
		entry->statistics = FreezeSnapshotView(result, budget);
	}
	bool has_origin = false;
	for (auto &origin : origins) {
		budget.RecordMandatoryWork();
		has_origin = has_origin || origin.has_value();
	}
	if (has_origin) {
		entry->origins = std::move(origins);
	}
	if (!selected) {
		cache.insert_or_assign(expression.index, std::move(entry));
	}
	return result;
}

} // namespace duckdb
