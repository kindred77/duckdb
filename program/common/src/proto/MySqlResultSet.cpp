#include "common/proto/MySqlResultSet.h"

#include "common/proto/MySqlPacket.h"

namespace dbserver {
namespace proto {

namespace {

void AppendUint16LE(uint16_t value, std::vector<uint8_t> *out) {
	out->push_back(static_cast<uint8_t>(value & 0xFF));
	out->push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
}

void AppendUint32LE(uint32_t value, std::vector<uint8_t> *out) {
	for (int i = 0; i < 4; ++i) {
		out->push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFF));
	}
}

} // namespace

void BuildColumnCountPayload(size_t columnCount, std::vector<uint8_t> *out) {
	out->clear();
	AppendLenencInt(columnCount, out);
}

void BuildColumnDefinitionPayload(const ColumnDefinition &column, std::vector<uint8_t> *out) {
	out->clear();
	AppendLenencString("def", out);         // catalog
	AppendLenencString(column.schema, out); // schema
	AppendLenencString(column.table, out);  // table
	AppendLenencString("", out);            // org_table
	AppendLenencString(column.name, out);   // name
	AppendLenencString("", out);            // org_name
	out->push_back(0x0C);                   // 固定字段长度
	AppendUint16LE(column.charset, out);
	AppendUint32LE(column.columnLength, out);
	out->push_back(static_cast<uint8_t>(column.type));
	AppendUint16LE(column.flags, out);
	out->push_back(column.decimals);
	out->push_back(0x00); // filler
	out->push_back(0x00);
}

void BuildTextRowPayload(const std::vector<std::optional<std::string>> &row, std::vector<uint8_t> *out) {
	out->clear();
	for (const auto &value : row) {
		if (!value) {
			out->push_back(0xFB); // NULL
		} else {
			AppendLenencString(*value, out);
		}
	}
}

void BuildEofPayload(uint16_t warnings, uint16_t statusFlags, bool deprecateEof, std::vector<uint8_t> *out) {
	out->clear();
	if (deprecateEof) {
		// 现代驱动默认 DEPRECATE_EOF：EOF 用 OK 形态（头 0xfe，区别于 0x00）。
		out->push_back(0xFE);
		out->push_back(0x00); // affected rows
		out->push_back(0x00); // last insert id
		AppendUint16LE(statusFlags, out);
		AppendUint16LE(warnings, out);
	} else {
		out->push_back(0xFE);
		AppendUint16LE(warnings, out);
		AppendUint16LE(statusFlags, out);
	}
}

void BuildOkPayload(uint64_t affectedRows, uint64_t lastInsertId, uint16_t statusFlags, uint16_t warnings,
                    const std::string &info, std::vector<uint8_t> *out) {
	out->clear();
	out->push_back(0x00);
	AppendLenencInt(affectedRows, out);
	AppendLenencInt(lastInsertId, out);
	AppendUint16LE(statusFlags, out);
	AppendUint16LE(warnings, out);
	if (!info.empty()) {
		out->insert(out->end(), info.begin(), info.end());
	}
}

bool ParseOkPayload(const std::vector<uint8_t> &payload, OkPacket *out) {
	if (payload.empty() || (payload[0] != 0x00 && payload[0] != 0xFE)) {
		return false;
	}
	size_t offset = 1;
	OkPacket ok;
	if (!ReadLenencInt(payload, &offset, &ok.affectedRows) || !ReadLenencInt(payload, &offset, &ok.lastInsertId) ||
	    !ReadUint16LE(payload, &offset, &ok.statusFlags) || !ReadUint16LE(payload, &offset, &ok.warnings)) {
		return false;
	}
	if (offset < payload.size()) {
		ok.info.assign(reinterpret_cast<const char *>(payload.data() + offset), payload.size() - offset);
	}
	*out = std::move(ok);
	return true;
}

bool ParseColumnDefinitionPayload(const std::vector<uint8_t> &payload, ColumnDefinition *out) {
	size_t offset = 0;
	std::string catalog, orgTable, orgName;
	if (!ReadLenencString(payload, &offset, &catalog) || !ReadLenencString(payload, &offset, &out->schema) ||
	    !ReadLenencString(payload, &offset, &out->table) || !ReadLenencString(payload, &offset, &orgTable) ||
	    !ReadLenencString(payload, &offset, &out->name) || !ReadLenencString(payload, &offset, &orgName)) {
		return false;
	}
	if (offset >= payload.size() || payload[offset++] != 0x0C) {
		return false;
	}
	if (!ReadUint16LE(payload, &offset, &out->charset) || !ReadUint32LE(payload, &offset, &out->columnLength)) {
		return false;
	}
	if (offset >= payload.size()) {
		return false;
	}
	out->type = static_cast<MySqlType>(payload[offset++]);
	if (!ReadUint16LE(payload, &offset, &out->flags)) {
		return false;
	}
	if (offset >= payload.size()) {
		return false;
	}
	out->decimals = payload[offset++];
	return true;
}

bool ParseTextRowPayload(const std::vector<uint8_t> &payload, size_t columnCount,
                         std::vector<std::optional<std::string>> *out) {
	size_t offset = 0;
	out->clear();
	if (columnCount > payload.size()) {
		return false;
	}
	out->reserve(columnCount);
	for (size_t i = 0; i < columnCount; ++i) {
		if (offset >= payload.size()) {
			return false;
		}
		if (payload[offset] == 0xFB) {
			++offset;
			out->push_back(std::nullopt);
			continue;
		}
		std::string value;
		if (!ReadLenencString(payload, &offset, &value)) {
			return false;
		}
		out->push_back(std::move(value));
	}
	return offset == payload.size();
}

bool ParseEofPayload(const std::vector<uint8_t> &payload, uint16_t *warnings, uint16_t *statusFlags) {
	if (payload.empty() || payload[0] != 0xFE) {
		return false;
	}
	size_t offset = 1;
	// DEPRECATE_EOF 的 OK 形态：affected_rows=0x00、last_insert_id=0x00。
	if (payload.size() >= 7 && payload[1] == 0x00 && payload[2] == 0x00) {
		offset += 2;
		if (!ReadUint16LE(payload, &offset, statusFlags) || !ReadUint16LE(payload, &offset, warnings)) {
			return false;
		}
		return true;
	}
	if (!ReadUint16LE(payload, &offset, warnings) || !ReadUint16LE(payload, &offset, statusFlags)) {
		return false;
	}
	return true;
}

} // namespace proto
} // namespace dbserver
