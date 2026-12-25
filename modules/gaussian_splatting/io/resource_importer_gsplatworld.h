#ifndef RESOURCE_IMPORTER_GSPLATWORLD_H
#define RESOURCE_IMPORTER_GSPLATWORLD_H

#ifdef TOOLS_ENABLED

#include "core/io/resource_importer.h"

class ResourceImporterGSplatWorld : public ResourceImporter {
	GDCLASS(ResourceImporterGSplatWorld, ResourceImporter);

protected:
	static void _bind_methods() {}

public:
	// What the import writes (plan 2.2b, decision N1).
	// OUTPUT_FORMAT_PAGED_V4 writes a paged V4 package, which the HLOD route draws together with the scene's objects. Plain v3
	// sources are built out of core with bounded memory, small uncompressed ones and those the out-of-core builder cannot read in
	// memory. If that fails, the import fails.
	// OUTPUT_FORMAT_STREAMABLE is the output of format version 7: a streamable v3 copy with a file-backed tree, which the HLOD
	// route refuses (hlod_file_backed_tree_needs_paged_bake). It draws on the chunk route only, and goes when that route goes.
	// OUTPUT_FORMAT_AUTOMATIC, the default since format version 8, writes the package. A source that cannot become one is written
	// as OUTPUT_FORMAT_STREAMABLE, as version 7 did, with a warning: a failed import leaves a world that does not load, and
	// opening an old project must not cost a world. The same happens when the build runs out of memory or time or cannot read the
	// source to its end, and when the disk is full. The file of the previous import stays instead, provided that it was made from the
	// same source, if it is a package, or if the import would fail. Without such a file a busy file is an error in every format.
	// It is a value of its own because Godot stores every option, so a stored PAGED_V4 would not say who chose it.
	static constexpr const char *OPTION_WORLD_FORMAT = "hlod/world_format";
	enum OutputFormat {
		OUTPUT_FORMAT_STREAMABLE = 0,
		OUTPUT_FORMAT_PAGED_V4 = 1,
		OUTPUT_FORMAT_AUTOMATIC = 2,
	};
	// The option's name at format version 7. Its default was "streamable" (0), and Godot stores every option of an import, so a
	// stored 0 does not say that somebody chose it. The value is therefore ignored: an existing project gets the new default when
	// version 8 imports it again, with one warning per world, and the reimport drops the key from the .import file.
	static constexpr const char *LEGACY_OPTION_OUTPUT_FORMAT = "hlod/output_format";

	virtual String get_importer_name() const override;
	virtual String get_visible_name() const override;
	virtual void get_recognized_extensions(List<String> *p_extensions) const override;
	virtual String get_save_extension() const override;
	virtual String get_resource_type() const override;
	virtual float get_priority() const override { return 1.0f; }
	// v1 -> v2: GaussianSplatAsset::_ensure_buffer_sizes() now zero-initializes
	// optional Packed*Array fields (opacity_logits, palette_ids, normals, ...).
	// Caches written under v1 may contain 0xC0C0C0C0 poison and must be
	// re-imported. Bumping this constant makes Godot detect the version delta
	// in each .gsplatworld.import file and re-run import() automatically — no
	// manual `rm -rf .godot/imported/` required.
	// 3: v1 sources are baked into a v2 (HLOD) imported copy (ADR adr-hlod-streaming.md §7), so
	// every existing world re-imports once and gains a tree.
	// 4: the v2 header world bounds must enclose the HLOD root (the loader refuses other bounds), so
	// v2 copies baked at version 3 with the source's tighter bounds re-import.
	// 5: new plain/HLOD exports use explicit-layout world v3; legacy v1/v2 remain readable.
	// 6: the bake snaps leaf centres to the HLOD route's exact cell-relative form (#1582); copies baked at 5 with
	//    unquantized float centres are refused by the route (hlod_center_reconstruction_not_exact), so they re-import.
	// 7: V4 paged packages import (#1549); before, the importer refused them with ERR_FILE_CORRUPT, so a V4 source whose
	//    import failed at 6 imports again.
	// 8: the default output is a paged V4 package (N1); every existing import runs again and moves onto the HLOD route, unless
	//    its source cannot become a package.
	// 9: merged levels keep more of the light of their leaves, and leaves beside a full cell get a level of their own (#1741,
	//    bake rules 5 to 7): packages baked at 8 are darker from far away, so every world imports again. GSQ sources whose exact
	//    package is over 1 GiB, those with metadata of a project, and those with marked islands become packages now.
	static constexpr int FORMAT_VERSION = 9;
	int get_format_version() const override { return FORMAT_VERSION; }
	// A higher format version alone does not reach a project that the editor has open before: with unchanged file times the
	// editor trusts its file cache (EditorFileSystem::_is_test_for_reimport_needed) and never compares versions. It does ask
	// every importer again when the import settings string changes, so the version is part of that string, and an import whose
	// metadata does not record this version is not valid. The version comparison then imports the file again.
	virtual String get_import_settings_string() const override { return "format_version=" + itos(FORMAT_VERSION); }
	virtual bool are_import_settings_valid(const String &p_path, const Dictionary &p_meta) const override;
	virtual int get_preset_count() const override;
	virtual String get_preset_name(int p_idx) const override;
	virtual void get_import_options(const String &p_path, List<ImportOption> *r_options, int p_preset) const override;
	virtual bool get_option_visibility(const String &p_path, const String &p_option,
			const HashMap<StringName, Variant> &p_options) const override;
	virtual bool can_import_threaded() const override { return true; }

	virtual Error import(ResourceUID::ID p_source_id, const String &p_source_file, const String &p_save_path,
			const HashMap<StringName, Variant> &p_options, List<String> *r_platform_variants,
			List<String> *r_gen_files = nullptr, Variant *r_metadata = nullptr) override;
#ifdef TESTS_ENABLED
	// The private directory the paged V4 output of p_dest_file is built in.
	static String paged_staging_dir_for_test(const String &p_dest_file);
	// The payload size up to which an uncompressed source is built in memory, and above which imports that hold their source in
	// memory run one at a time. 0 sends every source out of core, a negative value restores the constant.
	static void set_in_memory_payload_bytes_for_test(int64_t p_bytes);
	// The estimated size up to which a GSQ source gets an exact package. 0 treats every one as too large for that, a negative
	// value restores the constant.
	static void set_lossless_gsq_bytes_for_test(int64_t p_bytes);
	static int64_t get_lossless_gsq_bytes();
	// What every write of an imported file in the old format returns, instead of writing. OK writes.
	static void set_copy_error_for_test(Error p_error);
	// The size of an in-memory snapshot above which the header alone refuses a source. A negative value restores the 1 GiB.
	static void set_in_memory_admission_bytes_for_test(int64_t p_bytes);
	// The free disk space that the importer sees before it writes a source again. A negative value asks the drive.
	static void set_free_disk_bytes_for_test(int64_t p_bytes);
	// Called after a source that is written again was read for the first time, before it is copied. Null: none.
	static void set_rewrite_scan_done_hook_for_test(void (*p_hook)());
	// How many splats in a row may be left out, for a world that is too small to reach the constant. A negative value restores it.
	static void set_max_dropped_in_a_row_for_test(int64_t p_splats);
	// The advice for a source that was refused, written again and refused again.
	static String paged_failure_remedy_for_test(const String &p_first_reason, Error p_rewritten_error, const String &p_rewritten_reason);
#endif
};

#endif // TOOLS_ENABLED

#endif // RESOURCE_IMPORTER_GSPLATWORLD_H
