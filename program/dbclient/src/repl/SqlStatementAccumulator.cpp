#include "dbclient/repl/SqlStatementAccumulator.h"

#include <utility>
#include <cctype>

namespace dbclient::repl {

bool SqlStatementAccumulator::IsSpace(char value) {
	return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\f' || value == '\v';
}

bool SqlStatementAccumulator::IsQuoted() const {
	return mode_ == Mode::SingleQuoted || mode_ == Mode::EscapedSingleQuoted || mode_ == Mode::DoubleQuoted ||
	       mode_ == Mode::BacktickQuoted;
}

std::vector<std::string> SqlStatementAccumulator::Append(std::string_view text) {
	pending_.append(text);
	std::vector<std::string> statements;
	size_t offset = scanOffset_;
	size_t consumed = 0;

	while (offset < pending_.size()) {
		const char value = pending_[offset];
		if (mode_ == Mode::LineComment) {
			++offset;
			if (value == '\n' || value == '\r') {
				mode_ = Mode::Normal;
			}
			continue;
		}
		if (mode_ == Mode::DollarQuoted) {
			if (value == '$') {
				const auto remaining = pending_.size() - offset;
				const auto count = (std::min)(remaining, dollarDelimiter_.size());
				if (pending_.compare(offset, count, dollarDelimiter_, 0, count) == 0) {
					if (remaining < dollarDelimiter_.size())
						break;
					offset += dollarDelimiter_.size();
					mode_ = Mode::Normal;
					continue;
				}
			}
			++offset;
			continue;
		}
		if (mode_ == Mode::BlockComment) {
			if ((value == '*' || value == '/') && offset + 1 == pending_.size())
				break;
			if (value == '/' && pending_[offset + 1] == '*') {
				++blockDepth_;
				offset += 2;
			} else if (value == '*' && pending_[offset + 1] == '/') {
				offset += 2;
				if (--blockDepth_ == 0)
					mode_ = Mode::Normal;
			} else
				++offset;
			continue;
		}
		if (IsQuoted()) {
			const char quote = (mode_ == Mode::SingleQuoted || mode_ == Mode::EscapedSingleQuoted) ? '\''
			                   : mode_ == Mode::DoubleQuoted                                       ? '"'
			                                                                                       : '`';
			if (value == '\\' && mode_ == Mode::EscapedSingleQuoted) {
				if (offset + 1 == pending_.size()) {
					break;
				}
				offset += 2;
				continue;
			}
			if (value != quote) {
				++offset;
				continue;
			}
			if (offset + 1 == pending_.size()) {
				break;
			}
			if (pending_[offset + 1] == quote) {
				offset += 2;
				continue;
			}
			++offset;
			mode_ = Mode::Normal;
			continue;
		}

		if ((value == '-' || value == '/') && offset + 1 == pending_.size()) {
			break;
		}
		if (value == '-' && pending_[offset + 1] == '-') {
			offset += 2;
			mode_ = Mode::LineComment;
			continue;
		}
		if (value == '/' && pending_[offset + 1] == '*') {
			offset += 2;
			mode_ = Mode::BlockComment;
			blockDepth_ = 1;
			continue;
		}
		// Dollar tags and E-strings follow the native lexer. SQL bytes are never rewritten.
		const auto identifier = [](char byte) {
			auto c = static_cast<unsigned char>(byte);
			return std::isalnum(c) || c == '_' || c >= 128 || c == '$';
		};
		if (value == '$' && (offset == 0 || !identifier(pending_[offset - 1]))) {
			size_t end = offset + 1;
			while (end < pending_.size() && (std::isalnum(static_cast<unsigned char>(pending_[end])) ||
			                                 pending_[end] == '_' || static_cast<unsigned char>(pending_[end]) >= 128))
				++end;
			if (end == pending_.size())
				break;
			if (pending_[end] == '$' &&
			    (end == offset + 1 || !std::isdigit(static_cast<unsigned char>(pending_[offset + 1])))) {
				dollarDelimiter_ = pending_.substr(offset, end - offset + 1);
				offset = end + 1;
				mode_ = Mode::DollarQuoted;
				hasToken_ = true;
				continue;
			}
		}
		if (value == '\'' || value == '"' || value == '`') {
			hasToken_ = true;
			mode_ = value == '\'' ? Mode::SingleQuoted : value == '"' ? Mode::DoubleQuoted : Mode::BacktickQuoted;
			if (value == '\'' && offset > 0 && (pending_[offset - 1] == 'e' || pending_[offset - 1] == 'E') &&
			    (offset < 2 || !identifier(pending_[offset - 2])))
				mode_ = Mode::EscapedSingleQuoted;
			++offset;
			continue;
		}
		if (value == ';') {
			const size_t statementEnd = offset + 1;
			if (hasToken_) {
				statements.push_back(pending_.substr(consumed, statementEnd - consumed));
			}
			consumed = statementEnd;
			offset = statementEnd;
			hasToken_ = false;
			continue;
		}
		if (!IsSpace(value)) {
			hasToken_ = true;
		}
		++offset;
	}

	if (consumed > 0) {
		pending_.erase(0, consumed);
		offset -= consumed;
	}
	scanOffset_ = offset;
	return statements;
}

bool SqlStatementAccumulator::NeedsContinuation() const {
	return hasToken_ || mode_ == Mode::BlockComment || mode_ == Mode::DollarQuoted || IsQuoted();
}

const std::string &SqlStatementAccumulator::PendingText() const {
	return pending_;
}

void SqlStatementAccumulator::Clear() {
	pending_.clear();
	scanOffset_ = 0;
	mode_ = Mode::Normal;
	hasToken_ = false;
	blockDepth_ = 0;
	dollarDelimiter_.clear();
}

} // namespace dbclient::repl
