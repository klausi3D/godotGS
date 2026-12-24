#include "gpu_radix_block_sort.h"

#include "core/error/error_macros.h"

namespace gs_radix_block_sort {

String unsupported_reason(const DeviceSupport &p_device, bool p_64bit_keys) {
	if (!p_64bit_keys) {
		return "not a 64-bit key";
	}
	if (!p_device.subgroups_allowed) {
		return "subgroup kernels are off (subgroup_prefix_mode)";
	}
	const bool basic = (p_device.subgroup_ops & RenderingDevice::SUBGROUP_BASIC_BIT) != 0;
	const bool ballot = (p_device.subgroup_ops & RenderingDevice::SUBGROUP_BALLOT_BIT) != 0;
	const bool compute = (p_device.subgroup_stages & RenderingDevice::SHADER_STAGE_COMPUTE_BIT) != 0;
	if (!basic || !ballot || !compute) {
		return "no subgroup basic + ballot in compute";
	}
	// The smallest size the driver may pick decides the scatter's rows (one per subgroup, at most 16).
	const uint64_t smallest = p_device.subgroup_min_size > 0 ? p_device.subgroup_min_size : p_device.subgroup_size;
	if (smallest < kMinSubgroupSize || p_device.subgroup_size < kMinSubgroupSize) {
		return vformat("subgroup size %d (min %d) below %d", int64_t(p_device.subgroup_size), int64_t(p_device.subgroup_min_size), kMinSubgroupSize);
	}
	if (p_device.workgroup_size_x < kBlockThreads || p_device.workgroup_invocations < kBlockThreads) {
		return "no 256-thread workgroup";
	}
	if (p_device.shared_memory_bytes < kSharedBytes) {
		return "less than 16 KiB of shared memory";
	}
	// Dispatches: kRadix workgroups for the block scan, one per block for count and scatter.
	const uint64_t blocks = (p_device.max_elements + kBlockKeys - 1u) / kBlockKeys;
	if (p_device.workgroup_count_x < MAX(uint64_t(kRadix), blocks)) {
		return vformat("dispatch X limit %d below %d workgroups", int64_t(p_device.workgroup_count_x), int64_t(MAX(uint64_t(kRadix), blocks)));
	}
	return String();
}

String subgroup_layout_reason(uint32_t p_num_subgroups, uint32_t p_subgroup_size) {
	if (p_num_subgroups == 0u || p_subgroup_size == 0u || p_num_subgroups > kBlockThreads / kMinSubgroupSize ||
			uint64_t(p_num_subgroups) * p_subgroup_size != kBlockThreads) {
		return vformat("scatter subgroups %d x %d do not fill 256 threads in at most 16 subgroups", p_num_subgroups, p_subgroup_size);
	}
	return String();
}

// One source; KERNEL_* selects the entry and the buffers it binds.
static const char *kCommon = R"(
#extension GL_KHR_shader_subgroup_basic : enable
#extension GL_KHR_shader_subgroup_ballot : enable

#define BLOCK_THREADS 256u
#define KEYS_PER_THREAD 16u
#define BLOCK_KEYS 4096u
#define RADIX 256u
#define DIGITS 8u
#define MAX_SUBGROUPS 16u

layout(local_size_x = 256) in;

layout(push_constant) uniform PushConstants {
	uint pass;
	uint capacity;
	uint pad0;
	uint pad1;
} params;

#if defined(KERNEL_DIGIT_HISTOGRAM) || defined(KERNEL_COUNT) || defined(KERNEL_BLOCK_SCAN) || defined(KERNEL_SCATTER)
// IndirectDispatchLayout: element_count follows dispatch_xyz.
layout(set = 0, binding = 0, std430) restrict readonly buffer IndirectCount {
	uint dispatch_xyz[3];
	uint element_count;
} indirect;

uint key_count() {
	return min(indirect.element_count, params.capacity);
}

uint block_count() {
	return (key_count() + BLOCK_KEYS - 1u) / BLOCK_KEYS;
}
#endif

#if defined(KERNEL_DIGIT_HISTOGRAM) || defined(KERNEL_COUNT) || defined(KERNEL_SCATTER)
layout(set = 0, binding = 1, std430) restrict readonly buffer KeysIn {
	uvec2 keys[];
} keys_in;

// uvec2 = (low word, high word) of the little-endian uint64 key.
uint digit_of(uvec2 p_key, uint p_digit) {
	return p_digit < 4u ? ((p_key.x >> (8u * p_digit)) & 255u) : ((p_key.y >> (8u * (p_digit - 4u))) & 255u);
}

uint lanes(uvec4 p_mask) {
	uvec4 c = uvec4(bitCount(p_mask));
	return c.x + c.y + c.z + c.w;
}

// The active lanes of this subgroup whose key is valid and has the same digit (warp-level multi-split).
// Every lane must call it (uniform control flow).
uvec4 peers(bool p_valid, uint p_digit) {
	uvec4 mask = subgroupBallot(p_valid);
	for (uint b = 0u; b < 8u; ++b) {
		bool bit = ((p_digit >> b) & 1u) != 0u;
		uvec4 set_lanes = subgroupBallot(bit);
		mask &= bit ? set_lanes : ~set_lanes;
	}
	return mask;
}
#endif

#if defined(KERNEL_CLEAR) || defined(KERNEL_DIGIT_HISTOGRAM) || defined(KERNEL_DIGIT_SCAN)
layout(set = 0, binding = 5, std430) restrict buffer DigitHistogram {
	uint counts[]; // [digit * RADIX + bin]
} digit_histogram;
#endif

#if defined(KERNEL_DIGIT_SCAN) || defined(KERNEL_BLOCK_SCAN)
layout(set = 0, binding = 6, std430) restrict buffer DigitOffsets {
	uint offsets[]; // [digit * RADIX + bin]: keys with a smaller digit value
} digit_offsets;
#endif

#if defined(KERNEL_COUNT) || defined(KERNEL_BLOCK_SCAN)
layout(set = 0, binding = 7, std430) restrict buffer BlockCounts {
	uint counts[]; // [bin * blocks + block]
} block_counts;
#endif

#if defined(KERNEL_BLOCK_SCAN) || defined(KERNEL_SCATTER)
layout(set = 0, binding = 8, std430) restrict buffer BlockOffsets {
	uint offsets[]; // [bin * blocks + block]: the block's first output slot for that bin
} block_offsets;
#endif

#if defined(KERNEL_DIGIT_SCAN) || defined(KERNEL_BLOCK_SCAN)
shared uint scan_buffer[BLOCK_THREADS];

// Exclusive scan over the workgroup's 256 values; every thread must call it.
uint workgroup_exclusive_scan(uint p_value, out uint r_total) {
	uint t = gl_LocalInvocationID.x;
	scan_buffer[t] = p_value;
	barrier();
	for (uint offset = 1u; offset < BLOCK_THREADS; offset <<= 1u) {
		uint add = t >= offset ? scan_buffer[t - offset] : 0u;
		barrier();
		scan_buffer[t] += add;
		barrier();
	}
	uint inclusive = scan_buffer[t];
	r_total = scan_buffer[BLOCK_THREADS - 1u];
	barrier();
	return inclusive - p_value;
}
#endif

#if defined(KERNEL_CLEAR)
void main() {
	digit_histogram.counts[gl_WorkGroupID.x * RADIX + gl_LocalInvocationID.x] = 0u;
}
#endif

#if defined(KERNEL_DIGIT_HISTOGRAM)
shared uint histogram[DIGITS * RADIX];

void main() {
	uint t = gl_LocalInvocationID.x;
	for (uint i = t; i < DIGITS * RADIX; i += BLOCK_THREADS) {
		histogram[i] = 0u;
	}
	barrier();
	uint n = key_count();
	uint base = gl_WorkGroupID.x * BLOCK_KEYS;
	for (uint k = 0u; k < KEYS_PER_THREAD; ++k) {
		uint idx = base + k * BLOCK_THREADS + t;
		bool valid = idx < n;
		uvec2 key = valid ? keys_in.keys[idx] : uvec2(0u);
		for (uint d = 0u; d < DIGITS; ++d) {
			uint digit = digit_of(key, d);
			uvec4 same = peers(valid, digit);
			uint below = lanes(same & gl_SubgroupLtMask);
			uint total = lanes(same);
			if (valid && below + 1u == total) {
				atomicAdd(histogram[d * RADIX + digit], total);
			}
		}
	}
	barrier();
	for (uint i = t; i < DIGITS * RADIX; i += BLOCK_THREADS) {
		uint c = histogram[i];
		if (c != 0u) {
			atomicAdd(digit_histogram.counts[i], c);
		}
	}
}
#endif

#if defined(KERNEL_DIGIT_SCAN)
void main() {
	uint i = gl_WorkGroupID.x * RADIX + gl_LocalInvocationID.x;
	uint total;
	digit_offsets.offsets[i] = workgroup_exclusive_scan(digit_histogram.counts[i], total);
}
#endif

#if defined(KERNEL_COUNT)
shared uint histogram[RADIX];

void main() {
	uint t = gl_LocalInvocationID.x;
	uint blocks = block_count();
	uint block = gl_WorkGroupID.x;
	if (block >= blocks) {
		return;
	}
	histogram[t] = 0u;
	barrier();
	uint n = key_count();
	uint base = block * BLOCK_KEYS;
	for (uint k = 0u; k < KEYS_PER_THREAD; ++k) {
		uint idx = base + k * BLOCK_THREADS + t;
		bool valid = idx < n;
		uint digit = valid ? digit_of(keys_in.keys[idx], params.pass) : 0u;
		uvec4 same = peers(valid, digit);
		uint below = lanes(same & gl_SubgroupLtMask);
		uint total = lanes(same);
		if (valid && below + 1u == total) {
			atomicAdd(histogram[digit], total);
		}
	}
	barrier();
	block_counts.counts[t * blocks + block] = histogram[t];
}
#endif

#if defined(KERNEL_BLOCK_SCAN)
void main() {
	uint bin = gl_WorkGroupID.x;
	uint t = gl_LocalInvocationID.x;
	uint blocks = block_count();
	uint carry = digit_offsets.offsets[params.pass * RADIX + bin];
	for (uint first = 0u; first < blocks; first += BLOCK_THREADS) {
		uint i = first + t;
		uint value = i < blocks ? block_counts.counts[bin * blocks + i] : 0u;
		uint total;
		uint exclusive = workgroup_exclusive_scan(value, total);
		if (i < blocks) {
			block_offsets.offsets[bin * blocks + i] = carry + exclusive;
		}
		carry += total;
	}
}
#endif

#if defined(KERNEL_SCATTER)
layout(set = 0, binding = 2, std430) restrict writeonly buffer KeysOut {
	uvec2 keys[];
} keys_out;

layout(set = 0, binding = 3, std430) restrict readonly buffer ValuesIn {
	uint values[];
} values_in;

layout(set = 0, binding = 4, std430) restrict writeonly buffer ValuesOut {
	uint values[];
} values_out;

// Per subgroup and bin: first the subgroup's running count, then its first output slot.
shared uint rows[MAX_SUBGROUPS * RADIX];

void main() {
	uint t = gl_LocalInvocationID.x;
	if (params.pad0 != 0u) {
		// Layout probe (RadixSort::_probe_block_scatter_layout): this pipeline's subgroups, read back once per device.
		if (t == 0u) {
			block_offsets.offsets[0] = gl_NumSubgroups;
			block_offsets.offsets[1] = gl_SubgroupSize;
		}
		return;
	}
	uint blocks = block_count();
	uint block = gl_WorkGroupID.x;
	if (block >= blocks) {
		return;
	}
	uint n = key_count();
	uint base = block * BLOCK_KEYS;
	uint subgroups = gl_NumSubgroups;
#if defined(FORCE_SERIAL_SCATTER)
	bool full = false; // test build: the serial branch below
#else
	bool full = subgroups * gl_SubgroupSize == BLOCK_THREADS && subgroups <= MAX_SUBGROUPS;
#endif
	if (!full) {
		// Partial subgroups: rank the block serially in input order (stable, slow). RadixSort probes the layout once
		// per device and keeps the legacy kernels where it is not full, so only FORCE_SERIAL_SCATTER reaches this.
		rows[t] = block_offsets.offsets[t * blocks + block];
		barrier();
		if (t == 0u) {
			for (uint k = 0u; k < BLOCK_KEYS; ++k) {
				uint idx = base + k;
				if (idx >= n) {
					break;
				}
				uvec2 key = keys_in.keys[idx];
				uint digit = digit_of(key, params.pass);
				uint dest = rows[digit];
				rows[digit] = dest + 1u;
				keys_out.keys[dest] = key;
				values_out.values[dest] = values_in.values[idx];
			}
		}
		return;
	}
	for (uint i = t; i < subgroups * RADIX; i += BLOCK_THREADS) {
		rows[i] = 0u;
	}
	barrier();
	// Subgroup s owns the keys [s * 16 * size, (s + 1) * 16 * size) of the block, walked in 16 steps of
	// size consecutive keys: (subgroup, step, lane) is input order.
	uint sg = gl_SubgroupID;
	uint size = gl_SubgroupSize;
	uint lane = gl_SubgroupInvocationID;
	uint first = base + sg * KEYS_PER_THREAD * size + lane;
	uint ranked[KEYS_PER_THREAD]; // digit << 16 | rank inside the subgroup, or ~0u
	for (uint k = 0u; k < KEYS_PER_THREAD; ++k) {
		uint idx = first + k * size;
		bool valid = idx < n;
		uint digit = valid ? digit_of(keys_in.keys[idx], params.pass) : 0u;
		uvec4 same = peers(valid, digit);
		uint below = lanes(same & gl_SubgroupLtMask);
		uint total = lanes(same);
		uint before = valid ? rows[sg * RADIX + digit] : 0u;
		subgroupBarrier();
		if (valid && below + 1u == total) {
			rows[sg * RADIX + digit] = before + total;
		}
		subgroupBarrier();
		ranked[k] = valid ? ((digit << 16u) | (before + below)) : 0xFFFFFFFFu;
	}
	barrier();
	// Thread t = bin t: the block's slot for the bin, then each subgroup's in subgroup order.
	uint slot = block_offsets.offsets[t * blocks + block];
	for (uint s = 0u; s < subgroups; ++s) {
		uint c = rows[s * RADIX + t];
		rows[s * RADIX + t] = slot;
		slot += c;
	}
	barrier();
	for (uint k = 0u; k < KEYS_PER_THREAD; ++k) {
		uint r = ranked[k];
		if (r == 0xFFFFFFFFu) {
			continue;
		}
		uint idx = first + k * size;
		uint dest = rows[sg * RADIX + (r >> 16u)] + (r & 0xFFFFu);
		keys_out.keys[dest] = keys_in.keys[idx];
		values_out.values[dest] = values_in.values[idx];
	}
}
#endif
)";

String kernel_source(Kernel p_kernel, bool p_force_serial_scatter) {
	static const char *names[KERNEL_MAX] = { "KERNEL_CLEAR", "KERNEL_DIGIT_HISTOGRAM", "KERNEL_DIGIT_SCAN", "KERNEL_COUNT",
		"KERNEL_BLOCK_SCAN", "KERNEL_SCATTER" };
	ERR_FAIL_INDEX_V(int(p_kernel), int(KERNEL_MAX), String());
	return String("#version 450\n#define ") + names[p_kernel] + "\n" + (p_force_serial_scatter ? "#define FORCE_SERIAL_SCATTER\n" : "") + kCommon;
}

bool Pipelines::is_valid() const {
	for (int i = 0; i < KERNEL_MAX; ++i) {
		if (!pipeline[i].is_valid()) {
			return false;
		}
	}
	return digit_histogram.is_valid() && digit_offsets.is_valid();
}

Error Pipelines::create(RenderingDevice *p_rd, bool p_force_serial_scatter) {
	ERR_FAIL_NULL_V(p_rd, ERR_CANT_CREATE);
	digit_histogram = p_rd->storage_buffer_create(kDigits * kRadix * sizeof(uint32_t));
	digit_offsets = p_rd->storage_buffer_create(kDigits * kRadix * sizeof(uint32_t));
	if (!digit_histogram.is_valid() || !digit_offsets.is_valid()) {
		free(p_rd);
		return ERR_CANT_CREATE;
	}
	p_rd->set_resource_name(digit_histogram, "GS_RadixBlockSortDigitHistogram");
	p_rd->set_resource_name(digit_offsets, "GS_RadixBlockSortDigitOffsets");
	for (int i = 0; i < KERNEL_MAX; ++i) {
		String error;
		const Vector<uint8_t> spirv = p_rd->shader_compile_spirv_from_source(RD::SHADER_STAGE_COMPUTE,
				kernel_source(Kernel(i), p_force_serial_scatter), RenderingDevice::SHADER_LANGUAGE_GLSL, &error);
		if (spirv.is_empty()) {
			ERR_PRINT(vformat("RadixSort block path: kernel %d failed to compile: %s", i, error));
			free(p_rd);
			return ERR_CANT_CREATE;
		}
		Vector<RenderingDevice::ShaderStageSPIRVData> stages;
		RenderingDevice::ShaderStageSPIRVData stage;
		stage.shader_stage = RD::SHADER_STAGE_COMPUTE;
		stage.spirv = spirv;
		stages.push_back(stage);
		shader[i] = p_rd->shader_create_from_spirv(stages);
		if (shader[i].is_valid()) {
			pipeline[i] = p_rd->compute_pipeline_create(shader[i]);
		}
		if (!pipeline[i].is_valid()) {
			free(p_rd);
			return ERR_CANT_CREATE;
		}
	}
	return OK;
}

void Pipelines::free(RenderingDevice *p_rd) {
	if (p_rd && digit_histogram.is_valid()) {
		p_rd->free(digit_histogram);
	}
	if (p_rd && digit_offsets.is_valid()) {
		p_rd->free(digit_offsets);
	}
	digit_histogram = RID();
	digit_offsets = RID();
	for (int i = 0; i < KERNEL_MAX; ++i) {
		if (p_rd && pipeline[i].is_valid() && p_rd->compute_pipeline_is_valid(pipeline[i])) {
			p_rd->free(pipeline[i]);
		}
		if (p_rd && shader[i].is_valid()) {
			p_rd->free(shader[i]);
		}
		pipeline[i] = RID();
		shader[i] = RID();
	}
}

} // namespace gs_radix_block_sort
