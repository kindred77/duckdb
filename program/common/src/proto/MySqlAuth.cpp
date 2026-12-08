#include "common/proto/MySqlAuth.h"

#include "mbedtls/sha1.h"
#include <stdexcept>

namespace dbserver {
namespace proto {

std::array<uint8_t, 20> Sha1(const uint8_t *data, size_t size) {
	std::array<uint8_t, 20> digest;
	if (mbedtls_sha1(data, size, digest.data()) != 0) {
		throw std::runtime_error("SHA-1 failed");
	}
	return digest;
}

std::array<uint8_t, 20> Sha1(const std::string &data) {
	return Sha1(reinterpret_cast<const uint8_t *>(data.data()), data.size());
}

std::array<uint8_t, 20> StoredHashForPassword(const std::string &password) {
	return Sha1(Sha1(password).data(), 20);
}

std::array<uint8_t, 20> ComputeNativeToken(const std::string &password, const std::string &scramble20) {
	const auto stage1 = Sha1(password);
	const auto stage2 = Sha1(stage1.data(), stage1.size());
	std::string combined = scramble20;
	combined.append(reinterpret_cast<const char *>(stage2.data()), stage2.size());
	const auto scrambleHash = Sha1(combined);

	std::array<uint8_t, 20> token;
	for (size_t i = 0; i < 20; ++i) {
		token[i] = static_cast<uint8_t>(stage1[i] ^ scrambleHash[i]);
	}
	return token;
}

bool VerifyNativePasswordHash(const std::array<uint8_t, 20> &storedHash, const std::string &scramble20,
                              const std::string &authResponse) {
	if (scramble20.size() != 20) {
		return false;
	}
	if (authResponse.empty()) {
		const auto emptyHash = StoredHashForPassword("");
		uint8_t diff = 0;
		for (size_t i = 0; i < storedHash.size(); ++i) {
			diff |= static_cast<uint8_t>(storedHash[i] ^ emptyHash[i]);
		}
		return diff == 0;
	}
	if (scramble20.size() != 20 || authResponse.size() != 20) {
		return false;
	}

	std::string combined = scramble20;
	combined.append(reinterpret_cast<const char *>(storedHash.data()), storedHash.size());
	const auto scrambleHash = Sha1(combined);
	std::array<uint8_t, 20> recoveredStage1;
	for (size_t i = 0; i < recoveredStage1.size(); ++i) {
		recoveredStage1[i] = static_cast<uint8_t>(static_cast<uint8_t>(authResponse[i]) ^ scrambleHash[i]);
	}
	const auto candidate = Sha1(recoveredStage1.data(), recoveredStage1.size());
	uint8_t diff = 0;
	for (size_t i = 0; i < storedHash.size(); ++i) {
		diff |= static_cast<uint8_t>(candidate[i] ^ storedHash[i]);
	}
	return diff == 0;
}

bool VerifyNativePassword(const std::string &password, const std::string &scramble20, const std::string &authResponse) {
	return VerifyNativePasswordHash(StoredHashForPassword(password), scramble20, authResponse);
}

} // namespace proto
} // namespace dbserver
