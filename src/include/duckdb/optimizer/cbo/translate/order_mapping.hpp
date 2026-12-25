#pragma once
namespace duckdb {
namespace cbo {
class ExecutionMapping;
const ExecutionMapping &OrderMapping();
const ExecutionMapping &TopNMapping();
const ExecutionMapping &BucketTopNMapping();
const ExecutionMapping &TopKeyMapping();
const ExecutionMapping &WindowMapping();
const ExecutionMapping &SampleMapping();
} // namespace cbo
} // namespace duckdb
