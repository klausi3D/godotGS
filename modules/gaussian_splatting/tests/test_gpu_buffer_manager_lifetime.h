#pragma once

#include "test_macros.h"

#include "../renderer/gpu_buffer_manager.h"

#include "servers/rendering/rendering_device.h"
#include "servers/rendering_server.h"

#ifdef TESTS_ENABLED

namespace TestGaussianSplatting {

TEST_CASE("[GaussianSplatting][RequiresGPU] GPUBufferManager cleanup frees partial allocations before buffers_created") {
	// #907: under --gs-gpu-test there is no RenderingServer, only the runner's RenderingDevice
	// singleton, so asking the RenderingServer alone made this case return silently with 0
	// assertions in every lane. ScopedLocalRD (test_macros.h) owns a local device spawned from
	// either bootstrap; the GPU harness Lifetime batch selects this case.
	ScopedLocalRD local_rd_scope;
	RenderingDevice *rd = local_rd_scope.rd;
	if (!rd) {
		FAIL("No local RenderingDevice: this [RequiresGPU] case runs in the GPU harness Lifetime batch, which provides one (#907).");
		return;
	}

	Ref<GPUBufferManager> buffer_manager;
	buffer_manager.instantiate();

	CHECK(buffer_manager->test_simulate_partial_allocation_cleanup(rd));
}

// The renderer does not create a GPUBufferManager (#1697); scripts do, through ClassDB. The flag's
// ClassDB default is true (gpu_buffer_manager.cpp:48). The sort_key/sorted_indices buffers are
// allocated on both branches.
//
// This case checks both branches on a real device: true allocates the two gaussian buffers
// (BUFFER_COUNT) and accounts their memory; false allocates none and reclaims exactly that
// memory; both keep valid sort buffers.
//
// #906 (PR-Q5): it used to ask only the RenderingServer for a device and returned silently
// with 0 assertions under --gs-gpu-test; ScopedLocalRD (test_macros.h) gives it the runner's
// device and the GPU harness Lifetime batch selects it. Renamed from "... flag gates the dead
// buffer + memory".
TEST_CASE("[GaussianSplatting][RequiresGPU] GPUBufferManager allocate_gaussian_buffer allocates the gaussian buffers only when true and keeps the sort buffers") {
	ScopedLocalRD local_rd_scope;
	RenderingDevice *rd = local_rd_scope.rd;
	if (!rd) {
		FAIL("No local RenderingDevice: this [RequiresGPU] case runs in the GPU harness Lifetime batch, which provides one (#907).");
		return;
	}

	Ref<GPUBufferManager> bm;
	bm.instantiate();
	const uint32_t kCap = 4096;

	// Default path (flag defaults true): both gaussian buffers of the double buffer are allocated.
	REQUIRE(bm->initialize(rd, kCap) == OK);
	CHECK(bm->get_current_read_buffer().is_valid()); // gaussian_buffer present
	CHECK(bm->get_current_write_buffer().is_valid());
	CHECK(bm->get_current_read_buffer() != bm->get_current_write_buffer());
	CHECK(bm->get_current_read_handle().is_valid());
	CHECK(bm->get_sort_key_buffer().is_valid());
	CHECK(bm->get_sorted_indices_buffer().is_valid());
	const float mem_with = bm->get_memory_usage_mb();

	// flag=false: gaussian_buffer skipped, sort buffers kept.
	REQUIRE(bm->initialize(rd, kCap, /*allocate_gaussian_buffer=*/ false) == OK);
	CHECK_FALSE(bm->get_current_read_buffer().is_valid()); // gaussian_buffer skipped
	CHECK_FALSE(bm->get_current_write_buffer().is_valid());
	CHECK_FALSE(bm->get_current_read_handle().is_valid());
	CHECK(bm->get_sort_key_buffer().is_valid()); // sort buffers still allocated
	CHECK(bm->get_sorted_indices_buffer().is_valid());
	CHECK(bm->get_sort_key_handle().is_valid());
	CHECK(bm->get_sorted_indices_handle().is_valid());
	const float mem_without = bm->get_memory_usage_mb();

	// The reclaimed amount matches sizeof(PackedGaussian) x kCap x BUFFER_COUNT(2).
	CHECK(mem_without < mem_with);
	const float expected_delta_mb = float(uint64_t(sizeof(PackedGaussian)) * kCap * 2u) / (1024.0f * 1024.0f);
	CHECK(mem_with - mem_without == doctest::Approx(expected_delta_mb).epsilon(0.02));

	// Release the manager (frees its buffers via ~GPUBufferManager) BEFORE the scope deletes the
	// local device; otherwise the destructor would run cleanup on a freed device.
	bm.unref();
}

} // namespace TestGaussianSplatting

#endif // TESTS_ENABLED
