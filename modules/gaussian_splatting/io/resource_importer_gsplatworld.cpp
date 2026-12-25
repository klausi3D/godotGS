#include "resource_importer_gsplatworld.h"

#ifdef TOOLS_ENABLED

#include "core/config/project_settings.h"
#include "core/error/error_macros.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/io/resource_loader.h"
#include "core/os/mutex.h"
#include "core/os/os.h"
#include "core/templates/hash_set.h"
#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_hlod_auto_tree.h"
#include "../lod/hlod_world_route_check.h"
#include "../core/gaussian_splat_world.h"
#include "../core/streaming_chunk_payload_source.h"
#include "../logger/gs_logger.h"
#include "gaussian_splat_world_io.h"
#include "gaussian_splat_world_format.h"
#include "gaussian_splat_world_paged.h"
#include "gs_atomic_file_writer.h"
#include "gs_world_rewrite.h"
#include "gs_world_writer.h"
#include "gsq/gsq_codec.h"
#include <cstdint>
#include <cstring>

#ifdef WINDOWS_ENABLED
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#undef ERROR // gs_logger::Level::ERROR
#endif

namespace {

static bool _range_in_file(uint64_t p_offset, uint64_t p_size, uint64_t p_file_size) {
	if (p_offset > p_file_size) {
		return false;
	}
	return p_size <= (p_file_size - p_offset);
}

static bool _checked_mul_u64(uint64_t p_a, uint64_t p_b, uint64_t &r_result) {
	if (p_a != 0u && p_b > (UINT64_MAX / p_a)) {
		return false;
	}
	r_result = p_a * p_b;
	return true;
}

struct GSplatWorldHeaderInfo {
	uint32_t version = 0;
	bool has_hlod = false;
	bool paged_chunks = false; // plain v3 bit 7 (BV-C5a)
	bool paged_v4 = false; // a V4 paged HLOD package (#1549); its counts come from the loaded world, not this header
	bool compressed = false;
	bool resident_payload = false;
	uint32_t splat_count = 0;
	uint32_t chunk_count = 0;
	uint32_t sh_degree = 0;
	uint32_t sh_first_order = 0;
	uint32_t sh_high_order = 0;
	uint64_t metadata_offset = 0;
	uint64_t metadata_size = 0; // 0 without the metadata flag
	float gsq_position_step = 0.0f; // paged_chunks only: the parameter the source was encoded with
};

static bool _same_page_constants(const Gaussian &p_a, const Gaussian &p_b) { // constants_match() in io/gsq/gsq_codec.cpp
	const auto same = [](float p_x, float p_y) { return memcmp(&p_x, &p_y, sizeof(float)) == 0; };
	return same(p_a.area, p_b.area) && same(p_a.sh_dc.a, p_b.sh_dc.a) && same(p_a.stroke_age, p_b.stroke_age) && same(p_a.brush_axes.x, p_b.brush_axes.x) &&
			same(p_a.brush_axes.y, p_b.brush_axes.y) && p_a.painterly_meta == p_b.painterly_meta && p_a.render_meta == p_b.render_meta;
}

// Whether all pages of a GSQ source have the same constants: area, alpha, brush values, palette and colour encoding are stored once
// per page. A plain world is cut into pages where they change. A package has one page per tree node, so there they must not
// change at all, or the codec refuses the node after a long build (gsq_heterogeneous_field). Reads the page headers only. A page
// that cannot be read is left to the builder, which says what is wrong with it.
static bool _gsq_constants_are_uniform(const String &p_source_file) {
	const Ref<FileAccess> file = FileAccess::open(p_source_file, FileAccess::READ);
	if (file.is_null()) {
		return true;
	}
	file->seek(gs_world_format::kPrefixBytes + 16u);
	const uint32_t page_count = file->get_32();
	file->get_32(); // alignment
	const uint64_t table = file->get_64();
	gs_gsq::PageInfo first;
	for (uint32_t i = 0; i < page_count; ++i) {
		file->seek(table + uint64_t(i) * gs_world_format::kPagedPageRecordBytes);
		const uint64_t offset = file->get_64();
		const uint32_t stored = file->get_32();
		uint8_t header[gs_gsq::kPageHeaderBytes];
		file->seek(offset);
		gs_gsq::PageInfo page;
		String reason;
		if (file->get_buffer(header, sizeof(header)) != sizeof(header) || gs_gsq::parse_page_header(header, stored, page, reason) != OK) {
			return true;
		}
		if (i == 0u) {
			first = page;
		} else if (!_same_page_constants(first.constants, page.constants)) {
			return false;
		}
	}
	return true;
}

// The extension of a GSQ source has the parameters it was encoded with: the codec id, three SH bits, the opacity bits, and this.
static float _read_gsq_position_step(const Ref<FileAccess> &p_file, uint64_t p_extension_offset) {
	p_file->seek(p_extension_offset + sizeof(uint32_t) + 4u);
	return p_file->get_float();
}

static Error _validate_gsplatworld_header(const String &p_source_file, GSplatWorldHeaderInfo *r_info = nullptr) {
	constexpr uint32_t world_magic = 0x57505347u; // 'GSPW' little-endian.
	constexpr uint32_t max_sh_degree = 4u;
	constexpr uint32_t max_sh_first_order = 3u;
	constexpr uint32_t flag_has_metadata = 1u << 0u;
	constexpr uint32_t flag_has_chunks = 1u << 2u;
	constexpr uint32_t flag_has_high_sh = 1u << 3u;
	constexpr uint32_t flag_compressed = 1u << 4u;
	constexpr uint32_t flag_resident_payload = 1u << 5u;
	constexpr uint64_t header_size_bytes_v1 = 104u;
	constexpr uint32_t flag_has_hlod = gs_world_format::kFlagHasHlod;
	constexpr uint64_t chunk_record_size_bytes = 56u;
	// Compressed-payload cap = the gzip decompression limit (INT32_MAX). KEEP IN
	// SYNC with the loader's kMaxCompressedGaussianBytes in
	// io/gaussian_splat_world_io.cpp. A compressed world larger than this can never
	// decompress, so rejecting it lets the editor import fail cleanly instead of the
	// loader aborting on a doomed multi-GiB resize. Rationale is documented there.
	constexpr uint64_t max_compressed_gaussian_bytes = INT32_MAX;

	Error open_err = OK;
	Ref<FileAccess> file = FileAccess::open(p_source_file, FileAccess::READ, &open_err);
	if (file.is_null()) {
		return open_err != OK ? open_err : ERR_CANT_OPEN;
	}

	const uint64_t file_size = file->get_length();
	if (file_size < header_size_bytes_v1) {
		return ERR_FILE_CORRUPT;
	}

	const uint32_t magic = file->get_32();
	if (magic != world_magic) {
		return ERR_FILE_UNRECOGNIZED;
	}

	const uint32_t version = file->get_32();
	if (version == gs_world_paged::kVersion) {
		// #1549: a V4 paged package. It has its own strict reader (io/gaussian_splat_world_paged.cpp), and the v1-v3 header
		// selector refuses it by design, so it is not read here: import() runs that reader on the source and the output
		// before accepting either, and a damaged package fails there with its own reason. The package is copied unchanged.
		if (r_info) {
			r_info->version = version;
			r_info->has_hlod = true;
			r_info->paged_v4 = true;
		}
		return OK;
	}
	const uint32_t flags = file->get_32();
	gs_world_format::HeaderLayout header;
	const Error header_error = gs_world_format::select_header(version, flags, file_size, header);
	if (header_error != OK) {
		if (version == gs_world_format::kVersionV2 && (flags & flag_has_hlod) == 0u) {
			ERR_PRINT(vformat("Refusing plain-v2 prototype %s. Re-export the world from its source with this build.", p_source_file));
		}
		return header_error;
	}
	const uint32_t splat_count = file->get_32();

	const uint32_t sh_degree = file->get_32();
	if (sh_degree > max_sh_degree) {
		return ERR_FILE_CORRUPT;
	}

	const uint32_t sh_first_order = file->get_32();
	const uint32_t sh_high_order = file->get_32();
	// Mirror the loader: cap sh_first_order at the on-disk struct slot count
	// (the saver clamps to 3 too). Do not cap sh_high_order with a magnitude
	// limit — set_gaussian_payload accepts arbitrary counts and the saver
	// writes them verbatim, so a hard cap rejects valid round-trip files.
	// Structural safety is provided by the SH payload range/multiply checks
	// further down.
	if (sh_first_order > max_sh_first_order) {
		return ERR_FILE_CORRUPT;
	}

	file->seek(file->get_position() + 12u); // bounds_pos
	file->seek(file->get_position() + 12u); // bounds_size

	const uint32_t chunk_count = file->get_32();
	const uint64_t gaussian_offset = file->get_64();
	const uint64_t sh_offset = file->get_64();
	const uint64_t chunk_table_offset = file->get_64();
	const uint64_t indices_offset = file->get_64();
	const uint64_t metadata_offset = file->get_64();
	const uint64_t metadata_size = file->get_64();

	// Mirror the loader (#1172): the raw Gaussian payload must have been written
	// with this build's struct layout.
	const uint32_t recorded_layout = header.has_layout_word ? file->get_32() : GAUSSIAN_STRUCT_LAYOUT_VERSION_UNRECORDED;
	if (!gaussian_persisted_layout_supported(recorded_layout)) {
		ERR_PRINT(vformat("Refusing to import %s: its splats were written with Gaussian struct layout %d, but this build reads layout %d. Re-export the world from its source with this build.",
				p_source_file, recorded_layout, GAUSSIAN_STRUCT_LAYOUT_VERSION));
		return ERR_FILE_UNRECOGNIZED;
	}

	if (header.has_layout_word && file->get_32() != 0u) {
		return ERR_FILE_CORRUPT;
	}
	if (gaussian_offset < header.header_bytes || gaussian_offset > file_size || (splat_count > 0u && gaussian_offset == file_size)) {
		return ERR_FILE_CORRUPT;
	}
	if (header.has_hlod || header.has_paged_chunks) {
		// The HLOD sections (interior payload, node tables) and the paged GSQ directory (bit 7) are
		// validated by the loader, which import() runs on the source and output before accepting
		// either; only record what import() needs.
		if (r_info) {
			r_info->version = version;
			r_info->has_hlod = header.has_hlod;
			r_info->paged_chunks = header.has_paged_chunks;
			r_info->gsq_position_step = header.has_paged_chunks ? _read_gsq_position_step(file, header.prefix_bytes) : 0.0f;
			r_info->compressed = (flags & flag_compressed) != 0u;
			r_info->resident_payload = (flags & flag_resident_payload) != 0u;
			r_info->splat_count = splat_count;
			r_info->chunk_count = chunk_count;
			r_info->sh_degree = sh_degree;
			r_info->sh_first_order = sh_first_order;
			r_info->sh_high_order = sh_high_order;
			r_info->metadata_offset = metadata_offset;
			r_info->metadata_size = (flags & flag_has_metadata) != 0u ? metadata_size : 0u;
		}
		return OK;
	}

	uint64_t gaussian_bytes = 0u;
	if (!_checked_mul_u64(uint64_t(splat_count), sizeof(Gaussian), gaussian_bytes)) {
		return ERR_FILE_CORRUPT;
	}
	if ((flags & flag_compressed) != 0u) {
		if (!_range_in_file(gaussian_offset, sizeof(uint64_t), file_size)) {
			return ERR_FILE_CORRUPT;
		}
		file->seek(gaussian_offset);
		const uint64_t compressed_size = file->get_64();
		if (!_range_in_file(gaussian_offset + sizeof(uint64_t), compressed_size, file_size)) {
			return ERR_FILE_CORRUPT;
		}
		// Bound the decompressed payload the loader would materialize (mirrors the
		// loader's compressed-path guard): reject a payload too large to ever
		// decompress rather than letting the loader abort on resize.
		if (gaussian_bytes > max_compressed_gaussian_bytes) {
			return ERR_FILE_CORRUPT;
		}
	} else {
		if (!_range_in_file(gaussian_offset, gaussian_bytes, file_size)) {
			return ERR_FILE_CORRUPT;
		}
	}

	if ((flags & flag_has_high_sh) != 0u && sh_high_order > 0u) {
		uint64_t sh_count = 0u;
		if (!_checked_mul_u64(uint64_t(splat_count), uint64_t(sh_high_order), sh_count)) {
			return ERR_FILE_CORRUPT;
		}
		uint64_t sh_bytes = 0u;
		if (!_checked_mul_u64(sh_count, sizeof(Vector3), sh_bytes)) {
			return ERR_FILE_CORRUPT;
		}
		if ((sh_bytes > 0u && sh_offset < header.header_bytes) || !_range_in_file(sh_offset, sh_bytes, file_size)) {
			return ERR_FILE_CORRUPT;
		}
	}

	if ((flags & flag_has_chunks) != 0u && chunk_count > 0u) {
		if (chunk_count > (UINT64_MAX / chunk_record_size_bytes)) {
			return ERR_FILE_CORRUPT;
		}
		const uint64_t chunk_table_size = uint64_t(chunk_count) * chunk_record_size_bytes;
		if (chunk_table_offset < header.header_bytes || !_range_in_file(chunk_table_offset, chunk_table_size, file_size)) {
			return ERR_FILE_CORRUPT;
		}
		if (indices_offset < header.header_bytes || indices_offset >= file_size) {
			return ERR_FILE_CORRUPT;
		}
	}

	if ((flags & flag_has_metadata) != 0u && metadata_size > 0u) {
		if (metadata_offset < header.header_bytes || !_range_in_file(metadata_offset, metadata_size, file_size)) {
			return ERR_FILE_CORRUPT;
		}
	}

	if (r_info) {
		r_info->version = version;
		r_info->has_hlod = header.has_hlod;
		r_info->compressed = (flags & flag_compressed) != 0u;
		r_info->resident_payload = (flags & flag_resident_payload) != 0u;
		r_info->splat_count = splat_count;
		r_info->chunk_count = chunk_count;
		r_info->sh_degree = sh_degree;
		r_info->sh_first_order = sh_first_order;
		r_info->sh_high_order = sh_high_order;
		r_info->metadata_offset = metadata_offset;
		r_info->metadata_size = (flags & flag_has_metadata) != 0u ? metadata_size : 0u;
	}

	return OK;
}

#ifdef TESTS_ENABLED
static Error copy_error_for_test = OK;
#endif

static Error _copy_binary_file(const String &p_source_file, const String &p_dest_file) {
#ifdef TESTS_ENABLED
	if (copy_error_for_test != OK) {
		return copy_error_for_test;
	}
#endif
	Error read_err = OK;
	Ref<FileAccess> src = FileAccess::open(p_source_file, FileAccess::READ, &read_err);
	if (src.is_null()) {
		return read_err != OK ? read_err : ERR_CANT_OPEN;
	}

	// #714: an atomic replace needs delete access to the destination, which Windows
	// does not grant while a FileAccess handle is open on it (file_access_windows.cpp
	// opens with _SH_DENYNO / _SH_DENYWR / _SH_DENYRW -- none share delete). A world
	// that is currently streaming caches read handles to exactly this file, so both
	// MoveFileExW and the backup-swap fallback would fail with a sharing violation
	// where the old truncating write used to succeed.
	//
	// The guard is created by the helper immediately before the RENAME, not here:
	// quiescing readers across the whole copy would stall streaming for the size of
	// the file, while the rename is a metadata operation. For its lifetime the guard
	// sets each matching source's lock-free `suspend_opens` flag (so no reader can
	// reopen the destination in the gap -- which is what made a release-then-copy
	// approach intermittent under continuous streaming) and waits for reads already
	// in flight to release their handles. It does NOT hold file_mutex across that
	// wait: an in-flight read needs that mutex to finish, so holding it would block
	// the very reads being drained.
	//
	// If that wait expires with a read still holding the file open, the helper
	// refuses the replace and returns ERR_BUSY rather than attempting a rename that
	// cannot succeed; see the ERR_BUSY branch at the call site.
	//
	// Route the destination write through the crash-atomic helper (temp sibling ->
	// atomic replace-over-existing), exactly like every other final-output saver
	// (gaussian_splat_world_io / gaussian_scene_serializer / incremental_saver).
	// A plain FileAccess::WRITE truncates the destination the instant it is opened,
	// so a crash or write error mid-copy would destroy any pre-existing generated
	// output. gs_atomic_file_write streams the copy into a temp file and only moves
	// it into place once the whole copy has succeeded and closed, so an interrupted
	// copy leaves the prior good file byte-intact (see #714). The source stream is
	// captured by reference; the writer never retains the destination Ref.
	return gs_atomic_file_write(p_dest_file, [&src](const Ref<FileAccess> &dst) -> Error {
		const uint64_t file_size = src->get_length();
		constexpr uint64_t chunk_size = 1024 * 1024; // 1 MiB
		PackedByteArray buffer;
		// #798 exclusion rule 2: chunk_size is a compile-time constant that does not scale
		// with the file, so this is not a data-driven allocation. It also fails safely: a
		// failed resize leaves buffer_ptr null, and get_buffer() null-guards
		// (ERR_FAIL_COND_V(!p_dst && p_length > 0, -1)) -- and unlike most call sites this
		// one CHECKS the return via `read != to_read`, so the copy aborts before
		// store_buffer() ever sees the null (it would be reported as ERR_FILE_CORRUPT).
		buffer.resize(chunk_size);
		uint8_t *buffer_ptr = buffer.ptrw();

		while (src->get_position() < file_size) {
			const uint64_t remaining = file_size - src->get_position();
			const uint64_t to_read = remaining < chunk_size ? remaining : chunk_size;
			const uint64_t read = src->get_buffer(buffer_ptr, to_read);
			if (read != to_read) {
				return ERR_FILE_CORRUPT;
			}
			if (!dst->store_buffer(buffer_ptr, to_read)) {
				const Error dst_err = dst->get_error();
				return dst_err != OK ? dst_err : ERR_FILE_CANT_WRITE;
			}
		}

		return OK;
	},
			[&p_dest_file]() {
				return StagedFileChunkPayloadSource::ScopedReaderSuspend(p_dest_file);
			});
}

// N1b (#1549), 2.2b: the paged V4 output.
//
// Two builders. Out of core: GaussianSplatHlodAutoTree::build() reads the source in runs or pages with a fixed RAM limit; it
// takes every plain v3 source, uncompressed or GSQ. In memory: the source is loaded and baked whole, which the route's
// 1 GiB CPU snapshot limit bounds (hlod_cpu_admission_limit); it takes what the out-of-core builder cannot read (a source
// with a tree, a compressed one, version 1) and small uncompressed sources (kPagedInMemoryPayloadBytes): both builders write
// the same bytes, and there it is several times faster.
//
// Both write into a private directory next to the destination. The package there is read back with the strict V4 reader
// before it replaces the destination in one rename (#714), so a failure - including a crash - leaves no half-written file.
// It does not leave a working import: Godot marks the import as failed, the world does not load, and the editor drops it from a
// scene that is saved then. So a source that cannot become a package is imported as an empty world that says why
// (_write_failed_import() below).
// Between the first reason and that of the rewritten file, in brackets.
static const char *const REWRITE_DID_NOT_HELP = "; writing it again as a plain world did not help (";

struct PagedBuild {
	bool out_of_core = false;
	String in_core_reason; // why the in-memory builder was chosen
	uint32_t island_splats = 0; // marked as islands; they are in the package, without the marks
	Error rewritten_error = OK; // of a source that was written again without success; the reason has its cause in brackets
	String tree_sha;
	Dictionary limits;
	gs_world_rewrite::PackageOptions package; // out of core
	String codec_reason; // of a GSQ source: why it is stored exactly, or why it is not
};

// Uncompressed sources with at most this much payload are built in memory. The peak is about four times the payload, and the
// size is well inside the 1 GiB snapshot limit (measured: 108 MB of SH degree 0 fit). It is 349,000 splats of SH degree 3.
constexpr uint64_t kPagedInMemoryPayloadBytes = uint64_t(96) << 20;
#ifdef TESTS_ENABLED
static uint64_t paged_in_memory_payload_bytes = kPagedInMemoryPayloadBytes;
#else
constexpr uint64_t paged_in_memory_payload_bytes = kPagedInMemoryPayloadBytes;
#endif

// One import at a time holds a source with more payload than that in memory. The editor imports on several threads, and each
// needs a multiple of the payload. Recursive, because it is held around code that this function does not know: a thread that
// waits for the WorkerThreadPool may start another import meanwhile. The loader, the bake and the V4 writer do not use the
// pool, so the threads that wait here cannot keep the holder from finishing.
static Mutex large_import_mutex;

class LargeImportTurn {
	bool held = false;

public:
	void take(uint64_t p_payload_bytes) {
		if (!held && p_payload_bytes > paged_in_memory_payload_bytes) {
			large_import_mutex.lock();
			held = true;
		}
	}
	void end() {
		if (held) {
			held = false;
			large_import_mutex.unlock();
		}
	}
	~LargeImportTurn() { end(); }
};

// A GSQ source is stored exactly while its package is at most this large. Exact packages are five to eight times as large as GSQ
// ones. 1 GiB is 2.8 million splats of SH degree 3: a world of that size may cost that much disk and export size. A larger one
// usually is GSQ because of its size, and is packed as GSQ again (_gsq_again_parameters()).
constexpr uint64_t kPagedLosslessGsqBytes = uint64_t(1) << 30;
#ifdef TESTS_ENABLED
static uint64_t paged_lossless_gsq_bytes = kPagedLosslessGsqBytes;
#else
constexpr uint64_t paged_lossless_gsq_bytes = kPagedLosslessGsqBytes;
#endif

static uint64_t _source_splat_bytes(const GSplatWorldHeaderInfo &p_info) {
	return sizeof(Gaussian) + uint64_t(p_info.sh_high_order) * sizeof(Vector3);
}

// The builder reserves 128 bytes for every byte of metadata in its source, for the parsed JSON.
constexpr uint64_t kSourceMetadataBytes = gs_world_rewrite::MAX_RAM_BYTES / 128u;
// With island ids, which are the only metadata that grows with the splats: more than 40 million marked splats. Parsed they need
// less than the 4 GiB a build may reserve.
constexpr uint64_t kMarkedSourceMetadataBytes = uint64_t(128) << 20;

// The world metadata of a plain v3 source, read without loading the world.
static Error _read_source_metadata(const String &p_source_file, const GSplatWorldHeaderInfo &p_info, Dictionary &r_metadata, String &r_reason) {
	if (p_info.metadata_size == 0u) {
		return OK;
	}
	const bool over = p_info.metadata_size > kSourceMetadataBytes;
	if (p_info.metadata_size > kMarkedSourceMetadataBytes) {
		r_reason = "limit_ram: paged_v4_source_metadata";
		return ERR_OUT_OF_MEMORY;
	}
	Ref<FileAccess> file = FileAccess::open(p_source_file, FileAccess::READ);
	if (file.is_null() || !_range_in_file(p_info.metadata_offset, p_info.metadata_size, file->get_length())) {
		r_reason = "paged_v4_source_metadata_unreadable";
		return ERR_FILE_CORRUPT;
	}
	file->seek(p_info.metadata_offset);
	const PackedByteArray bytes = file->get_buffer(p_info.metadata_size);
	if (uint64_t(bytes.size()) == p_info.metadata_size) {
		const Variant parsed = JSON::parse_string(String::utf8(reinterpret_cast<const char *>(bytes.ptr()), bytes.size()));
		if (parsed.get_type() == Variant::DICTIONARY) {
			r_metadata = parsed;
			if (over) { // Island ids, one per splat, do not get into the package. They do not count.
				Dictionary rest = r_metadata;
				gs_world_rewrite::remove_island_marks(rest);
				if (uint64_t(JSON::stringify(rest).utf8().length()) > kSourceMetadataBytes) {
					r_reason = "limit_ram: paged_v4_source_metadata";
					return ERR_OUT_OF_MEMORY;
				}
			}
			return OK;
		}
	}
	r_reason = "paged_v4_source_metadata_unreadable";
	return ERR_FILE_CORRUPT;
}

#ifdef TESTS_ENABLED
static uint64_t paged_in_memory_admission_bytes = GaussianSplatHlodRuntimeData::CPU_BYTE_LIMIT;
#else
constexpr uint64_t paged_in_memory_admission_bytes = GaussianSplatHlodRuntimeData::CPU_BYTE_LIMIT;
#endif

// The runtime snapshot that the V4 writer captures holds the source's splats twice, and more. When the header alone says that
// they do not fit, the source is not baked in memory to find out.
static Error _admit_in_memory(const GSplatWorldHeaderInfo &p_info, String &r_reason) {
	if (uint64_t(p_info.splat_count) > paged_in_memory_admission_bytes / 2u / _source_splat_bytes(p_info)) {
		r_reason = "hlod_cpu_admission_limit";
		return ERR_OUT_OF_MEMORY;
	}
	return OK;
}

// Packing a GSQ source as GSQ again rounds every value a second time, and a tree node has a wider range of values than a page of
// the source, so its steps are coarser. With the default bits of the spherical harmonics that was visible (docs/features/
// large-worlds.md). So they get the most bits the codec has, whatever the source had; the opacity has them by default. Positions
// keep the step of a source that asked for a finer one. The codec stores colour, scale and rotation with a fixed number of bits.
static Dictionary _gsq_again_parameters(const GSplatWorldHeaderInfo &p_info) {
	Dictionary params;
	params["sh_bits"] = Array{ 8, 8, 8 };
	if (p_info.gsq_position_step > 0.0f && p_info.gsq_position_step < gs_world_writer::gsq_v2_codec_params().pos_step_m) {
		params["pos_step_m"] = double(p_info.gsq_position_step);
	}
	return params;
}

// Chooses the builder. An error means that neither can write this source, or not without losing something.
static Error _plan_paged_build(const String &p_source_file, const GSplatWorldHeaderInfo &p_info, PagedBuild &r_build, String &r_reason) {
	if (p_info.has_hlod) {
		r_build.in_core_reason = "source_has_tree";
		return _admit_in_memory(p_info, r_reason);
	}
	if (p_info.compressed) {
		r_build.in_core_reason = "source_compressed";
		return _admit_in_memory(p_info, r_reason);
	}
	if (p_info.version != gs_world_format::kVersion) {
		r_build.in_core_reason = "source_version_1";
		return _admit_in_memory(p_info, r_reason);
	}
	r_build.limits = gs_world_rewrite::build_limits(p_info.splat_count, _source_splat_bytes(p_info));
	Dictionary metadata;
	const Error err = _read_source_metadata(p_source_file, p_info, metadata, r_reason);
	if (err != OK) {
		return err;
	}
	if (!p_info.paged_chunks && uint64_t(p_info.splat_count) * _source_splat_bytes(p_info) <= paged_in_memory_payload_bytes) {
		r_build.in_core_reason = "small_source";
		r_build.limits.clear();
		return OK;
	}
	r_build.package.ignore_island_marks = gs_world_rewrite::has_island_ids(metadata); // An import has one output.
	if (r_build.package.ignore_island_marks) {
		// What the builder reserves for the island ids comes on top, so the build itself has the same limit as any other.
		r_build.limits["max_ram_bytes"] = int64_t(gs_world_rewrite::MAX_RAM_BYTES + p_info.metadata_size * 128u);
	}
	if (p_info.paged_chunks) {
		r_build.package.gsq = gs_world_rewrite::exact_package_bytes(p_info.splat_count, _source_splat_bytes(p_info)) > paged_lossless_gsq_bytes;
		r_build.codec_reason = r_build.package.gsq ? "gsq_source_over_lossless_limit" : "gsq_source_within_lossless_limit";
		if (r_build.package.gsq && !_gsq_constants_are_uniform(p_source_file)) {
			r_build.package.gsq = false;
			r_build.codec_reason = "gsq_source_mixed_page_constants";
		}
		if (r_build.package.gsq) {
			r_build.package.codec_params = _gsq_again_parameters(p_info);
		}
	}
	r_build.out_of_core = true;
	return OK;
}

// Temporary disk: the builder's scratch and the staged package, all inside the staging directory.
static Error _build_paged_out_of_core(const String &p_source_file, const String &p_staged_file, PagedBuild &r_build, String &r_reason) {
	GS_LOG_INFO_DEFAULT(vformat("GaussianSplatWorld importer builds a paged V4 package from %s out of core. This can take minutes "
								"and cannot be cancelled.",
			p_source_file));
	// The fingerprint tells who built the tree; the builder adds the source's own SHA-256.
	gs_world_rewrite::PackageReport report;
	const Error err = gs_world_rewrite::build_package(p_source_file, p_staged_file, r_build.package,
			vformat("godotgs gsplatworld importer, format version %d", ResourceImporterGSplatWorld::FORMAT_VERSION).sha256_text(), r_build.limits,
			report, r_reason);
	r_build.tree_sha = report.tree_sha;
	r_build.island_splats = report.ignored_island_splats;
	return err;
}

// Peak memory: the bake path's (the source payload resident, three full-sized copies while the bake runs), then the
// runtime snapshot the writer captures (charged against GaussianSplatHlodRuntimeData::CPU_BYTE_LIMIT) next to the
// resident world.
static Error _build_paged_in_core(const String &p_source_file, const String &p_staged_file, const GSplatWorldHeaderInfo &p_info,
		PagedBuild &r_build, String &r_reason) {
	ResourceFormatLoaderGaussianSplatWorld loader;
	Error err = OK;
	Ref<GaussianSplatWorld> world = loader.load_resident(p_source_file, &err);
	if (world.is_null()) {
		r_reason = "paged_v4_source_load_failed";
		return err != OK ? err : ERR_FILE_CORRUPT;
	}
	{
		// A tree with instances or top-level nodes cannot be written as V4 (the writer refuses it), and baking it again would
		// drop those tables: refuse it, with its own reason.
		const GaussianSplatHlodTree &tree = world->get_hlod_tree();
		if (!tree.instances.is_empty() || !tree.top_level_nodes.is_empty()) {
			r_reason = "paged_v4_instanced_tree_unsupported";
			return ERR_UNAVAILABLE;
		}
	}
	Dictionary metadata = world->get_metadata();
	r_build.island_splats = gs_world_rewrite::remove_island_marks(metadata);
	if (r_build.island_splats > 0u) {
		const Ref<GaussianData> data = world->get_gaussian_data();
		if (data.is_valid() && data->has_meta("gs_ply_semantics")) { // the bake reads this copy first
			if (metadata.has("gs_ply_semantics")) {
				data->set_meta("gs_ply_semantics", metadata["gs_ply_semantics"]);
			} else {
				data->remove_meta("gs_ply_semantics");
			}
		}
		world->set_metadata(metadata);
	}
	if (!p_info.has_hlod || !world->has_hlod_tree()) {
		err = world->bake_hlod();
		if (err != OK) {
			r_reason = "paged_v4_bake_failed";
			return err;
		}
	}
	err = GaussianSplatHlodPagedSource::write_package(**world, p_staged_file, r_reason);
	if (err != OK && p_info.has_hlod && r_reason.contains("hlod_requires_resident_complete_uninstanced_tree")) {
		// An HLOD source whose tree the snapshot cannot take as loaded (its interior is not resident; instanced trees were
		// refused above): bake it in memory.
		err = world->bake_hlod();
		if (err != OK) {
			r_reason = "paged_v4_bake_failed";
		} else {
			r_reason = String();
			err = GaussianSplatHlodPagedSource::write_package(**world, p_staged_file, r_reason);
		}
	}
	return err;
}

// #714, as in _copy_binary_file(): suspends the destination's streaming readers for the rename only. The staged file is on the
// same volume, so nothing is copied. A displayed V4 world opens its file for every node it reads, and nothing announces those
// reads. Windows refuses the rename while one is open, so it is tried again for a while.
static Error _replace_with_staged(const String &p_staged_file, const String &p_dest_file) {
#ifdef WINDOWS_ENABLED
	constexpr uint64_t RETRY_MSEC = 3000;
	const Char16String from = _gs_atomic_win_native_path(p_staged_file).utf16();
	const Char16String to = _gs_atomic_win_native_path(p_dest_file).utf16();
	const uint64_t deadline = OS::get_singleton()->get_ticks_msec() + RETRY_MSEC;
	while (FileAccess::exists(p_dest_file) && OS::get_singleton()->get_ticks_msec() < deadline) {
		{
			StagedFileChunkPayloadSource::ScopedReaderSuspend suspend(p_dest_file);
			if (suspend.drained()) {
				if (MoveFileExW((LPCWSTR)from.get_data(), (LPCWSTR)to.get_data(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
					return OK;
				}
				const DWORD error = GetLastError();
				if (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION) {
					break;
				}
			}
		}
		OS::get_singleton()->delay_usec(10000);
	}
#endif
	StagedFileChunkPayloadSource::ScopedReaderSuspend suspend(p_dest_file);
	return suspend.drained() ? _gs_atomic_rename_temp(p_staged_file, p_dest_file) : ERR_BUSY;
}

// Builds the package from p_source_file in the staging directory and moves it to p_dest_file.
static Error _build_and_publish(const String &p_source_file, const String &p_dest_file, const GSplatWorldHeaderInfo &p_info,
		const gs_world_rewrite::StagingDir &p_staging, PagedBuild &r_build, String &r_reason) {
	const String staged_file = p_staging.path.path_join("w.gsplatworld");
	Error err = r_build.out_of_core ? _build_paged_out_of_core(p_source_file, staged_file, r_build, r_reason)
							  : _build_paged_in_core(p_source_file, staged_file, p_info, r_build, r_reason);
	if (err != OK) {
		return err;
	}
	{
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error read_back = OK;
		Ref<GaussianSplatWorld> written = loader.load(staged_file, "", &read_back);
		if (read_back != OK || written.is_null() || !written->has_hlod_paged_source()) {
			r_reason = "paged_v4_read_back_failed";
			return read_back != OK ? read_back : ERR_FILE_CORRUPT;
		}
	}
	err = _replace_with_staged(staged_file, p_dest_file);
	if (err != OK) {
		r_reason = "paged_v4_replace_failed";
	}
	return err;
}

static Error _write_paged_world_copy(const String &p_source_file, const String &p_dest_file, const GSplatWorldHeaderInfo &p_info,
		PagedBuild &r_build, String &r_reason) {
	gs_world_rewrite::StagingDir staging;
	const Error err = staging.create(p_dest_file);
	if (err != OK) {
		r_reason = "paged_v4_staging_create";
		return err;
	}
	return _build_and_publish(p_source_file, p_dest_file, p_info, staging, r_build, r_reason);
}

// Sources that neither builder takes as they are, written again as a plain uncompressed v3 world, which the out-of-core builder
// takes at any size: worlds with a tree, compressed ones and old versions that do not fit the in-memory limit, and worlds with
// splats that are not finite. The file lives in the staging directory and goes with it; the source is only read. The splats come
// from the loader's own payload interface, so the file holds what the old format would draw. A compressed or resident source is
// loaded whole first, as every import of it does, so its size is not bounded here.
struct RewrittenSource {
	gs_world_rewrite::Report report;
	uint32_t island_splats = 0; // as in PagedBuild
	String reason; // why the source was not taken as it is
};

// ERR_SKIP: p_needs_change is set and every splat is finite, so a rewritten file would fail like the source.
static Error _rewrite_source_as_read(const String &p_source_file, const String &p_rewritten_file, bool p_needs_change, bool p_has_tree,
		RewrittenSource &r_rewritten, String &r_reason) {
	ResourceFormatLoaderGaussianSplatWorld loader;
	Error err = OK;
	const Ref<GaussianSplatWorld> world = loader.load(p_source_file, "", &err);
	if (world.is_null()) {
		r_reason = "paged_v4_source_load_failed";
		return err != OK ? err : ERR_FILE_CORRUPT;
	}
	if (!world->get_hlod_tree().instances.is_empty() || !world->get_hlod_tree().top_level_nodes.is_empty()) {
		r_reason = "paged_v4_instanced_tree_unsupported";
		return ERR_UNAVAILABLE;
	}
	gs_world_rewrite::Options options;
	options.metadata = world->get_metadata();
	r_rewritten.island_splats = gs_world_rewrite::remove_island_marks(options.metadata);
	options.only_if_changed = p_needs_change;
	options.in_spatial_order = p_has_tree;
	return gs_world_rewrite::write_plain(world, p_rewritten_file, options, r_rewritten.report, r_reason);
}

// Whether writing the source again may give a package after p_reason. p_needs_change: only if a splat is not finite.
static bool _rewrite_may_help(const GSplatWorldHeaderInfo &p_info, Error p_error, const String &p_reason, bool &r_needs_change) {
	if (p_info.paged_chunks) {
		return false; // GSQ holds finite values only, and the builder reads it at any size.
	}
	if (p_reason.contains("hlod_cpu_admission_limit") || p_reason.contains("hlod_cpu_chunk_limit")) {
		r_needs_change = false;
		return true;
	}
	r_needs_change = true;
	return p_error == ERR_INVALID_DATA || p_error == ERR_FILE_CORRUPT;
}

// The passes compare the splats they read. A change to anything else (header, metadata, tree), and one between loading and the
// first pass, shows in the size or the time of the file. The time has a resolution of one second.
static Error _rewrite_source(const String &p_source_file, const String &p_rewritten_file, bool p_needs_change, bool p_has_tree, RewrittenSource &r_rewritten,
		String &r_reason) {
	const auto size_of = [&]() {
		const Ref<FileAccess> file = FileAccess::open(p_source_file, FileAccess::READ);
		return file.is_valid() ? file->get_length() : UINT64_MAX;
	};
	const uint64_t size = size_of(), time = FileAccess::get_modified_time(p_source_file);
	const Error err = _rewrite_source_as_read(p_source_file, p_rewritten_file, p_needs_change, p_has_tree, r_rewritten, r_reason);
	if (size != size_of() || time != FileAccess::get_modified_time(p_source_file)) {
		r_reason = "paged_v4_source_changed";
		return ERR_BUSY;
	}
	return err;
}

// Replaces r_error and r_reason only when the source was written again: then they tell how the build of that file went.
static void _build_from_rewritten_source(const String &p_source_file, const String &p_dest_file, bool p_needs_change, bool p_has_tree, LargeImportTurn &r_turn,
		PagedBuild &r_build, RewrittenSource &r_rewritten, Error &r_error, String &r_reason) {
	RewrittenSource rewritten;
	rewritten.reason = r_reason;
	gs_world_rewrite::StagingDir staging;
	Error err = staging.create(p_dest_file);
	String reason = err == OK ? String() : String("paged_v4_staging_create");
	const String file = staging.path.path_join("s.gsplatworld");
	if (err == OK) {
		err = _rewrite_source(p_source_file, file, p_needs_change, p_has_tree, rewritten, reason);
	}
	if (err == ERR_SKIP) {
		return;
	}
	if (reason.begins_with("paged_v4_too_many_splats_not_finite") || reason == "paged_v4_source_changed") {
		r_error = err;
		r_reason = reason;
		return;
	}
	PagedBuild build;
	GSplatWorldHeaderInfo info;
	if (err == OK) {
		err = _validate_gsplatworld_header(file, &info);
	}
	if (err == OK) {
		err = _plan_paged_build(file, info, build, reason);
	}
	if (err == OK) {
		if (build.out_of_core) {
			r_turn.end();
		}
		err = _build_and_publish(file, p_dest_file, info, staging, build, reason);
	}
	if (err != OK && reason != "paged_v4_replace_failed") {
		// The first refusal stays the cause, and its error code: with too little disk for a second copy of the splats, or while
		// another build runs, the world can still be imported in the old format.
		r_reason += REWRITE_DID_NOT_HELP + reason + ")";
		// For the remedy.
		r_build.rewritten_error = err;
		r_build.limits = build.limits;
		return;
	}
	r_error = err;
	r_reason = reason;
	r_build = build;
	r_rewritten = rewritten;
}

// Whether the build failed because files could not be opened, written or replaced, the source changed meanwhile, or another
// build was running: the source itself may be fine, and the next import may work.
static bool _paged_failure_passes(Error p_error, const String &p_reason) {
	switch (p_error) {
		case ERR_BUSY:
		case ERR_CANT_CREATE:
		case ERR_CANT_OPEN:
		case ERR_FILE_CANT_OPEN:
		case ERR_FILE_CANT_READ:
		case ERR_FILE_CANT_WRITE:
		case ERR_FILE_NO_PERMISSION:
			return true;
		default:
			return p_reason == "paged_v4_staging_create" || p_reason == "paged_v4_replace_failed" || p_reason.begins_with("publish_") ||
					p_reason.contains("changed");
	}
}

// Whether p_dest_file is what the last import made of this very source. The editor writes both digests next to the file after an
// import, and only that of the source after a failed one.
static bool _previous_import_is_current(const String &p_source_file, const String &p_save_path, const String &p_dest_file) {
	if (!FileAccess::exists(p_dest_file) || !FileAccess::exists(p_save_path + ".md5")) {
		return false;
	}
	const String digests = FileAccess::get_file_as_string(p_save_path + ".md5");
	const Vector<String> files = { p_dest_file };
	return digests.contains("source_md5=\"" + FileAccess::get_md5(p_source_file) + "\"") &&
			digests.contains("dest_md5=\"" + FileAccess::get_multiple_md5(files) + "\"");
}

static bool _is_paged_package(const String &p_file) {
	ResourceFormatLoaderGaussianSplatWorld loader;
	Error error = OK;
	const Ref<GaussianSplatWorld> world = loader.load(p_file, "", &error);
	return error == OK && world.is_valid() && world->has_hlod_paged_source();
}

// What the user can do about a failed paged import. Never empty.
// Empty: nothing better than the general advice of _paged_failure_remedy().
static String _remedy_for(const PagedBuild &p_build, Error p_error, const String &p_reason, bool p_rewritten) {
	if (p_reason.begins_with("paged_v4_too_many_splats_not_finite")) {
		return "Single splats that are not finite are left out, but this many mean that the file is damaged. Export the world again from its "
			   "source and import it.";
	}
	if (p_rewritten && (p_error == ERR_FILE_CANT_WRITE || p_reason.contains("disk"))) {
		return "The importer has to write this source again as a plain world before it can build the package, and the drive of the project's "
			   ".godot folder has no room for that. Free the space and import again.";
	}
	if (p_reason.contains("auto_tree_busy")) {
		return "Another GaussianSplatHlodAutoTree build is running in this editor. Import again when it is done.";
	}
	if (p_reason.contains("hlod_cpu_admission_limit") || p_reason.contains("hlod_cpu_chunk_limit")) {
		return "This source is packaged in memory, and it is over the HLOD route's CPU snapshot limit of 1 GiB there "
			   "(measured: under 1,000,000 splats of SH degree 0). An uncompressed or GSQ world of format version 3 without an HLOD tree "
			   "has no such limit: export the world in that form and import it.";
	}
	if (p_reason.contains("v4_metadata_not_representable") || p_reason.contains("paged_v4_source_metadata")) {
		return "The metadata of the world cannot be read or is too large. As JSON a package takes up to 16 MiB of it, not counting island ids of a "
			   "PLY file. With them a source may have up to 128 MiB. Keep large tables in a file of their own, export the world again and import it.";
	}
	if (p_reason.contains("hlod_region_encoding_merge_target_exceeded")) {
		return "Too many different regions, or regions with different colour encodings, lie in one place of the world. A tree node needs at least "
			   "four splats for each. Use fewer regions there, export the world again and import it.";
	}
	if (p_reason == "paged_v4_instanced_tree_unsupported") {
		return "The source's HLOD tree has instances or top-level nodes, which a package cannot hold. Export the world without its tree; the import builds a new one.";
	}
	if (p_reason == "paged_v4_destination_is_source") {
		return "The import would overwrite its own source. Save the package to another path.";
	}
	if (p_reason.contains("limit") || p_reason.begins_with("deadline")) {
		return vformat("The import's limits are %s. Build the package with GaussianSplatHlodAutoTree.build() and larger limits; see docs/features/large-worlds.md.",
				Variant(p_build.limits).to_json_string());
	}
	if (p_reason == "paged_v4_replace_failed" || p_reason.contains("busy")) {
		return "The previous import may still be open. Close the scenes and programs that read it and import again.";
	}
	if (p_error == ERR_FILE_CANT_READ || p_error == ERR_FILE_CANT_OPEN || p_reason.contains("changed") || p_reason.contains("read_failed") ||
			p_reason.contains("short_read")) {
		return "A file could not be read, or it changed during the import. Check that no other program writes the source and import again.";
	}
	if (_paged_failure_passes(p_error, p_reason) || p_reason.contains("disk")) {
		return "Check that the project's .godot folder can be written, free disk space on its drive and import again.";
	}
	if (p_error == ERR_OUT_OF_MEMORY) {
		return "The computer did not have enough free memory. Close other programs and import again.";
	}
	if (p_reason == "paged_v4_read_back_failed") {
		return "The finished package could not be read. Check the drive of the project's .godot folder and import again.";
	}
	return String();
}

// Whether importing again may work although nobody changed the source. After a source was written again, the second failure counts.
static bool _paged_failure_is_temporary(const PagedBuild &p_build, Error p_error, const String &p_reason) {
	const int at = p_reason.find(REWRITE_DID_NOT_HELP);
	const Error error = at >= 0 ? p_build.rewritten_error : p_error;
	const String reason = at >= 0 ? p_reason.substr(at + String(REWRITE_DID_NOT_HELP).length()) : p_reason;
	return _paged_failure_passes(error, reason) || reason.contains("disk") || reason.contains("auto_tree_busy");
}

static String _paged_failure_remedy(const PagedBuild &p_build, Error p_error, const String &p_reason) {
	String first = p_reason, remedy;
	// What stopped a source that was written again comes before why it had to be.
	const int at = p_reason.find(REWRITE_DID_NOT_HELP);
	if (at >= 0) {
		first = p_reason.substr(0, at);
		remedy = _remedy_for(p_build, p_build.rewritten_error, p_reason.substr(at + String(REWRITE_DID_NOT_HELP).length()).trim_suffix(")"), true);
	}
	if (remedy.is_empty()) {
		remedy = _remedy_for(p_build, p_error, first, false);
	}
	return !remedy.is_empty() ? remedy : String("No HLOD tree can be built from the source. It may have a splat that is not finite or extremely far away, or too many "
												"different regions in one place, or the file is damaged. The errors before this message may name the "
												"cause. Correct it, export the world again and import it.");
}

// Godot marks a failed import as invalid. The world then does not load, whatever file is left from before, and the editor does
// not try again by itself.
static const char *const IMPORT_FAILED_EFFECT = "The world does not load until an import succeeds: select the file in the FileSystem "
												"dock, open the Import dock and press Reimport.";

// After a full disk or a busy file the next starts of the editor import the world again by themselves, a few times. The editor
// trusts its cache at a start, unless the settings string of an importer changed. So a file in .godot counts the failures of each
// source, and a start that finds one to try again has a string of its own; are_import_settings_valid() then names the worlds that
// are due. The count is not in the import metadata, because the .import files are in version control.
static constexpr int IMPORT_RETRIES = 3;
static Mutex retry_mutex;

static String _retry_file() {
	return ProjectSettings::get_singleton()->get_project_data_path().path_join("gsplatworld_import_retry.json");
}

static Dictionary _read_retries() {
	const String file = _retry_file();
	const Variant stored = FileAccess::exists(file) ? JSON::parse_string(FileAccess::get_file_as_string(file)) : Variant();
	return stored.get_type() == Variant::DICTIONARY ? Dictionary(stored) : Dictionary();
}

static bool _write_retries(const Dictionary &p_failures) {
	const String file = _retry_file();
	if (p_failures.is_empty()) {
		return !FileAccess::exists(file) || DirAccess::remove_absolute(ProjectSettings::get_singleton()->globalize_path(file)) == OK;
	}
	DirAccess::make_dir_recursive_absolute(ProjectSettings::get_singleton()->globalize_path(file.get_base_dir()));
	const Ref<FileAccess> out = FileAccess::open(file, FileAccess::WRITE);
	return out.is_valid() && out->store_string(JSON::stringify(p_failures));
}

static bool _is_due(const Dictionary &p_failures, const String &p_source) {
	const int failures = p_failures.get(p_source, 0);
	return failures > 0 && failures <= IMPORT_RETRIES;
}

// Counts a temporary failure. Whether the next start of the editor tries again.
static bool _count_failure(const String &p_source) {
	MutexLock lock(retry_mutex);
	Dictionary failures = _read_retries();
	failures[p_source] = MIN(int(failures.get(p_source, 0)) + 1, IMPORT_RETRIES + 1);
	return _write_retries(failures) && _is_due(failures, p_source);
}

static void _forget_failures(const String &p_source) {
	MutexLock lock(retry_mutex);
	Dictionary failures = _read_retries();
	if (failures.erase(p_source)) {
		_write_retries(failures);
	}
}

static String _retry_of_this_start() {
	static const String token = []() {
		MutexLock lock(retry_mutex);
		Dictionary failures = _read_retries();
		bool due = false, gone = false;
		for (const Variant &source : failures.keys()) {
			if (!FileAccess::exists(source)) {
				failures.erase(source);
				gone = true;
			} else {
				due = due || _is_due(failures, source);
			}
		}
		if (gone) {
			_write_retries(failures);
		}
		return due ? vformat(";retry=%d", int64_t(OS::get_singleton()->get_unix_time() * 1000.0)) : String();
	}();
	return token;
}

static bool _is_lfs_pointer(const String &p_file) {
	const Ref<FileAccess> file = FileAccess::open(p_file, FileAccess::READ);
	const char *start = "version https://git-lfs.github.com/spec/";
	const Vector<uint8_t> bytes = file.is_valid() ? file->get_buffer(int64_t(strlen(start))) : Vector<uint8_t>();
	return bytes.size() == int64_t(strlen(start)) && memcmp(bytes.ptr(), start, bytes.size()) == 0;
}

static Mutex tried_mutex;
static HashSet<String> tried_in_this_process;

// Writes the world without splats that stands for a source without a package (gs_hlod_world_route_check::ImportFailure).
static Error _write_failed_import(const String &p_dest_file, const gs_hlod_world_route_check::ImportFailure &p_failure) {
#ifdef TESTS_ENABLED
	if (copy_error_for_test != OK) {
		return copy_error_for_test;
	}
#endif
	// Streamable, not resident: a loaded file of that kind without splats has a payload that cannot be read, so save_to_file() and
	// save_hlod_paged() refuse it. A resident one could be saved over the source.
	const String temp_file = p_dest_file + ".failedtmp";
	ResourceFormatSaverGaussianSplatWorld saver;
	Error err = saver.save_with_payload_mode(gs_hlod_world_route_check::make_failed_import(p_failure), temp_file,
			ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED);
	if (err == OK) {
		err = _replace_with_staged(temp_file, p_dest_file);
	}
	if (FileAccess::exists(temp_file)) {
		DirAccess::remove_absolute(temp_file);
	}
	return err;
}

} // namespace

String ResourceImporterGSplatWorld::get_importer_name() const {
	return "gaussian_splat_world";
}

String ResourceImporterGSplatWorld::get_visible_name() const {
	return "Gaussian Splat World";
}

void ResourceImporterGSplatWorld::get_recognized_extensions(List<String> *p_extensions) const {
	p_extensions->push_back("gsplatworld");
}

String ResourceImporterGSplatWorld::get_save_extension() const {
	// Preserve binary world payloads during import. Saving as .tres drops
	// gaussian/chunk data because Generic text serialization cannot encode
	// GaussianSplatWorld payload arrays.
	return "gsplatworld";
}

String ResourceImporterGSplatWorld::get_resource_type() const {
	return "GaussianSplatWorld";
}

String ResourceImporterGSplatWorld::get_import_settings_string() const {
	// The last part names no version: it makes the editor ask are_import_settings_valid() once, which finds the files in the old format.
	return "format_version=" + itos(FORMAT_VERSION) + ";only_packages" + _retry_of_this_start();
}

bool ResourceImporterGSplatWorld::are_import_settings_valid(const String &p_path, const Dictionary &p_meta) const {
	if (int(p_meta.get("importer_format_version", 0)) != FORMAT_VERSION) {
		return false;
	}
	MutexLock lock(tried_mutex);
	if (tried_in_this_process.has(p_path)) {
		return true;
	}
	// Version 9 wrote the old format, which nothing draws, before it wrote empty worlds instead.
	return String(p_meta.get("output_format", "")) != "streamable" && !is_retry_due(p_path);
}

bool ResourceImporterGSplatWorld::is_retry_due(const String &p_path) {
	MutexLock lock(retry_mutex);
	return _is_due(_read_retries(), p_path);
}

int ResourceImporterGSplatWorld::get_preset_count() const {
	return 0;
}

String ResourceImporterGSplatWorld::get_preset_name(int p_idx) const {
	(void)p_idx;
	return String();
}

void ResourceImporterGSplatWorld::get_import_options(const String &p_path, List<ImportOption> *r_options,
		int p_preset) const {
	(void)p_path;
	(void)r_options;
	(void)p_preset;
}

bool ResourceImporterGSplatWorld::get_option_visibility(const String &p_path, const String &p_option,
		const HashMap<StringName, Variant> &p_options) const {
	(void)p_path;
	(void)p_option;
	(void)p_options;
	return true;
}

Error ResourceImporterGSplatWorld::import(ResourceUID::ID p_source_id, const String &p_source_file,
		const String &p_save_path, const HashMap<StringName, Variant> &p_options, List<String> *r_platform_variants,
		List<String> *r_gen_files, Variant *r_metadata) {
	(void)p_source_id;
	(void)p_options;
	(void)r_gen_files;
	if (r_platform_variants) {
		r_platform_variants->clear();
	}
	{
		MutexLock lock(tried_mutex);
		tried_in_this_process.insert(p_source_file);
	}

	GSplatWorldHeaderInfo header_info;
	const Error header_err = _validate_gsplatworld_header(p_source_file, &header_info);
	const bool readable = header_err == OK;
	String save_path = p_save_path + "." + get_save_extension();
	// An in-place import (destination == source) must not rewrite the user's source file (ADR §7:
	// "the source file is not touched").
	const bool in_place = ProjectSettings::get_singleton()->globalize_path(save_path).simplify_path() ==
			ProjectSettings::get_singleton()->globalize_path(p_source_file).simplify_path();
	// Paged V4 output. Two sources are copied unchanged: a V4 source, which is a paged package already, and a world without
	// splats, which has nothing to draw and nothing to build a tree from.
	const bool empty_world = readable && !header_info.paged_v4 && !header_info.has_hlod && header_info.splat_count == 0u;
	bool write_paged = readable && !header_info.paged_v4 && !empty_world;
	PagedBuild paged_build;
	RewrittenSource rewritten;
	String paged_refusal;
	bool kept_previous = false;
	bool failed_import = false; // The imported file is the empty world that stands for the failure.
	bool counted = false; // as a temporary failure
	// A new importer version runs every import again. When that does not work out, the file from before may still show this very
	// source. To report a failure would take the world away: the editor marks it as invalid, whatever file is there.
	const auto keep_previous = [&](const String &p_reason, Error p_error, const String &p_remedy, bool p_is_package) {
		ERR_PRINT(vformat("GaussianSplatWorld importer could not import %s again (%s, error %d). The world keeps the file of its previous import, %s. "
						  "%s Then select the file in the FileSystem dock, open the Import dock and press Reimport.",
				p_source_file, p_reason, p_error, p_is_package ? "so it still loads as before" : "which nothing draws", p_remedy));
		kept_previous = true;
		write_paged = false;
	};
	const auto previous_is_current = [&]() {
		return !in_place && _previous_import_is_current(p_source_file, p_save_path, save_path);
	};
	// Without a package. A package from before stays. Else the import succeeds with an empty world, so that the scenes keep their
	// world, and says at error level (MF-2) that there is nothing to see. If even that cannot be written, because a program holds
	// the old file or the disk has no room at all, any file from before is better than a failed import. Returns an error if there
	// is none.
	const auto stand_in = [&](const String &p_reason, Error p_error, const String &p_remedy, bool p_temporary) {
		paged_refusal = p_reason;
		const bool current = previous_is_current();
		if (current && _is_paged_package(save_path)) {
			keep_previous(p_reason, p_error, p_remedy, true);
			return OK;
		}
		gs_hlod_world_route_check::ImportFailure failure;
		failure.failed = true;
		failure.source = p_source_file;
		failure.reason = p_reason;
		failure.remedy = p_remedy;
		failure.error = int(p_error);
		failure.temporary = p_temporary;
		const Error write_err = _write_failed_import(save_path, failure);
		if (write_err != OK && current) {
			keep_previous(p_reason, p_error, p_remedy, false);
			counted = true;
			_count_failure(p_source_file);
			return OK;
		}
		if (write_err != OK) {
			ERR_PRINT(vformat("GaussianSplatWorld importer could not import %s (%s, error %d), nor write a file that says so (error %d). %s %s",
					p_source_file, p_reason, p_error, write_err, IMPORT_FAILED_EFFECT, p_remedy));
			return write_err;
		}
		counted = p_temporary;
		const bool retry = p_temporary && _count_failure(p_source_file);
		ERR_PRINT(vformat("GaussianSplatWorld importer could not import %s (%s, error %d). Scenes that use it show nothing in its place. %s Then "
						  "select the file in the FileSystem dock, open the Import dock and press Reimport%s. The scenes need no change.",
				p_source_file, p_reason, p_error, p_remedy, retry ? ", or start the editor again" : ""));
		gs_hlod_world_route_check::first_log_of_import_refusal(p_source_file, p_reason); // The nodes that show it do not repeat it.
		failed_import = true;
		write_paged = false;
		return OK;
	};
	LargeImportTurn turn;
	const uint64_t payload_bytes = uint64_t(header_info.splat_count) * _source_splat_bytes(header_info);
	// A file that cannot be read as a world: cut off, damaged, or not there yet. Its import gives the empty world as well, so that
	// the scenes keep their world until the file is whole again; the editor imports a file that changed by itself.
	const auto reject_source = [&](Error p_error) {
		const bool pointer = _is_lfs_pointer(p_source_file);
		const bool temporary = !pointer && _paged_failure_passes(p_error, String());
		GS_LOG_ERROR_DEFAULT(vformat("GaussianSplatWorld importer rejected invalid payload %s (error %d)", p_source_file, p_error));
		if (in_place) {
			return p_error;
		}
		const Error stood_in = stand_in(pointer ? "source_is_git_lfs_pointer" : temporary ? "source_not_readable" : "source_damaged", p_error,
				pointer ? "Git LFS has not fetched the file, only its pointer is there. Run 'git lfs pull'."
						: temporary ? "Check that no other program writes the file and that it can be read."
									: "The file is damaged or was not written to its end. Export the world again, or get the file again from where it came from.",
				temporary);
		return stood_in == OK ? OK : p_error;
	};
	// Loads a source once before anything is written from it: a valid-looking v1 header can still fail the loader's SH checks. The
	// out-of-core builder checks every byte of its source itself, and this load would hold a source marked resident whole in memory.
	const auto validate_source = [&]() {
		turn.take(payload_bytes);
		ResourceFormatLoaderGaussianSplatWorld source_loader;
		Error source_err = OK;
		const Ref<Resource> source_world = source_loader.load(p_source_file, "", &source_err);
		return source_world.is_valid() ? OK : source_err != OK ? source_err : ERR_FILE_CORRUPT;
	};
	Error source_err = header_err;
	if (source_err == OK && write_paged) {
		Error paged_err = ERR_INVALID_PARAMETER;
		if (in_place) {
			paged_refusal = "paged_v4_destination_is_source";
		} else {
			paged_err = _plan_paged_build(p_source_file, header_info, paged_build, paged_refusal);
			if (paged_err == OK && !paged_build.out_of_core) {
				source_err = validate_source();
			}
			if (source_err != OK) {
				paged_err = source_err;
			} else if (paged_err == OK) {
				paged_err = _write_paged_world_copy(p_source_file, save_path, header_info, paged_build, paged_refusal);
			}
			bool needs_change = false;
			if (source_err == OK && paged_err != OK && _rewrite_may_help(header_info, paged_err, paged_refusal, needs_change)) {
				turn.take(payload_bytes);
				_build_from_rewritten_source(p_source_file, save_path, needs_change, header_info.has_hlod, turn, paged_build, rewritten, paged_err, paged_refusal);
			}
		}
		if (source_err == OK && paged_err != OK) {
			const String remedy = _paged_failure_remedy(paged_build, paged_err, paged_refusal);
			const bool temporary = _paged_failure_is_temporary(paged_build, paged_err, paged_refusal);
			if (in_place) {
				ERR_PRINT(vformat("GaussianSplatWorld importer could not write %s as a paged V4 package (%s, error %d). %s %s",
						p_source_file, paged_refusal, paged_err, IMPORT_FAILED_EFFECT, remedy));
				return paged_err;
			}
			if (!temporary && !previous_is_current()) {
				source_err = validate_source(); // A damaged file is not told that it has too many regions.
			}
			if (source_err != OK) {
				ERR_PRINT(vformat("GaussianSplatWorld importer: before that, %s could not become a package (%s, error %d). %s", p_source_file, paged_refusal,
						paged_err, remedy));
			} else if (stand_in(paged_refusal, paged_err, remedy, temporary) != OK) {
				return paged_err;
			}
		}
	} else if (source_err == OK) {
		source_err = validate_source();
	}
	if (source_err != OK && reject_source(source_err) != OK) {
		return source_err;
	}
	const auto stored_old_format = [&](const char *p_option) {
		const Variant *value = p_options.getptr(StringName(p_option));
		return value != nullptr && int(*value) == 0;
	};
	if (write_paged && (stored_old_format(OPTION_WORLD_FORMAT) || stored_old_format(LEGACY_OPTION_OUTPUT_FORMAT))) {
		WARN_PRINT(vformat("GaussianSplatWorld importer: %s is imported as a paged V4 package. Its stored import option 'Streamable Copy' is "
						   "ignored: nothing draws that format any more.",
				p_source_file));
	}
	if (write_paged && rewritten.report.dropped > 0u) {
		WARN_PRINT(vformat("GaussianSplatWorld importer: %d of the %d splats in %s are not finite numbers (index %s). They draw nothing and are left "
						   "out of the imported world. The source file is unchanged.",
				rewritten.report.dropped, rewritten.report.splats, p_source_file, rewritten.report.dropped_text()));
	}
	const uint32_t island_splats = paged_build.island_splats + rewritten.island_splats; // removed in memory or while writing again
	if (write_paged && island_splats > 0u) {
		// What build() takes as it is.
		const bool buildable = !header_info.has_hlod && !header_info.compressed && header_info.version == gs_world_format::kVersion &&
				rewritten.report.dropped == 0u && rewritten.report.repaired == 0u;
		WARN_PRINT(vformat("GaussianSplatWorld importer: %d of the %d splats in %s are marked as islands. The imported world has these splats, but not the "
						   "marks: they stay in the source file. To cut the islands out into files of their own, %s with "
						   "GaussianSplatHlodAutoTree.build() and its island_output_dir option.",
				island_splats, header_info.splat_count, p_source_file,
				buildable ? "build the source"
						  : "export the world as format version 3 first, uncompressed or GSQ, without an HLOD tree and with finite values only, and build that"));
	}
	if (write_paged && rewritten.report.repaired > 0u) {
		WARN_PRINT(vformat("GaussianSplatWorld importer: %d splats in %s have a normal, area or brush value that is not a finite number. The imported "
						   "world has zero there, as the renderer takes it. The source file is unchanged.",
				rewritten.report.repaired, p_source_file));
	}
	if (write_paged && paged_build.package.gsq) {
		GS_LOG_INFO_DEFAULT(vformat("GaussianSplatWorld importer: %s is packed as GSQ again, because its exact package could need more than %d MiB. That "
									"rounds every value a second time, the spherical harmonics with 8 bits. To keep every value, build the package "
									"with GaussianSplatHlodAutoTree.build() and the option codec = \"none\".",
				p_source_file, int64_t(paged_lossless_gsq_bytes >> 20)));
	}
	if (write_paged && paged_build.codec_reason == "gsq_source_mixed_page_constants") {
		GS_LOG_INFO_DEFAULT(vformat("GaussianSplatWorld importer: the splats of %s differ in area, alpha, brush values, palette or colour encoding. A GSQ "
									"package cannot store that, so this one is exact, and five to eight times as large as the source.",
				p_source_file));
	}
	Error err = OK;
	String hlod_skip_reason;
	if (!write_paged && !kept_previous && !failed_import) {
		hlod_skip_reason = header_info.paged_v4 ? String("paged_v4_source") : String("empty_world");
		err = _copy_binary_file(p_source_file, save_path);
		if (err != OK && !in_place) {
			if (stand_in("imported_file_not_written", err,
						err == ERR_BUSY ? "Close the scenes and programs that read the imported file."
										: "Check that the project's .godot folder can be written and free disk space on its drive.",
						true) == OK) {
				err = OK;
			}
		}
	}
	if (kept_previous) {
		hlod_skip_reason = "previous_import_kept";
	} else if (failed_import) {
		hlod_skip_reason = "import_failed";
	} else if (write_paged) {
		hlod_skip_reason = "paged_v4_written";
	}
	if (err == ERR_BUSY) {
		// #714: the copy itself succeeded; the atomic replace was refused because a
		// streaming read still held the destination open when the drain budget
		// expired. Windows grants no delete access to such a handle, so no rename
		// could have worked. Name the cause and the remedy -- the generic copy
		// message below would send the reader looking for a disk or format problem.
		GS_LOG_ERROR_DEFAULT(vformat("GaussianSplatWorld importer could not replace %s: it is still being read "
									 "by an active stream. Close or stop any scene streaming this world. %s",
				save_path, IMPORT_FAILED_EFFECT));
		return err;
	}
	if (err != OK) {
		GS_LOG_ERROR_DEFAULT(vformat("GaussianSplatWorld importer failed to copy %s -> %s (error %d). %s", p_source_file, save_path, err, IMPORT_FAILED_EFFECT));
		return err;
	}
	turn.end();
	if (!counted) {
		_forget_failures(p_source_file);
	}
	Error imported_decode_err = OK;
	Ref<Resource> imported_world = ResourceLoader::load(
			save_path, "GaussianSplatWorld", ResourceFormatLoader::CACHE_MODE_IGNORE, &imported_decode_err);
	if (imported_world.is_null()) {
		const Error final_err = imported_decode_err != OK ? imported_decode_err : ERR_FILE_CORRUPT;
		GS_LOG_ERROR_DEFAULT(vformat("GaussianSplatWorld importer produced unreadable output %s (error %d)",
				save_path, final_err));
		if (FileAccess::exists(save_path)) {
			DirAccess::remove_absolute(save_path);
		}
		return final_err;
	}
	const Ref<GaussianSplatWorld> kept = kept_previous ? Ref<GaussianSplatWorld>(imported_world) : Ref<GaussianSplatWorld>();
	const bool paged_file = kept.is_valid() ? kept->has_hlod_paged_source() : !failed_import && (header_info.paged_v4 || write_paged);
	const bool old_file = kept.is_valid() && !paged_file && !gs_hlod_world_route_check::import_failure(**kept).failed;
	if (paged_file) {
		const Ref<GaussianSplatWorld> imported_paged = imported_world;
		if (imported_paged.is_null() || !imported_paged->has_hlod_paged_source()) {
			GS_LOG_ERROR_DEFAULT(vformat("GaussianSplatWorld importer: the V4 paged package %s did not load back as a paged world from %s",
					p_source_file, save_path));
			return ERR_FILE_CORRUPT;
		}
	}

	if (r_metadata) {
		// Paged GSQ chunks (bit 7) stream: the pack workers read and decode their pages (BV-C5b).
		const Ref<GaussianSplatWorld> imported = imported_world;
		// About the imported file: a paged package streams, whatever its source was.
		const bool resident_only = old_file && (header_info.compressed || header_info.resident_payload);
		const String resident_only_reason = !resident_only ? String()
				: header_info.compressed                   ? String("compressed_world_has_no_random_access_chunks")
														   : String("explicit_resident_payload");
		Dictionary import_metadata;
		import_metadata[StringName("importer_format_version")] = FORMAT_VERSION; // are_import_settings_valid()
		import_metadata[StringName("source_path")] = p_source_file;
		import_metadata[StringName("resource_path")] = save_path;
		import_metadata[StringName("compressed")] = header_info.compressed;
		import_metadata[StringName("paged_gsq_chunks")] = header_info.paged_chunks;
		import_metadata[StringName("paged_v4")] = paged_file;
		import_metadata[StringName("kept_previous_import")] = kept_previous; // the new one could not be made
		if (!failed_import) { // The file says it itself, and this file is in version control: a full disk here is nobody else's.
			import_metadata[StringName("output_format")] = paged_file ? String("paged_v4") : old_file ? String("streamable")
					: empty_world                                                            ? String("empty")
																							 : String("failed"); // kept from before
		}
		// Why there is no package; empty when there is one.
		import_metadata[StringName("paged_v4_refusal")] = paged_file ? String() : paged_refusal;
		if (write_paged) {
			import_metadata[StringName("paged_v4_builder")] = paged_build.out_of_core ? String("out_of_core") : String("in_memory");
			import_metadata[StringName("paged_v4_in_memory_reason")] = paged_build.in_core_reason;
			import_metadata[StringName("paged_v4_codec")] = paged_build.package.gsq ? String("gsq") : String("none");
			import_metadata[StringName("paged_v4_codec_params")] = paged_build.package.codec_params; // what differs from the default ones
			import_metadata[StringName("paged_v4_codec_reason")] = paged_build.codec_reason;
			import_metadata[StringName("paged_v4_limits")] = paged_build.limits; // empty in memory: the 1 GiB snapshot limit applies
			import_metadata[StringName("paged_v4_tree_sha")] = paged_build.tree_sha;
			// Why the source was written again as a plain world before the build, and the splats that were left out then.
			import_metadata[StringName("paged_v4_rewritten_reason")] = rewritten.reason;
			import_metadata[StringName("paged_v4_island_splats")] = int64_t(island_splats);
			import_metadata[StringName("paged_v4_repaired_splats")] = int64_t(rewritten.report.repaired);
			import_metadata[StringName("paged_v4_dropped_splats")] = int64_t(rewritten.report.dropped);
			import_metadata[StringName("paged_v4_first_dropped_splats")] = rewritten.report.first_dropped;
		}
		// A V4 package reads its node payloads from the file on demand (#1549).
		import_metadata[StringName("payload_mode")] = paged_file ? String("paged_hlod")
				: resident_only                                            ? String("resident_only")
																		   : String("streamable_uncompressed");
		import_metadata[StringName("streamable")] = !resident_only;
		import_metadata[StringName("resident_only_reason")] = resident_only_reason;
		// The V4 header is not read here (its counts are in the package's own layout): take them from the loaded world.
		const bool from_world = paged_file && imported.is_valid();
		import_metadata[StringName("splat_count")] = from_world || failed_import ? static_cast<int64_t>(imported->get_splat_count())
																				 : static_cast<int64_t>(header_info.splat_count);
		import_metadata[StringName("chunk_count")] = imported.is_valid() ? static_cast<int64_t>(imported->get_chunk_count())
																		  : static_cast<int64_t>(header_info.chunk_count);
		import_metadata[StringName("hlod")] = imported.is_valid() ? imported->get_hlod_info() : Dictionary();
		import_metadata[StringName("hlod_skip_reason")] = hlod_skip_reason;
		import_metadata[StringName("sh_degree")] = from_world ? static_cast<int64_t>(imported->get_sh_degree())
															  : static_cast<int64_t>(header_info.sh_degree);
		import_metadata[StringName("sh_first_order")] = from_world ? static_cast<int64_t>(imported->get_sh_first_order_count())
																   : static_cast<int64_t>(header_info.sh_first_order);
		import_metadata[StringName("sh_high_order")] = from_world ? static_cast<int64_t>(imported->get_sh_high_order_count())
																  : static_cast<int64_t>(header_info.sh_high_order);
		*r_metadata = import_metadata;
	}

	return OK;
}

#ifdef TESTS_ENABLED
String ResourceImporterGSplatWorld::paged_staging_dir_for_test(const String &p_dest_file) {
	return gs_world_rewrite::StagingDir::path_for(p_dest_file);
}

void ResourceImporterGSplatWorld::set_in_memory_admission_bytes_for_test(int64_t p_bytes) {
	paged_in_memory_admission_bytes = p_bytes < 0 ? GaussianSplatHlodRuntimeData::CPU_BYTE_LIMIT : uint64_t(p_bytes);
}

void ResourceImporterGSplatWorld::set_rewrite_scan_done_hook_for_test(void (*p_hook)()) {
	gs_world_rewrite::set_scan_done_hook_for_test(p_hook);
}

void ResourceImporterGSplatWorld::set_max_dropped_in_a_row_for_test(int64_t p_splats) {
	gs_world_rewrite::set_max_dropped_in_a_row_for_test(p_splats);
}

String ResourceImporterGSplatWorld::paged_failure_remedy_for_test(const String &p_first_reason, Error p_rewritten_error, const String &p_rewritten_reason) {
	PagedBuild build;
	build.rewritten_error = p_rewritten_error;
	build.limits["deadline_sec"] = 1800;
	return _paged_failure_remedy(build, ERR_OUT_OF_MEMORY, p_first_reason + REWRITE_DID_NOT_HELP + p_rewritten_reason + ")");
}

void ResourceImporterGSplatWorld::set_free_disk_bytes_for_test(int64_t p_bytes) {
	gs_world_rewrite::set_free_disk_bytes_for_test(p_bytes);
}

void ResourceImporterGSplatWorld::set_copy_error_for_test(Error p_error) {
	copy_error_for_test = p_error;
}

void ResourceImporterGSplatWorld::set_lossless_gsq_bytes_for_test(int64_t p_bytes) {
	paged_lossless_gsq_bytes = p_bytes < 0 ? kPagedLosslessGsqBytes : uint64_t(p_bytes);
}

int64_t ResourceImporterGSplatWorld::get_lossless_gsq_bytes() {
	return int64_t(paged_lossless_gsq_bytes);
}

void ResourceImporterGSplatWorld::set_in_memory_payload_bytes_for_test(int64_t p_bytes) {
	paged_in_memory_payload_bytes = p_bytes < 0 ? kPagedInMemoryPayloadBytes : uint64_t(p_bytes);
}
#endif

#endif // TOOLS_ENABLED
