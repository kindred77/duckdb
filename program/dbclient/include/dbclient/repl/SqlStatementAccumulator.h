#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace dbclient::repl {

class SqlStatementAccumulator {
public:
	std::vector<std::string> Append(std::string_view text);

	bool NeedsContinuation() const;
	const std::string &PendingText() const;
	void Clear();

private:
	enum class Mode {
		Normal,
		SingleQuoted,
		EscapedSingleQuoted,
		DollarQuoted,
		DoubleQuoted,
		BacktickQuoted,
		LineComment,
		BlockComment,
	};

	static bool IsSpace(char value);
	bool IsQuoted() const;

	std::string pending_;
	size_t scanOffset_ = 0;
	Mode mode_ = Mode::Normal;
	bool hasToken_ = false;
	size_t blockDepth_ = 0;
	std::string dollarDelimiter_;
};

} // namespace dbclient::repl
