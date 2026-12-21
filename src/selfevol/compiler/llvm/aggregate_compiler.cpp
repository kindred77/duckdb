#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "duckdb/selfevol/runtime/nullable_input.hpp"
#include "jit_artifact.hpp"
#include "aggregate_emitter.hpp"
#include "duckdb/common/clustered_aggregate.hpp"

namespace duckdb {
namespace selfevol {
namespace {
using namespace llvm_backend;
using AggregateEntry = uint32_t (*)(const int64_t *, const validity_t *, uint32_t, int64_t *, const sel_t *,
                                    uint64_t *);

static std::optional<BigIntInput> BorrowRankKeys(const Vector &input, array_ptr<int64_t> scratch) {
	if (input.GetVectorType() != VectorType::SEQUENCE_VECTOR) {
		return BigIntInput::TryBorrowProjection(input, input.size());
	}
	if (!ExpandSequence(input, scratch)) {
		return std::nullopt;
	}
	return BigIntInput {scratch.data(), nullptr};
}
static const sel_t *Identity() {
	static constexpr auto identity = [] {
		std::array<sel_t, STANDARD_VECTOR_SIZE> map {};
		for (sel_t j = 0; j < map.size(); j++) {
			map[j] = j;
		}
		return map;
	}();
	return identity.data();
}

class RankedKeys final : public BigIntAggregateKernel, private JitOwner {
public:
	explicit RankedKeys(shared_ptr<JitPageBudget> budget)
	    : BigIntAggregateKernel(BigIntReduction::TOP_KEYS), JitOwner(std::move(budget)) {
		CompileKernel<AggregateEmitter>(*this, operation);
		before_pair = reinterpret_cast<PairBoundaryEntry>(Lookup("rank_before_pair"));
		encoded = reinterpret_cast<EncodedEntry>(Lookup("rank_encoded"));
		entry = reinterpret_cast<RankEntry>(Lookup("top_keys"));
		ii = reinterpret_cast<PackEntry>(Lookup("rank_ii"));
		it = reinterpret_cast<PackEntry>(Lookup("rank_it"));
		ti = reinterpret_cast<PackEntry>(Lookup("rank_ti"));
		number = reinterpret_cast<WindowEntry>(Lookup("row_number"));
		tile = reinterpret_cast<WindowEntry>(Lookup("tile_number"));
		lag = reinterpret_cast<WindowEntry>(Lookup("lag_index"));
	}
	std::optional<int64_t> Partial(const Vector &, optional_ptr<idx_t>) const override {
		return std::nullopt;
	}
	std::optional<idx_t> Compact(const Vector &input, array_ptr<int64_t> out, bool descending,
	                             int64_t cutoff) const override {
		int64_t scratch[STANDARD_VECTOR_SIZE];
		auto view = BorrowRankKeys(input, {scratch, STANDARD_VECTOR_SIZE});
		if (!view || view->validity || !input.size() || input.size() > STANDARD_VECTOR_SIZE ||
		    out.size() < input.size()) {
			return std::nullopt;
		}
		auto kept =
		    entry(view->data, view->indices, NumericCast<uint32_t>(input.size()), out.data(), 0, descending, cutoff);
		if (kept > input.size()) {
			throw InternalException("Invalid compacted key count");
		}
		return kept;
	}
	std::optional<idx_t> BeforePair(const Vector &a, const Vector &b, int64_t x, int64_t y, bool desc_x, bool desc_y,
	                                bool null_first, bool cutoff_null, SelectionVector &out) const override {
		auto n = a.size();
		if (!n || n > STANDARD_VECTOR_SIZE || b.size() != n || !out.data() || out.Capacity() < n) {
			return std::nullopt;
		}
		auto first = BigIntInput::TryBorrowProjection(a, n), second = BigIntInput::TryBorrowProjection(b, n);
		if (!first || !second || second->validity) {
			return std::nullopt;
		}
		auto identity = Identity();
		std::array<validity_t, (STANDARD_VECTOR_SIZE + 63) / 64> all;
		if (!first->validity) {
			if (first->indices && a.GetVectorType() == VectorType::DICTIONARY_VECTOR &&
			    DictionaryVector::Child(a).size() > STANDARD_VECTOR_SIZE) {
				return std::nullopt;
			}
			all.fill(UINT64_MAX);
		}
		auto count = before_pair(first->data, second->data, first->indices ? first->indices : identity,
		                         second->indices ? second->indices : identity, x, y, desc_x ? -1 : 0, desc_y ? -1 : 0,
		                         out.data(), NumericCast<uint32_t>(n), first->validity ? first->validity : all.data(),
		                         null_first, cutoff_null);
		if (count > n) {
			throw InternalException("Rank boundary cardinality exceeds input");
		}
		return count;
	}
	idx_t RankEncoded(array_ptr<const string_t> input, array_ptr<const string_t> prior,
	                  array_ptr<sel_t> order) const override {
		if (input.empty() || input.size() > STANDARD_VECTOR_SIZE || order.empty() || order.size() > MAX_ENCODED_KEYS ||
		    prior.size() > order.size()) {
			throw InternalException("Invalid encoded rank batch");
		}
		const_data_ptr_t bases[STANDARD_VECTOR_SIZE + MAX_ENCODED_KEYS];
		uint32_t lengths[STANDARD_VECTOR_SIZE + MAX_ENCODED_KEYS];
		sel_t ids[MAX_ENCODED_KEYS + 1];
		auto total = prior.size() + input.size();
		auto key = [&](idx_t j) -> const string_t & {
			return j < prior.size() ? prior[j] : input[j - prior.size()];
		};
		for (idx_t j = 0; j < total; j++) {
			bases[j] = const_data_ptr_cast(key(j).GetData());
			lengths[j] = key(j).GetSize();
			if (j < prior.size()) {
				ids[j] = NumericCast<sel_t>(j);
			}
		}
		auto n = encoded(bases, lengths, NumericCast<uint32_t>(prior.size()), NumericCast<uint32_t>(total),
		                 NumericCast<uint32_t>(order.size()), ids);
		if (n != MinValue<idx_t>(total, order.size())) {
			throw InternalException("Incorrect encoded rank count");
		}
		for (idx_t j = 0; j < n; j++) {
			if (ids[j] >= total ||
			    (j && (key(ids[j]) < key(ids[j - 1]) || (key(ids[j]) == key(ids[j - 1]) && ids[j] <= ids[j - 1])))) {
				throw InternalException("Invalid encoded rank order");
			}
			order[j] = ids[j];
		}
		return n;
	}
	bool Rank(const Vector &input, array_ptr<int64_t> keys, bool descending) const override {
		int64_t scratch[STANDARD_VECTOR_SIZE];
		auto view = BorrowRankKeys(input, {scratch, STANDARD_VECTOR_SIZE});
		if (!view || view->validity || keys.empty() || keys.size() > MAX_TOP_KEYS) {
			return false;
		}
		auto n = NumericCast<uint32_t>(input.size());
		if (entry(view->data, view->indices, n, keys.data(), NumericCast<uint32_t>(keys.size()), descending, 0) != n) {
			throw InternalException("Invalid ranked key result");
		}
		return true;
	}

	bool Window(ExpressionType type, idx_t first, array_ptr<const idx_t> starts, array_ptr<const idx_t> ends,
	            idx_t argument, array_ptr<int64_t> out) const override {
		auto n = out.size();
		if (!n || n > STANDARD_VECTOR_SIZE || starts.size() != n || first > idx_t(INT64_MAX) - n) {
			return false;
		}
		auto fn = type == ExpressionType::WINDOW_ROW_NUMBER ? number
		          : type == ExpressionType::WINDOW_NTILE    ? tile
		          : type == ExpressionType::WINDOW_LAG      ? lag
		                                                    : nullptr;
		if (!fn || (fn == tile && (!argument || ends.size() != n))) {
			return false;
		}
		// Reduce invalid bounds across the batch before entering the generated kernel.
		idx_t invalid = 0;
		for (idx_t j = 0; j < n; j++) {
			invalid |= idx_t(starts[j] > first + j);
		}
		if (fn == tile) {
			for (idx_t j = 0; j < n; j++) {
				invalid |= idx_t(ends[j] <= first + j || ends[j] > idx_t(INT64_MAX));
			}
		}
		if (invalid) {
			return false;
		}
		fn(first, starts.data(), ends.empty() ? nullptr : ends.data(), argument, out.data(), NumericCast<uint32_t>(n));
		return true;
	}
	bool Pack(const Vector &left, const Vector &right, uint64_t mask, array_ptr<uint64_t> output) const override {
		auto n = left.size();
		if (!n || n > STANDARD_VECTOR_SIZE || n != right.size() || n > output.size()) {
			return false;
		}
		if (left.GetType() == LogicalType::TINYINT) {
			return PackTyped<int8_t, int32_t>(ti, left, right, mask, output);
		}
		if (right.GetType() == LogicalType::TINYINT) {
			return PackTyped<int32_t, int8_t>(it, left, right, mask, output);
		}
		return PackTyped<int32_t, int32_t>(ii, left, right, mask, output);
	}

private:
	using WindowEntry = void (*)(idx_t, const idx_t *, const idx_t *, idx_t, int64_t *, uint32_t);
	WindowEntry number, tile, lag;
	using PackEntry = void (*)(const void *, const void *, uint64_t, uint64_t *, uint32_t);
	PackEntry ii, it, ti;
	template <class T>
	static const T *ReadLane(const Vector &input, std::array<T, STANDARD_VECTOR_SIZE> &scratch) {
		if (input.GetType() != (sizeof(T) == 1 ? LogicalType::TINYINT : LogicalType::INTEGER)) {
			return nullptr;
		}
		if (input.GetVectorType() == VectorType::FLAT_VECTOR) {
			return FlatVector::Validity(input).CheckAllValid(input.size()) ? FlatVector::GetData<T>(input) : nullptr;
		}
		for (auto value : input.Values<T>()) {
			if (!value.IsValid()) {
				return nullptr;
			}
			scratch[value.GetIndex()] = value.GetValue();
		}
		return scratch.data();
	}
	template <class L, class R>
	static bool PackTyped(PackEntry pack, const Vector &left, const Vector &right, uint64_t mask,
	                      array_ptr<uint64_t> output) {
		std::array<L, STANDARD_VECTOR_SIZE> a;
		std::array<R, STANDARD_VECTOR_SIZE> b;
		auto x = ReadLane(left, a);
		auto y = ReadLane(right, b);
		if (!x || !y) {
			return false;
		}
		pack(x, y, mask, output.data(), NumericCast<uint32_t>(left.size()));
		return true;
	}
	using RankEntry = uint32_t (*)(const int64_t *, const sel_t *, uint32_t, int64_t *, uint32_t, uint32_t, int64_t);
	using EncodedEntry = uint32_t (*)(const_data_ptr_t *, uint32_t *, uint32_t, uint32_t, uint32_t, sel_t *);
	using PairBoundaryEntry = uint32_t (*)(const int64_t *, const int64_t *, const sel_t *, const sel_t *, int64_t,
	                                       int64_t, int64_t, int64_t, sel_t *, uint32_t, const validity_t *, uint32_t,
	                                       uint32_t);
	PairBoundaryEntry before_pair;
	EncodedEntry encoded;
	RankEntry entry;
};

class HostCountStar final : public BigIntAggregateKernel {
public:
	HostCountStar() : BigIntAggregateKernel(BigIntReduction::HOST_COUNT_STAR) {
	}
	std::optional<int64_t> Partial(const Vector &, optional_ptr<idx_t>) const override {
		return std::nullopt;
	}
};
class CountStarKernel final : public BigIntAggregateKernel, private JitOwner {
public:
	explicit CountStarKernel(shared_ptr<JitPageBudget> budget)
	    : BigIntAggregateKernel(BigIntReduction::COUNT_STAR), JitOwner(std::move(budget)) {
		CompileKernel<AggregateEmitter>(*this, operation);
		entry = reinterpret_cast<AggregateEntry>(Lookup("aggregate_batch"));
	}
	void AddRows(data_ptr_t state, idx_t rows) const override {
		entry(nullptr, nullptr, NumericCast<uint32_t>(rows), reinterpret_cast<int64_t *>(state), nullptr, nullptr);
	}
	std::optional<int64_t> Partial(const Vector &, optional_ptr<idx_t>) const override {
		return std::nullopt;
	}

private:
	AggregateEntry entry;
};
class AggregateKernel final : public BigIntAggregateKernel, private JitOwner {
public:
	explicit AggregateKernel(BigIntReduction op, shared_ptr<JitPageBudget> budget)
	    : BigIntAggregateKernel(op), JitOwner(std::move(budget)) {
		CompileKernel<AggregateEmitter>(*this, op);
		entry = reinterpret_cast<AggregateEntry>(Lookup("aggregate_batch"));
		if (op == BigIntReduction::SUM) {
			pair = reinterpret_cast<PairEntry>(Lookup("pair_sums"));
		}
		if (op == BigIntReduction::SUM || op == BigIntReduction::COUNT) {
			probe = reinterpret_cast<ProbeEntry>(Lookup("group_probe"));
			group = reinterpret_cast<GroupEntry>(Lookup("group_batch"));
		}
	}
	std::optional<int64_t> Partial(const Vector &input, optional_ptr<idx_t> valid) const override {
		auto n = input.size();
		auto view = input.GetVectorType() == VectorType::DICTIONARY_VECTOR
		                ? BigIntInput::TryBorrowIndexed(input, n, true)
		                : BigIntInput::TryBorrowProjection(input, n);
		if (!view || n > STANDARD_VECTOR_SIZE) {
			return std::nullopt;
		}
		if (operation == BigIntReduction::COUNT && !view->validity) {
			return NumericCast<int64_t>(n);
		}
		if (operation == BigIntReduction::COUNT && input.GetVectorType() == VectorType::FLAT_VECTOR) {
			return NumericCast<int64_t>(FlatVector::Validity(input).CountValid(n));
		}
		if (operation == BigIntReduction::SUM && view->validity && n >= 128 && n % 8 == 0 &&
		    input.GetVectorType() == VectorType::DICTIONARY_VECTOR) {
			auto summary = Summarize(input, *view);
			if (summary) {
				if (valid) {
					*valid = summary->count;
				}
				return summary->sum;
			}
		}
		int64_t result;
		auto rows = entry(view->data, view->validity, NumericCast<uint32_t>(n), &result, view->indices, nullptr);
		if (!rows || rows > n) {
			return std::nullopt;
		}
		if (valid && operation != BigIntReduction::COUNT) {
			*valid = rows;
		}
		return result;
	}

	std::optional<uint64_t> Present(array_ptr<const sel_t> indices) const override {
		if ((operation != BigIntReduction::MIN && operation != BigIntReduction::MAX) || indices.size() < 8 ||
		    indices.size() > STANDARD_VECTOR_SIZE) {
			return std::nullopt;
		}
		sel_t maximum = 0;
		for (auto index : indices) {
			maximum = MaxValue(maximum, index);
		}
		if (maximum >= 64) {
			return std::nullopt;
		}
		auto n = NumericCast<uint32_t>(indices.size() & ~idx_t(7));
		uint64_t mask = 0;
		if (entry(nullptr, nullptr, n, nullptr, indices.data(), &mask) != n) {
			return std::nullopt;
		}
		for (idx_t j = n; j < indices.size(); j++) {
			mask |= uint64_t(1) << indices[j];
		}
		return mask;
	}

	idx_t ProbeGroups(array_ptr<const uint64_t> keys, array_ptr<sel_t> reps, array_ptr<sel_t> ids) const override {
		if (!probe || keys.empty() || keys.size() > STANDARD_VECTOR_SIZE || reps.size() < keys.size() ||
		    ids.size() < keys.size()) {
			return 0;
		}
		uint32_t table[2 * STANDARD_VECTOR_SIZE] = {};
		return probe(keys.data(), table, reps.data(), ids.data(), NumericCast<uint32_t>(keys.size()));
	}
	bool Group(const Vector &input, const sel_t *dict, const uint64_t *ht, GroupScratch &scratch) const override {
		auto view = BigIntInput::TryBorrowProjection(input, input.size());
		if (!group || !view || !input.size() || input.size() > STANDARD_VECTOR_SIZE || (!dict == !ht) ||
		    scratch.slots.empty()) {
			return false;
		}
		const bool dense = dict && !view->validity && scratch.slots.size() <= 64;
		scratch.used = group(view->data, view->validity, view->indices ? view->indices : Identity(), dict, ht,
		                     scratch.slots.data(), dense ? nullptr : scratch.active.data(),
		                     NumericCast<uint32_t>(input.size()), NumericCast<uint32_t>(scratch.slots.size()));
		if (dense && scratch.used) {
			scratch.used = 0;
			for (idx_t i = 0; i < scratch.slots.size(); i++) {
				if (scratch.slots[i]) {
					scratch.active[scratch.used++] = NumericCast<uint32_t>(i);
				}
			}
		}
		if (!scratch.used || scratch.used > input.size()) {
			std::fill(scratch.slots.begin(), scratch.slots.end(), 0);
			return false;
		}
		return true;
	}
	bool Pair(const Vector &left, const Vector &right, int64_t &x, int64_t &y) const override {
		auto n = left.size();
		if (!pair || !n || n > STANDARD_VECTOR_SIZE || n != right.size()) {
			return false;
		}
		auto a = BigIntInput::TryBorrowIndexed(left, n, true);
		auto b = BigIntInput::TryBorrowIndexed(right, n, true);
		if (!a || !b || a->validity || b->validity) {
			return false;
		}
		auto first = a->indices, second = b->indices;
		if (first && !second) {
			second = Identity();
		}
		if (second && !first) {
			first = Identity();
		}
		int64_t result[2];
		if (!pair(a->data, b->data, first, second, NumericCast<uint32_t>(n), result)) {
			return false;
		}
		x = result[0];
		y = result[1];
		return true;
	}
	bool PartialRuns(const Vector &input, const ClusteredAggr &clustered, array_ptr<int64_t> sums) const override {
		auto view = BigIntInput::TryBorrowProjection(input, input.size());
		if ((operation != BigIntReduction::SUM && operation != BigIntReduction::COUNT) || !view ||
		    input.size() > STANDARD_VECTOR_SIZE || clustered.runs().size() != sums.size()) {
			return false;
		}
		sel_t ids[STANDARD_VECTOR_SIZE];
		idx_t group = 0, total = 0;
		for (auto &run : clustered.runs()) {
			if (!run.count || run.count > input.size() - total) {
				return false;
			}
			total += run.count;
			auto positions = run.sel;
			if (view->indices) {
				for (idx_t j = 0; j < run.count; j++) {
					ids[j] = view->indices[run.sel ? run.sel[j] : j];
				}
				positions = ids;
			}
			auto valid =
			    entry(view->data, view->validity, NumericCast<uint32_t>(run.count), &sums[group++], positions, nullptr);
			if (!valid || valid > run.count) {
				return false;
			}
		}
		return total == input.size();
	}

	std::optional<DictionarySummary> Summarize(const Vector &input) const override {
		if (operation != BigIntReduction::SUM || input.GetVectorType() != VectorType::DICTIONARY_VECTOR ||
		    input.size() > STANDARD_VECTOR_SIZE || input.size() % 8 != 0) {
			return std::nullopt;
		}
		auto view = BigIntInput::TryBorrowIndexed(input, input.size());
		if (!view) {
			return std::nullopt;
		}
		return Summarize(input, *view);
	}

private:
	std::optional<DictionarySummary> Summarize(const Vector &input, const BigIntInput &view) const {
		auto &child = DictionaryVector::Child(input);
		if (child.size() > 64) {
			return std::nullopt;
		}
		// One high word per valid entry. The signed sum stays below half a word.
		constexpr int64_t unit = int64_t(1) << 32;
		constexpr int64_t limit = INT32_MAX / STANDARD_VECTOR_SIZE;
		std::array<int64_t, 64> encoded;
		for (auto item : child.Values<int64_t>()) {
			auto v = item.IsValid() ? item.GetValue() : 0;
			if (v < -limit || v > limit) {
				return std::nullopt;
			}
			encoded[item.GetIndex()] = item.IsValid() ? unit + v : 0;
		}
		int64_t result = 0;
		uint64_t seen = 0;
		auto n = NumericCast<uint32_t>(input.size());
		if (entry(encoded.data(), nullptr, n, &result, view.indices, &seen) != n) {
			return std::nullopt;
		}
		DictionarySummary summary;
		summary.count = NumericCast<idx_t>((result + unit / 2) / unit);
		if (!summary.count || summary.count > n) {
			return std::nullopt;
		}
		summary.sum = result - int64_t(summary.count) * unit;
		for (idx_t i = 0; i < child.size(); i++) {
			if ((seen & (uint64_t(1) << i)) && encoded[i]) {
				summary.minimum = MinValue(summary.minimum, encoded[i] - unit);
				summary.maximum = MaxValue(summary.maximum, encoded[i] - unit);
			}
		}
		return summary;
	}
	using GroupEntry = uint32_t (*)(const int64_t *, const validity_t *, const sel_t *, const sel_t *, const uint64_t *,
	                                uint64_t *, uint32_t *, uint32_t, uint32_t);
	using PairEntry = uint32_t (*)(const int64_t *, const int64_t *, const sel_t *, const sel_t *, uint32_t, int64_t *);
	PairEntry pair = nullptr;
	using ProbeEntry = uint32_t (*)(const uint64_t *, uint32_t *, sel_t *, sel_t *, uint32_t);
	ProbeEntry probe = nullptr;
	GroupEntry group = nullptr;
	AggregateEntry entry;
};
} // namespace

shared_ptr<BigIntAggregateKernel> CompileBigIntAggregate(BigIntReduction operation, shared_ptr<JitPageBudget> budget) {
#ifdef SELFEVOL_JITLINK_BUDGET
	if (!budget) {
		budget = make_shared_ptr<JitPageBudget>(1 << 20);
	}
#endif
	if (operation == BigIntReduction::TOP_KEYS) {
		return make_shared_ptr<RankedKeys>(std::move(budget));
	}
	if (operation == BigIntReduction::COUNT_STAR) {
		return make_shared_ptr<CountStarKernel>(std::move(budget));
	}
	if (operation == BigIntReduction::HOST_COUNT_STAR) {
		return make_shared_ptr<HostCountStar>();
	}
	return make_shared_ptr<AggregateKernel>(operation, std::move(budget));
}
} // namespace selfevol
} // namespace duckdb
