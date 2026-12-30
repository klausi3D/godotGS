// #637: these four cases assert pure Vector<uint8_t> payload/freshness logic and
// touch no GPU themselves -- but they build a stack `TileRenderer`, and merely
// CONSTRUCTING one requires the global RenderingDevice singleton. TileRenderer's
// member-initializer list builds TileShaderResources, whose own member-initializer
// list builds TileBinningShaderRD, a ShaderRD subclass, and ShaderRD's constructor
// dereferences RD::get_singleton() unguarded (shader_rd.cpp:791). That whole chain
// runs before TileRenderer's constructor body, so the null-guards there are moot.
//
// #178 force-linked this file, which turned that latent contract violation into a
// 100% reproducible SIGSEGV under plain `--test` (measured on c4a9db339d3: 4 crashes,
// 0 assertions executed). This is a test-contract defect, not a product defect --
// both production construction sites are behind fail-closed device checks
// (render_resource_orchestrator.cpp:144 and painterly_renderer.cpp:1856), and
// TileRenderer is not ClassDB-registered, so no script can reach it either.
//
// The fix is therefore to run them where their precondition holds: `[RequiresGPU]`
// routes them to the `TileRenderer` batch of tests/ci/run_gpu_harness.py, whose
// bootstrap installs the singleton. Under that harness all 4 pass with 29 real
// assertions. REQUIRE_RENDERING_DEVICE_SINGLETON() keeps the precondition
// fail-closed rather than skipping, so the cases cannot silently go vacuous.
#include "test_macros.h"

#include "../renderer/tile_renderer.h"

#include <cstring>

namespace {

static Vector<uint8_t> _make_overflow_readback_payload(uint32_t p_element_count, uint32_t p_overflow_flag,
		uint32_t p_unclamped_total) {
	uint32_t words[3] = { p_element_count, p_overflow_flag, p_unclamped_total };
	Vector<uint8_t> payload;
	payload.resize(int(sizeof(words)));
	std::memcpy(payload.ptrw(), words, sizeof(words));
	return payload;
}

static Vector<uint8_t> _make_tile_counts_payload(uint32_t p_a, uint32_t p_b) {
	uint32_t words[2] = { p_a, p_b };
	Vector<uint8_t> payload;
	payload.resize(int(sizeof(words)));
	std::memcpy(payload.ptrw(), words, sizeof(words));
	return payload;
}

} // namespace

TEST_CASE("[TileRenderer][RequiresGPU] Async overflow readback rejects stale callbacks") {
	REQUIRE_RENDERING_DEVICE_SINGLETON();
	TileRenderer renderer;
	auto &state = renderer._test_async_readback().overflow_state;

	state.pending_readback = true;
	state.requested_frame_serial = 42;
	state.overflow_detected = false;
	state.last_unclamped_total = 64;
	state.first_frame_complete = true;

	const Vector<uint8_t> payload = _make_overflow_readback_payload(9, 1, 2048);

	renderer._test_on_overflow_flag_readback(payload, 41);
	CHECK(state.pending_readback);
	CHECK(state.requested_frame_serial == 42);
	CHECK_FALSE(state.overflow_detected);
	CHECK(state.last_unclamped_total == 64);

	renderer._test_on_overflow_flag_readback(payload, 42);
	CHECK_FALSE(state.pending_readback);
	CHECK(state.requested_frame_serial == 0);
	CHECK(state.overflow_detected);
	CHECK(state.last_unclamped_total == 2048);
}

TEST_CASE("[TileRenderer][RequiresGPU] Async overflow readback ignores short payloads without completing overlap state") {
	REQUIRE_RENDERING_DEVICE_SINGLETON();
	TileRenderer renderer;
	auto &state = renderer._test_async_readback().overflow_state;

	state.pending_readback = true;
	state.requested_frame_serial = 17;
	state.overflow_detected = true;
	state.last_unclamped_total = 64;
	state.first_frame_complete = false;

	Vector<uint8_t> short_payload;
	short_payload.resize(4);
	short_payload.write[0] = 0xAA;
	short_payload.write[1] = 0xBB;
	short_payload.write[2] = 0xCC;
	short_payload.write[3] = 0xDD;

	renderer._test_on_overflow_flag_readback(short_payload, 17);
	CHECK_FALSE(state.pending_readback);
	CHECK(state.requested_frame_serial == 0);
	CHECK_FALSE(state.first_frame_complete);
	CHECK(state.overflow_detected);
	CHECK(state.last_unclamped_total == 64);
}

TEST_CASE("[TileRenderer][RequiresGPU] Async tile-count readback rejects stale callbacks") {
	REQUIRE_RENDERING_DEVICE_SINGLETON();
	TileRenderer renderer;
	auto &state = renderer._test_async_readback().tile_counts_state;

	state.pending_readback = true;
	state.requested_frame_serial = 7;
	state.cached_total_tiles = 2;
	state.cached_counts.clear();
	state.first_frame_complete = false;

	const Vector<uint8_t> payload = _make_tile_counts_payload(5, 9);

	renderer._test_on_tile_counts_readback(payload, 6);
	CHECK(state.pending_readback);
	CHECK(state.requested_frame_serial == 7);
	CHECK_FALSE(state.first_frame_complete);
	CHECK(state.cached_counts.is_empty());

	renderer._test_on_tile_counts_readback(payload, 7);
	REQUIRE_FALSE(state.pending_readback);
	CHECK(state.requested_frame_serial == 0);
	CHECK(state.first_frame_complete);
	REQUIRE(state.cached_counts.size() == 2);
	CHECK(state.cached_counts[0] == 5);
	CHECK(state.cached_counts[1] == 9);
}

TEST_CASE("[TileRenderer][RequiresGPU] Async tile-count readback ignores short payloads without advancing freshness") {
	REQUIRE_RENDERING_DEVICE_SINGLETON();
	TileRenderer renderer;
	auto &state = renderer._test_async_readback().tile_counts_state;

	state.pending_readback = true;
	state.requested_frame_serial = 23;
	state.cached_total_tiles = 2;
	state.cached_counts.resize(2);
	state.cached_counts.write[0] = 11;
	state.cached_counts.write[1] = 13;
	state.first_frame_complete = false;

	Vector<uint8_t> short_payload;
	short_payload.resize(4);
	short_payload.write[0] = 0x11;
	short_payload.write[1] = 0x22;
	short_payload.write[2] = 0x33;
	short_payload.write[3] = 0x44;

	renderer._test_on_tile_counts_readback(short_payload, 23);
	CHECK_FALSE(state.pending_readback);
	CHECK(state.requested_frame_serial == 0);
	CHECK_FALSE(state.first_frame_complete);
	REQUIRE(state.cached_counts.size() == 2);
	CHECK(state.cached_counts[0] == 11);
	CHECK(state.cached_counts[1] == 13);
}

// Host only: exercise the request and its real callback without constructing
// TileRenderer (and thus ShaderRD). A refused view never reaches the prefix pass.
TEST_CASE("[TileRenderer] A denied scratch frame expires a lost COUNT without fabricating a sample") {
	auto state = TileRenderer::_test_overflow_state();
	state.pending_readback = true;
	state.requested_frame_serial = 41;
	state.requested_cpu_draw_domain_count = 123;
	CHECK_FALSE(state.expire(40));
	CHECK_FALSE(state.expire(49));
	CHECK(state.pending_readback);
	CHECK(state.requested_cpu_draw_domain_count == 123u);
	REQUIRE(state.expire(50));
	CHECK_FALSE(state.pending_readback);
	CHECK(state.requested_frame_serial == 0u);
	CHECK(state.requested_cpu_draw_domain_count == 0u);
	CHECK_FALSE(state.expire(51));
	const Vector<uint8_t> lost = _make_overflow_readback_payload(9, 1, 2048);
	state.on_readback(lost, 41);
	CHECK_FALSE(state.first_frame_complete);
	CHECK_FALSE(state.overflow_detected);
	CHECK(state.async_frame_serial == 0u);
	CHECK(state.sampled_frame_serial == 0u);

	state.pending_readback = true;
	state.requested_frame_serial = 52;
	state.requested_cpu_draw_domain_count = 456;
	state.on_readback(lost, 41);
	CHECK(state.pending_readback);
	CHECK(state.requested_frame_serial == 52u);
	CHECK_FALSE(state.first_frame_complete);
	state.on_readback(_make_overflow_readback_payload(17, 0, 17), 52);
	CHECK(state.first_frame_complete);
	CHECK_FALSE(state.overflow_detected);
	CHECK(state.async_frame_serial == 52u);
	CHECK(state.async_records == 17u);
	CHECK(state.sampled_cpu_draw_domain_count == 456u);

	state.pending_readback = true;
	state.requested_frame_serial = 53;
	REQUIRE(state.expire(62));
	state.on_readback(lost, 53);
	CHECK(state.async_frame_serial == 52u);
	CHECK(state.async_records == 17u);
	CHECK(state.sampled_frame_serial == 52u);
}

// Force-link anchor (#178): a doctest TEST_CASE registers via a file-scope static
// initializer; MSVC drops this whole object from the module static library when
// nothing references it, silently discarding the cases. test_gaussian_splatting.h
// calls this symbol so the linker keeps the object and the cases actually run.
extern "C" int test_tile_async_readback_freshness_cpp_force_link() {
    return 0;
}
