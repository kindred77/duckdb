#pragma once

namespace duckdb {
namespace cbo {
class PhysicalExpression;
class ExecutionMapping;

const ExecutionMapping &ScanMapping();
const ExecutionMapping &StagedFilterMapping();
const PhysicalExpression &StagedFilterSource(const PhysicalExpression &node);
const ExecutionMapping &FilterMapping();
const ExecutionMapping &ProjectionMapping();
const ExecutionMapping &LimitMapping();
const ExecutionMapping &DummyMapping();
const ExecutionMapping &EmptyMapping();

} // namespace cbo
} // namespace duckdb
