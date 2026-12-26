#pragma once

namespace duckdb {
class ClientContext;
class LogicalOperator;

void FoldProjectedCaseEncoding(ClientContext &context, LogicalOperator &op);
} // namespace duckdb
