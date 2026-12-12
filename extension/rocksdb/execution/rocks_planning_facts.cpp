#include "rocks_planning_facts.hpp"
#include "../storage/storage_reservation.hpp"
#include "../storage/storage_domain_internal.hpp"
#include "../storage/column_statistics.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/value_operations/value_operations.hpp"
#include "duckdb/rocksdb/column_page_synopsis.hpp"
#include <algorithm>
#include <set>
#include <tuple>

namespace duckdb::rocks_storage {
namespace {
constexpr const char *STATE_KEY = "rocks_planning_facts";
constexpr idx_t MAX_PAYLOAD = 16ULL << 20;
constexpr idx_t MAX_ALLOCATION = 64ULL << 20;
constexpr idx_t MAX_ENTRIES = 65536;

struct Usage {
	idx_t payload = 0, allocation = 4096, entries = 0;
	void Add(idx_t bytes, idx_t allocated, idx_t count = 0) {
		if (bytes > MAX_PAYLOAD - payload || allocated > MAX_ALLOCATION - allocation || count > MAX_ENTRIES - entries) {
			throw OutOfMemoryException("Planning facts retention limit exceeded");
		}
		payload += bytes;
		allocation += allocated;
		entries += count;
	}
};

void MeasureValue(Usage &usage, const std::optional<Value> &value) {
	if (!value) {
		return;
	}
	domain_detail::Require(value->type() == LogicalType::BIGINT || value->type() == LogicalType::VARCHAR ||
	                           value->type() == LogicalType::DOUBLE || value->type() == LogicalType::BOOLEAN,
	                       "Invalid planning endpoint type");
	if (value->type().id() == LogicalTypeId::VARCHAR) {
		const auto &text = StringValue::Get(*value);
		usage.Add(text.size(), text.capacity() + 128);
	}
}

void MeasureColumns(Usage &usage, const PlanningColumnFacts &columns) {
	if (columns.values.size() > MAX_ENTRIES || columns.values.capacity() > MAX_ALLOCATION / sizeof(ColumnStatistics)) {
		throw OutOfMemoryException("Planning column facts exceed retention limits");
	}
	usage.Add(32 + columns.values.size() * 64, sizeof(columns) + columns.values.capacity() * sizeof(ColumnStatistics),
	          columns.values.size());
	for (const auto &column : columns.values) {
		MeasureValue(usage, column.minimum);
		MeasureValue(usage, column.maximum);
	}
}

void MeasureLayouts(Usage &usage, const vector<PlanningTabletFacts> &layouts) {
	if (layouts.size() > 64 || layouts.capacity() > MAX_ALLOCATION / sizeof(PlanningTabletFacts)) {
		throw OutOfMemoryException("Planning tablet facts exceed retention limits");
	}
	usage.Add(layouts.size() * 128, layouts.capacity() * sizeof(PlanningTabletFacts), layouts.size());
	for (const auto &layout : layouts) {
		if (layout.base.size() > MAX_ENTRIES || layout.delta.size() > MAX_ENTRIES ||
		    layout.synopsis.size() > MAX_ENTRIES ||
		    layout.base.capacity() > MAX_ALLOCATION / sizeof(BaseScanPageLayout) ||
		    layout.delta.capacity() > MAX_ALLOCATION / sizeof(DeltaScanChunkLayout) ||
		    layout.synopsis.capacity() > MAX_ALLOCATION / sizeof(ScanSynopsisRange)) {
			throw OutOfMemoryException("Planning layout arrays exceed retention limits");
		}
		usage.Add(layout.base.size() * 24 + layout.delta.size() * 32 + layout.synopsis.size() * 64,
		          layout.base.capacity() * sizeof(BaseScanPageLayout) +
		              layout.delta.capacity() * sizeof(DeltaScanChunkLayout) +
		              layout.synopsis.capacity() * sizeof(ScanSynopsisRange),
		          layout.base.size() + layout.delta.size() + layout.synopsis.size());
		for (const auto &range : layout.synopsis) {
			StoragePhysicalType(range.type);
			if (range.values) {
				MeasureValue(usage, range.values->minimum);
				MeasureValue(usage, range.values->maximum);
			}
		}
	}
}

auto PageKey(const BaseScanPageLayout &page) {
	return std::tie(page.group_id, page.column_ordinal, page.page_ordinal);
}
auto RangeKey(const ScanSynopsisRange &range) {
	return std::tie(range.group_id, range.column_ordinal, range.page_ordinal);
}
auto LayoutDeltaKey(const DeltaScanChunkLayout &chunk) {
	return std::tie(chunk.group_id, chunk.column_ordinal, chunk.chunk_ordinal);
}

void ValidateLayout(const PlanningTabletFacts &layout, const StorageTableDefinition &schema, uint64_t snapshot,
                    BufferManager &manager) {
	using domain_detail::Require;
	Require(layout.delta_page_rows && layout.visible_rows <= layout.row_count && layout.input_bytes <= MAX_PAYLOAD &&
	            layout.snapshot_sequence == snapshot && (layout.synopsis_complete || layout.synopsis.empty()),
	        "Invalid archived layout declaration");
	idx_t at = 0;
	uint32_t previous_group = 0;
	uint64_t total = 0, groups = 0, pages = 0;
	while (at < layout.base.size()) {
		const auto group = layout.base[at].group_id;
		Require(group > previous_group && group != UINT32_MAX, "Archived Base groups are not canonical");
		uint64_t group_rows = 0;
		const auto start = at;
		idx_t first_column_end = start;
		for (idx_t column = 0; column < schema.columns.size(); ++column) {
			uint64_t rows = 0, ordinal = 0;
			Require(at < layout.base.size() && layout.base[at].group_id == group &&
			            layout.base[at].column_ordinal == column,
			        "Archived Base column is missing");
			while (at < layout.base.size() && layout.base[at].group_id == group &&
			       layout.base[at].column_ordinal == column) {
				const auto &page = layout.base[at++];
				Require(page.page_ordinal == ordinal++ && page.first_row_ordinal == rows && page.row_count &&
				            page.encoded_bytes && page.row_count <= UINT32_MAX - rows,
				        "Invalid archived Base page");
				if (column) {
					Require(ordinal <= first_column_end - start, "Archived Base page grids differ");
					const auto &pk = layout.base[start + ordinal - 1];
					Require(pk.first_row_ordinal == page.first_row_ordinal && pk.row_count == page.row_count,
					        "Archived Base page grids differ");
				}
				rows += page.row_count;
			}
			if (!column) {
				group_rows = rows;
				first_column_end = at;
				pages += ordinal;
			} else {
				Require(rows == group_rows && ordinal == first_column_end - start, "Archived Base columns differ");
			}
		}
		Require(group_rows <= UINT64_MAX - total, "Archived Base row count overflow");
		total += group_rows;
		++groups;
		previous_group = group;
	}
	Require(total == layout.row_count && groups == layout.group_count && pages == layout.page_count,
	        "Archived layout totals differ from Base");
	idx_t base_at = 0;
	uint32_t delta_group = 0;
	uint64_t group_rows = 0;
	for (idx_t i = 0; i < layout.delta.size(); ++i) {
		const auto &chunk = layout.delta[i];
		Require((!i || LayoutDeltaKey(layout.delta[i - 1]) < LayoutDeltaKey(chunk)) && chunk.group_id &&
		            chunk.column_ordinal && chunk.column_ordinal < schema.columns.size() && chunk.encoded_bytes >= 32,
		        "Invalid or unordered archived Delta chunk");
		if (delta_group != chunk.group_id) {
			while (base_at < layout.base.size() && layout.base[base_at].group_id < chunk.group_id) {
				++base_at;
			}
			Require(base_at < layout.base.size() && layout.base[base_at].group_id == chunk.group_id,
			        "Archived Delta has no Base group");
			group_rows = 0;
			for (auto p = base_at;
			     p < layout.base.size() && layout.base[p].group_id == chunk.group_id && !layout.base[p].column_ordinal;
			     ++p) {
				group_rows += layout.base[p].row_count;
			}
			delta_group = chunk.group_id;
		}
		const auto first = uint64_t(chunk.chunk_ordinal) * layout.delta_page_rows;
		Require(first < group_rows && chunk.first_row_ordinal == first &&
		            chunk.covered_rows == MinValue<uint64_t>(layout.delta_page_rows, group_rows - first),
		        "Archived Delta range differs from Base");
	}
	if (!layout.synopsis_complete) {
		return;
	}
	for (idx_t i = 1; i < layout.synopsis.size(); ++i) {
		Require(RangeKey(layout.synopsis[i - 1]) < RangeKey(layout.synopsis[i]),
		        "Archived synopsis is unordered or duplicated");
	}
	idx_t range_at = 0, page_at = 0;
	while (page_at < layout.base.size()) {
		const auto group = layout.base[page_at].group_id;
		for (idx_t column = 0; column < schema.columns.size(); ++column) {
			const auto range_start = range_at;
			uint32_t rows = 0;
			while (page_at < layout.base.size() && layout.base[page_at].group_id == group &&
			       layout.base[page_at].column_ordinal == column) {
				const auto &page = layout.base[page_at++];
				Require(range_at < layout.synopsis.size(), "Archived page synopsis is missing");
				const auto &range = layout.synopsis[range_at++];
				Require(RangeKey(range) == PageKey(page) && range.row_count == page.row_count,
				        "Archived synopsis page differs from Base");
				rows += page.row_count;
			}
			Require(range_at < layout.synopsis.size(), "Archived group synopsis is missing");
			const auto &whole = layout.synopsis[range_at++];
			Require(whole.group_id == group && whole.column_ordinal == column && whole.page_ordinal == UINT32_MAX &&
			            whole.row_count == rows,
			        "Archived group synopsis differs from Base");
			for (idx_t i = range_start; i < range_at; ++i) {
				const auto &range = layout.synopsis[i];
				const auto &definition = schema.columns[column];
				Require(range.type.EqualsIncludingCollation(definition.type) && range.nullable == definition.nullable,
				        "Archived synopsis schema differs");
				if (!range.values) {
					continue;
				}
				const auto &values = *range.values;
				Require(bool(values.minimum) == bool(values.maximum) && (values.minimum || values.has_null) &&
				            (!values.has_null || definition.nullable),
				        "Invalid archived synopsis values");
				for (const auto *endpoint : {&values.minimum, &values.maximum}) {
					Require(!*endpoint || ((*endpoint)->type().EqualsIncludingCollation(definition.type) &&
					                       !(*endpoint)->IsNull()),
					        "Archived synopsis endpoint type differs");
				}
				synopsis::ColumnSynopsis summary;
				summary.group = group;
				summary.column = uint32_t(column);
				summary.page = range.page_ordinal;
				summary.rows = range.row_count;
				summary.has_null = values.has_null;
				summary.has_non_null = values.minimum.has_value();
				summary.minimum = values.minimum;
				summary.maximum = values.maximum;
				const auto encoded = synopsis::Encode(definition, summary, manager.GetBufferAllocator());
				synopsis::Decode(definition, encoded, group, uint32_t(column), range.page_ordinal, range.row_count,
				                 manager.GetBufferAllocator());
				if (i + 1 < range_at && whole.values) {
					Require(bool(whole.values->minimum) == bool(whole.values->maximum),
					        "Archived group synopsis bounds are incomplete");
					Require((!values.has_null || whole.values->has_null) && (!values.minimum || whole.values->minimum),
					        "Archived group synopsis does not cover page");
					if (values.minimum) {
						Require(ValueOperations::LessThanEquals(*whole.values->minimum, *values.minimum) &&
						            ValueOperations::LessThanEquals(*values.maximum, *whole.values->maximum),
						        "Archived group bounds do not cover page");
					}
				}
			}
		}
	}
	Require(range_at == layout.synopsis.size(), "Archived synopsis has extra ranges");
}

vector<uint32_t> CaptureBatchRows(const StorageTableDefinition &table, const StorageOptions &options) {
	vector<uint32_t> columns;
	columns.reserve(table.columns.size());
	for (const auto &column : table.columns) {
		columns.push_back(column.column_id);
	}
	vector<uint32_t> rows(table.columns.size() + 1, 0);
	for (idx_t count = 0; count < rows.size(); ++count) {
		try {
			rows[count] = uint32_t(MinValue<idx_t>(
			    STANDARD_VECTOR_SIZE,
			    StorageReadRowCapacity(options, table, std::span<const uint32_t>(columns.data(), count), false)));
		} catch (const std::exception &error) {
			if (ErrorData(error).Type() != ExceptionType::INVALID_INPUT) {
				throw;
			}
			break;
		}
	}
	return rows;
}

void MeasureRecord(Usage &usage, const PlanningSourceRecord &record) {
	const auto &definition = record.table.definition;
	if (definition.columns.size() > MAX_ENTRIES || definition.tablets.size() > MAX_ENTRIES ||
	    definition.columns.capacity() > MAX_ALLOCATION / sizeof(StorageColumn) ||
	    definition.tablets.capacity() > MAX_ALLOCATION / sizeof(TabletId)) {
		throw OutOfMemoryException("Planning source schema exceeds retention limits");
	}
	for (const auto &column : definition.columns) {
		StoragePhysicalType(column.type);
		domain_detail::Require(!column.type.HasAlias() && (column.type.id() != LogicalTypeId::VARCHAR ||
		                                                   StringType::GetCollation(column.type).empty()),
		                       "Noncanonical planning schema type");
	}
	usage.Add(512 + record.identity.database_id.size() + definition.columns.size() * 32 + definition.tablets.size() * 8,
	          record.identity.database_id.capacity() + 1 + definition.columns.capacity() * sizeof(StorageColumn) +
	              definition.tablets.capacity() * sizeof(TabletId) + 128,
	          1 + definition.columns.size() + definition.tablets.size());
	if (record.read_batch_rows.size() > MAX_ENTRIES ||
	    record.read_batch_rows.capacity() > MAX_ALLOCATION / sizeof(uint32_t)) {
		throw OutOfMemoryException("Planning batch policy exceeds retention limits");
	}
	usage.Add(record.read_batch_rows.size() * sizeof(uint32_t), record.read_batch_rows.capacity() * sizeof(uint32_t),
	          record.read_batch_rows.size());
	if (record.additional_early_columns.size() > MAX_ENTRIES ||
	    record.additional_early_columns.capacity() > MAX_ALLOCATION / sizeof(uint32_t)) {
		throw OutOfMemoryException("Planning dependency capacity exceeded");
	}
	usage.Add(record.additional_early_columns.size() * sizeof(uint32_t),
	          record.additional_early_columns.capacity() * sizeof(uint32_t), record.additional_early_columns.size());
	if (record.columns) {
		MeasureColumns(usage, *record.columns);
	}
	if (record.layouts) {
		MeasureLayouts(usage, *record.layouts);
	}
}

Usage Measure(const vector<PlanningSourceRecord> &records) {
	Usage usage;
	if (records.size() > MAX_ENTRIES || records.capacity() > MAX_ALLOCATION / sizeof(PlanningSourceRecord)) {
		throw OutOfMemoryException("Planning source count exceeds retention limits");
	}
	usage.Add(0, records.capacity() * sizeof(PlanningSourceRecord) + records.size() * 128);
	for (const auto &record : records) {
		MeasureRecord(usage, record);
	}
	return usage;
}

auto SourceKey(const PlanningSourceRecord &record) {
	const auto &snapshot = record.identity.descriptor;
	return std::tie(record.identity.database_id, snapshot.catalog_id, record.schema_id, record.table.table_id,
	                snapshot.schema_version, snapshot.manifest_version, snapshot.commit_version,
	                record.identity.native_sequence);
}

struct SourceLess {
	using is_transparent = void;
	const vector<PlanningSourceRecord> &records;
	bool operator()(idx_t a, idx_t b) const {
		return SourceKey(records[a]) < SourceKey(records[b]);
	}
	bool operator()(idx_t a, const PlanningSourceRecord &b) const {
		return SourceKey(records[a]) < SourceKey(b);
	}
	bool operator()(const PlanningSourceRecord &a, idx_t b) const {
		return SourceKey(a) < SourceKey(records[b]);
	}
};

void Validate(const PlanningSourceRecord &record, BufferManager &manager) {
	using namespace domain_detail;
	Require(record.protocol_version == 2, "Unknown planning facts protocol");
	Require(!record.identity.database_id.empty() && record.identity.database_id.size() <= 256 && record.schema_id &&
	            record.table.table_id && record.identity.descriptor.catalog_id &&
	            record.table.schema_version <= record.identity.descriptor.schema_version &&
	            record.table.write_version <= record.identity.descriptor.commit_version,
	        "Invalid planning source identity");
	ValidateDefinition(record.table.definition);
	Require(record.read_batch_rows.size() == record.table.definition.columns.size() + 1,
	        "Archived source batch policy is missing");
	uint32_t previous = STANDARD_VECTOR_SIZE;
	for (auto rows : record.read_batch_rows) {
		Require(rows <= previous, "Invalid archived source batch capacity");
		previous = rows;
	}
	Require(record.dependencies_captured || (!record.additional_early_known && record.additional_early_columns.empty()),
	        "Uncaptured source dependencies contain values");
	Require(record.additional_early_known || record.additional_early_columns.empty(),
	        "Unknown source dependencies contain columns");
	vector<uint32_t> attributes;
	for (const auto &column : record.table.definition.columns) {
		attributes.push_back(column.column_id);
	}
	std::sort(attributes.begin(), attributes.end());
	uint32_t previous_column = 0;
	for (auto column : record.additional_early_columns) {
		Require(column > previous_column && std::binary_search(attributes.begin(), attributes.end(), column),
		        "Invalid archived source dependency column");
		previous_column = column;
	}
	Require(record.cardinality_captured || !record.visible_rows, "Uncaptured planning cardinality contains a value");
	Require(record.columns_captured || !record.columns, "Uncaptured planning columns contain values");
	Require(record.layouts_captured || !record.layouts, "Uncaptured planning layout contains values");
	if (record.layouts) {
		Require(record.layouts->size() == record.table.definition.tablets.size(),
		        "Archived tablet layout count differs");
		uint64_t visible = 0;
		for (idx_t i = 0; i < record.layouts->size(); ++i) {
			const auto &layout = (*record.layouts)[i];
			Require(layout.tablet == record.table.definition.tablets[i] &&
			            (!layout.synopsis_complete || record.storage_filtering),
			        "Archived layout tablet or policy differs");
			ValidateLayout(layout, record.table.definition, record.identity.native_sequence, manager);
			Require(layout.visible_rows <= UINT64_MAX - visible, "Archived visible row overflow");
			visible += layout.visible_rows;
		}
		Require(!record.visible_rows || *record.visible_rows == visible, "Archived cardinality differs from layouts");
		if (record.columns) {
			Require(record.layouts->size() == 1 &&
			            record.columns->publication_revision == record.layouts->front().publication_revision,
			        "Archived column statistics publication differs from layout");
		}
	}
	if (record.columns) {
		const auto &input = *record.columns;
		Require(record.table.definition.tablets.size() == 1 &&
		            input.snapshot_sequence == record.identity.native_sequence && input.source_sequence != UINT64_MAX &&
		            input.snapshot_sequence == input.source_sequence + 1 &&
		            (!record.visible_rows || *record.visible_rows == input.row_count),
		        "Archived column statistics differ from source snapshot");
		Require(input.values.size() == record.table.definition.columns.size(),
		        "Archived column count differs from schema");
		for (idx_t i = 0; i < input.values.size(); ++i) {
			const auto &column = input.values[i];
			const auto &type = record.table.definition.columns[i].type;
			Require((!column.minimum || column.minimum->type().EqualsIncludingCollation(type)) &&
			            (!column.maximum || column.maximum->type().EqualsIncludingCollation(type)),
			        "Archived endpoint type differs from schema");
		}
		statistics::Values values {input.snapshot_sequence, input.source_sequence, input.publication_revision,
		                           input.row_count, input.values};
		const auto encoded = statistics::Encode(record.table.definition, values, manager.GetBufferAllocator());
		statistics::Decode(record.table.definition, encoded, manager.GetBufferAllocator());
	}
}
} // namespace

struct PlanningFactsArchive::State {
	State(shared_ptr<DatabaseInstance> owner, idx_t bytes)
	    : owner(std::move(owner)), memory(BufferManager::GetBufferManager(*this->owner), bytes) {
	}
	shared_ptr<DatabaseInstance> owner;
	StorageReservation memory;
	vector<PlanningSourceRecord> records;
	bool complete = true;
};

struct PlanningFactsState::State {
	State(shared_ptr<DatabaseInstance> owner, PlanningFactsMode mode)
	    : owner(std::move(owner)), mode(mode), memory(BufferManager::GetBufferManager(*this->owner), 4096),
	      index(SourceLess {records}) {
	}
	shared_ptr<DatabaseInstance> owner;
	PlanningFactsMode mode;
	StorageReservation memory;
	vector<PlanningSourceRecord> records;
	std::set<idx_t, SourceLess> index;
	Usage usage;
	bool started = false, complete = true;
	uint64_t live = 0, hits = 0;
};

PlanningFactsArchive::PlanningFactsArchive() = default;
PlanningFactsArchive::~PlanningFactsArchive() = default;
PlanningFactsArchive::PlanningFactsArchive(PlanningFactsArchive &&) noexcept = default;
PlanningFactsArchive &PlanningFactsArchive::operator=(PlanningFactsArchive &&) noexcept = default;
const vector<PlanningSourceRecord> &PlanningFactsArchive::Records() const {
	if (!state) {
		throw InvalidInputException("Planning archive is not initialized");
	}
	return state->records;
}
bool PlanningFactsArchive::Complete() const {
	return state && state->complete;
}

PlanningFactsState::PlanningFactsState(ClientContext &context, PlanningFactsMode mode) {
	if (mode != PlanningFactsMode::Live && mode != PlanningFactsMode::Capture && mode != PlanningFactsMode::Archive) {
		throw InvalidInputException("Invalid planning facts mode");
	}
	state = make_uniq<State>(context.db, mode);
}
PlanningFactsState::~PlanningFactsState() = default;
shared_ptr<PlanningFactsState> PlanningFactsState::Current(ClientContext &context) {
	return context.GetContext().GetRegisteredState().Get<PlanningFactsState>(STATE_KEY);
}
PlanningFactsMode PlanningFactsState::Mode() const {
	std::lock_guard<std::mutex> guard(lock);
	return state->mode;
}

std::optional<idx_t> PlanningFactsState::BindSource(StorageSourceIdentity identity, ObjectId schema,
                                                    StorageTableInfo table, bool filtering,
                                                    const StorageOptions &options) {
	std::lock_guard<std::mutex> guard(lock);
	state->started = true;
	PlanningSourceRecord input;
	input.identity = std::move(identity);
	input.schema_id = schema;
	input.table = std::move(table);
	input.storage_filtering = filtering;
	std::optional<StorageReservation> preparation;
	try {
		if (input.table.definition.columns.size() >= MAX_ENTRIES) {
			throw OutOfMemoryException("Planning batch policy column limit");
		}
		preparation.emplace(BufferManager::GetBufferManager(*state->owner),
		                    (input.table.definition.columns.size() * 2 + 1) * sizeof(uint32_t) + 256);
		input.read_batch_rows = CaptureBatchRows(input.table.definition, options);
	} catch (const std::bad_alloc &) {
		if (state->mode == PlanningFactsMode::Archive) {
			throw;
		}
		state->complete = false;
		return std::nullopt;
	} catch (const OutOfMemoryException &) {
		if (state->mode == PlanningFactsMode::Archive) {
			throw;
		}
		state->complete = false;
		return std::nullopt;
	}
	const auto found = state->index.find(input);
	if (found != state->index.end()) {
		const auto &record = state->records[*found];
		if (!domain_detail::SameTableDefinition(input.table.definition, record.table.definition) ||
		    input.table.schema_version != record.table.schema_version ||
		    input.table.write_version != record.table.write_version) {
			throw InvalidInputException("Archived source schema differs from current binding");
		}
		if (input.read_batch_rows != record.read_batch_rows) {
			throw InvalidInputException("Archived source batch capacity differs from current binding");
		}
		if (state->mode == PlanningFactsMode::Capture && filtering != record.storage_filtering) {
			throw InvalidInputException("Source policy changed during facts capture");
		}
		return *found;
	}
	if (state->mode == PlanningFactsMode::Archive) {
		throw InvalidInputException("Missing archived source or source snapshot changed");
	}
	try {
		auto estimate = state->usage;
		MeasureRecord(estimate, input);
		const auto capacity = state->records.size() == state->records.capacity()
		                          ? MaxValue<idx_t>(1, state->records.capacity() * 2)
		                          : state->records.capacity();
		if (capacity > MAX_ALLOCATION / sizeof(PlanningSourceRecord)) {
			throw OutOfMemoryException("Planning facts source capacity exceeded");
		}
		estimate.Add(0, (capacity - state->records.capacity()) * sizeof(PlanningSourceRecord) + 128);
		auto growing = estimate;
		growing.Add(0, capacity != state->records.capacity() ? state->records.capacity() * sizeof(PlanningSourceRecord)
		                                                     : 0);
		state->memory.Resize(growing.allocation);
		if (capacity > state->records.capacity()) {
			state->records.reserve(capacity);
		}
		const auto index = state->records.size();
		state->records.push_back(std::move(input));
		try {
			state->index.insert(index);
		} catch (...) {
			state->records.pop_back();
			throw;
		}
		state->usage = estimate;
		state->memory.Resize(state->usage.allocation);
		return index;
	} catch (const std::bad_alloc &) {
		state->complete = false;
	} catch (const OutOfMemoryException &) {
		state->complete = false;
	}
	state->usage = Measure(state->records);
	state->memory.Resize(state->usage.allocation);
	return std::nullopt;
}

void PlanningFactsState::MissingPrivateSource() {
	std::lock_guard<std::mutex> guard(lock);
	state->started = true;
	if (state->mode == PlanningFactsMode::Archive) {
		throw InvalidInputException("Private source has no committed archive identity");
	}
	state->complete = false;
}
bool PlanningFactsState::Filtering(idx_t source) const {
	std::lock_guard<std::mutex> guard(lock);
	return state->records.at(source).storage_filtering;
}

idx_t PlanningFactsState::BatchRows(idx_t source, idx_t columns) const {
	std::lock_guard<std::mutex> guard(lock);
	return state->records.at(source).read_batch_rows.at(columns);
}

void PlanningFactsState::MarkIncomplete() {
	std::lock_guard<std::mutex> guard(lock);
	state->complete = false;
}
std::optional<vector<uint32_t>> PlanningFactsState::Dependencies(idx_t source, bool known,
                                                                 const vector<uint32_t> &columns) {
	std::lock_guard<std::mutex> guard(lock);
	auto &record = state->records.at(source);
	if (record.dependencies_captured) {
		if (known != record.additional_early_known || columns != record.additional_early_columns) {
			throw InvalidInputException("Archived scan dependency contract differs from prepared query");
		}
	} else {
		if (state->mode == PlanningFactsMode::Archive) {
			throw InvalidInputException("Missing archived scan dependency request");
		}
		try {
			auto estimate = state->usage;
			estimate.Add(columns.size() * sizeof(uint32_t), columns.size() * sizeof(uint32_t), columns.size());
			state->memory.Resize(estimate.allocation);
			vector<uint32_t> retained(columns);
			if (retained.capacity() > columns.size()) {
				estimate.Add(0, (retained.capacity() - columns.size()) * sizeof(uint32_t));
			}
			state->memory.Resize(estimate.allocation);
			record.additional_early_columns = std::move(retained);
			record.additional_early_known = known;
			record.dependencies_captured = true;
			state->usage = estimate;
		} catch (const std::bad_alloc &) {
			state->complete = false;
			return known ? std::optional<vector<uint32_t>>(columns) : std::nullopt;
		} catch (const OutOfMemoryException &) {
			state->complete = false;
			return known ? std::optional<vector<uint32_t>>(columns) : std::nullopt;
		}
	}
	return record.additional_early_known ? std::optional<vector<uint32_t>>(record.additional_early_columns)
	                                     : std::nullopt;
}

std::optional<idx_t> PlanningFactsState::Rows(idx_t source, const std::function<std::optional<idx_t>()> &observe) {
	std::lock_guard<std::mutex> guard(lock);
	if (state->mode == PlanningFactsMode::Live) {
		++state->live;
		return observe();
	}
	auto &record = state->records.at(source);
	if (record.cardinality_captured) {
		if (state->mode == PlanningFactsMode::Archive) {
			++state->hits;
		}
		return record.visible_rows;
	}
	if (state->mode == PlanningFactsMode::Archive) {
		throw InvalidInputException("Missing archived cardinality request");
	}
	++state->live;
	auto value = observe();
	record.visible_rows = value;
	record.cardinality_captured = true;
	return value;
}

std::optional<AnalyzedStatistics>
PlanningFactsState::Columns(idx_t source, const std::function<std::optional<AnalyzedStatistics>()> &observe,
                            const shared_ptr<PlanningFactsState> &owner) {
	std::lock_guard<std::mutex> guard(lock);
	if (state->mode == PlanningFactsMode::Live) {
		++state->live;
		return observe();
	}
	auto &record = state->records.at(source);
	if (!record.columns_captured) {
		if (state->mode == PlanningFactsMode::Archive) {
			throw InvalidInputException("Missing archived column request");
		}
		++state->live;
		auto value = observe();
		if (value) {
			try {
				Usage estimate = state->usage;
				estimate.Add(32 + value->columns.size() * 64,
				             sizeof(PlanningColumnFacts) + value->columns.size() * sizeof(ColumnStatistics),
				             value->columns.size());
				for (const auto &column : value->columns) {
					MeasureValue(estimate, column.minimum);
					MeasureValue(estimate, column.maximum);
				}
				state->memory.Resize(estimate.allocation);
				PlanningColumnFacts columns;
				columns.snapshot_sequence = value->snapshot_sequence;
				columns.source_sequence = value->source_sequence;
				columns.publication_revision = value->publication_revision;
				columns.row_count = value->row_count;
				columns.values.assign(value->columns.begin(), value->columns.end());
				Usage actual = state->usage;
				MeasureColumns(actual, columns);
				state->memory.Resize(actual.allocation);
				record.columns = std::move(columns);
				state->usage = actual;
				state->memory.Resize(state->usage.allocation);
			} catch (const std::bad_alloc &) {
				state->complete = false;
				return value;
			} catch (const OutOfMemoryException &) {
				state->complete = false;
				return value;
			}
		}
		record.columns_captured = true;
	}
	if (state->mode == PlanningFactsMode::Archive) {
		++state->hits;
	}
	if (!record.columns) {
		return std::nullopt;
	}
	const auto &columns = *record.columns;
	return AnalyzedStatistics {std::make_shared<shared_ptr<PlanningFactsState>>(owner),
	                           columns.snapshot_sequence,
	                           columns.source_sequence,
	                           columns.publication_revision,
	                           columns.row_count,
	                           columns.values};
}

std::optional<vector<TabletStats>>
PlanningFactsState::Layouts(idx_t source, const std::function<std::optional<vector<TabletStats>>()> &observe,
                            const shared_ptr<PlanningFactsState> &owner) {
	std::lock_guard<std::mutex> guard(lock);
	auto &record = state->records.at(source);
	if (!record.layouts_captured) {
		if (state->mode == PlanningFactsMode::Archive) {
			throw InvalidInputException("Missing archived scan layout request");
		}
		++state->live;
		auto value = observe();
		if (value) {
			for (idx_t attempt = 0; attempt < 2; ++attempt) {
				try {
					Usage estimate = state->usage;
					estimate.Add(value->size() * 128, value->size() * sizeof(PlanningTabletFacts), value->size());
					for (const auto &stats : *value) {
						const auto base = stats.base_layout->pages;
						const auto delta = stats.delta_layout->chunks;
						const auto ranges = !attempt && stats.synopsis_layout ? stats.synopsis_layout->ranges
						                                                      : std::span<const ScanSynopsisRange>();
						estimate.Add(base.size() * 24 + delta.size() * 32 + ranges.size() * 64,
						             base.size() * sizeof(BaseScanPageLayout) +
						                 delta.size() * sizeof(DeltaScanChunkLayout) +
						                 ranges.size() * sizeof(ScanSynopsisRange),
						             base.size() + delta.size() + ranges.size());
						for (const auto &range : ranges) {
							if (range.values) {
								MeasureValue(estimate, range.values->minimum);
								MeasureValue(estimate, range.values->maximum);
							}
						}
					}
					state->memory.Resize(estimate.allocation);
					vector<PlanningTabletFacts> layouts;
					layouts.reserve(value->size());
					for (idx_t i = 0; i < value->size(); ++i) {
						const auto &stats = (*value)[i];
						PlanningTabletFacts layout;
						layout.tablet = record.table.definition.tablets[i];
						layout.group_count = stats.group_count;
						layout.page_count = stats.page_count;
						layout.row_count = stats.row_count;
						layout.page_bytes = stats.page_bytes;
						layout.visible_rows = *stats.visible_row_count;
						layout.input_bytes = stats.input_bytes;
						layout.publication_revision = stats.base_layout->publication_revision;
						layout.delta_page_rows = stats.base_layout->delta_page_rows;
						layout.snapshot_sequence = record.identity.native_sequence;
						layout.base.assign(stats.base_layout->pages.begin(), stats.base_layout->pages.end());
						layout.delta.assign(stats.delta_layout->chunks.begin(), stats.delta_layout->chunks.end());
						std::sort(layout.base.begin(), layout.base.end(),
						          [](const auto &a, const auto &b) { return PageKey(a) < PageKey(b); });
						std::sort(layout.delta.begin(), layout.delta.end(),
						          [](const auto &a, const auto &b) { return LayoutDeltaKey(a) < LayoutDeltaKey(b); });
						if (!attempt && stats.synopsis_layout) {
							layout.synopsis_complete = true;
							layout.synopsis.assign(stats.synopsis_layout->ranges.begin(),
							                       stats.synopsis_layout->ranges.end());
							std::sort(layout.synopsis.begin(), layout.synopsis.end(),
							          [](const auto &a, const auto &b) { return RangeKey(a) < RangeKey(b); });
						}
						ValidateLayout(layout, record.table.definition, record.identity.native_sequence,
						               BufferManager::GetBufferManager(*state->owner));
						layouts.push_back(std::move(layout));
					}
					Usage actual = state->usage;
					MeasureLayouts(actual, layouts);
					state->memory.Resize(actual.allocation);
					record.layouts = std::move(layouts);
					state->usage = actual;
					break;
				} catch (const std::bad_alloc &) {
					state->memory.Resize(state->usage.allocation);
				} catch (const OutOfMemoryException &) {
					state->memory.Resize(state->usage.allocation);
				}
			}
		}
		record.layouts_captured = true;
	}
	if (state->mode == PlanningFactsMode::Archive) {
		++state->hits;
	}
	if (!record.layouts) {
		return std::nullopt;
	}
	vector<TabletStats> result;
	result.reserve(record.layouts->size());
	auto retained = std::make_shared<shared_ptr<PlanningFactsState>>(owner);
	for (const auto &layout : *record.layouts) {
		TabletStats stats;
		stats.group_count = layout.group_count;
		stats.page_count = layout.page_count;
		stats.row_count = layout.row_count;
		stats.page_bytes = layout.page_bytes;
		stats.visible_row_count = layout.visible_rows;
		stats.input_bytes = layout.input_bytes;
		stats.base_layout = BaseScanLayout {layout.publication_revision, layout.delta_page_rows, retained, layout.base};
		stats.delta_layout =
		    DeltaScanLayout {layout.publication_revision, layout.delta_page_rows, retained, layout.delta};
		if (layout.synopsis_complete) {
			stats.synopsis_layout =
			    ScanSynopsisLayout {layout.publication_revision, layout.snapshot_sequence, retained, layout.synopsis};
		}
		result.push_back(std::move(stats));
	}
	return result;
}

PlanningFactsArchive PlanningFactsState::Export() const {
	std::lock_guard<std::mutex> guard(lock);
	const auto usage = Measure(state->records);
	PlanningFactsArchive result;
	result.state = make_uniq<PlanningFactsArchive::State>(state->owner, usage.allocation);
	result.state->records = state->records;
	const auto owned = Measure(result.state->records);
	result.state->memory.Resize(owned.allocation);
	result.state->complete = state->complete;
	return result;
}

void PlanningFactsState::LoadArchive(const vector<PlanningSourceRecord> &records) {
	std::lock_guard<std::mutex> guard(lock);
	if (state->mode != PlanningFactsMode::Archive || state->started) {
		throw InvalidInputException("Archive must be loaded before first planning request");
	}
	const auto usage = Measure(records);
	auto staged = make_uniq<State>(state->owner, state->mode);
	staged->memory.Resize(usage.allocation);
	auto &manager = BufferManager::GetBufferManager(*state->owner);
	StorageReservation scratch(manager, usage.payload * 2);
	for (const auto &record : records) {
		Validate(record, manager);
	}
	staged->records = records;
	staged->usage = Measure(staged->records);
	staged->memory.Resize(staged->usage.allocation);
	for (idx_t index = 0; index < staged->records.size(); ++index) {
		if (!staged->index.insert(index).second) {
			throw InvalidInputException("Duplicate archived source");
		}
	}
	staged->started = true;
	state.swap(staged);
}

bool PlanningFactsState::Complete() const {
	std::lock_guard<std::mutex> guard(lock);
	return state->complete;
}
uint64_t PlanningFactsState::LiveObservations() const {
	std::lock_guard<std::mutex> guard(lock);
	return state->live;
}
uint64_t PlanningFactsState::ArchiveHits() const {
	std::lock_guard<std::mutex> guard(lock);
	return state->hits;
}

PlanningFactsScope::PlanningFactsScope(ClientContext &context, PlanningFactsMode mode)
    : context(context), state(make_shared_ptr<PlanningFactsState>(context, mode)) {
	auto installed = context.GetContext().GetRegisteredState().GetOrInsert(STATE_KEY, state);
	if (installed.get() != state.get()) {
		throw InvalidInputException("A planning facts scope is already active");
	}
}
PlanningFactsScope::~PlanningFactsScope() {
	context.GetContext().GetRegisteredState().RemoveIf(
	    STATE_KEY, [&](ClientContextState &current) { return &current == state.get(); });
}
PlanningFactsArchive PlanningFactsScope::Export() const {
	return state->Export();
}
void PlanningFactsScope::LoadArchive(const PlanningFactsArchive &archive) {
	LoadArchive(archive.Records());
}
void PlanningFactsScope::LoadArchive(const vector<PlanningSourceRecord> &records) {
	state->LoadArchive(records);
}
bool PlanningFactsScope::Complete() const {
	return state->Complete();
}
uint64_t PlanningFactsScope::LiveObservations() const {
	return state->LiveObservations();
}
uint64_t PlanningFactsScope::ArchiveHits() const {
	return state->ArchiveHits();
}
} // namespace duckdb::rocks_storage
