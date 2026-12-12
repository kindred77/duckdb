#include "rocks_planning_facts.hpp"
#include "../storage/storage_reservation.hpp"
#include "../storage/storage_domain_internal.hpp"
#include "../storage/column_statistics.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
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
	if (record.columns) {
		MeasureColumns(usage, *record.columns);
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
	Require(record.cardinality_captured || !record.visible_rows, "Uncaptured planning cardinality contains a value");
	Require(record.columns_captured || !record.columns, "Uncaptured planning columns contain values");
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
                                                    StorageTableInfo table, bool filtering) {
	std::lock_guard<std::mutex> guard(lock);
	state->started = true;
	if (state->mode == PlanningFactsMode::Live) {
		return std::nullopt;
	}
	PlanningSourceRecord input;
	input.identity = std::move(identity);
	input.schema_id = schema;
	input.table = std::move(table);
	input.storage_filtering = filtering;
	const auto found = state->index.find(input);
	if (found != state->index.end()) {
		const auto &record = state->records[*found];
		if (!domain_detail::SameTableDefinition(input.table.definition, record.table.definition) ||
		    input.table.schema_version != record.table.schema_version ||
		    input.table.write_version != record.table.write_version) {
			throw InvalidInputException("Archived source schema differs from current binding");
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

std::optional<idx_t> PlanningFactsState::Rows(idx_t source, const std::function<std::optional<idx_t>()> &observe) {
	std::lock_guard<std::mutex> guard(lock);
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

void PlanningFactsState::RequireLayout() {
	std::lock_guard<std::mutex> guard(lock);
	if (state->mode == PlanningFactsMode::Archive) {
		throw InvalidInputException("Missing archived scan layout request");
	}
	if (state->mode == PlanningFactsMode::Capture) {
		state->complete = false;
	}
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
