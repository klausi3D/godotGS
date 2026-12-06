#include "resource_importer_gsplatworld.h"

#ifdef TOOLS_ENABLED

#include "core/config/project_settings.h"
#include "core/error/error_macros.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_world.h"
#include "../core/streaming_chunk_payload_source.h"
#include "../logger/gs_logger.h"
#include "gaussian_splat_world_io.h"
#include "gaussian_splat_world_format.h"
#include "gaussian_splat_world_paged.h"
#include "gs_atomic_file_writer.h"
#include <cstdint>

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
};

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
			r_info->compressed = (flags & flag_compressed) != 0u;
			r_info->resident_payload = (flags & flag_resident_payload) != 0u;
			r_info->splat_count = splat_count;
			r_info->chunk_count = chunk_count;
			r_info->sh_degree = sh_degree;
			r_info->sh_first_order = sh_first_order;
			r_info->sh_high_order = sh_high_order;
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

// N1b (#1549): the paged V4 output option. Loads the source resident, bakes its HLOD tree when it has none, writes the V4
// package to a sibling temp file through the real writer (GaussianSplatHlodPagedSource::write_package, the code behind
// GaussianSplatWorld.save_hlod_paged()), reads the temp back with the strict V4 reader, and only then replaces the
// destination through the reader-suspending atomic copy (#714). Any failure - load, bake, the writer (including the
// route's 1 GiB CPU snapshot limit, hlod_cpu_admission_limit), the read-back or the replace - returns an error with the
// reason in r_reason and leaves the previous import byte-identical: the user asked for a paged package, so there is no
// silent fallback to the streamable copy.
//
// Peak memory: the bake path's (the source payload resident, three full-sized copies while the bake runs), then the
// runtime snapshot the writer captures (charged against GaussianSplatHlodRuntimeData::CPU_BYTE_LIMIT) next to the
// resident world. Temporary disk: the V4 temp file and the atomic copy's own temp sibling, each the size of the package.
static Error _write_paged_world_copy(const String &p_source_file, const String &p_dest_file, const GSplatWorldHeaderInfo &p_info,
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
	const String temp_file = p_dest_file + ".v4tmp";
	err = GaussianSplatHlodPagedSource::write_package(**world, temp_file, r_reason);
	if (err != OK && p_info.has_hlod && r_reason.contains("hlod_requires_resident_complete_uninstanced_tree")) {
		// An HLOD source whose tree the snapshot cannot take as loaded (its interior is not resident; instanced trees were
		// refused above): bake it in memory.
		err = world->bake_hlod();
		if (err != OK) {
			r_reason = "paged_v4_bake_failed";
		} else {
			r_reason = String();
			err = GaussianSplatHlodPagedSource::write_package(**world, temp_file, r_reason);
		}
	}
	world.unref();
	if (err == OK) {
		Error read_back = OK;
		Ref<GaussianSplatWorld> written = loader.load(temp_file, "", &read_back);
		if (read_back != OK || written.is_null() || !written->has_hlod_paged_source()) {
			r_reason = "paged_v4_read_back_failed";
			err = read_back != OK ? read_back : ERR_FILE_CORRUPT;
		}
	}
	if (err == OK) {
		err = _copy_binary_file(temp_file, p_dest_file);
		if (err != OK) {
			r_reason = "paged_v4_replace_failed";
		}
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
	// N1b (#1549): what the import writes. The default keeps the behaviour (and the files) of format version 7, so the option
	// needs no format-version bump: an .import file without it imports exactly as before.
	r_options->push_back(ImportOption(PropertyInfo(Variant::INT, OPTION_OUTPUT_FORMAT, PROPERTY_HINT_ENUM,
											  "Streamable Copy (default),Paged V4 Package"),
			OUTPUT_FORMAT_STREAMABLE));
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
	{
		// Validate every source before publishing either the baked output or a plain
		// fallback. A valid-looking v1 header can still fail the loader's SH checks.
		ResourceFormatLoaderGaussianSplatWorld source_loader;
		Error source_err = OK;
		Ref<Resource> source_world = source_loader.load(p_source_file, "", &source_err);
		if (source_world.is_null()) {
			const Error final_err = source_err != OK ? source_err : ERR_FILE_CORRUPT;
			GS_LOG_ERROR_DEFAULT(vformat("GaussianSplatWorld importer rejected invalid payload %s (error %d); the previous import is unchanged.",
					p_source_file, final_err));
			return final_err;
		}
	}

	const Variant *output_option = p_options.getptr(StringName(OPTION_OUTPUT_FORMAT));
	const bool paged_output = output_option != nullptr && int(*output_option) == OUTPUT_FORMAT_PAGED_V4;
	String save_path = p_save_path + "." + get_save_extension();
	// Plain sources are baked into a v3 HLOD imported copy (ADR §7). HLOD sources (already baked) and
	// empty worlds are copied unchanged.
	// An in-place import (destination == source) must not rewrite the user's source file (ADR §7:
	// "the source file is not touched"); it keeps the plain, byte-preserving copy.
	const bool in_place = ProjectSettings::get_singleton()->globalize_path(save_path).simplify_path() ==
			ProjectSettings::get_singleton()->globalize_path(p_source_file).simplify_path();
	// A paged-GSQ source (bit 7) is copied unchanged: baking would re-save it uncompressed.
	const bool bake = !paged_output && !header_info.has_hlod && !header_info.paged_chunks && header_info.splat_count > 0u && !in_place;
	Error err = OK;
	String hlod_skip_reason;
	Error hlod_bake_error = OK;
	// The paged V4 output option (N1b). A V4 source is already a paged package: it is copied unchanged, as without the option.
	const bool write_paged = paged_output && !header_info.paged_v4;
	if (write_paged) {
		String refusal;
		if (in_place) {
			refusal = "paged_v4_destination_is_source";
			err = ERR_INVALID_PARAMETER;
		} else if (header_info.paged_chunks) {
			refusal = "paged_v4_from_paged_gsq_source_unsupported"; // its payload has no resident form here
			err = ERR_UNAVAILABLE;
		} else if (!header_info.has_hlod && header_info.splat_count == 0u) {
			refusal = "paged_v4_empty_world";
			err = ERR_INVALID_DATA;
		} else {
			err = _write_paged_world_copy(p_source_file, save_path, header_info, refusal);
		}
		if (err != OK) {
			// Loud and specific, at error level through the engine channel (MF-2), and the previous import stays: the user
			// asked for a paged package, so the streamable copy is not written in its place.
			const bool over_limit = refusal.contains("hlod_cpu_admission_limit") || refusal.contains("hlod_cpu_chunk_limit");
			ERR_PRINT(vformat("GaussianSplatWorld importer could not write %s as a paged V4 package (%s, error %d); the previous "
							  "import is unchanged.%s",
					p_source_file, refusal, err,
					over_limit ? String(" The world is over the HLOD route's CPU snapshot limit (1 GiB), which writing a package in the "
										"editor needs (measured: under 1,000,000 splats of SH degree 0). Build the package out of core "
										"instead with GaussianSplatHlodAutoTree.build() from a plain v3 GSQ world; see "
										"docs/features/large-worlds.md.")
							   : String()));
			return err;
		}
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
									 "by an active stream. The previous file is unchanged. Close or stop any "
									 "scene streaming this world and reimport.",
				save_path));
		return err;
	}
	if (err != OK) {
		GS_LOG_ERROR_DEFAULT(vformat("GaussianSplatWorld importer failed to %s %s -> %s (error %d)",
				bake ? "bake" : "copy", p_source_file, save_path, err));
		return err;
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
		const bool resident_only = header_info.compressed || header_info.resident_payload;
		const String resident_only_reason = header_info.compressed
				? String("compressed_world_has_no_random_access_chunks")
				: (header_info.resident_payload ? String("explicit_resident_payload") : String());
		Dictionary import_metadata;
		import_metadata[StringName("source_path")] = p_source_file;
		import_metadata[StringName("resource_path")] = save_path;
		import_metadata[StringName("compressed")] = header_info.compressed;
		import_metadata[StringName("paged_gsq_chunks")] = header_info.paged_chunks;
		import_metadata[StringName("paged_v4")] = header_info.paged_v4 || write_paged;
		import_metadata[StringName("output_format")] = paged_output ? String("paged_v4") : String("streamable");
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

#endif // TOOLS_ENABLED
