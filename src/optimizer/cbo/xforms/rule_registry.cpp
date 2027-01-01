#include "duckdb/optimizer/cbo/operators/published.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "duckdb/logging/planning_callback_profiler.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_callback.hpp"
#include "duckdb/optimizer/cbo/search/memo_search.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/optimizer/cbo/base/native_filter_properties.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/common/types/hash.hpp"

namespace duckdb {

NativeRuleContext::NativeRuleContext(Optimizer &optimizer_p, const Memo &memo_p, SearchBudget &budget_p,
                                     NativeRuleSearch &search_p)
    : optimizer(optimizer_p), memo(memo_p), budget(budget_p), search(search_p) {
}

NativeStatisticsProvider &NativeRuleContext::GetStatistics() {
	return search.GetStatistics();
}

unordered_map<TableIndex, TableIndex> &NativeRuleContext::GetDistinctBindings() {
	return search.distinct_bindings;
}

TableIndex NativeRuleContext::BindRootOutput(GroupExpressionId source, TableIndex generated) {
	return search.root_outputs.try_emplace(memo.GetLogicalExpressionIdentity(source), generated).first->second;
}

bool NativeRuleContext::OptimizerDisabled(OptimizerType type) const {
	if (policy) {
		return !policy->enabled || policy->disabled.count(type);
	}
	return optimizer.OptimizerDisabled(type);
}

NativeCandidateEmitter::NativeCandidateEmitter(SearchBudget &budget_p, GroupExpressionId source_p,
                                               optional_ptr<idx_t> deferred_work_p, optional_ptr<idx_t> batch_work_p)
    : deferred_work(deferred_work_p), batch_work(batch_work_p), budget(budget_p), source(source_p) {
}

void NativeCandidateEmitter::Suspend(Generator resume) {
	if (!budget.IsExhausted() || (!candidates.empty() && !CanResumeBatch()) || !resume) {
		throw InternalException("Invalid native rule generation suspension");
	}
	continuation = std::move(resume);
}

bool NativeCandidateEmitter::EmitCandidate(unique_ptr<NativeOperatorSnapshot> snapshot, vector<GroupId> children,
                                           vector<idx_t> output_mapping) {
	if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
		return false;
	}
	if (!snapshot || !source.IsValid()) {
		throw InternalException("Native rule candidate requires an operator and source expression");
	}
	candidates.push_back({source, std::move(snapshot), std::move(children), std::move(output_mapping), nullopt});
	return true;
}

bool NativeCandidateEmitter::EmitPlanCandidate(NativeCandidatePlan plan, vector<idx_t> output_mapping) {
	return TryEmitPreparedPlan(plan, output_mapping);
}

bool NativeCandidateEmitter::TryEmitPreparedPlan(NativeCandidatePlan &plan, vector<idx_t> &output_mapping) {
	plan.GetRootOutputBindings();
	if (!source.IsValid()) {
		throw InternalException("Native plan candidate requires a source expression");
	}
	// Charge at least one unit per emission. A resumable job can finish charging a large plan after the callback.
	const auto nodes = plan.GetExpressionCount();
	const auto immediate = deferred_work && nodes > budget.GetRemainingWork() ? idx_t(1) : nodes;
	idx_t local_work = 0;
	auto &paid = batch_work ? *batch_work : local_work;
	while (paid < immediate) {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			return false;
		}
		paid++;
	}
	paid = 0;
	if (immediate < nodes) {
		*deferred_work += nodes - immediate;
	}
	candidates.push_back({source, nullptr, {}, std::move(output_mapping), std::move(plan)});
	return true;
}

bool cbo::ImplementationRule::Matches(const LogicalOperator &op, idx_t arity) const {
	return pattern.CanMatchRoot(op.type, arity) && legal(op, arity);
}

cbo::ImplementationResult cbo::ImplementationRule::Next(const Memo &memo, const MemoBinding &binding,
                                                        idx_t position) const {
	if (!generate || binding.memo_version != memo.GetVersion()) {
		throw InternalException("Invalid or stale physical transform binding");
	}
	auto result = generate(memo, binding, position);
	if (!result.value) {
		if (result.more) {
			throw InternalException("Empty physical transform result cannot request continuation");
		}
		return result;
	}
	auto &entry = *result.value;
	auto &descriptor = entry.physical;
	if (!descriptor.op ||
	    !descriptor.op->HasOrigin(memo.GetLogicalExpressionIdentity(binding.expression),
	                              memo.GetOperatorSnapshot(binding.expression)) ||
	    !Produces(descriptor.op->family) || !descriptor.op->CostModel() ||
	    !descriptor.op->AcceptsArity(entry.children.size()) || descriptor.enforcer || descriptor.op->EnforcedOrder() ||
	    (descriptor.origin.IsValid() && descriptor.origin != binding.expression) ||
	    (descriptor.implementation.IsValid() && descriptor.implementation != descriptor.op->family) ||
	    descriptor.source_transform || descriptor.implementation_version || descriptor.memo_version ||
	    entry.children != memo.GetChildGroups(binding.expression)) {
		throw InternalException("Invalid physical alternative from implementation rule %s", name);
	}
	descriptor.source_transform = id;
	descriptor.origin = binding.expression;
	descriptor.implementation = descriptor.op->family;
	return result;
}

void cbo::PhysicalPublication::ValidateShape() const {
	if (!instantiate || inputs.empty()) {
		throw InvalidInputException("Invalid CBO publication pattern or input contract");
	}
	unordered_set<string> names;
	for (idx_t i = 0; i <= implementations.size(); ++i) {
		const auto &transform = Transform(i);
		const auto &types = transform.pattern;
		if (types.empty() || types.size() > 32 || (types.size() > 1 && inputs.size() != 1) ||
		    std::find(types.begin(), types.end(), LogicalOperatorType::LOGICAL_INVALID) != types.end()) {
			throw InvalidInputException("Invalid CBO publication pattern or input contract");
		}
		if (transform.name.empty() || !transform.supports || !names.insert(transform.name).second) {
			throw InvalidInputException("Invalid or duplicate CBO publication transform");
		}
	}
}

void NativeRuleRegistry::RegisterPublication(cbo::PhysicalPublication snapshot) {
	if (frozen) {
		throw InternalException("Native rule registry is frozen");
	}
	snapshot.ValidateShape();
	const auto arity = snapshot.Inputs().size();
	auto family = make_shared_ptr<const cbo::PhysicalPublication>(std::move(snapshot));
	const auto count = implementations.size();
	try {
		for (idx_t i = 0; i <= family->implementations.size(); ++i) {
			const auto &transform = family->Transform(i);
			cbo::ImplementationRule rule;
			rule.name = family->provider + "." + transform.name;
			rule.stages = family->stages;
			rule.family = family->family;
			auto pattern = MemoPattern::CreateOperatorPattern(
			    transform.pattern.back(), vector<MemoPattern>(arity, MemoPattern::CreateGroupPattern()));
			for (idx_t step = transform.pattern.size() - 1; step > 0; --step) {
				pattern = MemoPattern::CreateOperatorPattern(transform.pattern[step - 1], {pattern});
			}
			rule.pattern = std::move(pattern);
			rule.legal = [arity](const LogicalOperator &, idx_t count) {
				return count == arity;
			};
			rule.publication = family;
			rule.publication_transform = i;
			RegisterImplementation(std::move(rule));
		}
	} catch (...) {
		if (implementations.size() != count) {
			implementations.resize(count);
			families.erase(family->family.index);
		}
		throw;
	}
}

vector<GroupId> cbo::PublishedOperator::Inputs(const Memo &memo, GroupExpressionId origin) const {
	if (path.empty() || path.front() != origin || path.size() != semantics.size()) {
		throw InternalException("Invalid CBO publication origin");
	}
	unordered_set<idx_t> visited;
	auto group = memo.GetExpressionGroup(origin);
	for (idx_t i = 0; i < path.size(); i++) {
		const auto &inputs = memo.GetChildGroups(path[i]);
		if (!AcceptsArity(inputs.size()) || !memo.HasSameOutputCoordinates(memo.GetExpressionGroup(path[i]), group) ||
		    semantics[i] != memo.GetOperatorSnapshotOwner(path[i]) ||
		    !visited.insert(memo.ResolveGroup(group).index).second) {
			throw InternalException("Invalid or stale CBO publication coverage");
		}
		if (i + 1 == path.size()) {
			for (auto input : inputs) {
				if (visited.count(memo.ResolveGroup(input).index)) {
					throw InternalException("Cyclic CBO publication coverage");
				}
			}
			return inputs;
		}
		group = inputs.at(0);
	}
	throw InternalException("Missing CBO publication inputs");
}

bool NativeRuleRegistry::CanImplement(const LogicalOperator &op) const {
	const auto arity = op.children.size();
	for (auto entry : ImplementationCandidates(op.type)) {
		const auto &rule = entry.get();
		if (rule.standalone && rule.Matches(op, arity) && (!rule.preflight || rule.preflight(op, arity))) {
			return true;
		}
	}
	return false;
}

void NativeRuleRegistry::RegisterImplementation(cbo::ImplementationRule rule) {
	if (frozen) {
		throw InternalException("Native rule registry is frozen");
	}
	if (rule.name.empty() || !rule.family.IsValid() || !rule.legal || bool(rule.generate) == bool(rule.publication) ||
	    bool(rule.definition) != bool(rule.generate)) {
		throw InvalidInputException("Incomplete physical implementation rule");
	}
	if (rule.publication) {
		const auto &snapshot = *rule.publication;
		snapshot.ValidateShape();
		if (rule.family != snapshot.family ||
		    rule.name != snapshot.provider + "." + snapshot.Transform(rule.publication_transform).name) {
			throw InvalidInputException("Mismatched CBO publication rule");
		}
		if (!snapshot.family.IsValid() || snapshot.family.index < cbo::PhysicalPublication::FIRST_FAMILY ||
		    snapshot.provider.empty() || snapshot.name.empty() || !snapshot.abi || !snapshot.generation ||
		    !snapshot.supports) {
			throw InvalidInputException("Incomplete CBO publication");
		}
		unordered_set<idx_t> versions;
		for (const auto &entry : snapshot.versions) {
			if (!entry.version || entry.abi != snapshot.abi || !entry.bind || !versions.insert(entry.version).second ||
			    (entry.model && !entry.evidence)) {
				throw InvalidInputException("Invalid CBO publication version or ABI");
			}
		}
	}
	unordered_set<idx_t> declared {rule.family.index};
	for (auto id : rule.additional_families) {
		if (rule.publication || !id.IsValid() || !declared.insert(id.index).second) {
			throw InvalidInputException("Invalid physical transform family declaration");
		}
	}
	for (const auto &existing : implementations) {
		if (existing.name == rule.name) {
			throw InvalidInputException("Duplicate physical implementation rule %s", rule.name);
		}
	}
	for (auto id : declared) {
		auto entry = families.find(id);
		if (entry != families.end() &&
		    (entry->second.native != rule.definition || entry->second.publication != rule.publication)) {
			throw InvalidInputException("Conflicting physical family definition for %s", rule.name);
		}
	}
	for (auto id : declared) {
		families.emplace(id, cbo::PhysicalFamilyDefinition {rule.definition, rule.publication});
	}
	implementations.push_back(std::move(rule));
}

optional_ptr<const cbo::PhysicalFamilyDefinition> NativeRuleRegistry::FindFamily(PhysicalOperatorId family) const {
	if (!frozen) {
		throw InternalException("Physical family lookup requires a frozen registry");
	}
	auto found = families.find(family.index);
	if (found == families.end()) {
		return nullptr;
	}
	return found->second;
}

const vector<cbo::ImplementationRule> &NativeRuleRegistry::Implementations() const {
	if (!frozen) {
		throw InternalException("Physical implementation rules require a frozen registry");
	}
	return implementations;
}

RuleId NativeRuleRegistry::RegisterRule(NativeRuleDefinition rule) {
	if (frozen) {
		throw InternalException("Native rule registry is frozen");
	}
	if (rule.name.empty()) {
		throw InvalidInputException("Native rule requires a name");
	}
	for (auto &existing : rules) {
		if (existing.name == rule.name) {
			throw InvalidInputException("Native rule %s already registered", rule.name);
		}
	}
	if (!rule.legal || !rule.generate) {
		throw InvalidInputException("Native rule requires legality and generation callbacks");
	}
	if (rule.prepare_group_statistics &&
	    (rule.dependency != NativeRuleDependency::BINDING_STATISTICS || rule.statistics_boundary_type)) {
		throw InvalidInputException("Root statistics require a dependency covering the root group");
	}
	if ((rule.filter_inputs || rule.filter_input_parent_type) &&
	    rule.dependency != NativeRuleDependency::BINDING_FILTER_PROPERTIES) {
		throw InvalidInputException("Filter fact inputs require filter property dependencies");
	}
	if (rule.filter_inputs && rule.filter_input_parent_type) {
		throw InvalidInputException("Filter fact inputs require either a parent type or a callback");
	}
	if (rule.resumable_batch && rule.dependency != NativeRuleDependency::BINDING_EXPRESSIONS) {
		throw InvalidInputException("Resumable batches require fully bound expression dependencies");
	}
	if (rule.remaining_work_divisor && *rule.remaining_work_divisor < 2) {
		throw InvalidInputException("Native rule work share requires a divisor of at least two");
	}
	if (rule.dependency == NativeRuleDependency::BINDING_EXPRESSIONS && !rule.pattern.IsFullySpecified()) {
		throw InvalidInputException("Binding-only rules require a fully specified pattern");
	}
	auto id = RuleId(rules.size());
	rules.push_back(std::move(rule));
	return id;
}

const string &NativeRuleRegistry::GetRuleName(RuleId rule) const {
	return rules.at(rule.index).name;
}

idx_t NativeRuleRegistry::GetRuleCount() const {
	return rules.size();
}

bool NativeRuleRegistry::Compatible(const cbo::TransformDefinition &rule, const Memo &memo,
                                    GroupExpressionId expression) const {
	if (!rule.compatible) {
		return true;
	}
	auto origin = memo.GetExpressionOrigin(expression);
	optional<cbo::TransformId> source;
	if (origin) {
		source = GetExplorationRule(origin->rule).id;
	}
	return InvokeNativeRuleCallback(memo, [&]() { return rule.compatible(source); });
}

RuleId NativeRuleRegistry::RegisterBuiltin(NativeRuleDefinition rule) {
	rule.id = cbo::BuiltinTransform(rule.name, cbo::TransformKind::EXPLORE);
	return RegisterRule(std::move(rule));
}

void NativeRuleRegistry::RegisterBuiltin(cbo::ImplementationRule rule) {
	rule.id = cbo::BuiltinTransform(rule.name, cbo::TransformKind::IMPLEMENT);
	RegisterImplementation(std::move(rule));
}

cbo::TransformSet NativeRuleRegistry::Candidates(LogicalOperatorType root, const cbo::TransformSet &stage) const {
	if (!frozen) {
		throw InternalException("Transform selection requires a frozen registry");
	}
	auto result = cbo::LogicalCandidates(root);
	result.Union(wildcard);
	auto entry = extensions.find(root);
	if (entry != extensions.end()) {
		result.Union(entry->second);
	}
	result.Intersect(stage);
	return result;
}

vector<RuleId> NativeRuleRegistry::ExplorationCandidates(LogicalOperatorType root,
                                                         const cbo::TransformSet &stage) const {
	vector<RuleId> result;
	auto candidates = Candidates(root, stage);
	candidates.Intersect(exploration);
	candidates.Visit([&](cbo::TransformId id) { result.emplace_back(slots.at(idx_t(id))); });
	return result;
}

vector<reference<const cbo::ImplementationRule>> NativeRuleRegistry::ImplementationCandidates(LogicalOperatorType root,
                                                                                              idx_t stage) const {
	vector<reference<const cbo::ImplementationRule>> result;
	auto candidates = Candidates(root, implementation);
	auto allowed = stage_implementations.find(stage);
	candidates.Intersect(allowed == stage_implementations.end() ? unrestricted : allowed->second);
	candidates.Visit([&](cbo::TransformId id) { result.emplace_back(implementations.at(slots.at(idx_t(id)))); });
	return result;
}

void NativeRuleRegistry::Freeze() {
	if (frozen) {
		return;
	}
	using cbo::TransformId;
	slots.resize(idx_t(TransformId::BUILTIN_COUNT), DConstants::INVALID_INDEX);
	auto install = [&](cbo::TransformDefinition &rule, idx_t index, cbo::TransformSet &category) {
		if (rule.id) {
			auto &slot = slots.at(idx_t(*rule.id));
			if (slot != DConstants::INVALID_INDEX) {
				throw InvalidInputException("Duplicate transform slot for %s", rule.name);
			}
			slot = index;
		} else {
			rule.id = TransformId(slots.size());
			slots.push_back(index);
			auto root = rule.pattern.ExactRoot();
			if (root) {
				extensions[*root].Include(*rule.id);
			} else {
				wildcard.Include(*rule.id);
			}
		}
		category.Include(*rule.id);
	};
	for (idx_t i = 0; i < rules.size(); i++) {
		install(rules[i], i, exploration);
	}
	vector<idx_t> order;
	for (idx_t i = 0; i < implementations.size(); ++i) {
		order.push_back(i);
	}
	std::stable_sort(order.begin(), order.end(), [&](idx_t a, idx_t b) {
		const auto &left = implementations[a];
		const auto &right = implementations[b];
		if (!left.publication || !right.publication) {
			return !left.publication && bool(right.publication);
		}
		return std::tie(left.publication->provider, left.name) < std::tie(right.publication->provider, right.name);
	});
	for (auto i : order) {
		const auto &rule = implementations[i];
		install(implementations[i], i, implementation);
		if (rule.stages) {
			for (auto stage : *rule.stages) {
				stage_implementations[stage].Include(*rule.id);
			}
		} else {
			unrestricted.Include(*rule.id);
		}
	}
	for (auto &stage : stage_implementations) {
		stage.second.Union(unrestricted);
	}
	frozen = true;
}

NativeRuleSearch::NativeRuleSearch(Optimizer &optimizer_p, Memo &memo_p, SearchBudget &budget_p,
                                   NativeRuleRegistry &registry_p, optional<NativeRulePolicy> policy_p,
                                   optional_ptr<NativeStatisticsProvider> statistics_p, NativeRuleHistory history)
    : optimizer(optimizer_p), memo(memo_p), budget(budget_p), registry(registry_p), policy(std::move(policy_p)),
      sink(memo, budget, history), statistics_provider(statistics_p) {
	if (statistics_provider) {
		statistics_provider->ValidateSession(optimizer.context, memo, budget);
	}
	registry_p.Freeze();
}

NativeStatisticsProvider &NativeRuleSearch::GetStatistics() {
	if (!statistics_provider) {
		owned_statistics = make_uniq<NativeStatisticsProvider>(optimizer.context, memo, budget);
		statistics_provider = *owned_statistics;
	}
	return *statistics_provider;
}

bool NativeRuleSearch::IsRuleEnabled(const NativeRuleDefinition &rule) const {
	if (policy) {
		return policy->enabled && (!rule.option || !policy->disabled.count(*rule.option));
	}
	return Settings::Get<EnableOptimizerSetting>(optimizer.context) &&
	       (!rule.option || !optimizer.OptimizerDisabled(*rule.option));
}

idx_t NativeRuleSearch::BindingKeyHash::operator()(const vector<idx_t> &key) const {
	hash_t hash = 0;
	for (auto value : key) {
		hash = CombineHash(hash, value);
	}
	return hash;
}

void NativeRuleSearch::BindingHistory::Append(idx_t value) {
	D_ASSERT(statistics.empty());
	key.push_back(value);
	hash = CombineHash(hash, value);
}

bool NativeRuleSearch::BindingHistory::AppendFilter(NativeFilterProperties &properties, GroupId group) {
	D_ASSERT(statistics.empty());
	const auto start = key.size();
	if (!properties.AppendDependencyKey(group, key)) {
		D_ASSERT(key.size() == start);
		return false;
	}
	for (idx_t i = start; i < key.size(); i++) {
		hash = CombineHash(hash, key[i]);
	}
	return true;
}

void NativeRuleSearch::BindingHistory::AppendStatistics(shared_ptr<const NativeStatisticsDependencies> dependencies) {
	hash = CombineHash(GetHash(), dependencies->GetIdentity());
	statistics.push_back(std::move(dependencies));
}

hash_t NativeRuleSearch::BindingHistory::GetHash() const {
	// Preserve the key, stage, then statistics order across both construction and normalization.
	return statistics.empty() ? CombineHash(hash, stage) : hash;
}

NativeRuleSearch::FrozenBinding NativeRuleSearch::FreezeBinding(shared_ptr<const BindingHistory> history) const {
	auto root = memo.GetLogicalPropertiesVersion(GroupId(history->GetKey().at(1)));
	return {std::move(history), root};
}

bool NativeRuleSearch::AppendBindingNode(GroupId group, GroupExpressionId expression, idx_t arity,
                                         BindingHistory &history, BindingNodeProgress &node) {
	if (!node.started) {
		if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
			return false;
		}
		node.started = true;
	}
	struct Incomplete {};
	if (expression.IsValid()) {
		auto owner = memo.GetExpressionGroup(expression);
		auto work = [&]() {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
				throw Incomplete();
			}
		};
		try {
			expression = memo.ResolveExpression(expression, work, node.resolution);
			auto current_owner = memo.GetExpressionGroup(expression);
			if (group == owner) {
				// Duplicate members have identical output mappings.
				group = current_owner;
			} else if (group != current_owner && memo.ResolveGroup(group) == memo.ResolveGroup(current_owner)) {
				// Keep the partially composed permutation until this key node is complete.
				if (!node.mapping) {
					node.mapping = make_uniq<Memo::SlotMappingProgress>();
				}
				if (memo.GetSlotMapping(group, current_owner, work, *node.mapping).IsIdentity()) {
					group = current_owner;
				}
			}
		} catch (const Incomplete &) {
			return false;
		}
	}
	history.Append(group.index);
	history.Append(memo.GetLogicalMembersVersion(group).group_identity);
	history.Append(expression.index);
	history.Append(expression.IsValid() ? memo.GetLogicalExpressionIdentity(expression) : DConstants::INVALID_INDEX);
	history.Append(arity);
	node = BindingNodeProgress();
	return true;
}

bool NativeRuleSearch::NormalizeGeneratedBindings(RuleBindings &bindings) {
	const auto version = memo.GetNormalizationVersion();
	D_ASSERT(bindings.version != version);
	const auto revision = memo.GetRevision();
	auto &pending = bindings.normalization;
	if (!pending || pending->version != version || pending->revision != revision) {
		pending = make_uniq<BindingNormalization>(version, revision, bindings.entries.cbegin());
	}
	auto &progress = *pending;
	try {
		for (; progress.next != bindings.entries.cend(); ++progress.next) {
			auto &binding = *progress.next;
			auto &entry = *binding.history;
			if (!progress.history) {
				if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
					return false;
				}
				// Parent invalidation covers all matched descendants, but not auxiliary statistics inputs.
				auto root = GroupId(entry.GetKey().at(1));
				if (entry.GetDependencies().empty() && root.index < memo.GetGroupCount() &&
				    binding.root == memo.GetLogicalPropertiesVersion(root)) {
					progress.normalized.insert(binding);
					continue;
				}
				progress.history = make_shared_ptr<BindingHistory>(entry.stage);
				progress.history->Append(entry.GetKey().at(0));
				progress.offset = 1;
				progress.parents.clear();
				progress.column = 0;
				progress.opaque_input = GroupId();
				progress.next_statistics = 0;
			}
			auto current = NormalizeBindingHistory(entry, progress);
			if (!current) {
				return false;
			}
			if (*current) {
				progress.normalized.insert(FreezeBinding(std::move(progress.history)));
			}
			progress.history.reset();
		}
	} catch (...) {
		pending.reset();
		throw;
	}
	bindings.entries.swap(progress.normalized);
	pending.reset();
	bindings.version = version;
	return true;
}

optional<GroupId> NativeRuleSearch::NormalizeOpaqueInput(GroupId group, const BindingHistory &entry,
                                                         BindingNormalization &progress) {
	// BuildBindingKey visits children right to left. Compare the retired and surviving parent edges.
	const auto &parent = progress.parents.back();
	const auto slot = parent.remaining - 1;
	const auto previous = GroupExpressionId(entry.GetKey()[parent.offset + 2]);
	const auto current = GroupExpressionId(progress.history->GetKey()[parent.offset + 2]);
	if (previous == current) {
		return group;
	}
	const auto target = memo.GetChildGroups(current).at(slot);
	if (memo.GetChildGroups(previous).at(slot) != group || memo.ResolveGroup(group) != memo.ResolveGroup(target)) {
		return GroupId();
	}
	const auto &before = memo.GetOriginalOutputBindings(group);
	const auto &after = memo.GetOriginalOutputBindings(target);
	const auto &old_types = memo.GetOperatorSnapshot(previous).GetChildOutputTypes().at(slot);
	const auto &new_types = memo.GetOperatorSnapshot(current).GetChildOutputTypes().at(slot);
	if (before.size() != after.size() || before.size() != old_types.size() || after.size() != new_types.size()) {
		return GroupId();
	}
	for (auto &i = progress.column; i < before.size(); i++) {
		if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
			return nullopt;
		}
		if (before[i] != after[i] || !old_types[i].EqualsIncludingCollation(new_types[i])) {
			return GroupId();
		}
	}
	if (target == group) {
		return group;
	}
	auto &mapping = progress.node.mapping;
	if (!mapping) {
		mapping = make_uniq<Memo::SlotMappingProgress>();
	}
	auto slots = memo.TryGetSlotMapping(group, target, *mapping, budget, SearchWork::CONTEXT);
	if (!slots) {
		return nullopt;
	}
	return slots->IsIdentity() ? target : GroupId();
}

optional<bool> NativeRuleSearch::NormalizeBindingHistory(const BindingHistory &entry, BindingNormalization &progress) {
	auto &history = *progress.history;
	const auto &values = entry.GetKey();
	auto &offset = progress.offset;
	auto &parents = progress.parents;
	const auto &rule = registry.rules.at(values.front());
	const bool selective_statistics =
	    rule.dependency == NativeRuleDependency::BINDING_STATISTICS && rule.statistics_boundary_type;
	const bool normalize_layout = rule.dependency == NativeRuleDependency::BINDING_LAYOUTS ||
	                              rule.dependency == NativeRuleDependency::BINDING_REGION;
	while (offset == 1 || !parents.empty()) {
		if (offset + 5 > values.size() || values[offset + 4] > (values.size() - offset - 5) / 5) {
			throw InternalException("Invalid native binding history shape");
		}
		GroupId group(values[offset]);
		GroupExpressionId expression(values[offset + 2]);
		if (group.index >= memo.GetGroupCount() ||
		    memo.GetLogicalMembersVersion(group).group_identity != values[offset + 1] ||
		    (expression.IsValid() &&
		     (expression.index >= memo.GetExpressionCount() || !memo.IsLogicalExpression(expression) ||
		      memo.GetLogicalExpressionIdentity(expression) != values[offset + 3]))) {
			return false;
		}
		const auto arity = values[offset + 4];
		const bool has_read_flag = selective_statistics && !expression.IsValid();
		const bool layout_only = normalize_layout || (has_read_flag && !values.at(offset + 5));
		if (layout_only && !expression.IsValid() && !parents.empty()) {
			if (!progress.opaque_input.IsValid()) {
				auto input = NormalizeOpaqueInput(group, entry, progress);
				if (!input) {
					return nullopt;
				}
				if (!input->IsValid()) {
					// Keep the original parent and edge together for comparison after a later retirement.
					progress.normalized.insert(*progress.next);
					progress.node = BindingNodeProgress();
					return false;
				}
				progress.opaque_input = *input;
			}
			group = progress.opaque_input;
		}
		if (!AppendBindingNode(group, expression, arity, history, progress.node)) {
			return nullopt;
		}
		progress.opaque_input = GroupId();
		progress.column = 0;
		if (!parents.empty() && --parents.back().remaining == 0) {
			parents.pop_back();
		}
		if (arity) {
			parents.push_back({offset, arity});
		}
		offset += 5;
		if (has_read_flag) {
			history.Append(values[offset++]);
		}
	}
	for (; offset < values.size(); offset++) {
		if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
			return nullopt;
		}
		history.Append(values[offset]);
	}
	for (; progress.next_statistics < entry.GetDependencies().size(); progress.next_statistics++) {
		auto &dependencies = entry.GetDependencies()[progress.next_statistics];
		auto live = GetStatistics().DependenciesAreLive(*dependencies);
		if (!live) {
			return nullopt;
		}
		if (!*live) {
			return false;
		}
		history.AppendStatistics(dependencies);
	}
	return true;
}

void NativeRuleSearch::BindingKeyProgress::Reset() {
	D_ASSERT(pending.empty());
	history.reset();
	inputs.clear();
	additional_filter_inputs.clear();
	next_input = 0;
	filter_inputs_read = false;
	may_have_aliases = false;
}

bool NativeRuleSearch::BuildBindingKey(const NativeRuleDefinition &rule, BindingKeyProgress &progress,
                                       bool check_aliases) {
	const auto dependency = rule.dependency;
	const bool reads_statistics = dependency == NativeRuleDependency::BINDING_STATISTICS;
	const bool reads_root_types = dependency == NativeRuleDependency::BINDING_REGION;
	const bool reads_filter_properties = dependency == NativeRuleDependency::BINDING_FILTER_PROPERTIES;
	auto &history = *progress.history;
	auto &pending = progress.pending;
	// Visit right children first to collect dependency inputs in their existing read order.
	while (!pending.empty()) {
		auto &current = pending.back().get();
		if (!AppendBindingNode(current.group, current.expression, current.children.size(), history, progress.node)) {
			return false;
		}
		pending.pop_back();
		const bool boundary = !current.expression.IsValid();
		if (check_aliases && !boundary && !progress.may_have_aliases) {
			progress.may_have_aliases = memo.MayHaveBindingAliases(current.expression);
		}
		bool needs_statistics = reads_statistics;
		if (reads_statistics && rule.statistics_boundary_type) {
			needs_statistics =
			    boundary &&
			    memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(current.group)).GetOperator().type ==
			        *rule.statistics_boundary_type;
			if (boundary) {
				// Record the read on its edge. A sibling may expose only its layout.
				history.Append(needs_statistics);
			}
		}
		if (needs_statistics || ((reads_filter_properties || reads_root_types) && boundary)) {
			progress.inputs.push_back(current.group);
		}
		for (auto &child : current.children) {
			pending.push_back(child);
		}
	}
	if (reads_root_types) {
		// Keep the observed types after the node shape so merge normalization preserves the original observations.
		for (; progress.next_input < progress.inputs.size(); progress.next_input++) {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
				return false;
			}
			auto input = progress.inputs[progress.next_input];
			auto representative = memo.GetRepresentativeExpressionId(input);
			history.Append(static_cast<idx_t>(memo.GetOperatorSnapshot(representative).GetOperator().type));
		}
	}
	return true;
}

bool NativeRuleSearch::ReadStatisticsDependencies(BindingKeyProgress &progress,
                                                  optional_ptr<ApplicationCheckpoint> checkpoint) {
	auto &statistics = GetStatistics();
	statistics.GetVersion();
	for (; progress.next_input < progress.inputs.size(); progress.next_input++) {
		auto input = progress.inputs[progress.next_input];
		auto dependencies = statistics.GetDependencies(input);
		if (!dependencies) {
			return false;
		}
		if (checkpoint) {
			checkpoint->statistics.emplace(input.index, dependencies);
		}
		progress.history->AppendStatistics(std::move(dependencies));
	}
	return true;
}

bool NativeRuleSearch::BuildFilterPropertiesKey(const MemoBinding &binding, const NativeRuleDefinition &rule,
                                                BindingKeyProgress &progress,
                                                optional_ptr<ApplicationCheckpoint> checkpoint) {
	PlanningCallbackProfiler<0> profile(optimizer.context, rule.name.c_str(), "CBO filter_key");
	auto &history = *progress.history;
	auto append_input = [&](GroupId input) {
		if (checkpoint && !checkpoint->properties.count(input.index)) {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
				return false;
			}
			checkpoint->properties.insert(input.index);
		}
		return history.AppendFilter(*filter_properties, input);
	};
	for (; progress.next_input < progress.inputs.size(); progress.next_input++) {
		if (!append_input(progress.inputs[progress.next_input])) {
			return false;
		}
	}
	if (!rule.filter_inputs && !rule.filter_input_parent_type) {
		return true;
	}
	auto &read = progress.filter_inputs_read;
	if (!read && !budget.TryConsumeWork(SearchWork::CONTEXT)) {
		return false;
	}
	if (!read && rule.filter_inputs) {
		progress.additional_filter_inputs = rule.filter_inputs(binding, memo);
	}
	const auto &additional =
	    rule.filter_input_parent_type && binding.expression.IsValid() &&
	            memo.GetOperatorSnapshot(binding.expression).GetOperator().type == *rule.filter_input_parent_type
	        ? memo.GetChildGroups(binding.expression)
	        : progress.additional_filter_inputs;
	if (!read) {
		history.Append(additional.size());
		read = true;
	}
	for (; progress.next_input - progress.inputs.size() < additional.size(); progress.next_input++) {
		if (!append_input(additional[progress.next_input - progress.inputs.size()])) {
			return false;
		}
	}
	return true;
}

void NativeRuleSearch::ResetApplications() noexcept {
	for (auto &entry : generated_bindings) {
		entry.second.normalization.reset();
	}
	completed_applications.clear();
	application_revision++;
	application_scope++;
	group_dependency_ids.clear();
	group_dependency_keys.clear();
}

optional<idx_t> NativeRuleSearch::ReadApplicationGroup(GroupId group, bool members,
                                                       optional<GroupDependencyProgress> &pending) {
	const auto lookup = make_pair(group.index, members);
	if (!pending) {
		if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
			return nullopt;
		}
		const auto canonical = memo.ResolveGroup(group);
		const auto version = memo.GetLogicalMembersVersion(group);
		const auto owner_identity = memo.GetLogicalMembersVersion(canonical).group_identity;
		const auto found = group_dependency_ids.find(lookup);
		if (found != group_dependency_ids.end() && found->second.version.group_identity == version.group_identity &&
		    found->second.owner_identity == owner_identity && (!members || found->second.version == version)) {
			return found->second.id;
		}
		pending = GroupDependencyProgress {
		    {version, owner_identity, 0},
		    {group.index, version.group_identity, canonical.index, owner_identity, idx_t(members)},
		    canonical,
		    nullopt,
		    nullptr};
		if (group == canonical) {
			pending->signature.push_back(DConstants::INVALID_INDEX);
		} else {
			pending->mapping = make_uniq<Memo::SlotMappingProgress>();
		}
	}
	auto &current = *pending;
	if (current.mapping) {
		current.slots = memo.TryGetSlotMapping(group, current.canonical, *current.mapping, budget, SearchWork::CONTEXT);
		if (!current.slots) {
			return nullopt;
		}
		current.mapping.reset();
		current.signature.push_back(current.slots->IsIdentity() ? DConstants::INVALID_INDEX
		                                                        : current.slots->GetColumnCount());
	}
	if (current.slots && !current.slots->IsIdentity()) {
		for (; current.next_slot < current.slots->GetColumnCount(); current.next_slot++) {
			if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
				return nullopt;
			}
			current.signature.push_back(current.slots->GetTarget(current.next_slot));
		}
	}
	if (members) {
		// The slot count delimits the prefix. The remaining signature consists of member/identity pairs.
		while (auto member = memo.NextLogicalGroupExpression(group, current.next_member, budget, SearchWork::CONTEXT)) {
			current.signature.push_back(member->index);
			current.signature.push_back(memo.GetLogicalExpressionIdentity(*member));
		}
		if (budget.IsExhausted()) {
			return nullopt;
		}
	}
	const auto existing = group_dependency_keys.find(current.signature);
	if (existing == group_dependency_keys.end()) {
		current.dependency.id = group_dependency_keys.size();
		group_dependency_keys.emplace(std::move(current.signature), current.dependency.id);
	} else {
		current.dependency.id = existing->second;
	}
	group_dependency_ids[lookup] = current.dependency;
	const auto id = current.dependency.id;
	pending.reset();
	return id;
}

optional<bool> NativeRuleSearch::ReviewApplicationKey(const ApplicationCheckpoint &checkpoint,
                                                      ApplicationKeyProgress &progress) {
	using Phase = ApplicationKeyProgress::Phase;
	if (progress.phase == Phase::GROUPS) {
		for (auto entry = checkpoint.groups.lower_bound(progress.next_input); entry != checkpoint.groups.end();
		     ++entry) {
			progress.next_input = entry->first;
			if (entry->first >= memo.GetGroupCount()) {
				return false;
			}
			auto signature = ReadApplicationGroup(GroupId(entry->first), entry->second.members, progress.group);
			if (!signature) {
				return nullopt;
			}
			if (*signature != entry->second.signature) {
				return false;
			}
		}
		progress.phase = Phase::PROPERTIES;
		progress.next_input = 0;
	}
	if (!BuildApplicationKey(checkpoint, progress)) {
		return nullopt;
	}
	return progress.key == checkpoint.key;
}

bool NativeRuleSearch::BuildApplicationKey(const ApplicationCheckpoint &checkpoint, ApplicationKeyProgress &progress) {
	using Phase = ApplicationKeyProgress::Phase;
	auto &key = progress.key;
	if (key.empty()) {
		key.push_back(checkpoint.properties.size());
	}
	if (progress.phase == Phase::PROPERTIES) {
		for (auto input = checkpoint.properties.lower_bound(progress.next_input); input != checkpoint.properties.end();
		     ++input) {
			progress.next_input = *input;
			if (!filter_properties->AppendDependencyKey(GroupId(*input), key)) {
				return false;
			}
		}
		progress.phase = Phase::STATISTICS;
		progress.next_input = 0;
		key.push_back(checkpoint.statistics.size());
	}
	for (auto input = checkpoint.statistics.lower_bound(progress.next_input); input != checkpoint.statistics.end();
	     ++input) {
		progress.next_input = input->first;
		auto proof = GetStatistics().GetDependencies(GroupId(input->first));
		if (!proof) {
			return false;
		}
		key.push_back(input->first);
		key.push_back(proof->GetIdentity());
	}
	return true;
}

bool NativeRuleSearch::RuleMatchesShape(LogicalOperatorType type, idx_t child_count, RuleId rule_id) const {
	const auto &rule = registry.rules[rule_id.index];
	return (rule.root_types.empty() || rule.root_types.count(type)) && rule.pattern.CanMatchRoot(type, child_count);
}

bool NativeRuleSearch::RootEligible(GroupExpressionId expression, RuleId rule_id) const {
	const auto &rule = registry.rules[rule_id.index];
	// Both dispatch and standalone application already matched the operator and arity.
	return registry.Compatible(rule, memo, expression) && rule.pattern.MatchesRootSource(memo, expression) &&
	       (!rule.original_input_predicate || rule.original_input_predicate(memo, expression)) &&
	       (!rule.root_predicate || rule.root_predicate(memo.GetOperatorSnapshot(expression).GetOperator()));
}

bool NativeRuleSearch::HasGlobalExplorationDependency(RuleId rule_id) const {
	auto &rule = registry.rules[rule_id.index];
	return rule.dependency == NativeRuleDependency::MEMO_VERSION || rule.binding_policy.CanStop() || rule.promise ||
	       rule.filter_inputs || rule.binding_limit || rule.work_limit || rule.remaining_work_divisor ||
	       (policy && (policy->binding_limit || policy->work_limit));
}

bool NativeRuleSearch::HasStatisticsExplorationDependency(RuleId rule) const {
	return registry.rules[rule.index].dependency == NativeRuleDependency::BINDING_STATISTICS;
}

void NativeRuleSearch::ValidateExplorationScope() {
	if (statistics_provider) {
		statistics_provider->GetVersion();
	}
}

optional<bool> NativeRuleSearch::AppendExplorationDependencies(GroupExpressionId expression, RuleId rule,
                                                               map<idx_t, GroupPropertyVersion> &dependencies,
                                                               ExplorationDependencyProgress &progress) {
	if (!progress.next_input.IsValid()) {
		auto complete = CheckApplicationComplete(expression, rule);
		if (!complete || !*complete) {
			return complete;
		}
		progress.next_input = 0;
	}
	auto &checkpoint = completed_applications.at(expression.index).at(rule.index);
	auto &statistics = checkpoint.statistics;
	for (auto input = statistics.lower_bound(progress.next_input.GetIndex()); input != statistics.end(); ++input) {
		progress.next_input = input->first;
		if (!GetStatistics().AppendAuxiliaryDependencies(*input->second, dependencies, progress.next_auxiliary)) {
			return nullopt;
		}
		progress.next_auxiliary.SetInvalid();
	}
	progress.next_input.SetInvalid();
	return true;
}

static bool SupportsApplicationCheckpoint(const NativeRuleDefinition &rule) {
	// A callback can select different groups even when all previously selected inputs are unchanged.
	if (rule.filter_inputs || rule.binding_policy.CanStop()) {
		return false;
	}
	return rule.dependency == NativeRuleDependency::BINDING_LAYOUTS ||
	       rule.dependency == NativeRuleDependency::BINDING_FILTER_PROPERTIES ||
	       rule.dependency == NativeRuleDependency::BINDING_STATISTICS;
}

optional<bool> NativeRuleSearch::CanSkipApplication(GroupExpressionId expression, RuleId rule_id,
                                                    optional_ptr<optional<ApplicationCheck>> checked) {
	auto &rule = registry.rules[rule_id.index];
	if (budget.HasThrowingWorkLimit() || HasGlobalExplorationDependency(rule_id)) {
		return false;
	}
	if (budget.HasLocalLimit()) {
		if (HasStatisticsExplorationDependency(rule_id)) {
			return false;
		}
		return CheckApplicationComplete(expression, rule_id);
	}
	if (!SupportsApplicationCheckpoint(rule)) {
		return false;
	}
	auto complete = CheckApplicationComplete(expression, rule_id);
	if (checked && complete && !*complete && rule.dependency != NativeRuleDependency::BINDING_STATISTICS) {
		*checked = ApplicationCheck {memo.GetRevision(), application_revision};
	}
	return complete;
}

optional<bool> NativeRuleSearch::CheckApplicationComplete(GroupExpressionId expression, RuleId rule_id) {
	optional_ptr<ApplicationCheckpoint> current;
	auto previous = completed_applications.find(expression.index);
	if (previous != completed_applications.end()) {
		auto entry = previous->second.find(rule_id.index);
		if (entry != previous->second.end()) {
			current = entry->second;
		}
	}
	// A bounded dispatch already paid for the rule visit. Only reuse an exact subtree version.
	if (budget.HasLocalLimit() && !HasStatisticsExplorationDependency(rule_id)) {
		return current && current->complete && current->checked_properties &&
		       current->source_identity == memo.GetLogicalExpressionIdentity(expression) &&
		       *current->checked_properties == memo.GetLogicalPropertiesVersion(memo.GetExpressionGroup(expression));
	}
	const auto epoch = memo.GetLogicalPropertiesEpoch();
	unique_ptr<ApplicationKeyProgress> saved;
	if (current && current->review && current->review->epoch == epoch) {
		saved = std::move(current->review);
		budget.CheckInterrupt();
	} else if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
		return nullopt;
	}
	if (!current) {
		return false;
	}
	auto &checkpoint = *current;
	checkpoint.review.reset();
	if (!checkpoint.statistics.empty()) {
		GetStatistics().GetVersion();
	}
	const auto source = memo.GetLogicalPropertiesVersion(memo.GetExpressionGroup(expression));
	if (checkpoint.source_identity != memo.GetLogicalExpressionIdentity(expression)) {
		return false;
	}
	const bool needs_review = checkpoint.checked_properties ? !(*checkpoint.checked_properties == source)
	                                                        : checkpoint.checked_version != epoch;
	// Resumable enumeration records the owner version without a per-input review key.
	if (needs_review && checkpoint.key.empty()) {
		return false;
	}
	if (needs_review) {
		if (!saved) {
			for (auto input : checkpoint.properties) {
				if (input >= memo.GetGroupCount()) {
					return false;
				}
			}
			for (auto &input : checkpoint.statistics) {
				if (input.first >= memo.GetGroupCount()) {
					return false;
				}
			}
		}
		ApplicationKeyProgress scratch;
		auto &progress = saved ? *saved : scratch;
		auto complete = ReviewApplicationKey(checkpoint, progress);
		if (!complete) {
			if (budget.HasLocalLimit()) {
				if (!saved) {
					scratch.epoch = epoch;
					saved = make_uniq<ApplicationKeyProgress>(std::move(scratch));
				}
				checkpoint.review = std::move(saved);
			}
			return nullopt;
		}
		checkpoint.complete = *complete;
		if (checkpoint.checked_properties) {
			checkpoint.checked_properties = source;
		} else {
			checkpoint.checked_version = epoch;
		}
	}
	return checkpoint.complete;
}

NativeRuleResult NativeRuleSearch::ApplyRule(GroupExpressionId expression, RuleId rule_id) {
	return ApplyRule(expression, rule_id, standalone_jobs ? standalone_jobs->GetExplorationStage() : 0);
}

namespace {
struct ApplicationGuard {
	explicit ApplicationGuard(bool &active) : active(active) {
		if (active) {
			throw InternalException("Cannot reenter native rule application");
		}
		active = true;
	}
	~ApplicationGuard() {
		active = false;
	}
	bool &active;
};
} // namespace

NativeRuleResult NativeRuleSearch::ApplyRule(GroupExpressionId expression, RuleId rule_id, idx_t stage,
                                             optional<ApplicationCheck> checked,
                                             optional_ptr<unique_ptr<ApplicationProgress>> continuation) {
	ApplicationGuard guard(applying);
	if (budget.DeadlineReached()) {
		return NativeRuleResult::BUDGET_EXHAUSTED;
	}
	unique_ptr<ApplicationProgress> saved;
	if (continuation) {
		saved = std::move(*continuation);
		if (saved && !IsCurrentApplication(*saved)) {
			saved.reset();
		}
	}
	D_ASSERT(!saved || saved->cursor);
	auto group = memo.ResolveGroup(memo.GetExpressionGroup(expression));
	auto &rule = registry.rules[rule_id.index];
	// Dispatch already intersected the stage with the statement policy. Live settings can still change.
	if ((!continuation || !policy) && (!rule.AllowsStage(stage) || !IsRuleEnabled(rule))) {
		return NativeRuleResult::COMPLETED;
	}
	// MemoSearch supplies a continuation slot only after matching the immutable root.
	if (!continuation && (!RuleMatchesShape(memo.GetOperatorSnapshot(expression).GetOperator().type,
	                                        memo.GetChildGroups(expression).size(), rule_id) ||
	                      !RootEligible(expression, rule_id))) {
		budget.CheckInterrupt();
		return NativeRuleResult::COMPLETED;
	}
	NativeRuleContext context(optimizer, memo, budget, *this);
	if (rule.dependency == NativeRuleDependency::BINDING_FILTER_PROPERTIES) {
		if (!filter_properties) {
			filter_properties = make_uniq<NativeFilterProperties>(optimizer, memo, budget);
		}
		context.filter_properties = *filter_properties;
	}
	if (policy) {
		context.policy = *policy;
	}
	const bool promised =
	    !rule.promise || InvokeNativeRuleCallback(memo, [&]() { return rule.promise(expression, context); });
	if ((rule.promise && budget.DeadlineReached()) || budget.IsExhausted()) {
		// A stopped promise must not advance the late-binding rule cursor.
		if (saved) {
			*continuation = std::move(saved);
		}
		return NativeRuleResult::BUDGET_EXHAUSTED;
	}
	if (!promised) {
		return NativeRuleResult::COMPLETED;
	}
	auto binding_limit = rule.binding_limit;
	if (policy && policy->binding_limit && (!binding_limit || *policy->binding_limit < *binding_limit)) {
		binding_limit = *policy->binding_limit;
	}
	if (binding_limit && !*binding_limit) {
		return NativeRuleResult::BINDING_LIMIT;
	}
	const bool once =
	    !rule.binding_policy.CanStop() && (rule.dependency == NativeRuleDependency::BINDING_EXPRESSIONS ||
	                                       rule.dependency == NativeRuleDependency::BINDING_REGION ||
	                                       rule.dependency == NativeRuleDependency::BINDING_LAYOUTS ||
	                                       rule.dependency == NativeRuleDependency::BINDING_STATISTICS ||
	                                       rule.dependency == NativeRuleDependency::BINDING_FILTER_PROPERTIES);
	auto work_limit = rule.work_limit;
	auto bound_work = [&](idx_t limit) {
		if (!work_limit || limit < *work_limit) {
			work_limit = limit;
		}
	};
	if (policy && policy->work_limit) {
		bound_work(*policy->work_limit);
	}
	if (rule.remaining_work_divisor) {
		bound_work(budget.GetRemainingWork() / *rule.remaining_work_divisor);
	}
	// A recursive projection path needs its terminal in the current Memo. Later insertions can supply it.
	const auto &pattern = rule.pattern;
	for (idx_t i = 0; i < pattern.children.size(); i++) {
		const auto &child = pattern.children[i];
		const auto target = child.projected_join ? optional<LogicalOperatorType>(child.type) : child.projection_target;
		if (!target || memo.HasLogicalOperator(*target)) {
			continue;
		}
		if (pattern.repetition && pattern.repetition->slot == i &&
		    memo.GetChildGroups(expression).size() < pattern.children.size()) {
			continue;
		}
		return NativeRuleResult::COMPLETED;
	}
	const bool resumable = continuation && budget.HasLocalLimit() && !budget.HasThrowingWorkLimit();
	if (resumable && !saved && (rule.resumable_batch || (!binding_limit && !work_limit))) {
		saved = make_uniq<ApplicationProgress>();
		saved->memo_version = memo.GetVersion();
		saved->memo_revision = memo.GetRevision();
		saved->scope = application_scope;
		saved->remaining_rule_work = work_limit;
		saved->cursor = make_uniq<NativeBindingCursor>(memo, expression, rule.pattern, budget);
	}
	ApplicationProgress scratch;
	auto &progress = saved ? *saved : scratch;
	NativeRuleResult stop = NativeRuleResult::COMPLETED;
	const bool record_application =
	    SupportsApplicationCheckpoint(rule) && !binding_limit && !work_limit && !budget.HasLocalLimit() && !saved;
	ApplicationCheckpoint checkpoint;
	checkpoint.source_identity = memo.GetLogicalExpressionIdentity(expression);
	bool complete_application = false;
	optional_ptr<ApplicationCheckpoint> application_reads;
	if (record_application) {
		application_reads = checkpoint;
	}
	{
		const auto work_start = budget.GetConsumedWork();
		SearchBudget::WorkScope work(budget, saved ? saved->remaining_rule_work : work_limit);
		optional_idx outputs;
		auto finish_generation = [&]() {
			while (progress.generation_work) {
				if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				progress.generation_work--;
			}
			outputs = progress.pending_trigger->candidates;
			if (sink.record_history) {
				triggers.push_back(*progress.pending_trigger);
			}
			progress.pending_trigger = nullopt;
			return true;
		};
		auto apply_binding = [&](const MemoBinding &binding) {
			if (progress.pending_trigger) {
				return finish_generation();
			}
			auto &binding_key = progress.binding_key;
			optional<FrozenBinding> frozen;
			if (once) {
				if (!binding_key.history) {
					binding_key.history = make_shared_ptr<BindingHistory>(rule.stage_independent ? 0 : stage);
					binding_key.history->Append(rule_id.index);
					binding_key.pending.push_back(binding);
				}
				const auto version = memo.GetNormalizationVersion();
				auto &bindings = generated_bindings.try_emplace(rule_id.index, version).first->second;
				const bool stale = bindings.version != version;
				if (!BuildBindingKey(rule, binding_key, stale)) {
					return false;
				}
				if (rule.dependency == NativeRuleDependency::BINDING_STATISTICS && !binding_key.inputs.empty() &&
				    !ReadStatisticsDependencies(binding_key, application_reads)) {
					return false;
				}
				if (rule.dependency == NativeRuleDependency::BINDING_FILTER_PROPERTIES &&
				    !BuildFilterPropertiesKey(binding, rule, binding_key, application_reads)) {
					return false;
				}
				frozen = FreezeBinding(binding_key.history);
				bool known = bindings.entries.count(*frozen) != 0;
				// An opaque edge can change only with its parent. Check every exposed member of the binding.
				if (!known && stale && binding_key.may_have_aliases) {
					if (!NormalizeGeneratedBindings(bindings)) {
						return false;
					}
					known = bindings.entries.count(*frozen) != 0;
				}
				if (known) {
					binding_key.Reset();
					return true;
				}
			}
			NativeRuleTrigger current {rule_id, group, binding.expression, memo.GetVersion()};
			auto &trigger = sink.record_history ? triggers.emplace_back(current) : current;
			const bool resume_batch = rule.resumable_batch && progress.resume_generation;
			if (saved) {
				context.resume_legal = progress.resume_legal;
			}
			trigger.legal =
			    resume_batch || (progress.resume_legal ? progress.resume_legal(context) : rule.legal(binding, context));
			if (trigger.legal) {
				// A continuation resumes the same dispatch. Recheck the deadline after legality without paying twice.
				const bool stopped = progress.resume_generation ? budget.DeadlineReached() || budget.IsExhausted()
				                                                : !budget.TryConsumeWork(SearchWork::GENERATE);
				if (stopped) {
					if (saved && sink.record_history) {
						triggers.pop_back();
					}
					return false;
				}
				const auto generation_start = budget.GetConsumedWork();
				idx_t deferred_work = 0;
				NativeCandidateEmitter emit(budget, binding.expression,
				                            saved && !rule.resumable_batch ? &deferred_work : nullptr,
				                            saved && rule.resumable_batch ? &progress.batch_work : nullptr);
				auto stage = [&]() {
					trigger.candidates = progress.batch_candidates + emit.candidates.size();
					for (auto &candidate : emit.candidates) {
						progress.staged.push_back(std::move(candidate));
					}
				};
				try {
					const auto &generate = progress.resume_generation ? progress.resume_generation : rule.generate;
					generate(binding, context, emit);
				} catch (const SearchBudget::WorkLimitReached &limit) {
					if (work.OwnsLimit(limit)) {
						stage();
					}
					throw;
				}
				if (!saved || !budget.IsExhausted()) {
					progress.generation_work = deferred_work;
					stage();
				} else if (emit.continuation) {
					if (rule.resumable_batch) {
						stage();
						progress.batch_candidates = trigger.candidates;
					}
					progress.resume_generation = std::move(emit.continuation);
				} else if (!rule.resumable_batch && !progress.resume_generation && emit.candidates.empty() &&
				           budget.GetConsumedWork() == generation_start) {
					// The first work request stopped before the generator could emit anything. Keep its dispatch.
					progress.resume_generation = std::ref(rule.generate);
				}
			}
			trigger.completed = !budget.IsExhausted();
			const auto completed = trigger.completed;
			if (once && trigger.completed) {
				progress.completed_bindings.push_back(std::move(*frozen));
				binding_key.Reset();
			}
			if (progress.generation_work) {
				// Keep the trigger private alongside the staged candidates and binding history until fully charged.
				progress.pending_trigger = trigger;
				if (sink.record_history) {
					triggers.pop_back();
				}
				return finish_generation();
			}
			if (completed && trigger.legal) {
				outputs = trigger.candidates;
			}
			if (saved && !completed && sink.record_history) {
				triggers.pop_back();
			}
			return completed;
		};
		bool limited = false;
		bool policy_stop = false;
		try {
			NativeBindingCursor::ReadCallback on_read;
			if (record_application) {
				if (!checked || checked->memo_revision != memo.GetRevision() ||
				    checked->application_revision != application_revision) {
					auto complete = CheckApplicationComplete(expression, rule_id);
					if (!complete) {
						return NativeRuleResult::BUDGET_EXHAUSTED;
					}
					if (*complete) {
						return NativeRuleResult::COMPLETED;
					}
				}
				on_read = [&](GroupId input, bool members) {
					auto found = checkpoint.groups.find(input.index);
					if (found != checkpoint.groups.end() && (!members || found->second.members)) {
						return;
					}
					// A later expansion upgrades an opaque read to include the group's logical members.
					optional<GroupDependencyProgress> pending;
					auto signature = ReadApplicationGroup(input, members, pending);
					if (signature) {
						checkpoint.groups.insert_or_assign(input.index, ApplicationGroup {members, *signature});
					}
				};
			}
			if (rule.prepare_group_statistics) {
				context.prepared_statistics = GetStatistics().GetGroupStatisticsSnapshot(group);
			}
			auto emit = [&](const MemoBinding &binding) {
				outputs = optional_idx();
				if (!apply_binding(binding)) {
					return false;
				}
				// A resumed binding may now be rejected or already present in the history.
				progress.resume_legal = nullptr;
				progress.resume_generation = nullptr;
				progress.batch_candidates = 0;
				policy_stop = !rule.binding_policy.Finish(progress.bindings, binding, outputs.IsValid(),
				                                          outputs.IsValid() ? outputs.GetIndex() : 0);
				limited = binding_limit && progress.bindings.visited >= *binding_limit;
				return !limited && !policy_stop;
			};
			auto result = saved
			                  ? NativeRuleAdapter::EnumerateBindings(memo, *saved->cursor, budget, saved->binding, emit)
			                  : NativeRuleAdapter::EnumerateBindings(memo, expression, rule.pattern, budget, emit, 1000,
			                                                         std::move(on_read));
			if (record_application && result == MemoMatchResult::COMPLETED && !limited) {
				ApplicationKeyProgress key_build;
				key_build.phase = ApplicationKeyProgress::Phase::PROPERTIES;
				if (!BuildApplicationKey(checkpoint, key_build)) {
					return NativeRuleResult::BUDGET_EXHAUSTED;
				}
				checkpoint.key = std::move(key_build.key);
				// Matcher and subtree filter reads follow logical children, whose changes invalidate the owner.
				if (checkpoint.statistics.empty()) {
					checkpoint.checked_properties =
					    memo.GetLogicalPropertiesVersion(memo.GetExpressionGroup(expression));
					checkpoint.complete = true;
				}
				complete_application = true;
			}
			if (result == MemoMatchResult::BUDGET_EXHAUSTED) {
				if (saved) {
					if (saved->remaining_rule_work) {
						*saved->remaining_rule_work -= budget.GetConsumedWork() - work_start;
					}
					*continuation = std::move(saved);
				}
				return NativeRuleResult::BUDGET_EXHAUSTED;
			}
			if (result == MemoMatchResult::STOPPED && !limited && !policy_stop) {
				throw InternalException("Native rule stopped without a limit or exhausted budget");
			}
			if (limited) {
				stop = NativeRuleResult::BINDING_LIMIT;
			} else if (policy_stop) {
				stop = NativeRuleResult::POLICY_STOP;
			}
		} catch (const SearchBudget::WorkLimitReached &limit) {
			if (!work.OwnsLimit(limit)) {
				throw;
			}
			stop = NativeRuleResult::WORK_LIMIT;
		}
	}
	context.prepared_statistics.reset();
	progress.rule = rule_id;
	progress.target = group;
	// A rule cap ends enumeration. The outer stage can still pause insertion of the completed prefix.
	if (!saved && resumable && (!progress.staged.empty() || !progress.completed_bindings.empty())) {
		saved = make_uniq<ApplicationProgress>();
		saved->scope = application_scope;
		saved->rule = rule_id;
		saved->target = group;
		saved->staged = std::move(progress.staged);
		saved->completed_bindings = std::move(progress.completed_bindings);
	}
	if (saved) {
		saved->cursor.reset();
		saved->resume_legal = nullptr;
		saved->resume_generation = nullptr;
		saved->publication_result = stop;
		auto properties = memo.GetLogicalPropertiesVersion(group);
		stop = PublishApplication(std::move(saved), *continuation);
		if (stop != NativeRuleResult::COMPLETED || HasGlobalExplorationDependency(rule_id) ||
		    HasStatisticsExplorationDependency(rule_id)) {
			return stop;
		}
		checkpoint.checked_properties = properties;
		checkpoint.complete = true;
		complete_application = true;
	} else if (!PublishCandidates(progress)) {
		return NativeRuleResult::BUDGET_EXHAUSTED;
	}
	if (complete_application && stop == NativeRuleResult::COMPLETED) {
		completed_applications[expression.index][rule_id.index] = std::move(checkpoint);
		application_revision++;
	}
	return stop;
}

bool NativeRuleSearch::IsCurrentApplication(const ApplicationProgress &progress) const {
	return progress.memo_version == memo.GetVersion() && progress.memo_revision == memo.GetRevision() &&
	       progress.scope == application_scope && !budget.HasThrowingWorkLimit();
}

bool NativeRuleSearch::PublishCandidates(ApplicationProgress &progress) {
	PlanningCallbackProfiler<0> profile(optimizer.context, registry.GetRuleName(progress.rule).c_str(),
	                                    "CBO publication");
	for (; progress.next_candidate < progress.staged.size(); progress.next_candidate++) {
		auto &candidate = progress.staged[progress.next_candidate];
		try {
			if (candidate.plan) {
				// Only a budget stop retains the staged plan. Capacity rejection consumes it.
				if (!sink.TryInsertPlanCandidate(progress.rule, candidate.source, progress.target,
				                                 std::move(*candidate.plan), std::move(candidate.output_mapping),
				                                 progress.publication) &&
				    budget.IsExhausted()) {
					return false;
				}
			} else if (!sink.TryInsertCandidate(progress.rule, candidate.source, progress.target,
			                                    std::move(candidate.snapshot), std::move(candidate.children),
			                                    std::move(candidate.output_mapping), progress.publication)) {
				return false;
			}
		} catch (const MemoIndirectCycleException &) {
			// The Memo restored the pre-insertion graph. Continue publishing independent alternatives.
			budget.CheckInterrupt();
		}
		progress.publication = {};
	}
	// Key construction already paid for small applications. Bound each additional batch of set insertions.
	constexpr idx_t history_batch_size = 64;
	auto &next = progress.next_history;
	while (next < progress.completed_bindings.size()) {
		if (next ? !budget.TryConsumeWork(SearchWork::CONTEXT) : budget.DeadlineReached()) {
			return false;
		}
		// A suspended normalization borrows iterators from this set.
		auto &bindings = generated_bindings.at(progress.rule.index);
		bindings.normalization.reset();
		const auto end = next + MinValue<idx_t>(history_batch_size, progress.completed_bindings.size() - next);
		for (; next < end; next++) {
			bindings.entries.insert(std::move(progress.completed_bindings[next]));
		}
	}
	return true;
}

NativeRuleResult NativeRuleSearch::PublishApplication(unique_ptr<ApplicationProgress> progress,
                                                      unique_ptr<ApplicationProgress> &continuation) {
	if (PublishCandidates(*progress)) {
		return progress->publication_result;
	}
	// Earlier candidates from this same application may have changed the Memo.
	progress->memo_version = memo.GetVersion();
	progress->memo_revision = memo.GetRevision();
	continuation = std::move(progress);
	return NativeRuleResult::BUDGET_EXHAUSTED;
}

optional<NativeRuleResult> NativeRuleSearch::ResumePublication(unique_ptr<ApplicationProgress> &continuation) {
	if (!continuation || continuation->cursor) {
		return nullopt;
	}
	if (!IsCurrentApplication(*continuation)) {
		continuation.reset();
		return nullopt;
	}
	ApplicationGuard guard(applying);
	return PublishApplication(std::move(continuation), continuation);
}

NativeRuleSearch::~NativeRuleSearch() = default;

vector<bool> NativeRuleSearch::GetEnabledExplorationRules() const {
	vector<bool> enabled;
	enabled.reserve(registry.GetRuleCount());
	for (auto &rule : registry.rules) {
		enabled.push_back(IsRuleEnabled(rule));
	}
	return enabled;
}

void NativeRuleSearch::ValidateSession(const Memo &session_memo, const SearchBudget &session_budget) const {
	if (&memo != &session_memo || &budget != &session_budget) {
		throw InvalidInputException("Native rule search belongs to another CBO session");
	}
	if (failed || running || applying) {
		throw InternalException("Native rule search session is unavailable");
	}
}

MemoSearch &NativeRuleSearch::GetMemoSearch() {
	if (!standalone_jobs) {
		standalone_jobs = make_uniq<MemoSearch>(memo, budget, this);
	}
	return *standalone_jobs;
}

SchedulerResult NativeRuleSearch::Explore(optional<GroupId> root) {
	if (failed) {
		throw InternalException("Cannot resume failed native rule search");
	}
	if (running || applying) {
		throw InternalException("Cannot resume running native rule search");
	}
	budget.CheckInterrupt();
	auto &jobs = GetMemoSearch();
	running = true;
	try {
		jobs.Prepare();
		if (root) {
			root = memo.ResolveGroup(*root);
		}
		if (!jobs.HasExplorationRules() || (root && jobs.GetState(*root) >= MemoState::EXPLORED)) {
			running = false;
			return SchedulerResult::COMPLETED;
		}
		if (!standalone_scheduler) {
			standalone_scheduler = make_uniq<SearchScheduler>(budget);
		}
		auto &scheduler = *standalone_scheduler;
		if (root) {
			jobs.ScheduleExploration(scheduler, *root);
		} else {
			jobs.ScheduleAllExploration(scheduler);
		}
		auto result = scheduler.ExecuteTasks();
		running = false;
		return result;
	} catch (...) {
		jobs.Clear();
		failed = true;
		running = false;
		throw;
	}
}

const vector<NativeCandidateRecord> &NativeRuleSearch::GetCandidateRecords() const {
	return sink.GetCandidateRecords();
}

const vector<NativeRuleTrigger> &NativeRuleSearch::GetRuleTriggers() const {
	return triggers;
}

} // namespace duckdb
