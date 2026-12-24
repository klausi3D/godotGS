#include "gs_auto_tree_source.h"

#include "../core/gaussian_splat_world.h"
#include "../core/streaming_gsq_chunk_payload_source.h"
#include "gaussian_splat_world_format.h"
#include "gaussian_splat_world_io.h"
#include "gaussian_splat_world_paged.h"

#include "core/crypto/crypto_core.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/os/os.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

Error AutoTreeSource::fail(Error p_error, const String &p_reason, String *r_error) const {
	if (r_error) {
		*r_error = p_reason;
	}
	MutexLock lock(stats_mutex);
	++stats.failures;
	stats.last_reason = p_reason;
	return p_error;
}

// Everything a world says about itself goes into its package: regions[], islands[], the PLY side data (the semantic pass takes it
// out again) and the keys a project put there. One named exception:
//   gs_generator  the identity of a generated plain world file (io/gs_world_generator.cpp): digests of its parameters and of its
//                 content. In a package, which has other bytes and more splats, they would be wrong. Only the check of the plain
//                 file reads it (tests/runtime/flythrough/verify_world_manifest.py); the package's manifest names its input.
static Dictionary forwarded_metadata(const Dictionary &p_source) {
	Dictionary forwarded = p_source.duplicate();
	forwarded.erase("gs_generator");
	return forwarded;
}

void AutoTreeSource::reset_common(String *r_error) {
	file_path = String();
	file_bytes = 0;
	info = {};
	sh_degree = 0;
	mode_2d = false;
	bounds = AABB();
	metadata = Dictionary();
	reserved_bytes = 0;
	open_peak_reserved_bytes = 0;
	decode_scratch_bytes = 0;
	{
		MutexLock lock(stats_mutex);
		stats = {};
	}
	if (r_error) {
		*r_error = String();
	}
}

AutoTreeSource::Stats AutoTreeSource::get_stats() const {
	MutexLock lock(stats_mutex);
	return stats;
}

Error GsqAutoTreeSource::open(const String &p_path, String *r_error, uint64_t p_max_ram_bytes) {
	reset_common(r_error);
	pages.reset();
	Error error = OK;
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ, &error);
	if (file.is_null()) {
		return fail(error == OK ? ERR_FILE_CANT_OPEN : error, "gsq_input_open_failed", r_error);
	}
	if (file->get_length() < 12u) {
		return fail(ERR_FILE_CORRUPT, "gsq_bad_header: truncated prefix", r_error);
	}
	const uint32_t magic = file->get_32();
	const uint32_t version = file->get_32();
	const uint32_t flags = file->get_32();
	if (magic != gs_world_format::kMagic || version != gs_world_format::kVersion ||
			(flags & gs_world_format::kFlagPagedChunks) == 0u || (flags & gs_world_format::kFlagHasHlod) != 0u) {
		return fail(ERR_UNAVAILABLE, "input_requires_plain_v3_gsq", r_error);
	}
	gs_world_format::HeaderLayout layout;
	if (gs_world_format::select_header(version, flags, file->get_length(), layout) != OK) {
		return fail(ERR_FILE_CORRUPT, "gsq_bad_header", r_error);
	}
	const uint32_t splat_count = file->get_32();
	file->seek(52u);
	const uint32_t chunk_count = file->get_32();
	file->seek(96u);
	const uint64_t metadata_bytes = file->get_64();
	file->seek(gs_world_format::kPrefixBytes + 16u);
	const uint32_t page_count = file->get_32();
	file->get_32(); // alignment; the canonical loader validates it below
	const uint64_t page_table_offset = file->get_64();
	// The canonical directory-only loader owns chunk/page directory copies and
	// parsed metadata, without per-splat index lists. Admit that work before it
	// allocates; nothing resident is decoded here. Metadata gets a conservative
	// parser expansion allowance, not merely its encoded byte count.
	uint64_t open_bytes = uint64_t(chunk_count) * 1024u +
			uint64_t(page_count) * 1024u + 1024u * 1024u;
	if (metadata_bytes > (UINT64_MAX - open_bytes) / 128u) {
		return fail(ERR_OUT_OF_MEMORY, "gsq_directory_ram_limit", r_error);
	}
	open_bytes += metadata_bytes * 128u;
	if (open_bytes > p_max_ram_bytes) {
		return fail(ERR_OUT_OF_MEMORY, "gsq_directory_ram_limit", r_error);
	}
	open_peak_reserved_bytes = open_bytes;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<GaussianSplatWorld> world = loader.load_paged_directory_for_auto_tree(p_path, &error);
	if (error != OK || world.is_null()) {
		return fail(error == OK ? ERR_FILE_CORRUPT : error, "gsq_header_or_directory_invalid", r_error);
	}
	Ref<GsqPagedChunkPayloadSource> validated_source = world->get_chunk_payload_source();
	if (validated_source.is_null() || validated_source->get_page_count() != page_count ||
			world->get_splat_count() != splat_count || page_count == 0u) {
		return fail(ERR_FILE_CORRUPT, "gsq_directory_mismatch", r_error);
	}
	const uint32_t degree = world->get_sh_degree();
	gs_hlod::TiledBakeSourceInfo source_info;
	source_info.splat_count = splat_count;
	source_info.chunk_count = page_count; // each page is a bounded, contiguous page run
	source_info.sh_first_order_count = world->get_sh_first_order_count();
	source_info.sh_high_order_count = world->get_sh_high_order_count();
	const AABB source_bounds = world->get_bounds();
	const bool source_2d = world->get_2d_mode();
	metadata = forwarded_metadata(world->get_metadata());
	// Drop the loader's temporary directory before allocating our own.
	validated_source.unref();
	world.unref();

	file->seek(gs_world_format::kPrefixBytes);
	const uint32_t codec_id = file->get_32();
	gs_gsq::EncodeParams params;
	params.codec_id = codec_id;
	for (int axis = 0; axis < 3; ++axis) {
		params.sh_bits[axis] = file->get_8();
	}
	params.opacity_bits = file->get_8();
	params.pos_step_m = file->get_float();
	params.zstd_level = int32_t(file->get_32());
	LocalVector<Page> directory;
	if (!gs_hlod::fallible_resize(directory, page_count, "gs_auto_tree_source directory")) {
		return fail(ERR_OUT_OF_MEMORY, "gsq_directory_allocation_failed", r_error);
	}
	file->seek(page_table_offset);
	uint64_t cursor = 0;
	uint32_t largest_page = 0;
	for (uint32_t p = 0; p < page_count; ++p) {
		Page &page = directory[p];
		page.offset = file->get_64();
		page.stored_bytes = file->get_32();
		page.chunk.first_splat = uint32_t(cursor);
		page.chunk.splat_count = file->get_32();
		if (file->get_buffer(page.stored_digest, gs_gsq::kDigestBytes) != gs_gsq::kDigestBytes ||
				file->get_buffer(page.decoded_digest, gs_gsq::kDigestBytes) != gs_gsq::kDigestBytes) {
			return fail(ERR_FILE_CORRUPT, "gsq_directory_short_read", r_error);
		}
		for (int component = 0; component < 6; ++component) {
			page.extent[component] = file->get_32();
		}
		file->get_32(); // owning world chunk, already validated by the loader
		file->get_32(); // reserved
		cursor += page.chunk.splat_count;
		if (page.chunk.splat_count == 0u || page.chunk.splat_count > gs_gsq::kMaxPageSplats || cursor > splat_count ||
				page.stored_bytes < gs_gsq::kPageHeaderBytes || page.offset > file->get_length() ||
				page.stored_bytes > file->get_length() - page.offset) {
			return fail(ERR_FILE_CORRUPT, "gsq_directory_mismatch", r_error);
		}
		Vector3 lower, size;
		for (int axis = 0; axis < 3; ++axis) {
			const uint32_t lo_bits = page.extent[axis];
			const uint32_t hi_bits = page.extent[axis + 3];
			// Match the codec's Q24 representability bound (|position| < 2^38).
			// Bit tests also reject nonfinite values under fast-math. Staying in
			// this range proves all outward bounds and their sizes remain finite.
			constexpr uint32_t max_position_exponent = (127u + 38u) << 23u;
			if ((lo_bits & 0x7f800000u) >= max_position_exponent || (hi_bits & 0x7f800000u) >= max_position_exponent) {
				return fail(ERR_FILE_CORRUPT, "gsq_invalid_page_extent", r_error);
			}
			float lo, hi;
			std::memcpy(&lo, &lo_bits, sizeof(lo));
			std::memcpy(&hi, &hi_bits, sizeof(hi));
			if (lo > hi) {
				return fail(ERR_FILE_CORRUPT, "gsq_invalid_page_extent", r_error);
			}
			// GSQ rounds coordinates to Q24 before dequantization. Include that
			// rounding plus outward real_t rounding and AABB size/addition rounding.
			const double margin = std::ldexp(1.0, -24);
			lower[axis] = std::nextafter(real_t(double(lo) - margin), -std::numeric_limits<real_t>::infinity());
			const real_t upper = std::nextafter(real_t(double(hi) + margin), std::numeric_limits<real_t>::infinity());
			const double span = double(upper) - double(lower[axis]);
			if (!(span < double(std::numeric_limits<real_t>::max()))) {
				return fail(ERR_FILE_CORRUPT, "gsq_invalid_page_extent", r_error);
			}
			size[axis] = std::nextafter(real_t(span), std::numeric_limits<real_t>::infinity());
		}
		page.chunk.centre_bounds = AABB(lower, size);
		largest_page = MAX(largest_page, page.stored_bytes);
	}
	if (cursor != splat_count || file->get_error() != OK) {
		return fail(ERR_FILE_CORRUPT, "gsq_directory_mismatch", r_error);
	}
	file_path = p_path;
	file_bytes = file->get_length();
	info = source_info;
	pages = std::move(directory);
	codec_params = params;
	sh_degree = degree;
	mode_2d = source_2d;
	bounds = source_bounds;
	reserved_bytes = uint64_t(page_count) * sizeof(Page) * 2u + uint64_t(p_path.length() + 1) * sizeof(char32_t) + sizeof(*this) + (metadata.is_empty() ? 0u : metadata_bytes * 128u);
	// The codec retains one sub-block, not an entire decoded page: at degree 3
	// its raw scratch is <= 4096 * (9 position + 14 core + 45 SH + 6 normal)
	// = 303104 bytes, plus 15 KiB of lookup tables. ZSTD_decompressDCtx uses
	// the non-streaming context and caller-provided output, without allocating
	// an input/window buffer. 16 MiB conservatively covers that context, raw
	// allocation/probe overlap, tables, digest workspace and call-local objects.
	decode_scratch_bytes = uint64_t(largest_page) + 16u * 1024u * 1024u;
	{
		MutexLock lock(stats_mutex);
		stats.page_count = page_count;
	}
	return OK;
}

Error GsqAutoTreeSource::get_chunk_info(uint32_t p_chunk, gs_hlod::TiledBakeChunkInfo &r_info, String *r_error) const {
	r_info = {};
	if (p_chunk >= pages.size()) {
		return fail(ERR_INVALID_PARAMETER, "gsq_chunk_out_of_range", r_error);
	}
	r_info = pages[p_chunk].chunk;
	if (r_error) {
		*r_error = String();
	}
	return OK;
}

Error GsqAutoTreeSource::read_chunk(uint32_t p_chunk, gs_hlod::TiledBakeChunk &r_chunk, String *r_error) const {
	r_chunk = {};
	if (p_chunk >= pages.size()) {
		return fail(ERR_INVALID_PARAMETER, "gsq_chunk_out_of_range", r_error);
	}
	const Page &page = pages[p_chunk];
	Ref<FileAccess> file = FileAccess::open(file_path, FileAccess::READ);
	if (file.is_null()) {
		return fail(ERR_FILE_CANT_READ, "gsq_page_open_failed", r_error);
	}
	if (file->get_length() != file_bytes) {
		return fail(ERR_FILE_CORRUPT, "gsq_input_size_changed", r_error);
	}
	LocalVector<uint8_t> stored;
	if (!gs_hlod::fallible_resize(stored, page.stored_bytes, "gs_auto_tree_source stored page")) {
		return fail(ERR_OUT_OF_MEMORY, "gsq_page_allocation_failed", r_error);
	}
	file->seek(page.offset);
	if (file->get_buffer(stored.ptr(), page.stored_bytes) != page.stored_bytes) {
		return fail(ERR_FILE_CORRUPT, "gsq_page_short_read", r_error);
	}
	file.unref();
	gs_gsq::PageInfo decoded_info;
	String reason;
	if (gs_gsq::verify_page(stored.ptr(), page.stored_bytes, decoded_info, reason) != OK) {
		return fail(ERR_FILE_CORRUPT, reason, r_error);
	}
	bool matches = decoded_info.codec_id == codec_params.codec_id && decoded_info.splat_count == page.chunk.splat_count && decoded_info.stored_bytes == page.stored_bytes &&
			decoded_info.sh_degree == sh_degree && decoded_info.opacity_bits == codec_params.opacity_bits &&
			std::memcmp(decoded_info.stored_digest, page.stored_digest, gs_gsq::kDigestBytes) == 0 &&
			std::memcmp(decoded_info.position_min, page.extent, sizeof(float) * 3u) == 0 &&
			std::memcmp(decoded_info.position_max, page.extent + 3, sizeof(float) * 3u) == 0;
	for (int band = 0; band < 3; ++band) {
		matches = matches && decoded_info.sh_bits[band] == codec_params.sh_bits[band];
	}
	if (!matches) {
		return fail(ERR_FILE_CORRUPT, "gsq_page_mismatch", r_error);
	}
	gs_hlod::TiledBakeChunk output;
	if (!gs_hlod::fallible_resize(output.gaussians, page.chunk.splat_count, "gs_auto_tree_source decoded gaussians") ||
			!gs_hlod::fallible_resize(output.sh_high_order, uint64_t(page.chunk.splat_count) * info.sh_high_order_count, "gs_auto_tree_source decoded SH")) {
		return fail(ERR_OUT_OF_MEMORY, "gsq_decoded_allocation_failed", r_error);
	}
	Error decoded;
	{
		gs_gsq::DecodeContext decoder; // Owns its ZSTD_DCtx and scratch for this call only.
		decoded = decoder.decode_range(stored.ptr(), page.stored_bytes, 0, page.chunk.splat_count,
				output.gaussians.ptr(), output.sh_high_order.is_empty() ? nullptr : output.sh_high_order.ptr(), reason, false);
	}
	stored.reset();
	if (decoded != OK) {
		return fail(decoded == ERR_OUT_OF_MEMORY ? decoded : ERR_FILE_CORRUPT, reason, r_error);
	}
	uint8_t digest[gs_gsq::kDigestBytes];
	gs_gsq::decoded_digest(output.gaussians.ptr(), output.sh_high_order.is_empty() ? nullptr : output.sh_high_order.ptr(),
			page.chunk.splat_count, sh_degree, digest, codec_params.codec_id);
	{
		MutexLock lock(stats_mutex);
		++stats.pages_decoded;
		++stats.pages_decoded_digest_checked;
	}
	if (std::memcmp(digest, page.decoded_digest, gs_gsq::kDigestBytes) != 0) {
		return fail(ERR_FILE_CORRUPT, "gsq_decoded_digest_mismatch", r_error);
	}
	const Vector3 upper = page.chunk.centre_bounds.get_end();
	for (const Gaussian &gaussian : output.gaussians) {
		for (int axis = 0; axis < 3; ++axis) {
			if (!(gaussian.position[axis] >= page.chunk.centre_bounds.position[axis] && gaussian.position[axis] <= upper[axis])) {
				return fail(ERR_FILE_CORRUPT, "gsq_decoded_extent_mismatch", r_error);
			}
		}
	}
	r_chunk = std::move(output);
	if (r_error) {
		*r_error = String();
	}
	return OK;
}

namespace {

// The whole-payload pass in open() and every read allocate one run; FileAccess and the
// digest context need little besides. Generous, and per concurrent read.
constexpr uint64_t kRawReadScratchBytes = 1024u * 1024u;
// Validation slice for the chunk table, which is only range-checked.
constexpr uint32_t kChunkTableSlice = 1024u;

bool range_fits(uint64_t p_offset, uint64_t p_bytes, uint64_t p_header_bytes, uint64_t p_file_bytes) {
	return p_offset >= p_header_bytes && p_offset <= p_file_bytes && p_bytes <= p_file_bytes - p_offset;
}

bool float_bits_finite(const Vector3 &p_value) {
	// std::isfinite may be folded away under fast-math; the exponent bits are not.
	for (int axis = 0; axis < 3; ++axis) {
		const float value = float(p_value[axis]);
		uint32_t bits;
		std::memcpy(&bits, &value, sizeof(bits));
		if ((bits & 0x7f800000u) == 0x7f800000u) {
			return false;
		}
	}
	return true;
}

Vector3 read_vector3(const Ref<FileAccess> &p_file) {
	Vector3 value;
	for (int axis = 0; axis < 3; ++axis) {
		value[axis] = p_file->get_float();
	}
	return value;
}

} // namespace

RawV3AutoTreeSource::RawV3AutoTreeSource() = default;
RawV3AutoTreeSource::~RawV3AutoTreeSource() = default;

Error RawV3AutoTreeSource::open(const String &p_path, String *r_error, uint64_t p_max_ram_bytes, uint64_t p_deadline_usec) {
	reset_common(r_error);
	runs.reset();
	payload.unref();
	payload_bytes = 0;
	gaussian_offset = 0;
	layout_version = 0;

	Error error = OK;
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ, &error);
	if (file.is_null()) {
		return fail(error == OK ? ERR_FILE_CANT_OPEN : error, "v3_input_open_failed", r_error);
	}
	const uint64_t length = file->get_length();
	if (length < gs_world_format::kPrefixBytes) {
		return fail(ERR_FILE_CORRUPT, "v3_truncated: header", r_error);
	}
	const uint32_t magic = file->get_32();
	const uint32_t version = file->get_32();
	const uint32_t flags = file->get_32();
	if (magic != gs_world_format::kMagic || version != gs_world_format::kVersion ||
			(flags & ~(gs_world_format::kPlainFlags & ~gs_world_format::kFlagCompressed)) != 0u) {
		return fail(ERR_UNAVAILABLE, "input_requires_uncompressed_plain_v3", r_error);
	}
	gs_hlod::TiledBakeSourceInfo source_info;
	source_info.splat_count = file->get_32();
	const uint32_t degree = file->get_32();
	source_info.sh_first_order_count = file->get_32();
	source_info.sh_high_order_count = file->get_32();
	const Vector3 bounds_position = read_vector3(file);
	const Vector3 bounds_size = read_vector3(file);
	const uint32_t table_count = file->get_32();
	const uint64_t payload_offset = file->get_64();
	const uint64_t sh_offset = file->get_64();
	const uint64_t table_offset = file->get_64();
	const uint64_t indices_offset = file->get_64();
	const uint64_t metadata_offset = file->get_64();
	const uint64_t metadata_bytes = file->get_64();
	const uint32_t layout = file->get_32();
	const uint32_t reserved_word = file->get_32();
	if (file->get_error() != OK) {
		return fail(ERR_FILE_CORRUPT, "v3_truncated: header", r_error);
	}
	if (!gaussian_persisted_layout_supported(layout)) {
		return fail(ERR_FILE_UNRECOGNIZED, "v3_gaussian_layout_unsupported", r_error);
	}
	// The plain loader's header rules (gaussian_splat_world_io.cpp). It caps the SH
	// degree at 4 and the first-order slots at 3 and takes any high-order count.
	const uint32_t high = source_info.sh_high_order_count;
	if (degree > 4u || source_info.sh_first_order_count > 3u || reserved_word != 0u ||
			(high > 0u && (flags & gs_world_format::kFlagHasHighSh) == 0u) ||
			!float_bits_finite(bounds_position) || !float_bits_finite(bounds_size) ||
			bounds_size.x < 0 || bounds_size.y < 0 || bounds_size.z < 0) {
		return fail(ERR_FILE_CORRUPT, "v3_header_invalid", r_error);
	}
	if (source_info.splat_count == 0u) {
		return fail(ERR_INVALID_DATA, "v3_input_empty", r_error);
	}
	const uint64_t count = source_info.splat_count;
	const uint64_t sh_stride = uint64_t(high) * sizeof(Vector3);
	const uint64_t header_bytes = gs_world_format::kPrefixBytes;
	// A cut file fails here, not at the first missing run: every declared section
	// must lie inside the file. count < 2^32 and sh_stride < 2^36, so the product
	// can overflow only past the file length, which the division rejects first.
	if (!range_fits(payload_offset, count * sizeof(Gaussian), header_bytes, length)) {
		return fail(ERR_FILE_CORRUPT, "v3_truncated: gaussians", r_error);
	}
	if (high > 0u && (sh_stride > length / count || !range_fits(sh_offset, count * sh_stride, header_bytes, length))) {
		return fail(ERR_FILE_CORRUPT, "v3_truncated: sh", r_error);
	}
	const bool has_metadata = (flags & gs_world_format::kFlagHasMetadata) != 0u && metadata_bytes > 0u;
	if (has_metadata && !range_fits(metadata_offset, metadata_bytes, header_bytes, length)) {
		return fail(ERR_FILE_CORRUPT, "v3_truncated: metadata", r_error);
	}

	// Admit everything open() and the bake keep before allocating any of it: the run
	// directory (twice, for growth and the allocation probe), one run's data with its
	// probe, and the parsed metadata with GsqAutoTreeSource's expansion allowance.
	// A run holds fewer splats when the SH count would otherwise overflow the
	// 32-bit element count of one capture.
	const uint32_t run_splats = high > 0u ? MIN(kRunSplats, MAX(1u, uint32_t(UINT32_MAX / 2u) / high)) : kRunSplats;
	const uint32_t run_count = uint32_t((count + run_splats - 1u) / run_splats);
	const uint64_t run_bytes = MIN(count, uint64_t(run_splats)) * (sizeof(Gaussian) + sh_stride);
	const uint64_t retained_bytes = uint64_t(run_count) * sizeof(Run) * 2u +
			uint64_t(p_path.length() + 1) * sizeof(char32_t) * 2u + sizeof(*this) + kRawReadScratchBytes;
	uint64_t open_bytes = retained_bytes + 2u * run_bytes + uint64_t(kChunkTableSlice) * gs_world_format::kChunkRecordBytes;
	if (has_metadata) {
		if (metadata_bytes > (UINT64_MAX - open_bytes) / 128u) {
			return fail(ERR_OUT_OF_MEMORY, "v3_directory_ram_limit", r_error);
		}
		open_bytes += metadata_bytes * 128u;
	}
	if (open_bytes > p_max_ram_bytes) {
		return fail(ERR_OUT_OF_MEMORY, "v3_directory_ram_limit", r_error);
	}
	open_peak_reserved_bytes = open_bytes;

	if ((flags & gs_world_format::kFlagHasChunks) != 0u && table_count > 0u) {
		const uint64_t table_bytes = uint64_t(table_count) * gs_world_format::kChunkRecordBytes;
		if (!range_fits(table_offset, table_bytes, header_bytes, length)) {
			return fail(ERR_FILE_CORRUPT, "v3_truncated: chunk_table", r_error);
		}
		LocalVector<uint8_t> slice;
		if (!gs_hlod::fallible_resize(slice, uint64_t(MIN(table_count, kChunkTableSlice)) * gs_world_format::kChunkRecordBytes, "gs_auto_tree_source v3 chunk table")) {
			return fail(ERR_OUT_OF_MEMORY, "v3_directory_allocation_failed", r_error);
		}
		uint64_t index_end = 0;
		file->seek(table_offset);
		for (uint32_t done = 0; done < table_count;) {
			const uint32_t batch = MIN(kChunkTableSlice, table_count - done);
			const uint64_t bytes = uint64_t(batch) * gs_world_format::kChunkRecordBytes;
			if (file->get_buffer(slice.ptr(), bytes) != bytes) {
				return fail(ERR_FILE_CORRUPT, "v3_truncated: chunk_table", r_error);
			}
			for (uint32_t i = 0; i < batch; ++i) {
				const uint8_t *record = slice.ptr() + uint64_t(i) * gs_world_format::kChunkRecordBytes;
				uint64_t first;
				uint32_t indices;
				std::memcpy(&first, record + 40u, sizeof(first));
				std::memcpy(&indices, record + 48u, sizeof(indices));
				if (first > UINT64_MAX / sizeof(uint32_t) - indices) {
					return fail(ERR_FILE_CORRUPT, "v3_chunk_table_invalid", r_error);
				}
				index_end = MAX(index_end, first + indices);
			}
			done += batch;
		}
		if (index_end > 0u && !range_fits(indices_offset, index_end * sizeof(uint32_t), header_bytes, length)) {
			return fail(ERR_FILE_CORRUPT, "v3_truncated: chunk_indices", r_error);
		}
	}

	Dictionary kept;
	if (has_metadata) {
		if (metadata_bytes > uint64_t(INT32_MAX)) {
			return fail(ERR_FILE_CORRUPT, "v3_metadata_invalid", r_error);
		}
		LocalVector<uint8_t> text;
		if (!gs_hlod::fallible_resize(text, metadata_bytes, "gs_auto_tree_source v3 metadata")) {
			return fail(ERR_OUT_OF_MEMORY, "v3_directory_allocation_failed", r_error);
		}
		file->seek(metadata_offset);
		if (file->get_buffer(text.ptr(), metadata_bytes) != metadata_bytes) {
			return fail(ERR_FILE_CORRUPT, "v3_truncated: metadata", r_error);
		}
		const Variant parsed = JSON::parse_string(String::utf8(reinterpret_cast<const char *>(text.ptr()), int(metadata_bytes)));
		if (parsed.get_type() != Variant::DICTIONARY) {
			// The runtime loader drops unreadable metadata; a bake would then lose the
			// world's regions for good, so it refuses instead.
			return fail(ERR_FILE_CORRUPT, "v3_metadata_invalid", r_error);
		}
		kept = forwarded_metadata(parsed);
	}
	file.unref();

	file_path = p_path;
	file_bytes = length;
	info = source_info;
	info.chunk_count = run_count;
	gaussian_offset = payload_offset;
	layout_version = layout;
	payload_bytes = count * (sizeof(Gaussian) + sh_stride);
	payload.instantiate();
	payload->configure(p_path, payload_offset, high > 0u ? sh_offset : 0u, source_info.splat_count, degree,
			source_info.sh_first_order_count, high, AABB(bounds_position, bounds_size), layout);

	LocalVector<Run> directory;
	if (!gs_hlod::fallible_resize(directory, run_count, "gs_auto_tree_source v3 runs")) {
		return fail(ERR_OUT_OF_MEMORY, "v3_directory_allocation_failed", r_error);
	}
	gs_hlod::TiledBakeChunk data;
	for (uint32_t r = 0; r < run_count; ++r) {
		if (OS::get_singleton()->get_ticks_usec() >= p_deadline_usec) {
			return fail(ERR_TIMEOUT, "deadline", r_error);
		}
		Run &run = directory[r];
		run.chunk.first_splat = r * run_splats;
		run.chunk.splat_count = MIN(run_splats, source_info.splat_count - run.chunk.first_splat);
		String reason;
		error = read_run(run.chunk.first_splat, run.chunk.splat_count, data, run.digest, reason);
		if (error != OK) {
			return fail(error, reason, r_error);
		}
		Vector3 lower = data.gaussians[0].position;
		Vector3 upper = lower;
		for (const Gaussian &gaussian : data.gaussians) {
			if (!float_bits_finite(gaussian.position)) {
				return fail(ERR_FILE_CORRUPT, "v3_position_not_finite", r_error);
			}
			lower = lower.min(gaussian.position);
			upper = upper.max(gaussian.position);
		}
		Vector3 size;
		for (int axis = 0; axis < 3; ++axis) {
			// The bake tests centres against position + size in real_t, which may round
			// below the true upper face. Widen until it does not.
			const double span = double(upper[axis]) - double(lower[axis]);
			if (!(span < double(std::numeric_limits<real_t>::max()) / 2.0)) {
				return fail(ERR_FILE_CORRUPT, "v3_position_range", r_error);
			}
			size[axis] = real_t(span);
			while (lower[axis] + size[axis] < upper[axis]) {
				size[axis] = std::nextafter(size[axis], std::numeric_limits<real_t>::infinity());
			}
		}
		run.chunk.centre_bounds = AABB(lower, size);
	}
	runs = std::move(directory);
	sh_degree = degree;
	mode_2d = (flags & gs_world_format::kFlagIs2D) != 0u;
	bounds = AABB(bounds_position, bounds_size);
	metadata = kept;
	reserved_bytes = retained_bytes + (kept.is_empty() ? 0u : metadata_bytes * 128u);
	decode_scratch_bytes = kRawReadScratchBytes;
	{
		MutexLock lock(stats_mutex);
		stats.page_count = run_count;
	}
	return OK;
}

// Fills r_chunk and the digest of its exact bytes. r_chunk keeps its capacity between
// calls, so a pass over the world allocates one run once.
Error RawV3AutoTreeSource::read_run(uint32_t p_first, uint32_t p_count, gs_hlod::TiledBakeChunk &r_chunk, uint8_t r_digest[32], String &r_reason) const {
	// The capture resizes without a failure path; give it the capacity first.
	if (!gs_hlod::fallible_resize(r_chunk.gaussians, p_count, "gs_auto_tree_source v3 gaussians") ||
			!gs_hlod::fallible_resize(r_chunk.sh_high_order, uint64_t(p_count) * info.sh_high_order_count, "gs_auto_tree_source v3 SH")) {
		r_reason = "v3_run_allocation_failed";
		return ERR_OUT_OF_MEMORY;
	}
	uint32_t first_order = 0;
	uint32_t high_order = 0;
	if (!payload->capture_chunk_snapshot(p_first, p_count, r_chunk.gaussians, r_chunk.sh_high_order, first_order, high_order)) {
		// The capture reports only success or failure. Find out which rule failed.
		Ref<FileAccess> file = FileAccess::open(file_path, FileAccess::READ);
		if (file.is_null()) {
			r_reason = "v3_input_open_failed";
			return ERR_FILE_CANT_READ;
		}
		if (file->get_length() != file_bytes) {
			r_reason = "v3_input_changed: size";
			return ERR_FILE_CORRUPT;
		}
		const uint64_t bytes = uint64_t(p_count) * sizeof(Gaussian);
		r_chunk.gaussians.resize(p_count);
		file->seek(gaussian_offset + uint64_t(p_first) * sizeof(Gaussian));
		String payload_reason;
		if (file->get_buffer(reinterpret_cast<uint8_t *>(r_chunk.gaussians.ptr()), bytes) == bytes &&
				!gaussian_prepare_persisted_payload(r_chunk.gaussians.ptr(), p_count, layout_version, &payload_reason)) {
			r_reason = "v3_payload_invalid: " + payload_reason;
			return ERR_FILE_CORRUPT;
		}
		r_reason = "v3_read_failed";
		return ERR_FILE_CANT_READ;
	}
	if (r_chunk.gaussians.size() != p_count || high_order != info.sh_high_order_count ||
			r_chunk.sh_high_order.size() != uint64_t(p_count) * info.sh_high_order_count) {
		r_reason = "v3_read_failed";
		return ERR_FILE_CANT_READ;
	}
	CryptoCore::SHA256Context hash;
	hash.start();
	hash.update(reinterpret_cast<const uint8_t *>(r_chunk.gaussians.ptr()), size_t(p_count) * sizeof(Gaussian));
	if (!r_chunk.sh_high_order.is_empty()) {
		hash.update(reinterpret_cast<const uint8_t *>(r_chunk.sh_high_order.ptr()), size_t(r_chunk.sh_high_order.size()) * sizeof(Vector3));
	}
	hash.finish(r_digest);
	return OK;
}

Error RawV3AutoTreeSource::get_chunk_info(uint32_t p_chunk, gs_hlod::TiledBakeChunkInfo &r_info, String *r_error) const {
	r_info = {};
	if (p_chunk >= runs.size()) {
		return fail(ERR_INVALID_PARAMETER, "v3_chunk_out_of_range", r_error);
	}
	r_info = runs[p_chunk].chunk;
	if (r_error) {
		*r_error = String();
	}
	return OK;
}

Error RawV3AutoTreeSource::read_chunk(uint32_t p_chunk, gs_hlod::TiledBakeChunk &r_chunk, String *r_error) const {
	r_chunk = {};
	if (p_chunk >= runs.size()) {
		return fail(ERR_INVALID_PARAMETER, "v3_chunk_out_of_range", r_error);
	}
	const Run &run = runs[p_chunk];
	gs_hlod::TiledBakeChunk output;
	uint8_t digest[32];
	String reason;
	const Error error = read_run(run.chunk.first_splat, run.chunk.splat_count, output, digest, reason);
	if (error != OK) {
		return fail(error, reason, r_error);
	}
	const bool matches = std::memcmp(digest, run.digest, sizeof(digest)) == 0;
	{
		MutexLock lock(stats_mutex);
		++stats.pages_decoded;
		++stats.pages_decoded_digest_checked;
	}
	if (!matches) {
		return fail(ERR_FILE_CORRUPT, "v3_input_changed: content", r_error);
	}
	r_chunk = std::move(output);
	if (r_error) {
		*r_error = String();
	}
	return OK;
}

uint64_t RawV3AutoTreeSource::get_bytes_read() const {
	return payload.is_valid() ? payload->get_bytes_read() : 0u;
}

void RawV3AutoTreeSource::add_report_fields(Dictionary &r_report) const {
	r_report["source_format"] = "plain_v3_uncompressed";
	r_report["source_payload_bytes"] = int64_t(payload_bytes);
	r_report["source_bytes_read"] = int64_t(get_bytes_read());
}

std::unique_ptr<AutoTreeSource> open_auto_tree_source(const String &p_path, Error &r_result, String *r_error,
		uint64_t p_max_ram_bytes, uint64_t p_deadline_usec) {
	const auto refuse = [&](Error p_error, const char *p_reason) {
		r_result = p_error;
		if (r_error) {
			*r_error = p_reason;
		}
		return std::unique_ptr<AutoTreeSource>();
	};
	uint32_t version = 0;
	uint32_t flags = 0;
	{
		Error error = OK;
		Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ, &error);
		if (file.is_null()) {
			return refuse(error == OK ? ERR_FILE_CANT_OPEN : error, "input_open_failed");
		}
		if (file->get_length() < 12u) {
			return refuse(ERR_FILE_CORRUPT, "input_truncated_header");
		}
		if (file->get_32() != gs_world_format::kMagic) {
			return refuse(ERR_FILE_UNRECOGNIZED, "input_not_gsplatworld");
		}
		version = file->get_32();
		flags = file->get_32();
	}
	if (version == gs_world_paged::kVersion) {
		return refuse(ERR_UNAVAILABLE, "input_already_has_tree");
	}
	if (version == gs_world_format::kVersionV1) {
		return refuse(ERR_UNAVAILABLE, "input_v1_unsupported");
	}
	if (version != gs_world_format::kVersionV2 && version != gs_world_format::kVersion) {
		return refuse(ERR_UNAVAILABLE, "input_version_unsupported");
	}
	if ((flags & gs_world_format::kFlagHasHlod) != 0u) {
		return refuse(ERR_UNAVAILABLE, "input_already_has_tree");
	}
	if (version == gs_world_format::kVersionV2) {
		// Released v2 always has a tree; v2 without one is the prototype that the
		// loader refuses as well.
		return refuse(ERR_UNAVAILABLE, "input_v2_prototype_unsupported");
	}
	if ((flags & gs_world_format::kFlagPagedChunks) != 0u) {
		std::unique_ptr<GsqAutoTreeSource> source = std::make_unique<GsqAutoTreeSource>();
		r_result = source->open(p_path, r_error, p_max_ram_bytes);
		return source;
	}
	if ((flags & ~gs_world_format::kPlainFlags) != 0u) {
		return refuse(ERR_UNAVAILABLE, "input_flags_unsupported");
	}
	if ((flags & gs_world_format::kFlagCompressed) != 0u) {
		return refuse(ERR_UNAVAILABLE, "input_compressed_unsupported");
	}
	std::unique_ptr<RawV3AutoTreeSource> source = std::make_unique<RawV3AutoTreeSource>();
	r_result = source->open(p_path, r_error, p_max_ram_bytes, p_deadline_usec);
	return source;
}
