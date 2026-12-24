#pragma once

#include "duckdb/common/typed_index.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/optimizer/cbo/base/properties.hpp"

namespace duckdb {

enum class OptimizationLevel : uint8_t { LOW, HIGH };

struct PhysicalOperatorId : public TypedIndex<PhysicalOperatorId> {
	using TypedIndex::TypedIndex;
};

struct GroupExpressionId;
class Memo;
class NativeOperatorSnapshot;
class NativeStatisticsProvider;
class SearchBudget;
struct CostInput;
struct SearchEnvironment;
struct NativeCandidateWork;
struct NativeScalarProperties;
struct CostContext;
struct ChildOptimizationRequest;

struct PhysicalSourceCapabilities {
	OrderPreservationType source_order = OrderPreservationType::INSERTION_ORDER;
	bool supports_batch_index = false;
};

namespace cbo {
class LocalCostModel;
class FamilyParameters;
class CostProgram;
class ExecutionMapping;
struct SourceRequests;
//! A single selected combination can propose one alternative child requirement.
class InputRefinementTask {
public:
	virtual ~InputRefinementTask() = default;
	virtual optional<RequiredProperties> Next(const CostContext &selected, SearchBudget &budget) = 0;
};
struct InputRefinement {
	idx_t slot;
	std::function<unique_ptr<InputRefinementTask>(const Memo &, NativeStatisticsProvider &)> start;
};
struct InputRequestContext;

enum class Enforcement : uint8_t { SATISFIED, REQUIRED, PROHIBITED };

enum class InputRole : uint8_t { INPUT, PROBE, BUILD };
//! How a selected pipeline can consume an adaptive producer.
enum class ExchangeFlow : uint8_t {
	UNKNOWN,
	LEAF,
	READER,
	NESTED,
	FORWARD,
	FILTER,
	PREFIX,
	BARRIER,
	FANOUT,
	BUILD_FIRST,
	GROUPED,
	REDUCTION
};
enum class SourceBehavior : uint8_t { SINGLE, PROBE, MULTIPLE, SELECTED };

enum class SourceRouting : uint8_t { OWN, INPUT, PROBE, ALL };
struct SourceContract {
	SourceRouting routing;
	PhysicalSourceCapabilities capabilities;
	static SourceContract Own(OrderPreservationType order, bool batch = false) {
		return {SourceRouting::OWN, {order, batch}};
	}
	static SourceContract Forward(SourceRouting routing) {
		return {routing, {}};
	}
};

//! Output positions visible to the parent after the selected inputs have been rebound.
struct OutputLayout {
	enum class Kind : uint8_t { DECLARED, PREFIX, CONCATENATE, PROJECTED_SUFFIX };
	Kind kind = Kind::DECLARED;
	idx_t input = 0;
	optional_ptr<const vector<column_t>> columns;
	static OutputLayout Prefix(idx_t slot = 0) {
		return {Kind::PREFIX, slot, nullptr};
	}
	static OutputLayout Concatenate() {
		return {Kind::CONCATENATE, 0, nullptr};
	}
	static OutputLayout Suffix(const vector<column_t> &columns) {
		return {Kind::PROJECTED_SUFFIX, 0, columns};
	}
};

//! Immutable implementation semantics. The enclosing expression owns its input slots.
class PhysicalOperator {
public:
	explicit PhysicalOperator(PhysicalOperatorId family_p) : family(family_p) {
	}
	virtual ~PhysicalOperator() = default;

	const PhysicalOperatorId family;

public:
	//! Native implementations must retain the exact parameter snapshot of their logical origin.
	virtual bool HasOrigin(idx_t, const NativeOperatorSnapshot &) const {
		return false;
	}

	virtual bool Available(const SearchEnvironment &, bool) const {
		return true;
	}

	virtual OptimizationLevel Priority() const {
		return OptimizationLevel::LOW;
	}

	virtual optional_ptr<const ExecutionMapping> Mapping() const {
		return nullptr;
	}

	//! A direct implementation must keep its origin's ordered child groups.
	virtual bool RequiresOriginalInputs() const {
		return false;
	}

	//! Logical steps in root-to-input order when one physical input covers a unary chain.
	virtual optional_ptr<const vector<GroupExpressionId>> UnaryCoverage() const {
		return nullptr;
	}

	//! Initialize the local algorithm and its invariant resource requirements before metadata costing.
	virtual void ConfigureCost(CostInput &input) const {
	}

	virtual shared_ptr<const CostProgram> PrepareCost(const NativeScalarProperties &) const {
		return nullptr;
	}

	virtual optional_ptr<const LocalCostModel> CostModel() const {
		return nullptr;
	}

	virtual bool AcceptsArity(idx_t arity) const {
		return true;
	}

	virtual InputRole Role(idx_t slot) const {
		return InputRole::INPUT;
	}

	//! Request zero supplies the incumbent path. Other requests compete in ordinary exploration.
	virtual idx_t OptimizationRequests(const RequiredProperties &, idx_t arity) const {
		return 1;
	}

	virtual vector<idx_t> ChildOptimizationOrder() const {
		return {};
	}

	virtual PositionalInput Positional(PositionalInput requested, const NativeScalarProperties &scalar) const {
		return PositionalInput::NONE;
	}
	virtual bool MapsExpressions() const {
		return false;
	}
	virtual bool ReusesSeed() const {
		return false;
	}

	virtual OutputLayout Layout() const {
		return {};
	}

	virtual idx_t SourceChild() const {
		return 0;
	}

	virtual SourceBehavior Sources() const {
		return SourceBehavior::MULTIPLE;
	}

	//! Enumerate source capability proofs for the first executable path.
	virtual PhysicalSourceCapabilities SelectedSources(const shared_ptr<const FamilyParameters> &parameters,
	                                                   const vector<PhysicalSourceCapabilities> &children,
	                                                   NativeCandidateWork &work) const;
	virtual void EnumerateSources(SourceRequests &requests) const;
	//! A variant is requested explicitly by its primary source or as a fallback.
	virtual bool IsSeedVariant() const {
		return false;
	}
	virtual bool RequiresAlternativeSeed() const {
		return false;
	}
	virtual bool HasContextualOrder() const {
		return false;
	}

	virtual ExchangeFlow ExchangeInput() const {
		return ExchangeFlow::UNKNOWN;
	}
	virtual SourceContract SourceProperties() const {
		return Sources() == SourceBehavior::PROBE ? SourceContract::Forward(SourceRouting::INPUT)
		                                          : SourceContract::Own(OrderPreservationType::NO_ORDER);
	}

	virtual optional_ptr<const OrderSpec> EnforcedOrder() const {
		return nullptr;
	}

	virtual bool PreservesOrder() const {
		return false;
	}

	virtual bool PreservesPartitions() const {
		return false;
	}

	virtual void RequireInput(idx_t slot, const RequiredProperties &parent, RequiredProperties &input) const {
	}

	//! Refine a prepared input with the children already selected for this request.
	virtual void RefineInput(const InputRequestContext &, ChildOptimizationRequest &) const {
	}

	//! Pricing can produce another request even when this combination loses.
	virtual optional<InputRefinement> Refinement() const {
		return nullopt;
	}

	//! Whether to try this implementation after another seed for the same expression.
	virtual bool ConsiderSeedAfter(const CostContext &) const {
		return true;
	}

	//! Called after child selection and property derivation, before costing or enforcement.
	virtual bool ValidContext(const CostContext &) const {
		return true;
	}

	virtual bool AllowsEnforcement(const RequiredProperties &, const DerivedProperties &) const {
		return !EnforcedOrder();
	}

	Enforcement Enforce(const RequiredProperties &required, const DerivedProperties &delivered,
	                    const LocalTopology &topology) const {
		if (delivered.Satisfies(required, topology)) {
			return Enforcement::SATISFIED;
		}
		return AllowsEnforcement(required, delivered) ? Enforcement::REQUIRED : Enforcement::PROHIBITED;
	}

	virtual void DeriveLocalProperties(DerivedProperties &output) const {
	}

	virtual void DeriveProperties(const vector<reference<const DerivedProperties>> &inputs,
	                              DerivedProperties &output) const {
	}

	template <class OP>
	optional_ptr<const OP> TryCast() const {
		if (&ParameterType() != &OP::TypeTag()) {
			return nullptr;
		}
		return static_cast<const OP &>(*this);
	}

	hash_t HashValue() const {
		return CombineHash(Hash(family.index), HashParameters());
	}

	bool Matches(const PhysicalOperator &other) const {
		return family == other.family && &ParameterType() == &other.ParameterType() && MatchesParameters(other);
	}

protected:
	virtual const uint8_t &ParameterType() const = 0;
	virtual hash_t HashParameters() const = 0;
	virtual bool MatchesParameters(const PhysicalOperator &other) const = 0;
};

//! Local cast guard for parameter comparison, independent of the plan's stable family ID.
template <class OP>
class TypedPhysicalOperator : public PhysicalOperator {
protected:
	using PhysicalOperator::PhysicalOperator;

private:
	friend class PhysicalOperator;
	const uint8_t &ParameterType() const final {
		return TypeTag();
	}

	static const uint8_t &TypeTag() {
		static constexpr uint8_t tag = 0;
		return tag;
	}

	bool MatchesParameters(const PhysicalOperator &other) const final {
		return static_cast<const OP &>(*this).Equals(static_cast<const OP &>(other));
	}
};

} // namespace cbo
} // namespace duckdb
