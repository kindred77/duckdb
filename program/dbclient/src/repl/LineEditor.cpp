#include "dbclient/repl/LineEditor.h"

#include <iostream>
#include <istream>
#include <ostream>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <replxx.hxx>

#include "SecretReader.h"

namespace dbclient::repl {
namespace {

constexpr int kMaxHistoryEntries = 1000;

LineEvent AcceptedEvent(std::string text, const Prompt &prompt) {
	const size_t first = text.find_first_not_of(" \t\r\n");
	const bool meta = !prompt.continuation && first != std::string::npos && text[first] == '.';
	return {meta ? LineEvent::Kind::MetaCommand : LineEvent::Kind::Sql, std::move(text)};
}

class StreamLineEditor final : public LineEditor {
public:
	explicit StreamLineEditor(std::istream &input) : input_(input) {
	}

	LineEvent Read(const Prompt &prompt) override {
		std::string line;
		if (!std::getline(input_, line)) {
			return {LineEvent::Kind::EndOfInput, {}};
		}
		return AcceptedEvent(std::move(line), prompt);
	}

	std::string ReadSecret(const Prompt &) override {
		throw std::runtime_error("password input requires an interactive terminal");
	}

private:
	std::istream &input_;
};

class BracketedPasteScope {
public:
	explicit BracketedPasteScope(replxx::Replxx &editor) : editor_(editor) {
		editor_.enable_bracketed_paste();
	}

	~BracketedPasteScope() {
		try {
			editor_.disable_bracketed_paste();
		} catch (...) {
		}
	}

private:
	replxx::Replxx &editor_;
};

class ReplxxLineEditor final : public LineEditor {
public:
	ReplxxLineEditor() : editor_(std::cin, std::cerr, 0, 2, 2) {
		editor_.set_max_history_size(kMaxHistoryEntries);
		editor_.bind_key(replxx::Replxx::KEY::TAB,
		                 [this](char32_t) { return editor_.invoke(replxx::Replxx::ACTION::INSERT_CHARACTER, U'\t'); });
		editor_.bind_key(replxx::Replxx::KEY::control('R'), [this](char32_t key) {
			return editor_.invoke(replxx::Replxx::ACTION::HISTORY_SEEDED_INCREMENTAL_SEARCH, key);
		});
		const auto interrupt = [this](char32_t key) {
			outcome_ = Outcome::Interrupt;
			return editor_.invoke(replxx::Replxx::ACTION::ABORT_LINE, key);
		};
		editor_.bind_key(replxx::Replxx::KEY::control('C'), interrupt);
		editor_.bind_key(replxx::Replxx::KEY::ABORT, interrupt);
		editor_.bind_key(replxx::Replxx::KEY::control('D'), [this](char32_t key) {
			const char *text = editor_.get_state().text();
			if (text == nullptr || *text == '\0')
				outcome_ = Outcome::Eof;
			return editor_.invoke(replxx::Replxx::ACTION::SEND_EOF, key);
		});
	}

	LineEvent Read(const Prompt &prompt) override {
		outcome_ = Outcome::None;
		BracketedPasteScope paste(editor_);
		const char *line = editor_.input(prompt.text);
		if (line == nullptr) {
			if (outcome_ == Outcome::Interrupt)
				return {LineEvent::Kind::Interrupt, {}};
			if (outcome_ == Outcome::Eof)
				return {LineEvent::Kind::EndOfInput, {}};
			return {LineEvent::Kind::Error, {}};
		}

		std::string accepted(line);
		if (!accepted.empty() && accepted != lastHistoryEntry_) {
			editor_.history_add(accepted);
			lastHistoryEntry_ = accepted;
		}
		return AcceptedEvent(std::move(accepted), prompt);
	}

	std::string ReadSecret(const Prompt &prompt) override {
		return detail::ReadSecretFromTerminal(prompt.text, std::cerr);
	}

private:
	enum class Outcome {
		None,
		Interrupt,
		Eof,
	};

	replxx::Replxx editor_;
	Outcome outcome_ = Outcome::None;
	std::string lastHistoryEntry_;
};

} // namespace

std::unique_ptr<LineEditor> CreateLineEditor(bool terminal, std::istream &input, std::ostream &output) {
	if (!terminal)
		return std::make_unique<StreamLineEditor>(input);
	if (&input != &std::cin || &output != &std::cerr) {
		throw std::invalid_argument("terminal line editor requires standard input and standard error");
	}
	return std::make_unique<ReplxxLineEditor>();
}

} // namespace dbclient::repl
