#pragma once

#include "duckdb/optimizer/cbo/cost_model.hpp"
#include "duckdb/optimizer/cbo/memo.hpp"

namespace duckdb {
class PhysicalPlanGenerator;
class PhysicalOperator;
namespace cbo {

//! The host binds one approved version at sealing. Its factory transfers the lease to the execution operator.
using UnaryFactory = std::function<duckdb::PhysicalOperator &(PhysicalPlanGenerator &, duckdb::PhysicalOperator &)>;
struct PublishedVersion {
	idx_t version = 0;
	idx_t abi = 0;
	idx_t evidence = 0;
	shared_ptr<const LocalCostModel> model;
	std::function<UnaryFactory(ClientContext &, LogicalOperator &, vector<unique_ptr<LogicalOperator>> &)> bind;
};

//! A snapshot is copied into the query registry. Only the binding callback may check revocation.
struct UnaryPublication {
	//! The legacy uint8_t implementation and alternate bit occupy the first 512 IDs.
	static constexpr idx_t FIRST_FAMILY = 512;
	string provider;
	string name;
	PhysicalOperatorId family;
	idx_t generation = 0;
	idx_t abi = 0;
	vector<LogicalOperatorType> pattern;
	std::function<bool(const vector<reference<const LogicalOperator>> &)> supports;
	vector<PublishedVersion> versions;
};

class PublishedOperator final : public TypedPhysicalOperator<PublishedOperator> {
public:
	PublishedOperator(shared_ptr<const UnaryPublication> publication, idx_t version_index,
	                  vector<GroupExpressionId> path_p, vector<shared_ptr<const NativeOperatorSnapshot>> semantics_p)
	    : TypedPhysicalOperator(publication->family), snapshot(std::move(publication)),
	      version(snapshot->versions.at(version_index)), path(std::move(path_p)), semantics(std::move(semantics_p)) {
		if (path.empty() || path.size() != semantics.size() || path.size() != snapshot->pattern.size() ||
		    !version.model) {
			throw InvalidInputException("Incomplete published operator");
		}
	}

	optional_ptr<const ExecutionMapping> Mapping() const override;

	optional_ptr<const vector<GroupExpressionId>> UnaryCoverage() const override {
		return path;
	}

	void ConfigureCost(CostInput &input) const override {
		input.operation = CostOperation::PROVIDER;
	}

	optional_ptr<const LocalCostModel> CostModel() const override {
		return version.model;
	}

	bool AcceptsArity(idx_t arity) const override {
		return arity == 1;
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

	bool Equals(const PublishedOperator &other) const {
		if (snapshot->provider != other.snapshot->provider || snapshot->name != other.snapshot->name ||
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

	hash_t HashParameters() const override {
		auto hash = CombineHash(Hash(snapshot->generation), Hash(version.version));
		for (auto expression : path) {
			hash = CombineHash(hash, Hash(expression.index));
		}
		return CombineHash(hash, Hash(version.evidence));
	}

	GroupId Input(const Memo &memo, GroupExpressionId origin) const;

	const shared_ptr<const UnaryPublication> snapshot;
	const PublishedVersion &version;
	const vector<GroupExpressionId> path;

private:
	const vector<shared_ptr<const NativeOperatorSnapshot>> semantics;
};

} // namespace cbo
} // namespace duckdb
