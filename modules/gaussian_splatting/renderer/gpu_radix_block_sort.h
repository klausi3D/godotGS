#pragma once

// Block radix sort for the 64-bit overlap keys (lane F step 1b): the RadixSort fast path.
//
// The same stable LSD sort as RadixSort's legacy kernels (8 digits of 8 bits, equal keys keep input
// order), so the output is bit-identical. Per frame:
//   clear + one histogram of all 8 digits + one scan of it: the digits' global offsets (Onesweep's upfront
//   histogram, Adinets & Merrill 2022);
//   per digit, over blocks of 4096 keys (256 threads x 16 keys):
//     count:   the block's digit counts (subgroup peer masks, one shared atomic per digit and subgroup);
//     scan:    one workgroup per digit, a parallel scan over the blocks (reduce-then-scan, no look-back:
//              Vulkan gives no forward-progress guarantee across workgroups);
//     scatter: each subgroup ranks its 16 x gl_SubgroupSize consecutive keys in input order with ballot
//              peer masks (warp-level multi-split), subgroups and blocks are placed in order.
// The legacy path walks a histogram per 256 keys and scans each bin with a single thread; this path keeps
// 16x fewer block counts and scans them in parallel.
//
// Any stable LSD sort of the full key gives the same order, so this path replaces the legacy kernels at either
// legacy digit width (4-bit by default: 16 passes; this path always uses 8 digits of 8 bits).
//
// Requirements (otherwise RadixSort keeps its legacy kernels): 64-bit keys, subgroup
// basic + ballot in compute, a subgroup size of at least 16, a 256-thread workgroup and 16 KiB of shared
// memory, and a scatter pipeline whose 256 threads fill whole subgroups (probed once per device:
// subgroup_layout_reason). The scatter's serial branch (stable, slow) stays for partial subgroups; tests reach it
// with FORCE_SERIAL_SCATTER.

#include "core/string/ustring.h"
#include "servers/rendering/rendering_device.h"

namespace gs_radix_block_sort {

static constexpr uint32_t kBlockThreads = 256u;
static constexpr uint32_t kKeysPerThread = 16u;
static constexpr uint32_t kBlockKeys = kBlockThreads * kKeysPerThread; // 4096
static constexpr uint32_t kRadixBits = 8u;
static constexpr uint32_t kRadix = 1u << kRadixBits; // 256
static constexpr uint32_t kDigits = 8u;
static constexpr uint32_t kMinSubgroupSize = 16u; // 256 / 16 = 16 subgroups = the scatter's shared rows
static constexpr uint32_t kSharedBytes = 16u * kRadix * 4u;

// What the device offers, as RadixSort reads it (its testing ceilings included).
struct DeviceSupport {
	uint64_t workgroup_size_x = 0;
	uint64_t workgroup_invocations = 0;
	uint64_t shared_memory_bytes = 0;
	uint64_t workgroup_count_x = 0; // dispatch X limit
	uint64_t max_elements = 0; // the sorter's capacity: one count/scatter workgroup per 4096 keys
	uint64_t subgroup_ops = 0;
	uint64_t subgroup_stages = 0;
	uint64_t subgroup_size = 0;
	uint64_t subgroup_min_size = 0; // 0: not reported
	bool subgroups_allowed = false; // false under subgroup_prefix_mode = force_off
};

// Empty when supported, else the reason the legacy kernels stay.
String unsupported_reason(const DeviceSupport &p_device, bool p_64bit_keys);

// Empty when the scatter pipeline's probed layout (gl_NumSubgroups x gl_SubgroupSize) fills its 256 threads with at
// most 16 subgroups, else the reason the legacy kernels stay.
String subgroup_layout_reason(uint32_t p_num_subgroups, uint32_t p_subgroup_size);

enum Kernel {
	KERNEL_CLEAR,
	KERNEL_DIGIT_HISTOGRAM,
	KERNEL_DIGIT_SCAN,
	KERNEL_COUNT,
	KERNEL_BLOCK_SCAN,
	KERNEL_SCATTER,
	KERNEL_MAX,
};

// GLSL of one kernel (exposed for the shader-compile test).
String kernel_source(Kernel p_kernel, bool p_force_serial_scatter = false);

struct Pipelines {
	RID shader[KERNEL_MAX];
	RID pipeline[KERNEL_MAX];
	RID digit_histogram; // kDigits x kRadix words
	RID digit_offsets; // kDigits x kRadix words
	bool is_valid() const;
	Error create(RenderingDevice *p_rd, bool p_force_serial_scatter = false);
	void free(RenderingDevice *p_rd);
};

// Push constants of every kernel (16 bytes).
struct PushConstants {
	uint32_t pass = 0;
	uint32_t capacity = 0;
	uint32_t pad0 = 0;
	uint32_t pad1 = 0;
};

} // namespace gs_radix_block_sort
