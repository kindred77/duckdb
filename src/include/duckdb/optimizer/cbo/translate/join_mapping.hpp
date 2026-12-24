#pragma once

namespace duckdb {
namespace cbo {
class ExecutionMapping;
const ExecutionMapping &NestedLoopMapping();
const ExecutionMapping &CrossProductMapping();
const ExecutionMapping &BlockwiseMapping();
const ExecutionMapping &PiecewiseMapping();
const ExecutionMapping &IEMapping();
const ExecutionMapping &AsOfMapping();
const ExecutionMapping &AsOfLoopMapping();
const ExecutionMapping &PositionalScanMapping();
const ExecutionMapping &PositionalJoinMapping();
const ExecutionMapping &RecursiveKeyMapping();
} // namespace cbo
} // namespace duckdb
