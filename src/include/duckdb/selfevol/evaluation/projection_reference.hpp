#pragma once

#include "duckdb/selfevol/program/program.hpp"

namespace duckdb {
class ClientContext;
class Expression;
namespace selfevol {

class ProjectionReference {
public:
	static vector<unique_ptr<Expression>> ReferenceBands();
	static unique_ptr<Expression> ReferenceExpression(ClientContext &context, const Program &graph);
};

} // namespace selfevol
} // namespace duckdb
