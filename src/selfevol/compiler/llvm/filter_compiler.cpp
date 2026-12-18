#include "duckdb/common/exception.hpp"
#include "duckdb/selfevol/compiler/compiled_filter.hpp"
#include "duckdb/selfevol/runtime/smallint_set_input.hpp"
#include "duckdb/selfevol/runtime/bigint_input.hpp"
#include "duckdb/selfevol/runtime/kernel_contract.hpp"
#include "duckdb/selfevol/runtime/kernel_trial.hpp"

#include <algorithm>
#include <llvm-c/Analysis.h>
#include <llvm-c/Core.h>
#include <llvm-c/LLJIT.h>
#include <llvm-c/Target.h>
#include <llvm-c/Transforms/PassBuilder.h>

namespace duckdb {
namespace selfevol {
namespace {
constexpr uint32_t CAST_OVERFLOW = UINT32_MAX;
using Kernel = uint32_t (*)(const void *const *, const void *, uint32_t, uint32_t *);

void CheckLLVM(LLVMErrorRef error) {
	if (error) {
		auto message = LLVMGetErrorMessage(error);
		string reason(message);
		LLVMDisposeErrorMessage(message);
		throw InternalException("LLVM filter: %s", reason);
	}
}

LLVMIntPredicate Predicate(ExpressionType type) {
	switch (type) {
	case ExpressionType::COMPARE_LESSTHAN:
		return LLVMIntSLT;
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		return LLVMIntSLE;
	case ExpressionType::COMPARE_GREATERTHAN:
		return LLVMIntSGT;
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		return LLVMIntSGE;
	case ExpressionType::COMPARE_EQUAL:
		return LLVMIntEQ;
	default:
		throw InternalException("Unsupported integer comparison");
	}
}

struct FilterEmitter {
	explicit FilterEmitter(SetVariant strategy) : variant(strategy) {
	}
	const SetVariant variant;
	LLVMContextRef context = LLVMContextCreate();
	LLVMOrcThreadSafeContextRef owner = LLVMOrcCreateNewThreadSafeContextFromLLVMContext(context);
	LLVMModuleRef ir = LLVMModuleCreateWithNameInContext("filter", context);
	LLVMBuilderRef b = LLVMCreateBuilderInContext(context);
	LLVMTypeRef word = LLVMInt32TypeInContext(context);
	LLVMTypeRef ptr = LLVMPointerTypeInContext(context, 0);

	~FilterEmitter() {
		LLVMDisposeBuilder(b);
		if (ir) {
			LLVMDisposeModule(ir);
		}
		LLVMOrcDisposeThreadSafeContext(owner);
	}

	void Verify() {
		char *message = nullptr;
		auto failed = LLVMVerifyModule(ir, LLVMReturnStatusAction, &message);
		string reason = message ? message : "";
		LLVMDisposeMessage(message);
		if (failed) {
			throw InternalException("Invalid LLVM filter: %s", reason);
		}
	}

	LLVMValueRef Index(LLVMTypeRef type, LLVMValueRef base, LLVMValueRef offset) {
		return LLVMBuildGEP2(b, type, base, &offset, 1, "");
	}
	LLVMValueRef Word(idx_t value) {
		return LLVMConstInt(word, value, false);
	}

	void Emit(const Program &program, bool eager, bool dictionary = false) {
		LLVMTypeRef args[] = {ptr, ptr, word, ptr};
		auto fn = LLVMAddFunction(
		    ir, dictionary ? (eager ? "dict_eager" : "dict_short") : (eager ? "filter_eager" : "filter_short"),
		    LLVMFunctionType(word, args, 4, false));
		auto block = [&](const char *name) {
			return LLVMAppendBasicBlockInContext(context, fn, name);
		};
		auto entry = block("entry"), loop = block("loop"), step = block("step"), done = block("done");
		LLVMPositionBuilderAtEnd(b, entry);
		auto cursor = LLVMBuildAlloca(b, word, "row");
		auto count = LLVMBuildAlloca(b, word, "hits");
		LLVMBuildStore(b, Word(0), cursor);
		LLVMBuildStore(b, Word(0), count);
		auto n = LLVMGetParam(fn, 2);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, n, Word(0), ""), done, loop);
		LLVMPositionBuilderAtEnd(b, loop);
		auto row = LLVMBuildLoad2(b, word, cursor, "");
		auto hits = LLVMBuildLoad2(b, word, count, "");
		const auto &nodes = program.GetRegion().nodes;
		const auto &sink = nodes.back();
		const auto &conjunction = nodes[sink.inputs[0].index];
		auto read = [&](IUId id) {
			auto &input = nodes[id.index];
			if (input.kind == SuboperatorType::LOAD_CONSTANT) {
				return LLVMBuildLoad2(b, word, Index(word, LLVMGetParam(fn, 1), Word(input.slot)), "");
			}
			auto col = LLVMBuildLoad2(b, ptr, Index(ptr, LLVMGetParam(fn, 0), Word(input.slot)), "");
			return LLVMBuildLoad2(b, word, Index(word, col, row), "");
		};
		auto linear_match = [&](LLVMValueRef value, LLVMTypeRef type) {
			auto found = LLVMConstInt(LLVMInt1TypeInContext(context), 0, false);
			for (idx_t j = 1; j < conjunction.inputs.size(); j++) {
				auto slot = nodes[conjunction.inputs[j].index].slot;
				auto key = LLVMBuildLoad2(b, type, Index(type, LLVMGetParam(fn, 1), Word(slot)), "");
				found = LLVMBuildOr(b, found, LLVMBuildICmp(b, LLVMIntEQ, value, key, ""), "");
			}
			return found;
		};
		auto keep = LLVMConstInt(LLVMInt1TypeInContext(context), 1, false);
		if (program.IsCheckedCastComparison() || program.IsBigIntSet()) {
			// Look up validity and data in physical order. The output still uses logical row numbers.
			auto index = row;
			if (dictionary) {
				auto ids = LLVMBuildLoad2(b, ptr, Index(ptr, LLVMGetParam(fn, 0), Word(2)), "");
				index = LLVMBuildLoad2(b, word, Index(word, ids, row), "");
			}
			auto wide = LLVMInt64TypeInContext(context);
			auto validity = LLVMBuildLoad2(b, ptr, Index(ptr, LLVMGetParam(fn, 0), Word(1)), "validity");
			auto check = block("check_validity"), convert = block("valid_value");
			LLVMBuildCondBr(b, LLVMBuildIsNull(b, validity, ""), convert, check);
			LLVMPositionBuilderAtEnd(b, check);
			auto offset = LLVMBuildLShr(b, index, Word(6), "");
			auto bits = LLVMBuildLoad2(b, wide, Index(wide, validity, offset), "");
			auto shift = LLVMBuildZExt(b, LLVMBuildAnd(b, index, Word(63), ""), wide, "");
			auto valid = LLVMBuildTrunc(b, LLVMBuildLShr(b, bits, shift, ""), LLVMInt1TypeInContext(context), "");
			LLVMBuildCondBr(b, valid, convert, step);
			LLVMPositionBuilderAtEnd(b, convert);
			auto base = LLVMBuildLoad2(b, ptr, LLVMGetParam(fn, 0), "");
			auto original = LLVMBuildLoad2(b, wide, Index(wide, base, index), "");
			if (program.IsBigIntSet()) {
				keep = linear_match(original, wide);
			} else {
				auto compare = block("compare"), overflow = block("overflow");
				auto narrowed = LLVMBuildTrunc(b, original, word, "");
				auto fits = LLVMBuildICmp(b, LLVMIntEQ, original, LLVMBuildSExt(b, narrowed, wide, ""), "");
				LLVMBuildCondBr(b, fits, compare, overflow);
				LLVMPositionBuilderAtEnd(b, overflow);
				// Never unwind through JIT frames. The host replays this pure batch for the native cast diagnostic.
				LLVMBuildRet(b, Word(CAST_OVERFLOW));
				LLVMPositionBuilderAtEnd(b, compare);
				keep = LLVMBuildICmp(b, Predicate(conjunction.operation), narrowed, read(conjunction.inputs[1]), "");
			}
			if (!eager) {
				auto matched = block("matched");
				LLVMBuildCondBr(b, keep, matched, step);
				LLVMPositionBuilderAtEnd(b, matched);
			}
		} else if (conjunction.kind == SuboperatorType::SET_CONTAINS) {
			auto narrow = LLVMInt16TypeInContext(context);
			auto base = LLVMBuildLoad2(b, ptr, LLVMGetParam(fn, 0), "");
			LLVMValueRef value;
			if (dictionary) {
				auto ids = LLVMBuildLoad2(b, ptr, Index(ptr, LLVMGetParam(fn, 0), Word(1)), "");
				auto offset = LLVMBuildLoad2(b, word, Index(word, ids, row), "");
				value = LLVMBuildLoad2(b, word, Index(word, base, offset), "");
			} else {
				value = LLVMBuildSExt(b, LLVMBuildLoad2(b, narrow, Index(narrow, base, row), ""), word, "");
			}
			if (variant == SetVariant::DICTIONARY_LOOKUP) {
				keep = LLVMBuildICmp(b, LLVMIntNE, value, Word(0), "");
			} else if (variant == SetVariant::BITMAP) {
				auto wide = LLVMInt64TypeInContext(context);
				auto minptr = LLVMBuildLoad2(b, ptr, Index(ptr, LLVMGetParam(fn, 0), Word(2)), "");
				auto bitptr = LLVMBuildLoad2(b, ptr, Index(ptr, LLVMGetParam(fn, 0), Word(3)), "");
				auto delta = LLVMBuildSub(b, value, LLVMBuildLoad2(b, word, minptr, ""), "");
				auto inside = LLVMBuildICmp(b, LLVMIntULT, delta, Word(64), "");
				// LLVM shifts must be in range even for lanes subsequently discarded.
				auto shift = LLVMBuildZExt(b, LLVMBuildAnd(b, delta, Word(63), ""), wide, "");
				auto test = LLVMBuildShl(b, LLVMConstInt(wide, 1, false), shift, "");
				auto match = LLVMBuildAnd(b, LLVMBuildLoad2(b, wide, bitptr, ""), test, "");
				keep =
				    LLVMBuildAnd(b, inside, LLVMBuildICmp(b, LLVMIntNE, match, LLVMConstInt(wide, 0, false), ""), "");
			} else {
				keep = linear_match(value, word);
			}
			if (!eager) {
				auto matched = block("matched");
				LLVMBuildCondBr(b, keep, matched, step);
				LLVMPositionBuilderAtEnd(b, matched);
			}
		} else {
			for (auto id : conjunction.inputs) {
				const auto &term = nodes[id.index];
				auto left = read(term.inputs[0]);
				auto right = read(term.inputs[1]);
				auto match = LLVMBuildICmp(b, Predicate(term.operation), left, right, "");
				if (eager) {
					keep = LLVMBuildAnd(b, keep, match, "");
				} else {
					auto next = block("matched");
					LLVMBuildCondBr(b, match, next, step);
					LLVMPositionBuilderAtEnd(b, next);
				}
			}
		}
		// hits <= row < n, including speculative writes for rejected rows in eager
		// mode.
		LLVMBuildStore(b, row, Index(word, LLVMGetParam(fn, 3), hits));
		LLVMBuildStore(b, LLVMBuildAdd(b, hits, LLVMBuildZExt(b, keep, word, ""), ""), count);
		LLVMBuildBr(b, step);
		LLVMPositionBuilderAtEnd(b, step);
		auto next = LLVMBuildAdd(b, row, Word(1), "");
		LLVMBuildStore(b, next, cursor);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, next, n, ""), loop, done);
		LLVMPositionBuilderAtEnd(b, done);
		LLVMBuildRet(b, LLVMBuildLoad2(b, word, count, ""));
	}

	void Compile(LLVMOrcLLJITRef jit, const Program &program, bool eager_only) {
		LLVMSetTarget(ir, LLVMOrcLLJITGetTripleString(jit));
		LLVMSetDataLayout(ir, LLVMOrcLLJITGetDataLayoutStr(jit));
		if (!eager_only) {
			Emit(program, false);
		}
		if (variant != SetVariant::DICTIONARY_LOOKUP) {
			Emit(program, true);
		}
		if (program.IsSmallIntSet() || program.IsBigIntSet()) {
			if (!eager_only) {
				Emit(program, false, true);
			}
			Emit(program, true, true);
		}
		Verify();
		auto options = LLVMCreatePassBuilderOptions();
		auto error = LLVMRunPasses(ir, "default<O2>", nullptr, options);
		LLVMDisposePassBuilderOptions(options);
		CheckLLVM(error);
		Verify();
		auto module = LLVMOrcCreateNewThreadSafeModule(ir, owner);
		ir = nullptr;
		CheckLLVM(LLVMOrcLLJITAddLLVMIRModule(jit, LLVMOrcLLJITGetMainJITDylib(jit), module));
	}
};
} // namespace

struct CompiledFilter::Module {
	explicit Module(const Program &graph) : contract(graph), checked_cast(graph.IsCheckedCastComparison()) {
	}
	KernelContract contract;
	bool checked_cast;
	LLVMOrcLLJITRef jit = nullptr;
	SetVariant variant = SetVariant::LINEAR;
	Kernel kernels[2] = {};
	Kernel dictionary[2] = {};
	~Module() {
		if (jit) {
			if (auto error = LLVMOrcDisposeLLJIT(jit)) {
				LLVMConsumeError(error);
			}
		}
	}
};

CompiledFilter::~CompiledFilter() = default;
CompiledFilter::CompiledFilter(shared_ptr<Module> module_p, FilterBinding binding_p)
    : module(std::move(module_p)), binding(std::move(binding_p)) {
	BindBitmap();
}

SetVariant CompiledFilter::Variant() const {
	return module->variant;
}

bool CompiledFilter::Supports(const FilterBinding &input, SetVariant variant) {
	if (variant == SetVariant::LINEAR) {
		return true;
	}
	if (!input.IsSmallIntSet()) {
		return false;
	}
	if (variant == SetVariant::BITMAP) {
		auto &keys = input.Constants();
		auto bounds = std::minmax_element(keys.begin(), keys.end());
		return *bounds.second - *bounds.first < 64;
	}
	return variant == SetVariant::DICTIONARY_LOOKUP;
}

void CompiledFilter::BindBitmap() {
	if (Variant() != SetVariant::BITMAP) {
		return;
	}
	auto &keys = binding.Constants();
	minimum = *std::min_element(keys.begin(), keys.end());
	for (auto key : keys) {
		bits |= uint64_t(1) << (key - minimum);
	}
}

unique_ptr<CompiledFilter> CompiledFilter::Rebind(FilterBinding other) const {
	if (!binding.Graph().Matches(other.Graph()) || !Supports(other, Variant())) {
		return nullptr;
	}
	return unique_ptr<CompiledFilter>(new CompiledFilter(module, std::move(other)));
}

CompiledFilter::CompiledFilter(FilterBinding binding_p, bool eager_only, SetVariant variant)
    : module(make_shared_ptr<Module>(binding_p.Graph())), binding(std::move(binding_p)) {
	if (!module->checked_cast && !binding.Graph().IsBigIntSet() &&
	    !(binding.IsSmallIntSet() ? binding.Graph().IsSmallIntSet() : binding.Graph().IsInt32Conjunction())) {
		throw InvalidInputException("Unsupported LLVM filter shape");
	}
	if (!Supports(binding, variant) || (variant != SetVariant::LINEAR && !eager_only)) {
		throw InvalidInputException("Unsupported fixed membership variant or key span");
	}
	module->variant = variant;
	BindBitmap();
	static const bool ready = !LLVMInitializeNativeTarget() && !LLVMInitializeNativeAsmPrinter();
	if (!ready) {
		throw InternalException("LLVM target unavailable");
	}
	CheckLLVM(LLVMOrcCreateLLJIT(&module->jit, nullptr));
	FilterEmitter(variant).Compile(module->jit, binding.Graph(), eager_only);
	for (unsigned i = eager_only ? 1 : 0; i < 2; i++) {
		LLVMOrcExecutorAddress address = 0;
		if (variant != SetVariant::DICTIONARY_LOOKUP) {
			CheckLLVM(LLVMOrcLLJITLookup(module->jit, &address, i ? "filter_eager" : "filter_short"));
			module->kernels[i] = reinterpret_cast<Kernel>(address);
		}
		if (binding.IsSmallIntSet() || binding.IsBigIntSet()) {
			CheckLLVM(LLVMOrcLLJITLookup(module->jit, &address, i ? "dict_eager" : "dict_short"));
			module->dictionary[i] = reinterpret_cast<Kernel>(address);
		}
	}
}

std::optional<idx_t> CompiledFilter::TrySelect(const DataChunk &input, SelectionVector &output, bool eager) const {
	return Select(input, output, eager, nullptr);
}

std::optional<idx_t> CompiledFilter::TrySelect(const DataChunk &input, SelectionVector &output,
                                               KernelTrial &trial) const {
	auto result = Select(input, output, false, &trial);
	if (!result || !input.size()) {
		trial.Skip();
	}
	return result;
}

std::optional<idx_t> CompiledFilter::Select(const DataChunk &input, SelectionVector &output, bool eager,
                                            KernelTrial *trial) const {
	auto n = input.size();
	if (!n) {
		return 0;
	}
	if ((trial && module->checked_cast) || n > STANDARD_VECTOR_SIZE || !output.data() ||
	    !module->contract.AcceptsSelection(n, output.Capacity())) {
		return std::nullopt;
	}
	const void *columns[Program::MAX_INPUTS];
	SmallIntSetInput small;
	auto kernels = module->kernels;
	idx_t slot = 0;
	for (auto column : binding.Columns()) {
		if (column >= input.ColumnCount() || slot >= Program::MAX_INPUTS) {
			return std::nullopt;
		}
		if (module->checked_cast || binding.IsBigIntSet()) {
			auto view = binding.IsBigIntSet() ? BigIntInput::TryBorrowSet(input.data[column], n)
			                                  : BigIntInput::TryBorrow(input.data[column], n);
			if (!view) {
				return std::nullopt;
			}
			columns[0] = view->data;
			columns[1] = view->validity;
			if (view->indices) {
				columns[2] = view->indices;
				kernels = module->dictionary;
			}
			continue;
		}
		if (binding.IsSmallIntSet()) {
			if (!small.Bind(input.data[column], n)) {
				return std::nullopt;
			}
			if (small.indices) {
				if (Variant() == SetVariant::DICTIONARY_LOOKUP) {
					// The scratch dictionary belongs to this invocation, never the source vector.
					auto &keys = binding.Constants();
					auto size = DictionaryVector::Child(input.data[column]).size();
					for (idx_t j = 0; j < size; j++) {
						auto value = small.dictionary[j];
						small.dictionary[j] = std::find(keys.begin(), keys.end(), value) != keys.end();
					}
				}
				columns[0] = small.dictionary.data();
				columns[1] = small.indices;
				kernels = module->dictionary;
			} else {
				if (Variant() == SetVariant::DICTIONARY_LOOKUP) {
					return std::nullopt;
				}
				columns[0] = small.flat;
			}
			continue;
		}
		auto view = Int32ColumnView::TryBorrow(input.data[column], n);
		if (!view) {
			return std::nullopt;
		}
		columns[slot++] = view->data;
	}
	if (Variant() == SetVariant::BITMAP) {
		columns[2] = &minimum;
		columns[3] = &bits;
	}
	auto run = [&](bool arm) {
		if (!kernels[arm]) {
			throw InternalException("Unavailable LLVM filter entry");
		}
		const void *keys =
		    binding.IsBigIntSet() ? static_cast<const void *>(binding.BigIntKeys().data()) : binding.Constants().data();
		return kernels[arm](columns, keys, static_cast<uint32_t>(n), output.data());
	};
	auto hits = trial ? trial->Run(n, run, [] { return std::chrono::steady_clock::now(); }) : run(eager);
	if (module->checked_cast && hits == CAST_OVERFLOW) {
		return std::nullopt;
	}
	if (hits > n) {
		throw InternalException("Invalid selection count from LLVM");
	}
	return hits;
}
} // namespace selfevol
} // namespace duckdb
