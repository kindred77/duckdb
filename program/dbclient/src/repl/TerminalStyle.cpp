#include "dbclient/repl/TerminalStyle.h"

#include <cstdlib>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace dbclient::repl {
bool ParseColorMode(std::string_view text, ColorMode *mode) {
	if (text == "auto")
		*mode = ColorMode::Auto;
	else if (text == "always")
		*mode = ColorMode::Always;
	else if (text == "never")
		*mode = ColorMode::Never;
	else
		return false;
	return true;
}

bool ShouldUseColor(ColorMode mode, bool terminal, bool supported, bool noColor, bool dumbTerminal) {
	// Even explicit color never contaminates redirected machine output.
	return terminal && supported && mode != ColorMode::Never &&
	       (mode == ColorMode::Always || (!noColor && !dumbTerminal));
}

std::string_view StyleCode(TextRole role) {
	switch (role) {
	case TextRole::Result:
		return "\x1b[32m";
	case TextRole::Accent:
		return "\x1b[36m";
	case TextRole::Summary:
		return "\x1b[90m";
	case TextRole::Warning:
		return "\x1b[33m";
	case TextRole::Error:
		return "\x1b[31m";
	}
	return {};
}

std::string StyledText(std::string_view text, TextRole role, bool enabled) {
	return enabled ? std::string(StyleCode(role)) + std::string(text) + "\x1b[0m" : std::string(text);
}

std::string DatabasePrompt(std::string_view database, bool color) {
	std::string text = "YiHu(";
	if (database.empty())
		text += "default";
	else
		for (const unsigned char c : database) {
			// Database identifiers are server-provided text, never terminal commands.
			text += c < 0x20 || c == 0x7f ? '?' : static_cast<char>(c);
		}
	text += ")> ";
	return StyledText(text, TextRole::Accent, color);
}

TerminalColors::TerminalColors(ColorMode mode) {
	const char *noColor = std::getenv("NO_COLOR");
	const char *term = std::getenv("TERM");
	const bool disabled = noColor && *noColor;
	const bool dumb = term && std::string_view(term) == "dumb";
	for (int index = 0; index < 2; ++index) {
#ifdef _WIN32
		const bool terminal = _isatty(index + 1) != 0;
		bool supported = false;
		HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(index + 1));
		DWORD original = 0;
		if (terminal && GetConsoleMode(handle, &original) && ShouldUseColor(mode, true, true, disabled, dumb)) {
			supported = SetConsoleMode(handle, original | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
			handles_[index] = handle;
			modes_[index] = original;
			changed_[index] = supported;
		}
#else
		const bool terminal = isatty(index + 1) != 0;
		const bool supported = true;
#endif
		const bool enabled = ShouldUseColor(mode, terminal, supported, disabled, dumb);
		(index == 0 ? output_ : diagnostics_) = enabled;
	}
}

TerminalColors::~TerminalColors() {
#ifdef _WIN32
	for (int index = 1; index >= 0; --index)
		if (changed_[index])
			SetConsoleMode(handles_[index], modes_[index]);
#endif
}
} // namespace dbclient::repl
