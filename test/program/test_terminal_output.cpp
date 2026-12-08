#include "catch.hpp"
#include "dbclient/repl/ResultPrinter.h"
#include "dbclient/repl/SqlStatementAccumulator.h"
#include "dbclient/repl/TerminalStyle.h"
#include "dbclient/repl/LineEditor.h"
#include "dbclient/repl/QueryMonitor.h"
#include "dbclient/repl/TerminalDisplay.h"
#include <sstream>

using namespace dbclient;

TEST_CASE("MySQL terminal Unicode widths use complete Unicode data and reject overlong UTF8", "[mysql_terminal]") {
	REQUIRE(repl::Utf8DisplayWidth("a\xD6\xB0") == 1); // Hebrew combining mark U+05B0
	REQUIRE(repl::Utf8DisplayWidth("\xE4\xB8\xAD") == 2);
	REQUIRE(repl::DecodeUtf8DisplayCodePoint("\xC0\xAF", 0).bytes == 1);
	REQUIRE(repl::Utf8DisplayWidth("\r\n\t") == 3); // Table rendering substitutes one space per control.
}

TEST_CASE("MySQL table safely wraps wide characters after a narrow sample", "[mysql_terminal]") {
	std::ostringstream output, errors;
	repl::PrinterOptions options;
	options.tableSampleRows = 1;
	repl::ResultPrinter printer(output, errors, options);
	std::vector<dbserver::proto::ColumnDefinition> columns(1);
	columns[0].name = "v";
	printer.OnResultSetBegin(0, columns);
	std::vector<session::TextRow> narrow {{std::string("a")}}, wide {{std::string("\xE4\xB8\xAD")}};
	printer.OnRowBatch(0, narrow);
	REQUIRE_NOTHROW(printer.OnRowBatch(0, wide));
	printer.OnResultSetEnd(0, {2, 0, 0});
	REQUIRE(output.str().find("\xE4\xB8\xAD") != std::string::npos);
}

TEST_CASE("MySQL terminal CSV and TSV preserve NULL empty quote and newline bytes", "[mysql_terminal]") {
	for (auto format : {repl::OutputFormat::Csv, repl::OutputFormat::Tsv}) {
		std::ostringstream output, errors;
		repl::PrinterOptions options;
		options.format = format;
		repl::ResultPrinter printer(output, errors, options);
		std::vector<dbserver::proto::ColumnDefinition> columns(2);
		columns[0].name = "left";
		columns[1].name = "right";
		std::vector<session::TextRow> rows {{std::string("a,b\t"), std::nullopt},
		                                    {std::string(), std::string("a\"b\n")}};
		printer.OnResultSetBegin(0, columns);
		REQUIRE(printer.OnRowBatch(0, rows) == session::RowBatchAction::Continue);
		printer.OnResultSetEnd(0, {2, 0, 0});
		if (format == repl::OutputFormat::Csv)
			REQUIRE(output.str() == "\"left\",\"right\"\n\"a,b\t\",\\N\n\"\",\"a\"\"b\n\"\n");
		else
			REQUIRE(output.str() == "left\tright\na,b\\t\t\\N\n\ta\"b\\n\n");
		REQUIRE(errors.str() == "2 rows\n");
		REQUIRE(output.str().find('\x1b') == std::string::npos);
	}
}

TEST_CASE("MySQL terminal color policy respects non TTY and NO_COLOR", "[mysql_terminal]") {
	REQUIRE_FALSE(repl::ShouldUseColor(repl::ColorMode::Always, false, true, false, false));
	REQUIRE_FALSE(repl::ShouldUseColor(repl::ColorMode::Auto, true, true, true, false));
}

TEST_CASE("MySQL terminal SQL boundaries use native literal and nested comment semantics", "[mysql_terminal]") {
	for (const std::string &sql :
	     {std::string("SELECT '\\'; SELECT 2;"), std::string("SELECT $tag$a;b$tag$; SELECT 2;"),
	      std::string("SELECT 1 /* outer /* nested */ ; still comment */; SELECT 2;")}) {
		repl::SqlStatementAccumulator accumulator;
		auto statements = accumulator.Append(sql);
		REQUIRE(statements.size() == 2);
		REQUIRE_FALSE(accumulator.NeedsContinuation());
	}
}

TEST_CASE("MySQL terminal SQL boundaries survive every paste fragment boundary", "[mysql_terminal]") {
	const std::string sql = "SELECT E'a\\';b'; SELECT $tag$a;b$tag$ /* /* nested */ ; outer */; SELECT '\\';";
	for (size_t cut = 0; cut <= sql.size(); ++cut) {
		repl::SqlStatementAccumulator accumulator;
		auto statements = accumulator.Append(std::string_view(sql).substr(0, cut));
		auto tail = accumulator.Append(std::string_view(sql).substr(cut));
		statements.insert(statements.end(), tail.begin(), tail.end());
		REQUIRE(statements.size() == 3);
		std::string combined;
		for (auto &statement : statements)
			combined += statement;
		REQUIRE(combined == sql);
		REQUIRE_FALSE(accumulator.NeedsContinuation());
	}
}

TEST_CASE("MySQL stream editor preserves UTF8 and never accepts redirected secrets", "[mysql_terminal]") {
	std::istringstream input("SELECT '\xE4\xB8\xAD\xE6\x96\x87';\n.quit\n");
	std::ostringstream output;
	auto editor = repl::CreateLineEditor(false, input, output);
	auto first = editor->Read({"prompt> ", false});
	REQUIRE(first.kind == repl::LineEvent::Kind::Sql);
	REQUIRE(first.text == "SELECT '\xE4\xB8\xAD\xE6\x96\x87';");
	REQUIRE_THROWS(editor->ReadSecret({"Password: ", false}));
	REQUIRE(editor->Read({"prompt> ", false}).kind == repl::LineEvent::Kind::MetaCommand);
	REQUIRE(editor->Read({"prompt> ", false}).kind == repl::LineEvent::Kind::EndOfInput);
	REQUIRE(output.str().empty());
}

TEST_CASE("MySQL table output flushes its bounded sample before result end", "[mysql_terminal]") {
	std::ostringstream output, errors;
	repl::PrinterOptions options;
	options.tableSampleRows = 2;
	options.tableSampleBytes = 8;
	repl::ResultPrinter printer(output, errors, options);
	std::vector<dbserver::proto::ColumnDefinition> columns(1);
	columns[0].name = "v";
	printer.OnResultSetBegin(0, columns);
	std::vector<session::TextRow> rows {{std::string("one")}};
	printer.OnRowBatch(0, rows);
	REQUIRE(output.str().empty());
	printer.OnRowBatch(0, rows);
	REQUIRE(output.str().find("one") != std::string::npos);
	const auto initial = output.str().size();
	printer.OnRowBatch(0, rows);
	REQUIRE(output.str().size() > initial);
	printer.OnResultSetEnd(0, {3, 0, 0});
	REQUIRE(errors.str() == "3 rows\n");
}

TEST_CASE("MySQL progress distinguishes estimates from query completion", "[mysql_terminal]") {
	repl::QueryProgressView view;
	REQUIRE(repl::ClassifyProgress(view) == repl::ProgressMode::Indeterminate);
	view.progressPercent = 25;
	REQUIRE(repl::ClassifyProgress(view) == repl::ProgressMode::Determinate);
	REQUIRE(repl::FormatProgressDetails(view, 100).find("estimated 25.0%") != std::string::npos);
	view.progressPercent = 100;
	REQUIRE(repl::ClassifyProgress(view) == repl::ProgressMode::Finalizing);
	REQUIRE(repl::FormatProgressDetails(view, 100).find("finalizing") != std::string::npos);
}
