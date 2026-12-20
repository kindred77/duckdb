#include "duckdb/selfevol/runtime/scan_decode.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/storage/object_cache.hpp"
#include <cstring>
#include <chrono>

namespace duckdb {
namespace selfevol {
namespace {
constexpr const char *DECODE_KEY = "selfevol.scan_decode.v1";
const char DECODE_TAG = 0;
} // namespace

unique_ptr<ByteEquality> ByteEquality::Builtin() {
	class BuiltinEquality final : public ByteEquality {
	public:
		bool Equal(array_ptr<const uint8_t> lhs, array_ptr<const uint8_t> rhs) const override {
			return lhs.size() >= 64 && lhs.size() <= ScanDecode::MAX_BYTES && lhs.size() == rhs.size() && lhs.data() &&
			       rhs.data() && std::memcmp(lhs.data(), rhs.data(), lhs.size()) == 0;
		}
	};
	return make_uniq<BuiltinEquality>();
}

void ScanDecode::ObservePages(bool extended) {
	if (data_pages || code || !entries.empty() || !reservation.Reserve(sizeof(ScanDecode))) {
		throw InvalidInputException("Unable to reserve page decoder");
	}
	extended_pages = extended;
	data_pages = true;
}

// The caller has already checked the uncompressed length. On refusal the baseline rewrites the entire buffer.
bool ScanDecode::TrySnappy(array_ptr<const uint8_t> src, array_ptr<uint8_t> dst) {
	if (!published) {
		++misses;
		return false;
	}
	idx_t work = 0;
	if (!Decode(src, dst, work)) {
		return false;
	}
	++hits;
	matched_bytes += work;
	return true;
}

shared_ptr<ScanDecode> ScanDecode::Start(ClientContext &context, shared_ptr<JitPageBudget> budget, Stream kind) {
	if (kind != Stream::FIXED_WORD && kind != Stream::VARIABLE_WORD) {
		throw InvalidInputException("Unknown page stream");
	}
	auto state = make_shared_ptr<ScanDecode>(context, std::move(budget), nullptr);
	state->ObservePages(true);
	state->stream = kind;
	Enable(context, state);
	return state;
}

void ScanDecode::Transfer(ClientContext &destination) {
	lock_guard<mutex> lock(guard);
	auto source = owner.lock();
	if (!source || !active || source->db != destination.db || Get(*source) || Get(destination)) {
		throw InvalidInputException("Page transfer requires a detached version and the same database");
	}
	owner = destination.shared_from_this();
}

void ScanDecode::QueryBegin(ClientContext &) {
	if (!Adaptive()) {
		return;
	}
	attempts = 0;
	previous = hits.load();
	invalid = false;
	rounds = 0;
	wins = 0;
	native_ns = 0;
	candidate_ns = 0;
}
void ScanDecode::QueryEnd(ClientContext &, optional_ptr<ErrorData> error) {
	if (!Adaptive()) {
		return;
	}
	if (active) {
		idle = hits == previous ? idle + 1 : 0;
		if (error || invalid || idle >= 2 || (rounds >= 4 && candidate_ns >= native_ns)) {
			active = false;
			++retired;
			idle = 0;
		}
	} else if (!error && !invalid && rounds >= 4 && wins * 4 >= rounds * 3 && candidate_ns * 10 < native_ns * 9) {
		active = true;
		++version;
	}
}

bool ScanDecode::AdaptivePage(array_ptr<const uint8_t> src, array_ptr<uint8_t> dst, NativeDecode native) {
	if (!Adaptive() || !native || src.size() <= 512 || dst.size() < 65536 || dst.size() > MAX_BYTES ||
	    dst.size() < src.size() + src.size() / 2 || invalid) {
		return false;
	}
	const auto attempt = attempts++;
	// Recheck occasional live pages against native to detect a change in distribution.
	if (active && (attempt % 128) != 0) {
		idx_t work = 0;
		if (!Decode(src, dst, work)) {
			return false;
		}
		++hits;
		matched_bytes += work;
		return true;
	}
	if (!active && attempt >= 64) {
		return false;
	}
	lock_guard<mutex> lock(guard);
	if (rounds >= 8 || !reservation.Reserve(dst.size())) {
		return false;
	}
	struct Release {
		JitPageReservation &reservation;
		idx_t bytes;
		~Release() {
			reservation.Release(bytes);
		}
	} release {reservation, dst.size()};
	vector<uint8_t> scratch(dst.size());
	using Clock = std::chrono::steady_clock;
	idx_t work = 0;
	auto begin = Clock::now();
	if (!Decode(src, {scratch.data(), dst.size()}, work)) {
		return false;
	}
	auto mid = Clock::now();
	if (!native(src, dst)) {
		invalid = true;
		return false;
	}
	auto end = Clock::now();
	if (memcmp(scratch.data(), dst.data(), dst.size()) != 0) {
		invalid = true;
		return true;
	}
	auto a = std::chrono::duration_cast<std::chrono::nanoseconds>(mid - begin).count();
	auto b = std::chrono::duration_cast<std::chrono::nanoseconds>(end - mid).count();
	native_ns += b;
	candidate_ns += a;
	wins += a < b;
	++samples;
	++rounds;
	return true;
}

bool ScanDecode::Decode(array_ptr<const uint8_t> src, array_ptr<uint8_t> dst, idx_t &work) {
	const uint16_t endian = 1;
	if (*const_data_ptr_cast(&endian) != 1 || src.size() < 64 || src.size() > MAX_BYTES || dst.size() > MAX_BYTES ||
	    (!extended_pages && dst.size() < src.size() + src.size() / 2)) {
		return false;
	}
	idx_t in = 0, out = 0, decoded = 0;
	uint64_t size = 0;
	while (in < 5) {
		auto byte = src[in++];
		size |= uint64_t(byte & 127) << (7 * (in - 1));
		if (byte < 128) {
			break;
		}
	}
	if (src[in - 1] >= 128 || size != dst.size()) {
		return false;
	}
	auto input = src.data();
	auto output = dst.data();
	// Incompressible blocks are often stored as a sequence of long literals.
	if (dst.size() < src.size() + src.size() / 2) {
		if (src.size() <= dst.size() || dst.size() < 256) {
			return false;
		}
		while (in < src.size()) {
			auto tag = input[in++];
			if ((tag & 3) != 0) {
				return false;
			}
			idx_t len = (tag >> 2) + 1;
			if (len > 60) {
				auto width = len - 60;
				if (width > 2 || width > src.size() - in) {
					return false;
				}
				len = 1 + (width == 1 ? idx_t(input[in]) : idx_t(Load<uint16_t>(input + in)));
				in += width;
			}
			if (len > dst.size() - out || len > src.size() - in) {
				return false;
			}
			memcpy(output + out, input + in, len);
			in += len;
			out += len;
		}
		if (out != dst.size()) {
			return false;
		}
		work = out;
		return true;
	}
	// Select the word decoder only on streams with repeated literal/copy tags.
	bool words = extended_pages;
	if (words && src.size() > 512) {
		idx_t fixed = 0, variable = 0;
		for (idx_t pos = in; pos < 256; pos++) {
			auto tag = Load<uint32_t>(input + pos);
			fixed += (tag & 0xffff00ffU) == 0x080d0000U;
			variable += (tag & 0x001f00ffU) == 0x000d0000U || (tag & 0x00ff00ffU) == 0x001a0000U ||
			            (tag & 0x1f0000ffU) == 0x09000004U;
		}
		if (variable < 8) {
			return false;
		}
		words = fixed * 4 < variable * 3;
		if (Adaptive() && words != (stream == Stream::VARIABLE_WORD)) {
			return false;
		}
	}
	while (in < src.size()) {
		// Four one-byte literals interleaved with seven-byte copies at distance eight.
		if (!words && out >= 8 && src.size() - in >= 16 && dst.size() - out >= 32) {
			auto a = Load<uint64_t>(input + in);
			auto b = Load<uint64_t>(input + in + 8);
			constexpr uint64_t mask = 0xffff00ffffff00ffULL;
			constexpr uint64_t tags = 0x080d0000080d0000ULL;
			if ((a & mask) == tags && (b & mask) == tags) {
				auto tail = Load<uint64_t>(output + out - 8) & ~uint64_t(255);
				Store<uint64_t>(tail | ((a >> 8) & 255), output + out);
				Store<uint64_t>(tail | ((a >> 40) & 255), output + out + 8);
				Store<uint64_t>(tail | ((b >> 8) & 255), output + out + 16);
				Store<uint64_t>(tail | ((b >> 40) & 255), output + out + 24);
				in += 16;
				out += 32;
				decoded += 32;
				continue;
			}
		}
		// One literal and its back-reference form a complete word. Read only preceding words.
		if (words && out >= 8) {
			auto begin = out;
			while (dst.size() - out >= 8 && src.size() - in >= 5) {
				auto word = Load<uint32_t>(input + in);
				idx_t distance;
				if ((word & 255U) == 0) {
					auto tag = (word >> 16) & 255;
					if ((tag & 31) != 13 && tag != 26) {
						break;
					}
					auto near = (word >> 24) | ((word >> 13) & 0x700U);
					auto far = Load<uint16_t>(input + in + 3);
					distance = tag == 26 ? far : near;
					if (distance < 8 || distance > out) {
						break;
					}
					auto prev = Load<uint64_t>(output + out - distance);
					Store<uint64_t>((prev & ~uint64_t(255)) | ((word >> 8) & 255), output + out);
					in += 4 + (tag == 26);
				} else if ((word & 255U) == 30) {
					distance = (word >> 8) & 65535;
					if (distance < 8 || distance > out) {
						break;
					}
					memcpy(output + out, output + out - distance, 8);
					in += 3;
				} else if ((word & 0x1f0000ffU) == 0x09000004U) {
					distance = input[in + 4] | ((word >> 21) & 0x700U);
					if (distance < 8 || distance > out) {
						break;
					}
					auto prev = Load<uint64_t>(output + out - distance);
					Store<uint64_t>((prev & ~uint64_t(65535)) | ((word >> 8) & 65535), output + out);
					in += 5;
				} else {
					break;
				}
				out += 8;
			}
			decoded += out - begin;
			if (in == src.size()) {
				break;
			}
		}
		if (in > 512 && !decoded) {
			return false;
		}
		auto tag = input[in++];
		idx_t len = (tag >> 2) + 1;
		switch (tag & 3) {
		case 0:
			if (len > 60 || len > src.size() - in || len > dst.size() - out) {
				return false;
			}
			memcpy(output + out, input + in, len);
			in += len;
			break;
		case 1:
		case 2: {
			idx_t distance;
			if ((tag & 3) == 1) {
				if (in == src.size()) {
					return false;
				}
				len = 4 + ((tag >> 2) & 7);
				distance = ((tag & 224) << 3) + input[in++];
			} else {
				if (src.size() - in < 2) {
					return false;
				}
				distance = input[in] + (input[in + 1] << 8);
				in += 2;
			}
			if (!distance || distance > out || len > dst.size() - out) {
				return false;
			}
			// Copy fixed-width spans only when the whole source precedes the destination.
			if (words && distance >= len && len >= 4 && len <= 32) {
				auto copy = [&](idx_t width) {
					memcpy(output + out, output + out - distance, width);
					memcpy(output + out + len - width, output + out - distance + len - width, width);
				};
				if (len >= 16) {
					copy(16);
				} else if (len >= 8) {
					copy(8);
				} else {
					copy(4);
				}
				decoded += len;
			} else {
				for (idx_t j = 0; j < len; j++) {
					output[out + j] = output[out + j - distance];
				}
			}
			break;
		}
		default:
			return false;
		}
		out += len;
	}
	if (out != dst.size() || !decoded) {
		return false;
	}
	work = decoded;
	return true;
}

struct ScanDecode::Entry {
	string path;
	idx_t size;
	vector<uint8_t> bytes;
	shared_ptr<ObjectCacheEntry> metadata;
};
ScanDecode::ScanDecode(ClientContext &context, shared_ptr<JitPageBudget> budget, unique_ptr<ByteEquality> kernel)
    : owner(context.shared_from_this()), reservation(std::move(budget)), code(std::move(kernel)) {
	if (!reservation.budget) {
		throw InvalidInputException("Missing decode budget");
	}
}
void ScanDecode::Install(unique_ptr<ByteEquality> kernel) {
	lock_guard<mutex> lock(guard);
	if (!kernel || code || entries.empty()) {
		throw InvalidInputException("Missing scan observation or occupied version");
	}
	code = std::move(kernel);
}
ScanDecode::~ScanDecode() {
	entries.clear();
	reservation.Release(reservation.held.load());
}
const void *ScanDecode::GetStateTag() const {
	return &DECODE_TAG;
}
void ScanDecode::Enable(ClientContext &context, shared_ptr<ScanDecode> state) {
	if (!state || state->owner.lock().get() != &context ||
	    context.GetContext().GetRegisteredState().GetOrInsert(DECODE_KEY, state) != state) {
		throw InvalidInputException("Invalid scan decode owner or occupied slot");
	}
}
void ScanDecode::Disable(ClientContext &context) {
	context.GetContext().GetRegisteredState().RemoveIf(
	    DECODE_KEY, [](ClientContextState &state) { return state.GetStateTag() == &DECODE_TAG; });
}
shared_ptr<ScanDecode> ScanDecode::Get(ClientContext &context) {
	auto state = context.GetContext().GetRegisteredState().Get<ClientContextState>(DECODE_KEY);
	if (!state || state->GetStateTag() != &DECODE_TAG) {
		return nullptr;
	}
	return shared_ptr_cast<ClientContextState, ScanDecode>(state);
}
shared_ptr<ObjectCacheEntry> ScanDecode::Lookup(const string &path, idx_t size, array_ptr<const uint8_t> bytes) {
	lock_guard<mutex> lock(guard);
	for (auto &entry : entries) {
		if (code && entry->size == size && entry->path == path &&
		    code->Equal(bytes, {entry->bytes.data(), entry->bytes.size()})) {
			hits++;
			matched_bytes += bytes.size();
			return entry->metadata;
		}
	}
	misses++;
	return nullptr;
}
void ScanDecode::Remember(const string &path, idx_t size, array_ptr<const uint8_t> bytes,
                          shared_ptr<ObjectCacheEntry> entry) {
	if (!entry || bytes.size() < 64 || bytes.size() > MAX_BYTES || !bytes.data() || path.size() > 4096) {
		return;
	}
	auto cost = entry->GetEstimatedCacheMemory();
	if (!cost.IsValid() || cost.GetIndex() > reservation.budget->limit) {
		return;
	}
	lock_guard<mutex> lock(guard);
	if (code || entries.size() >= 8) {
		return;
	}
	for (auto &item : entries) {
		if (item->path == path) {
			return;
		}
	}
	auto extra = bytes.size() + path.size() + sizeof(Entry) + 128;
	if (extra > reservation.budget->limit - cost.GetIndex() || !reservation.Reserve(extra + cost.GetIndex())) {
		return;
	}
	auto stored_entry = make_uniq<Entry>();
	stored_entry->path = path;
	stored_entry->size = size;
	stored_entry->bytes.assign(bytes.data(), bytes.data() + bytes.size());
	stored_entry->metadata = std::move(entry);
	entries.push_back(std::move(stored_entry));
	++stored;
}
} // namespace selfevol
} // namespace duckdb
