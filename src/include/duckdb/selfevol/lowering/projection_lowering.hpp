#pragma once

#include "duckdb/selfevol/program/projection_program.hpp"

namespace duckdb {
class Expression;
class ClientContext;
class PhysicalColumnDataScan;
namespace selfevol {

class ProjectionLowering {
public:
	DUCKDB_API static unique_ptr<ProjectionPlan> Describe(ClientContext &context,
	                                                      const vector<unique_ptr<Expression>> &expressions);
	static bool BindCast(const Expression &expr, const LogicalType &source, const LogicalType &target,
	                     vector<idx_t> &slots);
	static vector<unique_ptr<Expression>> Singleton(const PhysicalColumnDataScan &scan);
};

} // namespace selfevol
} // namespace duckdb
