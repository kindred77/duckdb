#pragma once

namespace duckdb {
namespace cbo {
class PhysicalExpression;
class ExecutionMapping;

const ExecutionMapping &DelimScanMapping();
const ExecutionMapping &ScanMapping();
const ExecutionMapping &StagedFilterMapping();
const PhysicalExpression &StagedFilterSource(const PhysicalExpression &node);
const ExecutionMapping &FilterMapping();
const ExecutionMapping &ProjectionMapping();
const ExecutionMapping &LimitMapping();
const ExecutionMapping &DummyMapping();
const ExecutionMapping &EmptyMapping();

const ExecutionMapping &ColumnScanMapping();
const ExecutionMapping &CTEReferenceMapping();
const ExecutionMapping &TableInOutMapping();
const ExecutionMapping &RuntimeValuesMapping();
const ExecutionMapping &FoldedValuesMapping();
const ExecutionMapping &UnnestMapping();
const ExecutionMapping &PivotMapping();
const ExecutionMapping &SecureViewMapping();
} // namespace cbo
} // namespace duckdb
