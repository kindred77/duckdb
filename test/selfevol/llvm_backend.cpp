#include "catch.hpp"
#include "../../src/selfevol/compiler/llvm/worker_codegen.hpp"
#include "../../src/selfevol/compiler/llvm/image_cache.hpp"
#include "test_helpers.hpp"
#include "../../src/selfevol/compiler/llvm/jit_artifact.hpp"
#include "../../src/selfevol/compiler/llvm/byte_equality_emitter.hpp"
#include <chrono>
#include <cstdio>

using namespace duckdb;
using namespace duckdb::selfevol;
using namespace duckdb::selfevol::llvm_backend;

namespace {
LLVMErrorRef MeasureObject(void *context, LLVMMemoryBufferRef *object) {
	*static_cast<size_t *>(context) += LLVMGetBufferSize(*object);
	return nullptr;
}
} // namespace

TEST_CASE("Self evolution LLVM artifact lifecycle", "[.][selfevol]") {
	JitOwner first(nullptr);
	REQUIRE_THROWS(CompileKernel<ByteEqualityEmitter>(first, 0));
	IRModule broken("broken");
	auto type = LLVMFunctionType(broken.word, nullptr, 0, false);
	LLVMAppendBasicBlockInContext(broken.context, LLVMAddFunction(broken.ir, "bad", type), "unterminated");
	REQUIRE_THROWS(broken.Verify());
	REQUIRE_THROWS(first.Lookup("scan_equal"));
	CompileKernel<ByteEqualityEmitter>(first, 64);
	auto original = first.Lookup("scan_equal");
	using Entry = uint32_t (*)(const uint8_t *, const uint8_t *, uint32_t);
	uint8_t lhs[64] {}, rhs[64] {};
	for (idx_t i = 0; i < 7; i++) {
		size_t bytes = 0;
		auto start = std::chrono::steady_clock::now();
		JitOwner other(nullptr);
		LLVMOrcObjectTransformLayerSetTransform(LLVMOrcLLJITGetObjTransformLayer(other.jit), MeasureObject, &bytes);
		CompileKernel<ByteEqualityEmitter>(other, 64);
		auto address = other.Lookup("scan_equal");
		auto elapsed = std::chrono::steady_clock::now() - start;
		REQUIRE(bytes > 0);
		REQUIRE(address != original);
		REQUIRE(reinterpret_cast<Entry>(address)(lhs, rhs, 64) == 1);
		std::fprintf(stderr, "scan_equal object=%zu bytes compile_lookup=%.1f us\n", bytes,
		             std::chrono::duration<double, std::micro>(elapsed).count());
	}
	rhs[63] = 1;
	REQUIRE(reinterpret_cast<Entry>(original)(lhs, rhs, 64) == 0);
}

TEST_CASE("Self evolution LLVM image isolation", "[.][selfevol]") {
	auto denied = make_shared_ptr<JitPageBudget>(sizeof(ImageCache) - 1);
	REQUIRE_THROWS(JitPageBudget::BeginBatch(denied));
	REQUIRE(denied->reserved.load() == 0);
	auto budget = make_shared_ptr<JitPageBudget>(sizeof(ImageCache));
	auto other = make_shared_ptr<JitPageBudget>(sizeof(ImageCache));
	{
		auto batch = JitPageBudget::BeginBatch(budget, true);
		auto independent = JitPageBudget::BeginBatch(other);
		REQUIRE_THROWS(JitPageBudget::BeginBatch(budget));
		REQUIRE(budget->reserved.load() == sizeof(ImageCache));
		uint32_t key = 1, second = 2;
		LinkedImage header;
		uint8_t bytes[ImageCache::HALF] {};
		header.size = 64;
		batch->Remember("v1", &key, sizeof(key), {}, header, bytes);
		REQUIRE(batch->Find("v1", &key, sizeof(key)).IsValid());
		REQUIRE_FALSE(batch->Find("v2", &key, sizeof(key)).IsValid());
		REQUIRE_FALSE(batch->Find("v1", &second, sizeof(second)).IsValid());
		REQUIRE_FALSE(independent->Find("v1", &key, sizeof(key)).IsValid());
		header.size = sizeof(bytes);
		batch->Remember("v1", &second, sizeof(second), {}, header, bytes);
		REQUIRE_FALSE(batch->Find("v1", &key, sizeof(key)).IsValid());
		REQUIRE(batch->Find("v1", &second, sizeof(second)).IsValid());
	}
	REQUIRE(budget->reserved.load() == 0);
	REQUIRE(other->reserved.load() == 0);
	REQUIRE_FALSE(budget->ContrastBatch());
}

TEST_CASE("Self evolution LLVM worker object", "[.][selfevol]") {
	WorkerObject result(nullptr, LLVMDisposeMemoryBuffer);
	ByteEqualityEmitter valid(64);
	REQUIRE(EmitWorkerObject(valid.ir, "default<O2>", LinkTarget::LIMIT, result) == 0);
	REQUIRE(LLVMGetBufferSize(result.get()) > 0);
	ByteEqualityEmitter oversized(64);
	REQUIRE(EmitWorkerObject(oversized.ir, "default<O2>", 1, result) == 9);
	REQUIRE_FALSE(result);
	ByteEqualityEmitter invalid(64);
	REQUIRE(EmitWorkerObject(invalid.ir, "invalid-pipeline", LinkTarget::LIMIT, result) == 7);
	REQUIRE_FALSE(result);
}
