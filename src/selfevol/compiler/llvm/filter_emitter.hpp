#pragma once
#include "llvm_module.hpp"
#include "duckdb/selfevol/compiler/compiled_filter.hpp"

namespace duckdb {
namespace selfevol {
namespace llvm_backend {
constexpr uint32_t CAST_OVERFLOW = UINT32_MAX;
inline LLVMIntPredicate Predicate(ExpressionType type) {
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
		return static_cast<LLVMIntPredicate>(0);
	}
}

struct FilterRequest {
	enum class Shape : uint8_t { CONJUNCTION, CHECKED_CAST, SMALL_SET, BIG_SET, BIG_PREDICATE };
	struct Term {
		ExpressionType comparison;
		uint8_t left;
		uint8_t right;
	};
	static constexpr uint8_t CONSTANT = Program::MAX_INPUTS;
	Shape shape;
	SetVariant variant;
	uint8_t eager_only;
	uint8_t count;
	Term terms[Program::MAX_TERMS];
};
static_assert(sizeof(FilterRequest) == 4 + 3 * Program::MAX_TERMS, "Unexpected compiler request padding");
static_assert(2 * Program::MAX_INPUTS <= 256, "Filter slot must fit a byte");

struct FilterEmitter : IRModule {
	using Request = FilterRequest;
	using Shape = Request::Shape;
	static constexpr const char *FORMAT = "filter-v2";
	static bool ValidRequest(const Request &request) {
		if (!request.count || request.count > Program::MAX_TERMS || request.eager_only > 1) {
			return false;
		}
		if (request.variant != SetVariant::LINEAR &&
		    (request.shape != Shape::SMALL_SET || !request.eager_only ||
		     (request.variant != SetVariant::BITMAP && request.variant != SetVariant::DICTIONARY_LOOKUP))) {
			return false;
		}
		if (request.shape == Shape::SMALL_SET || request.shape == Shape::BIG_SET) {
			return request.count >= 2;
		}
		if (request.shape == Shape::CHECKED_CAST) {
			return request.count == 1 && Predicate(request.terms[0].comparison) != 0;
		}
		if (request.shape == Shape::BIG_PREDICATE) {
			idx_t constants = 0;
			for (idx_t i = 0; i < request.count; i++) {
				auto &term = request.terms[i];
				auto op = term.comparison;
				if (op == ExpressionType::CONJUNCTION_AND || op == ExpressionType::CONJUNCTION_OR) {
					if (term.left >= i || term.right >= i) {
						return false;
					}
				} else if (Predicate(op)) {
					if (term.left || term.right != constants++) {
						return false;
					}
				} else if ((op != ExpressionType::OPERATOR_IS_NULL && op != ExpressionType::OPERATOR_IS_NOT_NULL) ||
				           term.left || term.right) {
					return false;
				}
			}
			return true;
		}
		if (request.shape != Shape::CONJUNCTION) {
			return false;
		}
		for (idx_t i = 0; i < request.count; i++) {
			auto &term = request.terms[i];
			if (!Predicate(term.comparison) || term.left >= 2 * Request::CONSTANT ||
			    term.right >= 2 * Request::CONSTANT) {
				return false;
			}
		}
		return true;
	}
	explicit FilterEmitter(const Request &request) : IRModule("filter"), variant(request.variant) {
		Generate(request, request.eager_only);
	}
	const SetVariant variant;
	// Only the TRUE set is observable at a selection sink. AND/OR preserve this projection of three-valued logic.
	LLVMValueRef EmitPredicate(const Request &program, LLVMValueRef fn, LLVMValueRef value) {
		LLVMValueRef results[Program::MAX_TERMS];
		auto wide = LLVMInt64TypeInContext(context);
		auto bit = LLVMInt1TypeInContext(context);
		for (idx_t i = 0; i < program.count; i++) {
			auto &term = program.terms[i];
			switch (term.comparison) {
			case ExpressionType::CONJUNCTION_AND:
				results[i] = LLVMBuildAnd(b, results[term.left], results[term.right], "");
				break;
			case ExpressionType::CONJUNCTION_OR:
				results[i] = LLVMBuildOr(b, results[term.left], results[term.right], "");
				break;
			case ExpressionType::OPERATOR_IS_NULL:
				results[i] = LLVMConstInt(bit, !value, false);
				break;
			case ExpressionType::OPERATOR_IS_NOT_NULL:
				results[i] = LLVMConstInt(bit, value != nullptr, false);
				break;
			default:
				if (value) {
					auto key = LLVMBuildLoad2(b, wide, Index(wide, LLVMGetParam(fn, 1), Word(term.right)), "");
					results[i] = LLVMBuildICmp(b, Predicate(term.comparison), value, key, "");
				} else {
					results[i] = LLVMConstInt(bit, 0, false);
				}
			}
		}
		return results[program.count - 1];
	}

	void Emit(const Request &program, bool eager, bool dictionary = false, bool cardinality = false,
	          bool mask_count = false) {
		LLVMTypeRef args[] = {ptr, ptr, word, ptr};
		auto fn = LLVMAddFunction(ir,
		                          mask_count    ? "mask_count"
		                          : cardinality ? (dictionary ? "dict_count" : "flat_count")
		                          : dictionary  ? (eager ? "dict_eager" : "dict_short")
		                                        : (eager ? "filter_eager" : "filter_short"),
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
		auto read = [&](uint8_t slot) {
			if (slot >= Request::CONSTANT) {
				return LLVMBuildLoad2(b, word, Index(word, LLVMGetParam(fn, 1), Word(slot - Request::CONSTANT)), "");
			}
			auto col = LLVMBuildLoad2(b, ptr, Index(ptr, LLVMGetParam(fn, 0), Word(slot)), "");
			return LLVMBuildLoad2(b, word, Index(word, col, row), "");
		};
		auto linear_match = [&](LLVMValueRef value, LLVMTypeRef type) {
			auto found = LLVMConstInt(LLVMInt1TypeInContext(context), 0, false);
			for (idx_t slot = 0; slot < program.count; slot++) {
				auto key = LLVMBuildLoad2(b, type, Index(type, LLVMGetParam(fn, 1), Word(slot)), "");
				found = LLVMBuildOr(b, found, LLVMBuildICmp(b, LLVMIntEQ, value, key, ""), "");
			}
			return found;
		};
		auto keep = LLVMConstInt(LLVMInt1TypeInContext(context), 1, false);
		if (program.shape == Shape::CHECKED_CAST || program.shape == Shape::BIG_SET ||
		    program.shape == Shape::BIG_PREDICATE) {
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
			if (program.shape == Shape::BIG_PREDICATE) {
				auto invalid = block("null_value");
				LLVMBuildCondBr(b, valid, convert, invalid);
				LLVMPositionBuilderAtEnd(b, invalid);
				auto accepted = EmitPredicate(program, fn, nullptr);
				LLVMBuildStore(b, row, Index(word, LLVMGetParam(fn, 3), hits));
				LLVMBuildStore(b, LLVMBuildAdd(b, hits, LLVMBuildZExt(b, accepted, word, ""), ""), count);
				LLVMBuildBr(b, step);
			} else {
				LLVMBuildCondBr(b, valid, convert, step);
			}
			LLVMPositionBuilderAtEnd(b, convert);
			auto base = LLVMBuildLoad2(b, ptr, LLVMGetParam(fn, 0), "");
			auto original = LLVMBuildLoad2(b, wide, Index(wide, base, index), "");
			if (program.shape == Shape::BIG_PREDICATE) {
				keep = EmitPredicate(program, fn, original);
			} else if (program.shape == Shape::BIG_SET) {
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
				keep = LLVMBuildICmp(b, Predicate(program.terms[0].comparison), narrowed, read(Request::CONSTANT), "");
			}
			if (!eager) {
				auto matched = block("matched");
				LLVMBuildCondBr(b, keep, matched, step);
				LLVMPositionBuilderAtEnd(b, matched);
			}
		} else if (mask_count) {
			auto ids = LLVMBuildLoad2(b, ptr, Index(ptr, LLVMGetParam(fn, 0), Word(1)), "");
			auto offset = LLVMBuildLoad2(b, word, Index(word, ids, row), "");
			auto mask = LLVMBuildLoad2(b, word, LLVMGetParam(fn, 1), "");
			auto shifted = LLVMBuildLShr(b, mask, LLVMBuildAnd(b, offset, Word(31), ""), "");
			keep = LLVMBuildTrunc(b, shifted, LLVMInt1TypeInContext(context), "");
		} else if (program.shape == Shape::SMALL_SET) {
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
			for (idx_t i = 0; i < program.count; i++) {
				const auto &term = program.terms[i];
				auto left = read(term.left);
				auto right = read(term.right);
				auto match = LLVMBuildICmp(b, Predicate(term.comparison), left, right, "");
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
		if (!cardinality) {
			LLVMBuildStore(b, row, Index(word, LLVMGetParam(fn, 3), hits));
		}
		LLVMBuildStore(b, LLVMBuildAdd(b, hits, LLVMBuildZExt(b, keep, word, ""), ""), count);
		LLVMBuildBr(b, step);
		LLVMPositionBuilderAtEnd(b, step);
		auto next = LLVMBuildAdd(b, row, Word(1), "");
		LLVMBuildStore(b, next, cursor);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, next, n, ""), loop, done);
		LLVMPositionBuilderAtEnd(b, done);
		LLVMBuildRet(b, LLVMBuildLoad2(b, word, count, ""));
	}

	void Generate(const Request &program, bool eager_only) {
		if (program.shape == Shape::SMALL_SET && variant == SetVariant::LINEAR) {
			Emit(program, true, false, true);
			Emit(program, true, true, true);
			Emit(program, true, true, true, true);
		}
		if (!eager_only) {
			Emit(program, false);
		}
		if (variant != SetVariant::DICTIONARY_LOOKUP) {
			Emit(program, true);
		}
		if (program.shape == Shape::SMALL_SET || program.shape == Shape::BIG_SET ||
		    program.shape == Shape::BIG_PREDICATE || program.shape == Shape::CHECKED_CAST) {
			if (!eager_only) {
				Emit(program, false, true);
			}
			Emit(program, true, true);
		}
	}
};
} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
