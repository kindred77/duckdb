#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace dbserver {
namespace proto {

std::array<uint8_t, 20> Sha1(const uint8_t *data, size_t size);
std::array<uint8_t, 20> Sha1(const std::string &data);

// SHA1(SHA1(password))，即 mysql.user 的 authentication_string（native 形态）。
std::array<uint8_t, 20> StoredHashForPassword(const std::string &password);

// 客户端应发的 auth token（SHA1(password) ⊕ SHA1(scramble || SHA1(SHA1(password)))）。
std::array<uint8_t, 20> ComputeNativeToken(const std::string &password, const std::string &scramble20);

// 直接以配置/catalog 保存的 stage-2 hash 校验客户端响应；认证层不需要
// 持有可还原的明文密码。scramble20 必须为握手下发的 20 字节。
bool VerifyNativePasswordHash(const std::array<uint8_t, 20> &storedHash, const std::string &scramble20,
                              const std::string &authResponse);

// 明文密码派生入口：只负责派生 stored hash，统一走上面的校验实现。
bool VerifyNativePassword(const std::string &password, const std::string &scramble20, const std::string &authResponse);

} // namespace proto
} // namespace dbserver
