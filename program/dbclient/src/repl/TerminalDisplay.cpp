#include "dbclient/repl/TerminalDisplay.h"
#include "utf8proc.hpp"
#include <algorithm>

namespace dbclient::repl {
Utf8DisplayCodePoint DecodeUtf8DisplayCodePoint(std::string_view value, size_t offset) {
	if (offset >= value.size())
		return {0, 0};
	// Table output renders each of these controls as one literal space.
	if (value[offset] == '\r' || value[offset] == '\n' || value[offset] == '\t')
		return {1, 1};
	utf8proc_int32_t codepoint;
	const auto available = static_cast<utf8proc_ssize_t>(std::min<size_t>(4, value.size() - offset));
	const auto bytes = duckdb::utf8proc_iterate(reinterpret_cast<const utf8proc_uint8_t *>(value.data() + offset),
	                                            available, &codepoint);
	if (bytes < 0)
		return {1, 1};
	return {static_cast<size_t>(bytes), static_cast<size_t>(std::max(0, duckdb::utf8proc_charwidth(codepoint)))};
}
size_t Utf8DisplayWidth(std::string_view value) {
	size_t width = 0;
	for (size_t offset = 0; offset < value.size();) {
		const auto point = DecodeUtf8DisplayCodePoint(value, offset);
		width += point.width;
		offset += point.bytes;
	}
	return width;
}
} // namespace dbclient::repl
