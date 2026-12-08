#pragma once

#include <cstddef>
#include <string_view>

namespace dbclient::repl {

struct Utf8DisplayCodePoint {
	size_t bytes = 1;
	size_t width = 1;
};

Utf8DisplayCodePoint DecodeUtf8DisplayCodePoint(std::string_view value, size_t offset);
size_t Utf8DisplayWidth(std::string_view value);

} // namespace dbclient::repl
