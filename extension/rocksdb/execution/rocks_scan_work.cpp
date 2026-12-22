#include "rocks_planning_facts.hpp"
#include "rocks_scan_work.hpp"
#include "duckdb/logging/planning_callback_profiler.hpp"
#include "../storage/storage_reservation.hpp"
#include "../storage/workspace_limit.h"
#include "duckdb/common/error_data.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/rocksdb/column_page_synopsis.hpp"

#include <algorithm>
#include <array>
#include <numeric>
#include <tuple>

namespace duckdb::rocks_storage {
// Detached copies share the attachment budget. No snapshot or request reservation escapes planning.
struct CachedPlanningLayout {
	struct IntegerRange {
		uint32_t group_id, column, page, rows;
		int64_t minimum, maximum;
		bool nullable, has_null;

		static bool CanStore(const ScanSynopsisRange &range) {
			auto plain = [](const LogicalType &type) {
				return type.id() == LogicalTypeId::BIGINT && !type.HasAlias() && !type.HasExtensionInfo();
			};
			auto endpoint = [&](const std::optional<Value> &value) {
				return value && !value->IsNull() && plain(value->type());
			};
			return plain(range.type) && range.values && endpoint(range.values->minimum) &&
			       endpoint(range.values->maximum);
		}
	};
	explicit CachedPlanningLayout(BufferManager &manager) : memory(manager, 0) {
	}
	StorageReservation memory;
	StorageSourceIdentity identity;
	idx_t input_limit;
	TableId table;
	TabletId tablet;
	TabletStats stats;
	vector<BaseScanPageLayout> pages;
	vector<DeltaScanChunkLayout> chunks;
	vector<ScanSynopsisRange> ranges;
	vector<IntegerRange> integer_ranges;
	static void Remember(RocksCatalog &catalog, BufferManager &manager, StorageSourceIdentity identity, TableId table,
	                     TabletId tablet, bool keyed, idx_t input_limit, const TabletStats &stats,
	                     const std::shared_ptr<const CachedPlanningLayout> &previous);
};

std::shared_ptr<const CachedPlanningLayout> RocksCatalog::GetPlanningLayout(bool keyed) {
	std::unique_lock<std::mutex> guard(planning_layout_lock, std::try_to_lock);
	return guard ? (keyed ? planning_layout : keyless_planning_layout) : nullptr;
}

namespace {
constexpr idx_t MAX_FACT_BYTES = 16ULL << 20;
constexpr idx_t MAX_FACT_ENTRIES = 65536;
using Admission = migration::storage_common::WorkspaceMemoryAdmission;
using Charge = migration::storage_common::WorkspaceMemoryReservation;

std::shared_ptr<Charge> Reserve(const std::shared_ptr<Admission> &workspace, idx_t bytes, ClientContext &context) {
	migration::storage_common::WorkspaceMemoryReservationBuilder builder(workspace, false);
	auto added = builder.addBytes(MaxValue<idx_t>(bytes, 1));
	if (!added.isOk()) {
		throw OutOfMemoryException("Scan facts index capacity: %s", added.message());
	}
	migration::storage_common::OperationContext operation;
	operation.workspaceWait = migration::storage_common::WorkspaceWaitPolicy::kNoWait;
	auto result = builder.reserve(operation);
	if (!result.isOk()) {
		context.InterruptCheck();
		throw OutOfMemoryException("Scan facts workspace: %s", result.status().message());
	}
	return std::make_shared<Charge>(std::move(result).value());
}

// Live layouts interleave columns by page, with optional group summaries first.
template <class RANGE>
bool OrderPageSets(const RANGE &values, idx_t width, vector<idx_t> &indices) {
	if (!width) {
		return false;
	}
	for (idx_t first = 0; first < values.size();) {
		const auto group = values[first].group_id;
		auto end = first + 1;
		while (end < values.size() && values[end].group_id == group) {
			++end;
		}
		if ((end < values.size() && values[end].group_id < group) || (end - first) % width) {
			return false;
		}
		const auto sets = (end - first) / width;
		const bool summaries = values[first].page_ordinal == synopsis::GROUP_PAGE;
		for (idx_t set = 0; set < sets; ++set) {
			const auto page = summaries && !set ? synopsis::GROUP_PAGE : set - idx_t(summaries);
			const auto offset = page == synopsis::GROUP_PAGE ? sets - 1 : page;
			for (idx_t column = 0; column < width; ++column) {
				const auto at = first + set * width + column;
				if (values[at].column_ordinal != column || values[at].page_ordinal != page) {
					return false;
				}
				indices[first + column * sets + offset] = at;
			}
		}
		first = end;
	}
	return true;
}

template <class RANGE>
vector<idx_t> Order(const RANGE &values, idx_t width, ClientContext &context) {
	vector<idx_t> indices(values.size());
	if (OrderPageSets(values, width, indices)) {
		context.InterruptCheck();
		return indices;
	}
	std::iota(indices.begin(), indices.end(), idx_t(0));
	std::sort(indices.begin(), indices.end(), [&](idx_t a, idx_t b) {
		return std::tie(values[a].group_id, values[a].column_ordinal, values[a].page_ordinal) <
		       std::tie(values[b].group_id, values[b].column_ordinal, values[b].page_ordinal);
	});
	context.InterruptCheck();
	return indices;
}

struct Layout {
	TabletStats stats;
	std::shared_ptr<Charge> indices_charge;
	vector<idx_t> base, delta, ranges;
	bool synopsis_complete = false;
};
struct RangeWork {
	struct TextBound {
		std::array<char, 16> bytes {};
		uint32_t length = 0;
		PredicateOperator operation = PredicateOperator::EQUAL;
		bool operator==(const TextBound &) const = default;
	};
	struct Key {
		uint64_t projection = 0, early = 0, final = 0;
		idx_t batch_rows = 0, filter_count = 0;
		int64_t lower = 0, upper = 0;
		uint32_t bound_column = 0;
		std::array<TextBound, 2> bounds;
		PredicateOperator comparison = PredicateOperator::EQUAL;
		bool pruning_only = false;
		bool staged_equality = false;
		bool operator==(const Key &) const = default;
	};
	Key key;
	TableScanWork work;
};
struct SourceFacts {
	shared_ptr<RocksTableEntry> entry;
	shared_ptr<StorageSnapshot> view;
	bool filtering = false, captured = false, complete = false;
	StorageTableInfo table;
	std::shared_ptr<Admission> workspace;
	vector<Layout> layouts;
	std::optional<RangeWork> ordinary_range, staged_range;
};
struct ScanWorkState final : public TableFunctionInfo {
	explicit ScanWorkState(BufferManager &manager) : metadata(manager, sizeof(*this) + 1024), bytes(metadata.bytes) {
	}
	void Grow(idx_t amount) {
		if (amount > MAX_FACT_BYTES - bytes || input_bytes > MAX_FACT_BYTES - bytes - amount) {
			throw OutOfMemoryException("Scan facts metadata capacity");
		}
		metadata.Resize(bytes + amount);
		bytes += amount;
	}
	optional_ptr<SourceFacts> Find(const shared_ptr<RocksTableEntry> &entry, const shared_ptr<StorageSnapshot> &view,
	                               bool filtering, ClientContext &context) {
		for (auto &source : sources) {
			context.InterruptCheck();
			if (source->entry->oid == entry->oid && source->entry->Owner().GetOid() == entry->Owner().GetOid() &&
			    source->view == view && source->filtering == filtering) {
				return source.get();
			}
		}
		if (exhausted) {
			return nullptr;
		}
		try {
			const auto columns = entry->GetColumns().PhysicalColumnCount();
			if (columns > MAX_FACT_BYTES / sizeof(StorageColumn) / 2) {
				throw OutOfMemoryException("Scan facts schema capacity");
			}
			Grow(sizeof(SourceFacts) + 2048 + columns * sizeof(StorageColumn) * 2 + 64 * sizeof(Layout) * 2);
			if (sources.size() == sources.capacity()) {
				const auto next = MaxValue<idx_t>(1, sources.capacity() * 2);
				Grow(next * sizeof(unique_ptr<SourceFacts>) * 2);
				sources.reserve(next);
			}
			auto source = make_uniq<SourceFacts>();
			source->entry = entry;
			source->view = view;
			source->filtering = filtering;
			sources.push_back(std::move(source));
			return sources.back().get();
		} catch (const std::bad_alloc &) {
			exhausted = true;
		} catch (const std::exception &error) {
			context.InterruptCheck();
			if (ErrorData(error).Type() != ExceptionType::OUT_OF_MEMORY) {
				throw;
			}
			exhausted = true;
		}
		return nullptr;
	}
	StorageReservation metadata;
	idx_t bytes, input_bytes = 0, entries = 0;
	bool exhausted = false;
	vector<unique_ptr<SourceFacts>> sources;
};

static TabletStats ReadPlanningLayout(SourceFacts &source, TabletId tablet, const StatsOptions &limits,
                                      ClientContext &context) {
	auto &catalog = source.entry->Owner();
	const auto table = source.entry->oid;
	auto read = [&] {
		return source.view->GetStats(table, tablet, limits, source.workspace);
	};
	if ((!catalog.Domain()->Options().read_only && !source.table.definition.primary_key_column) ||
	    source.table.definition.tablets.size() != 1 || !limits.collect_synopsis ||
	    PlanningFactsState::Current(context)) {
		return read();
	}
	auto identity = source.view->GetSourceIdentity();
	if (!identity) {
		return read();
	}
	const bool keyed = source.table.definition.primary_key_column != 0;
	auto hit = catalog.GetPlanningLayout(keyed);
	if (hit && hit->identity == *identity && hit->table == table && hit->tablet == tablet &&
	    hit->stats.group_count <= limits.max_groups && hit->input_limit == limits.max_input_bytes) {
		context.InterruptCheck();
		auto result = hit->stats;
		result.base_layout->owner = result.delta_layout->owner = result.synopsis_layout->owner = hit;
		if (!hit->integer_ranges.empty()) {
			struct ExpandedRanges {
				std::shared_ptr<Charge> memory;
				vector<ScanSynopsisRange> ranges;
			};
			try {
				const auto count = hit->integer_ranges.size();
				auto charge = Reserve(source.workspace, 1024 + count * sizeof(ScanSynopsisRange), context);
				auto expanded = std::make_shared<ExpandedRanges>();
				expanded->memory = std::move(charge);
				expanded->ranges.reserve(count);
				for (const auto &range : hit->integer_ranges) {
					expanded->ranges.push_back({range.group_id, range.column, range.page, range.rows,
					                            LogicalType::BIGINT, range.nullable,
					                            ScanSynopsisRange::Values {range.has_null, Value::BIGINT(range.minimum),
					                                                       Value::BIGINT(range.maximum)}});
				}
				result.synopsis_layout->ranges = expanded->ranges;
				result.synopsis_layout->owner = std::move(expanded);
			} catch (const std::bad_alloc &) {
				context.InterruptCheck();
				return read();
			} catch (const OutOfMemoryException &) {
				context.InterruptCheck();
				return read();
			}
		}
		return result;
	}
	auto stats = read();
	if (stats.has_more || !stats.visible_row_count || !stats.base_layout || !stats.delta_layout ||
	    !stats.synopsis_layout) {
		return stats;
	}
	CachedPlanningLayout::Remember(catalog, BufferManager::GetBufferManager(*context.db), std::move(*identity), table,
	                               tablet, keyed, limits.max_input_bytes, stats, hit);
	return stats;
}
} // namespace

void CachedPlanningLayout::Remember(RocksCatalog &catalog, BufferManager &manager, StorageSourceIdentity identity,
                                    TableId table, TabletId tablet, bool keyed, idx_t input_limit,
                                    const TabletStats &stats,
                                    const std::shared_ptr<const CachedPlanningLayout> &previous) {
	// Skip replacement while another plan owns the slot or another producer has already filled it.
	std::unique_lock<std::mutex> guard(catalog.planning_layout_lock, std::try_to_lock);
	auto &slot = keyed ? catalog.planning_layout : catalog.keyless_planning_layout;
	if (!guard || slot != previous) {
		return;
	}
	// Avoid copying layouts for successive write statements on different snapshots.
	if (!catalog.Domain()->Options().read_only &&
	    (catalog.observed_table != table || catalog.observed_sequence != identity.native_sequence)) {
		catalog.observed_table = table;
		catalog.observed_sequence = identity.native_sequence;
		return;
	}
	if (previous.use_count() > 2) {
		return;
	}
	const auto pages = stats.base_layout->pages;
	const auto chunks = stats.delta_layout->chunks;
	const auto ranges = stats.synopsis_layout->ranges;
	idx_t bytes = 2048 + pages.size_bytes() + chunks.size_bytes() + ranges.size_bytes();
	for (const auto &range : ranges) {
		if (range.values && range.type.id() == LogicalTypeId::VARCHAR) {
			for (const auto &value : {&range.values->minimum, &range.values->maximum}) {
				if (*value) {
					bytes += StringValue::Get(**value).capacity() + 128;
				}
			}
		}
	}
	// Allow for vector capacity and the owners of variable-length endpoints.
	constexpr idx_t MAX_CACHED_BYTES = 1ULL << 20;
	auto &other = keyed ? catalog.keyless_planning_layout : catalog.planning_layout;
	const auto available = MAX_CACHED_BYTES - (other ? other->memory.bytes : 0);
	// A compact layout must not displace an ordinary layout or block its admission once idle.
	const bool compact = bytes > MAX_CACHED_BYTES / 2;
	const bool replace_other = !compact && bytes > available / 2;
	if (replace_other && (other.use_count() != 1 || other->integer_ranges.empty())) {
		return;
	}
	if (compact) {
		// Only complete BIGINT bounds can be restored without retaining a Value or type owner.
		bytes = 2048 + pages.size_bytes() + chunks.size_bytes() + ranges.size() * sizeof(IntegerRange);
		if (!catalog.Domain()->Options().read_only || (previous && previous->integer_ranges.empty()) ||
		    bytes > available / 2 || !std::all_of(ranges.begin(), ranges.end(), IntegerRange::CanStore)) {
			return;
		}
	}
	try {
		auto saved = std::make_shared<CachedPlanningLayout>(manager);
		if (!saved->memory.TryGrow(bytes * 2)) {
			return;
		}
		saved->identity = std::move(identity);
		saved->input_limit = input_limit;
		saved->table = table;
		saved->tablet = tablet;
		saved->pages.assign(pages.begin(), pages.end());
		saved->chunks.assign(chunks.begin(), chunks.end());
		if (compact) {
			saved->integer_ranges.reserve(ranges.size());
			for (const auto &range : ranges) {
				saved->integer_ranges.push_back({range.group_id, range.column_ordinal, range.page_ordinal,
				                                 range.row_count, range.values->minimum->GetValueUnsafe<int64_t>(),
				                                 range.values->maximum->GetValueUnsafe<int64_t>(), range.nullable,
				                                 range.values->has_null});
			}
		} else {
			saved->ranges.assign(ranges.begin(), ranges.end());
		}
		auto &copy = saved->stats;
		copy = stats;
		copy.base_layout->owner.reset();
		copy.delta_layout->owner.reset();
		copy.synopsis_layout->owner.reset();
		copy.base_layout->pages = saved->pages;
		copy.delta_layout->chunks = saved->chunks;
		copy.synopsis_layout->ranges = saved->ranges;
		if (replace_other) {
			other.reset();
		}
		slot = std::move(saved);
	} catch (const std::bad_alloc &) {
	} catch (const OutOfMemoryException &) {
	}
}

namespace {
void CaptureLive(SourceFacts &source, ScanWorkState &state, ClientContext &context) {
	if (source.captured) {
		return;
	}
	source.layouts.clear();
	source.workspace.reset();
	try {
		source.table = source.view->Table(source.entry->oid);
		if (source.table.definition.columns.size() != source.entry->GetColumns().PhysicalColumnCount() ||
		    source.table.definition.tablets.size() > 64) {
			throw OutOfMemoryException("Scan facts source capacity");
		}
		source.workspace = source.view->CreateReadWorkspace();
		source.layouts.reserve(source.table.definition.tablets.size());
		StatsOptions limits;
		limits.collect_base_layout = limits.collect_delta_layout = limits.collect_visible_rows = true;
		limits.collect_synopsis = source.filtering;
		limits.max_input_bytes = MAX_FACT_BYTES - state.bytes - state.input_bytes;
		idx_t entries = 0, input = 0;
		for (auto tablet : source.table.definition.tablets) {
			context.InterruptCheck();
			if (!limits.max_groups || !limits.max_input_bytes) {
				throw OutOfMemoryException("Scan facts observation capacity");
			}
			Layout layout;
			layout.stats = ReadPlanningLayout(source, tablet, limits, context);
			const auto &stats = layout.stats;
			if (stats.has_more || !stats.base_layout || !stats.delta_layout || !stats.visible_row_count ||
			    stats.base_layout->publication_revision != stats.delta_layout->publication_revision ||
			    stats.base_layout->delta_page_rows != stats.delta_layout->delta_page_rows) {
				throw OutOfMemoryException("Scan facts layout is incomplete");
			}
			const auto base = stats.base_layout->pages.size(), delta = stats.delta_layout->chunks.size();
			if (base >= MAX_FACT_ENTRIES - state.entries - entries ||
			    delta >= MAX_FACT_ENTRIES - state.entries - entries - base) {
				throw OutOfMemoryException("Scan facts layout entry capacity");
			}
			entries += base + delta;
			idx_t ranges = 0;
			if (source.filtering && stats.synopsis_layout) {
				if (stats.synopsis_layout->publication_revision != stats.base_layout->publication_revision) {
					throw InvalidInputException("Scan facts synopsis differs from its captured layout");
				}
				if (stats.synopsis_layout->ranges.size() < MAX_FACT_ENTRIES - state.entries - entries) {
					ranges = stats.synopsis_layout->ranges.size();
					layout.synopsis_complete = true;
					entries += ranges;
				}
			}
			layout.indices_charge = Reserve(source.workspace, (base + delta + ranges) * sizeof(idx_t) + 256, context);
			layout.base = Order(stats.base_layout->pages, source.table.definition.columns.size(), context);
			layout.delta.resize(delta);
			std::iota(layout.delta.begin(), layout.delta.end(), idx_t(0));
			const auto chunks = stats.delta_layout->chunks;
			std::sort(layout.delta.begin(), layout.delta.end(), [&](idx_t a, idx_t b) {
				return std::tie(chunks[a].group_id, chunks[a].column_ordinal, chunks[a].chunk_ordinal) <
				       std::tie(chunks[b].group_id, chunks[b].column_ordinal, chunks[b].chunk_ordinal);
			});
			if (layout.synopsis_complete) {
				layout.ranges = Order(stats.synopsis_layout->ranges, source.table.definition.columns.size(), context);
			}
			limits.max_groups -= uint32_t(stats.group_count);
			limits.max_input_bytes -= stats.input_bytes;
			input += stats.input_bytes;
			source.layouts.push_back(std::move(layout));
		}
		context.InterruptCheck();
		state.input_bytes += input;
		state.entries += entries;
		source.complete = true;
	} catch (const std::bad_alloc &) {
		context.InterruptCheck();
	} catch (const std::exception &error) {
		context.InterruptCheck();
		if (ErrorData(error).Type() != ExceptionType::OUT_OF_MEMORY) {
			throw;
		}
	}
	if (!source.complete) {
		source.layouts.clear();
		source.workspace.reset();
	}
	source.captured = true;
}

void Capture(SourceFacts &source, ScanWorkState &state, ClientContext &context,
             const shared_ptr<PlanningFactsState> &facts, std::optional<idx_t> facts_source) {
	if (source.captured) {
		return;
	}
	if (!facts_source) {
		CaptureLive(source, state, context);
		return;
	}
	bool observed = false;
	auto observe = [&]() -> std::optional<vector<TabletStats>> {
		observed = true;
		const auto entries = state.entries, input = state.input_bytes;
		CaptureLive(source, state, context);
		state.entries = entries;
		state.input_bytes = input;
		if (!source.complete) {
			return std::nullopt;
		}
		vector<TabletStats> result;
		result.reserve(source.layouts.size());
		for (const auto &layout : source.layouts) {
			result.push_back(layout.stats);
		}
		return result;
	};
	auto archived = facts->Layouts(*facts_source, observe, facts);
	if (observed) {
		source.layouts.clear();
		source.workspace.reset();
		source.complete = false;
	}
	source.captured = true;
	if (!archived) {
		return;
	}
	try {
		source.table = source.view->Table(source.entry->oid);
		source.workspace = source.view->CreateReadWorkspace();
		source.layouts.reserve(archived->size());
		idx_t entries = 0, input = 0, tablet = 0;
		for (const auto &stats : *archived) {
			const auto head = source.view->TabletHead(source.entry->oid, source.table.definition.tablets[tablet++]);
			if (head.publication_revision != stats.base_layout->publication_revision ||
			    head.delta_page_rows != stats.base_layout->delta_page_rows) {
				throw InvalidInputException("Archived layout publication differs from source tablet");
			}
			context.InterruptCheck();
			const auto base = stats.base_layout->pages.size(), delta = stats.delta_layout->chunks.size();
			const auto ranges = stats.synopsis_layout ? stats.synopsis_layout->ranges.size() : 0;
			if (base + delta + ranges > MAX_FACT_ENTRIES - state.entries - entries ||
			    stats.input_bytes > MAX_FACT_BYTES - state.bytes - state.input_bytes - input) {
				throw OutOfMemoryException("Archived scan facts observation capacity");
			}
			entries += base + delta + ranges;
			input += stats.input_bytes;
			Layout layout;
			layout.stats = stats;
			layout.synopsis_complete = stats.synopsis_layout.has_value();
			layout.indices_charge = Reserve(source.workspace, (base + delta + ranges) * sizeof(idx_t) + 256, context);
			layout.base = Order(stats.base_layout->pages, source.table.definition.columns.size(), context);
			layout.delta.resize(delta);
			std::iota(layout.delta.begin(), layout.delta.end(), idx_t(0));
			const auto chunks = stats.delta_layout->chunks;
			std::sort(layout.delta.begin(), layout.delta.end(), [&](idx_t a, idx_t b) {
				return std::tie(chunks[a].group_id, chunks[a].column_ordinal, chunks[a].chunk_ordinal) <
				       std::tie(chunks[b].group_id, chunks[b].column_ordinal, chunks[b].chunk_ordinal);
			});
			if (layout.synopsis_complete) {
				layout.ranges = Order(stats.synopsis_layout->ranges, source.table.definition.columns.size(), context);
			}
			source.layouts.push_back(std::move(layout));
		}
		state.entries += entries;
		state.input_bytes += input;
		source.complete = true;
	} catch (const std::bad_alloc &) {
		context.InterruptCheck();
	} catch (const std::exception &error) {
		context.InterruptCheck();
		if (ErrorData(error).Type() != ExceptionType::OUT_OF_MEMORY) {
			throw;
		}
	}
	if (!source.complete) {
		source.layouts.clear();
		source.workspace.reset();
	}
}

std::pair<uint32_t, uint64_t> DeltaRangeBounds(const BaseScanPageLayout &page, uint32_t rows_per_range) {
	D_ASSERT(page.row_count && rows_per_range);
	return {page.first_row_ordinal / rows_per_range,
	        (uint64_t(page.first_row_ordinal) + page.row_count - 1) / rows_per_range};
}

static std::optional<RangeWork::Key> RangeKey(const SourceFacts &source, const vector<uint32_t> &columns,
                                              const vector<ColumnPredicate> &predicates, idx_t filter_count,
                                              optional_ptr<const StagedScanWork> staged, bool pruning_only) {
	const auto &schema = source.table.definition.columns;
	if (schema.empty() || schema.size() > 64 || predicates.empty() || predicates.size() > 2) {
		return std::nullopt;
	}
	RangeWork::Key key;
	key.pruning_only = pruning_only;
	for (const auto &predicate : predicates) {
		if (!predicate.value || predicate.value->IsNull() || predicate.value->type().HasAlias() ||
		    !predicate.column_id || predicate.column_id != predicates.front().column_id) {
			return std::nullopt;
		}
	}
	if (predicates.size() == 1) {
		const auto &predicate = predicates.front();
		if (predicate.value->type() != LogicalType::BIGINT || predicate.value->type().HasExtensionInfo()) {
			return std::nullopt;
		}
		if (predicate.operation == PredicateOperator::EQUAL) {
			if (!staged || filter_count > 1 || predicate.column_id != schema.front().column_id) {
				return std::nullopt;
			}
			key.staged_equality = true;
		} else if (predicate.operation == PredicateOperator::GREATER ||
		           predicate.operation == PredicateOperator::GREATER_OR_EQUAL ||
		           predicate.operation == PredicateOperator::LESS ||
		           predicate.operation == PredicateOperator::LESS_OR_EQUAL) {
			key.bound_column = predicate.column_id;
			key.comparison = predicate.operation;
		} else {
			return std::nullopt;
		}
		key.lower = predicate.value->GetValue<int64_t>();
	} else if (predicates[0].value->type() == LogicalType::BIGINT &&
	           predicates[1].value->type() == LogicalType::BIGINT) {
		if (!pruning_only || predicates[0].column_id != schema.front().column_id ||
		    predicates[0].operation != PredicateOperator::GREATER_OR_EQUAL ||
		    predicates[1].operation != PredicateOperator::LESS_OR_EQUAL) {
			return std::nullopt;
		}
		key.lower = predicates[0].value->GetValue<int64_t>();
		key.upper = predicates[1].value->GetValue<int64_t>();
	} else {
		key.bound_column = predicates.front().column_id;
		for (idx_t i = 0; i < predicates.size(); ++i) {
			const auto &predicate = predicates[i];
			if (!predicate.value->type().EqualsIncludingCollation(LogicalType::VARCHAR)) {
				return std::nullopt;
			}
			auto &bound = key.bounds[i];
			const auto &value = StringValue::Get(*predicate.value);
			if (value.size() > bound.bytes.size()) {
				return std::nullopt;
			}
			bound.operation = predicate.operation;
			bound.length = uint32_t(value.size());
			std::copy(value.begin(), value.end(), bound.bytes.begin());
		}
	}
	auto mask = [](const vector<uint32_t> &input) {
		uint64_t bits = 0;
		for (auto column : input) {
			bits |= uint64_t(1) << column;
		}
		return bits;
	};
	key.projection = mask(columns);
	key.filter_count = key.staged_equality ? 0 : filter_count;
	if (staged) {
		key.early = mask(staged->early_columns);
		key.final = mask(staged->final_columns);
		key.batch_rows = staged->batch_rows;
	}
	return key;
}

unique_ptr<TableScanWork> Estimate(const SourceFacts &source, const vector<uint32_t> &columns,
                                   optional_ptr<const vector<ColumnPredicate>> predicates, idx_t filter_count,
                                   ClientContext &context, optional_ptr<const StagedScanWork> staged,
                                   bool pruning_only) {
	const bool filtered = source.filtering && predicates && !predicates->empty();
	auto work = make_uniq<TableScanWork>();
	const auto &schema = source.table.definition;
	vector<uint32_t> predicate_columns;
	if (filtered) {
		for (const auto &predicate : *predicates) {
			const auto found =
			    std::find_if(schema.columns.begin(), schema.columns.end(),
			                 [&](const StorageColumn &col) { return col.column_id == predicate.column_id; });
			if (found == schema.columns.end()) {
				throw InvalidInputException("Scan facts predicate has no physical column");
			}
			ValidateColumnPredicate(*found, predicate);
			if (!std::binary_search(columns.begin(), columns.end(), uint32_t(found - schema.columns.begin()))) {
				return nullptr;
			}
			predicate_columns.push_back(uint32_t(found - schema.columns.begin()));
		}
	}
	double synopsis_regions = 0;
	for (const auto &layout : source.layouts) {
		context.InterruptCheck();
		if (filtered && (!layout.synopsis_complete || layout.base.empty())) {
			return nullptr;
		}
		const auto pages = layout.stats.base_layout->pages;
		const auto chunks = layout.stats.delta_layout->chunks;
		auto page = [&](idx_t at) -> const BaseScanPageLayout & {
			return pages[layout.base[at]];
		};
		auto may_read = [&](uint32_t group, uint32_t ordinal) {
			if (!filtered) {
				return true;
			}
			const auto ranges = layout.stats.synopsis_layout->ranges;
			for (idx_t i = 0; i < predicates->size();) {
				const auto column = predicate_columns[i];
				const auto start = i++;
				while (i < predicates->size() && predicate_columns[i] == column) {
					++i;
				}
				const auto key = std::make_tuple(group, column, ordinal);
				const auto found = std::lower_bound(layout.ranges.begin(), layout.ranges.end(), key,
				                                    [&](idx_t at, const auto &wanted) {
					                                    return std::tie(ranges[at].group_id, ranges[at].column_ordinal,
					                                                    ranges[at].page_ordinal) < wanted;
				                                    });
				if (found == layout.ranges.end() || std::tie(ranges[*found].group_id, ranges[*found].column_ordinal,
				                                             ranges[*found].page_ordinal) != key) {
					throw OutOfMemoryException("Scan facts synopsis is incomplete");
				}
				const auto &range = ranges[*found];
				if (!range.values) {
					continue;
				}
				synopsis::ColumnSynopsis summary;
				summary.group = range.group_id;
				summary.column = range.column_ordinal;
				summary.page = range.page_ordinal;
				summary.rows = range.row_count;
				summary.has_null = range.values->has_null;
				summary.has_non_null = range.values->minimum.has_value();
				summary.minimum = range.values->minimum;
				summary.maximum = range.values->maximum;
				auto bounds = std::span<const ColumnPredicate>(*predicates).subspan(start, i - start);
				if (!synopsis::MayMatchAll(schema.columns[column], summary, bounds)) {
					return false;
				}
			}
			return true;
		};
		uint64_t candidate_rows = 0;
		double batches = 0;
		for (idx_t begin = 0; begin < layout.base.size();) {
			context.InterruptCheck();
			const auto group = page(begin).group_id;
			auto end = begin;
			while (end < layout.base.size() && page(end).group_id == group) {
				++end;
			}
			auto pk_end = begin;
			while (pk_end < end && page(pk_end).column_ordinal == 0) {
				++pk_end;
			}
			const auto count = pk_end - begin;
			if (!count || end - begin != count * schema.columns.size()) {
				return nullptr;
			}
			// The first column defines the page boundaries for every other column.
			auto at = pk_end;
			for (idx_t column = 1; column < schema.columns.size(); ++column) {
				for (auto reference = begin; reference < pk_end; ++reference, ++at) {
					const auto &value = page(at), &pk = page(reference);
					if (value.column_ordinal != column || value.page_ordinal != pk.page_ordinal ||
					    value.first_row_ordinal != pk.first_row_ordinal || value.row_count != pk.row_count) {
						return nullptr;
					}
				}
			}
			const bool group_match = may_read(group, UINT32_MAX);
			++synopsis_regions;
			for (idx_t ordinal = 0; group_match && ordinal < count; ++ordinal) {
				context.InterruptCheck();
				const auto &pk = page(begin + ordinal);
				const bool match = may_read(group, pk.page_ordinal);
				++synopsis_regions;
				if (!match) {
					continue;
				}
				candidate_rows += pk.row_count;
				if (staged) {
					batches += (uint64_t(pk.row_count) + staged->batch_rows - 1) / staged->batch_rows;
				}
				const double ordinary_reads = *layout.stats.visible_row_count == layout.stats.row_count ? 2 : 1;
				for (auto column : columns) {
					double reads = ordinary_reads;
					if (staged) {
						const bool early =
						    std::binary_search(staged->early_columns.begin(), staged->early_columns.end(), column);
						const bool final =
						    std::binary_search(staged->final_columns.begin(), staged->final_columns.end(), column);
						const double page_batches =
						    (uint64_t(pk.row_count) + staged->batch_rows - 1) / staged->batch_rows;
						reads = early   ? (*layout.stats.visible_row_count ? 2 : 1)
						        : final ? 2 * MinValue(page_batches, double(*layout.stats.visible_row_count))
						                : 0;
					}
					if (!reads) {
						continue;
					}
					const auto &value = page(begin + column * count + ordinal);
					work->base_gets += reads;
					work->base_bytes += reads * value.encoded_bytes;
					if (!column && source.table.definition.primary_key_column) {
						continue;
					}
					const auto [first, last] = DeltaRangeBounds(value, layout.stats.base_layout->delta_page_rows);
					work->delta_gets += reads * (last - first + 1);
					const auto key = std::make_tuple(group, column, first);
					auto found = std::lower_bound(layout.delta.begin(), layout.delta.end(), key,
					                              [&](idx_t at, const auto &wanted) {
						                              return std::tie(chunks[at].group_id, chunks[at].column_ordinal,
						                                              chunks[at].chunk_ordinal) < wanted;
					                              });
					for (; found != layout.delta.end(); ++found) {
						const auto &chunk = chunks[*found];
						if (chunk.group_id != group || chunk.column_ordinal != column || chunk.chunk_ordinal > last) {
							break;
						}
						work->delta_bytes += reads * chunk.encoded_bytes;
					}
				}
			}
			begin = end;
		}
		const auto native_rows =
		    filtered ? MinValue(candidate_rows, *layout.stats.visible_row_count) : *layout.stats.visible_row_count;
		if (filtered && !pruning_only) {
			work->storage_predicate_evaluations += double(native_rows) * predicates->size();
		}
		work->native_filter_rows += double(native_rows) * filter_count;
		if (staged) {
			work->candidate_batches += MinValue(batches, double(*layout.stats.visible_row_count));
			work->selection_rows += native_rows;
		}
	}
	// Keep predicate order during pruning, then charge each distinct column once per region.
	if (filtered) {
		std::sort(predicate_columns.begin(), predicate_columns.end());
		auto end = std::unique(predicate_columns.begin(), predicate_columns.end());
		work->synopsis_gets = synopsis_regions * double(end - predicate_columns.begin());
	}
	return work;
}
} // namespace

unique_ptr<TableScanWork>
EstimateRocksScanWork(ClientContext &context, const LogicalGet &get, shared_ptr<TableFunctionInfo> &state,
                      const shared_ptr<RocksTableEntry> &entry, const shared_ptr<StorageSnapshot> &view, bool filtering,
                      optional_ptr<const vector<ColumnPredicate>> predicates, optional_ptr<const StagedScanWork> staged,
                      shared_ptr<PlanningFactsState> facts, std::optional<idx_t> facts_source,
                      std::optional<idx_t> lookup_key_bytes, idx_t lookup_keys, bool pruning_only) {
	PlanningCallbackProfiler<> profile(context, "work", "Rocks planning");
	try {
		context.InterruptCheck();
		for (const auto &column : get.GetColumnIds()) {
			if (column.HasChildren() || column.GetPrimaryIndex() == COLUMN_IDENTIFIER_ROW_ID) {
				return nullptr;
			}
		}
		if (!state) {
			state = make_shared_ptr<ScanWorkState>(BufferManager::GetBufferManager(*context.db));
		}
		auto &cache = state->Cast<ScanWorkState>();
		auto source = cache.Find(entry, view, filtering, context);
		if (!source) {
			return nullptr;
		}
		Capture(*source, cache, context, facts, facts_source);
		profile.Mark(0);
		if (!source->complete) {
			return nullptr;
		}
		auto scratch = Reserve(source->workspace,
		                       source->table.definition.columns.size() *
		                               (sizeof(uint32_t) * 4 + (lookup_key_bytes ? sizeof(uint64_t) * 2 : 0)) +
		                           (predicates ? predicates->size() * sizeof(uint32_t) * 2 : 0) + 256,
		                       context);
		vector<uint32_t> columns;
		for (const auto &column : get.GetColumnIds()) {
			const auto logical = column.GetPrimaryIndex();
			if (logical == COLUMN_IDENTIFIER_EMPTY) {
				continue;
			}
			const auto &schema = source->table.definition.columns;
			const auto found = std::find_if(schema.begin(), schema.end(),
			                                [&](const StorageColumn &col) { return col.column_id == logical + 1; });
			if (found == schema.end()) {
				return nullptr;
			}
			columns.push_back(uint32_t(found - schema.begin()));
		}
		std::sort(columns.begin(), columns.end());
		columns.erase(std::unique(columns.begin(), columns.end()), columns.end());
		profile.Mark(1);
		if (lookup_key_bytes) {
			// LookupColumns always reads the PK, even when every value column is pruned.
			if (columns.empty() || columns.front() != 0) {
				columns.insert(columns.begin(), 0);
			}
			auto result = make_uniq<TableScanWork>();
			vector<uint64_t> base_bytes(columns.size()), delta_bytes(columns.size());
			for (const auto &layout : source->layouts) {
				context.InterruptCheck();
				result->index_gets += double(lookup_keys);
				result->index_bytes += double(*lookup_key_bytes) + 8 * double(lookup_keys);
				result->native_filter_rows += double(lookup_keys) * get.table_filters.ColumnFilterCount();
				std::fill(base_bytes.begin(), base_bytes.end(), 0);
				std::fill(delta_bytes.begin(), delta_bytes.end(), 0);
				auto observe = [&](uint32_t column, uint64_t bytes, vector<uint64_t> &values) {
					const auto found = std::lower_bound(columns.begin(), columns.end(), column);
					if (found != columns.end() && *found == column) {
						const auto index = idx_t(found - columns.begin());
						values[index] = MaxValue(values[index], bytes);
					}
				};
				uint64_t max_ranges = 0;
				for (const auto &page : layout.stats.base_layout->pages) {
					context.FastInterruptCheck();
					observe(page.column_ordinal, page.encoded_bytes, base_bytes);
					if (!page.column_ordinal && columns.size() > 1) {
						const auto [first, last] = DeltaRangeBounds(page, layout.stats.base_layout->delta_page_rows);
						max_ranges = MaxValue(max_ranges, last - first + 1);
					}
				}
				for (const auto &chunk : layout.stats.delta_layout->chunks) {
					context.FastInterruptCheck();
					observe(chunk.column_ordinal, chunk.encoded_bytes, delta_bytes);
				}
				// Budget a separate hit page per key and every Delta range that page can intersect.
				const auto delta_reads = double(lookup_keys) * double(max_ranges);
				for (idx_t index = 0; index < columns.size(); ++index) {
					result->base_gets += base_bytes[index] ? double(lookup_keys) : 0;
					result->base_bytes += double(lookup_keys) * double(base_bytes[index]);
					result->delta_gets += columns[index] ? delta_reads : 0;
					result->delta_bytes += delta_reads * double(delta_bytes[index]);
				}
			}
			return result;
		}
		StagedScanWork physical;
		if (staged) {
			if (!staged->batch_rows) {
				return nullptr;
			}
			physical.batch_rows = staged->batch_rows;
			auto resolve = [&](const vector<uint32_t> &ids, vector<uint32_t> &out) {
				const auto &schema = source->table.definition.columns;
				for (auto id : ids) {
					const auto found = std::find_if(schema.begin(), schema.end(),
					                                [&](const StorageColumn &col) { return col.column_id == id; });
					if (found == schema.end()) {
						throw InvalidInputException("Staged work column is absent");
					}
					out.push_back(uint32_t(found - schema.begin()));
				}
				std::sort(out.begin(), out.end());
				out.erase(std::unique(out.begin(), out.end()), out.end());
			};
			resolve(staged->early_columns, physical.early_columns);
			resolve(staged->final_columns, physical.final_columns);
		}
		const auto filter_count = get.table_filters.ColumnFilterCount();
		// Alternatives can cost the same predicates on this captured layout.
		auto &previous = staged ? source->staged_range : source->ordinary_range;
		const auto key = source->filtering && predicates ? RangeKey(*source, columns, *predicates, filter_count,
		                                                            staged ? &physical : nullptr, pruning_only)
		                                                 : std::nullopt;
		if (key && previous && previous->key == *key) {
			auto work = make_uniq<TableScanWork>(previous->work);
			// A single native filter visits exactly the staged selection, even across tablets.
			if (key->staged_equality) {
				work->native_filter_rows = filter_count ? work->selection_rows : 0;
			}
			return work;
		}
		auto result =
		    Estimate(*source, columns, predicates, filter_count, context, staged ? &physical : nullptr, pruning_only);
		if (key && result) {
			previous = RangeWork {*key, *result};
		}
		return result;
	} catch (const std::bad_alloc &) {
		context.InterruptCheck();
	} catch (const std::exception &error) {
		context.InterruptCheck();
		if (ErrorData(error).Type() != ExceptionType::OUT_OF_MEMORY) {
			throw;
		}
	}
	return nullptr;
}
} // namespace duckdb::rocks_storage
