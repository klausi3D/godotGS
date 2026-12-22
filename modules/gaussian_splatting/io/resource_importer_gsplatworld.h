#ifndef RESOURCE_IMPORTER_GSPLATWORLD_H
#define RESOURCE_IMPORTER_GSPLATWORLD_H

#ifdef TOOLS_ENABLED

#include "core/io/resource_importer.h"

class ResourceImporterGSplatWorld : public ResourceImporter {
	GDCLASS(ResourceImporterGSplatWorld, ResourceImporter);

protected:
	static void _bind_methods() {}

public:
	// N1b (#1549): the import option that chooses what the import writes. OUTPUT_FORMAT_STREAMABLE (the default) is the
	// behaviour of format version 7: a plain source is baked into a streamable v3 HLOD copy, whose tree the HLOD route cannot
	// read (hlod_file_backed_tree_needs_paged_bake). OUTPUT_FORMAT_PAGED_V4 writes a paged V4 package instead, which takes the
	// HLOD route. Plain v3 sources, uncompressed or GSQ, are built out of core with bounded memory; the others are built in
	// memory, up to the route's CPU snapshot limit. A failure is loud and keeps the previous import.
	static constexpr const char *OPTION_OUTPUT_FORMAT = "hlod/output_format";
	enum OutputFormat {
		OUTPUT_FORMAT_STREAMABLE = 0,
		OUTPUT_FORMAT_PAGED_V4 = 1,
	};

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
	int get_format_version() const override { return 7; }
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
#endif
};

#endif // TOOLS_ENABLED

#endif // RESOURCE_IMPORTER_GSPLATWORLD_H
