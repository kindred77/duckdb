#include "recipe_catalog.hpp"
#include "duckdb/common/types/hash.hpp"

namespace duckdb {
namespace cbo {

shared_ptr<const NativeCandidateParameters>
RecipeCatalog::FreezeCandidateParameters(GroupExpressionId expression, NativePhysicalImplementation implementation,
                                         const OrderSpec &order, idx_t estimated_cardinality,
                                         shared_ptr<const cbo::FamilyParameters> program, PhysicalOperatorId family,
                                         shared_ptr<const PhysicalOperator> definition) {
	if (registered_implementations >= 100000) {
		throw InvalidInputException("Native physical implementation limit exceeded");
	}
	const auto version = query.GetMemoVersion();
	const auto registration_version = query.GetVersion();
	auto parameters = make_shared_ptr<const NativeCandidateParameters>(NativeRegistration {
	    ImplementationId(registered_implementations), expression, implementation, family, order, estimated_cardinality,
	    registration_version, version.first, version.second, std::move(program), std::move(definition)});
	registered_implementations++;
	return parameters;
}

shared_ptr<const NativeCandidateParameters> RecipeCatalog::Register(
    GroupExpressionId expression, NativePhysicalImplementation implementation, const OrderSpec &order,
    idx_t estimated_cardinality, NativeCandidateWork &work, shared_ptr<const cbo::FamilyParameters> &&program,
    const shared_ptr<const PhysicalOperator> &definition, optional_ptr<RegistrationProgress> progress) {
	if (!definition) {
		throw InternalException("Missing physical definition during parameter registration");
	}
	const auto family = definition->family;
	RegistrationProgress scratch;
	auto &cursor = progress ? *progress : scratch;
	auto &hash = cursor.hash;
	if (!cursor.key) {
		hash = CombineHash(Hash(expression.index), Hash(query.memo.GetVersion()));
		hash = CombineHash(hash, Hash(estimated_cardinality));
		hash = CombineHash(hash, Hash(static_cast<uint8_t>(implementation)));
		hash = CombineHash(hash, definition->HashValue());
	}
	for (; cursor.key < order.keys.size(); cursor.key++) {
		auto &key = order.keys[cursor.key];
		work.Step();
		hash = CombineHash(hash, Hash(key.slot));
		hash = CombineHash(hash, Hash(static_cast<uint8_t>(key.direction)));
		hash = CombineHash(hash, Hash(static_cast<uint8_t>(key.null_order)));
		hash = CombineHash(hash, Hash(key.collation.c_str(), key.collation.size()));
	}
	auto bucket =
	    CombineHash(hash, Hash(static_cast<uint8_t>(order.keys.empty() ? PropertyScope::LOCAL : order.scope)));
	// Reuse identities for parameter-free operators and normalized sort keys.
	const bool reusable = !program || bool(cbo::ReadParameters<vector<BoundOrderByNode>, false>(program));
	auto found = reusable_parameters.find(bucket);
	if (reusable && found != reusable_parameters.end()) {
		for (; cursor.existing < found->second.size(); cursor.existing++) {
			const auto &existing = found->second[cursor.existing];
			work.Step();
			if (existing->expression == expression && existing->implementation == implementation &&
			    existing->physical_operator == family && existing->memo_version == query.memo.GetVersion() &&
			    existing->memo_revision == query.memo.GetRevision() && existing->enforced_order == order &&
			    existing->estimated_cardinality == estimated_cardinality &&
			    (existing->definition == definition || existing->definition->Matches(*definition))) {
				return existing;
			}
		}
	}
	work.Step();
	auto parameters = FreezeCandidateParameters(expression, implementation, order, estimated_cardinality,
	                                            std::move(program), family, definition);
	if (reusable) {
		reusable_parameters[bucket].push_back(parameters);
	}
	return parameters;
}

const NativeCandidateParameters &
RecipeCatalog::ValidateParameters(const shared_ptr<const NativeCandidateParameters> &parameters,
                                  ImplementationId implementation) const {
	if (!implementation.IsValid() || !parameters || parameters->id != implementation) {
		throw InternalException("Missing or mismatched native implementation parameters");
	}
	const auto version = query.GetVersion();
	query.statistics.GetVersion();
	if (parameters->provider_version != version || parameters->memo_version != query.memo.GetVersion() ||
	    parameters->memo_revision != query.memo.GetRevision()) {
		throw InternalException("Stale native implementation parameters");
	}
	return *parameters;
}

const NativeCandidateParameters &RecipeCatalog::Parameters(const CostContext &selected) const {
	const auto &parameters = ValidateParameters(NativeParameters(selected.parameters), selected.implementation);
	if (selected.key->implementations != parameters.provider_version || selected.expression != parameters.expression) {
		throw InternalException("Native selection belongs to different implementation parameters");
	}
	return parameters;
}

} // namespace cbo
} // namespace duckdb
