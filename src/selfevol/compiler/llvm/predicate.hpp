#pragma once
#include "duckdb/common/enums/expression_type.hpp"
#include <llvm-c/Core.h>

namespace duckdb {
namespace selfevol {
namespace llvm_backend {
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

} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
