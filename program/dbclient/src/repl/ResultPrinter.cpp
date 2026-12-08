#include "dbclient/repl/ResultPrinter.h"

#include <algorithm>
#include <iomanip>
#include <ostream>
#include <stdexcept>
#include <string_view>

#include "dbclient/repl/TerminalDisplay.h"
#include "dbclient/repl/TerminalStyle.h"

namespace dbclient::repl {
namespace {

struct TableCellCursor {
	std::string_view value;
	size_t offset = 0;
	bool rendered = false;
};

bool HasTableCellLine(const TableCellCursor &cursor) {
	return !cursor.rendered || cursor.offset < cursor.value.size();
}

std::string NextTableCellLine(TableCellCursor *cursor, size_t maxWidth) {
	std::string line;
	size_t width = 0;
	while (cursor->offset < cursor->value.size()) {
		const auto codePoint = DecodeUtf8DisplayCodePoint(cursor->value, cursor->offset);
		const size_t charWidth = codePoint.width;
		if (width > 0 && width + charWidth > maxWidth) {
			break;
		}
		if (codePoint.bytes == 1 && (cursor->value[cursor->offset] == '\n' || cursor->value[cursor->offset] == '\r' ||
		                             cursor->value[cursor->offset] == '\t')) {
			line.push_back(' ');
		} else {
			line.append(cursor->value.substr(cursor->offset, codePoint.bytes));
		}
		width += charWidth;
		cursor->offset += codePoint.bytes;
	}
	cursor->rendered = true;
	return line;
}

std::string TsvCell(std::string_view value) {
	std::string out;
	for (const char c : value) {
		switch (c) {
		case '\\':
			out += "\\\\";
			break;
		case '\t':
			out += "\\t";
			break;
		case '\n':
			out += "\\n";
			break;
		case '\r':
			out += "\\r";
			break;
		default:
			out.push_back(c);
			break;
		}
	}
	return out;
}

std::string CsvCell(std::string_view value) {
	std::string out = "\"";
	for (const char c : value) {
		if (c == '\"') {
			out += "\"\"";
		} else {
			out.push_back(c);
		}
	}
	out.push_back('\"');
	return out;
}

} // namespace

ResultPrinter::ResultPrinter(std::ostream &output, std::ostream &diagnostics, PrinterOptions options)
    : output_(output), diagnostics_(diagnostics), options_(options) {
	options_.tableSampleRows = std::max<size_t>(1, options_.tableSampleRows);
	options_.tableSampleBytes = std::max<size_t>(1, options_.tableSampleBytes);
	options_.tableMaxColumnWidth = std::max<size_t>(2, options_.tableMaxColumnWidth);
}

void ResultPrinter::OnResultSetBegin(size_t index, std::span<const dbserver::proto::ColumnDefinition> columns) {
	ScopedTextStyle style(output_, options_.colorResults, TextRole::Result);
	if (index > 0 && options_.format == OutputFormat::Table) {
		output_ << '\n';
	}
	columns_.clear();
	tableWidths_.clear();
	tableSample_.clear();
	tableSampleBytes_ = 0;
	tableStarted_ = false;
	columns_.reserve(columns.size());
	for (const auto &column : columns) {
		columns_.push_back(column.name);
	}
	if (options_.format != OutputFormat::Table && options_.headers) {
		session::TextRow header;
		header.reserve(columns_.size());
		for (const auto &column : columns_) {
			header.emplace_back(column);
		}
		failed_ = !WriteMachineRow(header);
	}
}

session::RowBatchAction ResultPrinter::OnRowBatch(size_t, std::span<const session::TextRow> rows) {
	ScopedTextStyle style(output_, options_.colorResults, TextRole::Result);
	if (failed_) {
		return session::RowBatchAction::AbortConnection;
	}
	for (const auto &row : rows) {
		if (options_.format != OutputFormat::Table) {
			if (!WriteMachineRow(row)) {
				failed_ = true;
				return session::RowBatchAction::AbortConnection;
			}
			continue;
		}
		if (!tableStarted_ && tableSample_.size() < options_.tableSampleRows) {
			size_t rowBytes = 0;
			for (const auto &cell : row) {
				rowBytes += cell ? cell->size() : 0;
			}
			if (rowBytes > options_.tableSampleBytes - std::min(tableSampleBytes_, options_.tableSampleBytes)) {
				if (!FlushTableSample() || !WriteTableRow(row)) {
					failed_ = true;
					return session::RowBatchAction::AbortConnection;
				}
				continue;
			}
			tableSample_.push_back(row);
			tableSampleBytes_ += rowBytes;
			if ((tableSample_.size() == options_.tableSampleRows || tableSampleBytes_ == options_.tableSampleBytes) &&
			    !FlushTableSample()) {
				failed_ = true;
				return session::RowBatchAction::AbortConnection;
			}
		} else if (!WriteTableRow(row)) {
			failed_ = true;
			return session::RowBatchAction::AbortConnection;
		}
	}
	return session::RowBatchAction::Continue;
}

void ResultPrinter::OnResultSetEnd(size_t, const session::ResultSetEnd &end) {
	if (options_.format == OutputFormat::Table) {
		ScopedTextStyle style(output_, options_.colorResults, TextRole::Result);
		if (!tableStarted_) {
			failed_ = !FlushTableSample();
		}
		if (!failed_) {
			WriteTableBorder();
		}
	}
	output_.flush();
	failed_ = failed_ || !output_;
	ScopedTextStyle summary(diagnostics_, options_.colorDiagnostics, TextRole::Summary);
	diagnostics_ << end.rows << (end.rows == 1 ? " row\n" : " rows\n");
	if (failed_ || !diagnostics_) {
		throw std::runtime_error("failed to write query result");
	}
}

void ResultPrinter::OnCommandOk(size_t, const session::CommandOk &ok) {
	sawCommandOk_ = true;
	ScopedTextStyle summary(diagnostics_, options_.colorDiagnostics, TextRole::Summary);
	diagnostics_ << "OK, " << ok.affectedRows << " affected\n";
	if (!diagnostics_) {
		throw std::runtime_error("failed to write query diagnostics");
	}
}

bool ResultPrinter::WriteMachineRow(const session::TextRow &row) {
	const char delimiter = options_.format == OutputFormat::Csv ? ',' : '\t';
	for (size_t i = 0; i < row.size(); ++i) {
		if (i > 0) {
			output_ << delimiter;
		}
		if (!row[i]) {
			output_ << "\\N";
		} else if (options_.format == OutputFormat::Csv) {
			output_ << CsvCell(*row[i]);
		} else {
			output_ << TsvCell(*row[i]);
		}
	}
	output_ << '\n';
	return static_cast<bool>(output_);
}

void ResultPrinter::WriteTableBorder() {
	output_ << '+';
	for (const size_t width : tableWidths_) {
		output_ << std::string(width + 2, '-') << '+';
	}
	output_ << '\n';
}

bool ResultPrinter::WriteTableRow(const session::TextRow &row) {
	std::vector<TableCellCursor> cells;
	cells.reserve(tableWidths_.size());
	for (size_t i = 0; i < tableWidths_.size(); ++i) {
		const std::string_view raw =
		    i >= row.size() || !row[i] ? std::string_view {"NULL"} : std::string_view {*row[i]};
		cells.push_back(TableCellCursor {raw});
	}
	bool hasMoreLines = true;
	while (hasMoreLines) {
		hasMoreLines = false;
		output_ << '|';
		for (size_t column = 0; column < tableWidths_.size(); ++column) {
			const bool hasLine = HasTableCellLine(cells[column]);
			const std::string cell = hasLine ? NextTableCellLine(&cells[column], tableWidths_[column]) : std::string {};
			const size_t cellWidth = Utf8DisplayWidth(cell);
			output_ << ' ' << cell << std::string(tableWidths_[column] - std::min(tableWidths_[column], cellWidth), ' ')
			        << " |";
			hasMoreLines = hasMoreLines || HasTableCellLine(cells[column]);
		}
		output_ << '\n';
	}
	return static_cast<bool>(output_);
}

bool ResultPrinter::FlushTableSample() {
	tableWidths_.assign(columns_.size(), 2);
	size_t maxColumnWidth = options_.tableMaxColumnWidth;
	if (columns_.size() == 1 && options_.tableDisplayWidth > 4) {
		// A single text column can use the whole terminal while retaining the
		// border and padding. Multi-column tables keep the bounded layout.
		maxColumnWidth = std::max<size_t>(2, options_.tableDisplayWidth - 4);
	}
	for (size_t i = 0; i < columns_.size(); ++i) {
		tableWidths_[i] = std::min(maxColumnWidth, std::max<size_t>(2, Utf8DisplayWidth(columns_[i])));
	}
	for (const auto &row : tableSample_) {
		for (size_t i = 0; i < tableWidths_.size(); ++i) {
			const std::string raw = i >= row.size() || !row[i] ? "NULL" : *row[i];
			tableWidths_[i] = std::min(maxColumnWidth, std::max(tableWidths_[i], Utf8DisplayWidth(raw)));
		}
	}
	WriteTableBorder();
	if (options_.headers) {
		session::TextRow header;
		for (const auto &column : columns_) {
			header.emplace_back(column);
		}
		if (!WriteTableRow(header)) {
			return false;
		}
		WriteTableBorder();
	}
	tableStarted_ = true;
	for (const auto &row : tableSample_) {
		if (!WriteTableRow(row)) {
			return false;
		}
	}
	tableSample_.clear();
	tableSampleBytes_ = 0;
	return static_cast<bool>(output_);
}

bool ParseOutputFormat(const std::string &value, OutputFormat *format) {
	if (value == "table") {
		*format = OutputFormat::Table;
		return true;
	}
	if (value == "tsv") {
		*format = OutputFormat::Tsv;
		return true;
	}
	if (value == "csv") {
		*format = OutputFormat::Csv;
		return true;
	}
	return false;
}

} // namespace dbclient::repl
