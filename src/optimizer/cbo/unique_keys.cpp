#include "unique_keys.hpp"
namespace duckdb {
namespace cbo {
UniqueKeys::SlotKeys UniqueKeys::UniqueSetsForExpression(NativeCandidateWork &work, idx_t depth, UniqueWalk &walk,
                                                         UniqueExpression &step, const MemoVersion &version) {
	const auto expression = step.expression;
	if (!step.entered) {
		if (depth >= 1000) {
			throw InvalidInputException("Native unique-set dependency limit exceeded");
		}
		auto cached = metadata.unique_sets_cache.find(expression.index);
		if (cached != metadata.unique_sets_cache.end()) {
			return cached->second;
		}
		if (!walk.active.insert(expression.index).second) {
			return {};
		}
		if (++walk.nodes > 100000) {
			throw InvalidInputException("Native unique-set dependency limit exceeded");
		}
		step.entered = true;
	}
	auto &snapshot = memo.GetOperatorSnapshot(expression);
	auto &bindings = snapshot.GetOutputBindings();
	if (!step.native) {
		auto get_child_keys = [&](idx_t i) {
			if (!step.input.keys) {
				if (!step.child) {
					step.child = make_uniq<UniqueGroup>();
				}
				step.input.keys = UniqueSets(memo.GetChildGroups(expression)[i], work, depth + 1, walk, *step.child);
				step.child.reset();
			}
			step.input.Translate(snapshot.GetChildOutputBindings()[i], work);
			return std::move(step.input.translated);
		};
		if (!step.child && !step.input.keys) {
			work.Step();
		}
		step.native = RelationProperties::GetOperatorUniqueSets(snapshot.GetOperator(), bindings,
		                                                        snapshot.GetChildOutputBindings(), get_child_keys);
		step.input = KeyBindings();
	}
	while (step.binding < bindings.size()) {
		work.Step();
		step.outputs.emplace(bindings[step.binding], step.binding);
		step.binding++;
	}
	while (step.result.size() < step.native->size()) {
		auto &key = (*step.native)[step.result.size()];
		while (!key.empty()) {
			work.Step();
			auto found = step.outputs.find(*key.begin());
			if (found == step.outputs.end()) {
				throw InternalException("Native unique-set proof escaped its output layout");
			}
			step.slots.push_back(found->second);
			key.erase(key.begin());
		}
		std::sort(step.slots.begin(), step.slots.end());
		step.slots.erase(std::unique(step.slots.begin(), step.slots.end()), step.slots.end());
		step.result.push_back(std::move(step.slots));
		step.slots.clear();
	}
	work.Step();
	if (GetMemoVersion() != version) {
		throw InternalException("Memo changed during native unique-set derivation");
	}
	walk.active.erase(expression.index);
	auto &result = step.result;
	std::sort(result.begin(), result.end());
	result.erase(std::unique(result.begin(), result.end()), result.end());
	return metadata.unique_sets_cache.emplace(expression.index, std::move(result)).first->second;
}

UniqueKeys::SlotKeys UniqueKeys::UniqueSets(GroupId group, NativeCandidateWork &work, idx_t depth, UniqueWalk &walk,
                                            UniqueGroup &frame) {
	if (!frame.version) {
		work.Step();
		frame.version = GetMemoVersion();
	}
	if (*frame.version != GetMemoVersion()) {
		throw InternalException("Memo changed during native unique-set remapping");
	}
	while (true) {
		if (!frame.current) {
			auto member = work.NextMember(memo, group, frame.next);
			if (!member) {
				break;
			}
			frame.current = make_uniq<UniqueExpression>(*member);
		}
		auto &step = *frame.current;
		if (!step.keys) {
			step.keys = UniqueSetsForExpression(work, depth, walk, step, *frame.version);
		}
		if (!step.mapping) {
			step.mapping = Slots(memo.GetExpressionGroup(step.expression), group, work, &step.walk);
		}
		while (step.key < step.keys->size()) {
			auto &key = (*step.keys)[step.key];
			while (step.slots.size() < key.size()) {
				work.Step();
				auto slot = key[step.slots.size()];
				if (slot >= step.mapping->GetColumnCount()) {
					throw InternalException("Native unique-set owner slot is outside its layout");
				}
				step.slots.push_back(step.mapping->GetTarget(slot));
			}
			std::sort(step.slots.begin(), step.slots.end());
			frame.result.push_back(std::move(step.slots));
			step.slots.clear();
			step.key++;
		}
		frame.current.reset();
	}
	work.Step();
	if (GetMemoVersion() != *frame.version) {
		throw InternalException("Memo changed during native unique-set remapping");
	}
	auto &result = frame.result;
	std::sort(result.begin(), result.end());
	result.erase(std::unique(result.begin(), result.end()), result.end());
	return std::move(result);
}

vector<vector<idx_t>> CostMetadata::UniqueSets(GroupId group, NativeCandidateWork &work) {
	UniqueKeys::UniqueWalk walk;
	return UniqueKeys(*this).UniqueSets(group, work, 0, walk, walk.root);
}
} // namespace cbo
} // namespace duckdb
