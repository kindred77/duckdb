#pragma once

#include "llvm_module.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/selfevol/program/program.hpp"

namespace duckdb {
namespace selfevol {
namespace llvm_backend {
struct ProjectionEmitter : IRModule {
	using Request = SuboperatorType;
	static constexpr const char *FORMAT = "projection-v5";
	static bool ValidRequest(Request operation) {
		return operation == SuboperatorType::DAY_OF_WEEK || operation == SuboperatorType::INTEGER_TO_BIGINT ||
		       operation == SuboperatorType::DATE_DIFFERENCE || operation == SuboperatorType::DATE_TRUNC_MONTH ||
		       operation == SuboperatorType::DATE_TRUNC_QUARTER || operation == SuboperatorType::MULTIPLY_DOUBLE;
	}
	static constexpr uint32_t VARIANTS = 4;
	explicit ProjectionEmitter(SuboperatorType operation) : IRModule("projection") {
		for (uint32_t i = 0; i < VARIANTS; i++) {
			Emit(i, operation);
		}
	}
	void EmitCalendar(LLVMValueRef fn, LLVMValueRef row, bool indexed) {
		auto wide = LLVMInt64TypeInContext(context);
		auto byte = LLVMInt8TypeInContext(context);
		auto physical = indexed ? LLVMBuildLoad2(b, word, Index(word, LLVMGetParam(fn, 5), row), "") : row;
		auto day = LLVMBuildLoad2(b, word, Index(word, LLVMGetParam(fn, 0), physical), "");
		// Add complete cycles so even negative finite inputs use unsigned remainder.
		// Sentinel lanes also index within the table, then select the timestamp sentinel.
		constexpr int32_t MAX_DAYS = INT64_MAX / Interval::MICROS_PER_DAY;
		constexpr int32_t CALENDAR_DAYS = Date::DAYS_PER_YEAR_INTERVAL;
		constexpr int32_t bias = (MAX_DAYS / CALENDAR_DAYS + 1) * CALENDAR_DAYS;
		auto index = LLVMBuildURem(b, LLVMBuildAdd(b, day, Word(bias), ""), Word(CALENDAR_DAYS), "");
		auto delta = LLVMBuildLoad2(b, byte, Index(byte, LLVMGetParam(fn, 1), index), "");
		auto first = LLVMBuildSub(b, day, LLVMBuildZExt(b, delta, word, ""), "");
		auto micros =
		    LLVMBuildMul(b, LLVMBuildSExt(b, first, wide, ""), LLVMConstInt(wide, Interval::MICROS_PER_DAY, false), "");
		auto pos = LLVMBuildICmp(b, LLVMIntEQ, day, Word(date_t::infinity().days), "");
		auto neg = LLVMBuildICmp(b, LLVMIntEQ, day, Word(static_cast<uint32_t>(date_t::ninfinity().days)), "");
		auto value = LLVMBuildSelect(b, pos, LLVMConstInt(wide, timestamp_t::infinity().value, false), micros, "");
		value = LLVMBuildSelect(
		    b, neg, LLVMConstInt(wide, static_cast<uint64_t>(timestamp_t::ninfinity().value), false), value, "");
		LLVMBuildStore(b, value, Index(wide, LLVMGetParam(fn, 4), row));
	}
	static const char *Name(uint32_t variant) {
		static const char *names[] = {"project", "project_masked", "project_indexed", "project_indexed_masked"};
		return names[variant];
	}
	LLVMValueRef IsValid(LLVMValueRef mask, LLVMValueRef index) {
		auto wide = LLVMInt64TypeInContext(context);
		auto offset = LLVMBuildLShr(b, index, Word(6), "");
		auto bits = LLVMBuildLoad2(b, wide, Index(wide, mask, offset), "");
		auto shift = LLVMBuildZExt(b, LLVMBuildAnd(b, index, Word(63), ""), wide, "");
		return LLVMBuildTrunc(b, LLVMBuildLShr(b, bits, shift, ""), LLVMInt1TypeInContext(context), "");
	}

	void Emit(uint32_t variant, SuboperatorType operation) {
		bool nullable = (variant & 1) != 0;
		bool indexed = (variant & 2) != 0;
		auto wide = LLVMInt64TypeInContext(context);
		auto real = LLVMDoubleTypeInContext(context);
		LLVMTypeRef args[] = {ptr, ptr, ptr, word, ptr, ptr, ptr, ptr, ptr};
		const bool calendar =
		    operation == SuboperatorType::DATE_TRUNC_MONTH || operation == SuboperatorType::DATE_TRUNC_QUARTER;
		const bool unary =
		    calendar || operation == SuboperatorType::DAY_OF_WEEK || operation == SuboperatorType::INTEGER_TO_BIGINT;
		auto fn = LLVMAddFunction(ir, Name(variant),
		                          LLVMFunctionType(LLVMVoidTypeInContext(context), args, unary ? 6 : 9, false));
		auto block = [&](const char *name) {
			return LLVMAppendBasicBlockInContext(context, fn, name);
		};
		auto entry = block("entry"), loop = block("loop"), step = block("step"), done = block("done");
		LLVMPositionBuilderAtEnd(b, entry);
		auto n = LLVMGetParam(fn, 3);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, n, Word(0), ""), done, loop);
		LLVMPositionBuilderAtEnd(b, loop);
		auto row = LLVMBuildPhi(b, word, "row");
		auto zero = Word(0);
		LLVMAddIncoming(row, &zero, &entry, 1);
		if (nullable && (!indexed || unary)) {
			auto compute = block("compute");
			LLVMBuildCondBr(b, IsValid(LLVMGetParam(fn, 2), row), compute, step);
			LLVMPositionBuilderAtEnd(b, compute);
		}
		if (calendar) {
			EmitCalendar(fn, row, indexed);
		} else if (unary) {
			auto physical = indexed ? LLVMBuildLoad2(b, word, Index(word, LLVMGetParam(fn, 5), row), "") : row;
			auto value = LLVMBuildLoad2(b, word, Index(word, LLVMGetParam(fn, 0), physical), "");
			auto result = LLVMBuildSExt(b, value, wide, "");
			if (operation == SuboperatorType::DAY_OF_WEEK) {
				auto invalid = block("infinite");
				auto finite = block("finite");
				auto pos = LLVMBuildICmp(b, LLVMIntEQ, value, Word(date_t::infinity().days), "");
				auto neg =
				    LLVMBuildICmp(b, LLVMIntEQ, value, Word(static_cast<uint32_t>(date_t::ninfinity().days)), "");
				LLVMBuildCondBr(b, LLVMBuildOr(b, pos, neg, ""), invalid, finite);
				LLVMPositionBuilderAtEnd(b, invalid);
				auto dest = Index(wide, LLVMGetParam(fn, 2), LLVMBuildLShr(b, row, Word(6), ""));
				auto shift = LLVMBuildZExt(b, LLVMBuildAnd(b, row, Word(63), ""), wide, "");
				auto bit = LLVMBuildShl(b, LLVMConstInt(wide, 1, false), shift, "");
				auto bits = LLVMBuildLoad2(b, wide, dest, "");
				LLVMBuildStore(b, LLVMBuildAnd(b, bits, LLVMBuildNot(b, bit, ""), ""), dest);
				LLVMBuildBr(b, step);
				LLVMPositionBuilderAtEnd(b, finite);
				auto shifted = LLVMBuildAdd(b, result, LLVMConstInt(wide, 4 + 7ULL * 400000000, false), "");
				result = LLVMBuildURem(b, shifted, LLVMConstInt(wide, 7, false), "");
			}
			LLVMBuildStore(b, result, Index(wide, LLVMGetParam(fn, 4), row));
		} else {
			auto physical = [&](uint32_t slot) {
				return indexed ? LLVMBuildLoad2(b, word, Index(word, LLVMGetParam(fn, slot), row), "") : row;
			};
			auto lhs = physical(5);
			auto rhs = physical(6);
			if (indexed && nullable) {
				// Check each child in its own index space before reading either payload.
				auto invalid = block("invalid");
				auto check = [&](LLVMValueRef mask, LLVMValueRef index) {
					auto inspect = block("inspect");
					auto next = block("valid");
					LLVMBuildCondBr(b, LLVMBuildIsNull(b, mask, ""), next, inspect);
					LLVMPositionBuilderAtEnd(b, inspect);
					LLVMBuildCondBr(b, IsValid(mask, index), next, invalid);
					LLVMPositionBuilderAtEnd(b, next);
				};
				check(LLVMGetParam(fn, 7), lhs);
				check(LLVMGetParam(fn, 8), rhs);
				auto compute = LLVMGetInsertBlock(b);
				LLVMPositionBuilderAtEnd(b, invalid);
				auto offset = LLVMBuildLShr(b, row, Word(6), "");
				auto dest = Index(wide, LLVMGetParam(fn, 2), offset);
				auto bits = LLVMBuildLoad2(b, wide, dest, "");
				auto shift = LLVMBuildZExt(b, LLVMBuildAnd(b, row, Word(63), ""), wide, "");
				auto bit = LLVMBuildShl(b, LLVMConstInt(wide, 1, false), shift, "");
				LLVMBuildStore(b, LLVMBuildAnd(b, bits, LLVMBuildNot(b, bit, ""), ""), dest);
				LLVMBuildBr(b, step);
				LLVMPositionBuilderAtEnd(b, compute);
			}
			if (operation == SuboperatorType::DATE_DIFFERENCE) {
				auto load = [&](uint32_t slot, LLVMValueRef index) {
					return LLVMBuildSExt(b, LLVMBuildLoad2(b, word, Index(word, LLVMGetParam(fn, slot), index), ""),
					                     wide, "");
				};
				auto value = LLVMBuildSub(b, load(0, lhs), load(1, rhs), "");
				LLVMBuildStore(b, value, Index(wide, LLVMGetParam(fn, 4), row));
			} else {
				auto left = LLVMBuildLoad2(b, wide, Index(wide, LLVMGetParam(fn, 0), lhs), "");
				auto right = LLVMBuildLoad2(b, real, Index(real, LLVMGetParam(fn, 1), rhs), "");
				auto value = LLVMBuildFMul(b, LLVMBuildSIToFP(b, left, real, ""), right, "");
				LLVMBuildStore(b, value, Index(real, LLVMGetParam(fn, 4), row));
			}
		}
		LLVMBuildBr(b, step);
		LLVMPositionBuilderAtEnd(b, step);
		auto next = LLVMBuildAdd(b, row, Word(1), "");
		LLVMAddIncoming(row, &next, &step, 1);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, next, n, ""), loop, done);
		LLVMPositionBuilderAtEnd(b, done);
		LLVMBuildRetVoid(b);
	}
};

} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
