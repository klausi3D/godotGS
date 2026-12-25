#ifndef GAUSSIAN_SPLAT_WORLD_H
#define GAUSSIAN_SPLAT_WORLD_H

#include "core/io/resource.h"
#include "core/math/aabb.h"
#include "core/variant/typed_array.h"
#include "core/variant/variant.h"

#include "gaussian_data.h"
#include "gaussian_splat_hlod_tree.h"
#include "gaussian_splat_hlod_runtime_data.h"
#include "../io/gaussian_splat_world_paged.h"
#include "streaming_chunk_payload_source.h"
#include "../interfaces/gpu_culler.h"

class GaussianSplatWorld : public Resource {
    GDCLASS(GaussianSplatWorld, Resource);

private:
    // Protects World-owned publication only. Simultaneous locks: World -> GaussianData.
    mutable Mutex render_input_mutex;
    uint64_t render_input_epoch = 1;
    Ref<GaussianData> gaussian_data;
    Ref<ChunkPayloadSource> chunk_payload_source;
    Vector<StaticChunk> static_chunks;
    AABB bounds;
    Dictionary metadata;
    uint32_t splat_count_metadata = 0;
    uint32_t sh_degree_metadata = 0;
    uint32_t sh_first_order_count_metadata = 0;
    uint32_t sh_high_order_count_metadata = 0;
    bool is_2d_metadata = false;
    // Antialiased-training semantics of the payload (GSF v3 bit 1); the world file format
    // does not store it, so file-backed worlds start classic.
    bool antialiased_metadata = false;
    // HLOD tree (ADR adr-hlod-streaming.md, slice S1a). Empty unless baked or loaded from a v2
    // file. Its leaf payload IS the gaussian payload above (same order); a new payload drops it.
    GaussianSplatHlodTree hlod_tree;
    // #1582: the leaf centre snap of the last bake_hlod() that published (gs_hlod::BakeResult). Guarded by render_input_mutex.
    uint64_t hlod_bake_snapped_leaf_splats = 0;
    uint64_t hlod_bake_unsnapped_leaf_splats = 0;
    double hlod_bake_max_snap_ulps = 0.0;
    // Package E1: set instead of gaussian_data / chunk_payload_source when the world was loaded from a V4 paged
    // package. The tree's node table is resident; node payloads stay in the file and are read on demand.
    Ref<GaussianSplatHlodPagedSource> hlod_paged_source;

    Error _capture_hlod_paged_snapshot(const Ref<GaussianSplatHlodPagedSource> &p_source,
            Ref<GaussianSplatHlodRuntimeData> &r_snapshot, String &r_reason) const;
    void _assign_gaussian_data_locked(const Ref<GaussianData> &p_data, bool p_keep_hlod);
    Error _bake_hlod(bool p_quality_selection, const Dictionary &p_options = Dictionary());

protected:
    Ref<Resource> _duplicate(const DuplicateParams &p_params) const override;
    static void _bind_methods();
    bool _get(const StringName &p_name, Variant &r_ret) const;
    void _get_property_list(List<PropertyInfo> *p_list) const;

public:
#ifdef TESTS_ENABLED
    // Called by _duplicate() after it copied the properties, before it looks at the tree.
    static void (*duplicate_hook_for_test)(void *);
    static void *duplicate_hook_userdata_for_test;
#endif
    // GSPW is owned by the custom loader/saver, not Godot's RSRC/RSCC loader.
    // RES_BASE_EXTENSION would also register it for generic binary UID/dependency probes.
    String get_base_extension() const override { return "gsplatworld"; }

    void set_gaussian_data(const Ref<GaussianData> &p_data);
    Ref<GaussianData> get_gaussian_data() const { MutexLock lock(render_input_mutex); return gaussian_data; }
    bool has_resident_gaussian_data() const;

    void set_bounds(const AABB &p_bounds);
    AABB get_bounds() const { MutexLock lock(render_input_mutex); return bounds; }

    void set_metadata(const Dictionary &p_metadata);
    Dictionary get_metadata() const { MutexLock lock(render_input_mutex); return metadata; }

    void set_static_chunks(const Vector<StaticChunk> &p_chunks);
    const Vector<StaticChunk> &get_static_chunks() const { return static_chunks; }

    void set_chunk_payload_source(const Ref<ChunkPayloadSource> &p_source);
    Ref<ChunkPayloadSource> get_chunk_payload_source() const { MutexLock lock(render_input_mutex); return chunk_payload_source; }
    bool has_chunk_payload_source() const;
    bool is_payload_source_backed() const;
    bool has_renderable_payload() const;
    String get_payload_mode() const;
    bool is_streamable_payload() const;
    String get_resident_only_reason() const;

    void set_payload_metadata(uint32_t p_splat_count, uint32_t p_sh_degree,
            uint32_t p_sh_first_order_count, uint32_t p_sh_high_order_count, bool p_is_2d);
    uint32_t get_splat_count() const;
    uint32_t get_sh_degree() const;
    uint32_t get_sh_first_order_count() const;
    uint32_t get_sh_high_order_count() const;
    bool get_2d_mode() const;
    bool get_antialiased() const;
    Error materialize_resident_gaussian_data();

    int get_chunk_count() const;
    PackedInt32Array get_chunk_sizes() const;
    Array get_chunk_aabbs() const;

    void clear();

    // Editor reimport (Resource::reload_from_file()) lands here. The base copies only storage
    // properties, and its gaussian_data setter drops the tree, so this copies the whole world.
    Error copy_from(const Ref<Resource> &p_resource) override;

    Error save_to_file(const String &p_path) const;

    uint64_t capture_render_input(Ref<GaussianData> &r_data, Ref<ChunkPayloadSource> &r_source,
            Vector<StaticChunk> &r_chunks, AABB &r_bounds, Dictionary &r_metadata) const;
    Error capture_hlod_runtime_snapshot(Ref<GaussianSplatHlodRuntimeData> &r_snapshot, String &r_reason) const;
    bool is_hlod_runtime_snapshot_current(const GaussianSplatHlodRuntimeData &p_snapshot) const;

    // V4 paged package (ADR 14.4, package E1). A paged world has no resident payload: gaussian_data and the chunk
    // payload source are null, the tree's node table is resident and node payloads are read from the file on demand.
    // Installing it replaces any previous payload and tree.
    Error set_hlod_paged_package(GaussianSplatHlodTree &&p_tree, const Ref<GaussianSplatHlodPagedSource> &p_source);
    // Fallback for the setups the HLOD runtime route can never serve (LOD off, painterly, effectors, non-identity
    // placement, runtime cut disabled): reads every node of the paged package (each validated like a streamer read),
    // concatenates the leaves into a resident GaussianData and the interiors into the tree, and turns this into the same
    // resident HLOD world a v3 load produces; the paged source is dropped. It costs the memory of a v3 load of the same
    // world, which is the point of V4 avoiding. Returns OK also when nothing was paged.
    // MF-1 (ADR beyond-VRAM I-8): refused, with nothing allocated and r_reason hlod_paged_materialize_over_ram_budget,
    // when its peak (get_paged_materialize_peak_bytes) is above p_ram_budget_bytes
    // (gs::settings::get_hlod_paged_materialize_ram_budget_bytes; 0 = never).
    Error materialize_paged_resident(uint64_t p_ram_budget_bytes, String &r_reason);
    // The CPU bytes materialize_paged_resident() would peak at: the maximum over its phases of the allocations live at the
    // same time (payload vectors, fill map, read scratch, the GaussianData copy, the leaf chunks). false without a paged source,
    // or when the payload is beyond what the materializer can index (it refuses such a package anyway).
    bool get_paged_materialize_peak_bytes(uint64_t &r_bytes) const;
    Ref<GaussianSplatHlodPagedSource> get_hlod_paged_source() const { MutexLock lock(render_input_mutex); return hlod_paged_source; }
    Variant get_hlod_payload_source_generation() const; // Live identity for telemetry validation; null if unavailable.
    bool has_hlod_paged_source() const { MutexLock lock(render_input_mutex); return hlod_paged_source.is_valid(); }
    // Explicit, opt-in V4 export of a resident complete HLOD world. Never called by save(), import or bake.
    Error save_hlod_paged(const String &p_path) const;

    // HLOD (slice S1a). bake_hlod() bakes the tree from a resident or file-backed payload,
    // reorders the payload into leaf order and replaces the chunks with
    // the leaves. Opt-in: nothing bakes implicitly at export (ADR §7).
    Error bake_hlod(const Dictionary &p_options = Dictionary());
    // #1582: the leaf centre snap of the last published bake (gs_hlod::BakeResult): leaf splats moved to the HLOD route's
    // exact cell-relative form, leaf splats without one (the route refuses them), and the largest move in ulps of the
    // cell-relative float position. All 0 before the first bake.
    struct HlodBakeCentreSnap {
        uint64_t snapped_leaf_splats = 0;
        uint64_t unsnapped_leaf_splats = 0;
        double max_snap_ulps = 0.0;
    };
    HlodBakeCentreSnap get_hlod_bake_centre_snap() const;
	// Prepares a separate candidate, leaving this resource unchanged on success and failure.
	// Process/host/disk admission and final publication belong to the offline CLI supervisor.
	Dictionary bake_hlod_offline(const Dictionary &p_limits, const String &p_candidate_path) const;
#ifdef TESTS_ENABLED
    // Preserves the candidate publication/error tests without exposing an
    // unbounded quality bake to scripts, imports or ordinary runtime rebakes.
    Error test_bake_hlod_quality() { return _bake_hlod(true); }
#endif
#ifdef TESTS_ENABLED
    using HlodBakeTestHook = void (*)(void *, GaussianSplatWorld *);
    static HlodBakeTestHook hlod_bake_test_hook;
    static void *hlod_bake_test_userdata;
    // The size of the last allocation probe materialize_paged_resident() made (0 before any). Tests only.
    static uint64_t materialize_probe_test_bytes;
#endif
    bool has_hlod_tree() const { MutexLock lock(render_input_mutex); return !hlod_tree.is_empty(); }
    // False when the resident payload was edited in place (GaussianData setters) after the tree
    // was baked or loaded: the interior payload no longer summarizes the leaves.
    bool is_hlod_payload_current() const;
    Dictionary get_hlod_info() const;
    const GaussianSplatHlodTree &get_hlod_tree() const { return hlod_tree; }
    // Installs a tree whose leaf payload is the current gaussian payload (loader use).
    void set_hlod_tree(GaussianSplatHlodTree &&p_tree);
    // One StaticChunk per leaf, in payload order: world bounds, a sphere enclosing at least
    // its AABB, and its contiguous index range. Until S2's cut, today's runtime streams leaves as chunks.
    // Returns false (r_chunks empty) when an allocation fails.
    static bool build_hlod_leaf_chunks(const GaussianSplatHlodTree &p_tree, Vector<StaticChunk> &r_chunks);
};

#endif // GAUSSIAN_SPLAT_WORLD_H
