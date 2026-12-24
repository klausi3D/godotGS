#include "resource_importer_gsplatworld.h"

#ifdef TOOLS_ENABLED

#include "core/config/project_settings.h"
#include "core/crypto/crypto_core.h"
#include "core/error/error_macros.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/io/resource_loader.h"
#include "core/os/mutex.h"
#include "core/os/os.h"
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
#include "gs_world_writer.h"
#include <cstdint>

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
	bool finer_than_gsq_defaults = false; // paged_chunks only, see _reads_finer_gsq_parameters()
};

// Whether a GSQ source was encoded with finer parameters than the builder uses, which are always the defaults. The file states
// them in its extension, after the codec id. SH bits, opacity bits and the position step are all the parameters the codec has;
// it stores scale, rotation and colour with a fixed number of bits.
static bool _reads_finer_gsq_parameters(const Ref<FileAccess> &p_file, uint64_t p_extension_offset) {
	const gs_world_writer::CodecParams defaults = gs_world_writer::gsq_v2_codec_params();
	p_file->seek(p_extension_offset + sizeof(uint32_t));
	bool finer = false;
	for (const uint8_t bits : defaults.sh_bits) {
		finer = p_file->get_8() > bits || finer;
	}
	finer = p_file->get_8() > defaults.opacity_bits || finer;
	return !(p_file->get_float() >= defaults.pos_step_m) || finer;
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
			r_info->finer_than_gsq_defaults = header.has_paged_chunks && _reads_finer_gsq_parameters(file, header.prefix_bytes);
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

static Error _copy_binary_file(const String &p_source_file, const String &p_dest_file) {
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

// Loads a plain source resident, bakes its HLOD tree and writes the v3 imported copy with the same
// payload mode as the source (streamable, resident or resident-compressed). The source file is
// only read. r_bake_failed tells a failure to produce the baked file (load, bake, temp save) apart
// from a failure to publish it (the final replace, e.g. #714's ERR_BUSY).
//
// Peak memory: the source payload is resident while the bake runs (snapshot + bake working set,
// three full-sized copies plus merged nodes, scratch and allocator overhead), then two
// full-sized copies while saving. This is copy accounting, not a peak-RSS bound.
// bake_hlod() frees the snapshot after use and retains the source until revision-checked publication.
// Under memory pressure its splat-count-sized allocations fail with ERR_OUT_OF_MEMORY
// (gs_hlod::bake_allocation_probe()) instead of aborting, so the caller's plain-copy fallback runs.
static Error _bake_world_copy(const String &p_source_file, const String &p_dest_file, const GSplatWorldHeaderInfo &p_info,
		bool &r_bake_failed) {
	r_bake_failed = true;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Error load_err = OK;
	Ref<GaussianSplatWorld> world = loader.load_resident(p_source_file, &load_err);
	if (world.is_null()) {
		return load_err != OK ? load_err : ERR_FILE_CORRUPT;
	}
	const Error bake_err = world->bake_hlod();
	if (bake_err != OK) {
		return bake_err;
	}
	ResourceFormatSaverGaussianSplatWorld saver;
	ResourceFormatSaverGaussianSplatWorld::PayloadSaveMode mode = ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_STREAMABLE_UNCOMPRESSED;
	if (p_info.compressed) {
		mode = ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_RESIDENT_COMPRESSED;
	} else if (p_info.resident_payload) {
		mode = ResourceFormatSaverGaussianSplatWorld::SAVE_PAYLOAD_RESIDENT_UNCOMPRESSED;
	}
	// Write a sibling temp file, then replace the destination through the same reader-suspending
	// atomic copy the plain import uses (#714: a world being streamed holds the destination open).
	const String temp_file = p_dest_file + ".hlodtmp";
	Error err = saver.save_with_payload_mode(world, temp_file, mode);
	world.unref();
	if (err == OK) {
		r_bake_failed = false;
		err = _copy_binary_file(temp_file, p_dest_file);
	}
	if (FileAccess::exists(temp_file)) {
		DirAccess::remove_absolute(temp_file);
	}
	return err;
}

// N1b (#1549), 2.2b: the paged V4 output, the default.
//
// Two builders. Out of core: GaussianSplatHlodAutoTree::build() reads the source in runs or pages with a fixed RAM limit; it
// takes every plain v3 source, uncompressed or GSQ. In memory: the source is loaded and baked whole, which the route's
// 1 GiB CPU snapshot limit bounds (hlod_cpu_admission_limit); it takes what the out-of-core builder cannot read (a source
// with a tree, a compressed one, version 1) or cannot keep whole (metadata keys it does not forward, see below), and small
// uncompressed sources (kPagedInMemoryPayloadBytes): both builders write the same bytes, and there it is several times faster.
//
// Both write into a private directory next to the destination. The package there is read back with the strict V4 reader
// before it replaces the destination in one rename (#714), so a failure - including a crash - leaves no half-written file.
// It does not leave a working import: Godot marks the import as failed, and the world does not load until one succeeds. A
// source that cannot become a package is therefore imported as a streamable copy, unless the user asked for the package
// (OUTPUT_FORMAT_AUTOMATIC in the header, _paged_failure_passes() below).
// Between the first reason and that of the rewritten file, in brackets.
static const char *const REWRITE_DID_NOT_HELP = "; writing it again as a plain world did not help (";

struct PagedBuild {
	bool out_of_core = false;
	String in_core_reason; // why the in-memory builder was chosen
	String lost_keys; // source metadata the out-of-core builder would drop
	Error rewritten_error = OK; // of a source that was written again without success; the reason has its cause in brackets
	String tree_sha;
	Dictionary limits;
	bool gsq = false; // the package is GSQ, not exact
	String codec_reason; // of a GSQ source: why it is stored exactly, or why it is not
};

// The staging directory of one destination, deleted with everything in it on every exit. The name depends only on the
// destination: parallel imports never share it, and the next import of the same file removes what a crash left behind.
// It is short because the builder's native renames are subject to the Windows path limit.
struct PagedStagingDir {
	String path;

	static String path_for(const String &p_dest_file) {
		const String native = ProjectSettings::get_singleton()->globalize_path(p_dest_file).simplify_path();
		return native.get_base_dir().path_join(".gsv4_" + native.get_file().md5_text().substr(0, 16));
	}
	static void erase(const String &p_path) {
		if (!DirAccess::dir_exists_absolute(p_path)) {
			return;
		}
		{
			Ref<DirAccess> dir = DirAccess::open(p_path);
			if (dir.is_valid()) {
				dir->erase_contents_recursive();
			}
		}
		DirAccess::remove_absolute(p_path);
	}
	Error create(const String &p_dest_file) {
		const String candidate = path_for(p_dest_file);
		erase(candidate);
		const Error err = DirAccess::make_dir_absolute(candidate);
		if (err == OK) {
			path = candidate;
		}
		return err;
	}
	~PagedStagingDir() {
		if (path.is_empty()) {
			return;
		}
		erase(path);
		if (DirAccess::dir_exists_absolute(path)) {
			WARN_PRINT(vformat("GaussianSplatWorld importer could not remove its staging directory %s; the next import of this file will.", path));
		}
	}
};

// Limits of one out-of-core build. They follow from the source alone, never from this machine, because the import metadata
// states them and the .import file is usually under version control.
// - RAM: 4 GiB reserved at most. The builder admits fewer workers before it refuses, and what it really uses is far less.
// - Scratch and output: upper bounds of what the builder can write for this many splats, so they stop a runaway build and
//   not a legitimate one. Scratch: a sorted copy (one record and an index per splat) plus every leaf, interior and
//   frontier payload once on disk (order_pass_rest_bound). Output: leaves, interiors, page padding, sidecar. What really
//   limits an import is the free disk space: the builder checks it before every write and keeps 64 MiB free.
// - Deadline: an editor import cannot be cancelled, so a build that hangs must end by itself. Half an hour plus 400 us per
//   splat is over ten times the measured time.
constexpr uint64_t kPagedMaxRamBytes = uint64_t(4) << 30;
constexpr uint32_t kPagedTileSplats = 65536u; // the size of a tile does not change the tree, only memory and reads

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

// A GSQ source is stored exactly while its package is at most this large. Packing it as GSQ again rounds every value a second
// time, and a tree node has a wider range of values than a source page, so its steps are coarser (GSQ_AGAIN_EFFECT below has the
// measurement). Exact packages are five to eight times as large. 1 GiB is 2.8 million splats of SH degree 3: a world of that size
// may cost that much disk and export size. A larger one usually is GSQ because of its size, so an automatic import keeps it in
// the old format, bit for bit, and only an explicit choice of the package packs it again.
constexpr uint64_t kPagedLosslessGsqBytes = uint64_t(1) << 30;
#ifdef TESTS_ENABLED
static uint64_t paged_lossless_gsq_bytes = kPagedLosslessGsqBytes;
#else
constexpr uint64_t paged_lossless_gsq_bytes = kPagedLosslessGsqBytes;
#endif

static uint64_t _source_splat_bytes(const GSplatWorldHeaderInfo &p_info) {
	return sizeof(Gaussian) + uint64_t(p_info.sh_high_order) * sizeof(Vector3);
}

// Upper estimate of an exact package, from the header: every splat, and a third more in the interior nodes, which is the bound
// the builder reserves (order_pass_rest_bound). Measured with 70,000 splats: a tenth more.
static uint64_t _exact_package_bytes(const GSplatWorldHeaderInfo &p_info) {
	return uint64_t(p_info.splat_count) * _source_splat_bytes(p_info) / 3u * 4u;
}

static Dictionary _paged_build_limits(const GSplatWorldHeaderInfo &p_info) {
	const uint64_t splats = p_info.splat_count;
	const uint64_t splat_bytes = _source_splat_bytes(p_info);
	const uint64_t base = uint64_t(1) << 30;
	Dictionary limits;
	limits["max_ram_bytes"] = int64_t(kPagedMaxRamBytes);
	limits["max_scratch_bytes"] = int64_t(base + splats * (4u * splat_bytes + 512u));
	limits["max_output_bytes"] = int64_t(base + splats * (2u * splat_bytes + 512u));
	limits["deadline_sec"] = int64_t(1800u + splats / 2500u);
	return limits;
}

// The world metadata of a plain v3 source, read without loading the world.
static Error _read_source_metadata(const String &p_source_file, const GSplatWorldHeaderInfo &p_info, Dictionary &r_metadata, String &r_reason) {
	if (p_info.metadata_size == 0u) {
		return OK;
	}
	// The allowance for parsed JSON the builder's sources use.
	if (p_info.metadata_size > kPagedMaxRamBytes / 128u) {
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
			return OK;
		}
	}
	r_reason = "paged_v4_source_metadata_unreadable";
	return ERR_FILE_CORRUPT;
}

// Island ids in a source's PLY side data make the builder cut those splats out into separate world files. An import has
// one output, so they would leave the world without a trace.
static bool _source_has_islands(const Dictionary &p_metadata) {
	const Variant side = p_metadata.get("gs_ply_semantics", Variant());
	if (side.get_type() != Variant::DICTIONARY || (int64_t(Dictionary(side).get("fields", 0)) & 4) == 0) {
		return false;
	}
	const Array ids = Dictionary(side).get("island_ids", Array());
	for (const Variant &id : ids) {
		if (int64_t(id) != 0) {
			return true;
		}
	}
	return false;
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
	r_build.limits = _paged_build_limits(p_info);
	Dictionary metadata;
	const Error err = _read_source_metadata(p_source_file, p_info, metadata, r_reason);
	if (err != OK) {
		return err;
	}
	// The keys both builder sources forward (io/gs_auto_tree_source.cpp).
	PackedStringArray lost;
	for (const Variant &key : metadata.keys()) {
		const String name = key;
		if (name != "regions" && name != "islands" && name != "gs_ply_semantics") {
			lost.push_back(name);
		}
	}
	if (!lost.is_empty()) {
		r_build.lost_keys = String(", ").join(lost);
		if (p_info.paged_chunks) {
			r_reason = "paged_v4_metadata_not_carried: " + r_build.lost_keys;
			return ERR_UNAVAILABLE;
		}
		r_build.in_core_reason = "source_metadata: " + r_build.lost_keys;
		r_build.limits.clear();
		return _admit_in_memory(p_info, r_reason);
	}
	if (_source_has_islands(metadata)) {
		r_reason = "paged_v4_islands_unsupported";
		return ERR_UNAVAILABLE;
	}
	if (!p_info.paged_chunks && uint64_t(p_info.splat_count) * _source_splat_bytes(p_info) <= paged_in_memory_payload_bytes) {
		r_build.in_core_reason = "small_source";
		r_build.limits.clear();
		return OK;
	}
	if (p_info.paged_chunks) {
		// The builder always uses the default parameters, so a source with finer ones is stored exactly at any size.
		r_build.gsq = !p_info.finer_than_gsq_defaults && _exact_package_bytes(p_info) > paged_lossless_gsq_bytes;
		r_build.codec_reason = p_info.finer_than_gsq_defaults ? "source_finer_than_gsq_defaults"
				: r_build.gsq                             ? "gsq_source_over_lossless_limit"
														  : "gsq_source_within_lossless_limit";
	}
	r_build.out_of_core = true;
	return OK;
}

// The builder runs one job per process; imports run on several editor threads. Held only around build(), which runs on its
// own threads: waiting for the WorkerThreadPool under it could start another import on this thread and deadlock.
static BinaryMutex paged_build_mutex;

// Peak memory: the builder's reservation, at most kPagedMaxRamBytes, whatever the size of the world. Temporary disk: the
// builder's scratch and the staged package, all inside the staging directory.
static Error _build_paged_out_of_core(const String &p_source_file, const String &p_staged_file, PagedBuild &r_build, String &r_reason) {
	Dictionary options;
	options["scratch_dir"] = p_staged_file.get_base_dir();
	options["codec"] = r_build.gsq ? "gsq" : "none";
	options["max_tile_splats"] = int64_t(kPagedTileSplats);
	options["worker_count"] = int64_t(CLAMP(OS::get_singleton()->get_processor_count() - 1, 1, 4));
	// Identifies who built the tree; the builder adds the source's own SHA-256.
	options["source_fingerprint"] = vformat("godotgs gsplatworld importer, format version %d", ResourceImporterGSplatWorld::FORMAT_VERSION).sha256_text();
	options["limits"] = r_build.limits;
	GS_LOG_INFO_DEFAULT(vformat("GaussianSplatWorld importer builds a paged V4 package from %s out of core. This can take minutes "
								"and cannot be cancelled.",
			p_source_file));
	Dictionary report;
	{
		MutexLock lock(paged_build_mutex);
		report = GaussianSplatHlodAutoTree::build(p_source_file, p_staged_file, options);
	}
	r_reason = report.get("reason", "");
	r_build.tree_sha = report.get("tree_sha", "");
	return Error(int(report.get("error", FAILED)));
}

// Peak memory: the bake path's (the source payload resident, three full-sized copies while the bake runs), then the
// runtime snapshot the writer captures (charged against GaussianSplatHlodRuntimeData::CPU_BYTE_LIMIT) next to the
// resident world.
static Error _build_paged_in_core(const String &p_source_file, const String &p_staged_file, const GSplatWorldHeaderInfo &p_info,
		String &r_reason) {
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
		const PagedStagingDir &p_staging, PagedBuild &r_build, String &r_reason) {
	const String staged_file = p_staging.path.path_join("w.gsplatworld");
	Error err = r_build.out_of_core ? _build_paged_out_of_core(p_source_file, staged_file, r_build, r_reason)
							  : _build_paged_in_core(p_source_file, staged_file, p_info, r_reason);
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
	PagedStagingDir staging;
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
// from the loader's own payload interface, so the file holds what the old format would draw. Peak memory: one run of splats. A
// compressed or resident source is loaded whole first, as every import of it does, so its size is not bounded here.
struct RewrittenSource {
	uint32_t splats = 0; // of the source
	uint32_t repaired = 0; // a field that draws nothing by itself was not finite and got the value the renderer takes for it
	uint32_t dropped = 0; // not finite, left out
	PackedInt64Array first_dropped; // their first indices in the source's splat order
	String reason; // why the source was not taken as it is
};

constexpr uint32_t kRewriteRunSplats = 4096u;
constexpr int kReportedDroppedSplats = 8;

// Training and conversion leave single splats that are not finite; they draw nothing, so leaving them out changes nothing. Damage
// to a file hits whole blocks: one lost run of 4096 splats is one in 250 of a world of a million. One in 1000 lies between
// the two. A world of a few hundred splats may have a handful whatever its size, so up to 16 are always accepted.
static uint32_t _max_dropped_splats(uint32_t p_splats) {
	return MAX(16u, p_splats / 1000u);
}
// In a world of many millions one lost block stays under that share, so its length counts as well: a quarter of a block in a row
// is damage. Below 1,024,000 splats the share is the tighter limit.
constexpr uint32_t kMaxDroppedInARow = 1024u;
#ifdef TESTS_ENABLED
static uint32_t max_dropped_in_a_row = kMaxDroppedInARow;
#else
constexpr uint32_t max_dropped_in_a_row = kMaxDroppedInARow;
#endif

enum class SplatState { FINITE, REPAIRED, BROKEN };

// Broken is what the renderer draws as nothing (gaussian_render_fields_finite() and the SH check in pack_gaussian()). The other
// fields that a tree builder checks (finite_gaussian() in core/gaussian_splat_hlod_tiled_bake.cpp) are visible in no such way: the
// renderer takes zero for them, and so does this.
static SplatState _check_splat(Gaussian &r_g, const Vector3 *p_sh_high, uint32_t p_high) {
	// The bits, because the module is compiled with -ffast-math on some platforms, which may fold std::isfinite() away.
	const auto finite = [](const float *p_values, uint32_t p_count) {
		for (uint32_t i = 0; i < p_count; ++i) {
			uint32_t bits;
			memcpy(&bits, p_values + i, sizeof(bits));
			if ((bits & 0x7f800000u) == 0x7f800000u) {
				return false;
			}
		}
		return true;
	};
	static_assert(sizeof(Vector3) == 3 * sizeof(float) && sizeof(Quaternion) == 4 * sizeof(float) && sizeof(Color) == 4 * sizeof(float));
	if (!finite(&r_g.position.x, 3) || !finite(&r_g.scale.x, 3) || !finite(&r_g.rotation.x, 4) || !finite(&r_g.opacity, 1) ||
			!finite(&r_g.sh_dc.r, 4) || !finite(&r_g.sh_1[0].x, 9) || (p_high > 0u && !finite(&p_sh_high[0].x, p_high * 3u))) {
		return SplatState::BROKEN;
	}
	SplatState state = SplatState::FINITE;
	for (float *value : { &r_g.normal.x, &r_g.normal.y, &r_g.normal.z, &r_g.area, &r_g.stroke_age, &r_g.brush_axes.x, &r_g.brush_axes.y }) {
		if (!finite(value, 1)) {
			*value = 0.0f; // each by itself: the rest of a normal stays, as in the renderer
			state = SplatState::REPAIRED;
		}
	}
	return state;
}

// The PLY side data lists one value per splat, in the order of the file.
static Dictionary _without_dropped_side_data(const Dictionary &p_metadata, uint32_t p_splats, const LocalVector<uint32_t> &p_dropped) {
	if (p_dropped.is_empty() || p_metadata.get("gs_ply_semantics", Variant()).get_type() != Variant::DICTIONARY) {
		return p_metadata;
	}
	Dictionary metadata = p_metadata.duplicate();
	Dictionary side = Dictionary(p_metadata["gs_ply_semantics"]).duplicate();
	for (const Variant &key : side.keys()) {
		if (!side[key].is_array()) {
			continue;
		}
		const Array values = side[key];
		if (uint32_t(values.size()) != p_splats) {
			continue;
		}
		Array kept;
		uint32_t next = 0;
		for (uint32_t i = 0; i < p_splats; ++i) {
			if (next < p_dropped.size() && p_dropped[next] == i) {
				++next;
			} else {
				kept.push_back(values[i]);
			}
		}
		side[key] = kept;
	}
	metadata["gs_ply_semantics"] = side;
	return metadata;
}

#ifdef TESTS_ENABLED
static int64_t rewrite_free_disk_bytes = -1; // >= 0 replaces the real free space
static void (*rewrite_scan_done_hook)() = nullptr; // called between the first pass over the source and the others
#endif

// ERR_SKIP: p_needs_change is set and every splat is finite, so a rewritten file would fail like the source.
static Error _rewrite_source_as_read(const String &p_source_file, const String &p_rewritten_file, bool p_needs_change, bool p_has_tree, RewrittenSource &r_rewritten,
		String &r_reason) {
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
	const Ref<ChunkPayloadSource> streamed = world->get_chunk_payload_source();
	const Ref<GaussianData> resident = world->get_gaussian_data();
	const uint32_t splats = world->get_splat_count();
	const uint32_t high = world->get_sh_high_order_count();
	LocalVector<Gaussian> gaussians;
	LocalVector<Vector3> sh;
	const auto read = [&](uint32_t p_first, uint32_t p_count) {
		uint32_t first_order = 0, high_order = 0;
		const bool ok = streamed.is_valid() ? streamed->capture_chunk_snapshot(p_first, p_count, gaussians, sh, first_order, high_order)
				: resident.is_valid()       ? resident->capture_chunk_snapshot(p_first, p_count, gaussians, sh, first_order, high_order)
											: false;
		return ok && high_order == high && gaussians.size() == p_count && uint64_t(sh.size()) == uint64_t(p_count) * high;
	};
	const auto check = [&](uint32_t p_index) {
		return _check_splat(gaussians[p_index], high > 0u ? sh.ptr() + uint64_t(p_index) * high : nullptr, high);
	};
	// The file is read three times: to count, for the splats and for their SH. All three must see the same source.
	struct Digest {
		uint8_t bytes[32] = {};
	};
	const auto digest = [&]() {
		Digest result;
		CryptoCore::SHA256Context hash;
		hash.start();
		hash.update(reinterpret_cast<const uint8_t *>(gaussians.ptr()), size_t(gaussians.size()) * sizeof(Gaussian));
		if (high > 0u) {
			hash.update(reinterpret_cast<const uint8_t *>(sh.ptr()), size_t(sh.size()) * sizeof(Vector3));
		}
		hash.finish(result.bytes);
		return result;
	};
	LocalVector<Digest> digests;

	r_rewritten.splats = splats;
	LocalVector<uint32_t> dropped;
	AABB bounds;
	bool first = true;
	uint32_t in_a_row = 0, longest = 0;
	for (uint32_t start = 0; start < splats; start += kRewriteRunSplats) {
		const uint32_t count = MIN(kRewriteRunSplats, splats - start);
		if (!read(start, count)) {
			r_reason = "paged_v4_source_read_failed";
			return ERR_FILE_CANT_READ;
		}
		digests.push_back(digest());
		for (uint32_t i = 0; i < count; ++i) {
			const SplatState state = check(i);
			if (state != SplatState::BROKEN) {
				in_a_row = 0;
				r_rewritten.repaired += state == SplatState::REPAIRED ? 1u : 0u;
				if (first) {
					bounds = AABB(gaussians[i].position, Vector3());
					first = false;
				} else {
					bounds.expand_to(gaussians[i].position);
				}
				continue;
			}
			longest = MAX(longest, ++in_a_row);
			++r_rewritten.dropped;
			if (r_rewritten.first_dropped.size() < kReportedDroppedSplats) {
				r_rewritten.first_dropped.push_back(int64_t(start) + i);
			}
			if (r_rewritten.dropped <= _max_dropped_splats(splats)) {
				dropped.push_back(start + i);
			}
		}
	}
	if (r_rewritten.dropped > _max_dropped_splats(splats) || longest > max_dropped_in_a_row || r_rewritten.dropped == splats) {
		r_reason = vformat("paged_v4_too_many_splats_not_finite: %d of %d", r_rewritten.dropped, splats) +
				(longest > max_dropped_in_a_row ? vformat(", %d in a row", longest) : String());
		return ERR_FILE_CORRUPT;
	}
	if (p_needs_change && r_rewritten.dropped == 0u && r_rewritten.repaired == 0u) {
		return ERR_SKIP;
	}
#ifdef TESTS_ENABLED
	if (rewrite_scan_done_hook) {
		rewrite_scan_done_hook();
	}
#endif

	const uint32_t kept = splats - r_rewritten.dropped;
	{
		// The rewritten file, the package, and the builder's sorted copy of the splats (one index each). A source with a tree is
		// in spatial order already, so the builder makes no copy of it. It checks its own needs again before it writes.
		const uint64_t payload = uint64_t(kept) * (sizeof(Gaussian) + uint64_t(high) * sizeof(Vector3));
		const uint64_t sorted_copy = p_has_tree ? 0u : payload + uint64_t(kept) * sizeof(uint32_t);
		const uint64_t needed = payload + payload / 3u * 4u + sorted_copy + gs_world_writer::kDefaultFreeDiskMargin;
		const Ref<DirAccess> dir = DirAccess::open(p_rewritten_file.get_base_dir());
		uint64_t free_bytes = dir.is_valid() ? dir->get_space_left() : 0u;
#ifdef TESTS_ENABLED
		if (rewrite_free_disk_bytes >= 0) {
			free_bytes = uint64_t(rewrite_free_disk_bytes);
		}
#endif
		if (needed > free_bytes) {
			r_reason = vformat("paged_v4_rewrite_disk: needs %d MiB, %d MiB free", int64_t(needed >> 20) + 1, int64_t(free_bytes >> 20));
			return ERR_FILE_CANT_WRITE;
		}
	}
	gs_world_writer::PlainSpec spec;
	spec.splat_count = kept;
	spec.sh_degree = world->get_sh_degree();
	spec.sh_first_order = world->get_sh_first_order_count();
	spec.sh_high_order = high;
	spec.is_2d = world->get_2d_mode();
	spec.bounds = bounds;
	spec.chunk_count = (splats + kRewriteRunSplats - 1u) / kRewriteRunSplats;
	spec.metadata = _without_dropped_side_data(world->get_metadata(), splats, dropped);
	gs_world_writer::Writer writer;
	err = writer.begin_plain(p_rewritten_file, spec, gs_world_writer::CodecParams(), gs_world_writer::SourceMode::REITERABLE,
			gs_world_writer::Limits::unbounded());
	while (err == OK && writer.current_pass() != gs_world_writer::Writer::kNoPass) {
		for (uint32_t start = 0; start < splats && err == OK; start += kRewriteRunSplats) {
			const uint32_t count = MIN(kRewriteRunSplats, splats - start);
			if (!read(start, count)) {
				r_reason = "paged_v4_source_read_failed";
				return ERR_FILE_CANT_READ;
			}
			const Digest now = digest();
			if (memcmp(now.bytes, digests[start / kRewriteRunSplats].bytes, sizeof(now.bytes)) != 0) {
				r_reason = "paged_v4_source_changed";
				return ERR_BUSY;
			}
			uint32_t written = 0;
			for (uint32_t i = 0; i < count; ++i) {
				if (check(i) == SplatState::BROKEN) {
					continue;
				}
				if (written != i) {
					gaussians[written] = gaussians[i];
					for (uint32_t c = 0; c < high; ++c) {
						sh[uint64_t(written) * high + c] = sh[uint64_t(i) * high + c];
					}
				}
				++written;
			}
			gs_world_writer::ChunkDesc chunk;
			chunk.bounds = bounds;
			err = writer.append_chunk(chunk, gaussians.ptr(), high > 0u ? sh.ptr() : nullptr, written);
		}
	}
	if (err == OK) {
		err = writer.finalize();
	}
	if (err != OK) {
		r_reason = "paged_v4_rewrite_failed: " + writer.get_report().reason;
	}
	return err;
}

// Whether writing the source again may give a package after p_reason. p_needs_change: only if a splat is not finite.
static bool _rewrite_may_help(const GSplatWorldHeaderInfo &p_info, const PagedBuild &p_build, Error p_error, const String &p_reason,
		bool &r_needs_change) {
	if (p_info.paged_chunks) {
		return false; // GSQ holds finite values only, and the builder reads it at any size.
	}
	if (p_reason.contains("hlod_cpu_admission_limit") || p_reason.contains("hlod_cpu_chunk_limit")) {
		r_needs_change = false;
		return p_build.lost_keys.is_empty(); // Metadata that the out-of-core builder drops keeps a source in memory.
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
	PagedStagingDir staging;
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
		r_build.lost_keys = build.lost_keys;
		r_build.limits = build.limits;
		return;
	}
	r_error = err;
	r_reason = reason;
	r_build = build;
	r_rewritten = rewritten;
}

// Whether the build failed because files could not be opened, written or replaced, the source changed meanwhile, or another
// build was running. That is an error in every format, and the user has to act. After every other failure an automatic import
// writes the old format. Most of those causes come back each time. A lack of memory, the deadline and a source that was not
// read to its end may not, but a world in the old format is better than none, and the warning says how to try again.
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

// Four real captures of 0.3 to 2 million splats, SH degree 3, spatial order, GSQ with default parameters; the 99th percentile of
// the largest colour change over 256 view directions. The first rounding, capture to GSQ, is as large.
static const char *const GSQ_AGAIN_EFFECT = "Packing a GSQ world again rounds every value a second time. In four real captures that "
											"changed the colour of one splat in a hundred by more than 10 to 15 of 255, seen from its worst direction.";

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
		return String("This source is packaged in memory, and it is over the HLOD route's CPU snapshot limit of 1 GiB there "
					  "(measured: under 1,000,000 splats of SH degree 0). ") +
				(p_build.lost_keys.is_empty()
								? String("An uncompressed or GSQ world of format version 3 without an HLOD tree has no such limit: export the "
										 "world in that form and import it.")
								: vformat("The importer keeps it in memory because the out-of-core builder would drop its world metadata "
										  "(%s). Remove these keys and import again.",
										  p_build.lost_keys));
	}
	if (p_reason.begins_with("paged_v4_metadata_not_carried")) {
		return "The out-of-core builder would drop these world metadata keys, and a GSQ world has no other way. Remove them from the source and import again.";
	}
	if (p_reason == "paged_v4_islands_unsupported") {
		return String("The source marks splats as islands, which become separate files. Build it with GaussianSplatHlodAutoTree.build() and its "
					  "island_output_dir option.") +
				(p_rewritten ? " It takes only an uncompressed or GSQ source without a tree: export the world in that form first." : "");
	}
	if (p_reason == "paged_v4_instanced_tree_unsupported") {
		return "The source's HLOD tree has instances or top-level nodes, which a package cannot hold. Export the world without its tree; the import builds a new one.";
	}
	if (p_reason == "gsq_source_over_lossless_limit") {
		return vformat("An exact package of this GSQ world could need more than %d MiB. %s To accept that, set 'Hlod > World Format' to Paged V4 "
					   "Package. To keep every value, build the package with GaussianSplatHlodAutoTree.build() and the option codec = \"none\".",
				int64_t(paged_lossless_gsq_bytes >> 20), GSQ_AGAIN_EFFECT);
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
	return !remedy.is_empty() ? remedy : String("The source holds values that an HLOD tree cannot be built from, for example a splat that is not finite, or the file is "
												"damaged. Remove such splats, export the world again and import it.");
}

// Godot marks a failed import as invalid. The world then does not load, whatever file is left from before, and the editor does
// not try again by itself.
static const char *const IMPORT_FAILED_EFFECT = "The world does not load until an import succeeds: select the file in the FileSystem "
												"dock, open the Import dock and press Reimport.";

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

bool ResourceImporterGSplatWorld::are_import_settings_valid(const String &p_path, const Dictionary &p_meta) const {
	(void)p_path;
	return int(p_meta.get("importer_format_version", 0)) == FORMAT_VERSION;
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
	(void)p_preset;
	r_options->push_back(ImportOption(PropertyInfo(Variant::INT, OPTION_WORLD_FORMAT, PROPERTY_HINT_ENUM,
											  "Automatic (paged V4 package if possible):2,Paged V4 Package:1,Streamable Copy (old chunk route):0"),
			OUTPUT_FORMAT_AUTOMATIC));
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

	GSplatWorldHeaderInfo header_info;
	Error validation_err = _validate_gsplatworld_header(p_source_file, &header_info);
	if (validation_err != OK) {
		GS_LOG_ERROR_DEFAULT(vformat("GaussianSplatWorld importer rejected invalid payload %s (error %d)",
				p_source_file, validation_err));
		return validation_err;
	}
	String save_path = p_save_path + "." + get_save_extension();
	const Variant *output_option = p_options.getptr(StringName(OPTION_WORLD_FORMAT));
	const int output_format = output_option == nullptr ? int(OUTPUT_FORMAT_AUTOMATIC) : int(*output_option);
	bool paged_output = output_format != OUTPUT_FORMAT_STREAMABLE; // false as well after an automatic import fell back
	// Plain sources are baked into a v3 HLOD imported copy (ADR §7). HLOD sources (already baked) and
	// empty worlds are copied unchanged.
	// An in-place import (destination == source) must not rewrite the user's source file (ADR §7:
	// "the source file is not touched"); it keeps the plain, byte-preserving copy.
	const bool in_place = ProjectSettings::get_singleton()->globalize_path(save_path).simplify_path() ==
			ProjectSettings::get_singleton()->globalize_path(p_source_file).simplify_path();
	// Paged V4 output. Two sources are copied unchanged: a V4 source, which is a paged package already, and a world without
	// splats, which has nothing to draw and nothing to build a tree from.
	const bool empty_world = !header_info.paged_v4 && !header_info.has_hlod && header_info.splat_count == 0u;
	bool write_paged = paged_output && !header_info.paged_v4 && !empty_world;
	PagedBuild paged_build;
	RewrittenSource rewritten;
	String paged_refusal;
	LargeImportTurn turn;
	const uint64_t payload_bytes = uint64_t(header_info.splat_count) * _source_splat_bytes(header_info);
	// Loads a source once before anything is written from it: a valid-looking v1 header can still fail the loader's SH checks. The out-of-core builder checks every byte of its source itself, and this load would hold
	// a source marked resident whole in memory.
	const auto validate_source = [&]() {
		turn.take(payload_bytes);
		ResourceFormatLoaderGaussianSplatWorld source_loader;
		Error source_err = OK;
		const Ref<Resource> source_world = source_loader.load(p_source_file, "", &source_err);
		if (source_world.is_valid()) {
			return OK;
		}
		const Error final_err = source_err != OK ? source_err : ERR_FILE_CORRUPT;
		GS_LOG_ERROR_DEFAULT(vformat("GaussianSplatWorld importer rejected invalid payload %s (error %d). %s", p_source_file, final_err,
				IMPORT_FAILED_EFFECT));
		return final_err;
	};
	if (write_paged) {
		Error paged_err = ERR_INVALID_PARAMETER;
		if (in_place) {
			paged_refusal = "paged_v4_destination_is_source";
		} else {
			paged_err = _plan_paged_build(p_source_file, header_info, paged_build, paged_refusal);
			if (paged_err == OK && paged_build.gsq && output_format == OUTPUT_FORMAT_AUTOMATIC) {
				// Possible, but it would make the world worse, and that takes a choice.
				paged_refusal = paged_build.codec_reason;
				paged_err = ERR_UNAVAILABLE;
			}
			if (paged_err == OK && !paged_build.out_of_core) {
				const Error source_err = validate_source();
				if (source_err != OK) {
					return source_err;
				}
			}
			if (paged_err == OK) {
				paged_err = _write_paged_world_copy(p_source_file, save_path, header_info, paged_build, paged_refusal);
			}
			bool needs_change = false;
			if (paged_err != OK && _rewrite_may_help(header_info, paged_build, paged_err, paged_refusal, needs_change)) {
				turn.take(payload_bytes);
				_build_from_rewritten_source(p_source_file, save_path, needs_change, header_info.has_hlod, turn, paged_build, rewritten, paged_err, paged_refusal);
			}
		}
		if (paged_err != OK) {
			const String remedy = _paged_failure_remedy(paged_build, paged_err, paged_refusal);
			const bool passes = _paged_failure_passes(paged_err, paged_refusal);
			if (output_format != OUTPUT_FORMAT_AUTOMATIC || in_place || passes) {
				// Loud and specific, at error level through the engine channel (MF-2).
				ERR_PRINT(vformat("GaussianSplatWorld importer could not write %s as a paged V4 package (%s, error %d). %s %s%s",
						p_source_file, paged_refusal, paged_err, IMPORT_FAILED_EFFECT, remedy,
						in_place ? String()
								 : String(" Until then, 'Hlod > World Format' set to Streamable Copy imports it in the old format. That needs "
										  "much less disk space, and such a world draws only while no splat object is visible.")));
				return paged_err;
			}
			const Error source_err = validate_source();
			if (source_err != OK) {
				return source_err;
			}
			WARN_PRINT(vformat("GaussianSplatWorld importer: %s was not built as a paged V4 package (%s, error %d). It is imported as a "
							   "Streamable Copy, the old format, so the world still loads. It draws on the old chunk route, and only while no "
							   "splat object is visible. %s",
					p_source_file, paged_refusal, paged_err, remedy));
			gs_hlod_world_route_check::first_log_of_import_refusal(p_source_file, paged_refusal);
			paged_output = false;
			write_paged = false;
		}
	} else {
		const Error source_err = validate_source();
		if (source_err != OK) {
			return source_err;
		}
	}
	const Variant *legacy_option = p_options.getptr(StringName(LEGACY_OPTION_OUTPUT_FORMAT));
	if (write_paged && legacy_option != nullptr && int(*legacy_option) == OUTPUT_FORMAT_STREAMABLE) {
		WARN_PRINT(vformat("GaussianSplatWorld importer: %s is imported as a paged V4 package now, so that it draws on the HLOD route "
						   "together with splat objects. Its stored 'Hlod > Output Format = Streamable Copy' is ignored: earlier versions "
						   "stored that value for every world. To keep the old format, set 'Hlod > World Format' to Streamable Copy and "
						   "reimport; the HLOD route does not draw such a world.",
				p_source_file));
	}
	if (rewritten.dropped > 0u) {
		String first;
		for (int64_t index : rewritten.first_dropped) {
			first += (first.is_empty() ? "" : ", ") + itos(index);
		}
		WARN_PRINT(vformat("GaussianSplatWorld importer: %d of the %d splats in %s are not finite numbers (index %s%s). They draw nothing and are left "
						   "out of the imported world. The source file is unchanged.",
				rewritten.dropped, rewritten.splats, p_source_file, first,
				rewritten.dropped > uint32_t(rewritten.first_dropped.size()) ? String(" and more") : String()));
	}
	if (rewritten.repaired > 0u) {
		WARN_PRINT(vformat("GaussianSplatWorld importer: %d splats in %s have a normal, area or brush value that is not a finite number. The imported "
						   "world has zero there, as the renderer takes it. The source file is unchanged.",
				rewritten.repaired, p_source_file));
	}
	if (write_paged && paged_build.gsq) {
		WARN_PRINT(vformat("GaussianSplatWorld importer: %s is packed as GSQ again, because its exact package could need more than %d MiB. %s To "
						   "keep every value, build the package with GaussianSplatHlodAutoTree.build() and the option codec = \"none\", or set "
						   "'Hlod > World Format' to Streamable Copy, which draws only while no splat object is visible.",
				p_source_file, int64_t(paged_lossless_gsq_bytes >> 20), GSQ_AGAIN_EFFECT));
	}
	// A paged-GSQ source (bit 7) is copied unchanged: baking would re-save it uncompressed.
	const bool bake = !paged_output && !header_info.has_hlod && !header_info.paged_chunks && header_info.splat_count > 0u && !in_place;
	Error err = OK;
	String hlod_skip_reason;
	Error hlod_bake_error = OK;
	if (write_paged) {
		hlod_skip_reason = "paged_v4_written";
	} else if (bake) {
		bool bake_failed = false;
		err = _bake_world_copy(p_source_file, save_path, header_info, bake_failed);
		if (err != OK && bake_failed) {
			// A world that imported before the HLOD bump must still import: fall back to the plain
			// (tree-less) copy, which renders through the tree-less path (ADR §6.5), and say so.
			// MF-2: say so at error level through the engine channel. A GS_LOG warning can be filtered by
			// the logging verbosity, and without a tree the world silently stays off the HLOD route (on the
			// chunk-streaming route under the default route_policy, lod/hlod_auto_route.h plan_world). The
			// cause is also kept in the import metadata (hlod_bake_error).
			ERR_PRINT(vformat("GaussianSplatWorld importer could not bake an HLOD tree for %s (error %d); "
							  "imported it WITHOUT one. It renders without HLOD level of detail (on the chunk-streaming "
							  "route under the default route policy) until the source is fixed and reimported.",
					p_source_file, err));
			hlod_skip_reason = String("bake_failed");
			hlod_bake_error = err;
			err = _copy_binary_file(p_source_file, save_path);
		}
	} else {
		hlod_skip_reason = header_info.paged_v4 ? String("paged_v4_source")
				: header_info.has_hlod             ? String("source_already_hlod")
				: header_info.paged_chunks          ? String("paged_gsq_source")
				: in_place                          ? String("destination_is_source")
													: String("empty_world");
		err = _copy_binary_file(p_source_file, save_path);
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
		GS_LOG_ERROR_DEFAULT(vformat("GaussianSplatWorld importer failed to %s %s -> %s (error %d). %s",
				bake ? "bake" : "copy", p_source_file, save_path, err, IMPORT_FAILED_EFFECT));
		return err;
	}
	turn.end();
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
	if (header_info.paged_v4 || write_paged) {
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
		const bool resident_only = !write_paged && (header_info.compressed || header_info.resident_payload);
		const String resident_only_reason = !resident_only ? String()
				: header_info.compressed                   ? String("compressed_world_has_no_random_access_chunks")
														   : String("explicit_resident_payload");
		Dictionary import_metadata;
		import_metadata[StringName("importer_format_version")] = FORMAT_VERSION; // are_import_settings_valid()
		import_metadata[StringName("source_path")] = p_source_file;
		import_metadata[StringName("resource_path")] = save_path;
		import_metadata[StringName("compressed")] = header_info.compressed;
		import_metadata[StringName("paged_gsq_chunks")] = header_info.paged_chunks;
		import_metadata[StringName("paged_v4")] = header_info.paged_v4 || write_paged;
		import_metadata[StringName("output_format")] = paged_output ? String("paged_v4") : String("streamable");
		// Why an automatic import wrote the old format; empty when it did not.
		import_metadata[StringName("paged_v4_refusal")] = paged_output ? String() : paged_refusal;
		if (write_paged) {
			import_metadata[StringName("paged_v4_builder")] = paged_build.out_of_core ? String("out_of_core") : String("in_memory");
			import_metadata[StringName("paged_v4_in_memory_reason")] = paged_build.in_core_reason;
			import_metadata[StringName("paged_v4_codec")] = paged_build.gsq ? String("gsq") : String("none");
			import_metadata[StringName("paged_v4_codec_reason")] = paged_build.codec_reason;
			import_metadata[StringName("paged_v4_limits")] = paged_build.limits; // empty in memory: the 1 GiB snapshot limit applies
			import_metadata[StringName("paged_v4_tree_sha")] = paged_build.tree_sha;
			// Why the source was written again as a plain world before the build, and the splats that were left out then.
			import_metadata[StringName("paged_v4_rewritten_reason")] = rewritten.reason;
			import_metadata[StringName("paged_v4_repaired_splats")] = int64_t(rewritten.repaired);
			import_metadata[StringName("paged_v4_dropped_splats")] = int64_t(rewritten.dropped);
			import_metadata[StringName("paged_v4_first_dropped_splats")] = rewritten.first_dropped;
		}
		// A V4 package reads its node payloads from the file on demand (#1549).
		import_metadata[StringName("payload_mode")] = (header_info.paged_v4 || write_paged) ? String("paged_hlod")
				: resident_only                                            ? String("resident_only")
																		   : String("streamable_uncompressed");
		import_metadata[StringName("streamable")] = !resident_only;
		import_metadata[StringName("resident_only_reason")] = resident_only_reason;
		// The V4 header is not read here (its counts are in the package's own layout): take them from the loaded world.
		const bool from_world = (header_info.paged_v4 || write_paged) && imported.is_valid();
		import_metadata[StringName("splat_count")] = from_world ? static_cast<int64_t>(imported->get_splat_count())
																: static_cast<int64_t>(header_info.splat_count);
		import_metadata[StringName("chunk_count")] = imported.is_valid() ? static_cast<int64_t>(imported->get_chunk_count())
																		  : static_cast<int64_t>(header_info.chunk_count);
		import_metadata[StringName("hlod")] = imported.is_valid() ? imported->get_hlod_info() : Dictionary();
		import_metadata[StringName("hlod_skip_reason")] = hlod_skip_reason;
		// MF-2: the bake's Error code when hlod_skip_reason is "bake_failed", else OK (0).
		import_metadata[StringName("hlod_bake_error")] = static_cast<int64_t>(hlod_bake_error);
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
	return PagedStagingDir::path_for(p_dest_file);
}

void ResourceImporterGSplatWorld::set_in_memory_admission_bytes_for_test(int64_t p_bytes) {
	paged_in_memory_admission_bytes = p_bytes < 0 ? GaussianSplatHlodRuntimeData::CPU_BYTE_LIMIT : uint64_t(p_bytes);
}

void ResourceImporterGSplatWorld::set_rewrite_scan_done_hook_for_test(void (*p_hook)()) {
	rewrite_scan_done_hook = p_hook;
}

void ResourceImporterGSplatWorld::set_max_dropped_in_a_row_for_test(int64_t p_splats) {
	max_dropped_in_a_row = p_splats < 0 ? kMaxDroppedInARow : uint32_t(p_splats);
}

String ResourceImporterGSplatWorld::paged_failure_remedy_for_test(const String &p_first_reason, Error p_rewritten_error, const String &p_rewritten_reason) {
	PagedBuild build;
	build.rewritten_error = p_rewritten_error;
	build.limits["deadline_sec"] = 1800;
	return _paged_failure_remedy(build, ERR_OUT_OF_MEMORY, p_first_reason + REWRITE_DID_NOT_HELP + p_rewritten_reason + ")");
}

void ResourceImporterGSplatWorld::set_free_disk_bytes_for_test(int64_t p_bytes) {
	rewrite_free_disk_bytes = p_bytes;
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
