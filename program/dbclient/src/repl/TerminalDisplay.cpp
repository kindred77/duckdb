#include "dbclient/repl/TerminalDisplay.h"

#include <cstdint>

namespace dbclient::repl {
namespace {

size_t CodePointWidth(uint32_t codePoint) {
	if (codePoint == 0x200D || (codePoint >= 0x0300 && codePoint <= 0x036F) ||
	    (codePoint >= 0x1AB0 && codePoint <= 0x1AFF) || (codePoint >= 0x1DC0 && codePoint <= 0x1DFF) ||
	    (codePoint >= 0x20D0 && codePoint <= 0x20FF) || (codePoint >= 0xFE00 && codePoint <= 0xFE0F) ||
	    (codePoint >= 0xFE20 && codePoint <= 0xFE2F) || (codePoint >= 0xE0100 && codePoint <= 0xE01EF)) {
		return 0;
	}
	const bool wide = (codePoint >= 0x1100 && codePoint <= 0x115F) || codePoint == 0x2329 || codePoint == 0x232A ||
	                  (codePoint >= 0x2E80 && codePoint <= 0xA4CF && codePoint != 0x303F) ||
	                  (codePoint >= 0xAC00 && codePoint <= 0xD7A3) || (codePoint >= 0xF900 && codePoint <= 0xFAFF) ||
	                  (codePoint >= 0xFE10 && codePoint <= 0xFE19) || (codePoint >= 0xFE30 && codePoint <= 0xFE6F) ||
	                  (codePoint >= 0xFF00 && codePoint <= 0xFF60) || (codePoint >= 0xFFE0 && codePoint <= 0xFFE6) ||
	                  (codePoint >= 0x1F300 && codePoint <= 0x1FAFF) || (codePoint >= 0x20000 && codePoint <= 0x3FFFD);
	return wide ? 2 : 1;
}

} // namespace

Utf8DisplayCodePoint DecodeUtf8DisplayCodePoint(std::string_view value, size_t offset) {
	const auto lead = static_cast<unsigned char>(value[offset]);
	if (lead < 0x80) {
		return {1, CodePointWidth(lead)};
	}
	size_t length = 0;
	uint32_t codePoint = 0;
	if ((lead & 0xE0) == 0xC0) {
		length = 2;
		codePoint = lead & 0x1F;
	} else if ((lead & 0xF0) == 0xE0) {
		length = 3;
		codePoint = lead & 0x0F;
	} else if ((lead & 0xF8) == 0xF0) {
		length = 4;
		codePoint = lead & 0x07;
	} else {
		return {1, 1};
	}
	if (offset + length > value.size()) {
		return {1, 1};
	}
	for (size_t i = 1; i < length; ++i) {
		const auto byte = static_cast<unsigned char>(value[offset + i]);
		if ((byte & 0xC0) != 0x80) {
			return {1, 1};
		}
		codePoint = (codePoint << 6) | (byte & 0x3F);
	}
	return {length, CodePointWidth(codePoint)};
}

size_t Utf8DisplayWidth(std::string_view value) {
	size_t width = 0;
	for (size_t i = 0; i < value.size();) {
		const auto codePoint = DecodeUtf8DisplayCodePoint(value, i);
		width += codePoint.width;
		i += codePoint.bytes;
	}
	return width;
}

} // namespace dbclient::repl
