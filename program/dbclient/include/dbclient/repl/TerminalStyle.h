#pragma once

#include <ostream>
#include <string>
#include <string_view>

namespace dbclient::repl {
enum class ColorMode { Auto, Always, Never };
enum class TextRole { Result, Accent, Summary, Warning, Error };

bool ParseColorMode(std::string_view text, ColorMode *mode);
bool ShouldUseColor(ColorMode mode, bool terminal, bool supported, bool noColor, bool dumbTerminal);
std::string_view StyleCode(TextRole role);
std::string StyledText(std::string_view text, TextRole role, bool enabled);
std::string DatabasePrompt(std::string_view database, bool color);

// Owns only output-mode changes. Input modes and mouse reporting are untouched.
class TerminalColors {
public:
	explicit TerminalColors(ColorMode mode);
	~TerminalColors();
	TerminalColors(const TerminalColors &) = delete;
	TerminalColors &operator=(const TerminalColors &) = delete;
	bool Output() const {
		return output_;
	}
	bool Diagnostics() const {
		return diagnostics_;
	}

private:
	bool output_ = false;
	bool diagnostics_ = false;
#ifdef _WIN32
	void *handles_[2] {};
	unsigned long modes_[2] {};
	bool changed_[2] {};
#endif
};

class ScopedTextStyle {
public:
	ScopedTextStyle(std::ostream &stream, bool enabled, TextRole role) : stream_(stream), enabled_(enabled) {
		if (enabled_)
			stream_ << StyleCode(role);
	}
	~ScopedTextStyle() noexcept {
		if (enabled_) {
			try {
				stream_ << "\x1b[0m";
			} catch (...) {
			}
		}
	}
	ScopedTextStyle(const ScopedTextStyle &) = delete;
	ScopedTextStyle &operator=(const ScopedTextStyle &) = delete;

private:
	std::ostream &stream_;
	bool enabled_;
};
} // namespace dbclient::repl
