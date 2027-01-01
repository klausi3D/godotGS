#include "gaussian_splat_world_io.h"
#include "gaussian_splat_world_format.h"
#include "gaussian_splat_world_paged.h"

#include "../core/gs_vector_alloc.h"

#include "core/error/error_macros.h"
#include "core/io/compression.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/io/resource_importer.h"
#include "core/math/math_funcs.h"
#include "core/string/ustring.h"
#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_hlod_job.h"
#include "../core/gaussian_splat_hlod_merge.h"
#include "../core/gaussian_splat_hlod_tree.h"
#include "../core/gaussian_splat_world.h"
#include "../core/streaming_gsq_chunk_payload_source.h"
#include "../interfaces/gpu_culler.h"
#include "../lod/hlod_world_route_check.h"
#include "../logger/gs_logger.h"
#include "gs_atomic_file_writer.h"
#include "gsq/gsq_codec.h"
#include "gsq/gsq_page_builder.h"
#include "io_settings_utils.h"

#include <algorithm>
#include <cfloat>
#include <cstring>
#include <cstdint>
#include <iterator>
#include <cmath>
#include <limits>

#ifdef TESTS_ENABLED
ResourceFormatSaverGaussianSplatWorld::HlodSnapshotTestHook ResourceFormatSaverGaussianSplatWorld::hlod_snapshot_test_hook = nullptr;
void *ResourceFormatSaverGaussianSplatWorld::hlod_snapshot_test_userdata = nullptr;
ResourceFormatSaverGaussianSplatWorld::OfflineWriteTestHook
        ResourceFormatSaverGaussianSplatWorld::offline_write_test_hook = nullptr;
void *ResourceFormatSaverGaussianSplatWorld::offline_write_test_userdata = nullptr;
#endif

namespace {

static constexpr uint32_t kWorldMagic = gs_world_format::kMagic; // 'GSPW' little-endian.
// v1 plain and v2 HLOD remain readable with their historical raw layout.
// Both new plain and HLOD worlds use the explicit-layout v3 schema.
static constexpr uint32_t kWorldVersion = gs_world_format::kVersion;
static constexpr uint32_t kMaxShDegree = 4;
// Gaussian.sh_1[3] holds at most 3 first-order coefficients on disk, and
// GaussianData::set_gaussian_payload() clamps p_sh_first_order_count to 3, so
// a value above 3 cannot have been produced by the in-tree saver. sh_high_order
// has no equivalent ceiling — set_gaussian_payload accepts arbitrary counts and
// the saver writes them verbatim — so it is bounded only by the structural
// `fits_within` + `_checked_mul_u64` checks below, not by a magnitude cap.
static constexpr uint32_t kMaxShFirstOrder = 3u;
static constexpr uint32_t kFlagHasMetadata = gs_world_format::kFlagHasMetadata;
static constexpr uint32_t kFlagIs2D = gs_world_format::kFlagIs2D;
static constexpr uint32_t kFlagHasChunks = gs_world_format::kFlagHasChunks;
static constexpr uint32_t kFlagHasHighSh = gs_world_format::kFlagHasHighSh;
static constexpr uint32_t kFlagCompressed = gs_world_format::kFlagCompressed;
static constexpr uint32_t kFlagResidentPayload = gs_world_format::kFlagResidentPayload;
static constexpr uint32_t kFlagHasHlod = gs_world_format::kFlagHasHlod;
static constexpr uint64_t kHeaderSizeBytesV1 = gs_world_format::kLegacyPrefixBytes;
static constexpr uint64_t kHeaderSizeBytes = gs_world_format::kPrefixBytes;
static constexpr uint64_t kHlodHeaderSizeBytes = kHeaderSizeBytes + gs_world_format::kHlodExtensionBytes;

// Bound on the *decompressed* resident gaussian payload for compressed worlds.
// The uncompressed path is bounded structurally by `fits_within` (you cannot claim
// more splats than the file has bytes); the compressed path decouples splat_count
// from file_len, so without this cap a crafted ~100-byte file can set a large
// splat_count and drive `gaussians.resize(splat_count)` to a multi-GiB allocation
// -> LocalVector CRASH_COND aborts the engine instead of returning an error.
// KEEP IN SYNC with the header validator in io/resource_importer_gsplatworld.cpp.
//
// The cap is INT32_MAX (~2 GiB), the gzip decompression limit: `Compression::
// decompress` for MODE_GZIP ERR_FAILs on any destination larger than INT32_MAX
// (core/io/compression.cpp) because zlib's implementation uses C++ `int`. A
// compressed world declaring more than that can therefore NEVER decompress, so
// rejecting it here is not a false positive — it just moves the guaranteed failure
// ahead of a pointless multi-GiB allocation. (A ratio-of-compressed-size cap is
// deliberately NOT used: gzip on a highly regular payload can legitimately exceed
// any fixed ratio, which would reject valid round-trippable files.)
static constexpr uint64_t kMaxCompressedGaussianBytes = INT32_MAX;

static bool fits_within(uint64_t p_offset, uint64_t p_size, uint64_t p_file_len) {
	if (p_offset > p_file_len) {
		return false;
	}
	return p_size <= (p_file_len - p_offset);
}

static bool checked_mul_u64(uint64_t p_a, uint64_t p_b, uint64_t &r_result) {
	if (p_a != 0u && p_b > (UINT64_MAX / p_a)) {
		return false;
	}
	r_result = p_a * p_b;
	return true;
}

struct ChunkRecord {
	Vector3 bounds_pos;
	Vector3 bounds_size;
	Vector3 center;
	float radius = 0.0f;
	uint64_t indices_offset = 0;
	uint32_t index_count = 0;
	uint32_t reserved = 0;
};

static bool _read_exact(Ref<FileAccess> p_file, void *p_dst, uint64_t p_size) {
	ERR_FAIL_COND_V(p_file.is_null(), false);
	uint8_t *dst = static_cast<uint8_t *>(p_dst);
	// Read in <=256 MB slices to avoid MSVC CRT fread issues with >2 GB reads.
	constexpr uint64_t kSliceBytes = 256u * 1024u * 1024u;
	uint64_t remaining = p_size;
	while (remaining > 0) {
		uint64_t slice = (remaining > kSliceBytes) ? kSliceBytes : remaining;
		uint64_t got = p_file->get_buffer(dst, slice);
		if (got != slice) {
			return false;
		}
		dst += slice;
		remaining -= slice;
	}
	return true;
}

static void _write_vec3(Ref<FileAccess> p_file, const Vector3 &p_value) {
	p_file->store_float(p_value.x);
	p_file->store_float(p_value.y);
	p_file->store_float(p_value.z);
}

static Vector3 _read_vec3(Ref<FileAccess> p_file) {
	// #1048: each get_float() advances the cursor, and C++ leaves the evaluation
	// order of function arguments unspecified. Written as
	// Vector3(get_float(), get_float(), get_float()), any compiler that evaluated
	// the arguments right to left returned every vector as (z, y, x). Separate
	// statements fix the order regardless of compiler.
	const float x = p_file->get_float();
	const float y = p_file->get_float();
	const float z = p_file->get_float();
	return Vector3(x, y, z);
}

static void _write_chunk_record(Ref<FileAccess> p_file, const ChunkRecord &p_record) {
	_write_vec3(p_file, p_record.bounds_pos);
	_write_vec3(p_file, p_record.bounds_size);
	_write_vec3(p_file, p_record.center);
	p_file->store_float(p_record.radius);
	p_file->store_64(p_record.indices_offset);
	p_file->store_32(p_record.index_count);
	p_file->store_32(p_record.reserved);
}

static ChunkRecord _read_chunk_record(Ref<FileAccess> p_file) {
	ChunkRecord record;
	record.bounds_pos = _read_vec3(p_file);
	record.bounds_size = _read_vec3(p_file);
	record.center = _read_vec3(p_file);
	record.radius = p_file->get_float();
	record.indices_offset = p_file->get_64();
	record.index_count = p_file->get_32();
	record.reserved = p_file->get_32();
	return record;
}

// Compression helpers
static PackedByteArray _compress_data(const uint8_t *p_data, uint64_t p_size) {
	PackedByteArray result;
	if (p_size == 0) return result;
	
	int64_t max_compressed = Compression::get_max_compressed_buffer_size(p_size, Compression::MODE_GZIP);
	// #798: Compression::compress() does not null-check p_dst; it passes it to the codec.
	// A failed resize leaves ptrw() null, so this would write through it. Fail closed to
	// the empty array this function already returns for a failed compression.
	if (!gs_resize_or_fail(result, max_compressed, "GaussianSplatWorldIO::_compress_data")) {
		return PackedByteArray();
	}

	int64_t compressed_size = Compression::compress(result.ptrw(), p_data, p_size, Compression::MODE_GZIP);
	if (compressed_size <= 0 || compressed_size > max_compressed) {
		return PackedByteArray(); // Compression failed
	}
	
	// #798 review (post-merge review of #802): the SHRINK needs checking too -- a class the
	// original sweep predicate missed, since it only looked for "resize then write past the
	// end". CowData::_fork_allocate() keeps the old size when a realloc fails, so a failed
	// shrink leaves `result` at max_compressed: compressed_size valid bytes followed by an
	// UNINITIALIZED heap tail (sized with resize(), not resize_initialized()). The caller
	// stores result.size(), so that tail would be written into the .gsplatworld file -- and
	// gzip stops at the stream end, so the file still LOADS while carrying leaked process
	// memory. Fail closed to the empty array this function already uses for a failed compress.
	if (result.resize(compressed_size) != OK) {
		ERR_PRINT(vformat("[GaussianSplatWorldIO] Failed to trim the compression buffer from %d to %d "
						  "bytes; discarding it rather than writing the uninitialized tail.",
				int64_t(max_compressed), int64_t(compressed_size)));
		return PackedByteArray();
	}
	return result;
}

static bool _decompress_data(const uint8_t *p_compressed, uint64_t p_compressed_size, uint8_t *p_dst, uint64_t p_original_size) {
	if (p_compressed_size == 0 || p_original_size == 0) return false;
	
	int64_t result = Compression::decompress(p_dst, p_original_size, p_compressed, p_compressed_size, Compression::MODE_GZIP);
	return result == static_cast<int64_t>(p_original_size);
}

static Error _ensure_file_write_ok(const Ref<FileAccess> &p_file, const char *p_context) {
	ERR_FAIL_COND_V_MSG(p_file.is_null(), ERR_INVALID_PARAMETER, "FileAccess is null while checking write status.");
	const Error io_error = p_file->get_error();
	if (io_error != OK) {
		ERR_PRINT(vformat("[GaussianSplatWorldIO] Write failure in %s (error=%d).",
				p_context ? p_context : "unknown",
				(int)io_error));
		return io_error;
	}
	return OK;
}

static Error _materialize_payload_source_for_save(const GaussianSplatWorld *p_world, Ref<GaussianData> &r_gaussian_data) {
	ERR_FAIL_COND_V(p_world == nullptr, ERR_INVALID_PARAMETER);
	Ref<ChunkPayloadSource> payload_source = p_world->get_chunk_payload_source();
	ERR_FAIL_COND_V_MSG(payload_source.is_null() || !payload_source->is_valid(), ERR_UNCONFIGURED,
			"GaussianSplatWorld has no valid source-backed payload to save.");

	LocalVector<Gaussian> gaussians;
	LocalVector<Vector3> sh_high_order;
	uint32_t sh_first_order = 0;
	uint32_t sh_high_order_count = 0;
	if (!payload_source->capture_chunk_snapshot(0, payload_source->get_count(),
				gaussians, sh_high_order, sh_first_order, sh_high_order_count)) {
		return ERR_FILE_CANT_READ;
	}

	r_gaussian_data.instantiate();
	r_gaussian_data->set_gaussian_payload(gaussians, sh_high_order,
			sh_first_order, sh_high_order_count, p_world->get_2d_mode(), p_world->get_antialiased());
	return OK;
}

struct WorldSaveLayout {
	uint32_t splat_count = 0;
	uint32_t sh_degree = 0;
	uint32_t sh_first_order = 0;
	uint32_t sh_high_order = 0;
	uint32_t chunk_count = 0;
	uint32_t flags = 0;
	uint64_t gaussian_bytes = 0;
	uint64_t sh_bytes = 0;
	uint64_t chunk_table_bytes = 0;
	uint64_t indices_bytes = 0;
	uint64_t gaussian_stored_bytes = 0;
	uint64_t gaussian_offset = kHeaderSizeBytes;
	uint64_t sh_offset = 0;
	uint64_t chunk_table_offset = 0;
	uint64_t indices_offset = 0;
	uint64_t metadata_offset = 0;
	uint64_t metadata_size = 0;
	bool use_compression = false;
	PackedByteArray compressed_gaussians;
	PackedByteArray metadata_bytes;
};

static uint64_t _count_chunk_indices(const Vector<StaticChunk> &p_chunks) {
	uint64_t total_indices = 0;
	for (int i = 0; i < p_chunks.size(); i++) {
		total_indices += p_chunks[i].indices.size();
	}
	return total_indices;
}

static uint32_t _build_world_save_flags(const GaussianSplatWorld *p_world,
		const Ref<GaussianData> &p_gaussian_data,
		const Vector<StaticChunk> &p_chunks) {
	uint32_t flags = 0;
	if (!p_world->get_metadata().is_empty()) {
		flags |= kFlagHasMetadata;
	}
	if (p_gaussian_data->get_2d_mode()) {
		flags |= kFlagIs2D;
	}
	if (!p_chunks.is_empty()) {
		flags |= kFlagHasChunks;
	}
	if (p_gaussian_data->get_sh_high_order_count() > 0) {
		flags |= kFlagHasHighSh;
	}
	return flags;
}

static PackedByteArray _build_world_metadata_bytes(const GaussianSplatWorld *p_world, uint32_t p_flags) {
	String metadata_json;
	if ((p_flags & kFlagHasMetadata) != 0) {
		metadata_json = JSON::stringify(p_world->get_metadata());
	}
	return metadata_json.to_utf8_buffer();
}

static bool _compress_world_gaussians(const Ref<GaussianData> &p_gaussian_data,
		uint64_t p_gaussian_bytes,
		PackedByteArray &r_compressed_gaussians) {
	if (p_gaussian_bytes == 0) {
		return false;
	}

	r_compressed_gaussians = _compress_data(
			reinterpret_cast<const uint8_t *>(p_gaussian_data->get_gaussian_storage().ptr()),
			p_gaussian_bytes);
	if (r_compressed_gaussians.is_empty()) {
		return false;
	}

	GS_LOG_STREAMING_INFO(vformat("Compressed gaussian data: %d KB -> %d KB (%.1fx)",
			int(p_gaussian_bytes / 1024), int(r_compressed_gaussians.size() / 1024),
			float(p_gaussian_bytes) / float(r_compressed_gaussians.size())));
	return true;
}

static Error _build_world_save_layout(const GaussianSplatWorld *p_world,
		const Ref<GaussianData> &p_gaussian_data,
		const Vector<StaticChunk> &p_chunks,
		ResourceFormatSaverGaussianSplatWorld::PayloadSaveMode p_mode,
		WorldSaveLayout &r_layout) {
	WorldSaveLayout layout;
	layout.splat_count = p_gaussian_data->get_count();
	// A chunk list must index the payload it is saved with. Refuse rather than publish a file whose chunks name
	// splats it does not carry (#1692: a payload emptied under its chunks used to save OK with zero splats).
	for (int i = 0; i < p_chunks.size(); i++) {
		const Vector<uint32_t> &indices = p_chunks[i].indices;
		const uint32_t *ptr = indices.ptr();
		for (int64_t j = 0; j < indices.size(); j++) {
			if (ptr[j] >= layout.splat_count) {
				ERR_PRINT(vformat("[GaussianSplatWorldIO] Chunk %d index %d is outside the %d-splat payload; refusing to save mismatched chunks and payload.",
						i, int64_t(ptr[j]), int64_t(layout.splat_count)));
				return ERR_INVALID_DATA;
			}
		}
	}
	layout.sh_degree = p_gaussian_data->get_sh_degree();
	layout.sh_first_order = p_gaussian_data->get_sh_first_order_count();
	layout.sh_high_order = p_gaussian_data->get_sh_high_order_count();
	layout.chunk_count = p_chunks.size();
	layout.flags = _build_world_save_flags(p_world, p_gaussian_data, p_chunks);
	layout.metadata_bytes = _build_world_metadata_bytes(p_world, layout.flags);

	const uint64_t total_indices = _count_chunk_indices(p_chunks);
	layout.gaussian_bytes = uint64_t(layout.splat_count) * sizeof(Gaussian);
	layout.sh_bytes = uint64_t(layout.splat_count) * uint64_t(layout.sh_high_order) * sizeof(Vector3);
	layout.chunk_table_bytes = uint64_t(layout.chunk_count) * 56u;
	layout.indices_bytes = total_indices * sizeof(uint32_t);

	// Generic ResourceSaver::save() must preserve streamability. Compression is
	// only for the explicit resident export path because this gzip layout cannot
	// serve random-access chunk reads.
	const bool resident_only = p_mode == ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_RESIDENT_COMPRESSED ||
			p_mode == ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_RESIDENT_UNCOMPRESSED;
	if (resident_only) {
		layout.flags |= kFlagResidentPayload;
	}
	if (p_mode == ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_RESIDENT_COMPRESSED) {
		layout.use_compression = _compress_world_gaussians(p_gaussian_data, layout.gaussian_bytes, layout.compressed_gaussians);
		if (!layout.use_compression || layout.compressed_gaussians.is_empty()) {
			ERR_PRINT("[GaussianSplatWorldIO] Explicit resident-compressed save requested, but gaussian payload compression failed.");
			return ERR_CANT_CREATE;
		}
	}
	if (layout.use_compression) {
		layout.flags |= kFlagCompressed;
	}

	layout.gaussian_stored_bytes = layout.use_compression
			? (8 + layout.compressed_gaussians.size())
			: layout.gaussian_bytes;
	layout.sh_offset = layout.gaussian_offset + layout.gaussian_stored_bytes;
	layout.chunk_table_offset = layout.sh_offset + layout.sh_bytes;
	layout.indices_offset = layout.chunk_table_offset + layout.chunk_table_bytes;
	layout.metadata_offset = layout.metadata_bytes.is_empty() ? 0u
			: (kHeaderSizeBytes + layout.gaussian_stored_bytes + layout.sh_bytes + layout.chunk_table_bytes + layout.indices_bytes);
	layout.metadata_size = layout.metadata_bytes.size();
	r_layout = layout;
	return OK;
}

static Error _write_buffer_sliced(const Ref<FileAccess> &p_file,
		const uint8_t *p_src,
		uint64_t p_size,
		const char *p_context) {
	// Write in <=256 MB slices to avoid MSVC CRT fwrite issues with >2 GB writes.
	constexpr uint64_t kSliceBytes = 256u * 1024u * 1024u;
	uint64_t written = 0;
	while (written < p_size) {
		if (gs_hlod::offline_job_check() != OK) {
			return gs_hlod::offline_job_check();
		}
		const uint64_t slice = MIN(gs_hlod::active_offline_job ? uint64_t(1u << 20u) : kSliceBytes, p_size - written);
		if (gs_hlod::active_offline_job && (p_file->get_position() > gs_hlod::active_offline_job->output ||
		                                    slice > gs_hlod::active_offline_job->output - p_file->get_position())) {
			return ERR_OUT_OF_MEMORY;
		}
		p_file->store_buffer(p_src + written, slice);
#ifdef TESTS_ENABLED
		if (gs_hlod::active_offline_job && ResourceFormatSaverGaussianSplatWorld::offline_write_test_hook) {
			ResourceFormatSaverGaussianSplatWorld::offline_write_test_hook(
			        ResourceFormatSaverGaussianSplatWorld::offline_write_test_userdata);
		}
#endif
		const Error err = _ensure_file_write_ok(p_file, p_context);
		if (err != OK) {
			return err;
		}
		written += slice;
	}
	return OK;
}

static Error _write_world_save_header(const Ref<FileAccess> &p_file,
		const GaussianSplatWorld *p_world,
		const WorldSaveLayout &p_layout) {
	p_file->store_32(kWorldMagic);
	p_file->store_32(kWorldVersion);
	p_file->store_32(p_layout.flags);
	p_file->store_32(p_layout.splat_count);
	p_file->store_32(p_layout.sh_degree);
	p_file->store_32(p_layout.sh_first_order);
	p_file->store_32(p_layout.sh_high_order);
	_write_vec3(p_file, p_world->get_bounds().position);
	_write_vec3(p_file, p_world->get_bounds().size);
	p_file->store_32(p_layout.chunk_count);
	p_file->store_64(p_layout.gaussian_offset);
	p_file->store_64(p_layout.sh_offset);
	p_file->store_64(p_layout.chunk_table_offset);
	p_file->store_64(p_layout.indices_offset);
	p_file->store_64(p_layout.metadata_offset);
	p_file->store_64(p_layout.metadata_size);
	p_file->store_32(GAUSSIAN_STRUCT_LAYOUT_VERSION); // v3: gaussian_layout_version.
	p_file->store_32(0u); // v3: reserved (must be zero).
	return _ensure_file_write_ok(p_file, "save(header)");
}

static Error _write_world_gaussian_payload(const Ref<FileAccess> &p_file,
		const Ref<GaussianData> &p_gaussian_data,
		const WorldSaveLayout &p_layout) {
	if (p_layout.gaussian_bytes == 0) {
		return OK;
	}

	const uint8_t *write_src = nullptr;
	uint64_t write_total = 0;
	if (p_layout.use_compression && !p_layout.compressed_gaussians.is_empty()) {
		// Write compressed format: [8 bytes size][compressed data].
		p_file->store_64(p_layout.compressed_gaussians.size());
		write_src = p_layout.compressed_gaussians.ptr();
		write_total = p_layout.compressed_gaussians.size();
	} else {
		// Write uncompressed format: raw gaussian data.
		write_src = reinterpret_cast<const uint8_t *>(p_gaussian_data->get_gaussian_storage().ptr());
		write_total = p_layout.gaussian_bytes;
	}

	return _write_buffer_sliced(p_file, write_src, write_total, "save(gaussian_data)");
}

static Error _write_world_sh_payload(const Ref<FileAccess> &p_file,
		const Ref<GaussianData> &p_gaussian_data,
		const WorldSaveLayout &p_layout) {
	if (p_layout.sh_bytes == 0) {
		return OK;
	}

	const Vector3 *sh_ptr = p_gaussian_data->get_sh_high_order_coefficients_ptr();
	ERR_FAIL_COND_V_MSG(sh_ptr == nullptr, ERR_INVALID_DATA,
			"GaussianSplatWorld missing high-order SH coefficients while sh_high_order_count > 0.");
	// Sliced like the gaussian section (BV-02): the loader admits up to UINT32_MAX
	// coefficients (~48 GiB) of SH, far past the 2 GB a single MSVC CRT fwrite
	// handles reliably.
	return _write_buffer_sliced(p_file, reinterpret_cast<const uint8_t *>(sh_ptr), p_layout.sh_bytes, "save(sh_data)");
}

static Error _write_world_chunk_table(const Ref<FileAccess> &p_file, const Vector<StaticChunk> &p_chunks) {
	uint64_t indices_cursor = 0;
	for (int i = 0; i < p_chunks.size(); i++) {
		const StaticChunk &chunk = p_chunks[i];
		ChunkRecord record;
		record.bounds_pos = chunk.bounds.position;
		record.bounds_size = chunk.bounds.size;
		record.center = chunk.center;
		record.radius = chunk.radius;
		record.indices_offset = indices_cursor;
		record.index_count = chunk.indices.size();
		_write_chunk_record(p_file, record);
		indices_cursor += record.index_count;
	}
	return _ensure_file_write_ok(p_file, "save(chunk_table)");
}

static Error _write_world_chunk_indices(const Ref<FileAccess> &p_file, const Vector<StaticChunk> &p_chunks) {
	for (int i = 0; i < p_chunks.size(); i++) {
		const StaticChunk &chunk = p_chunks[i];
		if (chunk.indices.is_empty()) {
			continue;
		}
		p_file->store_buffer(reinterpret_cast<const uint8_t *>(chunk.indices.ptr()),
				uint64_t(chunk.indices.size()) * sizeof(uint32_t));
		const Error err = _ensure_file_write_ok(p_file, "save(chunk_indices)");
		if (err != OK) {
			return err;
		}
	}
	return OK;
}

static Error _write_world_chunks(const Ref<FileAccess> &p_file,
		const Vector<StaticChunk> &p_chunks,
		const WorldSaveLayout &p_layout) {
	if (p_layout.chunk_count == 0) {
		return OK;
	}

	const Error chunk_table_err = _write_world_chunk_table(p_file, p_chunks);
	if (chunk_table_err != OK) {
		return chunk_table_err;
	}
	return _write_world_chunk_indices(p_file, p_chunks);
}

static Error _write_world_metadata(const Ref<FileAccess> &p_file, const WorldSaveLayout &p_layout) {
	if (p_layout.metadata_size == 0) {
		return OK;
	}

	p_file->store_buffer(p_layout.metadata_bytes.ptr(), p_layout.metadata_size);
	return _ensure_file_write_ok(p_file, "save(metadata)");
}

static Error _write_world_save_sections(const Ref<FileAccess> &p_file,
		const GaussianSplatWorld *p_world,
		const Ref<GaussianData> &p_gaussian_data,
		const Vector<StaticChunk> &p_chunks,
		const WorldSaveLayout &p_layout) {
	Error err = _write_world_save_header(p_file, p_world, p_layout);
	if (err != OK) {
		return err;
	}
	err = _write_world_gaussian_payload(p_file, p_gaussian_data, p_layout);
	if (err != OK) {
		return err;
	}
	err = _write_world_sh_payload(p_file, p_gaussian_data, p_layout);
	if (err != OK) {
		return err;
	}
	err = _write_world_chunks(p_file, p_chunks, p_layout);
	if (err != OK) {
		return err;
	}
	err = _write_world_metadata(p_file, p_layout);
	if (err != OK) {
		return err;
	}
	return _ensure_file_write_ok(p_file, "save(final)");
}

// ------------------------------------------------------------------------------------------------
// HLOD worlds: legacy v2 and explicit-layout v3 (ADR adr-hlod-streaming.md §7).
//
// Layout. Legacy v2 uses the 104-byte common prefix; v3 uses its 112-byte
// explicit-layout prefix. Both zero the plain chunk fields and append the same
// 80-byte HLOD extension before these sections:
//   [gaussians: leaf payload | interior payload]  (total = splat_count + interior_splat_count;
//                                                   gzip'd as one blob when kFlagCompressed)
//   [high-order SH: same order]
//   [node table: node_count x 128 B]
//   [top-level node table: top_level_node_count x 128 B]   (stage 1: written empty, see §6.9)
//   [instance table: instance_count x 128 B]
//   [metadata JSON]
// Positions in the gaussian section are relative to each node's cell centre (§6.2). Every count
// and offset is validated before anything is allocated, and the node table is validated as a
// tree (gs_hlod_validate_tree) before the world is published: persistence is R3, fail closed.
// ------------------------------------------------------------------------------------------------

struct HlodHeaderExtension {
	double origin[3] = { 0.0, 0.0, 0.0 };
	uint32_t bake_rule_version = 0u;
	uint32_t interior_splat_count = 0u;
	uint64_t node_table_offset = 0u;
	uint32_t node_count = 0u;
	uint32_t top_level_node_count = 0u;
	uint64_t top_level_node_table_offset = 0u;
	uint64_t instance_table_offset = 0u;
	uint32_t instance_count = 0u;
	uint32_t reserved0 = 0u;
	uint64_t reserved1 = 0u;
};

static void _write_hlod_extension(const Ref<FileAccess> &p_file, const HlodHeaderExtension &p_ext) {
	for (int a = 0; a < 3; a++) {
		p_file->store_double(p_ext.origin[a]);
	}
	p_file->store_32(p_ext.bake_rule_version);
	p_file->store_32(p_ext.interior_splat_count);
	p_file->store_64(p_ext.node_table_offset);
	p_file->store_32(p_ext.node_count);
	p_file->store_32(p_ext.top_level_node_count);
	p_file->store_64(p_ext.top_level_node_table_offset);
	p_file->store_64(p_ext.instance_table_offset);
	p_file->store_32(p_ext.instance_count);
	p_file->store_32(p_ext.reserved0);
	p_file->store_64(p_ext.reserved1);
}

static HlodHeaderExtension _read_hlod_extension(const Ref<FileAccess> &p_file) {
	HlodHeaderExtension ext;
	for (int a = 0; a < 3; a++) {
		ext.origin[a] = p_file->get_double();
	}
	ext.bake_rule_version = p_file->get_32();
	ext.interior_splat_count = p_file->get_32();
	ext.node_table_offset = p_file->get_64();
	ext.node_count = p_file->get_32();
	ext.top_level_node_count = p_file->get_32();
	ext.top_level_node_table_offset = p_file->get_64();
	ext.instance_table_offset = p_file->get_64();
	ext.instance_count = p_file->get_32();
	ext.reserved0 = p_file->get_32();
	ext.reserved1 = p_file->get_64();
	return ext;
}

// 128-byte node record (§7). Field order and widths are the on-disk contract.
static void _write_hlod_node(const Ref<FileAccess> &p_file, const GaussianSplatHlodNode &p_node) {
	p_file->store_8(uint8_t(int8_t(p_node.cell.e)));
	p_file->store_8(uint8_t(p_node.child_count));
	p_file->store_16(uint16_t(p_node.height));
	p_file->store_32(p_node.flags);
	p_file->store_64(uint64_t(p_node.cell.ix));
	p_file->store_64(uint64_t(p_node.cell.iy));
	p_file->store_64(uint64_t(p_node.cell.iz));
	_write_vec3(p_file, p_node.aabb_min);
	_write_vec3(p_file, p_node.aabb_max);
	p_file->store_float(p_node.radius);
	p_file->store_float(p_node.geometric_error);
	p_file->store_float(p_node.error_chosen);
	p_file->store_float(p_node.error_rejected);
	p_file->store_32(p_node.parent);
	p_file->store_32(p_node.first_child);
	p_file->store_64(p_node.payload_first);
	p_file->store_32(p_node.payload_count);
	p_file->store_float(p_node.overlap_footprint);
	for (int i = 0; i < 4; i++) {
		p_file->store_64(0u); // reserved (32 B): per-node SH degree, quantization block
	}
}

static GaussianSplatHlodNode _read_hlod_node(const Ref<FileAccess> &p_file) {
	GaussianSplatHlodNode node;
	node.cell.e = int32_t(int8_t(p_file->get_8()));
	node.child_count = p_file->get_8();
	node.height = p_file->get_16();
	node.flags = p_file->get_32();
	node.cell.ix = int64_t(p_file->get_64());
	node.cell.iy = int64_t(p_file->get_64());
	node.cell.iz = int64_t(p_file->get_64());
	node.aabb_min = _read_vec3(p_file);
	node.aabb_max = _read_vec3(p_file);
	node.radius = p_file->get_float();
	node.geometric_error = p_file->get_float();
	node.error_chosen = p_file->get_float();
	node.error_rejected = p_file->get_float();
	node.parent = p_file->get_32();
	node.first_child = p_file->get_32();
	node.payload_first = p_file->get_64();
	node.payload_count = p_file->get_32();
	node.overlap_footprint = p_file->get_float();
	// Reserved-byte policy: the node record's 32 reserved bytes are the format's designated stage-2
	// extension area (ADR §7: per-node SH degree, quantization block), so readers ignore them and a
	// later bake can fill them without a format bump. Reserved words in the header and the
	// instance record have no designated use and must be zero.
	for (int i = 0; i < 4; i++) {
		(void)p_file->get_64();
	}
	return node;
}

// 128-byte instance record (§6.9).
static void _write_hlod_instance(const Ref<FileAccess> &p_file, const GaussianSplatHlodInstance &p_inst) {
	p_file->store_64(p_inst.instance_key);
	p_file->store_64(uint64_t(p_inst.asset_uid));
	for (int k = 0; k < 9; k++) {
		p_file->store_double(p_inst.basis[k]);
	}
	for (int k = 0; k < 3; k++) {
		p_file->store_double(p_inst.origin[k]);
	}
	p_file->store_32(p_inst.top_level_node);
	p_file->store_32(0u); // flags
	p_file->store_64(0u); // reserved
}

static GaussianSplatHlodInstance _read_hlod_instance(const Ref<FileAccess> &p_file, uint32_t &r_flags, uint64_t &r_reserved) {
	GaussianSplatHlodInstance inst;
	inst.instance_key = p_file->get_64();
	inst.asset_uid = int64_t(p_file->get_64());
	for (int k = 0; k < 9; k++) {
		inst.basis[k] = p_file->get_double();
	}
	for (int k = 0; k < 3; k++) {
		inst.origin[k] = p_file->get_double();
	}
	inst.top_level_node = p_file->get_32();
	r_flags = p_file->get_32();
	r_reserved = p_file->get_64();
	return inst;
}

// Leaf frames: for every leaf, its payload range and cell centre, in payload order.
static void _collect_leaf_frames(const GaussianSplatHlodTree &p_tree, LocalVector<StagedFileChunkPayloadSource::PositionFrame> &r_frames) {
	r_frames.clear();
	for (uint32_t i = 0; i < p_tree.nodes.size(); i++) {
		const GaussianSplatHlodNode &n = p_tree.nodes[i];
		if (n.child_count != 0u) {
			continue;
		}
		StagedFileChunkPayloadSource::PositionFrame f;
		f.first = uint32_t(n.payload_first);
		f.count = n.payload_count;
		p_tree.node_cell_center(n, f.center);
		r_frames.push_back(f);
	}
	std::sort(r_frames.ptr(), r_frames.ptr() + r_frames.size(),
			[](const StagedFileChunkPayloadSource::PositionFrame &p_a, const StagedFileChunkPayloadSource::PositionFrame &p_b) {
				return p_a.first < p_b.first;
			});
}

// Converts leaf positions between absolute (runtime) and node-relative (disk) frames.
static void _shift_leaf_positions(LocalVector<Gaussian> &r_leaf, const LocalVector<StagedFileChunkPayloadSource::PositionFrame> &p_frames, bool p_to_relative) {
	for (uint32_t f = 0; f < p_frames.size(); f++) {
		const StagedFileChunkPayloadSource::PositionFrame &frame = p_frames[f];
		const double sign = p_to_relative ? -1.0 : 1.0;
		for (uint32_t i = frame.first; i < frame.first + frame.count; i++) {
			Vector3 &p = r_leaf[i].position;
			p = Vector3(real_t(double(p.x) + sign * frame.center[0]), real_t(double(p.y) + sign * frame.center[1]),
					real_t(double(p.z) + sign * frame.center[2]));
		}
	}
}

static bool _allocation_probe(uint64_t p_bytes) {
	if (p_bytes == 0u) {
		return true;
	}
	void *probe = memalloc(p_bytes);
	if (probe == nullptr) {
		return false;
	}
	memfree(probe);
	return true;
}

static bool _validate_hlod_payload(const GaussianSplatHlodTree &p_tree, const GaussianSplatHlodNode &p_node,
		const Gaussian *p_gaussians, const Vector3 *p_sh, String &r_reason) {
	// One implementation for the v2/v3 loader and the V4 paged reader (io/gaussian_splat_world_paged.cpp).
	double center[3];
	p_tree.node_cell_center(p_node, center);
	return gs_world_paged::validate_node_payload(center, p_tree.sh_high_order_count, p_node, p_gaussians, p_sh, r_reason);
}

// The header world AABB becomes the RenderingServer custom AABB (GaussianSplatWorld3D::_update_bounds()),
// so it must enclose the validated root: the root's world-space bounds contain every child
// (gs_hlod_validate_tree) and every payload's three-sigma support (_validate_hlod_payload).
// Evaluated in double, the way the tree validator evaluates containment.
static void _hlod_root_world_extent(const GaussianSplatHlodTree &p_tree, double r_lo[3], double r_hi[3]) {
	const GaussianSplatHlodNode &root = p_tree.nodes[0];
	double center[3];
	p_tree.node_cell_center(root, center);
	for (int a = 0; a < 3; a++) {
		r_lo[a] = center[a] + double(root.aabb_min[a]);
		r_hi[a] = center[a] + double(root.aabb_max[a]);
	}
}

static bool _hlod_bounds_enclose_root(const GaussianSplatHlodTree &p_tree, const Vector3 &p_position, const Vector3 &p_size) {
	double lo[3];
	double hi[3];
	_hlod_root_world_extent(p_tree, lo, hi);
	for (int a = 0; a < 3; a++) {
		const double begin = double(p_position[a]);
		const double end = begin + double(p_size[a]);
		if (!Math::is_finite(p_position[a]) || !Math::is_finite(p_size[a]) || p_size[a] < real_t(0) || !Math::is_finite(end) ||
				begin > lo[a] || end < hi[a]) {
			return false;
		}
	}
	return true;
}

// Writer side: the world's bounds (when finite and non-empty) united with the root, rounded
// outward to real_t so _hlod_bounds_enclose_root() holds exactly for the stored values.
static bool _hlod_header_bounds(const GaussianSplatHlodTree &p_tree, const AABB &p_world_bounds, AABB &r_bounds) {
	double lo[3];
	double hi[3];
	_hlod_root_world_extent(p_tree, lo, hi);
	bool use_world = p_world_bounds.has_surface();
	for (int a = 0; a < 3 && use_world; a++) {
		const double end = double(p_world_bounds.position[a]) + double(p_world_bounds.size[a]);
		use_world = Math::is_finite(p_world_bounds.position[a]) && Math::is_finite(p_world_bounds.size[a]) &&
				p_world_bounds.size[a] >= real_t(0) && Math::is_finite(end);
	}
	for (int pass = 0; pass < 2; pass++) {
		// Pass 1 drops a world AABB whose union with the root does not fit runtime coordinates.
		const bool unite = use_world && pass == 0;
		bool ok = true;
		for (int a = 0; a < 3 && ok; a++) {
			double want_lo = lo[a];
			double want_hi = hi[a];
			if (unite) {
				want_lo = MIN(want_lo, double(p_world_bounds.position[a]));
				want_hi = MAX(want_hi, double(p_world_bounds.position[a]) + double(p_world_bounds.size[a]));
			}
			real_t begin = real_t(want_lo);
			if (double(begin) > want_lo) {
				begin = std::nextafter(begin, real_t(-INFINITY));
			}
			real_t extent = real_t(want_hi - double(begin));
			for (int step = 0; step < 4 && Math::is_finite(extent) && double(begin) + double(extent) < want_hi; step++) {
				extent = std::nextafter(extent, real_t(INFINITY));
			}
			r_bounds.position[a] = begin;
			r_bounds.size[a] = extent;
			ok = Math::is_finite(begin) && Math::is_finite(extent);
		}
		if (ok && _hlod_bounds_enclose_root(p_tree, r_bounds.position, r_bounds.size)) {
			return true;
		}
		if (!unite) {
			break;
		}
	}
	return false;
}

// The one v2 metadata acceptance rule, shared by the loader and the saver so the saver never
// publishes metadata the loader refuses (JSON::stringify writes non-finite floats as nan/inf).
static bool _decode_v2_metadata_json(const PackedByteArray &p_bytes, Dictionary &r_metadata) {
	String text;
	JSON json;
	if (p_bytes.is_empty() || memchr(p_bytes.ptr(), 0, p_bytes.size()) != nullptr ||
			text.append_utf8(reinterpret_cast<const char *>(p_bytes.ptr()), p_bytes.size()) != OK ||
			json.parse(text) != OK || json.get_data().get_type() != Variant::DICTIONARY) {
		return false;
	}
	r_metadata = json.get_data();
	return true;
}

static Ref<Resource> _load_gsplatworld_hlod(const Ref<FileAccess> &p_file, const String &p_path, uint64_t p_file_len,
		uint32_t p_flags, uint32_t p_splat_count, uint32_t p_sh_degree, uint32_t p_sh_first_order, uint32_t p_sh_high_order,
		const Vector3 &p_bounds_pos, const Vector3 &p_bounds_size, uint32_t p_chunk_count, uint64_t p_gaussian_offset,
		uint64_t p_sh_offset, uint64_t p_chunk_table_offset, uint64_t p_indices_offset, uint64_t p_metadata_offset,
		uint64_t p_metadata_size, const gs_world_format::HeaderLayout &p_header, uint32_t p_recorded_layout, Error *r_error, float *r_progress, bool p_force_resident) {
	auto refuse = [&](const String &p_why, Error p_err = ERR_FILE_CORRUPT) {
		if (r_error) {
			*r_error = p_err;
		}
		ERR_PRINT(vformat("[GaussianSplatWorld] Refusing to load %s: %s", p_path, p_why));
		return Ref<Resource>();
	};

	if ((p_flags & kFlagHasChunks) != 0u || p_chunk_count != 0u || p_chunk_table_offset != 0u || p_indices_offset != 0u) {
		return refuse("an HLOD file declares plain chunk index lists");
	}
	p_file->seek(p_header.prefix_bytes);
	const HlodHeaderExtension ext = _read_hlod_extension(p_file);
	for (int a = 0; a < 3; a++) {
		if (!Math::is_finite(ext.origin[a])) {
			return refuse("non-finite lattice origin");
		}
	}
	if (ext.bake_rule_version == 0u || ext.reserved0 != 0u || ext.reserved1 != 0u) {
		return refuse("invalid bake rule version or non-zero reserved header fields");
	}
	const uint64_t total = uint64_t(p_splat_count) + uint64_t(ext.interior_splat_count);
	if (total > uint64_t(UINT32_MAX)) {
		return refuse("payload exceeds the 32-bit splat index space");
	}
	if (ext.node_count == 0u || uint64_t(ext.node_count) > total) {
		return refuse(vformat("node count %d for %s splats", ext.node_count, String::num_uint64(total)));
	}
	if (p_gaussian_offset < p_header.header_bytes || p_gaussian_offset >= p_file_len) {
		return refuse("gaussian section offset out of range");
	}
	const uint64_t gaussian_bytes = total * sizeof(Gaussian);
	uint64_t gaussian_stored_bytes = gaussian_bytes;
	const bool compressed = (p_flags & kFlagCompressed) != 0u;
	if (compressed) {
		if (!fits_within(p_gaussian_offset, sizeof(uint64_t), p_file_len)) {
			return refuse("compressed gaussian header out of range");
		}
		p_file->seek(p_gaussian_offset);
		const uint64_t compressed_size = p_file->get_64();
		if (compressed_size == 0u || !fits_within(p_gaussian_offset + sizeof(uint64_t), compressed_size, p_file_len)) {
			return refuse("compressed gaussian blob out of range");
		}
		if (gaussian_bytes > kMaxCompressedGaussianBytes) {
			return refuse("compressed payload larger than the gzip decompression limit");
		}
		gaussian_stored_bytes = sizeof(uint64_t) + compressed_size;
	} else if (!fits_within(p_gaussian_offset, gaussian_bytes, p_file_len)) {
		return refuse("gaussian section out of range");
	}
	if (p_sh_first_order > kMaxShFirstOrder || p_sh_degree > kMaxShDegree) {
		return refuse("SH header out of range");
	}
	if (p_sh_high_order > 0u && (p_flags & kFlagHasHighSh) == 0u) {
		return refuse("high-order SH count without the high-SH flag");
	}
	uint64_t sh_count = 0u;
	uint64_t sh_bytes = 0u;
	if (p_sh_high_order > 0u) {
		if (!checked_mul_u64(total, uint64_t(p_sh_high_order), sh_count) || sh_count > uint64_t(UINT32_MAX) ||
				!checked_mul_u64(sh_count, uint64_t(sizeof(Vector3)), sh_bytes) || !fits_within(p_sh_offset, sh_bytes, p_file_len)) {
			return refuse("SH section out of range");
		}
	}
	auto table_fits = [&](uint64_t p_offset, uint32_t p_count, uint64_t p_record) {
		if (p_count == 0u) {
			return p_offset == 0u;
		}
		return p_offset >= p_header.header_bytes && fits_within(p_offset, uint64_t(p_count) * p_record, p_file_len);
	};
	if (!table_fits(ext.node_table_offset, ext.node_count, gs_hlod::kNodeRecordBytes)) {
		return refuse("node table out of range");
	}
	if (!table_fits(ext.top_level_node_table_offset, ext.top_level_node_count, gs_hlod::kNodeRecordBytes) ||
			!table_fits(ext.instance_table_offset, ext.instance_count, gs_hlod::kInstanceRecordBytes)) {
		return refuse("top-level node or instance table out of range");
	}
	if ((p_flags & kFlagHasMetadata) != 0u && p_metadata_size > 0u && !fits_within(p_metadata_offset, p_metadata_size, p_file_len)) {
		return refuse("metadata out of range");
	}
	// File-length bounds alone would accept the header or another section as payload.
	// All present extents above fit the file, so their end additions are overflow-safe.
	struct Section {
		const char *name;
		uint64_t offset;
		uint64_t bytes;
	};
	const Section sections[] = {
		{ "Gaussian", p_gaussian_offset, gaussian_stored_bytes },
		{ "SH", p_sh_offset, sh_bytes },
		{ "nodes", ext.node_table_offset, uint64_t(ext.node_count) * gs_hlod::kNodeRecordBytes },
		{ "top-level nodes", ext.top_level_node_table_offset, uint64_t(ext.top_level_node_count) * gs_hlod::kNodeRecordBytes },
		{ "instances", ext.instance_table_offset, uint64_t(ext.instance_count) * gs_hlod::kInstanceRecordBytes },
		{ "metadata", p_metadata_offset, (p_flags & kFlagHasMetadata) != 0u ? p_metadata_size : 0u },
	};
	for (size_t i = 0; i < std::size(sections); i++) {
		const Section &first = sections[i];
		if (first.bytes == 0u) {
			continue;
		}
		if (first.offset < p_header.header_bytes) {
			return refuse(vformat("%s section overlaps the header", first.name));
		}
		for (size_t j = i + 1; j < std::size(sections); j++) {
			const Section &second = sections[j];
			if (second.bytes > 0u && first.offset < second.offset + second.bytes && second.offset < first.offset + first.bytes) {
				return refuse(vformat("%s and %s sections overlap", first.name, second.name));
			}
		}
	}

	// Tables (their sizes are bounded by the file length above).
	GaussianSplatHlodTree tree;
	for (int a = 0; a < 3; a++) {
		tree.origin[a] = ext.origin[a];
	}
	tree.bake_rule_version = ext.bake_rule_version;
	tree.leaf_splat_count = p_splat_count;
	tree.interior_splat_count = ext.interior_splat_count;
	tree.sh_high_order_count = p_sh_high_order;
	if (!_allocation_probe((uint64_t(ext.node_count) + uint64_t(ext.top_level_node_count)) * sizeof(GaussianSplatHlodNode) +
				uint64_t(ext.instance_count) * sizeof(GaussianSplatHlodInstance))) {
		return refuse("cannot allocate the node tables", ERR_OUT_OF_MEMORY);
	}
	tree.nodes.resize(ext.node_count);
	p_file->seek(ext.node_table_offset);
	for (uint32_t i = 0; i < ext.node_count; i++) {
		tree.nodes[i] = _read_hlod_node(p_file);
		if (gaussian_resolve_persisted_layout_version(p_recorded_layout) == 1u && tree.nodes[i].is_semantic_valid()) {
			return refuse("semantic_node_flag_in_legacy_layout");
		}
	}
	tree.top_level_nodes.resize(ext.top_level_node_count);
	if (ext.top_level_node_count > 0u) {
		p_file->seek(ext.top_level_node_table_offset);
		for (uint32_t i = 0; i < ext.top_level_node_count; i++) {
			tree.top_level_nodes[i] = _read_hlod_node(p_file);
		}
	}
	tree.instances.resize(ext.instance_count);
	if (ext.instance_count > 0u) {
		p_file->seek(ext.instance_table_offset);
		for (uint32_t i = 0; i < ext.instance_count; i++) {
			uint32_t inst_flags = 0u;
			uint64_t inst_reserved = 0u;
			tree.instances[i] = _read_hlod_instance(p_file, inst_flags, inst_reserved);
			if (inst_flags != 0u || inst_reserved != 0u) {
				return refuse(vformat("instance %d has non-zero reserved fields", i));
			}
		}
	}
	if (p_file->get_error() != OK) {
		return refuse("read error in the node tables");
	}
	String reason;
	Error validation_error = OK;
	if (!gs_hlod_validate_tree(tree, &reason, &validation_error)) {
		return refuse(reason, validation_error == ERR_OUT_OF_MEMORY ? ERR_OUT_OF_MEMORY : ERR_FILE_CORRUPT);
	}
	// A finite but too-small or disjoint header AABB would let engine frustum culling hide valid splats.
	if (!_hlod_bounds_enclose_root(tree, p_bounds_pos, p_bounds_size)) {
		return refuse("header world bounds are invalid or do not enclose the HLOD root");
	}
	Dictionary file_metadata;
	if ((p_flags & kFlagHasMetadata) != 0u) {
		// append_utf8 needs an additional int-sized character slot for the terminator.
		if (p_metadata_size == 0u || p_metadata_size >= INT32_MAX) {
			return refuse("metadata cannot be decoded as a JSON dictionary");
		}
		PackedByteArray metadata_bytes;
		if (metadata_bytes.resize(p_metadata_size) != OK) {
			return refuse("cannot allocate metadata", ERR_OUT_OF_MEMORY);
		}
		p_file->seek(p_metadata_offset);
		if (!_read_exact(p_file, metadata_bytes.ptrw(), p_metadata_size) || p_file->get_error() != OK) {
			return refuse("short read or read error in metadata");
		}
		if (!_decode_v2_metadata_json(metadata_bytes, file_metadata)) {
			return refuse("metadata is not a valid UTF-8 JSON dictionary");
		}
	}
	if (r_progress) {
		*r_progress = 0.25f;
	}

	LocalVector<StagedFileChunkPayloadSource::PositionFrame> frames;
	_collect_leaf_frames(tree, frames);

	const bool materialize = compressed || (p_flags & kFlagResidentPayload) != 0u || p_force_resident;
	Ref<GaussianData> gaussian_data;
	if (materialize) {
		if (!_allocation_probe(gaussian_bytes + sh_bytes)) {
			return refuse("cannot allocate the resident payload", ERR_OUT_OF_MEMORY);
		}
		LocalVector<Gaussian> all;
		all.resize(uint32_t(total));
		p_file->seek(p_gaussian_offset);
		if (compressed) {
			const uint64_t compressed_size = p_file->get_64();
			PackedByteArray blob;
			if (blob.resize(compressed_size) != OK || !_read_exact(p_file, blob.ptrw(), compressed_size) ||
					!_decompress_data(blob.ptr(), compressed_size, reinterpret_cast<uint8_t *>(all.ptr()), gaussian_bytes)) {
				return refuse("compressed gaussian payload does not decompress to the declared size");
			}
		} else if (!_read_exact(p_file, all.ptr(), gaussian_bytes)) {
			return refuse("short read in the gaussian section");
		}
		if (!gaussian_prepare_persisted_payload(all.ptr(), uint32_t(total), p_recorded_layout, &reason)) { return refuse(reason); }
		LocalVector<Vector3> all_sh;
		if (sh_count > 0u) {
			all_sh.resize(uint32_t(sh_count));
			p_file->seek(p_sh_offset);
			if (!_read_exact(p_file, all_sh.ptr(), sh_bytes)) {
				return refuse("short read in the SH section");
			}
		}
		for (const GaussianSplatHlodNode &node : tree.nodes) {
			if (!_validate_hlod_payload(tree, node, all.ptr() + node.payload_first,
						sh_count > 0u ? all_sh.ptr() + node.payload_first * p_sh_high_order : nullptr, reason)) {
				return refuse(reason);
			}
		}
		LocalVector<Gaussian> leaf;
		leaf.resize(p_splat_count);
		memcpy(leaf.ptr(), all.ptr(), sizeof(Gaussian) * p_splat_count);
		_shift_leaf_positions(leaf, frames, false);
		tree.interior_gaussians.resize(ext.interior_splat_count);
		memcpy(tree.interior_gaussians.ptr(), all.ptr() + p_splat_count, sizeof(Gaussian) * ext.interior_splat_count);
		LocalVector<Vector3> leaf_sh;
		if (sh_count > 0u) {
			const uint64_t leaf_sh_count = uint64_t(p_splat_count) * p_sh_high_order;
			leaf_sh.resize(uint32_t(leaf_sh_count));
			memcpy(leaf_sh.ptr(), all_sh.ptr(), sizeof(Vector3) * leaf_sh_count);
			tree.interior_sh_high_order.resize(uint32_t(sh_count - leaf_sh_count));
			memcpy(tree.interior_sh_high_order.ptr(), all_sh.ptr() + leaf_sh_count, sizeof(Vector3) * (sh_count - leaf_sh_count));
		}
		tree.interior_resident = true;
		gaussian_data.instantiate();
		// The world file format has no antialias flag; its payloads load as classic.
		gaussian_data->set_gaussian_payload(leaf, leaf_sh, p_sh_first_order, p_sh_high_order, (p_flags & kFlagIs2D) != 0u, false);
	} else {
		// Verify every referenced leaf/interior payload before publication, with bounded
		// scratch: at most one node (16,384 splats), never a resident copy of the world.
		uint32_t scratch_count = 0u;
		for (const GaussianSplatHlodNode &node : tree.nodes) {
			scratch_count = MAX(scratch_count, node.payload_count);
		}
		const uint64_t scratch_sh_count = uint64_t(scratch_count) * p_sh_high_order;
		if (!_allocation_probe(uint64_t(scratch_count) * sizeof(Gaussian) + scratch_sh_count * sizeof(Vector3))) {
			return refuse("cannot allocate payload validation scratch", ERR_OUT_OF_MEMORY);
		}
		LocalVector<Gaussian> scratch;
		LocalVector<Vector3> scratch_sh;
		scratch.resize(scratch_count);
		scratch_sh.resize(uint32_t(scratch_sh_count));
		for (const GaussianSplatHlodNode &node : tree.nodes) {
			p_file->seek(p_gaussian_offset + node.payload_first * sizeof(Gaussian));
			if (!_read_exact(p_file, scratch.ptr(), uint64_t(node.payload_count) * sizeof(Gaussian))) {
				return refuse("short read in HLOD node payload");
			}
			if (!gaussian_prepare_persisted_payload(scratch.ptr(), node.payload_count, p_recorded_layout, &reason)) { return refuse(reason); }
			if (sh_count > 0u) {
				p_file->seek(p_sh_offset + node.payload_first * p_sh_high_order * sizeof(Vector3));
				if (!_read_exact(p_file, scratch_sh.ptr(), uint64_t(node.payload_count) * p_sh_high_order * sizeof(Vector3))) {
					return refuse("short read in HLOD node SH payload");
				}
			}
			if (p_file->get_error() != OK || !_validate_hlod_payload(tree, node, scratch.ptr(), scratch_sh.ptr(), reason)) {
				return refuse(reason.is_empty() ? "read error in HLOD node payload" : reason);
			}
		}
		tree.interior_resident = false;
		tree.interior_file_path = p_path;
		tree.interior_gaussian_layout_version = p_recorded_layout;
		tree.interior_gaussian_offset = p_gaussian_offset + uint64_t(p_splat_count) * sizeof(Gaussian);
		tree.interior_sh_offset = sh_count > 0u ? p_sh_offset + uint64_t(p_splat_count) * p_sh_high_order * sizeof(Vector3) : 0u;
	}

	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_payload_metadata(p_splat_count, p_sh_degree, p_sh_first_order, p_sh_high_order, (p_flags & kFlagIs2D) != 0u);
	if (gaussian_data.is_valid()) {
		world->set_gaussian_data(gaussian_data);
	}
	world->set_bounds(AABB(p_bounds_pos, p_bounds_size));
	world->set_metadata(file_metadata);
	Vector<StaticChunk> leaf_chunks;
	if (!GaussianSplatWorld::build_hlod_leaf_chunks(tree, leaf_chunks)) {
		return refuse("cannot allocate the leaf chunks", ERR_OUT_OF_MEMORY);
	}
	world->set_static_chunks(leaf_chunks);
	if (!materialize) {
		Ref<StagedFileChunkPayloadSource> file_source;
		file_source.instantiate();
		file_source->configure(p_path, p_gaussian_offset, sh_count > 0u ? p_sh_offset : 0u, p_splat_count, p_sh_degree,
				p_sh_first_order, p_sh_high_order, AABB(p_bounds_pos, p_bounds_size), p_recorded_layout);
		if (!file_source->set_position_frames(frames)) {
			return refuse("leaf position frames do not tile the payload");
		}
		world->set_chunk_payload_source(file_source);
	}
	world->set_hlod_tree(std::move(tree));
	if (!world->has_hlod_tree()) {
		return refuse("HLOD bounds cannot be published in runtime coordinates");
	}

	if (r_error) {
		*r_error = OK;
	}
	if (r_progress) {
		*r_progress = 1.0f;
	}
	return world;
}

static Error _save_gsplatworld_hlod(const GaussianSplatWorld *p_world, const Ref<GaussianData> &p_gaussian_data,
                                    const String &p_path, ResourceFormatSaverGaussianSplatWorld::PayloadSaveMode p_mode,
                                    uint64_t p_max_bytes = 0)
{
	const GaussianSplatHlodTree &tree = p_world->get_hlod_tree();
	if (p_max_bytes) {
		ERR_FAIL_COND_V (!gs_hlod::active_offline_job || !p_world->get_metadata().is_empty() ||
		                         !tree.top_level_nodes.is_empty() || !tree.instances.is_empty() ||
		                         !tree.interior_resident ||
		                         p_mode != ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED,
		                 ERR_INVALID_PARAMETER)
			;
		const uint64_t total = uint64_t(tree.leaf_splat_count) + tree.interior_splat_count;
		ERR_FAIL_COND_V (total > gs_hlod::active_offline_job->prepared ||
		                         tree.nodes.size() > gs_hlod::active_offline_job->nodes ||
		                         tree.sh_high_order_count > 21u,
		                 ERR_OUT_OF_MEMORY)
			;
		uint64_t remaining = p_max_bytes;
		ERR_FAIL_COND_V (
		        !gs_hlod::quality_charge_product(remaining, kHlodHeaderSizeBytes, 1u) ||
		                !gs_hlod::quality_charge_product(remaining, total,
		                                                 sizeof(Gaussian) + uint64_t(tree.sh_high_order_count) *
		                                                                            sizeof(Vector3)) ||
		                !gs_hlod::quality_charge_product(remaining, tree.nodes.size(), gs_hlod::kNodeRecordBytes),
		        ERR_OUT_OF_MEMORY)
			;
		ERR_FAIL_COND_V (gs_hlod::offline_job_check() != OK, gs_hlod::offline_job_check())
			;
	}
	ERR_FAIL_COND_V_MSG(!p_world->is_hlod_payload_current(), ERR_INVALID_DATA,
			vformat("Refusing to save %s: the gaussian payload was edited after its HLOD tree was baked, so the tree's merged "
					"nodes are stale. Call bake_hlod() again, or set_gaussian_data() to drop the tree.",
					p_path));
	String reason;
	Error validation_error = OK;
	ERR_FAIL_COND_V_MSG(!gs_hlod_validate_tree(tree, &reason, &validation_error), validation_error,
			vformat("Refusing to save %s: invalid HLOD tree: %s", p_path, reason));
	const uint32_t leaf_count = tree.leaf_splat_count;

	LocalVector<Gaussian> leaf;
	LocalVector<Vector3> leaf_sh;
	uint32_t sh_first = 0u, sh_high = 0u;
	GaussianData::ChunkSnapshotMetadata snapshot_metadata;
#ifdef TESTS_ENABLED
	if (ResourceFormatSaverGaussianSplatWorld::hlod_snapshot_test_hook) {
		ResourceFormatSaverGaussianSplatWorld::hlod_snapshot_test_hook(ResourceFormatSaverGaussianSplatWorld::hlod_snapshot_test_userdata, p_gaussian_data, false);
	}
#endif
	ERR_FAIL_COND_V(!p_gaussian_data->capture_chunk_snapshot(0, leaf_count, leaf, leaf_sh, sh_first, sh_high, &snapshot_metadata), ERR_CANT_ACQUIRE_RESOURCE);
#ifdef TESTS_ENABLED
	if (ResourceFormatSaverGaussianSplatWorld::hlod_snapshot_test_hook) {
		ResourceFormatSaverGaussianSplatWorld::hlod_snapshot_test_hook(ResourceFormatSaverGaussianSplatWorld::hlod_snapshot_test_userdata, p_gaussian_data, true);
	}
#endif
	ERR_FAIL_COND_V_MSG(p_world->get_gaussian_data().is_valid() &&
			(!tree.leaf_payload_revision_valid || snapshot_metadata.content_revision != tree.leaf_payload_revision), ERR_INVALID_DATA,
			vformat("Refusing to save %s: the gaussian payload was edited before its HLOD snapshot was captured. Call bake_hlod() again.", p_path));
	ERR_FAIL_COND_V_MSG(sh_high != tree.sh_high_order_count, ERR_INVALID_DATA,
			"Refusing to save: captured SH layout does not match the HLOD tree.");
	LocalVector<Gaussian> interior;
	LocalVector<Vector3> interior_sh;
	const Error interior_err = tree.read_interior_payload(interior, interior_sh);
	ERR_FAIL_COND_V_MSG(interior_err != OK, interior_err, vformat("Cannot read the HLOD interior payload to save %s.", p_path));

	// Staleness check: every leaf centre must lie in its leaf's bounds (they were built from it).
	// Tolerance: a centre that went through a node-relative round trip may move by an ulp.
	for (uint32_t li = 0; li < tree.nodes.size(); li++) {
		const GaussianSplatHlodNode &n = tree.nodes[li];
		if (n.child_count != 0u) {
			continue;
		}
		double center[3];
		tree.node_cell_center(n, center);
		for (uint32_t i = uint32_t(n.payload_first); i < uint32_t(n.payload_first) + n.payload_count; i++) {
			const double p[3] = { leaf[i].position.x, leaf[i].position.y, leaf[i].position.z };
			for (int a = 0; a < 3; a++) {
				const double tol = MAX(1.0, Math::abs(p[a])) * 4.0 * double(FLT_EPSILON);
				if (p[a] < center[a] + double(n.aabb_min[a]) - tol || p[a] > center[a] + double(n.aabb_max[a]) + tol) {
					ERR_FAIL_V_MSG(ERR_INVALID_DATA, vformat("Refusing to save %s: the gaussian payload no longer matches its HLOD tree (splat %d).", p_path, i));
				}
			}
		}
	}
	LocalVector<StagedFileChunkPayloadSource::PositionFrame> frames;
	_collect_leaf_frames(tree, frames);
	_shift_leaf_positions(leaf, frames, true);

	const uint64_t total = uint64_t(leaf_count) + interior.size();
	const uint32_t sh_count_per = tree.sh_high_order_count;
	const uint64_t gaussian_bytes = total * sizeof(Gaussian);
	const uint64_t sh_bytes = total * sh_count_per * sizeof(Vector3);

	uint32_t flags = kFlagHasHlod;
	if (snapshot_metadata.is_2d_mode) {
		flags |= kFlagIs2D;
	}
	if (!p_world->get_metadata().is_empty()) {
		flags |= kFlagHasMetadata;
	}
	if (sh_count_per > 0u) {
		flags |= kFlagHasHighSh;
	}
	const bool resident = p_mode == ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_RESIDENT_COMPRESSED ||
			p_mode == ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_RESIDENT_UNCOMPRESSED;
	if (resident) {
		flags |= kFlagResidentPayload;
	}
	PackedByteArray compressed_blob;
	if (p_mode == ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_RESIDENT_COMPRESSED) {
		LocalVector<Gaussian> all;
		all.resize(uint32_t(total));
		memcpy(all.ptr(), leaf.ptr(), sizeof(Gaussian) * leaf_count);
		memcpy(all.ptr() + leaf_count, interior.ptr(), sizeof(Gaussian) * interior.size());
		compressed_blob = _compress_data(reinterpret_cast<const uint8_t *>(all.ptr()), gaussian_bytes);
		ERR_FAIL_COND_V_MSG(compressed_blob.is_empty(), ERR_CANT_CREATE, "HLOD world: gaussian payload compression failed.");
		flags |= kFlagCompressed;
	}
	const PackedByteArray metadata_bytes = _build_world_metadata_bytes(p_world, flags);
	if ((flags & kFlagHasMetadata) != 0u) {
		// Same acceptance as the v2 loader, so a saved file always reloads.
		Dictionary reparsed;
		ERR_FAIL_COND_V_MSG(uint64_t(metadata_bytes.size()) >= uint64_t(INT32_MAX) || !_decode_v2_metadata_json(metadata_bytes, reparsed),
				ERR_INVALID_DATA,
				vformat("Refusing to save %s: the world metadata does not serialize to JSON the loader can read back "
						"(non-finite floats such as NaN or INF have no JSON form).",
						p_path));
	}

	HlodHeaderExtension ext;
	for (int a = 0; a < 3; a++) {
		ext.origin[a] = tree.origin[a];
	}
	ext.bake_rule_version = tree.bake_rule_version;
	ext.interior_splat_count = interior.size();
	ext.node_count = tree.nodes.size();
	ext.top_level_node_count = tree.top_level_nodes.size();
	ext.instance_count = tree.instances.size();
	const uint64_t gaussian_offset = kHlodHeaderSizeBytes;
	const uint64_t gaussian_stored = compressed_blob.is_empty() ? gaussian_bytes : 8u + uint64_t(compressed_blob.size());
	const uint64_t sh_offset = gaussian_offset + gaussian_stored;
	ext.node_table_offset = sh_offset + sh_bytes;
	uint64_t cursor = ext.node_table_offset + uint64_t(ext.node_count) * gs_hlod::kNodeRecordBytes;
	if (ext.top_level_node_count > 0u) {
		ext.top_level_node_table_offset = cursor;
		cursor += uint64_t(ext.top_level_node_count) * gs_hlod::kNodeRecordBytes;
	}
	if (ext.instance_count > 0u) {
		ext.instance_table_offset = cursor;
		cursor += uint64_t(ext.instance_count) * gs_hlod::kInstanceRecordBytes;
	}
	const uint64_t metadata_offset = metadata_bytes.is_empty() ? 0u : cursor;
	AABB header_bounds;
	ERR_FAIL_COND_V_MSG(!_hlod_header_bounds(tree, p_world->get_bounds(), header_bounds), ERR_INVALID_DATA,
			vformat("Refusing to save %s: the HLOD root bounds do not fit runtime coordinates.", p_path));

	return gs_atomic_file_write(p_path, [&](const Ref<FileAccess> &file) -> Error {
		file->store_32(kWorldMagic);
		file->store_32(kWorldVersion);
		file->store_32(flags);
		file->store_32(leaf_count);
		file->store_32(snapshot_metadata.sh_degree);
		file->store_32(sh_first);
		file->store_32(sh_count_per);
		_write_vec3(file, header_bounds.position);
		_write_vec3(file, header_bounds.size);
		file->store_32(0u); // chunk_count: HLOD writes no chunk index lists
		file->store_64(gaussian_offset);
		file->store_64(sh_offset);
		file->store_64(0u); // chunk_table_offset
		file->store_64(0u); // indices_offset
		file->store_64(metadata_offset);
		file->store_64(metadata_bytes.size());
		file->store_32(GAUSSIAN_STRUCT_LAYOUT_VERSION);
		file->store_32(0u); // v3 reserved.
		_write_hlod_extension(file, ext);
		Error err = _ensure_file_write_ok(file, "save(v3 header)");
		if (err != OK) {
			return err;
		}
		if (!compressed_blob.is_empty()) {
			file->store_64(compressed_blob.size());
			err = _write_buffer_sliced(file, compressed_blob.ptr(), compressed_blob.size(), "save(v3 gaussians)");
		} else {
			err = _write_buffer_sliced(file, reinterpret_cast<const uint8_t *>(leaf.ptr()), uint64_t(leaf_count) * sizeof(Gaussian), "save(v3 leaves)");
			if (err == OK && !interior.is_empty()) {
				err = _write_buffer_sliced(file, reinterpret_cast<const uint8_t *>(interior.ptr()), uint64_t(interior.size()) * sizeof(Gaussian), "save(v3 interior)");
			}
		}
		if (err != OK) {
			return err;
		}
		if (sh_bytes > 0u) {
			err = _write_buffer_sliced(file, reinterpret_cast<const uint8_t *>(leaf_sh.ptr()), uint64_t(leaf_sh.size()) * sizeof(Vector3), "save(v3 leaf SH)");
			if (err == OK && !interior_sh.is_empty()) {
				err = _write_buffer_sliced(file, reinterpret_cast<const uint8_t *>(interior_sh.ptr()), uint64_t(interior_sh.size()) * sizeof(Vector3), "save(v3 interior SH)");
			}
			if (err != OK) {
				return err;
			}
		}
		for (uint32_t i = 0; i < tree.nodes.size(); i++) {
			if (p_max_bytes && (i & 63u) == 0u && gs_hlod::offline_job_check() != OK) {
				return gs_hlod::offline_job_check();
			}
			_write_hlod_node(file, tree.nodes[i]);
		}
		for (uint32_t i = 0; i < tree.top_level_nodes.size(); i++) {
			_write_hlod_node(file, tree.top_level_nodes[i]);
		}
		for (uint32_t i = 0; i < tree.instances.size(); i++) {
			_write_hlod_instance(file, tree.instances[i]);
		}
		err = _ensure_file_write_ok(file, "save(v3 tables)");
		if (err != OK) {
			return err;
		}
		if (!metadata_bytes.is_empty()) {
			file->store_buffer(metadata_bytes.ptr(), metadata_bytes.size());
		}
		if (p_max_bytes && (file->get_position() > p_max_bytes || gs_hlod::offline_job_check() != OK)) {
			return file->get_position() > p_max_bytes ? ERR_OUT_OF_MEMORY : gs_hlod::offline_job_check();
		}
		return _ensure_file_write_ok(file, "save(v3 final)");
	});
}

} // namespace

// GaussianSplatWorld::bake_hlod() publishes the same bounds the v2 saver writes into the header.
bool gs_hlod_bounds_enclosing_root(const GaussianSplatHlodTree &p_tree, const AABB &p_world_bounds, AABB &r_bounds) {
	return _hlod_header_bounds(p_tree, p_world_bounds, r_bounds);
}

// V4 paged package (ADR 14.4, package E1): opens and fully validates the header, every index page and the topology,
// reads NO node payload and installs a world whose payload stays in the file. Fails closed with a distinct reason.
static Ref<Resource> _load_gsplatworld_paged(const String &p_path, Error *r_error, float *r_progress, bool p_force_resident) {
	auto refuse = [&](const String &p_why, Error p_err) {
		if (r_error) {
			*r_error = p_err;
		}
		ERR_PRINT(vformat("[GaussianSplatWorld] Refusing to load V4 paged package %s: %s", p_path, p_why));
		return Ref<Resource>();
	};
	Ref<GaussianSplatHlodPagedSource> source;
	source.instantiate();
	GaussianSplatHlodTree tree;
	Dictionary file_metadata;
	String reason;
	const Error open_error = source->open(p_path, tree, file_metadata, reason);
	if (open_error != OK) {
		return refuse(reason, open_error);
	}
	// Validation comes first, so a damaged or foreign file reports its own error even to a resident load.
	if (p_force_resident) {
		return refuse("a paged package has no resident form (its payload is read on demand)", ERR_UNAVAILABLE);
	}
	if (r_progress) {
		*r_progress = 0.5f;
	}
	const GaussianSplatHlodPagedSource::Info &info = source->get_info();
	// A finite but too-small or disjoint header AABB would let engine frustum culling hide valid splats.
	if (!_hlod_bounds_enclose_root(tree, info.bounds.position, info.bounds.size)) {
		return refuse("header world bounds are invalid or do not enclose the HLOD root", ERR_FILE_CORRUPT);
	}
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_bounds(info.bounds);
	world->set_metadata(file_metadata);
	if (world->set_hlod_paged_package(std::move(tree), source) != OK || !world->has_hlod_paged_source()) {
		return refuse("HLOD bounds cannot be published in runtime coordinates", ERR_FILE_CORRUPT);
	}
	if (r_error) {
		*r_error = OK;
	}
	if (r_progress) {
		*r_progress = 1.0f;
	}
	return world;
}

// Plain v3 + bit 7, paged GSQ chunks (BV-C5a; docs/architecture/adr-beyond-vram-worlds.md D-12
// "Containers", §4.1; layout in gaussian_splat_world_format.h). Validates the whole directory.
// Resident (load_resident): then reads, verifies and decodes every page into a resident payload.
// Each page must match its table entry (size, count, extent, stored SHA-256) and its decoded
// splats the recorded decoded digest; any mismatch refuses the world with a gsq_* reason.
// Nothing is skipped or repaired.
// Staged (every other load, BV-C5b): no page is read here. The validated directory goes to a
// GsqPagedChunkPayloadSource, which makes the same per-page checks when a pack worker captures a
// chunk and fails that capture visibly with the gsq_* reason, except the decoded digest, which
// the staged load turns off (BV-K9c; the stored-page checks still run on every page).
static Ref<Resource> _load_gsplatworld_gsq_chunks(const Ref<FileAccess> &p_file, const String &p_path, uint64_t p_file_len,
		uint32_t p_flags, uint32_t p_splat_count, uint32_t p_sh_degree, uint32_t p_sh_first_order, uint32_t p_sh_high_order,
		const Vector3 &p_bounds_pos, const Vector3 &p_bounds_size, uint32_t p_chunk_count, uint64_t p_gaussian_offset,
		uint64_t p_sh_offset, uint64_t p_chunk_table_offset, uint64_t p_indices_offset, uint64_t p_metadata_offset,
		uint64_t p_metadata_size, const gs_world_format::HeaderLayout &p_header, uint32_t p_recorded_layout, Error *r_error, float *r_progress,
		bool p_force_resident, bool p_skip_static_chunk_indices) {
	auto refuse = [&](Error p_err, const String &p_why) {
		if (r_error) {
			*r_error = p_err;
		}
		ERR_PRINT(vformat("[GaussianSplatWorld] Refusing to load paged-GSQ world %s: %s", p_path, p_why));
		return Ref<Resource>();
	};
	// Paged extension (the W16 codec block and the page directory).
	p_file->seek(gs_world_format::kPrefixBytes);
	const uint32_t codec_id = p_file->get_32();
	if (!gs_gsq::supported_codec(codec_id)) {
		// A codec this build does not know: refused like an unknown flag, never guessed.
		return refuse(ERR_FILE_UNRECOGNIZED, vformat("gsq_unknown_codec: codec id %d", codec_id));
	}
	if (codec_id == gs_gsq::kCodecId && p_recorded_layout == 1u) {
        return refuse(ERR_FILE_CORRUPT, "gsq_layout_codec_mismatch");
    }
	gs_gsq::EncodeParams params;
	params.codec_id = codec_id;
	for (int i = 0; i < 3; i++) {
		params.sh_bits[i] = p_file->get_8();
	}
	params.opacity_bits = p_file->get_8();
	params.pos_step_m = p_file->get_float();
	params.zstd_level = int32_t(p_file->get_32());
	const uint32_t page_count = p_file->get_32();
	const uint32_t page_alignment = p_file->get_32();
	const uint64_t page_table_offset = p_file->get_64();
	uint64_t ext_reserved = 0;
	for (int i = 0; i < 4; i++) {
		ext_reserved |= p_file->get_64();
	}
	String reason;
	if (gs_gsq::validate_encode_params(params, reason) != OK) {
		return refuse(ERR_FILE_CORRUPT, reason);
	}
	if (page_alignment != gs_world_format::kPagedPageAlignment || ext_reserved != 0u) {
		return refuse(ERR_FILE_CORRUPT, vformat("gsq_bad_container: page alignment %d (expected %d) or reserved extension bytes set",
												page_alignment, uint32_t(gs_world_format::kPagedPageAlignment)));
	}

	// Header fields under bit 7.
	if (p_splat_count == 0u || p_chunk_count == 0u || page_count == 0u || page_count > p_splat_count) {
		return refuse(ERR_FILE_CORRUPT, vformat("gsq_bad_container: %d splats, %d chunks, %d pages", p_splat_count, p_chunk_count, page_count));
	}
	if (p_sh_degree > gs_gsq::kMaxShDegree || p_sh_high_order != gs_gsq::sh_high_order_for_degree(p_sh_degree) ||
			((p_flags & kFlagHasHighSh) != 0u) != (p_sh_high_order > 0u)) {
		return refuse(ERR_FILE_CORRUPT, vformat("gsq_bad_container: SH degree %d with %d high-order coefficients", p_sh_degree, p_sh_high_order));
	}
	if (p_sh_offset != 0u || p_indices_offset != 0u) {
		return refuse(ERR_FILE_CORRUPT, "gsq_bad_container: SH section or index lists present (paged chunks have neither)");
	}
	const uint64_t first_page_offset = (p_header.header_bytes + gs_world_format::kPagedPageAlignment - 1u) / gs_world_format::kPagedPageAlignment * gs_world_format::kPagedPageAlignment;
	if (p_gaussian_offset != first_page_offset) {
		return refuse(ERR_FILE_CORRUPT, vformat("gsq_bad_container: first page at %s, expected %s",
												String::num_uint64(p_gaussian_offset), String::num_uint64(first_page_offset)));
	}
	const uint64_t chunk_table_bytes = uint64_t(p_chunk_count) * gs_world_format::kPagedChunkRecordBytes;
	const uint64_t page_table_bytes = uint64_t(page_count) * gs_world_format::kPagedPageRecordBytes;
	if (p_chunk_table_offset < p_gaussian_offset || !fits_within(p_chunk_table_offset, chunk_table_bytes, p_file_len) ||
			page_table_offset != p_chunk_table_offset + chunk_table_bytes || !fits_within(page_table_offset, page_table_bytes, p_file_len)) {
		return refuse(ERR_FILE_CORRUPT, "gsq_bad_container: chunk or page table outside the file");
	}
	if ((p_flags & kFlagHasMetadata) != 0u && p_metadata_size > 0u &&
			(p_metadata_offset < page_table_offset + page_table_bytes || !fits_within(p_metadata_offset, p_metadata_size, p_file_len))) {
		return refuse(ERR_FILE_CORRUPT, "gsq_bad_container: metadata outside the file");
	}

	// Paged chunk table.
	struct PagedChunk {
		Vector3 bounds_pos;
		Vector3 bounds_size;
		Vector3 center;
		float radius = 0.0f;
		uint32_t first_page = 0;
		uint32_t page_count = 0;
		uint32_t splat_count = 0;
	};
	if (!_allocation_probe(uint64_t(p_chunk_count) * sizeof(PagedChunk))) {
		return refuse(ERR_OUT_OF_MEMORY, "cannot allocate the chunk table");
	}
	LocalVector<PagedChunk> chunk_table;
	chunk_table.resize(p_chunk_count);
	p_file->seek(p_chunk_table_offset);
	uint64_t pages_seen = 0;
	uint64_t splats_seen = 0;
	for (uint32_t c = 0; c < p_chunk_count; c++) {
		PagedChunk &chunk = chunk_table[c];
		chunk.bounds_pos = _read_vec3(p_file);
		chunk.bounds_size = _read_vec3(p_file);
		chunk.center = _read_vec3(p_file);
		chunk.radius = p_file->get_float();
		chunk.first_page = p_file->get_32();
		chunk.page_count = p_file->get_32();
		chunk.splat_count = p_file->get_32();
		const uint32_t reserved = p_file->get_32();
		// Chunks tile the pages in order: chunk c owns pages [first_page, first_page + page_count).
		if (reserved != 0u || uint64_t(chunk.first_page) != pages_seen || uint64_t(chunk.page_count) > uint64_t(page_count) - pages_seen ||
				(chunk.page_count == 0u) != (chunk.splat_count == 0u)) {
			return refuse(ERR_FILE_CORRUPT, vformat("gsq_bad_container: chunk %d record (first page %d, %d pages, %d splats)",
													c, chunk.first_page, chunk.page_count, chunk.splat_count));
		}
		pages_seen += chunk.page_count;
		splats_seen += chunk.splat_count;
	}
	if (pages_seen != page_count || splats_seen != uint64_t(p_splat_count)) {
		return refuse(ERR_FILE_CORRUPT, vformat("gsq_bad_container: chunks cover %s pages and %s splats, the header declares %d and %d",
												String::num_uint64(pages_seen), String::num_uint64(splats_seen), page_count, p_splat_count));
	}

	// Page table. Offsets are canonical (each page on the next alignment boundary after the
	// previous one, the chunk table right after the last page), so the directory admits one layout.
	using PageEntry = GsqPagedChunkPayloadSource::Page; // the staged source takes the directory as read
	if (!_allocation_probe(uint64_t(page_count) * sizeof(PageEntry))) {
		return refuse(ERR_OUT_OF_MEMORY, "cannot allocate the page table");
	}
	LocalVector<PageEntry> pages;
	pages.resize(page_count);
	p_file->seek(page_table_offset);
	uint64_t next_offset = p_gaussian_offset;
	uint32_t owner = 0;
	uint64_t owner_splats = 0;
	for (uint32_t p = 0; p < page_count; p++) {
		while (owner < p_chunk_count && uint64_t(p) >= uint64_t(chunk_table[owner].first_page) + chunk_table[owner].page_count) {
			owner++;
		}
		PageEntry &page = pages[p];
		page.offset = p_file->get_64();
		page.stored_bytes = p_file->get_32();
		page.splat_count = p_file->get_32();
		const bool digests_read = p_file->get_buffer(page.stored_digest, gs_gsq::kDigestBytes) == gs_gsq::kDigestBytes &&
				p_file->get_buffer(page.decoded_digest, gs_gsq::kDigestBytes) == gs_gsq::kDigestBytes;
		for (int i = 0; i < 6; i++) {
			page.extent[i] = p_file->get_32();
		}
		const uint32_t chunk_index = p_file->get_32();
		const uint32_t reserved = p_file->get_32();
		if (!digests_read || reserved != 0u || owner >= p_chunk_count || chunk_index != owner || page.offset != next_offset ||
				page.stored_bytes < gs_gsq::kPageHeaderBytes || page.splat_count == 0u || page.splat_count > gs_gsq::kMaxPageSplats ||
				page.offset > p_chunk_table_offset || uint64_t(page.stored_bytes) > p_chunk_table_offset - page.offset) {
			return refuse(ERR_FILE_CORRUPT, vformat("gsq_bad_container: page %d record (offset %s, %d bytes, %d splats, chunk %d)",
													p, String::num_uint64(page.offset), page.stored_bytes, page.splat_count, chunk_index));
		}
		owner_splats += page.splat_count;
		if (uint64_t(p) + 1u == uint64_t(chunk_table[owner].first_page) + chunk_table[owner].page_count) {
			if (owner_splats != chunk_table[owner].splat_count) {
				return refuse(ERR_FILE_CORRUPT, vformat("gsq_bad_container: the pages of chunk %d hold %s splats, its record %d",
														owner, String::num_uint64(owner_splats), chunk_table[owner].splat_count));
			}
			owner_splats = 0;
		}
		const uint64_t end = page.offset + page.stored_bytes;
		next_offset = p + 1u < page_count ? (end + gs_world_format::kPagedPageAlignment - 1u) / gs_world_format::kPagedPageAlignment * gs_world_format::kPagedPageAlignment : end;
	}
	if (next_offset != p_chunk_table_offset) {
		return refuse(ERR_FILE_CORRUPT, "gsq_bad_container: the chunk table does not follow the last page");
	}
	if (r_progress) {
		*r_progress = 0.1f;
	}

	Ref<GaussianData> gaussian_data;
	Ref<GsqPagedChunkPayloadSource> staged_source;
	if (!p_force_resident) {
		// Staged (BV-C5b): the pack workers read and decode the pages on demand.
		staged_source.instantiate();
		if (!staged_source->configure(p_path, p_splat_count, p_sh_degree, p_sh_first_order, p_sh_high_order,
					AABB(p_bounds_pos, p_bounds_size), params, pages)) {
			return refuse(ERR_FILE_CORRUPT, "gsq_bad_container: the page directory does not tile the splats");
		}
		// BV-K9c: the streaming hot path skips the decoded-digest re-hash (68.5 % of the per-page
		// decode span on the tier-A flythrough). Each page's header and stored SHA-256, its
		// page-table entry and every zstd frame checksum are still checked before the decode;
		// the resident branch below keeps the decoded digest. Rationale in
		// streaming_gsq_chunk_payload_source.h.
		staged_source->set_verify_decoded_digest(false);
	} else {
		// Resident payload (fallible probe first, as on the plain resident path).
		const uint64_t gaussian_bytes = uint64_t(p_splat_count) * sizeof(Gaussian);
		uint64_t sh_count = 0;
		if (!checked_mul_u64(uint64_t(p_splat_count), uint64_t(p_sh_high_order), sh_count) || sh_count > uint64_t(UINT32_MAX)) {
			return refuse(ERR_FILE_CORRUPT, "the declared SH extent exceeds the 32-bit container capacity");
		}
		const uint64_t payload_bytes = gaussian_bytes + sh_count * sizeof(Vector3);
		if (!_allocation_probe(payload_bytes)) {
			return refuse(ERR_OUT_OF_MEMORY, vformat("cannot allocate the declared resident payload (%d MiB)", int(payload_bytes / (1024 * 1024))));
		}
		LocalVector<Gaussian> gaussians;
		gaussians.resize(p_splat_count);
		LocalVector<Vector3> sh_high_coeffs;
		sh_high_coeffs.resize(uint32_t(sh_count));

		gs_gsq::DecodeContext decoder;
		LocalVector<uint8_t> page_bytes;
		uint64_t cursor = 0;
		for (uint32_t p = 0; p < page_count; p++) {
			const PageEntry &page = pages[p];
			page_bytes.resize(page.stored_bytes);
			p_file->seek(page.offset);
			if (!_read_exact(p_file, page_bytes.ptr(), page.stored_bytes)) {
				return refuse(ERR_FILE_CORRUPT, vformat("page %d: short read", p));
			}
			gs_gsq::PageInfo info;
			if (gs_gsq::verify_page(page_bytes.ptr(), page.stored_bytes, info, reason) != OK) {
				return refuse(ERR_FILE_CORRUPT, vformat("page %d: %s", p, reason));
			}
			bool matches = info.codec_id == codec_id && info.splat_count == page.splat_count && info.stored_bytes == page.stored_bytes && info.sh_degree == p_sh_degree &&
					info.opacity_bits == params.opacity_bits && memcmp(info.stored_digest, page.stored_digest, gs_gsq::kDigestBytes) == 0 &&
					memcmp(info.position_min, page.extent, sizeof(float) * 3u) == 0 && memcmp(info.position_max, page.extent + 3, sizeof(float) * 3u) == 0;
			for (int i = 0; i < 3; i++) {
				matches = matches && info.sh_bits[i] == params.sh_bits[i];
			}
			if (!matches) {
				return refuse(ERR_FILE_CORRUPT, vformat("gsq_page_mismatch: page %d differs from its page-table entry or the codec block", p));
			}
			Gaussian *dst = gaussians.ptr() + cursor;
			Vector3 *dst_sh = p_sh_high_order > 0u ? sh_high_coeffs.ptr() + cursor * p_sh_high_order : nullptr;
			// The stored digest was verified above; each frame still checks its zstd checksum.
			if (decoder.decode_range(page_bytes.ptr(), page.stored_bytes, 0, page.splat_count, dst, dst_sh, reason, false) != OK) {
				return refuse(ERR_FILE_CORRUPT, vformat("page %d: %s", p, reason));
			}
			uint8_t digest[gs_gsq::kDigestBytes];
			gs_gsq::decoded_digest(dst, dst_sh, page.splat_count, p_sh_degree, digest, codec_id);
			if (memcmp(digest, page.decoded_digest, gs_gsq::kDigestBytes) != 0) {
				return refuse(ERR_FILE_CORRUPT, vformat("gsq_decoded_digest_mismatch: page %d", p));
			}
			cursor += page.splat_count;
			if (r_progress) {
				*r_progress = 0.1f + 0.8f * float(cursor) / float(p_splat_count);
			}
		}

		gaussian_data.instantiate();
		gaussian_data->set_gaussian_payload(gaussians, sh_high_coeffs, p_sh_first_order, p_sh_high_order, (p_flags & kFlagIs2D) != 0u, false);
	}

	// A chunk's splats are the contiguous run of its pages; its in-memory index list is that range.
	Vector<StaticChunk> chunks;
	if (!gs_resize_or_fail(chunks, int64_t(p_chunk_count), "GaussianSplatWorldIO::load paged chunk table")) {
		return refuse(ERR_OUT_OF_MEMORY, "cannot allocate the chunk list");
	}
	uint32_t first_splat = 0;
	for (uint32_t c = 0; c < p_chunk_count; c++) {
		const PagedChunk &record = chunk_table[c];
		StaticChunk chunk;
		chunk.bounds = AABB(record.bounds_pos, record.bounds_size);
		chunk.center = record.center;
		chunk.radius = record.radius;
		if (record.splat_count > 0u && !p_skip_static_chunk_indices) {
			if (!gs_resize_or_fail(chunk.indices, int64_t(record.splat_count), "GaussianSplatWorldIO::load paged chunk indices")) {
				return refuse(ERR_OUT_OF_MEMORY, "cannot allocate the chunk indices");
			}
			uint32_t *indices = chunk.indices.ptrw();
			for (uint32_t i = 0; i < record.splat_count; i++) {
				indices[i] = first_splat + i;
			}
		}
		first_splat += record.splat_count;
		chunks.write[c] = chunk;
	}

	Dictionary file_metadata;
	if ((p_flags & kFlagHasMetadata) != 0u && p_metadata_size > 0u) {
		p_file->seek(p_metadata_offset);
		PackedByteArray metadata_bytes = p_file->get_buffer(p_metadata_size);
		Variant parsed = JSON::parse_string(String::utf8((const char *)metadata_bytes.ptr(), metadata_bytes.size()));
		if (parsed.get_type() == Variant::DICTIONARY) {
			file_metadata = parsed;
		}
	}

	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_payload_metadata(p_splat_count, p_sh_degree, p_sh_first_order, p_sh_high_order, (p_flags & kFlagIs2D) != 0u);
	if (gaussian_data.is_valid()) {
		world->set_gaussian_data(gaussian_data);
	}
	world->set_bounds(AABB(p_bounds_pos, p_bounds_size));
	world->set_metadata(file_metadata);
	world->set_static_chunks(chunks);
	if (staged_source.is_valid()) {
		world->set_chunk_payload_source(staged_source);
	}
	if (GaussianSplattingIO::is_data_log_enabled()) {
		GS_LOG_STREAMING_INFO(vformat("[GaussianSplatWorld] Loaded paged-GSQ world (%s): %d splats, %d chunks, %d pages",
				staged_source.is_valid() ? "staged" : "resident", p_splat_count, p_chunk_count, page_count));
	}
	if (r_error) {
		*r_error = OK;
	}
	if (r_progress) {
		*r_progress = 1.0f;
	}
	return world;
}

static Ref<Resource> _load_gsplatworld_resource(const String &p_path, Error *r_error, float *r_progress, bool p_force_resident,
		bool p_skip_static_chunk_indices = false) {
	if (r_progress) {
		*r_progress = 0.0f;
	}

	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
	if (file.is_null()) {
		if (r_error) {
			*r_error = ERR_FILE_CANT_READ;
		}
		return Ref<Resource>();
	}

	const uint64_t file_len = file->get_length();
	if (file_len < kHeaderSizeBytesV1) {
		if (r_error) {
			*r_error = ERR_FILE_CORRUPT;
		}
		return Ref<Resource>();
	}

	const uint32_t magic = file->get_32();
	if (magic != kWorldMagic) {
		if (r_error) {
			*r_error = ERR_FILE_UNRECOGNIZED;
		}
		return Ref<Resource>();
	}

	const uint32_t version = file->get_32();
	if (version == gs_world_paged::kVersion && !p_skip_static_chunk_indices) {
		// V4 is a distinct, opt-in identity with its own strict reader; v1-v3 below are untouched.
		file.unref();
		return _load_gsplatworld_paged(p_path, r_error, r_progress, p_force_resident);
	}
	const uint32_t flags = file->get_32();
	if (p_skip_static_chunk_indices && (version != gs_world_format::kVersion ||
			(flags & gs_world_format::kFlagPagedChunks) == 0u || (flags & gs_world_format::kFlagHasHlod) != 0u)) {
		if (r_error) {
			*r_error = ERR_UNAVAILABLE;
		}
		return Ref<Resource>();
	}
	gs_world_format::HeaderLayout header;
	const Error header_error = gs_world_format::select_header(version, flags, file_len, header);
	if (header_error != OK) {
		if (version == gs_world_format::kVersionV2 && (flags & kFlagHasHlod) == 0u) {
			ERR_PRINT(vformat("[GaussianSplatWorld] Refusing plain-v2 prototype %s. Re-export the world from its source with this build.", p_path));
		}
		if (r_error) {
			*r_error = header_error;
		}
		return Ref<Resource>();
	}
	const uint32_t splat_count = file->get_32();
	const uint32_t sh_degree = file->get_32();
	if (sh_degree > kMaxShDegree) {
		if (r_error) {
			*r_error = ERR_FILE_CORRUPT;
		}
		return Ref<Resource>();
	}
	const uint32_t sh_first_order = file->get_32();
	const uint32_t sh_high_order = file->get_32();
	// Cap sh_first_order at the on-disk struct slot count. The saver clamps
	// here too. Do NOT cap sh_high_order with a magnitude limit and do NOT
	// enforce a canonical (degree+1)^2 mapping: GaussianData::set_gaussian_payload
	// accepts arbitrary high-order counts and arbitrary (degree, first_order,
	// high_order) triples, and ResourceFormatSaverGaussianSplatWorld writes
	// them verbatim. Magnitude is bounded structurally by `fits_within` plus
	// `_checked_mul_u64` on the SH payload range below.
	if (sh_first_order > kMaxShFirstOrder) {
		if (r_error) {
			*r_error = ERR_FILE_CORRUPT;
		}
		return Ref<Resource>();
	}
	const Vector3 bounds_pos = _read_vec3(file);
	const Vector3 bounds_size = _read_vec3(file);
	const uint32_t chunk_count = file->get_32();
	const uint64_t gaussian_offset = file->get_64();
	const uint64_t sh_offset = file->get_64();
	const uint64_t chunk_table_offset = file->get_64();
	const uint64_t indices_offset = file->get_64();
	const uint64_t metadata_offset = file->get_64();
	const uint64_t metadata_size = file->get_64();

	// Legacy v1 and HLOD v2 use the historical layout. v3 records it explicitly.
	const uint32_t recorded_layout = header.has_layout_word ? file->get_32() : GAUSSIAN_STRUCT_LAYOUT_VERSION_UNRECORDED;
	if (!gaussian_persisted_layout_supported(recorded_layout)) {
		ERR_PRINT(vformat("[GaussianSplatWorld] Refusing to load %s: its splats were written with Gaussian struct layout %d, but this build reads layout %d. Re-export the world from its source with this build.",
				p_path, recorded_layout, GAUSSIAN_STRUCT_LAYOUT_VERSION));
		if (r_error) {
			*r_error = ERR_FILE_UNRECOGNIZED;
		}
		return Ref<Resource>();
	}
	if (header.has_layout_word && file->get_32() != 0u) {
		if (r_error) {
			*r_error = ERR_FILE_CORRUPT;
		}
		return Ref<Resource>();
	}
	if (header.has_paged_chunks) {
		return _load_gsplatworld_gsq_chunks(file, p_path, file_len, flags, splat_count, sh_degree, sh_first_order, sh_high_order,
				bounds_pos, bounds_size, chunk_count, gaussian_offset, sh_offset, chunk_table_offset, indices_offset,
				metadata_offset, metadata_size, header, recorded_layout, r_error, r_progress, p_force_resident, p_skip_static_chunk_indices);
	}
	if (header.has_hlod) {
		return _load_gsplatworld_hlod(file, p_path, file_len, flags, splat_count, sh_degree, sh_first_order, sh_high_order,
				bounds_pos, bounds_size, chunk_count, gaussian_offset, sh_offset, chunk_table_offset, indices_offset,
				metadata_offset, metadata_size, header, recorded_layout, r_error, r_progress, p_force_resident);
	}
	if (gaussian_offset > file_len || (splat_count > 0u && gaussian_offset == file_len) || gaussian_offset < header.header_bytes) {
		if (r_error) {
			*r_error = ERR_FILE_CORRUPT;
		}
		return Ref<Resource>();
	}

	const uint64_t gaussian_bytes = uint64_t(splat_count) * sizeof(Gaussian);
	const bool gaussian_data_compressed = (flags & kFlagCompressed) != 0;
	if (gaussian_data_compressed) {
		if (!fits_within(gaussian_offset, sizeof(uint64_t), file_len)) {
			if (r_error) {
				*r_error = ERR_FILE_CORRUPT;
			}
			return Ref<Resource>();
		}

		const uint64_t saved_pos = file->get_position();
		file->seek(gaussian_offset);
		const uint64_t compressed_size = file->get_64();
		file->seek(saved_pos);

		const uint64_t compressed_capacity = file_len - (gaussian_offset + sizeof(uint64_t));
		if ((gaussian_bytes > 0 && compressed_size == 0) || compressed_size > compressed_capacity) {
			if (r_error) {
				*r_error = ERR_FILE_CORRUPT;
			}
			return Ref<Resource>();
		}

		// Bound splat_count on the compressed path before `gaussians.resize()`
		// below. The uncompressed path is bounded by the `fits_within` check in
		// the else branch; the compressed path is not, so a crafted splat_count
		// would otherwise abort the engine via an out-of-memory resize. The gzip
		// decompression limit rejects payloads that can never decompress, without
		// rejecting any valid (possibly high-ratio) file.
		if (gaussian_bytes > kMaxCompressedGaussianBytes) {
			if (r_error) {
				*r_error = ERR_FILE_CORRUPT;
			}
			return Ref<Resource>();
		}
	} else {
		if (!fits_within(gaussian_offset, gaussian_bytes, file_len)) {
			if (r_error) {
				*r_error = ERR_FILE_CORRUPT;
			}
			return Ref<Resource>();
		}
	}

	if (sh_high_order > 0 && (flags & kFlagHasHighSh) == 0) {
		if (r_error) {
			*r_error = ERR_FILE_CORRUPT;
		}
		return Ref<Resource>();
	}

	if ((flags & kFlagHasHighSh) != 0 && sh_high_order > 0) {
		uint64_t sh_count = 0;
		uint64_t sh_bytes = 0;
		if (!checked_mul_u64(uint64_t(splat_count), uint64_t(sh_high_order), sh_count) ||
				!checked_mul_u64(sh_count, uint64_t(sizeof(Vector3)), sh_bytes)) {
			if (r_error) {
				*r_error = ERR_FILE_CORRUPT;
			}
			return Ref<Resource>();
		}
		// The SH coefficient array is held in a uint32_t-indexed LocalVector<Vector3>
		// by BOTH the resident payload (GaussianData, materialized below) and the
		// file-backed staged capture (StagedFileChunkPayloadSource, published below).
		// An element count above UINT32_MAX cannot be represented: the staged capture
		// resizes its destination with a 32-bit-truncated count yet copies the full
		// 64-bit width, overrunning the heap on a hostile world that declares a huge
		// (e.g. sparse ~51 GiB) SH extent while satisfying the byte-range `fits_within`
		// check below. Refuse such an asset here rather than truncate downstream. A
		// legitimate world never exceeds this bound (GaussianData itself cannot hold
		// more than UINT32_MAX coefficients), so this rejects only crafted inputs. This
		// is the *count* cap the extent-only checked_mul/fits_within guards deliberately
		// do not provide (#582).
		if (sh_count > uint64_t(UINT32_MAX)) {
			if (r_error) {
				*r_error = ERR_FILE_CORRUPT;
			}
			ERR_PRINT(vformat("[GaussianSplatWorld] Refusing to load %s: declared SH extent (%s coefficients = splat_count %d * sh_high_order %d) exceeds the 32-bit container capacity.",
					p_path, String::num_uint64(sh_count), splat_count, sh_high_order));
			return Ref<Resource>();
		}
		if ((sh_bytes > 0u && sh_offset < header.header_bytes) || !fits_within(sh_offset, sh_bytes, file_len)) {
			if (r_error) {
				*r_error = ERR_FILE_CORRUPT;
			}
			return Ref<Resource>();
		}
	}

	if ((flags & kFlagHasChunks) != 0 && chunk_count > 0) {
		const uint64_t chunk_table_bytes = uint64_t(chunk_count) * 56u;
		if (chunk_table_offset < header.header_bytes || !fits_within(chunk_table_offset, chunk_table_bytes, file_len)) {
			if (r_error) {
				*r_error = ERR_FILE_CORRUPT;
			}
			return Ref<Resource>();
		}
		if (indices_offset < header.header_bytes || indices_offset >= file_len) {
			if (r_error) {
				*r_error = ERR_FILE_CORRUPT;
			}
			return Ref<Resource>();
		}
	}

	if ((flags & kFlagHasMetadata) != 0 && metadata_size > 0) {
		if (metadata_offset < header.header_bytes || !fits_within(metadata_offset, metadata_size, file_len)) {
			if (r_error) {
				*r_error = ERR_FILE_CORRUPT;
			}
			return Ref<Resource>();
		}
	}

	const bool resident_payload_file = (flags & kFlagResidentPayload) != 0;
	const bool should_materialize_resident_payload = gaussian_data_compressed || resident_payload_file || p_force_resident;
	LocalVector<Gaussian> gaussians;

	if (should_materialize_resident_payload) {
		// Platform-independent OOM guard. The caps above bound gaussian_bytes
		// (compressed: <= INT32_MAX; uncompressed: <= file_len), but a crafted file
		// can still declare a multi-GiB payload and reach `gaussians.resize()`,
		// which aborts via LocalVector's CRASH_COND when the allocation fails. Probe
		// the allocation fallibly first: `memalloc` returns null on failure (unlike
		// resize), so a hostile oversized payload becomes a clean ERR_OUT_OF_MEMORY
		// on EVERY platform (OS::get_memory_info is only implemented on Windows).
		// The probe is freed immediately; the resize below reuses the just-proven
		// available memory. This never rejects a payload that actually fits.
		if (gaussian_bytes > 0) {
			void *alloc_probe = memalloc(gaussian_bytes);
			if (alloc_probe == nullptr) {
				ERR_PRINT(vformat("[GaussianSplatWorld] Refusing to load %s: cannot allocate the declared resident payload (%d MiB).",
						p_path, int(gaussian_bytes / (1024 * 1024))));
				if (r_error) {
					*r_error = ERR_OUT_OF_MEMORY;
				}
				return Ref<Resource>();
			}
			memfree(alloc_probe);
		}
		gaussians.resize(splat_count);
		file->seek(gaussian_offset);

		if ((flags & kFlagCompressed) != 0) {
			// Compressed format: [8 bytes compressed_size][compressed_data].
			// This path is intentionally resident-only because the current
			// compressed file layout has no per-chunk random-access blocks.
			const uint64_t compressed_size = file->get_64();
			const uint64_t compressed_data_offset = file->get_position();
			if (!fits_within(compressed_data_offset, compressed_size, file_len)) {
				if (r_error) {
					*r_error = ERR_FILE_CORRUPT;
				}
				return Ref<Resource>();
			}
			PackedByteArray compressed_data;
			compressed_data.resize(compressed_size);
			if (!_read_exact(file, compressed_data.ptrw(), compressed_size)) {
				if (r_error) {
					*r_error = ERR_FILE_CORRUPT;
				}
				return Ref<Resource>();
			}
			if (!_decompress_data(compressed_data.ptr(), compressed_size,
					reinterpret_cast<uint8_t *>(gaussians.ptr()), gaussian_bytes)) {
				GS_LOG_ERROR_DEFAULT("Failed to decompress gaussian data");
				if (r_error) {
					*r_error = ERR_FILE_CORRUPT;
				}
				return Ref<Resource>();
			}
			GS_LOG_STREAMING_INFO(vformat("Decompressed gaussian data: %d KB -> %d KB (%.1fx)",
					int(compressed_size / 1024), int(gaussian_bytes / 1024),
					float(gaussian_bytes) / float(compressed_size)));
		} else {
			// Explicit resident compatibility path for uncompressed worlds.
			if (!_read_exact(file, gaussians.ptr(), gaussian_bytes)) {
				if (r_error) {
					*r_error = ERR_FILE_CORRUPT;
				}
				return Ref<Resource>();
			}
		}
	}

	if (should_materialize_resident_payload) {
        String semantic_reason;
        if (!gaussian_prepare_persisted_payload(gaussians.ptr(), gaussians.size(), recorded_layout, &semantic_reason)) {
            ERR_PRINT(semantic_reason);
            if (r_error) { *r_error = ERR_FILE_CORRUPT; }
            return Ref<Resource>();
        }
    }
	LocalVector<Vector3> sh_high_coeffs;
	if (should_materialize_resident_payload && (flags & kFlagHasHighSh) != 0 && sh_high_order > 0) {
		uint64_t sh_count = 0;
		uint64_t sh_bytes = 0;
		if (!checked_mul_u64(uint64_t(splat_count), uint64_t(sh_high_order), sh_count) ||
				!checked_mul_u64(sh_count, uint64_t(sizeof(Vector3)), sh_bytes)) {
			if (r_error) {
				*r_error = ERR_FILE_CORRUPT;
			}
			return Ref<Resource>();
		}
		sh_high_coeffs.resize(sh_count);
		file->seek(sh_offset);
		if (!_read_exact(file, sh_high_coeffs.ptr(), sh_bytes)) {
			if (r_error) {
				*r_error = ERR_FILE_CORRUPT;
			}
			return Ref<Resource>();
		}
	}

	Vector<ChunkRecord> chunk_records;
	if ((flags & kFlagHasChunks) != 0 && chunk_count > 0) {
		// #794: the read loop is bounded by chunk_count, not chunk_records.size(), so
		// an ignored resize failure would write past the end and hard-trap. chunk_count
		// comes straight off disk, so this allocation is attacker/corruption-influenced.
		// Fail closed exactly like the other header/payload read failures in this
		// function: ERR_FILE_CORRUPT is wrong here (the file may be fine), so report
		// the allocation failure itself.
		if (!gs_resize_or_fail(chunk_records, (int64_t)chunk_count,
					"GaussianSplatWorldIO::load chunk table")) {
			if (r_error) {
				*r_error = ERR_OUT_OF_MEMORY;
			}
			return Ref<Resource>();
		}
		file->seek(chunk_table_offset);
		for (uint32_t i = 0; i < chunk_count; i++) {
			chunk_records.write[i] = _read_chunk_record(file);
		}
	}

	Vector<uint32_t> all_indices;
	if (!chunk_records.is_empty()) {
		uint64_t total_indices = 0;
		uint64_t claimed_indices = 0; // Cannot overflow: fewer than 2^32 chunks with fewer than 2^32 indices each.
		for (int i = 0; i < chunk_records.size(); i++) {
			const ChunkRecord &record = chunk_records[i];
			if (record.indices_offset > UINT64_MAX - uint64_t(record.index_count)) {
				if (r_error) {
					*r_error = ERR_FILE_CORRUPT;
				}
				ERR_PRINT(vformat("[GaussianSplatWorld] Corrupt chunk index range: chunk=%d offset=%s count=%u overflows uint64.",
						i, String::num_uint64(record.indices_offset), record.index_count));
				return Ref<Resource>();
			}
			total_indices = MAX<uint64_t>(total_indices, record.indices_offset + uint64_t(record.index_count));
			claimed_indices += uint64_t(record.index_count);
		}
		// Every chunk copies its own list below. The writers have always stored the lists one
		// after another, so together they never exceed the index section. Chunks that share
		// indices could make a small file need a huge amount of memory.
		if (claimed_indices > total_indices) {
			if (r_error) {
				*r_error = ERR_FILE_CORRUPT;
			}
			ERR_PRINT(vformat("[GaussianSplatWorld] Refusing to load %s: its %d chunks claim %s indices, but the index section holds %s. Chunks must not share indices.",
					p_path, chunk_records.size(), String::num_uint64(claimed_indices), String::num_uint64(total_indices)));
			return Ref<Resource>();
		}
		if (total_indices > 0) {
			uint64_t bytes = 0;
			if (!checked_mul_u64(total_indices, uint64_t(sizeof(uint32_t)), bytes)) {
				if (r_error) {
					*r_error = ERR_FILE_CORRUPT;
				}
				return Ref<Resource>();
			}
			if (!fits_within(indices_offset, bytes, file_len)) {
				if (r_error) {
					*r_error = ERR_FILE_CORRUPT;
				}
				return Ref<Resource>();
			}
			all_indices.resize(total_indices);
			file->seek(indices_offset);
			if (!_read_exact(file, all_indices.ptrw(), bytes)) {
				if (r_error) {
					*r_error = ERR_FILE_CORRUPT;
				}
				return Ref<Resource>();
			}
		}
	}

	Ref<GaussianData> gaussian_data;
	if (should_materialize_resident_payload) {
		gaussian_data.instantiate();
		// The world file format has no antialias flag; its payloads load as classic.
		gaussian_data->set_gaussian_payload(gaussians, sh_high_coeffs, sh_first_order, sh_high_order, (flags & kFlagIs2D) != 0, false);
	}

	Vector<StaticChunk> chunks;
	if (!chunk_records.is_empty()) {
		chunks.resize(chunk_records.size());
		for (int i = 0; i < chunk_records.size(); i++) {
			const ChunkRecord &record = chunk_records[i];
			StaticChunk chunk;
			chunk.bounds = AABB(record.bounds_pos, record.bounds_size);
			chunk.center = record.center;
			chunk.radius = record.radius;
			if (record.index_count > 0 && !all_indices.is_empty()) {
				// #798: record.index_count is read straight out of the on-disk chunk
				// record -- FILE-SUPPLIED, so this allocation is attacker/corruption-
				// influenced and reachable with no memory pressure at all. The memcpy
				// below writes record.index_count * 4 bytes through ptrw(), which a
				// failed resize leaves null (CowData::_fork_allocate(0) unrefs and
				// leaves _ptr null); memcpy to null is UB and there is no
				// CRASH_BAD_INDEX here to turn it into a named trap. Fail closed the
				// same way this function reports every other load failure -- via
				// *r_error plus an empty Ref -- but with ERR_OUT_OF_MEMORY rather than
				// ERR_FILE_CORRUPT, since the file may be perfectly valid (this
				// matches the chunk-table allocation above and the payload probe).
				if (!gs_resize_or_fail(chunk.indices, (int64_t)record.index_count,
							"GaussianSplatWorldIO::load chunk indices")) {
					if (r_error) {
						*r_error = ERR_OUT_OF_MEMORY;
					}
					return Ref<Resource>();
				}
				const uint64_t src_offset = record.indices_offset;
				const uint64_t src_size = uint64_t(record.index_count);
				if (src_offset <= uint64_t(all_indices.size()) && src_size <= uint64_t(all_indices.size()) - src_offset) {
					memcpy(chunk.indices.ptrw(),
							all_indices.ptr() + size_t(src_offset),
							uint64_t(record.index_count) * sizeof(uint32_t));
				} else {
					if (r_error) {
						*r_error = ERR_FILE_CORRUPT;
					}
					ERR_PRINT(vformat("[GaussianSplatWorld] Corrupt chunk indices: chunk=%d offset=%s count=%u total=%d",
							i, String::num_uint64(src_offset), record.index_count, all_indices.size()));
					return Ref<Resource>();
				}
			}
			chunks.write[i] = chunk;
		}
	}

	Dictionary file_metadata;
	if ((flags & kFlagHasMetadata) != 0 && metadata_size > 0) {
		file->seek(metadata_offset);
		PackedByteArray metadata_bytes = file->get_buffer(metadata_size);
		String metadata_text = String::utf8((const char *)metadata_bytes.ptr(), metadata_bytes.size());
		Variant parsed = JSON::parse_string(metadata_text);
		if (parsed.get_type() == Variant::DICTIONARY) {
			file_metadata = parsed;
		}
	}

	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_payload_metadata(splat_count, sh_degree, sh_first_order, sh_high_order, (flags & kFlagIs2D) != 0);
	if (gaussian_data.is_valid()) {
		world->set_gaussian_data(gaussian_data);
	}
	world->set_bounds(AABB(bounds_pos, bounds_size));
	world->set_metadata(file_metadata);
	world->set_static_chunks(chunks);

	// Only uncompressed files support file-backed chunk payload reads. Compressed
	// .gsplatworld files are resident-only: the decoded payload lives in memory on
	// the GaussianData above and no staged-file payload source is attached.
	if (!gaussian_data_compressed && !resident_payload_file && !p_force_resident) {
		Ref<StagedFileChunkPayloadSource> file_source;
		file_source.instantiate();
		const uint64_t staged_sh_offset = ((flags & kFlagHasHighSh) != 0 && sh_high_order > 0) ? sh_offset : 0u;
		file_source->configure(p_path, gaussian_offset, staged_sh_offset,
				splat_count, sh_degree, sh_first_order, sh_high_order,
				AABB(bounds_pos, bounds_size), recorded_layout);
		world->set_chunk_payload_source(file_source);
	}

	if (GaussianSplattingIO::is_data_log_enabled()) {
		GS_LOG_STREAMING_INFO(vformat("[GaussianSplatWorld] Loaded: %d splats, %d spatial chunks, bounds: pos=%s size=%s",
				splat_count, chunks.size(), bounds_pos, bounds_size));
	}

	if (r_error) {
		*r_error = OK;
	}
	if (r_progress) {
		*r_progress = 1.0f;
	}
	return world;
}

Ref<Resource> ResourceFormatLoaderGaussianSplatWorld::load(const String &p_path, const String &p_original_path,
		Error *r_error, bool p_use_sub_threads, float *r_progress, CacheMode p_cache_mode) {
	(void)p_original_path;
	(void)p_use_sub_threads;
	(void)p_cache_mode;
	return _load_gsplatworld_resource(p_path, r_error, r_progress, false);
}

Ref<GaussianSplatWorld> ResourceFormatLoaderGaussianSplatWorld::load_resident(const String &p_path, Error *r_error) const {
	Ref<Resource> resource = _load_gsplatworld_resource(p_path, r_error, nullptr, true);
	Ref<GaussianSplatWorld> world = resource;
	return world;
}

Ref<GaussianSplatWorld> ResourceFormatLoaderGaussianSplatWorld::load_paged_directory_for_auto_tree(const String &p_path, Error *r_error) const {
	Ref<GaussianSplatWorld> world = _load_gsplatworld_resource(p_path, r_error, nullptr, false, true);
	return world;
}

void ResourceFormatLoaderGaussianSplatWorld::get_recognized_extensions(List<String> *p_extensions) const {
	p_extensions->push_back("gsplatworld");
}

bool ResourceFormatLoaderGaussianSplatWorld::recognize_path(const String &p_path, const String &p_for_type) const {
	// Let Godot's importer resolve source sidecars, including invalid ones. Direct
	// load()/load_resident() still inspect raw bytes for importer prevalidation.
	return ResourceFormatLoader::recognize_path(p_path, p_for_type) && ResourceLoader::import_remap(p_path) == p_path;
}

Ref<Resource> ResourceFormatLoaderImportedGaussianSplatWorld::load(const String &p_path, const String &p_original_path,
		Error *r_error, bool p_use_sub_threads, float *r_progress, CacheMode p_cache_mode) {
	return ResourceFormatImporter::get_singleton()->load(p_path, p_original_path, r_error, p_use_sub_threads, r_progress, p_cache_mode);
}

bool ResourceFormatLoaderImportedGaussianSplatWorld::recognize_path(const String &p_path, const String &p_for_type) const {
	return ResourceFormatLoader::recognize_path(p_path, p_for_type) && ResourceLoader::import_remap(p_path) != p_path;
}

bool ResourceFormatLoaderImportedGaussianSplatWorld::is_import_valid(const String &p_path) const {
	return ResourceFormatImporter::get_singleton()->is_import_valid(p_path);
}

bool ResourceFormatLoaderImportedGaussianSplatWorld::is_imported(const String &p_path) const {
	return ResourceFormatImporter::get_singleton()->is_imported(p_path);
}

bool ResourceFormatLoaderImportedGaussianSplatWorld::has_custom_uid_support() const {
	return ResourceFormatImporter::get_singleton()->has_custom_uid_support();
}

int ResourceFormatLoaderImportedGaussianSplatWorld::get_import_order(const String &p_path) const {
	return ResourceFormatImporter::get_singleton()->get_import_order(p_path);
}

String ResourceFormatLoaderImportedGaussianSplatWorld::get_import_group_file(const String &p_path) const {
	return ResourceFormatImporter::get_singleton()->get_import_group_file(p_path);
}

void ResourceFormatLoaderImportedGaussianSplatWorld::get_classes_used(const String &p_path, HashSet<StringName> *r_classes) {
	ResourceFormatImporter::get_singleton()->get_classes_used(p_path, r_classes);
}

bool ResourceFormatLoaderGaussianSplatWorld::handles_type(const String &p_type) const {
	return p_type == "GaussianSplatWorld";
}

String ResourceFormatLoaderGaussianSplatWorld::get_resource_type(const String &p_path) const {
	String ext = p_path.get_extension().to_lower();
	if (ext == "gsplatworld") {
		return "GaussianSplatWorld";
	}
	return "";
}

Error ResourceFormatSaverGaussianSplatWorld::save(const Ref<Resource> &p_resource, const String &p_path, uint32_t p_flags) {
	// Its file may be the source, whose splats can still be repaired (#1874). Not in save_with_payload_mode(), with which the
	// importer writes this world.
	const GaussianSplatWorld *saved = Object::cast_to<GaussianSplatWorld>(*p_resource);
	ERR_FAIL_COND_V_MSG(saved && gs_hlod_world_route_check::import_failure(*saved).failed, ERR_UNAVAILABLE,
			vformat("'%s' was not written: this world is empty, because its import failed. Repair the source and import it again.", p_path));
	return save_with_payload_mode(p_resource, p_path, SAVE_PAYLOAD_PRESERVE, p_flags);
}

Error ResourceFormatSaverGaussianSplatWorld::save_resident_compressed(const Ref<Resource> &p_resource,
		const String &p_path, uint32_t p_flags) {
	return save_with_payload_mode(p_resource, p_path, SAVE_PAYLOAD_RESIDENT_COMPRESSED, p_flags);
}

Error ResourceFormatSaverGaussianSplatWorld::save_resident_uncompressed(const Ref<Resource> &p_resource,
		const String &p_path, uint32_t p_flags) {
	return save_with_payload_mode(p_resource, p_path, SAVE_PAYLOAD_RESIDENT_UNCOMPRESSED, p_flags);
}

Error ResourceFormatSaverGaussianSplatWorld::save_with_payload_mode(const Ref<Resource> &p_resource,
		const String &p_path, PayloadSaveMode p_mode, uint32_t p_flags) {
	(void)p_flags;
	GaussianSplatWorld *world = Object::cast_to<GaussianSplatWorld>(*p_resource);
	ERR_FAIL_COND_V_MSG(world == nullptr, ERR_INVALID_PARAMETER, "Resource is not a GaussianSplatWorld.");

	Ref<GaussianData> gaussian_data = world->get_gaussian_data();
	const bool source_backed_without_resident = gaussian_data.is_null() && world->has_chunk_payload_source();
	if (source_backed_without_resident) {
		const Error materialize_err = _materialize_payload_source_for_save(world, gaussian_data);
		ERR_FAIL_COND_V_MSG(materialize_err != OK, materialize_err,
				vformat("Failed to read source-backed GaussianSplatWorld payload before save: %s", p_path));
	}
	ERR_FAIL_COND_V_MSG(gaussian_data.is_null(), ERR_INVALID_DATA, "GaussianSplatWorld has no GaussianData.");

	if (world->has_hlod_tree()) {
		return _save_gsplatworld_hlod(world, gaussian_data, p_path, p_mode);
	}

	const Vector<StaticChunk> &chunks = world->get_static_chunks();
	WorldSaveLayout layout;
	const Error layout_err = _build_world_save_layout(world, gaussian_data, chunks, p_mode, layout);
	ERR_FAIL_COND_V_MSG(layout_err != OK, layout_err,
			vformat("Cannot build gsplatworld save layout for %s.", p_path));

	// Atomic write: stream to a sibling temp file and rename over p_path only on
	// full success, so a crash mid-save cannot destroy an existing world file.
	return gs_atomic_file_write(p_path, [&](const Ref<FileAccess> &file) -> Error {
		return _write_world_save_sections(file, world, gaussian_data, chunks, layout);
	});
}

Error ResourceFormatSaverGaussianSplatWorld::save_offline_candidate(const Ref<Resource> &p_resource,
                                                                    const String &p_path, uint64_t p_max_bytes)
{
	GaussianSplatWorld *world = Object::cast_to<GaussianSplatWorld>(*p_resource);
	ERR_FAIL_COND_V (!world || !world->has_hlod_tree() || world->get_gaussian_data().is_null() || !p_max_bytes ||
	                         !gs_hlod::active_offline_job || p_max_bytes != gs_hlod::active_offline_job->output,
	                 ERR_INVALID_PARAMETER)
		;
	return _save_gsplatworld_hlod(world, world->get_gaussian_data(), p_path, SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED,
	                              p_max_bytes);
}

void ResourceFormatSaverGaussianSplatWorld::get_recognized_extensions(const Ref<Resource> &p_resource,
		List<String> *p_extensions) const {
	if (recognize(p_resource)) {
		p_extensions->push_back("gsplatworld");
	}
}

bool ResourceFormatSaverGaussianSplatWorld::recognize(const Ref<Resource> &p_resource) const {
	return Object::cast_to<GaussianSplatWorld>(*p_resource) != nullptr;
}

bool ResourceFormatSaverGaussianSplatWorld::recognize_path(const Ref<Resource> &p_resource, const String &p_path) const {
	const String ext = p_path.get_extension().to_lower();
	return ext == "gsplatworld" && recognize(p_resource);
}
