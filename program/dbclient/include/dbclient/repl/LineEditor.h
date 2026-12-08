#pragma once

#include <iosfwd>
#include <memory>
#include <string>

namespace dbclient::repl {

struct Prompt {
	std::string text;
	bool continuation = false;
};

struct LineEvent {
	enum class Kind {
		Sql,
		MetaCommand,
		Interrupt,
		EndOfInput,
		Error,
	};

	Kind kind = Kind::Sql;
	std::string text;
};

class LineEditor {
public:
	virtual ~LineEditor() = default;
	virtual LineEvent Read(const Prompt &prompt) = 0;
	virtual std::string ReadSecret(const Prompt &prompt) = 0;
};

std::unique_ptr<LineEditor> CreateLineEditor(bool terminal, std::istream &input, std::ostream &output);

} // namespace dbclient::repl
