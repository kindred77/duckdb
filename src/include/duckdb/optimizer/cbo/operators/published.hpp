#pragma once

#include "duckdb/common/set.hpp"
#include "duckdb/optimizer/cbo/cost/cost_model.hpp"
#include "duckdb/optimizer/cbo/search/memo.hpp"
#include "duckdb/optimizer/cbo/translate/execution_mapping.hpp"

namespace duckdb {
class NativeRuleRegistry;
class PhysicalPlanGenerator;
class PhysicalOperator;
namespace cbo {

//! The host binds one approved version at sealing. Its factory transfers the lease to the execution operator.
using PublishedFactory =
    std::function<duckdb::PhysicalOperator &(PhysicalPlanGenerator &, const ExecutionMapping::Inputs &)>;
struct PublishedVersion {
	idx_t version = 0;
	idx_t abi = 0;
	idx_t evidence = 0;
	shared_ptr<const LocalCostModel> model;
	std::function<PublishedFactory(ClientContext &, LogicalOperator &, vector<unique_ptr<LogicalOperator>> &)> bind;
};

class PublishedOperator;
struct PhysicalPublication;

struct PublishedMatch {
	shared_ptr<const PhysicalPublication> publication;
	idx_t version_index;
	vector<GroupExpressionId> path;
	vector<shared_ptr<const NativeOperatorSnapshot>> semantics;
	idx_t transform_index;
};

struct PublishedImplementation {
	string name;
	vector<LogicalOperatorType> pattern;
	std::function<bool(const vector<reference<const LogicalOperator>> &)> supports;
};

//! A snapshot is copied into the query registry. Only the binding callback may check revocation.
struct PhysicalPublication : PublishedImplementation {
	//! The legacy uint8_t implementation and alternate bit occupy the first 512 IDs.
	static constexpr idx_t FIRST_FAMILY = 512;
	string provider;
	PhysicalOperatorId family;
	idx_t generation = 0;
	idx_t abi = 0;
	optional<set<idx_t>> stages;
	//! Each approved transform targets this exact family, ABI, request policy and version set.
	vector<PublishedImplementation> implementations;
	const PublishedImplementation &Transform(idx_t index) const {
		if (index == 0) {
			return *this;
		}
		return implementations.at(index - 1);
	}
	vector<PublishedVersion> versions;
	const vector<InputConsumption> &Inputs() const {
		return inputs;
	}
	shared_ptr<const PublishedOperator> Instantiate(PublishedMatch match) const {
		return instantiate(std::move(match));
	}

	template <class OP>
	void Define() {
		inputs = OP::InputModes();
		instantiate = [](PublishedMatch match) {
			return make_shared_ptr<const OP>(std::move(match));
		};
	}

	//! Fusion covers a unary chain. A single matched expression retains its original physical slots.
	void ValidateShape() const;

private:
	vector<InputConsumption> inputs;
	std::function<shared_ptr<const PublishedOperator>(PublishedMatch)> instantiate;
};

class PublicationState;
struct ExplorationPublication;

//! The two independently approved sets are captured together at query start.
class PublicationSnapshot {
public:
	static void Replace(ClientContext &context, vector<PhysicalPublication> approved);
	static shared_ptr<const PublicationSnapshot> Capture(ClientContext &context);

	void Register(NativeRuleRegistry &registry) const;

private:
	friend struct ExplorationPublication;
	friend class PublicationState;
	shared_ptr<const vector<PhysicalPublication>> physical;
	shared_ptr<const vector<ExplorationPublication>> exploration;
};

class PublishedOperator : public TypedPhysicalOperator<PublishedOperator> {
public:
	explicit PublishedOperator(PublishedMatch match)
	    : TypedPhysicalOperator(match.publication->family), snapshot(std::move(match.publication)),
	      version(snapshot->versions.at(match.version_index)), path(std::move(match.path)),
	      pattern(snapshot->Transform(match.transform_index).pattern), semantics(std::move(match.semantics)) {
		if (path.empty() || path.size() != semantics.size() || path.size() != pattern.size() || !version.model) {
			throw InvalidInputException("Incomplete published operator");
		}
	}

	optional_ptr<const ExecutionMapping> Mapping() const final;

	bool RequiresOriginalInputs() const final {
		return path.size() == 1 && snapshot->Inputs().size() != 1;
	}

	optional_ptr<const vector<GroupExpressionId>> UnaryCoverage() const final {
		if (snapshot->Inputs().size() == 1) {
			return path;
		}
		return nullptr;
	}

	void ConfigureCost(CostInput &input) const final {
		input.operation = CostOperation::PROVIDER;
		input.consumption = snapshot->Inputs();
	}

	optional_ptr<const LocalCostModel> CostModel() const final {
		return version.model;
	}

	bool AcceptsArity(idx_t arity) const final {
		return arity == snapshot->Inputs().size();
	}

	bool Equals(const PublishedOperator &other) const {
		if (snapshot != other.snapshot || pattern != other.pattern || snapshot->Inputs() != other.snapshot->Inputs() ||
		    snapshot->generation != other.snapshot->generation || version.version != other.version.version ||
		    version.abi != other.version.abi || version.evidence != other.version.evidence || path != other.path) {
			return false;
		}
		for (idx_t i = 0; i < semantics.size(); i++) {
			if (semantics[i] != other.semantics.at(i) && !semantics[i]->MatchesParameters(*other.semantics.at(i))) {
				return false;
			}
		}
		return true;
	}

	hash_t HashParameters() const final {
		auto hash = CombineHash(Hash(snapshot->generation), Hash(version.version));
		for (auto expression : path) {
			hash = CombineHash(hash, Hash(expression.index));
		}
		return CombineHash(hash, Hash(version.evidence));
	}

	vector<GroupId> Inputs(const Memo &memo, GroupExpressionId origin) const;

	const shared_ptr<const PhysicalPublication> snapshot;
	const PublishedVersion &version;
	const vector<GroupExpressionId> path;
	const vector<LogicalOperatorType> &pattern;

private:
	const vector<shared_ptr<const NativeOperatorSnapshot>> semantics;
};

class PublishedUnary final : public PublishedOperator {
public:
	using PublishedOperator::PublishedOperator;

	static vector<InputConsumption> InputModes() {
		return {InputConsumption::STREAM};
	}

	SourceBehavior Sources() const override {
		return SourceBehavior::PROBE;
	}

	void RequireInput(idx_t slot, const RequiredProperties &parent, RequiredProperties &input) const override {
		if (slot) {
			throw InternalException("Invalid published input slot");
		}
		input.single_source = parent.single_source;
	}

	void DeriveProperties(const vector<reference<const DerivedProperties>> &inputs,
	                      DerivedProperties &output) const override {
		const auto &source = inputs.at(0).get();
		output.single_source = source.single_source;
		output.native_single_source = source.native_single_source;
		output.native_source_order = source.native_source_order;
		output.native_source_batch_index = source.native_source_batch_index;
		output.source_batch_index = source.source_batch_index;
		output.preserve_source_order = source.preserve_source_order;
	}
};

} // namespace cbo
} // namespace duckdb
