#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace duckdb {
namespace rocks_storage {
class VerifiedBasePages;
namespace synopsis {
std::array<uint8_t, 32> Digest(std::string_view bytes);
bool VerifyPayload(VerifiedBasePages &cache, std::string_view payload, const std::array<uint8_t, 32> &expected);
} // namespace synopsis
} // namespace rocks_storage
} // namespace duckdb
