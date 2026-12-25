/**************************************************************************/
/*  test_gpu_sorting.h                                                   */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/

#pragma once

#include "../renderer/gpu_sorter.h"
#include "../renderer/gpu_sorting_config.h"
#include "../core/gaussian_data.h"
#include "core/math/math_funcs.h"
#include "core/math/random_number_generator.h"
#include "core/os/os.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering_server.h"
#include "tests/test_macros.h"
#include "gs_test_pump.h"
#include <algorithm>

// C4b (G4), Channel B miss-fix (PR #508 review): exercise the REAL instance_count_clamp.glsl
// shader to prove overflow_flag is STICKY across a skipped async readback.
#include "../compute/compute_infrastructure.h"
#include "../compute/instance_count_clamp.glsl.gen.h"
#include "../interfaces/gpu_sorting_pipeline.h"
#include "../renderer/gaussian_gpu_layout.h"
#include "../renderer/gs_region_override_buffer.h"
#include "../renderer/pipeline_io_contracts.h"
#include <cstring>

// GPU-003 (refs #922) sorter-init latch repro.
#include "../interfaces/gpu_culler.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/render_sorting_orchestrator.h"

// PR #1205 review: per-instance SH limit for shared registered chunks.
#include "../compute/depth_compute.glsl.gen.h"
#include "../renderer/sorting_contract.h"
#include "../renderer/splat_ref_encoding.h"

namespace TestGaussianSplatting {

// Review of #1814: the block path's scatter layout probe is read asynchronously, so a fresh sorter runs the legacy kernels
// until the answer lands. Pumps frames until it has (bounded by the pump deadline); returns why not, empty on success.
// A probe that never answers leaves this non-empty, so every test that needs the block path fails, never passes empty.
static void _gs_advance_probe_frame(RenderingDevice *p_rd) {
	if (gs_device_utils::is_local_device(p_rd)) {
		gs_device_utils::safe_submit_and_sync(p_rd);
	} else {
		p_rd->swap_buffers(false);
	}
}

static String _gs_await_block_probe(RenderingDevice *p_rd, const Ref<RadixSort> &p_sorter,
		uint64_t p_deadline_usec = GS_PUMP_DEADLINE_USEC, uint32_t *r_frames = nullptr) {
	uint32_t frames = 0;
	if (r_frames) {
		*r_frames = 0;
	}
	if (!p_sorter->is_block_probe_pending()) {
		return String();
	}
	const auto answered = gs_pump_until([&]() {
		_gs_advance_probe_frame(p_rd);
		++frames;
		return !p_sorter->is_block_probe_pending();
	}, p_deadline_usec);
	if (r_frames) {
		*r_frames = frames;
	}
	if (!answered.ready()) {
		return "the scatter layout probe did not answer: " + answered.describe();
	}
	return String();
}

// Helper to create storage buffer from typed data
template<typename T>
static RID create_storage_buffer(RenderingDevice *rd, const LocalVector<T> &data) {
	Vector<uint8_t> bytes;
	bytes.resize(data.size() * sizeof(T));
	memcpy(bytes.ptrw(), data.ptr(), bytes.size());
	return rd->storage_buffer_create(bytes.size(), bytes);
}

// #754: The GPU sorter never records on the RenderingDevice passed to
// initialize()/create_sorter(); it acquires its working device through
// GaussianSplatManager::get_submission_device() -> get_shared_submission_device()
// -> get_primary_rendering_device() (see gpu_sorter.cpp). Under --gs-gpu-test there
// is NO GaussianSplatManager singleton and NO RenderingServer, so that chain returns
// nullptr and BitonicSort::initialize / GPUSorterFactory::create_sorter fail with
// ERR_CANT_CREATE *before any sort runs* -- the sort-ORDER CHECKs in these cases
// never execute, so the "oracle" was gated only on init, not on order.
//
// This fixture stands up a manager (mirroring ScopedGaussianManagerPipeline in
// test_renderer_pipeline.h) and points its primary device at the test's own
// RenderingDevice, so the sorter records and submits on the SAME device the test
// buffers live on. It restores the manager's device slot and tears the manager down
// on every exit path, and it NEVER frees the passed device (the harness owns it), so
// the harness-owned device cannot be double-freed. See
// set_primary_rendering_device_for_testing() for the lifetime contract.
class ScopedGpuSortManagerDevice {
	GaussianSplatManager *manager = nullptr;
	bool owns_manager = false;
	RenderingDevice *previous_primary = nullptr;
	bool injected = false;

public:
	explicit ScopedGpuSortManagerDevice(RenderingDevice *p_rd) {
		manager = GaussianSplatManager::get_singleton();
		if (!manager) {
			manager = memnew(GaussianSplatManager);
			owns_manager = true;
		}
		if (manager && p_rd) {
			previous_primary = manager->set_primary_rendering_device_for_testing(p_rd);
			injected = true;
		}
	}

	~ScopedGpuSortManagerDevice() {
		if (manager && injected) {
			// Restore the original slot value BEFORE the manager is destroyed so
			// ~GaussianSplatManager -> _destroy_local_devices() never memdeletes
			// the harness-owned test device.
			manager->set_primary_rendering_device_for_testing(previous_primary);
		}
		if (owns_manager && manager) {
			memdelete(manager);
		}
	}

	bool is_valid() const { return manager != nullptr; }
};

// #622: carries the [GpuSort] tag so it is SELECTED by the required GpuSorting
// harness batch (filter "*Sort*][RequiresGPU]*"). Without a Sort-bearing tag
// BEFORE [RequiresGPU], the batch glob does not match (the "Sorting" in the
// description sits AFTER "][RequiresGPU]"), and this sort-order oracle -- though
// linked and registered -- runs in NO harness batch. The ascending-order CHECKs
// below are what make a deliberately-wrong sort turn the batch RED.
TEST_CASE("[GaussianSplatting][GpuSort][RequiresGPU] GPU Bitonic Sorting") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		RenderingServer *rs = RenderingServer::get_singleton();
		if (rs) {
			rd = rs->create_local_rendering_device();
		}
	}

	if (!rd) {
		MESSAGE("Skipping GPU sorting tests - no RenderingDevice available");
		return;
	}

	// #754: route the sorter's device-acquisition chain onto `rd` (see fixture).
	// Without this BitonicSort::initialize() below returns ERR_CANT_CREATE and the
	// ascending-order CHECKs never run.
	ScopedGpuSortManagerDevice manager_device(rd);

	SUBCASE("Initialize GPU sorter") {
		Ref<BitonicSort> sorter;
		sorter.instantiate();

		const uint32_t requested = 10000u;
		Error err = sorter->initialize(rd, requested);
		CHECK(err == OK);
		// #754: get_max_elements() reports the sorter's real capacity, which
		// BitonicSort rounds UP to the next power of two so the sort network
		// operates on a power-of-two element count (BitonicSort::initialize()
		// -> next_power_of_two()). A request of 10000 therefore yields a
		// capacity of 16384, NOT 10000. The old `== 10000` expectation asserted
		// a value the contract never produces; it passed only while the case
		// was gated at init and never actually executed, and turns FALSE
		// (16384 == 10000) the moment the case runs. Assert the padded
		// semantics: an exact next_power_of_two(10000) capacity that is at
		// least the request.
		const uint32_t capacity = sorter->get_max_elements();
		CHECK(capacity == 16384u); // next_power_of_two(10000)
		CHECK(capacity >= requested);
	}

	SUBCASE("Sort small dataset") {
		Ref<BitonicSort> sorter;
		sorter.instantiate();

		const uint32_t count = 256;
		Error err = sorter->initialize(rd, count);
		CHECK(err == OK);
		if (err != OK) {
			return;
		}

		// Create test data with random depths
		LocalVector<float> depths;
		LocalVector<uint32_t> indices;
		depths.resize(count);
		indices.resize(count);

		RandomNumberGenerator rng;
		rng.set_seed(42);

		for (uint32_t i = 0; i < count; i++) {
			depths[i] = rng.randf_range(0.0f, 100.0f);
			indices[i] = i;
		}

		// Create GPU buffers
		RID keys_buffer = create_storage_buffer(rd, depths);
		RID values_buffer = create_storage_buffer(rd, indices);

		// Sort on GPU
		err = sorter->sort(keys_buffer, values_buffer, count);
		CHECK(err == OK);

		// Read back results
		Vector<uint8_t> sorted_depths = rd->buffer_get_data(keys_buffer);

		// Verify sorting order
		const float *depth_ptr = (const float *)sorted_depths.ptr();
		for (uint32_t i = 1; i < count; i++) {
			CHECK(depth_ptr[i] >= depth_ptr[i - 1]);
		}

		// Clean up
		rd->free(keys_buffer);
		rd->free(values_buffer);
	}

	SUBCASE("Sort power-of-two sizes") {
		const uint32_t test_sizes[] = {128, 256, 512, 1024, 2048};

		for (uint32_t size : test_sizes) {
			Ref<BitonicSort> sorter;
			sorter.instantiate();

			Error err = sorter->initialize(rd, size);
			CHECK(err == OK);
			if (err != OK) {
				continue;
			}

			// Create reverse-sorted data (worst case)
			LocalVector<float> depths;
			LocalVector<uint32_t> indices;
			depths.resize(size);
			indices.resize(size);

			for (uint32_t i = 0; i < size; i++) {
				depths[i] = float(size - i); // Reverse order
				indices[i] = i;
			}

			// Create GPU buffers
			RID keys_buffer = create_storage_buffer(rd, depths);
			RID values_buffer = create_storage_buffer(rd, indices);

			// Sort
			err = sorter->sort(keys_buffer, values_buffer, size);
			CHECK(err == OK);

			// Verify
			Vector<uint8_t> sorted_depths = rd->buffer_get_data(keys_buffer);
			const float *depth_ptr = (const float *)sorted_depths.ptr();

			for (uint32_t i = 0; i < size; i++) {
				CHECK(Math::is_equal_approx(depth_ptr[i], float(i + 1)));
			}

			// Clean up
			rd->free(keys_buffer);
			rd->free(values_buffer);
		}
	}

	SUBCASE("Handle non-power-of-two sizes") {
		Ref<BitonicSort> sorter;
		sorter.instantiate();

		const uint32_t count = 1000; // Not a power of 2
		Error err = sorter->initialize(rd, count);
		CHECK(err == OK);
		if (err != OK) {
			return;
		}

		// BitonicSort handles non-power-of-two internally
		CHECK(sorter->supports_non_power_of_two());

		// #622/#754: BitonicSort::sort() pads `count` up to next_power_of_two and
		// the compute shader reads AND writes every index in [0, padded). The GPU
		// buffers must therefore be sized to the padded capacity -- allocating
		// only `count` floats let the sort race past the end of the buffer
		// (undefined GPU behavior) and made this a broken oracle. get_max_elements()
		// reports exactly that padded capacity (next_power_of_two(count)). Fill the
		// tail with a large finite SENTINEL key so the padding sinks to the top
		// under the ascending sort and the real data stays contiguous in [0, count).
		const uint32_t padded = sorter->get_max_elements(); // next_power_of_two(count)
		CHECK(padded >= count);
		const float sentinel_key = 3.0e38f; // finite, > any test key; sorts to the tail

		// Create test data, padded to the sort's power-of-two capacity.
		LocalVector<float> depths;
		LocalVector<uint32_t> indices;
		depths.resize(padded);
		indices.resize(padded);

		RandomNumberGenerator rng;
		rng.set_seed(42);

		for (uint32_t i = 0; i < count; i++) {
			depths[i] = rng.randf_range(0.0f, 100.0f);
			indices[i] = i;
		}
		for (uint32_t i = count; i < padded; i++) {
			depths[i] = sentinel_key;
			indices[i] = 0xFFFFFFFFu; // sentinel index; never inspected
		}

		// Create GPU buffers sized to the padded capacity.
		RID keys_buffer = create_storage_buffer(rd, depths);
		RID values_buffer = create_storage_buffer(rd, indices);

		// Sort
		err = sorter->sort(keys_buffer, values_buffer, count);
		CHECK(err == OK);

		// Verify sorting. The real data occupies [0, count) after the ascending
		// sort (the sentinel tail sorts into [count, padded)), so only check the
		// real region.
		Vector<uint8_t> sorted_depths = rd->buffer_get_data(keys_buffer);
		const float *depth_ptr = (const float *)sorted_depths.ptr();

		for (uint32_t i = 1; i < count; i++) {
			CHECK(depth_ptr[i] >= depth_ptr[i - 1]);
		}

		// Clean up
		rd->free(keys_buffer);
		rd->free(values_buffer);
	}

	// #765: BitonicSort::sort() must SELF-PAD its own tail so it is self-contained.
	// Unlike "Handle non-power-of-two sizes" above -- which pre-fills the padding lanes
	// [count, padded) with a large sentinel (i.e. the CALLER pads) -- this oracle fills
	// the tail with GARBAGE that is SMALLER than every real key. If sort() trusts the
	// caller to pad, the ascending network pulls that garbage DOWN into the valid
	// [0, count) range: it displaces real records (a leaked garbage payload) and leaks a
	// negative key. If sort() self-pads (overwrites [count, padded) with kSortPadDepth ==
	// FLT_MAX before sorting), the garbage never participates and every real record stays
	// contiguous in [0, count). RED without the self-pad, GREEN with it. The RED signal is
	// the garbage KEY / garbage VALUE leaking into [0, count), not the ascending order --
	// which (2) below deliberately still checks, but which a front-loaded run of equal
	// negatives would satisfy on its own.
	SUBCASE("Self-pads a garbage tail (non-power-of-two count)") {
		Ref<BitonicSort> sorter;
		sorter.instantiate();

		const uint32_t count = 1000; // Not a power of two -> a non-empty padding tail.
		Error err = sorter->initialize(rd, count);
		CHECK(err == OK);
		if (err != OK) {
			return;
		}

		const uint32_t padded = sorter->get_max_elements(); // next_power_of_two(1000) == 1024
		CHECK(padded > count); // there really is a tail [count, padded) to (mis)fill

		// Real records occupy [0, count): strictly-POSITIVE depths (so a negative garbage
		// key is trivially distinguishable) and a full {0..count-1} index permutation as
		// the payload (so a leaked garbage value shows up as a missing real index).
		LocalVector<float> depths;
		LocalVector<uint32_t> indices;
		depths.resize(padded);
		indices.resize(padded);

		RandomNumberGenerator rng;
		rng.set_seed(1234);
		for (uint32_t i = 0; i < count; i++) {
			depths[i] = rng.randf_range(1.0f, 100.0f); // real keys: strictly > 0
			indices[i] = i;                            // real payload index
		}

		// GARBAGE tail -- deliberately NOT the pad sentinel. The key is smaller than every
		// real key, so an un-self-padded ascending sort pulls it to the FRONT of [0, count);
		// the value is a marker that is not a valid real index, so a leaked payload is
		// detectable as an out-of-range value in [0, count).
		const float garbage_key = -100.0f;        // < all real depths; sorts to the front
		const uint32_t garbage_value = 0x00C0FFEEu; // >= count; not a valid real index
		for (uint32_t i = count; i < padded; i++) {
			depths[i] = garbage_key;
			indices[i] = garbage_value;
		}

		RID keys_buffer = create_storage_buffer(rd, depths);
		RID values_buffer = create_storage_buffer(rd, indices);

		err = sorter->sort(keys_buffer, values_buffer, count);
		CHECK(err == OK);

		Vector<uint8_t> sorted_keys = rd->buffer_get_data(keys_buffer);
		Vector<uint8_t> sorted_values = rd->buffer_get_data(values_buffer);
		// #656: guard the readback size before dereferencing -- REQUIRE would not abort,
		// so a short buffer would segfault the whole run instead of failing this case.
		if (sorted_keys.size() < int(count * sizeof(float)) ||
				sorted_values.size() < int(count * sizeof(uint32_t))) {
			FAIL("buffer_get_data returned fewer than count elements");
			rd->free(keys_buffer);
			rd->free(values_buffer);
			return;
		}
		const float *key_ptr = (const float *)sorted_keys.ptr();
		const uint32_t *value_ptr = (const uint32_t *)sorted_values.ptr();

		// (1) [0, count) is fully ascending.
		for (uint32_t i = 1; i < count; i++) {
			CHECK(key_ptr[i] >= key_ptr[i - 1]);
		}

		// (2) No garbage KEY leaked into [0, count). Every real key was strictly > 0; the
		//     garbage key was negative. Without the self-pad the garbage sorts to the
		//     front, so this is the assertion that flips RED.
		bool garbage_key_leaked = false;
		for (uint32_t i = 0; i < count; i++) {
			if (key_ptr[i] <= 0.0f) {
				garbage_key_leaked = true;
			}
		}
		CHECK(garbage_key_leaked == false);

		// (3) Every real record preserved and no garbage VALUE leaked: the payloads in
		//     [0, count) are exactly the permutation {0..count-1}. Without the self-pad the
		//     garbage marker occupies slots and real indices go missing.
		LocalVector<bool> seen;
		seen.resize(count);
		for (uint32_t i = 0; i < count; i++) {
			seen[i] = false;
		}
		bool all_values_in_range = true;
		for (uint32_t i = 0; i < count; i++) {
			const uint32_t v = value_ptr[i];
			if (v < count) {
				seen[v] = true;
			} else {
				all_values_in_range = false;
			}
		}
		CHECK(all_values_in_range);
		bool all_real_indices_present = true;
		for (uint32_t i = 0; i < count; i++) {
			if (!seen[i]) {
				all_real_indices_present = false;
			}
		}
		CHECK(all_real_indices_present);

		rd->free(keys_buffer);
		rd->free(values_buffer);
	}

	// #769: sort() must PROPAGATE a padding-upload failure instead of dispatching over
	// padded_count and returning OK. Size the key/value buffers to exactly `count`,
	// deliberately violating the padded_count precondition the self-pad relies on. The
	// tail write [count, padded) is then out of bounds, and buffer_update rejects it at
	// its CPU-side bounds check (ERR_INVALID_PARAMETER) BEFORE compute_list_begin() --
	// so the discriminating assertion resolves at the CPU validation layer, without a
	// GPU dispatch on the fix path. Pre-#769 both returns were ignored and sort() reported
	// OK over an unpadded tail; the fix returns the propagated error.
	SUBCASE("Propagates a padding-upload failure on undersized buffers (#769)") {
		Ref<BitonicSort> sorter;
		sorter.instantiate();

		const uint32_t count = 1000; // Not a power of two -> a non-empty padding tail.
		Error err = sorter->initialize(rd, count);
		CHECK(err == OK);
		if (err != OK) {
			return;
		}

		const uint32_t padded = sorter->get_max_elements(); // next_power_of_two(1000) == 1024
		CHECK(padded > count); // there really is a tail [count, padded) the self-pad would write

		// Buffers sized to `count`, NOT `padded`: the self-pad's tail write [count, padded)
		// is out of bounds by (padded - count) lanes.
		LocalVector<float> depths;
		LocalVector<uint32_t> indices;
		depths.resize(count);
		indices.resize(count);
		for (uint32_t i = 0; i < count; i++) {
			depths[i] = float(count - i); // arbitrary valid keys
			indices[i] = i;
		}
		RID keys_buffer = create_storage_buffer(rd, depths);
		RID values_buffer = create_storage_buffer(rd, indices);

		err = sorter->sort(keys_buffer, values_buffer, count);
		// Load-bearing discriminator: pre-#769 the failed tail write was ignored and sort()
		// returned OK over an unpadded (garbage) tail. The fix aborts with the propagated
		// buffer_update error before recording any compute work.
		CHECK_MESSAGE(err != OK,
				"sort() must not report OK when the padding tail write fails on undersized buffers (#769)");

		rd->free(keys_buffer);
		rd->free(values_buffer);
	}
}

// #764: Default-config smoke check for the split-device sort fix (Option b).
//
// A sorter's resource device (owns its buffers/shaders/pipelines) and its command
// device (records + submits the compute) MUST be the same RenderingDevice: a
// compute list may only bind resources allocated on the device that records it.
// The #764 fix pins the sorter to the BUFFER-OWNER device passed to
// initialize()/create_sorter() -- Radix/OneSweep via the shared
// _init_sorter_devices() helper, Bitonic inline -- rather than to
// get_shared_submission_device(). The non-vacuous command/resource-coherency check
// runs at SORT time (_sort_devices_coherent), not at init.
//
// This case proves initialize() succeeds on the shipped DEFAULT single-device
// config: ScopedGpuSortManagerDevice points the manager's primary device at `rd`,
// and rendering/gaussian_splatting/shared_submission_device_enabled defaults to
// false, so get_shared_submission_device() == `rd` == the buffer owner. Radix
// exercises the shared _init_sorter_devices() path OneSweep also runs; Bitonic
// exercises its inline pinning.
//
// The GENUINE two-device split (buffer owner != shared submission device) is now
// driven headlessly by the "stays on the buffer-owner device under a two-device
// split (#764)" case below, which injects a distinct shared submission device via
// GaussianSplatManager::set_shared_submission_device_for_testing().
TEST_CASE("[GaussianSplatting][GpuSort][RequiresGPU] Sorter resource/command device identity (#764)") {
	// Restore whatever sorting config was in effect; reset to defaults so the
	// primary radix variant is the supported 4-bit path (radix_bits == 4).
	struct GPUSortingConfigRestore {
		GPUSortingConfig previous_config;
		~GPUSortingConfigRestore() {
			g_gpu_sorting_config = previous_config;
		}
	} restore = { g_gpu_sorting_config };
	g_gpu_sorting_config.reset_to_defaults();

	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		RenderingServer *rs = RenderingServer::get_singleton();
		if (rs) {
			rd = rs->create_local_rendering_device();
		}
	}
	if (!rd) {
		MESSAGE("Skipping #764 device-identity test - no RenderingDevice available");
		return;
	}

	// Single-device config: manager primary == rd, shared submission device == rd.
	// The fixture never frees `rd` (the harness/singleton owns it).
	ScopedGpuSortManagerDevice manager_device(rd);

	SUBCASE("Bitonic init keeps resource == command device (guard silent)") {
		Ref<BitonicSort> sorter;
		sorter.instantiate();
		// OK proves BitonicSort::initialize() pinned its resource + command device to
		// `rd` (the buffer owner) and built successfully on the default single-device
		// config.
		const Error err = sorter->initialize(rd, 4096u);
		CHECK(err == OK);
	}

	SUBCASE("Radix init keeps resource == command device (guard silent)") {
		Ref<RadixSort> sorter;
		sorter.instantiate();
		// Radix runs the shared _init_sorter_devices() path -- the SAME code OneSweep
		// uses -- so OK here covers both Radix and OneSweep pinning to `rd` on the
		// default single-device path.
		const Error err = sorter->initialize(rd, 4096u);
		CHECK(err == OK);
	}
}

// #764: Two-device mutation-proof test for the split-device sort hazard.
//
// This drives a GENUINE two-device split headlessly using
// set_shared_submission_device_for_testing():
//   * device A -- the buffer-owner device; the sorter is created with p_rd = A and
//     the key/value buffers are allocated on A.
//   * device B -- injected as the manager's shared submission device (the "command"
//     device the pre-#764 code pinned the sorter's resources to).
// A and B are distinct RenderingDevices, so this reproduces the exact divergence
// that rendering/gaussian_splatting/shared_submission_device_enabled makes possible
// in production -- but without a live render thread / RenderingServer, which
// _create_local_device_on_render_thread() would otherwise need to populate the slot.
//
// With the #764 fix (_init_sorter_devices pins the sorter to p_rd = A) the whole
// sort -- shaders, pipelines, temp/uniform buffers AND the recorded compute list --
// lives on A, single-device, so the keys read back correctly ordered.
//
// EXACT MUTATION THAT FLIPS THIS RED: revert _init_sorter_devices() to pin
// `r_local_rd = r_resource_rd = GaussianSplatManager::get_shared_submission_device()`
// (and BitonicSort::initialize's local_rd likewise), discarding p_rd. The sorter
// then allocates its resources and uniform sets on B while binding A-owned
// key/value buffers into them ->
// cross-device uniform_set_create / compute recording. Depending on the driver the
// sort fails (err != OK / invalid uniform sets) or corrupts the output; either way
// the ascending-order CHECK below stops holding. (Note: that FULL revert routes BOTH
// command and resource to B, so the sort-time _sort_devices_coherent guard does NOT
// fire -- it is the backstop for a PARTIAL re-split where only the command device is
// re-routed off the buffer owner; the A-owned-buffers-on-B binding failure is what
// this test catches.)
TEST_CASE("[GaussianSplatting][GpuSort][RequiresGPU] Sorter stays on the buffer-owner device under a two-device split (#764)") {
	struct GPUSortingConfigRestore {
		GPUSortingConfig previous_config;
		~GPUSortingConfigRestore() { g_gpu_sorting_config = previous_config; }
	} restore = { g_gpu_sorting_config };
	g_gpu_sorting_config.reset_to_defaults();

	// device A = the buffer-owner device. Take the harness GPU device (available to every
	// --gs-gpu-test case, unlike RenderingServer::create_local_rendering_device(), which the
	// non-[SceneTree] GpuSorting batch has no RenderingServer for). This keeps the single-device
	// baseline below ALWAYS running, so this required GpuSorting case never hollow-skips with zero
	// assertions and reds the batch (Codex #771).
	RenderingDevice *device_a = RenderingDevice::get_singleton();
	bool owns_device_a = false;
	if (!device_a) {
		RenderingServer *rs = RenderingServer::get_singleton();
		if (rs) {
			device_a = rs->create_local_rendering_device();
			owns_device_a = device_a != nullptr;
		}
	}
	if (!device_a) {
		MESSAGE("Skipping #764 device test - no RenderingDevice available");
		return;
	}

	// A GaussianSplatManager is required to init a sorter (#771). Stand one up (or reuse), with
	// device A as the primary/buffer-owner device and NO shared submission device (default,
	// single-device). Every slot + the enabled flag is restored before any manager teardown so its
	// destructor never frees the harness-owned devices.
	GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
	bool owns_manager = false;
	if (!manager) {
		manager = memnew(GaussianSplatManager);
		owns_manager = true;
	}
	const bool prev_enabled = manager->is_shared_submission_device_enabled();
	RenderingDevice *prev_primary = manager->set_primary_rendering_device_for_testing(device_a);
	RenderingDevice *prev_shared = manager->set_shared_submission_device_for_testing(nullptr);

	// Keys/values live on the BUFFER-OWNER device A.
	const uint32_t count = 1024u;
	LocalVector<uint32_t> keys;
	LocalVector<uint32_t> values;
	keys.resize(count);
	values.resize(count);
	RandomNumberGenerator rng;
	rng.set_seed(1234);
	for (uint32_t i = 0; i < count; i++) {
		keys[i] = rng.randi(); // full 32-bit spread exercises every radix digit
		values[i] = i;
	}
	LocalVector<uint32_t> expected_keys = keys;
	expected_keys.sort(); // unsigned ascending reference

	SortKeyConfig key_config;
	key_config.key_bits = 32;
	key_config.tile_bits = 16;
	key_config.depth_bits = 16;
	key_config.enable_tie_breaker = false;

	// Sort `keys` on the BUFFER-OWNER device A and assert the readback is unsigned-ascending. With
	// the #764 fix the sorter's shaders/pipelines/temp+uniform buffers AND the recorded compute list
	// all live on A, so the keys read back correctly ordered. Returns true once it has asserted
	// order, false (with a MESSAGE) only if the radix sorter itself is unavailable.
	auto sort_on_A_and_check_order = [&](const char *p_label) -> bool {
		Ref<IGPUSorter> sorter = GPUSorterFactory::create_sorter(
				GPUSorterFactory::ALGORITHM_RADIX, device_a, count, key_config);
		if (!sorter.is_valid()) {
			MESSAGE(vformat("Skipping #764 %s - radix sorter unavailable on device A", p_label));
			return false;
		}
		LocalVector<uint32_t> keys_copy = keys;
		LocalVector<uint32_t> values_copy = values;
		RID keys_buffer = create_storage_buffer(device_a, keys_copy);
		RID values_buffer = create_storage_buffer(device_a, values_copy);
		Error err = sorter->sort(keys_buffer, values_buffer, count);
		CHECK(err == OK);
		if (err == OK) {
			Vector<uint8_t> keys_result = device_a->buffer_get_data(keys_buffer, 0, count * sizeof(uint32_t));
			const uint32_t *sorted_keys = (const uint32_t *)keys_result.ptr();
			for (uint32_t i = 0; i < count; i++) {
				CHECK_MESSAGE(sorted_keys[i] == expected_keys[i],
						vformat("#764 %s pos %d: got 0x%08X expected 0x%08X", p_label, i, sorted_keys[i], expected_keys[i]));
			}
		}
		device_a->free(keys_buffer);
		device_a->free(values_buffer);
		sorter->shutdown();
		sorter.unref();
		return err == OK;
	};

	// (1) BASELINE (single-device, no shared submission device): the sorter must init and sort
	// correctly on the buffer owner A. This ALWAYS runs, so the required batch always sees real
	// assertions (the non-hollow anchor).
	sort_on_A_and_check_order("single-device baseline");

	// (2) SPLIT ENHANCEMENT: inject a DISTINCT device B as the manager's shared submission device --
	// the "command" device the pre-#764 code pinned the sorter's resources to. With the fix the
	// sorter stays on A (single-device) and the order CHECK holds. EXACT MUTATION THAT FLIPS THIS
	// RED: revert _init_sorter_devices to pin r_local_rd = r_resource_rd =
	// GaussianSplatManager::get_shared_submission_device() (= B), discarding p_rd; the sorter then
	// allocates its resources/uniform sets on B while binding A-owned key/value buffers into them ->
	// cross-device uniform_set_create/compute recording -> the sort fails or the order CHECK stops
	// holding. (That FULL revert routes BOTH command and resource to B, so the sort-time
	// _sort_devices_coherent guard does NOT fire -- it is the backstop for a PARTIAL re-split; the
	// A-owned-buffers-on-B binding failure is what this leg catches.) Runs only when a 2nd
	// independent local device can be created (needs a RenderingServer); the baseline above already
	// asserted, so skipping just this leg is not hollow.
	RenderingServer *rs = RenderingServer::get_singleton();
	RenderingDevice *device_b = rs ? rs->create_local_rendering_device() : nullptr;
	if (device_b && device_b != device_a) {
		manager->set_shared_submission_device_for_testing(device_b);
		// Observable through the production accessors: a pre-#764 sorter WOULD acquire B.
		CHECK(manager->get_shared_submission_device() == device_b);
		CHECK(manager->is_shared_submission_device(device_b));
		CHECK_FALSE(manager->is_shared_submission_device(device_a));
		sort_on_A_and_check_order("two-device split");
		manager->set_shared_submission_device_for_testing(nullptr);
		memdelete(device_b);
	} else {
		MESSAGE("Skipping #764 two-device SPLIT leg - a second independent RenderingDevice is unavailable (baseline asserted)");
		// device_b, if non-null here, aliases device_a (single-device platform returning the same
		// pointer); do NOT free it -- device_a's teardown below owns it.
	}

	// Restore manager slots + flag BEFORE any manager destruction.
	manager->set_shared_submission_device_for_testing(prev_shared);
	manager->set_shared_submission_device_enabled(prev_enabled);
	manager->set_primary_rendering_device_for_testing(prev_primary);
	if (owns_manager) {
		memdelete(manager);
	}
	// device_a is the harness singleton UNLESS we created a local one as a fallback; free only ours.
	if (owns_device_a) {
		memdelete(device_a);
	}
}

// #622: [GpuSort] tag opts this radix sort-order oracle into the required
// GpuSorting harness batch (see the note on "GPU Bitonic Sorting" above). The
// exact expected_keys / expected_values CHECKs below discriminate a wrong sort.
TEST_CASE("[GaussianSplatting][GpuSort][RequiresGPU] Radix sort factory honors 32-bit key layout") {
	struct GPUSortingConfigRestore {
		GPUSortingConfig previous_config;
		~GPUSortingConfigRestore() {
			g_gpu_sorting_config = previous_config;
		}
	} restore = { g_gpu_sorting_config };

	g_gpu_sorting_config.reset_to_defaults();
	g_gpu_sorting_config.radix_bits = 4;
	g_gpu_sorting_config.workgroup_size = GPUSortingConstants::DEFAULT_WORKGROUP_SIZE;

	RenderingDevice *rd = RenderingDevice::get_singleton();
	bool owns_local_device = false;
	if (!rd) {
		RenderingServer *rs = RenderingServer::get_singleton();
		if (rs) {
			rd = rs->create_local_rendering_device();
			owns_local_device = rd != nullptr;
		}
	}

	if (!rd) {
		MESSAGE("Skipping 32-bit radix sort factory test - no RenderingDevice available");
		return;
	}

	// #754: without a manager whose primary device is `rd`, create_sorter() below
	// returns an invalid sorter (ERR_CANT_CREATE) and the expected_keys/expected_values
	// CHECKs never run. Declared here so it is torn down after the manual
	// memdelete(rd) on every exit path (the fixture never frees `rd` itself).
	ScopedGpuSortManagerDevice manager_device(rd);

	SortKeyConfig key_config;
	key_config.key_bits = 32;
	key_config.tile_bits = 16;
	key_config.depth_bits = 16;
	key_config.enable_tie_breaker = false;

	Ref<IGPUSorter> sorter = GPUSorterFactory::create_sorter(
			GPUSorterFactory::ALGORITHM_RADIX,
			rd,
			16,
			key_config);

	CHECK(sorter.is_valid());
	if (!sorter.is_valid()) {
		if (owns_local_device) {
			memdelete(rd);
		}
		return;
	}

	const uint32_t count = 5;
	LocalVector<uint32_t> keys;
	LocalVector<uint32_t> values;
	LocalVector<uint32_t> expected_keys;
	LocalVector<uint32_t> expected_values;
	keys.push_back(0x00030020u);
	keys.push_back(0x00010010u);
	keys.push_back(0x00020030u);
	keys.push_back(0x00000001u);
	keys.push_back(0x00010005u);
	values.push_back(0u);
	values.push_back(1u);
	values.push_back(2u);
	values.push_back(3u);
	values.push_back(4u);
	expected_keys.push_back(0x00000001u);
	expected_keys.push_back(0x00010005u);
	expected_keys.push_back(0x00010010u);
	expected_keys.push_back(0x00020030u);
	expected_keys.push_back(0x00030020u);
	expected_values.push_back(3u);
	expected_values.push_back(4u);
	expected_values.push_back(1u);
	expected_values.push_back(2u);
	expected_values.push_back(0u);

	RID keys_buffer = create_storage_buffer(rd, keys);
	rd->set_resource_name(keys_buffer, "GS_Test_Radix32_Keys");
	RID values_buffer = create_storage_buffer(rd, values);
	rd->set_resource_name(values_buffer, "GS_Test_Radix32_Values");

	Error err = sorter->sort(keys_buffer, values_buffer, count);
	CHECK(err == OK);

	if (err == OK) {
		Vector<uint8_t> keys_result = rd->buffer_get_data(keys_buffer, 0, count * sizeof(uint32_t));
		Vector<uint8_t> values_result = rd->buffer_get_data(values_buffer, 0, count * sizeof(uint32_t));
		const uint32_t *sorted_keys = (const uint32_t *)keys_result.ptr();
		const uint32_t *sorted_values = (const uint32_t *)values_result.ptr();

		for (uint32_t i = 0; i < count; i++) {
			CHECK(sorted_keys[i] == expected_keys[i]);
			CHECK(sorted_values[i] == expected_values[i]);
		}
	}

	SortingMetrics metrics = sorter->get_metrics();
	CHECK(metrics.last_key_bits == 32u);
	CHECK(metrics.last_radix_bits == 4u);
	CHECK(metrics.last_pass_count == 8u);
	CHECK(metrics.last_element_count == count);
	CHECK(metrics.last_element_count_known);
	CHECK_FALSE(metrics.last_sort_indirect);
	CHECK(metrics.last_sort_async);

	rd->free(keys_buffer);
	rd->free(values_buffer);
	sorter->shutdown();
	sorter.unref();
	if (owns_local_device) {
		memdelete(rd);
	}
}

// PR-Q5 (#906): "[GaussianSplatting][RequiresGPU] GPU Sorting Performance" is DELETED, not laned. It timed GPU sorts
// with the CPU clock, which does not measure GPU pass time; sort correctness is covered by this file's readback cases
// ("GPU Bitonic Sorting" reads the sorted keys back from the device, as the radix cases do). Owner decision of
// 2026-12-06.

TEST_CASE("[GaussianSplatting][GpuSort][RequiresGPU] Radix device adaptation preserves indirect64 sorting (#539)") {
	struct ConfigRestore {
		GPUSortingConfig previous = g_gpu_sorting_config;
		~ConfigRestore() { g_gpu_sorting_config = previous; }
	} config_restore;
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		FAIL("device-adaptation oracle requires the GPU harness RenderingDevice");
		return;
	}
	ScopedGpuSortManagerDevice manager_device(rd);
	g_gpu_sorting_config.reset_to_defaults();
	uint64_t size_x = 1024;
	uint64_t invocations = 256;
	uint64_t shared_memory = 16384;
	SUBCASE("The default fits a 256-invocation device") {}
	SUBCASE("The unlowered default fits the actual device") {
		size_x = UINT64_MAX; invocations = UINT64_MAX; shared_memory = UINT64_MAX;
	}
	SUBCASE("An explicit smaller preference is preserved") { g_gpu_sorting_config.workgroup_size = 128; }
	SUBCASE("The X dimension independently limits to 256") { size_x = 256; invocations = 1024; }
	SUBCASE("A 384-invocation ceiling rounds down to 256") { invocations = 384; }
	SUBCASE("8-bit radix fits 16 KB by lowering 512 to 256") {
		invocations = 1024;
		g_gpu_sorting_config.radix_bits = 8;
	}
	// Keep the artificial ceilings strict on this device. The fallback stops at
	// 256, or at an explicit smaller preference.
	const uint64_t thread_limit = MIN(MIN(size_x, invocations),
			MIN(rd->limit_get(RenderingDevice::LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_X),
				rd->limit_get(RenderingDevice::LIMIT_MAX_COMPUTE_WORKGROUP_INVOCATIONS)));
	const uint64_t shared_limit = MIN(shared_memory,
			rd->limit_get(RenderingDevice::LIMIT_MAX_COMPUTE_SHARED_MEMORY_SIZE));
	const uint32_t floor_size = MIN(g_gpu_sorting_config.workgroup_size, 256u);
	uint32_t expected_workgroup_size = g_gpu_sorting_config.workgroup_size;
	while (expected_workgroup_size >= floor_size && (expected_workgroup_size > thread_limit ||
			GPUSortingConstants::radix_scatter_shared_memory_bytes(g_gpu_sorting_config.radix_bits,
				expected_workgroup_size) > shared_limit)) {
		expected_workgroup_size >>= 1;
	}
	if (expected_workgroup_size < floor_size) {
		FAIL("device-adaptation oracle requires a device capable of 256-lane radix sorting");
		return;
	}
	RadixSort::ScopedDeviceLimitsForTesting limits(size_x, invocations, shared_memory);
	CHECK(RadixSort::is_supported(rd));
	SortKeyConfig key_config;
	key_config.key_bits = 64;
	key_config.tile_bits = 32;
	key_config.depth_bits = 32;
	key_config.enable_tie_breaker = false;
	const uint32_t count = 513; // Multiple 256-lane groups plus a partial tail.
	Ref<IGPUSorter> sorter = GPUSorterFactory::create_sorter(
			GPUSorterFactory::ALGORITHM_AUTO, rd, count, key_config);
	CHECK(sorter.is_valid());
	// Test direct initialization even when the factory rejected its probe: this
	// independently catches deletion of initialize()'s adaptation wiring.
	Ref<RadixSort> direct;
	direct.instantiate();
	direct->set_key_config(key_config);
	const Error init_error = direct->initialize(rd, count);
	CHECK(init_error == OK);
	CHECK(direct->get_effective_workgroup_size_for_testing() == expected_workgroup_size);
	if (sorter.is_valid()) {
		CHECK(sorter->supports_indirect());
		Ref<RadixSort> radix = sorter;
		if (radix.is_null()) {
			FAIL("the indirect64 factory must select RadixSort");
			return;
		}
		CHECK(radix->get_effective_workgroup_size_for_testing() == expected_workgroup_size);
	}
	if (init_error != OK) {
		return;
	}
	// Run the sort on both 64-bit paths: the block path where this device builds it, and the adapted legacy kernels.
	auto check_sort = [&](bool p_block) {
		LocalVector<uint64_t> keys;
		LocalVector<uint32_t> values;
		for (uint32_t i = 0; i < count; ++i) {
			keys.push_back((uint64_t((i * 11) % 37) << 32) | (count - i));
			values.push_back(i);
		}
		LocalVector<uint64_t> expected = keys;
		expected.sort();
		GaussianSplatting::IndirectDispatchLayout count_header = {};
		count_header.element_count = count;
		Vector<uint8_t> count_bytes;
		count_bytes.resize(sizeof(count_header));
		memcpy(count_bytes.ptrw(), &count_header, sizeof(count_header));
		struct Buffers {
			RenderingDevice *rd;
			RID keys;
			RID values;
			RID count;
			~Buffers() {
				if (keys.is_valid()) { rd->free(keys); }
				if (values.is_valid()) { rd->free(values); }
				if (count.is_valid()) { rd->free(count); }
			}
		} buffers = { rd, create_storage_buffer(rd, keys), create_storage_buffer(rd, values),
			rd->storage_buffer_create(count_bytes.size(), count_bytes) };
		if (!buffers.keys.is_valid() || !buffers.values.is_valid() || !buffers.count.is_valid()) {
			FAIL("device-adaptation oracle could not create input buffers");
			return;
		}
		const Error sort_error = direct->sort_indirect(buffers.keys, buffers.values, buffers.count);
		// The adapted legacy kernels must sort too: the block path takes this 64-bit sort where the device allows it.
		CHECK(direct->get_last_sort_used_block_path() == p_block);
		CHECK(sort_error == OK);
		if (sort_error != OK) { return; }
		const Vector<uint8_t> key_bytes = rd->buffer_get_data(buffers.keys);
		const Vector<uint8_t> value_bytes = rd->buffer_get_data(buffers.values);
		if (key_bytes.size() != count * sizeof(uint64_t) || value_bytes.size() != count * sizeof(uint32_t)) {
			FAIL("device-adaptation readback has the wrong byte count");
			return;
		}
		const uint64_t *actual = reinterpret_cast<const uint64_t *>(key_bytes.ptr());
		const uint32_t *indices = reinterpret_cast<const uint32_t *>(value_bytes.ptr());
		for (uint32_t i = 0; i < count; ++i) {
			CHECK(actual[i] == expected[i]);
			const bool maps_back = indices[i] < count && keys[indices[i]] == actual[i];
			CHECK(maps_back);
		}
	};
	const String direct_probe = _gs_await_block_probe(rd, direct);
	CHECK_MESSAGE(direct_probe.is_empty(), std::string(direct_probe.utf8().get_data()));
	INFO("block path: ", direct->has_block_path() ? "built" : std::string(direct->get_block_path_unavailable_reason().utf8().get_data()));
	if (direct->has_block_path()) {
		check_sort(true);
	}
	{
		RadixSort::ScopedLegacyKernelsForTesting legacy;
		check_sort(false);
	}
	direct->shutdown();
	if (sorter.is_valid()) { sorter->shutdown(); }
}

// Capacity admission must follow the actual selected workgroup and dispatch-X
// limit. Use the real initialization/factory, not only an arithmetic helper.
TEST_CASE("[GaussianSplatting][GpuSort][RequiresGPU] Radix capacity respects dispatch X after device adaptation (#539)") {
	struct ConfigRestore {
		GPUSortingConfig previous = g_gpu_sorting_config;
		~ConfigRestore() { g_gpu_sorting_config = previous; }
	} config_restore;
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		FAIL("dispatch-capacity oracle requires the GPU harness RenderingDevice");
		return;
	}
	ScopedGpuSortManagerDevice manager_device(rd);
	g_gpu_sorting_config.reset_to_defaults();
	// Default 512 preference under a 256-invocation ceiling: the fallback selects
	// 256, so admission must use 256-thread groups, not the configured 512.
	const uint32_t expected_workgroup_size = 256;
	const uint64_t thread_limit = MIN(rd->limit_get(RenderingDevice::LIMIT_MAX_COMPUTE_WORKGROUP_SIZE_X),
			rd->limit_get(RenderingDevice::LIMIT_MAX_COMPUTE_WORKGROUP_INVOCATIONS));
	const uint64_t shared_limit = rd->limit_get(RenderingDevice::LIMIT_MAX_COMPUTE_SHARED_MEMORY_SIZE);
	if (thread_limit < expected_workgroup_size ||
			GPUSortingConstants::radix_scatter_shared_memory_bytes(g_gpu_sorting_config.radix_bits,
				expected_workgroup_size) > shared_limit ||
			rd->limit_get(RenderingDevice::LIMIT_MAX_COMPUTE_WORKGROUP_COUNT_X) < 2) {
		FAIL("dispatch-capacity oracle requires 256-lane radix support and two dispatch groups");
		return;
	}
	SortKeyConfig key_config;
	key_config.key_bits = 64;
	key_config.tile_bits = 32;
	key_config.depth_bits = 32;
	key_config.enable_tie_breaker = false;
	const uint32_t capacity = 2 * expected_workgroup_size;

	{
		RadixSort::ScopedDeviceLimitsForTesting limits(UINT64_MAX, 256, UINT64_MAX, 2);
		Ref<RadixSort> rejected;
		rejected.instantiate();
		rejected->set_key_config(key_config);
		const Error admission = rejected->initialize(rd, capacity + 1);
		CHECK(admission == ERR_UNAVAILABLE);
		CHECK(rejected->get_max_elements() == 0);
		rejected->shutdown(); // Also frees resources on the deliberately unfixed RED source.
		Ref<IGPUSorter> factory = GPUSorterFactory::create_sorter(
				GPUSorterFactory::ALGORITHM_AUTO, rd, capacity + 1, key_config);
		CHECK(factory.is_null());
		if (factory.is_valid()) { factory->shutdown(); }
	}
	{
		RadixSort::ScopedDeviceLimitsForTesting limits(UINT64_MAX, 256, UINT64_MAX, 0);
		Ref<RadixSort> rejected;
		rejected.instantiate();
		rejected->set_key_config(key_config);
		const Error admission = rejected->initialize(rd, capacity);
		CHECK(admission == ERR_UNAVAILABLE);
		rejected->shutdown();
	}

	RadixSort::ScopedDeviceLimitsForTesting limits(UINT64_MAX, 256, UINT64_MAX, 2);
	Ref<IGPUSorter> factory = GPUSorterFactory::create_sorter(
			GPUSorterFactory::ALGORITHM_AUTO, rd, capacity, key_config);
	if (factory.is_null()) {
		FAIL("dispatch-capacity boundary factory must admit its supported capacity");
		return;
	}
	Ref<RadixSort> boundary = factory;
	if (boundary.is_null()) {
		FAIL("dispatch-capacity boundary factory must select indirect64 RadixSort");
		return;
	}
	CHECK(boundary->get_effective_workgroup_size_for_testing() == expected_workgroup_size);
	CHECK(boundary->get_max_elements() == capacity);

	// Two dispatch groups refuse the block path (its block scan alone dispatches 256): this boundary is the legacy
	// kernels' (the block path's own boundary is the next test).
	CHECK_FALSE(boundary->has_block_path());
	CHECK(boundary->get_block_path_unavailable_reason().contains("dispatch X limit 2 below 256"));
	// Direct and GPU-count paths must sort every record at the legal boundary.
	for (int mode = 0; mode < 2; ++mode) {
		LocalVector<uint64_t> keys;
		LocalVector<uint32_t> values;
		for (uint32_t i = 0; i < capacity; ++i) {
			keys.push_back((uint64_t((i * 11) % 37) << 32) | (capacity - i));
			values.push_back(i);
		}
		LocalVector<uint64_t> expected = keys;
		expected.sort();
		GaussianSplatting::IndirectDispatchLayout header = {};
		header.element_count = capacity;
		Vector<uint8_t> count_bytes;
		count_bytes.resize(sizeof(header));
		memcpy(count_bytes.ptrw(), &header, sizeof(header));
		struct Buffers {
			RenderingDevice *rd;
			RID keys;
			RID values;
			RID count;
			~Buffers() {
				if (keys.is_valid()) { rd->free(keys); }
				if (values.is_valid()) { rd->free(values); }
				if (count.is_valid()) { rd->free(count); }
			}
		} buffers = { rd, create_storage_buffer(rd, keys), create_storage_buffer(rd, values),
			rd->storage_buffer_create(count_bytes.size(), count_bytes) };
		if (!buffers.keys.is_valid() || !buffers.values.is_valid() || !buffers.count.is_valid()) {
			FAIL("dispatch-capacity oracle could not create input buffers");
			return;
		}
		Error sort_error = OK;
		if (mode == 0) {
			sort_error = boundary->sort(buffers.keys, buffers.values, capacity);
		} else {
			sort_error = boundary->sort_indirect(buffers.keys, buffers.values, buffers.count);
			CHECK_FALSE(boundary->get_last_sort_used_block_path());
		}
		CHECK(sort_error == OK);
		if (sort_error != OK) { return; }
		const Vector<uint8_t> key_bytes = rd->buffer_get_data(buffers.keys);
		const Vector<uint8_t> value_bytes = rd->buffer_get_data(buffers.values);
		if (key_bytes.size() != capacity * sizeof(uint64_t) || value_bytes.size() != capacity * sizeof(uint32_t)) {
			FAIL("dispatch-capacity readback has the wrong byte count");
			return;
		}
		for (uint32_t i = 0; i < capacity; ++i) {
			uint64_t actual;
			uint32_t index;
			memcpy(&actual, key_bytes.ptr() + i * sizeof(actual), sizeof(actual));
			memcpy(&index, value_bytes.ptr() + i * sizeof(index), sizeof(index));
			CHECK(actual == expected[i]);
			const bool maps_back = index < capacity && keys[index] == actual;
			CHECK(maps_back);
		}
	}
	boundary->shutdown();
}

// The block path's own dispatch X boundary: its block scan dispatches 256 workgroups, so a limit of 256 groups builds it
// and sorts a full sorter on it (the legacy kernels' capacity at 256 lanes, 65536 keys), and 255 refuses it.
TEST_CASE("[GaussianSplatting][GpuSort][RequiresGPU] Radix block path runs at its dispatch X floor and refuses below it (#539)") {
	struct ConfigRestore {
		GPUSortingConfig previous = g_gpu_sorting_config;
		~ConfigRestore() { g_gpu_sorting_config = previous; }
	} config_restore;
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		FAIL("block-path dispatch boundary requires the GPU harness RenderingDevice");
		return;
	}
	ScopedGpuSortManagerDevice manager_device(rd);
	g_gpu_sorting_config.reset_to_defaults();
	SortKeyConfig key_config;
	key_config.key_bits = 64;
	key_config.tile_bits = 32;
	key_config.depth_bits = 32;
	key_config.enable_tie_breaker = false;
	{
		RadixSort::ScopedDeviceLimitsForTesting limits(UINT64_MAX, 256, UINT64_MAX, 255);
		Ref<RadixSort> below;
		below.instantiate();
		below->set_key_config(key_config);
		CHECK(below->initialize(rd, 255u * 256u) == OK);
		CHECK_FALSE(below->has_block_path());
		CHECK(below->get_block_path_unavailable_reason().contains("dispatch X limit 255 below 256"));
		below->shutdown();
	}
	RadixSort::ScopedDeviceLimitsForTesting limits(UINT64_MAX, 256, UINT64_MAX, 256);
	const uint32_t capacity = 256u * 256u;
	Ref<RadixSort> boundary;
	boundary.instantiate();
	boundary->set_key_config(key_config);
	if (boundary->initialize(rd, capacity) != OK) {
		FAIL("RadixSort did not initialize at 256 dispatch groups");
		return;
	}
	const String boundary_probe = _gs_await_block_probe(rd, boundary);
	CHECK_MESSAGE(boundary_probe.is_empty(), std::string(boundary_probe.utf8().get_data()));
	if (!boundary->has_block_path()) {
		FAIL("no block path at 256 dispatch groups: ", std::string(boundary->get_block_path_unavailable_reason().utf8().get_data()));
		boundary->shutdown();
		return;
	}
	LocalVector<uint64_t> keys;
	LocalVector<uint32_t> values;
	for (uint32_t i = 0; i < capacity; ++i) {
		keys.push_back((uint64_t((i * 11u) % 37u) << 32) | (capacity - i));
		values.push_back(i);
	}
	LocalVector<uint32_t> order;
	for (uint32_t i = 0; i < capacity; ++i) { order.push_back(i); }
	std::stable_sort(order.ptr(), order.ptr() + capacity, [&](uint32_t a, uint32_t b) { return keys[a] < keys[b]; });
	GaussianSplatting::IndirectDispatchLayout header = {};
	header.element_count = capacity;
	Vector<uint8_t> header_bytes;
	header_bytes.resize(sizeof(header));
	memcpy(header_bytes.ptrw(), &header, sizeof(header));
	RID kb = create_storage_buffer(rd, keys);
	RID vb = create_storage_buffer(rd, values);
	RID cb = rd->storage_buffer_create(header_bytes.size(), header_bytes);
	if (kb.is_valid() && vb.is_valid() && cb.is_valid()) {
		CHECK(boundary->sort_indirect(kb, vb, cb) == OK);
		CHECK(boundary->get_last_sort_used_block_path());
		const Vector<uint8_t> key_bytes = rd->buffer_get_data(kb);
		const Vector<uint8_t> value_bytes = rd->buffer_get_data(vb);
		if (key_bytes.size() == int64_t(capacity * sizeof(uint64_t)) && value_bytes.size() == int64_t(capacity * sizeof(uint32_t))) {
			const uint64_t *sorted_keys = reinterpret_cast<const uint64_t *>(key_bytes.ptr());
			const uint32_t *sorted_values = reinterpret_cast<const uint32_t *>(value_bytes.ptr());
			uint32_t wrong = 0;
			for (uint32_t i = 0; i < capacity; ++i) {
				wrong += (sorted_keys[i] != keys[order[i]] || sorted_values[i] != order[i]) ? 1u : 0u;
			}
			CHECK(wrong == 0u);
		} else {
			FAIL("readback has the wrong byte count");
		}
	} else {
		FAIL("buffer allocation failed");
	}
	const RID owned[] = { kb, vb, cb };
	for (const RID &rid : owned) {
		if (rid.is_valid()) { rd->free(rid); }
	}
	boundary->shutdown();
}

// Regression guard for the 8-bit radix path: with 256 histogram/scatter bins, the per-bin shader
// loops must be STRIDED over WORKGROUP_SIZE. A naive `tid < RADIX_SIZE` guard only covers the first
// WORKGROUP_SIZE bins, silently corrupting the sort at workgroup_size 64/128. This test sorts keys
// whose bytes span HIGH digit values (>= 128) so those high bins are exercised, and checks the GPU
// output against a CPU reference at every allowed workgroup_size.
// #622: [GpuSort] tag opts this 8-bit radix sort-order oracle into the required
// GpuSorting harness batch (see the note on "GPU Bitonic Sorting" above). It
// checks the GPU output against a CPU-sorted reference at every workgroup size,
// so a wrong sort at any bin count turns the required batch RED.
TEST_CASE("[GaussianSplatting][GpuSort][RequiresGPU] Radix sort 8-bit is correct at all workgroup sizes") {
	struct GPUSortingConfigRestore {
		GPUSortingConfig previous_config;
		~GPUSortingConfigRestore() { g_gpu_sorting_config = previous_config; }
	} restore = { g_gpu_sorting_config };

	RenderingDevice *rd = RenderingDevice::get_singleton();
	bool owns_local_device = false;
	if (!rd) {
		RenderingServer *rs = RenderingServer::get_singleton();
		if (rs) {
			rd = rs->create_local_rendering_device();
			owns_local_device = rd != nullptr;
		}
	}
	if (!rd) {
		MESSAGE("Skipping 8-bit radix sort test - no RenderingDevice available");
		return;
	}

	// #754: route create_sorter()'s device-acquisition chain onto `rd`. Without it
	// every workgroup size fails to init (ERR_CANT_CREATE) for the SAME reason on
	// every GPU, so `verified` is always 0 and the case asserts nothing -- masking
	// whether 8-bit radix is genuinely unsupported. With the device wired, the loop
	// runs the real per-workgroup order CHECKs where 8-bit IS supported, and the
	// verified==0 branch below verifies the supported fallback where it is not.
	ScopedGpuSortManagerDevice manager_device(rd);

	LocalVector<uint32_t> base_keys;
	base_keys.push_back(0xFF000001u);
	base_keys.push_back(0x80C04020u);
	base_keys.push_back(0x000000FFu);
	base_keys.push_back(0x01FF0080u);
	base_keys.push_back(0xC0C0C0C0u);
	base_keys.push_back(0x00018000u);
	base_keys.push_back(0xFFFFFFFFu);
	base_keys.push_back(0x00000000u);
	base_keys.push_back(0x7F80FE01u);
	base_keys.push_back(0x40404040u);
	const uint32_t count = base_keys.size();

	LocalVector<uint32_t> expected_keys = base_keys;
	expected_keys.sort(); // ascending reference order

	const uint32_t workgroup_sizes[] = { 64u, 128u, 256u, 512u };
	uint32_t verified = 0u;
	for (uint32_t wg : workgroup_sizes) {
		g_gpu_sorting_config.reset_to_defaults();
		g_gpu_sorting_config.radix_bits = 8;
		g_gpu_sorting_config.workgroup_size = wg;

		SortKeyConfig key_config;
		key_config.key_bits = 32;
		key_config.tile_bits = 16;
		key_config.depth_bits = 16;
		key_config.enable_tie_breaker = false;

		Ref<IGPUSorter> sorter = GPUSorterFactory::create_sorter(
				GPUSorterFactory::ALGORITHM_RADIX, rd, count, key_config);
		if (!sorter.is_valid()) {
			MESSAGE(vformat("Skipping 8-bit radix at workgroup_size=%d (unsupported on this GPU)", wg));
			continue;
		}

		LocalVector<uint32_t> keys = base_keys;
		LocalVector<uint32_t> values;
		values.resize(count);
		for (uint32_t i = 0; i < count; i++) {
			values[i] = i;
		}

		RID keys_buffer = create_storage_buffer(rd, keys);
		RID values_buffer = create_storage_buffer(rd, values);

		Error err = sorter->sort(keys_buffer, values_buffer, count);
		CHECK(err == OK);
		if (err == OK) {
			Vector<uint8_t> keys_result = rd->buffer_get_data(keys_buffer, 0, count * sizeof(uint32_t));
			Vector<uint8_t> values_result = rd->buffer_get_data(values_buffer, 0, count * sizeof(uint32_t));
			const uint32_t *sorted_keys = (const uint32_t *)keys_result.ptr();
			const uint32_t *sorted_values = (const uint32_t *)values_result.ptr();
			for (uint32_t i = 0; i < count; i++) {
				// (1) ascending order matches the CPU reference; (2) the carried value still points
				// back to the original key (proves the scatter moved key+value together).
				CHECK_MESSAGE(sorted_keys[i] == expected_keys[i],
						vformat("8-bit radix wg=%d pos %d: got 0x%08X expected 0x%08X", wg, i, sorted_keys[i], expected_keys[i]));
				// Compute the boolean separately: doctest cannot decompose a compound `a && b` inside CHECK.
				const bool value_maps_back = sorted_values[i] < count && base_keys[sorted_values[i]] == sorted_keys[i];
				CHECK_MESSAGE(value_maps_back,
						vformat("8-bit radix wg=%d pos %d: value %d does not map back to key 0x%08X", wg, i, sorted_values[i], sorted_keys[i]));
			}
			verified++;
		}

		SortingMetrics metrics = sorter->get_metrics();
		CHECK(metrics.last_radix_bits == 8u);
		CHECK(metrics.last_pass_count == 4u); // 32-bit key / 8-bit radix = 4 passes

		rd->free(keys_buffer);
		rd->free(values_buffer);
		sorter->shutdown();
		sorter.unref();
	}

	// #754 (Part B): if every workgroup size was rejected by the runtime probes
	// (descriptor / shared-memory / workgroup limits), 8-bit radix is unsupported on
	// this GPU -- e.g. its 256 histogram bins exceed the compute shared-memory budget
	// on an RTX 3090. That is the DOCUMENTED production fallback: the factory returns
	// an invalid 8-bit sorter and the sort path keeps the supported 4-bit default
	// (DEFAULT_RADIX_BITS). The previous behaviour just emitted a MESSAGE and returned
	// with ZERO assertions, which the #695/#696 anti-hollow audit rejects for this
	// REQUIRED batch AND which left the "oracle" proving nothing about sort order on
	// low-capability GPUs. Instead, assert that the supported 4-bit fallback actually
	// sorts the SAME keys into the SAME reference order, so this case remains a genuine
	// order oracle regardless of whether 8-bit is available. (When at least one 8-bit
	// variant was supported, the per-iteration CHECKs above already validated
	// correctness and this branch is skipped.)
	if (verified == 0u) {
		MESSAGE("8-bit radix unsupported at every workgroup size on this GPU; verifying the supported 4-bit radix fallback instead");

		g_gpu_sorting_config.reset_to_defaults(); // DEFAULT_RADIX_BITS == 4 (supported)

		SortKeyConfig fb_key_config;
		fb_key_config.key_bits = 32;
		fb_key_config.tile_bits = 16;
		fb_key_config.depth_bits = 16;
		fb_key_config.enable_tie_breaker = false;

		Ref<IGPUSorter> fb_sorter = GPUSorterFactory::create_sorter(
				GPUSorterFactory::ALGORITHM_RADIX, rd, count, fb_key_config);
		// The 4-bit radix path is the shipped default and must build wherever the
		// 8-bit path does not; an invalid sorter here is a real defect, not a
		// capability gap, so this is a hard CHECK.
		CHECK(fb_sorter.is_valid());
		if (fb_sorter.is_valid()) {
			LocalVector<uint32_t> fb_keys = base_keys;
			LocalVector<uint32_t> fb_values;
			fb_values.resize(count);
			for (uint32_t i = 0; i < count; i++) {
				fb_values[i] = i;
			}

			RID fb_keys_buffer = create_storage_buffer(rd, fb_keys);
			RID fb_values_buffer = create_storage_buffer(rd, fb_values);

			Error fb_err = fb_sorter->sort(fb_keys_buffer, fb_values_buffer, count);
			CHECK(fb_err == OK);
			if (fb_err == OK) {
				Vector<uint8_t> keys_result = rd->buffer_get_data(fb_keys_buffer, 0, count * sizeof(uint32_t));
				Vector<uint8_t> values_result = rd->buffer_get_data(fb_values_buffer, 0, count * sizeof(uint32_t));
				const uint32_t *sorted_keys = (const uint32_t *)keys_result.ptr();
				const uint32_t *sorted_values = (const uint32_t *)values_result.ptr();
				for (uint32_t i = 0; i < count; i++) {
					// Same discriminating checks as the 8-bit loop: (1) ascending order
					// matches the CPU reference; (2) the carried value maps back to its key.
					CHECK_MESSAGE(sorted_keys[i] == expected_keys[i],
							vformat("4-bit radix fallback pos %d: got 0x%08X expected 0x%08X", i, sorted_keys[i], expected_keys[i]));
					const bool value_maps_back = sorted_values[i] < count && base_keys[sorted_values[i]] == sorted_keys[i];
					CHECK_MESSAGE(value_maps_back,
							vformat("4-bit radix fallback pos %d: value %d does not map back to key 0x%08X", i, sorted_values[i], sorted_keys[i]));
				}
				SortingMetrics fb_metrics = fb_sorter->get_metrics();
				CHECK(fb_metrics.last_radix_bits == 4u);
			}

			rd->free(fb_keys_buffer);
			rd->free(fb_values_buffer);
			fb_sorter->shutdown();
			fb_sorter.unref();
		}
	}

	if (owns_local_device) {
		memdelete(rd);
	}
}

// ---------------------------------------------------------------------------
// C4b (G4), Channel B: instance-count overflow_flag stickiness (PR #508 review).
//
// The async instance-count readback is gated on !pending, so a clamp on a frame whose readback
// is skipped would be lost if instance_count.overflow_flag were overwritten per-frame: a later
// sample reads 0 and the clamp is silent. instance_count_clamp.glsl now ACCUMULATES the flag
// (atomicMax) until the CPU consumes it (consume_overflow_flag). This test drives the REAL
// shader over the N / N+1 / N+2 sequence from the review and asserts the N+1 overflow is still
// visible at N+2 -- pre-fix this readback returned 0 (missed); post-fix it returns 1 (caught).
// ---------------------------------------------------------------------------
static inline RID gs_compile_instance_count_clamp_shader(RenderingDevice *p_rd) {
	InstanceCountClampShaderRD clamp_shader_source;
	Vector<String> versions;
	versions.push_back("");
	clamp_shader_source.initialize(versions);

	RID version = clamp_shader_source.version_create();
	if (!version.is_valid()) {
		return RID();
	}
	RS::ShaderNativeSourceCode native = clamp_shader_source.version_get_native_source_code(version);
	clamp_shader_source.version_free(version);
	if (native.versions.is_empty() || native.versions[0].stages.is_empty()) {
		return RID();
	}
	String compute_source;
	for (int i = 0; i < native.versions[0].stages.size(); i++) {
		if (native.versions[0].stages[i].name == "compute") {
			compute_source = native.versions[0].stages[i].code;
			break;
		}
	}
	if (compute_source.is_empty()) {
		return RID();
	}
	RID shader;
	GaussianSplatting::ComputeInfrastructure::StageResult result =
			GaussianSplatting::ComputeInfrastructure::compile_compute_shader_from_source(
					p_rd, "Test.InstanceCountClamp", compute_source, "TestInstanceCountClamp", shader);
	if (!result.ok()) {
		return RID();
	}
	return shader;
}

TEST_CASE("[GaussianSplatting][GPUSortPipeline][RequiresGPU] Instance-count overflow_flag is sticky across a skipped async readback (C4b/G4 miss-fix)") {
	// Prefer the harness/global device (the --gs-gpu-test runner initializes one and exposes it
	// via RenderingDevice::get_singleton() with no RenderingServer); fall back to a local device.
	RenderingDevice *rd = RenderingDevice::get_singleton();
	bool owns_local_device = false;
	if (rd == nullptr) {
		if (RenderingServer *rs = RenderingServer::get_singleton()) {
			rd = rs->create_local_rendering_device();
			owns_local_device = true;
		}
	}
	if (rd == nullptr) {
		MESSAGE("Skipping C4b sticky overflow test - no RenderingDevice available");
		return;
	}

	RID shader = gs_compile_instance_count_clamp_shader(rd);
	if (!shader.is_valid()) {
		if (owns_local_device) {
			memdelete(rd);
		}
		FAIL("Failed to compile instance_count_clamp shader");
		return;
	}
	RID pipeline = rd->compute_pipeline_create(shader);
	if (!pipeline.is_valid()) {
		rd->free(shader);
		if (owns_local_device) {
			memdelete(rd);
		}
		FAIL("Failed to create instance_count_clamp pipeline");
		return;
	}

	// binding 0: CounterBuffer { visible_splat_count, overflowed_splats }
	Vector<uint8_t> counter_init;
	counter_init.resize(2 * sizeof(uint32_t));
	counter_init.fill(0);
	RID counter_buffer = rd->storage_buffer_create(counter_init.size(), counter_init);

	// bindings 1 (indirect) and 3 (instance_count): IndirectDispatchLayout, zero-initialized to
	// mirror the production zero-init (so the sticky accumulate never reads uninitialized memory).
	Vector<uint8_t> layout_init;
	layout_init.resize(sizeof(GaussianSplatting::IndirectDispatchLayout));
	layout_init.fill(0);
	RID indirect_buffer = rd->storage_buffer_create(layout_init.size(), layout_init);
	RID instance_count_buffer = rd->storage_buffer_create(layout_init.size(), layout_init);

	// binding 2: Params UBO (full InstanceDepthParamsGPU, as bound in production).
	Vector<uint8_t> params_init;
	params_init.resize(sizeof(InstanceDepthParamsGPU));
	params_init.fill(0);
	RID params_buffer = rd->uniform_buffer_create(params_init.size(), params_init);

	Vector<RD::Uniform> uniforms;
	{
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		u.binding = 0;
		u.append_id(counter_buffer);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		u.binding = 1;
		u.append_id(indirect_buffer);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_UNIFORM_BUFFER;
		u.binding = 2;
		u.append_id(params_buffer);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		u.binding = 3;
		u.append_id(instance_count_buffer);
		uniforms.push_back(u);
	}
	RID uniform_set = rd->uniform_set_create(uniforms, shader, 0);
	if (!uniform_set.is_valid()) {
		rd->free(params_buffer);
		rd->free(instance_count_buffer);
		rd->free(indirect_buffer);
		rd->free(counter_buffer);
		rd->free(pipeline);
		rd->free(shader);
		if (owns_local_device) {
			memdelete(rd);
		}
		FAIL("Failed to create instance_count_clamp uniform set");
		return;
	}

	const uint32_t kMaxVisible = 64u;

	// Runs one clamp "frame": sets the visible count and consume signal, dispatches the real
	// shader, and reads back the sticky instance_count.overflow_flag.
	auto run_clamp_frame = [&](uint32_t p_raw_count, uint32_t p_consume) -> uint32_t {
		uint32_t counter_vals[2] = { p_raw_count, 0u };
		rd->buffer_update(counter_buffer, 0, sizeof(counter_vals), counter_vals);
		rd->buffer_update(params_buffer,
				(uint32_t)offsetof(InstanceDepthParamsGPU, max_visible_splats),
				sizeof(uint32_t), &kMaxVisible);
		rd->buffer_update(params_buffer,
				(uint32_t)offsetof(InstanceDepthParamsGPU, consume_overflow_flag),
				sizeof(uint32_t), &p_consume);

		int64_t compute_list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(compute_list, pipeline);
		rd->compute_list_bind_uniform_set(compute_list, uniform_set, 0);
		rd->compute_list_dispatch(compute_list, 1, 1, 1);
		rd->compute_list_end();
		// buffer_get_data() below calls _flush_and_stall_for_all_frames(), which submits and
		// waits for the recorded buffer_update + dispatch, so no explicit submit()/sync() is
		// needed (and none is safe on the harness's primary device).
		Vector<uint8_t> data = rd->buffer_get_data(instance_count_buffer,
				(uint32_t)offsetof(GaussianSplatting::IndirectDispatchLayout, overflow_flag),
				sizeof(uint32_t));
		uint32_t flag = 0u;
		if (data.size() >= (int)sizeof(uint32_t)) {
			std::memcpy(&flag, data.ptr(), sizeof(uint32_t));
		}
		return flag;
	};

	// Frame N: an async readback is ENQUEUED this frame (so the next frame's clamp gets
	// consume=1). No overflow (raw 32 <= max 64). The sticky flag reads 0.
	uint32_t flag_N = run_clamp_frame(32u, 1u);
	CHECK(flag_N == 0u);

	// Frame N+1: the ONLY frame that clamps (raw 4096 > max 64). consume=1 because frame N was
	// enqueued. The readback for this frame is SKIPPED (a prior readback is still pending), so
	// nothing consumes the flag afterwards. The clamp raises the flag to 1.
	uint32_t flag_Np1 = run_clamp_frame(4096u, 1u);
	CHECK(flag_Np1 == 1u);

	// Frame N+2: no overflow (raw 32 <= max 64). consume=0 because frame N+1 was NOT enqueued,
	// so the shader ACCUMULATES rather than resets. The N+2 async readback samples the buffer:
	//   * post-fix (sticky atomicMax): the flag is STILL 1 -> the N+1 clamp is CAUGHT.
	//   * pre-fix (per-frame overwrite): the flag would be 0 -> the N+1 clamp is MISSED.
	uint32_t flag_Np2 = run_clamp_frame(32u, 0u);
	CHECK(flag_Np2 == 1u); // discriminating assertion: 1 post-fix, 0 pre-fix.

	// End-to-end: feed the N+2 sample into the production CPU readback path and confirm it bumps
	// the persistent overflow-event counter (0 -> 1). Pre-fix the payload carries 0 and the
	// counter stays 0 (the silent miss the review flagged).
	Ref<GPUSortingPipeline> cpu_pipeline;
	cpu_pipeline.instantiate();
	if (cpu_pipeline.is_valid()) {
		CHECK(cpu_pipeline->get_instance_count_overflow_events() == 0u);
		auto &count_state = cpu_pipeline->_test_instance_count_readback_state();
		count_state.pending = true;
		count_state.generation = 3;
		count_state.pending_frame_counter = 202;
		cpu_pipeline->_test_set_last_instance_visible_splat_count_state(0, false, 0);
		Vector<uint8_t> full_sample = rd->buffer_get_data(instance_count_buffer, 0,
				sizeof(GaussianSplatting::IndirectDispatchLayout));
		cpu_pipeline->_on_instance_count_readback(full_sample, 3);
		CHECK(cpu_pipeline->get_instance_count_overflow_events() == 1u);
	}

	rd->free(uniform_set);
	rd->free(params_buffer);
	rd->free(instance_count_buffer);
	rd->free(indirect_buffer);
	rd->free(counter_buffer);
	rd->free(pipeline);
	rd->free(shader);
	if (owns_local_device) {
		memdelete(rd);
	}
}

// GPU-003 (refs #922): repeated GPU-sorter init failures must not latch GPU
// sorting off for the rest of the session. The audited defect: after
// kSorterInitMaxFailures (5) failed creation attempts, refresh_gpu_sorter()
// early-returns forever, so ~5 seconds of transient VRAM pressure at startup
// permanently disables GPU sorting -- and the instance route has no CPU
// fallback (sort_fallback_policy.h: REUSE_PREVIOUS_SORT then FAIL), so splats
// freeze at the last sorted order or stop rendering for the session.
//
// This case drives five REAL sorter-init failures through
// RenderSortingOrchestrator::refresh_gpu_sorter (a null sorting_pipeline makes
// every creation attempt fail deterministically -- the audit's OOM-injection
// stand-in; the failing orchestrator shares the renderer's central
// SortingState), then gives the renderer's own working pipeline a recovery
// window far larger than any backoff interval. The sorter must be rebuilt, the
// failure counter must reset, and the degraded state must have been surfaced
// as a RenderingError (diagnostics), not only as a log line.
//
// Tag note: [GpuSort] before [RequiresGPU] places this case in the GPU
// harness's required "GpuSorting" batch (filter "*Sort*][RequiresGPU]*").
TEST_CASE("[GaussianSplatting][GpuSort][RequiresGPU] Sorter init failure backoff recovers instead of permanently disabling GPU sorting") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	bool owns_local_device = false;
	if (!rd) {
		RenderingServer *rs = RenderingServer::get_singleton();
		if (rs) {
			rd = rs->create_local_rendering_device();
			owns_local_device = rd != nullptr;
		}
	}
	if (!rd) {
		// #595: no silent environment skip in a required-batch case. The
		// GpuSorting harness batch guarantees a device; a missing one is a
		// harness defect, not a skippable precondition (same contract as the
		// [SceneTree][RequiresGPU] cases).
		FAIL("RenderingDevice unavailable in a [GpuSort][RequiresGPU] case - the GpuSorting batch guarantees a device");
		return;
	}

	{
		// Route the sorter's manager-acquired submission device at the test
		// device (same contract as the sort-order oracles above, #754).
		ScopedGpuSortManagerDevice manager_scope(rd);
		REQUIRE(manager_scope.is_valid());

		Ref<GaussianSplatRenderer> renderer;
		renderer.instantiate(rd);
		CHECK(renderer.is_valid());
		if (renderer.is_valid()) {
			renderer->initialize();

			GaussianSplatRenderer::SortingState &sorting_state = renderer->get_sorting_state();
			GaussianSplatRenderer::FrameState &frame_state = renderer->get_frame_state();

			// Sanity: this environment can build a GPU sorter at all; otherwise
			// the recovery assertion below could not discriminate
			// latch-vs-environment.
			sorting_state.sorter_needs_rebuild = true;
			renderer->refresh_gpu_sorter("gpu003_sanity");
			if (!sorting_state.gpu_sorter.is_valid()) {
				// #595: the harness device must be able to build a sorter (the
				// sort-order oracles in this batch already rely on that); a
				// silent skip here would hollow out the recovery assertions.
				FAIL("GpuSorting batch device could not build a GPU sorter - the recovery repro cannot discriminate");
			} else {
				// Failure injector: an orchestrator with a null sorting_pipeline
				// fails every sorter creation attempt while mutating the
				// renderer's shared SortingState.
				Ref<GPUCuller> culler;
				culler.instantiate();
				REQUIRE(culler.is_valid());
				Vector<RenderingError> recorded_errors;
				RenderSortingOrchestrator::Dependencies failing_deps;
				failing_deps.renderer = renderer.ptr();
				failing_deps.gpu_culler = culler.ptr();
				failing_deps.sorting_pipeline = nullptr; // forces every init attempt to fail
				failing_deps.performance_settings = &renderer->get_performance_settings();
				failing_deps.test_data_state = &renderer->get_test_data_state();
				failing_deps.device_state = &renderer->get_device_state();
				failing_deps.cull_for_view = [](const Transform3D &, const Projection &, const Size2i &) {
					return GaussianRenderState::CullStageOutput();
				};
				failing_deps.record_rendering_error = [&recorded_errors](const RenderingError &p_error) {
					recorded_errors.push_back(p_error);
				};
				failing_deps.ensure_rendering_device = [](const char *) { return true; };
				ERR_PRINT_OFF; // the ctor rejects the null pipeline with an ERR_FAIL, deliberately
				RenderSortingOrchestrator failing_orchestrator(failing_deps);
				ERR_PRINT_ON;

				// Five failed attempts, each with any plausible backoff window
				// fully elapsed. (The failure cap is 5 on the audited head; keep
				// the literal so this repro compiles unchanged on the pre-fix
				// base.)
				// No manual sorter_needs_rebuild re-arming below this point: the
				// per-frame production path (sort_gaussians_for_view) only calls
				// refresh_gpu_sorter while that flag is true, so the recovery
				// contract under test INCLUDES the failure path leaving the flag
				// armed. A test that re-armed it by hand would pass even if
				// production probing were stranded (Codex R1, P2).
				ERR_PRINT_OFF; // expected [GPU Sort] failure spam
				for (uint32_t attempt = 0; attempt < 5; attempt++) {
					frame_state.frame_counter += 100000;
					failing_orchestrator.refresh_gpu_sorter("gpu003_forced_failure");
					CHECK_FALSE(sorting_state.gpu_sorter.is_valid());
				}
				ERR_PRINT_ON;
				CHECK_MESSAGE(sorting_state.sorter_init_failure_count == 5,
						"five forced sorter-init failures must all be recorded");
				CHECK_MESSAGE(sorting_state.sorter_needs_rebuild,
						"a failed sorter build must leave sorter_needs_rebuild armed so the "
						"per-frame sort path keeps routing into the recovery probe (GPU-003)");
				CHECK_MESSAGE(!recorded_errors.is_empty(),
						"reaching the sorter-init failure cap must surface a RenderingError "
						"through diagnostics, not only a log line (GPU-003)");

				// Recovery: the working pipeline was there all along, and far
				// more frames elapse than ANY sane backoff interval. The
				// renderer must retry and rebuild the sorter instead of staying
				// latched off for the rest of the session.
				frame_state.frame_counter += 1000000;
				renderer->refresh_gpu_sorter("gpu003_recovery_probe");
				CHECK_MESSAGE(sorting_state.gpu_sorter.is_valid(),
						"sorter init must be retried after the backoff window instead of "
						"being permanently disabled for the session (GPU-003)");
				CHECK_MESSAGE(sorting_state.sorter_init_failure_count == 0,
						"a successful sorter rebuild must reset the failure counter");

				// Frame-counter wrap must not reopen the backoff window early
				// (Codex R2 P2). frame_counter is 32-bit: record one failure
				// just below UINT32_MAX, then cross the wrap while still inside
				// the 60-frame base backoff. The modular delta (30) must keep
				// the probe closed -- a zero-extended uint64 subtraction would
				// compute a huge delta and retry immediately. Crossing the
				// boundary afterwards must reopen it.
				frame_state.frame_counter = 4294967286u; // UINT32_MAX - 9
				ERR_PRINT_OFF; // expected [GPU Sort] failure warning
				failing_orchestrator.refresh_gpu_sorter("gpu003_wrap_failure");
				ERR_PRINT_ON;
				CHECK_FALSE(sorting_state.gpu_sorter.is_valid());
				CHECK(sorting_state.sorter_init_failure_count == 1);
				frame_state.frame_counter += 30u; // wraps to 20; modular delta = 30 < 60
				renderer->refresh_gpu_sorter("gpu003_wrap_backoff_probe");
				CHECK_MESSAGE(!sorting_state.gpu_sorter.is_valid(),
						"a frame-counter wrap inside the backoff window must not reopen "
						"the recovery probe early (GPU-003 wrap safety)");
				frame_state.frame_counter += 100u; // modular delta = 130 >= 60 -> eligible
				renderer->refresh_gpu_sorter("gpu003_wrap_recovery");
				CHECK_MESSAGE(sorting_state.gpu_sorter.is_valid(),
						"once the modular backoff boundary passes, the probe must retry "
						"and recover across the wrap");
				CHECK(sorting_state.sorter_init_failure_count == 0);
			}
			renderer.unref();
		}
	}

	if (owns_local_device) {
		memdelete(rd);
	}
}

// PR #1205 review: registered chunks are shared by every instance of an asset, so the
// chunk's sh_limit cannot carry a per-instance LOD. The REAL depth_compute shader must
// derive each splat reference's SH limit from the visible instance's resolved LOD
// (InstanceDataGPU.lod[0]) and the host policy word, capped by the chunk limit.
// Pre-fix both instances of the one shared chunk received chunk.sh_limit (4, 4).
static inline RID gs_compile_depth_compute_shader(RenderingDevice *p_rd) {
	DepthComputeShaderRD source;
	Vector<String> versions;
	versions.push_back("");
	source.initialize(versions);
	RID version = source.version_create();
	if (!version.is_valid()) {
		return RID();
	}
	RS::ShaderNativeSourceCode native = source.version_get_native_source_code(version);
	source.version_free(version);
	if (native.versions.is_empty()) {
		return RID();
	}
	String compute_source;
	for (int i = 0; i < native.versions[0].stages.size(); i++) {
		if (native.versions[0].stages[i].name == "compute") {
			compute_source = native.versions[0].stages[i].code;
			break;
		}
	}
	const int version_pos = compute_source.find("#version");
	const int newline_pos = version_pos < 0 ? -1 : compute_source.find("\n", version_pos);
	if (newline_pos < 0) {
		return RID();
	}
	// Same preamble the production pipeline injects (gpu_sorting_pipeline.cpp).
	compute_source = compute_source.substr(0, newline_pos + 1) + "#define GS_SORT_PAD_DEPTH_VALUE " +
			String::num_scientific(GaussianSplatting::kSortPadDepth) + "\n" + compute_source.substr(newline_pos + 1);
	RID shader;
	GaussianSplatting::ComputeInfrastructure::StageResult result =
			GaussianSplatting::ComputeInfrastructure::compile_compute_shader_from_source(
					p_rd, "Test.InstanceDepth", compute_source, "TestInstanceDepth", shader);
	return result.ok() ? shader : RID();
}

TEST_CASE("[GaussianSplatting][GPUSortPipeline][RequiresGPU] Instance depth pass gives each instance of a shared chunk its own LOD SH limit") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (rd == nullptr) {
		FAIL("RenderingDevice unavailable in a [RequiresGPU] case");
		return;
	}
	RID shader = gs_compile_depth_compute_shader(rd);
	if (!shader.is_valid()) {
		FAIL("Failed to compile depth_compute shader");
		return;
	}
	RID pipeline = rd->compute_pipeline_create(shader);

	// One gaussian in one chunk, visible to two instances at different resolved LODs.
	Vector<uint8_t> atlas_bytes;
	atlas_bytes.resize(sizeof(PackedGaussian));
	atlas_bytes.fill(0);
	PackedGaussian *gaussian = reinterpret_cast<PackedGaussian *>(atlas_bytes.ptrw());
	gaussian->position[2] = -5.0f;
	gaussian->opacity = 1.0f;
	gaussian->scale[0] = 0.1f;
	gaussian->scale[1] = 0.1f;
	gaussian->scale[2] = 0.1f;
	gaussian->rotation[3] = 1.0f;

	const uint32_t instance_lods[2] = { 0u, 2u };
	Vector<uint8_t> instance_bytes;
	instance_bytes.resize(2 * sizeof(InstanceDataGPU));
	instance_bytes.fill(0);
	InstanceDataGPU *instances = reinterpret_cast<InstanceDataGPU *>(instance_bytes.ptrw());
	for (uint32_t i = 0; i < 2; i++) {
		instances[i].rotation[3] = 1.0f;
		instances[i].inv_rotation[3] = 1.0f;
		instances[i].translation_scale[3] = 1.0f;
		instances[i].params[0] = 1.0f;
		instances[i].params[1] = 1.0f;
		instances[i].ids[1] = GS_INSTANCE_FLAG_ROTATION_IDENTITY | GS_INSTANCE_FLAG_SCALE_IDENTITY |
				GS_INSTANCE_FLAG_TRANSLATION_ZERO;
		instances[i].lod[0] = instance_lods[i];
	}

	Vector<uint8_t> chunk_bytes;
	chunk_bytes.resize(sizeof(ChunkMetaGPU));
	chunk_bytes.fill(0);
	ChunkMetaGPU *chunk = reinterpret_cast<ChunkMetaGPU *>(chunk_bytes.ptrw());
	chunk->splat_count = 1;
	chunk->bounds_radius_local = 1.0f;

	Vector<uint8_t> visible_bytes;
	visible_bytes.resize(2 * sizeof(VisibleChunkRefGPU));
	VisibleChunkRefGPU *visible = reinterpret_cast<VisibleChunkRefGPU *>(visible_bytes.ptrw());
	visible[0].instance_id = 0u;
	visible[0].chunk_id = 0u;
	visible[1].instance_id = 1u;
	visible[1].chunk_id = 0u;

	// Four slots each: splat refs and sort keys are 8 bytes, sort values 4 bytes.
	Vector<uint8_t> zero_refs;
	zero_refs.resize(4 * sizeof(SplatRefGPU));
	zero_refs.fill(0);
	Vector<uint8_t> zero_values;
	zero_values.resize(4 * sizeof(uint32_t));
	zero_values.fill(0);
	Vector<uint8_t> zero_counter;
	zero_counter.resize(2 * sizeof(uint32_t));
	zero_counter.fill(0);
	Vector<uint8_t> params_bytes;
	params_bytes.resize(sizeof(InstanceDepthParamsGPU));
	params_bytes.fill(0);

	RID atlas_buffer = rd->storage_buffer_create(atlas_bytes.size(), atlas_bytes);
	RID instance_buffer = rd->storage_buffer_create(instance_bytes.size(), instance_bytes);
	RID chunk_buffer = rd->storage_buffer_create(chunk_bytes.size(), chunk_bytes);
	RID visible_buffer = rd->storage_buffer_create(visible_bytes.size(), visible_bytes);
	RID ref_buffer = rd->storage_buffer_create(zero_refs.size(), zero_refs);
	RID key_buffer = rd->storage_buffer_create(zero_refs.size(), zero_refs);
	RID value_buffer = rd->storage_buffer_create(zero_values.size(), zero_values);
	RID counter_buffer = rd->storage_buffer_create(zero_counter.size(), zero_counter);
	RID params_buffer = rd->uniform_buffer_create(params_bytes.size(), params_bytes);
    const RegionOverrideGPU neutral_region = GSRegionOverrideBuffer::neutral();
    Vector<uint8_t> region_bytes; region_bytes.resize(sizeof(neutral_region)); memcpy(region_bytes.ptrw(), &neutral_region, sizeof(neutral_region));
    RID region_buffer = rd->storage_buffer_create(region_bytes.size(), region_bytes);

	Vector<RD::Uniform> uniforms;
	const RID storage[] = { atlas_buffer, RID(), instance_buffer, chunk_buffer, visible_buffer, ref_buffer,
		key_buffer, value_buffer, counter_buffer };
	for (uint32_t binding = 0; binding < 9; binding++) {
		if (!storage[binding].is_valid()) {
			continue; // binding 1 exists only in the quantized variant
		}
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		u.binding = binding;
		u.append_id(storage[binding]);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_UNIFORM_BUFFER;
		u.binding = 9;
		u.append_id(params_buffer);
		uniforms.push_back(u);
	}
    { RD::Uniform region_uniform; region_uniform.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER; region_uniform.binding = 12; region_uniform.append_id(region_buffer); uniforms.push_back(region_uniform); }
	RID uniform_set = pipeline.is_valid() ? rd->uniform_set_create(uniforms, shader, 0) : RID();

	// Decodes the SH limit written for each instance id (UINT32_MAX = no reference).
	auto run = [&](uint32_t p_chunk_limit, uint32_t p_policy, uint32_t (&r_limits)[2]) -> bool {
		r_limits[0] = UINT32_MAX;
		r_limits[1] = UINT32_MAX;
		chunk->sh_limit = p_chunk_limit;
		rd->buffer_update(chunk_buffer, 0, chunk_bytes.size(), chunk_bytes.ptr());
		rd->buffer_update(counter_buffer, 0, zero_counter.size(), zero_counter.ptr());
		rd->buffer_update(ref_buffer, 0, zero_refs.size(), zero_refs.ptr());
		InstanceDepthParamsGPU *params = reinterpret_cast<InstanceDepthParamsGPU *>(params_bytes.ptrw());
		params->view_matrix[0] = 1.0f;
		params->view_matrix[5] = 1.0f;
		params->view_matrix[10] = 1.0f;
		params->view_matrix[15] = 1.0f;
		params->visible_chunk_count = 2;
		params->max_visible_splats = 4;
		params->cull_frustum_radius[0] = 1.0f;
		params->cull_frustum_radius[1] = 1.0f;
		params->cull_frustum_radius[3] = float(p_policy);
		rd->buffer_update(params_buffer, 0, params_bytes.size(), params_bytes.ptr());
		int64_t list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(list, pipeline);
		rd->compute_list_bind_uniform_set(list, uniform_set, 0);
		rd->compute_list_dispatch(list, 1, 2, 1);
		rd->compute_list_end();
		const Vector<uint8_t> counter = rd->buffer_get_data(counter_buffer);
		const Vector<uint8_t> refs = rd->buffer_get_data(ref_buffer);
		if (counter.size() < 8 || refs.size() < int(2 * sizeof(SplatRefGPU))) {
			return false;
		}
		uint32_t written = 0;
		std::memcpy(&written, counter.ptr(), sizeof(uint32_t));
		if (written != 2u) {
			return false;
		}
		const SplatRefGPU *out = reinterpret_cast<const SplatRefGPU *>(refs.ptr());
		for (uint32_t i = 0; i < 2; i++) {
			if (out[i].instance_id > 1u || gs_splat_ref::gs_splat_ref_atlas_index(out[i].atlas_index) != 0u) {
				return false;
			}
			r_limits[out[i].instance_id] = gs_splat_ref::gs_splat_ref_sh_limit(out[i].atlas_index);
		}
		return true;
	};

	if (!uniform_set.is_valid()) {
		FAIL("Failed to create depth_compute pipeline or uniform set");
	} else {
		using gs_splat_ref::gs_pack_instance_sh_policy;
		uint32_t limits[2];
		// SH4 maximum, reduction on: LOD0 keeps SH4, LOD2 drops two degrees (pre-fix: 4, 4).
		CHECK(run(4u, gs_pack_instance_sh_policy(4u, true), limits));
		CHECK(limits[0] == 4u);
		CHECK(limits[1] == 2u);
		// Configured SH1 maximum: LOD0 -> SH1, LOD2 -> SH0.
		CHECK(run(4u, gs_pack_instance_sh_policy(1u, true), limits));
		CHECK(limits[0] == 1u);
		CHECK(limits[1] == 0u);
		// Reduction disabled preserves the maximum for every instance.
		CHECK(run(4u, gs_pack_instance_sh_policy(3u, false), limits));
		CHECK(limits[0] == 3u);
		CHECK(limits[1] == 3u);
		// The chunk limit (available degree) still caps both instances.
		CHECK(run(1u, gs_pack_instance_sh_policy(4u, true), limits));
		CHECK(limits[0] == 1u);
		CHECK(limits[1] == 1u);
		// The host default (no streaming policy) leaves the chunk limit authoritative.
		CHECK(run(3u, GPUSortingPipeline::InstancePipelineInputs().sh_lod_policy, limits));
		CHECK(limits[0] == 3u);
		CHECK(limits[1] == 3u);
	}

	if (uniform_set.is_valid()) {
		rd->free(uniform_set);
	}
	const RID owned[] = { region_buffer, params_buffer, counter_buffer, value_buffer, key_buffer, ref_buffer, visible_buffer,
		chunk_buffer, instance_buffer, atlas_buffer };
	for (const RID &rid : owned) {
		rd->free(rid);
	}
	if (pipeline.is_valid()) {
		rd->free(pipeline);
	}
	rd->free(shader);
}

// Lane F step 1b: the block path (renderer/gpu_radix_block_sort.h) must sort bit-identically to the legacy kernels:
// same keys, same values (equal keys in input order), untouched tail, on every input shape and the shipped layouts.
TEST_CASE("[GaussianSplatting][GpuSort][RequiresGPU] Radix block path sorts 64-bit keys bit-identically to the legacy kernels") {
	struct ConfigRestore {
		GPUSortingConfig previous = g_gpu_sorting_config;
		~ConfigRestore() { g_gpu_sorting_config = previous; }
	} config_restore;
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		FAIL("block-path oracle requires the GPU harness RenderingDevice");
		return;
	}
	ScopedGpuSortManagerDevice manager_device(rd);
	g_gpu_sorting_config.reset_to_defaults();
	// The legacy kernels at the shipped 4-bit digits (16 passes) and at 8-bit digits: the block path replaces both.
	uint32_t legacy_radix_bits = 4;
	bool serial_scatter = false;
	SUBCASE("legacy 4-bit digits") { legacy_radix_bits = 4; }
	SUBCASE("legacy 8-bit digits") { legacy_radix_bits = 8; }
	// The scatter's partial-subgroup branch, built in with FORCE_SERIAL_SCATTER.
	SUBCASE("serial block scatter") {
		legacy_radix_bits = 4;
		serial_scatter = true;
	}
	INFO("serial scatter ", serial_scatter);
	g_gpu_sorting_config.radix_bits = legacy_radix_bits;
	INFO("legacy radix bits ", legacy_radix_bits);
	SortKeyConfig key_config;
	key_config.key_bits = 64;
	key_config.tile_bits = 32;
	key_config.depth_bits = 32;
	key_config.enable_tie_breaker = false;
	const uint32_t capacity = (1u << 20) + 4097u; // a partial last block at the maximum size
	Ref<RadixSort> sorter;
	sorter.instantiate();
	sorter->set_key_config(key_config);
	Error init_error = OK;
	if (serial_scatter) {
		RadixSort::ScopedSerialScatterForTesting serial;
		init_error = sorter->initialize(rd, capacity);
	} else {
		init_error = sorter->initialize(rd, capacity);
	}
	if (init_error != OK) {
		FAIL("block-path oracle could not initialize RadixSort");
		return;
	}
	const String oracle_probe = _gs_await_block_probe(rd, sorter);
	CHECK_MESSAGE(oracle_probe.is_empty(), std::string(oracle_probe.utf8().get_data()));
	if (!sorter->has_block_path()) {
		// Not a pass: this device keeps the legacy kernels, so the block path is untested here.
		FAIL("RadixSort built no block path on this device: ", std::string(sorter->get_block_path_unavailable_reason().utf8().get_data()));
		sorter->shutdown();
		return;
	}
	RandomPCG rng(0x1b50f7ull);
	auto random64 = [&]() { return (uint64_t(rng.rand()) << 32) | uint64_t(rng.rand()); };
	// The overlap key: tile << (32 + tau) | depth << tau | tie, tau = min(16, 32 - tile_bits) (tile_order_contract.h).
	auto overlap_key = [&](uint32_t p_tile_bits) {
		const uint32_t tau = MIN(16u, 32u - p_tile_bits);
		const uint64_t tile = rng.rand() % (1u << p_tile_bits);
		const uint64_t depth = uint64_t(rng.rand() & 0x7fffffffu); // positive fp32 bits
		const uint64_t tie = tau ? uint64_t(rng.rand() & ((1u << tau) - 1u)) : 0u;
		return (tile << (32u + tau)) | (depth << tau) | tie;
	};
	struct Shape {
		const char *name;
		uint32_t count;
		int kind; // 0 random, 1 three distinct keys, 2 sorted, 3 reverse sorted, 4..6 1080p/1440p/4K layout
	};
	const Shape shapes[] = {
		{ "empty", 0u, 0 }, { "one", 1u, 0 }, { "block-1", 4095u, 0 }, { "block", 4096u, 0 }, { "block+1", 4097u, 0 },
		{ "random", 300001u, 0 }, { "equal keys", 300001u, 1 }, { "sorted", 300001u, 2 }, { "reverse", 300001u, 3 },
		{ "1080p layout", 500000u, 4 }, { "1440p layout", 500000u, 5 }, { "4K layout", 500000u, 6 },
		{ "maximum random", capacity, 0 }, { "maximum equal keys", capacity, 1 }, { "maximum 4K layout", capacity, 6 },
	};
	const uint32_t tail = 37u; // past count: must stay as written
	for (const Shape &shape : shapes) {
		INFO(shape.name);
		const uint32_t n = shape.count;
		LocalVector<uint64_t> keys;
		LocalVector<uint32_t> values;
		for (uint32_t i = 0; i < n + tail; ++i) {
			uint64_t k = random64();
			if (i < n) {
				switch (shape.kind) {
					case 1: k = (uint64_t(rng.rand() % 3u) << 40) | 0x1234u; break;
					case 2: k = uint64_t(i) * 2654435761ull; break;
					case 3: k = uint64_t(n - i) * 2654435761ull; break;
					case 4: k = overlap_key(13u); break;
					case 5: k = overlap_key(14u); break;
					case 6: k = overlap_key(15u); break;
					default: break;
				}
			}
			keys.push_back(k);
			values.push_back(i);
		}
		// CPU oracle: stable by key.
		LocalVector<uint32_t> order;
		for (uint32_t i = 0; i < n; ++i) { order.push_back(i); }
		std::stable_sort(order.ptr(), order.ptr() + n, [&](uint32_t a, uint32_t b) { return keys[a] < keys[b]; });
		auto run = [&](bool p_legacy, Vector<uint8_t> &r_keys, Vector<uint8_t> &r_values, bool &r_block) -> bool {
			GaussianSplatting::IndirectDispatchLayout header = {};
			header.element_count = n;
			Vector<uint8_t> header_bytes;
			header_bytes.resize(sizeof(header));
			memcpy(header_bytes.ptrw(), &header, sizeof(header));
			RID kb = create_storage_buffer(rd, keys);
			RID vb = create_storage_buffer(rd, values);
			RID cb = rd->storage_buffer_create(header_bytes.size(), header_bytes);
			bool ok = kb.is_valid() && vb.is_valid() && cb.is_valid();
			if (ok) {
				if (p_legacy) {
					RadixSort::ScopedLegacyKernelsForTesting legacy;
					ok = sorter->sort_indirect(kb, vb, cb) == OK;
				} else {
					ok = sorter->sort_indirect(kb, vb, cb) == OK;
				}
				r_block = sorter->get_last_sort_used_block_path();
				// The metrics report the path and the digits that ran.
				const SortingMetrics metrics = sorter->get_metrics();
				CHECK(metrics.last_sort_block_path == r_block);
				CHECK(metrics.last_radix_bits == (r_block ? 8u : legacy_radix_bits));
				CHECK(metrics.last_pass_count == (r_block ? 8u : 64u / legacy_radix_bits));
				r_keys = rd->buffer_get_data(kb);
				r_values = rd->buffer_get_data(vb);
			}
			const RID owned[] = { kb, vb, cb };
			for (const RID &rid : owned) {
				if (rid.is_valid()) { rd->free(rid); }
			}
			return ok;
		};
		Vector<uint8_t> block_keys, block_values, legacy_keys, legacy_values;
		bool block_used = false, legacy_used = true;
		if (!run(false, block_keys, block_values, block_used) || !run(true, legacy_keys, legacy_values, legacy_used)) {
			FAIL("a sort or a buffer failed");
			break;
		}
		CHECK(block_used);
		CHECK_FALSE(legacy_used);
		if (block_keys.size() != int64_t((n + tail) * sizeof(uint64_t)) || block_values.size() != int64_t((n + tail) * sizeof(uint32_t))) {
			FAIL("readback has the wrong byte count");
			break;
		}
		// Bit-identical to the legacy kernels, tail included.
		CHECK(block_keys == legacy_keys);
		CHECK(block_values == legacy_values);
		// And both equal the stable CPU order (a shared defect would otherwise pass).
		const uint64_t *sorted_keys = reinterpret_cast<const uint64_t *>(block_keys.ptr());
		const uint32_t *sorted_values = reinterpret_cast<const uint32_t *>(block_values.ptr());
		uint32_t wrong = 0;
		for (uint32_t i = 0; i < n; ++i) {
			wrong += (sorted_keys[i] != keys[order[i]] || sorted_values[i] != order[i]) ? 1u : 0u;
		}
		for (uint32_t i = n; i < n + tail; ++i) {
			wrong += (sorted_keys[i] != keys[i] || sorted_values[i] != i) ? 1u : 0u;
		}
		CHECK(wrong == 0u);
	}
	sorter->shutdown();
}

// #1814 finding: at scene size (4K heavy scene, 4.33M overlap records in a 20.4M sorter) the picture varied between
// runs on the block path. This oracle sorts that shape on the block path repeatedly and tells the failure classes
// apart: lost or doubled records (not a permutation), unsorted output, and swapped equal keys (not stable).
// GS_TEST_BLOCK_ORACLE_REPEATS sets the repeats (default 3).
TEST_CASE("[GaussianSplatting][GpuSort][RequiresGPU] Radix block path is exact and repeatable at scene size") {
	struct ConfigRestore {
		GPUSortingConfig previous = g_gpu_sorting_config;
		~ConfigRestore() { g_gpu_sorting_config = previous; }
	} config_restore;
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		FAIL("scene-size block oracle requires the GPU harness RenderingDevice");
		return;
	}
	ScopedGpuSortManagerDevice manager_device(rd);
	g_gpu_sorting_config.reset_to_defaults();
	SortKeyConfig key_config;
	key_config.key_bits = 64;
	key_config.tile_bits = 32;
	key_config.depth_bits = 32;
	key_config.enable_tie_breaker = false;
	struct Shape {
		const char *name;
		uint32_t capacity;
		uint32_t count;
		int kind; // 0: 4K overlap keys, uniform tiles; 1: 4K overlap keys, clustered tiles and depths; 2: random 64-bit
	};
	const Shape shapes[] = {
		{ "4K heavy scene, uniform tiles", 20415878u, 4327967u, 0 },
		{ "4K heavy scene, clustered", 20415878u, 4327967u, 1 },
		{ "4K heavy scene, random keys", 20415878u, 4327967u, 2 },
		{ "instance pre-sort size", 131072u, 120000u, 1 },
	};
	int repeats = 3;
	const String env = OS::get_singleton()->get_environment("GS_TEST_BLOCK_ORACLE_REPEATS");
	if (!env.is_empty() && env.to_int() > 0) {
		repeats = int(env.to_int());
	}
	for (const Shape &shape : shapes) {
		INFO(shape.name);
		Ref<RadixSort> sorter;
		sorter.instantiate();
		sorter->set_key_config(key_config);
		if (sorter->initialize(rd, shape.capacity) != OK) {
			FAIL("RadixSort did not initialize at ", shape.capacity);
			return;
		}
		const String shape_probe = _gs_await_block_probe(rd, sorter);
		CHECK_MESSAGE(shape_probe.is_empty(), std::string(shape_probe.utf8().get_data()));
		if (!sorter->has_block_path()) {
			FAIL("RadixSort built no block path on this device: ", std::string(sorter->get_block_path_unavailable_reason().utf8().get_data()));
			sorter->shutdown();
			return;
		}
		const uint32_t n = shape.count;
		RandomPCG rng(0x5ce7e5ull + uint64_t(shape.kind));
		LocalVector<uint64_t> keys;
		LocalVector<uint32_t> values;
		keys.resize(n);
		values.resize(n);
		for (uint32_t i = 0; i < n; ++i) {
			uint64_t k = 0;
			if (shape.kind == 2) {
				k = (uint64_t(rng.rand()) << 32) | uint64_t(rng.rand());
			} else {
				// tile << 48 | depth << 16 | tie (4K: 15 tile bits, tau 16). Clustered: few tiles hold most records and
				// depths repeat, so long runs of equal digits and of equal keys occur.
				uint64_t tile = rng.rand() % 32400u;
				uint64_t depth = uint64_t(rng.rand() & 0x7fffffffu);
				if (shape.kind == 1) {
					tile = (rng.rand() % 4u) != 0u ? (rng.rand() % 64u) * 97u : tile;
					depth = 0x3f800000u + (rng.rand() % 2048u);
				}
				const uint64_t tie = uint64_t(i & 0xffffu);
				k = (tile << 48) | (depth << 16) | tie;
			}
			keys[i] = k;
			values[i] = i;
		}
		LocalVector<uint32_t> order;
		order.resize(n);
		for (uint32_t i = 0; i < n; ++i) { order[i] = i; }
		std::stable_sort(order.ptr(), order.ptr() + n, [&](uint32_t a, uint32_t b) { return keys[a] < keys[b]; });
		int failed_repeats = 0;
		for (int r = 0; r < repeats; ++r) {
			GaussianSplatting::IndirectDispatchLayout header = {};
			header.element_count = n;
			Vector<uint8_t> header_bytes;
			header_bytes.resize(sizeof(header));
			memcpy(header_bytes.ptrw(), &header, sizeof(header));
			RID kb = create_storage_buffer(rd, keys);
			RID vb = create_storage_buffer(rd, values);
			RID cb = rd->storage_buffer_create(header_bytes.size(), header_bytes);
			bool ok = kb.is_valid() && vb.is_valid() && cb.is_valid() && sorter->sort_indirect(kb, vb, cb) == OK;
			const bool block = sorter->get_last_sort_used_block_path();
			Vector<uint8_t> key_bytes, value_bytes;
			if (ok) {
				key_bytes = rd->buffer_get_data(kb);
				value_bytes = rd->buffer_get_data(vb);
			}
			const RID owned[] = { kb, vb, cb };
			for (const RID &rid : owned) {
				if (rid.is_valid()) { rd->free(rid); }
			}
			if (!ok || key_bytes.size() != int64_t(n) * 8 || value_bytes.size() != int64_t(n) * 4) {
				FAIL("a sort, a buffer or a readback failed");
				break;
			}
			CHECK(block);
			const uint64_t *sk = reinterpret_cast<const uint64_t *>(key_bytes.ptr());
			const uint32_t *sv = reinterpret_cast<const uint32_t *>(value_bytes.ptr());
			// Permutation: every value once, and each value still carries its own key.
			LocalVector<uint8_t> seen;
			seen.resize(n);
			memset(seen.ptr(), 0, n);
			uint32_t out_of_range = 0, doubled = 0, key_mismatch = 0, unsorted = 0, unstable = 0, wrong = 0, first_wrong = UINT32_MAX;
			for (uint32_t i = 0; i < n; ++i) {
				const uint32_t v = sv[i];
				if (v >= n) {
					out_of_range++;
				} else {
					doubled += seen[v] ? 1u : 0u;
					seen[v] = 1u;
					key_mismatch += keys[v] != sk[i] ? 1u : 0u;
				}
				if (i > 0) {
					unsorted += sk[i - 1] > sk[i] ? 1u : 0u;
					unstable += (sk[i - 1] == sk[i] && sv[i - 1] > sv[i]) ? 1u : 0u;
				}
				if (sk[i] != keys[order[i]] || v != order[i]) {
					wrong++;
					first_wrong = MIN(first_wrong, i);
				}
			}
			uint32_t missing = 0;
			for (uint32_t i = 0; i < n; ++i) {
				missing += seen[i] ? 0u : 1u;
			}
			const bool exact = wrong == 0u && missing == 0u && doubled == 0u && out_of_range == 0u;
			failed_repeats += exact ? 0 : 1;
			if (!exact) {
				MESSAGE(vformat("%s, repeat %d: wrong %d (first at %d), missing %d, doubled %d, out of range %d, key mismatch %d, unsorted %d, unstable %d",
						shape.name, r, wrong, int64_t(first_wrong == UINT32_MAX ? -1 : int64_t(first_wrong)), missing, doubled, out_of_range,
						key_mismatch, unsorted, unstable));
			}
			CHECK(wrong == 0u);
			CHECK(missing == 0u);
			CHECK(doubled == 0u);
			CHECK(out_of_range == 0u);
		}
		MESSAGE(vformat("%s: %d of %d repeats not exact", shape.name, failed_repeats, repeats));
		sorter->shutdown();
	}
}

// The block path runs only where its kernels fit; everywhere else the legacy kernels stay.
TEST_CASE("[GaussianSplatting][ComputeInfra][GpuSort] Radix block path refuses devices it cannot run on") {
	using namespace gs_radix_block_sort;
	DeviceSupport good;
	good.workgroup_size_x = 1024;
	good.workgroup_invocations = 1024;
	good.shared_memory_bytes = 49152;
	good.workgroup_count_x = 65535;
	good.max_elements = 1u << 24; // 4096 blocks
	good.subgroup_ops = RenderingDevice::SUBGROUP_BASIC_BIT | RenderingDevice::SUBGROUP_BALLOT_BIT;
	good.subgroup_stages = RenderingDevice::SHADER_STAGE_COMPUTE_BIT;
	good.subgroup_size = 32;
	good.subgroup_min_size = 32;
	good.subgroups_allowed = true;
	CHECK(unsupported_reason(good, true).is_empty());
	CHECK_FALSE(unsupported_reason(good, false).is_empty()); // 32-bit keys keep the legacy kernels
	DeviceSupport d = good;
	d.subgroups_allowed = false; // subgroup_prefix_mode = force_off
	CHECK_FALSE(unsupported_reason(d, true).is_empty());
	d = good;
	d.subgroup_ops = RenderingDevice::SUBGROUP_BASIC_BIT;
	CHECK_FALSE(unsupported_reason(d, true).is_empty());
	d = good;
	d.subgroup_stages = RenderingDevice::SHADER_STAGE_FRAGMENT_BIT;
	CHECK_FALSE(unsupported_reason(d, true).is_empty());
	d = good;
	d.subgroup_size = 8;
	d.subgroup_min_size = 8;
	CHECK_FALSE(unsupported_reason(d, true).is_empty());
	d = good;
	d.subgroup_min_size = 8; // the driver may pick 8 under a reported size of 32
	CHECK_FALSE(unsupported_reason(d, true).is_empty());
	d = good;
	d.subgroup_min_size = 0; // not reported: the reported size decides
	CHECK(unsupported_reason(d, true).is_empty());
	d = good;
	d.workgroup_invocations = 128;
	CHECK_FALSE(unsupported_reason(d, true).is_empty());
	d = good;
	d.shared_memory_bytes = kSharedBytes - 4;
	CHECK_FALSE(unsupported_reason(d, true).is_empty());
	d = good;
	d.workgroup_count_x = kRadix - 1; // the block scan dispatches kRadix workgroups
	d.max_elements = 4096;
	CHECK_FALSE(unsupported_reason(d, true).is_empty());
	d = good;
	d.workgroup_count_x = 4095; // one count/scatter workgroup per block: 4096 needed
	CHECK_FALSE(unsupported_reason(d, true).is_empty());
	d.workgroup_count_x = 4096;
	CHECK(unsupported_reason(d, true).is_empty());
	// The scatter pipeline's probed layout: whole subgroups filling 256 threads, at most 16 of them.
	CHECK(subgroup_layout_reason(8u, 32u).is_empty());
	CHECK(subgroup_layout_reason(4u, 64u).is_empty());
	CHECK(subgroup_layout_reason(16u, 16u).is_empty());
	CHECK_FALSE(subgroup_layout_reason(8u, 16u).is_empty()); // 128 threads
	CHECK_FALSE(subgroup_layout_reason(9u, 32u).is_empty()); // a partial last subgroup
	CHECK_FALSE(subgroup_layout_reason(32u, 8u).is_empty()); // more than 16 subgroups
	CHECK_FALSE(subgroup_layout_reason(0u, 0u).is_empty()); // a probe that never wrote
}

TEST_CASE("[GaussianSplatting][GpuSort][RequiresGPU] Radix sort without room for the block path sorts with the legacy kernels") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		FAIL("block-path fallback oracle requires the GPU harness RenderingDevice");
		return;
	}
	ScopedGpuSortManagerDevice manager_device(rd);
	// Two refusals: one word below the block path's 16 KiB of shared memory, and a scatter pipeline whose probed
	// subgroups (8 x 16) do not fill its 256 threads.
	bool partial_subgroups = false;
	SUBCASE("shared memory below 16 KiB") { partial_subgroups = false; }
	SUBCASE("scatter probe reports partial subgroups") { partial_subgroups = true; }
	INFO("partial subgroups ", partial_subgroups);
	auto run_case = [&]() {
	SortKeyConfig key_config;
	key_config.key_bits = 64;
	key_config.tile_bits = 32;
	key_config.depth_bits = 32;
	key_config.enable_tie_breaker = false;
	const uint32_t n = 20000u;
	Ref<RadixSort> sorter;
	sorter.instantiate();
	sorter->set_key_config(key_config);
	if (sorter->initialize(rd, n) != OK) {
		FAIL("RadixSort did not initialize under the lowered limit");
		return;
	}
	CHECK_FALSE(sorter->has_block_path());
	const String reason = sorter->get_block_path_unavailable_reason();
	INFO("reason: ", std::string(reason.utf8().get_data()));
	CHECK(reason.contains(partial_subgroups ? "scatter subgroups 8 x 16" : "shared memory"));
	if (partial_subgroups) {
		CHECK(sorter->get_block_probe_subgroups() == 8u);
		CHECK(sorter->get_block_probe_subgroup_size() == 16u);
	}
	RandomPCG rng(0x5f3ull);
	LocalVector<uint64_t> keys;
	LocalVector<uint32_t> values;
	for (uint32_t i = 0; i < n; ++i) {
		keys.push_back((uint64_t(rng.rand() % 977u) << 40) | uint64_t(rng.rand())); // many equal high digits
		values.push_back(i);
	}
	LocalVector<uint32_t> order;
	for (uint32_t i = 0; i < n; ++i) { order.push_back(i); }
	std::stable_sort(order.ptr(), order.ptr() + n, [&](uint32_t a, uint32_t b) { return keys[a] < keys[b]; });
	GaussianSplatting::IndirectDispatchLayout header = {};
	header.element_count = n;
	Vector<uint8_t> header_bytes;
	header_bytes.resize(sizeof(header));
	memcpy(header_bytes.ptrw(), &header, sizeof(header));
	RID kb = create_storage_buffer(rd, keys);
	RID vb = create_storage_buffer(rd, values);
	RID cb = rd->storage_buffer_create(header_bytes.size(), header_bytes);
	if (kb.is_valid() && vb.is_valid() && cb.is_valid()) {
		CHECK(sorter->sort_indirect(kb, vb, cb) == OK);
		CHECK_FALSE(sorter->get_last_sort_used_block_path());
		const Vector<uint8_t> sorted_key_bytes = rd->buffer_get_data(kb);
		const Vector<uint8_t> sorted_value_bytes = rd->buffer_get_data(vb);
		if (sorted_key_bytes.size() == int64_t(n * sizeof(uint64_t)) && sorted_value_bytes.size() == int64_t(n * sizeof(uint32_t))) {
			const uint64_t *sorted_keys = reinterpret_cast<const uint64_t *>(sorted_key_bytes.ptr());
			const uint32_t *sorted_values = reinterpret_cast<const uint32_t *>(sorted_value_bytes.ptr());
			uint32_t wrong = 0;
			for (uint32_t i = 0; i < n; ++i) {
				wrong += (sorted_keys[i] != keys[order[i]] || sorted_values[i] != order[i]) ? 1u : 0u;
			}
			CHECK(wrong == 0u);
		} else {
			FAIL("readback has the wrong byte count");
		}
	} else {
		FAIL("buffer allocation failed");
	}
	const RID owned[] = { kb, vb, cb };
	for (const RID &rid : owned) {
		if (rid.is_valid()) { rd->free(rid); }
	}
	sorter->shutdown();
	};
	if (partial_subgroups) {
		RadixSort::ScopedBlockProbeResultForTesting probe(8u, 16u);
		run_case();
	} else {
		RadixSort::ScopedDeviceLimitsForTesting limits(UINT64_MAX, UINT64_MAX, gs_radix_block_sort::kSharedBytes - 4u);
		run_case();
	}
}

// Review of #1814: the scatter pipeline's subgroup layout is read on the device (a probe that never runs reads 0 x 0),
// once per device and scatter source: another capacity, a rebuild and a second sorter reuse it.
TEST_CASE("[GaussianSplatting][GpuSort][RequiresGPU] Radix block scatter layout is probed on the device once") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		FAIL("scatter layout probe test requires the GPU harness RenderingDevice");
		return;
	}
	ScopedGpuSortManagerDevice manager_device(rd);
	SortKeyConfig key_config;
	key_config.key_bits = 64;
	key_config.tile_bits = 32;
	key_config.depth_bits = 32;
	key_config.enable_tie_breaker = false;
	Ref<RadixSort> first;
	first.instantiate();
	first->set_key_config(key_config);
	if (first->initialize(rd, 50000u) != OK) {
		FAIL("RadixSort did not initialize");
		return;
	}
	const String first_probe = _gs_await_block_probe(rd, first);
	CHECK_MESSAGE(first_probe.is_empty(), std::string(first_probe.utf8().get_data()));
	if (!first->has_block_path()) {
		FAIL("RadixSort built no block path on this device: ", std::string(first->get_block_path_unavailable_reason().utf8().get_data()));
		first->shutdown();
		return;
	}
	const uint32_t subgroups = first->get_block_probe_subgroups();
	const uint32_t size = first->get_block_probe_subgroup_size();
	MESSAGE("scatter layout ", subgroups, " x ", size, " (device subgroup size ", rd->limit_get(RenderingDevice::LIMIT_SUBGROUP_SIZE), ")");
	CHECK(subgroups * size == gs_radix_block_sort::kBlockThreads);
	CHECK(uint64_t(size) == rd->limit_get(RenderingDevice::LIMIT_SUBGROUP_SIZE));
	const uint32_t dispatches = RadixSort::get_block_probe_dispatches_for_testing();
	CHECK(dispatches >= 1u); // some build in this process read the layout on the device
	Ref<RadixSort> second;
	second.instantiate();
	second->set_key_config(key_config);
	CHECK(second->initialize(rd, 300000u) == OK);
	CHECK(first->initialize(rd, 70000u) == OK); // a capacity change rebuilds
	CHECK(second->has_block_path());
	CHECK(first->has_block_path());
	CHECK(second->get_block_probe_subgroups() == subgroups);
	CHECK(first->get_block_probe_subgroup_size() == size);
	CHECK(RadixSort::get_block_probe_dispatches_for_testing() == dispatches);
	// Build cost (reported, not gated): a rebuild with the block kernels and a cached layout, one without the block
	// kernels (shared memory below 16 KiB), and the first build of the serial-scatter source, which also probes.
	auto timed_initialize = [&](Ref<RadixSort> &p_sorter, uint32_t p_capacity) {
		const uint64_t start = OS::get_singleton()->get_ticks_usec();
		CHECK(p_sorter->initialize(rd, p_capacity) == OK);
		return double(OS::get_singleton()->get_ticks_usec() - start) / 1000.0;
	};
	double with_block_ms = 0.0, without_block_ms = 0.0;
	for (int i = 0; i < 3; ++i) {
		with_block_ms += timed_initialize(first, 70000u) / 3.0;
		RadixSort::ScopedDeviceLimitsForTesting limits(UINT64_MAX, UINT64_MAX, gs_radix_block_sort::kSharedBytes - 4u);
		without_block_ms += timed_initialize(first, 70000u) / 3.0;
	}
	CHECK(RadixSort::get_block_probe_dispatches_for_testing() == dispatches);
	// The serial-scatter test source is another source: probed once for itself.
	double serial_first_ms = 0.0;
	{
		RadixSort::ScopedSerialScatterForTesting serial;
		serial_first_ms = timed_initialize(first, 70000u);
	}
	MESSAGE("RadixSort build: ", without_block_ms, " ms without the block kernels, ", with_block_ms,
			" ms with them (layout cached), ", serial_first_ms, " ms for a first build that also probes (",
			RadixSort::get_block_probe_dispatches_for_testing() - dispatches, " probe)");
	CHECK(gs_radix_block_sort::kernel_source(gs_radix_block_sort::KERNEL_SCATTER, true).contains("#define FORCE_SERIAL_SCATTER"));
	CHECK_FALSE(gs_radix_block_sort::kernel_source(gs_radix_block_sort::KERNEL_SCATTER).contains("#define FORCE_SERIAL_SCATTER"));
	const String serial_probe = _gs_await_block_probe(rd, first);
	CHECK_MESSAGE(serial_probe.is_empty(), std::string(serial_probe.utf8().get_data()));
	CHECK(first->has_block_path());
	const uint32_t after_serial = RadixSort::get_block_probe_dispatches_for_testing();
	CHECK(after_serial - dispatches <= 1u);
	{
		RadixSort::ScopedSerialScatterForTesting serial;
		CHECK(second->initialize(rd, 300000u) == OK);
	}
	CHECK(RadixSort::get_block_probe_dispatches_for_testing() == after_serial);
	first->shutdown();
	second->shutdown();
}

// Review of #1814 (Codex thread on gpu_sorter.cpp): the scatter layout probe is read asynchronously. A synchronous readback
// drained every frame in flight when the first splat node appeared in a running game. Until the answer lands the sorter
// sorts with the legacy kernels (the same order) and says so; from the next sort after it the block path runs.
static bool _gs_probe_sort_matches(RenderingDevice *p_rd, const Ref<RadixSort> &p_sorter, uint32_t p_count, uint32_t p_seed,
		bool &r_block, bool &r_pending) {
	RandomPCG rng(p_seed);
	LocalVector<uint64_t> keys;
	LocalVector<uint32_t> values;
	for (uint32_t i = 0; i < p_count; ++i) {
		keys.push_back((uint64_t(rng.rand()) << 32) | uint64_t(rng.rand() & 0xFFFF0000u));
		values.push_back(i);
	}
	LocalVector<uint32_t> order;
	for (uint32_t i = 0; i < p_count; ++i) { order.push_back(i); }
	std::stable_sort(order.ptr(), order.ptr() + p_count, [&](uint32_t a, uint32_t b) { return keys[a] < keys[b]; });
	GaussianSplatting::IndirectDispatchLayout header = {};
	header.element_count = p_count;
	Vector<uint8_t> header_bytes;
	header_bytes.resize(sizeof(header));
	memcpy(header_bytes.ptrw(), &header, sizeof(header));
	const RID kb = create_storage_buffer(p_rd, keys);
	const RID vb = create_storage_buffer(p_rd, values);
	const RID cb = p_rd->storage_buffer_create(header_bytes.size(), header_bytes);
	bool ok = kb.is_valid() && vb.is_valid() && cb.is_valid() && p_sorter->sort_indirect(kb, vb, cb) == OK;
	r_block = p_sorter->get_last_sort_used_block_path();
	r_pending = p_sorter->get_metrics().last_sort_block_probe_pending;
	if (ok) {
		const Vector<uint8_t> key_bytes = p_rd->buffer_get_data(kb);
		const Vector<uint8_t> value_bytes = p_rd->buffer_get_data(vb);
		ok = key_bytes.size() >= int(p_count * sizeof(uint64_t)) && value_bytes.size() >= int(p_count * sizeof(uint32_t));
		const uint64_t *sorted_keys = ok ? reinterpret_cast<const uint64_t *>(key_bytes.ptr()) : nullptr;
		const uint32_t *sorted_values = ok ? reinterpret_cast<const uint32_t *>(value_bytes.ptr()) : nullptr;
		uint32_t wrong = 0;
		for (uint32_t i = 0; ok && i < p_count; ++i) {
			wrong += (sorted_values[i] != order[i] || sorted_keys[i] != keys[order[i]]) ? 1u : 0u;
		}
		CHECK_MESSAGE(wrong == 0u, std::string(vformat("%d of %d records differ from the CPU stable sort", wrong, p_count).utf8().get_data()));
		ok = ok && wrong == 0u;
	}
	const RID owned[] = { kb, vb, cb };
	for (const RID &rid : owned) {
		if (rid.is_valid()) { p_rd->free(rid); }
	}
	return ok;
}

static SortKeyConfig _gs_probe_key_config() {
	SortKeyConfig key_config;
	key_config.key_bits = 64;
	key_config.tile_bits = 32;
	key_config.depth_bits = 32;
	key_config.enable_tie_breaker = false;
	return key_config;
}

// Review of #1814: a recorded sort clears the block-path flags that RadixSort sets after it, so a sort that does not set them
// (another sorter, or a path without the block kernels) never reports the previous sort's block path or pending probe.
TEST_CASE("[GaussianSplatting][GpuSort] Sort metrics: a recorded sort clears the block path and probe pending flags") {
	SortingMetricsCollector collector;
	collector.set_last_sort_block_path(true);
	collector.set_last_sort_block_probe_pending(true);
	collector.record_sort(16u, 0.1f, true, 64u, 4u, 16u, true, false, true);
	CHECK_FALSE(collector.get_metrics().last_sort_block_path);
	CHECK_FALSE(collector.get_metrics().last_sort_block_probe_pending);
	collector.set_last_sort_block_probe_pending(true);
	collector.record_async_sort(16u, 0.1f, 64u, 4u, 16u, true, true);
	CHECK_FALSE(collector.get_metrics().last_sort_block_probe_pending);
}

TEST_CASE("[GaussianSplatting][GpuSort][RequiresGPU] Radix block path starts after its asynchronous layout probe answers") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		FAIL("asynchronous probe test requires the GPU harness RenderingDevice");
		return;
	}
	ScopedGpuSortManagerDevice manager_device(rd);
	RadixSort::reset_block_probe_cache_for_testing();
	const uint32_t dispatches = RadixSort::get_block_probe_dispatches_for_testing();
	Ref<RadixSort> sorter;
	sorter.instantiate();
	sorter->set_key_config(_gs_probe_key_config());
	if (!(sorter->initialize(rd, 120000u) == OK)) {
		FAIL("sorter->initialize(rd, 120000u) == OK");
		return;
	}
	// No synchronous readback: the build returns with the probe in flight and the legacy kernels selected.
	if (!(sorter->is_block_probe_pending())) {
		FAIL("sorter->is_block_probe_pending()");
		return;
	}
	CHECK(RadixSort::get_block_probe_dispatches_for_testing() == dispatches + 1u);
	CHECK_FALSE(sorter->has_block_path());
	CHECK(sorter->get_block_path_unavailable_reason().contains("pending"));
	bool block = true, pending = false;
	// The test's own readback below may land the answer; the path is read at sort time, before it.
	CHECK(_gs_probe_sort_matches(rd, sorter, 100000u, 0x5eed01u, block, pending));
	CHECK_FALSE(block);
	CHECK(pending); // the statistics say "legacy, probe pending" for these frames
	// Bounded: the answer lands when the probe's frame retires (the frame queue is a few frames deep), and within the
	// pump deadline. The sorts above already advanced the device, so this often takes no frame at all.
	uint32_t frames = 0;
	const String probe = _gs_await_block_probe(rd, sorter, GS_PUMP_DEADLINE_USEC, &frames);
	if (!(probe.is_empty())) {
		FAIL(std::string(probe.utf8().get_data()));
		return;
	}
	MESSAGE("scatter layout probe answered after ", frames, " more frame(s)");
	CHECK(frames <= 8u);
	INFO("block path: ", std::string(sorter->get_block_path_unavailable_reason().utf8().get_data()));
	if (!(sorter->has_block_path())) {
		FAIL("sorter->has_block_path()");
		return;
	}
	CHECK(sorter->get_block_probe_subgroups() * sorter->get_block_probe_subgroup_size() == gs_radix_block_sort::kBlockThreads);
	CHECK(_gs_probe_sort_matches(rd, sorter, 100000u, 0x5eed02u, block, pending));
	CHECK(block);
	CHECK_FALSE(pending);
	CHECK(RadixSort::get_block_probe_dispatches_for_testing() == dispatches + 1u);
	sorter->shutdown();
}

TEST_CASE("[GaussianSplatting][GpuSort][RequiresGPU] Radix layout probe answers a sorter built while it runs and survives a freed sorter") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		FAIL("asynchronous probe test requires the GPU harness RenderingDevice");
		return;
	}
	ScopedGpuSortManagerDevice manager_device(rd);
	RadixSort::reset_block_probe_cache_for_testing();
	const uint32_t dispatches = RadixSort::get_block_probe_dispatches_for_testing();
	{
		// The sorter that dispatched the probe is freed before the answer lands.
		Ref<RadixSort> first;
		first.instantiate();
		first->set_key_config(_gs_probe_key_config());
		if (!(first->initialize(rd, 60000u) == OK)) {
			FAIL("first->initialize(rd, 60000u) == OK");
			return;
		}
		if (!(first->is_block_probe_pending())) {
			FAIL("first->is_block_probe_pending()");
			return;
		}
		first->shutdown();
	}
	CHECK(RadixSort::get_block_probe_state_for_testing(rd) == 0);
	// A sorter built while the probe runs waits on it: no second dispatch.
	Ref<RadixSort> second;
	second.instantiate();
	second->set_key_config(_gs_probe_key_config());
	if (!(second->initialize(rd, 80000u) == OK)) {
		FAIL("second->initialize(rd, 80000u) == OK");
		return;
	}
	CHECK(second->is_block_probe_pending());
	CHECK(RadixSort::get_block_probe_dispatches_for_testing() == dispatches + 1u);
	const String probe = _gs_await_block_probe(rd, second);
	if (!(probe.is_empty())) {
		FAIL(std::string(probe.utf8().get_data()));
		return;
	}
	CHECK(RadixSort::get_block_probe_state_for_testing(rd) == 1);
	CHECK(second->has_block_path());
	// Built after the answer: ready at once.
	Ref<RadixSort> third;
	third.instantiate();
	third->set_key_config(_gs_probe_key_config());
	if (!(third->initialize(rd, 90000u) == OK)) {
		FAIL("third->initialize(rd, 90000u) == OK");
		return;
	}
	CHECK_FALSE(third->is_block_probe_pending());
	CHECK(third->has_block_path());
	CHECK(RadixSort::get_block_probe_dispatches_for_testing() == dispatches + 1u);
	bool block = false, pending = true;
	CHECK(_gs_probe_sort_matches(rd, third, 50000u, 0x5eed03u, block, pending));
	CHECK(block);
	second->shutdown();
	third->shutdown();
}

TEST_CASE("[GaussianSplatting][GpuSort][RequiresGPU] Radix sorters of one key share their compiled kernels") {
	struct ConfigRestore {
		GPUSortingConfig previous = g_gpu_sorting_config;
		~ConfigRestore() { g_gpu_sorting_config = previous; }
	} config_restore;
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		FAIL("shared kernels test requires the GPU harness RenderingDevice");
		return;
	}
	ScopedGpuSortManagerDevice manager_device(rd);
	g_gpu_sorting_config.reset_to_defaults();
	const uint32_t sets = RadixSort::get_kernel_sets_for_testing();
	// Builds a sorter and says how many shaders that compiled.
	const auto build = [&](Ref<RadixSort> &r_sorter, uint32_t p_capacity, uint32_t p_key_bits) {
		const uint32_t before = RadixSort::get_kernel_compiles_for_testing();
		SortKeyConfig key_config = _gs_probe_key_config();
		if (p_key_bits == 32u) {
			key_config.key_bits = 32;
			key_config.tile_bits = 16;
			key_config.depth_bits = 16;
		}
		r_sorter.instantiate();
		r_sorter->set_key_config(key_config);
		CHECK_MESSAGE(r_sorter->initialize(rd, p_capacity) == OK, "no sorter for ", p_capacity, " elements");
		return RadixSort::get_kernel_compiles_for_testing() - before;
	};
	const auto sorts = [&](const Ref<RadixSort> &p_sorter, uint32_t p_count, uint32_t p_seed) {
		bool block = false, pending = false;
		return _gs_probe_sort_matches(rd, p_sorter, p_count, p_seed, block, pending);
	};

	// What each key costs alone: built, freed, built again.
	Ref<RadixSort> sorter;
	uint32_t alone[3] = {};
	const uint32_t key_bits[3] = { 64u, 32u, 64u };
	const uint32_t radix_bits[3] = { 4u, 4u, 8u };
	for (int i = 0; i < 3; ++i) {
		g_gpu_sorting_config.radix_bits = radix_bits[i];
		alone[i] = build(sorter, 60000u, key_bits[i]);
		CHECK_MESSAGE(alone[i] >= 5u, "forcing premise: key ", i, " compiled ", alone[i], " shaders");
		CHECK(RadixSort::get_kernel_sets_for_testing() == sets + 1u);
		sorter->shutdown();
		CHECK_MESSAGE(RadixSort::get_kernel_sets_for_testing() == sets, "the last sorter left its kernels behind");
		CHECK_MESSAGE(build(sorter, 60000u, key_bits[i]) == alone[i], "kernels outlived their last sorter");
		sorter->shutdown();
	}

	// Growing: the larger sorter is built beside the one it replaces.
	g_gpu_sorting_config.radix_bits = 4u;
	Ref<RadixSort> small, large, other;
	CHECK(build(small, 60000u, 64u) == alone[0]);
	const String probe = _gs_await_block_probe(rd, small);
	CHECK_MESSAGE(probe.is_empty(), std::string(probe.utf8().get_data()));
	CHECK_MESSAGE(build(large, 300000u, 64u) == 0u, "a larger sorter of the same key compiled its kernels again");
	CHECK(RadixSort::get_kernel_sets_for_testing() == sets + 1u);
	CHECK(large->has_block_path() == small->has_block_path());
	CHECK(sorts(large, 250000u, 0x5a4e1u));
	CHECK(sorts(small, 50000u, 0x5a4e2u));
	small->shutdown(); // The one that compiled them goes first.
	CHECK_MESSAGE(sorts(large, 250000u, 0x5a4e3u), "the kernels went with the sorter that compiled them");

	// Another key shares nothing, and each set is freed on its own.
	CHECK_MESSAGE(build(other, 60000u, 32u) == alone[1], "32-bit keys took the kernels of 64-bit keys");
	CHECK(RadixSort::get_kernel_sets_for_testing() == sets + 2u);
	other->shutdown();
	g_gpu_sorting_config.radix_bits = 8u;
	CHECK_MESSAGE(build(other, 60000u, 64u) == alone[2], "8-bit digits took the kernels of 4-bit digits");
	CHECK(sorts(other, 50000u, 0x5a4e4u));
	other->shutdown();
	CHECK(RadixSort::get_kernel_sets_for_testing() == sets + 1u);

	// A sorter that is refused after it took its kernels gives back its own count only. These capacities need a buffer of more than
	// 4 GiB: ERR_INVALID_PARAMETER is that check, ERR_UNAVAILABLE would be the earlier one of the dispatch limit.
	const auto refuse = [&](uint32_t p_capacity, uint32_t p_key_bits) {
		SortKeyConfig key_config = _gs_probe_key_config();
		if (p_key_bits == 32u) {
			key_config.key_bits = 32;
			key_config.tile_bits = 16;
			key_config.depth_bits = 16;
		}
		const uint32_t before = RadixSort::get_kernel_compiles_for_testing();
		Ref<RadixSort> refused;
		refused.instantiate();
		refused->set_key_config(key_config);
		ERR_PRINT_OFF
		const Error err = refused->initialize(rd, p_capacity);
		ERR_PRINT_ON
		CHECK_MESSAGE(err == ERR_INVALID_PARAMETER, "forcing premise: refused by another check, error ", int(err));
		CHECK(RadixSort::get_kernel_sets_for_testing() == sets + 1u);
		return RadixSort::get_kernel_compiles_for_testing() - before;
	};
	g_gpu_sorting_config.radix_bits = 4u;
	CHECK(refuse(600000000u, 64u) == 0u);
	CHECK(sorts(large, 250000u, 0x5a4e5u));
	CHECK_MESSAGE(refuse(1200000000u, 32u) >= 5u, "forcing premise: refused before it built kernels of its own");

	// The old sorter shut down before the new one exists: the hold carries the kernels over.
	{
		const RadixSort::KernelHold hold(large);
		large->shutdown();
		CHECK_MESSAGE(build(small, 60000u, 64u) == 0u, "the kernels did not outlast the gap");
	}
	CHECK(sorts(small, 50000u, 0x5a4e6u));
	{
		const RadixSort::KernelHold hold(small);
		small->shutdown();
		CHECK(RadixSort::get_kernel_sets_for_testing() == sets + 1u);
	}
	CHECK_MESSAGE(RadixSort::get_kernel_sets_for_testing() == sets, "a hold without a new sorter left the kernels behind");

	// The pipeline frees its sorter before it builds the larger one.
	Ref<GPUSortingPipeline> pipeline;
	pipeline.instantiate();
	pipeline->set_manage_buffers(false); // Only its sorter.
	pipeline->set_forced_sort_algorithm(GPUSorterFactory::ALGORITHM_RADIX);
	CHECK(pipeline->initialize(rd, 60000u) == OK);
	CHECK(RadixSort::get_kernel_sets_for_testing() == sets + 1u);
	const uint32_t before_growth = RadixSort::get_kernel_compiles_for_testing();
	pipeline->rebuild_sorter(300000u);
	CHECK(pipeline->get_sorter_rebuild_count() == 2u);
	CHECK(pipeline->get_max_elements() >= 300000u);
	CHECK_MESSAGE(RadixSort::get_kernel_compiles_for_testing() == before_growth, "the pipeline compiled its kernels again to grow");
	pipeline->shutdown();
	CHECK(RadixSort::get_kernel_sets_for_testing() == sets);
}

TEST_CASE("[GaussianSplatting][GpuSort][RequiresGPU] Radix layout probe without an answer keeps the legacy kernels") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		FAIL("asynchronous probe test requires the GPU harness RenderingDevice");
		return;
	}
	ScopedGpuSortManagerDevice manager_device(rd);
	RadixSort::reset_block_probe_cache_for_testing();
	Ref<RadixSort> sorter;
	{
		RadixSort::ScopedBlockProbeDropAnswerForTesting drop;
		RadixSort::ScopedBlockProbeDeadlineForTesting deadline(1500u, 4u);
		sorter.instantiate();
		sorter->set_key_config(_gs_probe_key_config());
		if (!(sorter->initialize(rd, 60000u) == OK)) {
			FAIL("sorter->initialize(rd, 60000u) == OK");
			return;
		}
		if (!(sorter->is_block_probe_pending())) {
			FAIL("sorter->is_block_probe_pending()");
			return;
		}
		// The wait every block-path test uses reports a probe without an answer, so those tests fail, never pass empty.
		const String waited = _gs_await_block_probe(rd, sorter, 300000u);
		CHECK_FALSE(waited.is_empty());
		CHECK(sorter->is_block_probe_pending());
		CHECK_FALSE(sorter->has_block_path());
		bool block = true, pending = false;
		CHECK(_gs_probe_sort_matches(rd, sorter, 50000u, 0x5eed04u, block, pending));
		CHECK_FALSE(block);
		CHECK(pending);
		// Accessors and frames alone do not end the wait; frames that sort past the deadline do: fail closed, the reason logged once.
		uint32_t sorts = 0;
		const auto failed = gs_pump_until([&]() {
			_gs_advance_probe_frame(rd);
			bool sorted_block = true, sorted_pending = false;
			CHECK(_gs_probe_sort_matches(rd, sorter, 20000u, 0x5eed10u + sorts, sorted_block, sorted_pending));
			CHECK_FALSE(sorted_block);
			++sorts;
			return !sorter->is_block_probe_pending();
		}, 5000000u);
		MESSAGE("no answer: legacy kernels kept after ", sorts, " sort(s)");
		CHECK(sorts >= 3u); // the first sort above and these: four sorts waited
		if (!(failed.ready())) {
			FAIL(std::string(failed.describe().utf8().get_data()));
			return;
		}
		CHECK_FALSE(sorter->has_block_path());
		CHECK(sorter->get_block_path_unavailable_reason().contains("no answer within 1500 ms"));
		CHECK(RadixSort::get_block_probe_state_for_testing(rd) == 2);
		CHECK(_gs_probe_sort_matches(rd, sorter, 50000u, 0x5eed05u, block, pending));
		CHECK_FALSE(block);
		CHECK_FALSE(pending);
	}
	// A late answer does not reopen the failed entry: delivered directly (the dropped readback has no second copy), a valid
	// layout leaves the entry failed, and a new build on the device keeps the legacy kernels too.
	RadixSort::deliver_block_probe_answer_for_testing(rd, gs_radix_block_sort::kBlockThreads / 32u, 32u);
	CHECK(RadixSort::get_block_probe_state_for_testing(rd) == 2);
	_gs_advance_probe_frame(rd);
	Ref<RadixSort> again;
	again.instantiate();
	again->set_key_config(_gs_probe_key_config());
	if (!(again->initialize(rd, 60000u) == OK)) {
		FAIL("again->initialize(rd, 60000u) == OK");
		return;
	}
	CHECK_FALSE(again->is_block_probe_pending());
	CHECK_FALSE(again->has_block_path());
	CHECK(again->get_block_path_unavailable_reason().contains("no answer"));
	sorter->shutdown();
	again->shutdown();
	RadixSort::reset_block_probe_cache_for_testing(); // later tests probe this device afresh
}

} // namespace TestGaussianSplatting
