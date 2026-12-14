#include "duckdb/common/encryption_state.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/settings.hpp"
#include "mbedtls_wrapper.hpp"

#ifdef _WIN32
#include "duckdb/common/windows.hpp"
#include <bcrypt.h>
#include <array>
#endif

namespace duckdb {

#if defined(_WIN32) && defined(BCRYPT_SHA256_ALG_HANDLE)
namespace {
class WindowsSHA256Util final : public EncryptionUtil {
public:
	WindowsSHA256Util() {
		ULONG bytes = 0, actual = 0;
		if (BCryptGetProperty(BCRYPT_SHA256_ALG_HANDLE, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&bytes),
		                      sizeof(bytes), &actual, 0) < 0 ||
		    actual != sizeof(bytes) || bytes == 0 || bytes > WORKSPACE_BYTES) {
			return;
		}
		if (BCryptGetProperty(BCRYPT_SHA256_ALG_HANDLE, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&bytes),
		                      sizeof(bytes), &actual, 0) < 0 ||
		    actual != sizeof(bytes) || bytes != CryptoHash::GetDigestSize(CryptoHashFunction::SHA256)) {
			return;
		}
		const auto module = GetModuleHandleW(L"bcrypt.dll");
		if (module) {
			hash_buffer = reinterpret_cast<HashBufferFunction>(GetProcAddress(module, "BCryptHash"));
		}
		available = true;
	}

	bool SupportsHash(CryptoHashFunction function) const override {
		return available && function == CryptoHashFunction::SHA256;
	}

	void Hash(CryptoHashFunction function, const_data_ptr_t input, idx_t input_len, data_ptr_t output) const override {
		if (!SupportsHash(function)) {
			throw NotImplementedException("System SHA256 is not available");
		}
		if (input_len < 64) {
			duckdb_mbedtls::MbedTlsWrapper::ComputeSha256Hash(const_char_ptr_cast(input), input_len,
			                                                  char_ptr_cast(output));
			return;
		}
		HashSystem(input, input_len, output);
	}

	void HashBuffer(CryptoHashFunction function, data_ptr_t input, idx_t input_len, data_ptr_t output) const override {
		if (!hash_buffer || input_len < 64 || input_len > ULONG_MAX || !SupportsHash(function)) {
			Hash(function, input, input_len, output);
			return;
		}
		std::array<uint8_t, 32> digest;
		Check(hash_buffer(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, input, ULONG(input_len), digest.data(),
		                  ULONG(digest.size())));
		memcpy(output, digest.data(), digest.size());
	}

	unique_ptr<CryptoHashState> CreateHashState(CryptoHashFunction function) const override {
		if (!SupportsHash(function)) {
			throw NotImplementedException("System SHA256 is not available");
		}
		class State final : public CryptoHashState {
		public:
			explicit State(unique_ptr<CryptoHashState> portable)
			    : CryptoHashState(CryptoHashFunction::SHA256), portable(std::move(portable)) {
			}
			void Hash(const_data_ptr_t input, idx_t input_len, data_ptr_t output) override {
				if (input_len < 64) {
					portable->Hash(input, input_len, output);
				} else {
					HashSystem(input, input_len, output);
				}
			}

		private:
			unique_ptr<CryptoHashState> portable;
		};
		duckdb_mbedtls::MbedTlsWrapper::AESStateMBEDTLSFactory portable;
		return make_uniq<State>(portable.CreateHashState(function));
	}

private:
	using HashBufferFunction = NTSTATUS(WINAPI *)(BCRYPT_ALG_HANDLE, PUCHAR, ULONG, PUCHAR, ULONG, PUCHAR, ULONG);
	HashBufferFunction hash_buffer = nullptr;
	static constexpr idx_t WORKSPACE_BYTES = 4096;
	struct Workspace {
		~Workspace() {
			if (hash) {
				BCryptDestroyHash(hash);
			}
			SecureZeroMemory(object.data(), object.size());
			SecureZeroMemory(input.data(), input.size());
		}
		alignas(uint64_t) std::array<UCHAR, WORKSPACE_BYTES> object;
		std::array<UCHAR, WORKSPACE_BYTES> input;
		BCRYPT_HASH_HANDLE hash = nullptr;
	};
#ifdef _MSC_VER
	__declspec(noinline)
#else
	__attribute__((noinline))
#endif
	static void
	HashSystem(const_data_ptr_t input, idx_t input_len, data_ptr_t output) {
		Workspace work;
		Check(BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &work.hash, work.object.data(), ULONG(work.object.size()),
		                       nullptr, 0, 0));
		while (input_len) {
			const auto count = MinValue<idx_t>(input_len, work.input.size());
			memcpy(work.input.data(), input, count);
			Check(BCryptHashData(work.hash, work.input.data(), ULONG(count), 0));
			input += count;
			input_len -= count;
		}
		std::array<uint8_t, 32> digest;
		Check(BCryptFinishHash(work.hash, digest.data(), ULONG(digest.size()), 0));
		const auto status = BCryptDestroyHash(work.hash);
		work.hash = nullptr;
		Check(status);
		memcpy(output, digest.data(), digest.size());
	}
	static void Check(NTSTATUS status) {
		if (status < 0) {
			throw InvalidInputException("System SHA256 failed with status %d", int32_t(status));
		}
	}
	bool available = false;
};
} // namespace
#endif

shared_ptr<EncryptionUtil> DatabaseInstance::GetHashUtil(CryptoHashFunction function) const {
	auto force_mbedtls = Settings::Get<ForceMbedtlsUnsafeSetting>(config);
	if (!force_mbedtls && config.encryption_util && config.encryption_util->SupportsHash(function)) {
		return config.encryption_util;
	}
#if defined(_WIN32) && defined(BCRYPT_SHA256_ALG_HANDLE)
	if (!force_mbedtls && function == CryptoHashFunction::SHA256) {
		auto system = make_shared_ptr<WindowsSHA256Util>();
		if (system->SupportsHash(function)) {
			return system;
		}
	}
#endif
	return GetMbedTLSUtil(force_mbedtls);
}

} // namespace duckdb
