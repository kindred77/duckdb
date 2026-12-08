#pragma once

#include <cstddef>
#include <iosfwd>
#include <string>
#include <vector>

#include "dbclient/session/QueryEvents.h"

namespace dbclient::repl {

enum class OutputFormat {
	Table,
	Tsv,
	Csv,
};

struct PrinterOptions {
	OutputFormat format = OutputFormat::Table;
	bool headers = true;
	bool colorResults = false;
	bool colorDiagnostics = false;
	size_t tableSampleRows = 64;
	size_t tableSampleBytes = 1ULL * 1024 * 1024;
	size_t tableMaxColumnWidth = 40;
	size_t tableDisplayWidth = 0;
};

class ResultPrinter final : public session::ResultConsumer {
public:
	ResultPrinter(std::ostream &output, std::ostream &diagnostics, PrinterOptions options = {});

	void OnResultSetBegin(size_t index, std::span<const dbserver::proto::ColumnDefinition> columns) override;
	session::RowBatchAction OnRowBatch(size_t index, std::span<const session::TextRow> rows) override;
	void OnResultSetEnd(size_t index, const session::ResultSetEnd &end) override;
	void OnCommandOk(size_t index, const session::CommandOk &ok) override;
	bool SawCommandOk() const {
		return sawCommandOk_;
	}

private:
	bool WriteMachineRow(const session::TextRow &row);
	bool WriteTableRow(const session::TextRow &row);
	bool FlushTableSample();
	void WriteTableBorder();

	std::ostream &output_;
	std::ostream &diagnostics_;
	PrinterOptions options_;
	std::vector<std::string> columns_;
	std::vector<size_t> tableWidths_;
	std::vector<session::TextRow> tableSample_;
	size_t tableSampleBytes_ = 0;
	bool tableStarted_ = false;
	bool failed_ = false;
	bool sawCommandOk_ = false;
};

bool ParseOutputFormat(const std::string &value, OutputFormat *format);

} // namespace dbclient::repl
