#include "column_data_cost.hpp"
#include "../metadata/cost_metadata.hpp"
#include "duckdb/optimizer/cbo/engine/selection_catalog.hpp"
#include "duckdb/common/types/column/column_data_collection_segment.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/statistics/string_stats.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
namespace duckdb {
namespace cbo {
static bool PreservesScanPopulation(const Memo &memo, const CostContext &producer, NativeCandidateWork &work,
                                    optional_ptr<const CostContext> &current) {
	if (!current) {
		current = producer;
	}
	while (current->parameters) {
		work.Step();
		const auto &node = *current;
		const auto &parameters = node.parameters->Get<NativeCandidateParameters>();
		if (parameters.implementation == NativePhysicalImplementation::TABLE_SCAN && node.children.empty()) {
			auto &get = memo.GetOperatorSnapshot(parameters.expression).GetOperator().Cast<LogicalGet>();
			return !get.table_filters.HasFilters() && !get.dynamic_filters && !get.extra_info.sample_options;
		}
		if (parameters.implementation != NativePhysicalImplementation::PROJECTION || node.children.size() != 1) {
			break;
		}
		current = *node.children[0];
	}
	return false;
}

void ColumnDataProgress::Prepare(CostMetadata &metadata, GroupExpressionId expression, idx_t child_index,
                                 optional_ptr<const CostContext> producer, NativeCandidateWork &work) {
	auto &cursor = *this;
	auto &memo = metadata.memo;
	auto &context = metadata.context;
	const auto &snapshot = memo.GetOperatorSnapshot(expression);
	const auto &op = snapshot.GetOperator();
	const bool recursive = op.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE;
	const auto &types = !producer   ? op.Cast<LogicalExpressionGet>().expr_types
	                    : recursive ? op.Cast<LogicalRecursiveCTE>().ReferenceTypes(false)
	                                : snapshot.GetChildOutputTypes()[child_index];
	if (types.empty()) {
		return;
	}
	if (!cursor.block) {
		auto &buffers = BufferManager::GetBufferManager(context);
		cursor.block = CostColumnDataBlock {buffers.GetBlockSize(), buffers.GetBlockAllocSize(), {}};
		cursor.block->column_count = types.size();
	}
	auto &block = *cursor.block;
	auto &columns = cursor.columns;
	auto &use_totals = cursor.use_totals;
	auto append_heaps = [&](bool first) {
		while (cursor.remaining) {
			if (!first) {
				work.Step();
			}
			const auto count = MinValue(cursor.remaining, block.payload_bytes / cursor.heap_length);
			block.vector_bytes.push_back(AlignValue(count * cursor.heap_length));
			cursor.remaining -= count;
			first = false;
		}
	};
	for (auto &slot = cursor.slot; slot < types.size(); slot++, cursor.descriptor = false) {
		if (cursor.remaining) {
			append_heaps(false);
			continue;
		}
		if (!cursor.descriptor) {
			work.Step();
		}
		const auto type = types[slot].InternalType();
		if (!TypeIsConstantSize(type) && type != PhysicalType::VARCHAR) {
			block.vector_bytes.clear();
			block.dedicated_heaps.clear();
			slot = types.size();
			break;
		}
		const auto bytes =
		    ColumnDataCollectionSegment::GetDataSize(GetTypeIdSize(type)) + ValidityMask::STANDARD_MASK_SIZE;
		if (bytes > block.payload_bytes) {
			block.vector_bytes.clear();
			block.dedicated_heaps.clear();
			slot = types.size();
			break;
		}
		if (!cursor.descriptor) {
			block.vector_bytes.push_back(bytes);
			cursor.descriptor = true;
		}
		// A later frontier can contain values outside the first step's string statistics.
		if (type != PhysicalType::VARCHAR || recursive || !producer) {
			continue;
		}
		if (!columns) {
			columns.emplace(metadata.GetFunctionInputColumns(expression, work, producer, cursor.mapping, child_index));
		}
		const auto &stats = columns->GetColumn(slot).statistics;
		if (!stats || stats->GetStatsType() != StatisticsType::STRING_STATS ||
		    !StringStats::HasMaxStringLength(*stats)) {
			continue;
		}
		const idx_t maximum = StringStats::MaxStringLength(*stats);
		const auto minimum = StringStats::MinStringLength(*stats);
		if (maximum <= string_t::INLINE_LENGTH || !minimum.IsValid() || minimum.GetIndex() > maximum) {
			continue;
		}
		auto length = maximum;
		idx_t remaining = STANDARD_VECTOR_SIZE;
		const auto shortest = minimum.GetIndex();
		double oversized_fraction = 1;
		idx_t ordinary_length = 0;
		const auto total = StringStats::TotalStringLength(*stats);
		const auto rows = columns->rows;
		if ((shortest != maximum || stats->CanHaveNull()) && total.IsValid() && rows.IsValid() && rows.GetIndex() &&
		    !use_totals) {
			use_totals = PreservesScanPopulation(memo, *producer, work, cursor.scan);
		}
		const bool full_scan = total.IsValid() && rows.IsValid() && rows.GetIndex() && use_totals && *use_totals;
		if (shortest == maximum) {
			// Equal non-inline lengths let us recover the non-null count without reducing descriptor storage.
			if (full_scan && stats->CanHaveNull() && total.GetIndex() % length == 0) {
				const auto valid = total.GetIndex() / length;
				if (valid && valid < rows.GetIndex()) {
					oversized_fraction = double(valid) / double(rows.GetIndex());
					remaining = NativeCandidateEstimatedRows(oversized_fraction * STANDARD_VECTOR_SIZE);
				}
			}
		} else {
			const auto range = maximum - shortest;
			double average = double(shortest) + double(range) / 2;
			if (full_scan) {
				const auto observed = double(total.GetIndex()) / double(rows.GetIndex());
				if (observed >= double(shortest) && observed <= double(maximum)) {
					average = observed;
				}
			}
			// Use endpoint frequencies when the two lengths require different allocation policies.
			const auto fraction = (average - double(shortest)) / double(range);
			if (!fraction && shortest <= string_t::INLINE_LENGTH) {
				continue;
			}
			if (maximum > block.payload_bytes && shortest <= block.payload_bytes && fraction > 0) {
				oversized_fraction = fraction;
				ordinary_length = shortest <= string_t::INLINE_LENGTH ? 0 : shortest;
			} else if (shortest <= string_t::INLINE_LENGTH) {
				remaining = NativeCandidateEstimatedRows(fraction * STANDARD_VECTOR_SIZE);
			} else {
				length = idx_t(average);
			}
		}
		if (length > block.payload_bytes) {
			const auto bytes =
			    BufferManager::GetAllocSize(AlignValue(idx_t(length)) + Storage::DEFAULT_BLOCK_HEADER_SIZE);
			block.dedicated_heaps.push_back(
			    {block.vector_bytes.size() - 1, bytes, oversized_fraction, ordinary_length});
			continue;
		}
		// ColumnDataCopy splits heaps at string boundaries, keeping the same descriptor vector.
		cursor.heap_length = length;
		cursor.remaining = remaining;
		append_heaps(true);
	}
}

void ColumnDataProgress::Materialize(const SelectedCostInputs &inputs, CostInput &cost, idx_t slot) {
	Prepare(inputs.metadata, inputs.owner.expression, slot, *inputs.owner.children.at(slot), inputs.work);
	cost.column_data_block = std::move(block);
}
} // namespace cbo
} // namespace duckdb
