#include "SecretReader.h"

#include <algorithm>
#include <array>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <Windows.h>
#include <conio.h>
#else
#include <sys/select.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace dbclient::repl::detail {
namespace {

bool IsUtf8Continuation(unsigned char value) {
	return (value & 0xC0) == 0x80;
}

size_t Utf8Length(unsigned char lead) {
	if (lead < 0x80)
		return 1;
	if ((lead & 0xE0) == 0xC0)
		return 2;
	if ((lead & 0xF0) == 0xE0)
		return 3;
	if ((lead & 0xF8) == 0xF0)
		return 4;
	return 1;
}

std::vector<size_t> CodePointOffsets(std::string_view value) {
	std::vector<size_t> offsets {0};
	for (size_t offset = 0; offset < value.size();) {
		const size_t expected = Utf8Length(static_cast<unsigned char>(value[offset]));
		size_t actual = 1;
		while (actual < expected && offset + actual < value.size() &&
		       IsUtf8Continuation(static_cast<unsigned char>(value[offset + actual]))) {
			++actual;
		}
		offset += actual;
		offsets.push_back(offset);
	}
	return offsets;
}

class SecretBuffer {
public:
	void Insert(std::string_view text) {
		const auto offsets = CodePointOffsets(value_);
		value_.insert(offsets[cursor_], text);
		cursor_ += CodePointOffsets(text).size() - 1;
	}

	void Left() {
		if (cursor_ > 0)
			--cursor_;
	}

	void Right() {
		if (cursor_ + 1 < CodePointOffsets(value_).size())
			++cursor_;
	}

	void Home() {
		cursor_ = 0;
	}

	void End() {
		cursor_ = CodePointOffsets(value_).size() - 1;
	}

	void Backspace() {
		if (cursor_ == 0)
			return;
		const auto offsets = CodePointOffsets(value_);
		value_.erase(offsets[cursor_ - 1], offsets[cursor_] - offsets[cursor_ - 1]);
		--cursor_;
	}

	void Delete() {
		const auto offsets = CodePointOffsets(value_);
		if (cursor_ + 1 >= offsets.size())
			return;
		value_.erase(offsets[cursor_], offsets[cursor_ + 1] - offsets[cursor_]);
	}

	bool Empty() const {
		return value_.empty();
	}

	std::string Take() {
		cursor_ = 0;
		return std::exchange(value_, {});
	}

	void Clear() {
		std::fill(value_.begin(), value_.end(), '\0');
		value_.clear();
		cursor_ = 0;
	}

private:
	std::string value_;
	size_t cursor_ = 0;
};

class TerminalMode {
public:
	TerminalMode() {
#ifdef _WIN32
		input_ = ::GetStdHandle(STD_INPUT_HANDLE);
		active_ = input_ != INVALID_HANDLE_VALUE && input_ != nullptr && ::GetConsoleMode(input_, &savedInput_) != 0;
		if (!active_)
			return;
		::SetConsoleMode(input_, savedInput_ & ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT));
		output_ = ::GetStdHandle(STD_ERROR_HANDLE);
		outputActive_ =
		    output_ != INVALID_HANDLE_VALUE && output_ != nullptr && ::GetConsoleMode(output_, &savedOutput_) != 0;
		if (outputActive_) {
			::SetConsoleMode(output_, savedOutput_ | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
		}
#else
		active_ = ::tcgetattr(STDIN_FILENO, &saved_) == 0;
		if (!active_)
			return;
		termios raw = saved_;
		raw.c_lflag &= static_cast<tcflag_t>(~(ICANON | ECHO | ISIG));
		raw.c_iflag &= static_cast<tcflag_t>(~(IXON | ICRNL));
		raw.c_cc[VMIN] = 1;
		raw.c_cc[VTIME] = 0;
		::tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
#endif
	}

	~TerminalMode() {
		if (!active_)
			return;
#ifdef _WIN32
		::SetConsoleMode(input_, savedInput_);
		if (outputActive_)
			::SetConsoleMode(output_, savedOutput_);
#else
		::tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_);
#endif
	}

private:
#ifdef _WIN32
	HANDLE input_ = INVALID_HANDLE_VALUE;
	HANDLE output_ = INVALID_HANDLE_VALUE;
	DWORD savedInput_ = 0;
	DWORD savedOutput_ = 0;
	bool outputActive_ = false;
#else
	termios saved_ {};
#endif
	bool active_ = false;
};

class PasteMode {
public:
	explicit PasteMode(std::ostream &output) : output_(output) {
		output_ << "\x1b[?2004h" << std::flush;
	}

	~PasteMode() {
		try {
			output_ << "\x1b[?2004l" << std::flush;
		} catch (...) {
		}
	}

private:
	std::ostream &output_;
};

enum class EventKind {
	Text,
	Enter,
	Interrupt,
	EofOrDelete,
	Left,
	Right,
	Home,
	End,
	Backspace,
	Delete,
	Ignore,
};

struct Event {
	EventKind kind = EventKind::Ignore;
	std::string text;
};

Event DecodeCsi(std::string_view sequence) {
	if (sequence == "C")
		return {EventKind::Right, {}};
	if (sequence == "D")
		return {EventKind::Left, {}};
	if (sequence == "H")
		return {EventKind::Home, {}};
	if (sequence == "F")
		return {EventKind::End, {}};
	if (sequence == "3~")
		return {EventKind::Delete, {}};
	return {};
}

std::string NormalizePastedNewlines(std::string value) {
	std::string normalized;
	normalized.reserve(value.size());
	for (size_t i = 0; i < value.size(); ++i) {
		if (value[i] == '\r') {
			normalized.push_back('\n');
			if (i + 1 < value.size() && value[i + 1] == '\n')
				++i;
		} else {
			normalized.push_back(value[i]);
		}
	}
	return normalized;
}

#ifdef _WIN32
bool ReadWide(wint_t *value, int timeoutMilliseconds = -1) {
	if (timeoutMilliseconds >= 0) {
		const ULONGLONG deadline = ::GetTickCount64() + static_cast<ULONGLONG>(timeoutMilliseconds);
		while (!::_kbhit()) {
			if (::GetTickCount64() >= deadline)
				return false;
			::Sleep(1);
		}
	}
	*value = ::_getwch();
	return true;
}

std::string WideToUtf8(std::wstring_view value) {
	if (value.empty())
		return {};
	const int length = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
	                                         static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
	if (length <= 0)
		return {};
	std::string result(static_cast<size_t>(length), '\0');
	::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(),
	                      length, nullptr, nullptr);
	return result;
}

Event ReadPaste() {
	constexpr std::wstring_view marker = L"\x1b[201~";
	std::wstring value;
	while (true) {
		value.push_back(static_cast<wchar_t>(::_getwch()));
		if (value.size() >= marker.size() && std::wstring_view(value).substr(value.size() - marker.size()) == marker) {
			value.resize(value.size() - marker.size());
			return {EventKind::Text, NormalizePastedNewlines(WideToUtf8(value))};
		}
	}
}

Event ReadEscape() {
	wint_t value = 0;
	if (!ReadWide(&value, 50) || value != L'[')
		return {};
	std::string sequence;
	while (sequence.size() < 16 && ReadWide(&value, 50)) {
		if (value > 0x7F)
			return {};
		sequence.push_back(static_cast<char>(value));
		if ((value >= L'A' && value <= L'Z') || value == L'~')
			break;
	}
	if (sequence == "200~")
		return ReadPaste();
	return DecodeCsi(sequence);
}

Event ReadEvent() {
	const wint_t value = ::_getwch();
	if (value == 0 || value == 0xE0) {
		switch (::_getwch()) {
		case 71:
			return {EventKind::Home, {}};
		case 75:
			return {EventKind::Left, {}};
		case 77:
			return {EventKind::Right, {}};
		case 79:
			return {EventKind::End, {}};
		case 83:
			return {EventKind::Delete, {}};
		default:
			return {};
		}
	}
	switch (value) {
	case 27:
		return ReadEscape();
	case '\r':
		return {EventKind::Enter, {}};
	case 1:
		return {EventKind::Home, {}};
	case 3:
		return {EventKind::Interrupt, {}};
	case 4:
		return {EventKind::EofOrDelete, {}};
	case 5:
		return {EventKind::End, {}};
	case 8:
		return {EventKind::Backspace, {}};
	default:
		break;
	}
	wchar_t wide[2] = {static_cast<wchar_t>(value), 0};
	int length = 1;
	if (value >= 0xD800 && value <= 0xDBFF) {
		wide[1] = static_cast<wchar_t>(::_getwch());
		length = 2;
	}
	return {EventKind::Text, WideToUtf8({wide, static_cast<size_t>(length)})};
}
#else
bool ReadByte(char *value, int timeoutMilliseconds = -1) {
	if (timeoutMilliseconds >= 0) {
		fd_set descriptors;
		FD_ZERO(&descriptors);
		FD_SET(STDIN_FILENO, &descriptors);
		timeval timeout {timeoutMilliseconds / 1000, (timeoutMilliseconds % 1000) * 1000};
		if (::select(STDIN_FILENO + 1, &descriptors, nullptr, nullptr, &timeout) <= 0)
			return false;
	}
	return ::read(STDIN_FILENO, value, 1) == 1;
}

Event ReadPaste() {
	constexpr std::string_view marker = "\x1b[201~";
	std::string value;
	char byte = 0;
	while (ReadByte(&byte)) {
		value.push_back(byte);
		if (value.size() >= marker.size() && std::string_view(value).substr(value.size() - marker.size()) == marker) {
			value.resize(value.size() - marker.size());
			break;
		}
	}
	return {EventKind::Text, NormalizePastedNewlines(std::move(value))};
}

Event ReadEscape() {
	char value = 0;
	if (!ReadByte(&value, 50) || value != '[')
		return {};
	std::string sequence;
	while (sequence.size() < 16 && ReadByte(&value, 50)) {
		sequence.push_back(value);
		if ((value >= 'A' && value <= 'Z') || value == '~')
			break;
	}
	if (sequence == "200~")
		return ReadPaste();
	return DecodeCsi(sequence);
}

Event ReadEvent() {
	char value = 0;
	if (!ReadByte(&value))
		return {EventKind::EofOrDelete, {}};
	switch (static_cast<unsigned char>(value)) {
	case '\r':
	case '\n':
		return {EventKind::Enter, {}};
	case 1:
		return {EventKind::Home, {}};
	case 3:
		return {EventKind::Interrupt, {}};
	case 4:
		return {EventKind::EofOrDelete, {}};
	case 5:
		return {EventKind::End, {}};
	case 8:
	case 127:
		return {EventKind::Backspace, {}};
	case 27:
		return ReadEscape();
	default:
		break;
	}
	std::string text(1, value);
	const size_t length = Utf8Length(static_cast<unsigned char>(value));
	for (size_t i = 1; i < length; ++i) {
		char continuation = 0;
		if (!ReadByte(&continuation, 50) || !IsUtf8Continuation(static_cast<unsigned char>(continuation)))
			break;
		text.push_back(continuation);
	}
	return {EventKind::Text, std::move(text)};
}
#endif

} // namespace

std::string ReadSecretFromTerminal(std::string_view prompt, std::ostream &output) {
	TerminalMode terminalMode;
	PasteMode pasteMode(output);
	SecretBuffer buffer;
	output << prompt << std::flush;
	while (true) {
		const Event event = ReadEvent();
		switch (event.kind) {
		case EventKind::Text:
			buffer.Insert(event.text);
			break;
		case EventKind::Left:
			buffer.Left();
			break;
		case EventKind::Right:
			buffer.Right();
			break;
		case EventKind::Home:
			buffer.Home();
			break;
		case EventKind::End:
			buffer.End();
			break;
		case EventKind::Backspace:
			buffer.Backspace();
			break;
		case EventKind::Delete:
			buffer.Delete();
			break;
		case EventKind::EofOrDelete:
			if (!buffer.Empty()) {
				buffer.Delete();
				break;
			}
			[[fallthrough]];
		case EventKind::Enter:
			output << "\r\n" << std::flush;
			return buffer.Take();
		case EventKind::Interrupt:
			buffer.Clear();
			output << "^C\r\n" << std::flush;
			return {};
		case EventKind::Ignore:
			break;
		}
	}
}

} // namespace dbclient::repl::detail
