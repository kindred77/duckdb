#pragma once
#include "../metadata/cost_metadata.hpp"
#include "duckdb/optimizer/relation_properties.hpp"
namespace duckdb {
namespace cbo {
struct UniqueKeys {
	explicit UniqueKeys(CostMetadata &metadata) : metadata(metadata), memo(metadata.memo) {
	}
	CostMetadata &metadata;
	const Memo &memo;
	using MemoVersion = pair<idx_t, idx_t>;
	MemoVersion GetMemoVersion() const {
		return {memo.GetVersion(), memo.GetRevision()};
	}
	MemoSlotMapping Slots(GroupId from, GroupId to, NativeCandidateWork &work,
	                      optional_ptr<Memo::SlotMappingProgress> progress = nullptr) const {
		return memo.GetSlotMapping(
		    from, to, [&]() { work.Step(); }, progress);
	}

	using SlotKeys = vector<vector<idx_t>>;
	struct KeyBindings {
		optional<SlotKeys> keys;
		vector<column_binding_set_t> translated;
		column_binding_set_t columns;
		idx_t next = 0;

		void Translate(const vector<ColumnBinding> &bindings, NativeCandidateWork &work) {
			while (translated.size() < keys->size()) {
				auto &key = (*keys)[translated.size()];
				while (next < key.size()) {
					work.Step();
					auto slot = key[next];
					if (slot >= bindings.size()) {
						throw InternalException("Native unique-set child slot is outside its layout");
					}
					columns.insert(bindings[slot]);
					next++;
				}
				translated.push_back(std::move(columns));
				columns.clear();
				next = 0;
			}
		}
	};

	struct UniqueGroup;
	struct UniqueExpression {
		explicit UniqueExpression(GroupExpressionId expression_p) : expression(expression_p) {
		}
		GroupExpressionId expression;
		bool entered = false;
		optional<vector<column_binding_set_t>> native;
		unique_ptr<UniqueGroup> child;
		KeyBindings input;
		column_binding_map_t<idx_t> outputs;
		idx_t binding = 0;
		SlotKeys result;
		vector<idx_t> slots;
		optional<SlotKeys> keys;
		Memo::SlotMappingProgress walk;
		optional<MemoSlotMapping> mapping;
		idx_t key = 0;
	};
	struct UniqueGroup {
		optional<MemoVersion> version;
		idx_t next = 0;
		unique_ptr<UniqueExpression> current;
		SlotKeys result;
	};
	struct UniqueWalk {
		idx_t nodes = 0;
		unordered_set<idx_t> active;
		UniqueGroup root;
	};

	SlotKeys UniqueSetsForExpression(NativeCandidateWork &work, idx_t depth, UniqueWalk &walk, UniqueExpression &step,
	                                 const MemoVersion &version);
	SlotKeys UniqueSets(GroupId group, NativeCandidateWork &work, idx_t depth, UniqueWalk &walk, UniqueGroup &frame);
};
} // namespace cbo
} // namespace duckdb
