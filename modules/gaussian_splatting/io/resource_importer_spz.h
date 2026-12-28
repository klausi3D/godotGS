#ifndef RESOURCE_IMPORTER_SPZ_H
#define RESOURCE_IMPORTER_SPZ_H

#ifdef TOOLS_ENABLED

#include "core/io/resource_importer.h"
#include "core/object/ref_counted.h"
#include "../core/gaussian_splat_asset.h"

/**
 * @class ResourceImporterSPZ
 * @brief Godot resource importer for SPZ compressed Gaussian Splatting files.
 *
 * This importer handles Niantic's SPZ format, which provides approximately
 * 10x compression over PLY files with minimal visual degradation.
 */
class ResourceImporterSPZ : public ResourceImporter {
    GDCLASS(ResourceImporterSPZ, ResourceImporter);

public:
    virtual String get_importer_name() const override;
    virtual String get_import_settings_string() const override;
    virtual bool are_import_settings_valid(const String &p_path, const Dictionary &p_meta) const override;
    virtual String get_visible_name() const override;
    virtual void get_recognized_extensions(List<String> *p_extensions) const override;
    virtual String get_save_extension() const override;
    virtual String get_resource_type() const override;
    virtual int get_preset_count() const override;
    virtual String get_preset_name(int p_idx) const override;
    virtual void get_import_options(const String &p_path, List<ImportOption> *r_options, int p_preset = 0) const override;
    virtual void handle_compatibility_options(HashMap<StringName, Variant> &p_import_params) const override;
    virtual bool get_option_visibility(const String &p_path, const String &p_option, const HashMap<StringName, Variant> &p_options) const override;

    virtual Error import(ResourceUID::ID p_source_id, const String &p_source_file, const String &p_save_path,
            const HashMap<StringName, Variant> &p_options, List<String> *r_platform_variants,
            List<String> *r_gen_files = nullptr, Variant *r_metadata = nullptr) override;

    virtual bool can_import_threaded() const override { return true; }
    virtual bool has_advanced_options() const override;
    virtual void show_advanced_options(const String &p_path) override;

    // See ResourceImporterPLY::get_format_version() for the bump rationale.
    // SPZ assets share the GaussianSplatAsset deserialization path.
    //   v4: SH bands 1-3 propagated into the asset (same fix applied to PLY at v4).
    //   v5: imported GaussianSplatAsset payloads are saved as binary .res
    //       instead of text .tres to avoid multi-hundred-MB text parsing during
    //       scene loads.
    //   v6: per-chunk streaming bake baked at import; see ResourceImporterPLY
    //       v7 comment for the runtime fast path it unlocks.
    //   v7: GS-PERF-PRUNE slice 2b (issue #456) wires opt-in importance pruning
    //       (processing/prune_ratio + processing/prune_importance_threshold) into
    //       the importer. Pruning changes the saved array lengths and the baked
    //       streaming-chunk records, so an asset imported by v4-v6 whose .import
    //       enables a prune option holds the un-pruned arrays in its .res and must
    //       re-import; bumping the format version makes Godot's scanner re-run
    //       import() automatically. Because pruning is opt-in and Ultra stays
    //       byte-identical, no shipped asset silently changes on the bump. (SPZ
    //       has no raw-decode cache to worry about; it decompresses on each load.)
    //   v8: the importer now rejects SPZ assets with a non-finite (NaN/Inf)
    //       position/scale/rotation/opacity in ANY splat (issue #518). An asset
    //       imported by v4-v7 from such an SPZ holds poisoned splats in its .res;
    //       bumping the format version makes Godot re-run import() automatically
    //       so it fails loudly instead of shipping the NaN to the GPU.
    //   v9: SPZ v2 rotations are decoded with the reference unsigned 127.5
    //       offset, (byte - 127.5) / 127.5, instead of int8 / 127 (issue #1154).
    //       An asset imported by v4-v8 from a v2 file holds wrong orientations
    //       in its .res (the identity became a 180-degree turn); bumping the
    //       format version makes Godot re-run import() automatically. v3 files
    //       decode unchanged. (The colour ADR planned 8->9 for the SPZ DC decode;
    //       that change takes the next free number.)
    //  v10: SPZ colour bytes are decoded as the reference SH DC coefficient,
    //       sh_dc = SH_C0 * (byte / 255 - 0.5) / 0.15, instead of byte / 255
    //       (issue #1056; colour ADR adr-splat-colour-encoding.md section 4, which
    //       planned this as 8 -> 9 before #1154 took 9). The output colours of
    //       every SPZ import change, so every .res written by v4-v9 rendered about
    //       +0.5 too bright and must be re-imported.
    //  v11: a max_splats cap at density_multiplier 1.0 thins by a uniform stride
    //       instead of keeping a file-order prefix (issue #1155; same change as
    //       ResourceImporterPLY v12). Only assets imported under such a cap change.
    //  v12: pinned official SPZ v1-4 decoding (#1201), preserved SH0-4 and
    //       antialiased training metadata require reimport.
    //  v13: reimport assets to drop no-op compression options and recalculate
    //       the float-array memory estimate (#1303). Raw decoding is unchanged.
    virtual int get_format_version() const override { return 13; }

    ResourceImporterSPZ();
};

#endif // TOOLS_ENABLED

#endif // RESOURCE_IMPORTER_SPZ_H
