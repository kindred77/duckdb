#include "duckdb/selfevol/program/filter_program.hpp"
#include "duckdb/function/scalar/string_common.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"

namespace duckdb {
namespace selfevol {

bool FilterBinding::SearchText(const Vector &input, idx_t key, vector<int8_t> &matches) const {
	if (input.GetType() != LogicalType::VARCHAR || input.size() > STANDARD_VECTOR_SIZE || key >= scan_keys.size() ||
	    scan_keys[key].type() != LogicalType::VARCHAR || scan_keys[key].IsNull()) {
		return false;
	}
	auto &str = StringValue::Get(scan_keys[key]);

	bool contains = false;
	auto &nodes = Graph().GetRegion().nodes;
	for (auto &node : nodes) {
		if (node.kind == SuboperatorType::TEXT_CONTAINS && nodes[node.inputs[1].index].slot == key) {
			contains = true;
			break;
		}
	}
	return MatchText(input, str, contains, matches);
}
bool FilterBinding::MatchText(const Vector &input, const string &str, bool contains, vector<int8_t> &matches) {
	if (input.GetType() != LogicalType::VARCHAR || !input.GetBufferRef() || input.size() > STANDARD_VECTOR_SIZE) {
		return false;
	}
	string_t needle(str);
	matches.resize(input.size());
	auto search = [&](const Vector &source, vector<int8_t> &out) {
		for (auto entry : source.Values<string_t>()) {
			auto &result = out[entry.GetIndex()];
			if (!entry.IsValid()) {
				result = -2;
				continue;
			}
			auto &value = entry.GetValue();
			if (contains) {
				result = FindStrInStr(value, needle) != DConstants::INVALID_INDEX;
			} else {
				result = value == needle ? 0 : value < needle ? -1 : 1;
			}
		}
	};
	if (input.GetVectorType() == VectorType::DICTIONARY_VECTOR) {
		auto &dict = DictionaryVector::Child(input);
		if (dict.size() && dict.size() <= 256 && dict.size() * 2 < input.size() &&
		    dict.GetVectorType() == VectorType::FLAT_VECTOR) {
			auto &sel = DictionaryVector::SelVector(input);
			if (!sel.data() || sel.Capacity() < input.size()) {
				return false;
			}
			vector<int8_t> unique(dict.size());
			search(dict, unique);
			for (idx_t i = 0; i < input.size(); i++) {
				auto id = sel.get_index(i);
				if (id >= dict.size()) {
					return false;
				}
				matches[i] = unique[id];
			}
			return true;
		}
	}
	search(input, matches);
	return true;
}

} // namespace selfevol
} // namespace duckdb
