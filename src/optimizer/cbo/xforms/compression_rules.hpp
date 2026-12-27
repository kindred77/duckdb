#pragma once

namespace duckdb {
class ClientContext;
class LogicalOperator;

bool FoldProjectedCaseEncoding(ClientContext &context, LogicalOperator &op);
} // namespace duckdb
