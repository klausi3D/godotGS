#ifndef GAUSSIAN_SPLAT_REGION_OVERRIDE_H
#define GAUSSIAN_SPLAT_REGION_OVERRIDE_H

#include "core/io/resource.h"
#include "core/os/mutex.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "../renderer/gaussian_gpu_layout.h"

// Float authoring state; binary16 conversion happens only in pack_for_upload().
class GaussianSplatRegionOverride : public Resource {
    GDCLASS(GaussianSplatRegionOverride, Resource);
    mutable Mutex mutex;
    Color tint = Color(1, 1, 1);
    float tint_strength = 0;
    Color emissive = Color(0, 0, 0);
    float opacity = 1;
    bool wind_enabled = true;
    bool cast_shadow = true;
    bool highlight = false;
protected:
    static void _bind_methods();
public:
    void set_tint(const Color &p_value);
    Color get_tint() const;
    void set_tint_strength(float p_value);
    float get_tint_strength() const;
    void set_emissive(const Color &p_value);
    Color get_emissive() const;
    void set_opacity(float p_value);
    float get_opacity() const;
    void set_wind_enabled(bool p_value);
    bool get_wind_enabled() const;
    void set_cast_shadow(bool p_value);
    bool get_cast_shadow() const;
    void set_highlight(bool p_value);
    bool get_highlight() const;
    RegionOverrideGPU pack_for_upload() const;

    // One bit per authored property, so a region can own some values and inherit the rest.
    enum Field : uint32_t {
        FIELD_TINT = 1u << 0,
        FIELD_TINT_STRENGTH = 1u << 1,
        FIELD_EMISSIVE = 1u << 2,
        FIELD_OPACITY = 1u << 3,
        FIELD_WIND_ENABLED = 1u << 4,
        FIELD_CAST_SHADOW = 1u << 5,
        FIELD_HIGHLIGHT = 1u << 6,
        FIELD_ALL = (1u << 7) - 1u,
    };
    static uint32_t field_bit(const StringName &p_property); // 0 when the name is no override property.
    // What a shadow sees of a row: opacity and flags. A new colour or glow leaves a lamp's remembered shadow as it is.
    static uint64_t shadow_word(const RegionOverrideGPU &p_row) {
        return (uint64_t(p_row.emissive_opacity[1] >> 16) << 32) | (p_row.flags & ~GS_REGION_HIGHLIGHT);
    }
    // The row that takes the fields in p_fields from p_own and every other field from p_inherited.
    static RegionOverrideGPU merge_packed(const RegionOverrideGPU &p_own, const RegionOverrideGPU &p_inherited, uint32_t p_fields);
};

// One placement's authored overrides. The director retains this ref, so the render
// thread never reads a Node. Its own mutex protects refs/hidden/segment length;
// each Resource separately locks its float snapshot. No lock is held during RD work.
//
// Two ways in, one store. The by-id methods hand over a whole Resource: the region owns every value of it. The node
// properties (tint, regions/<name>/emissive, ...) write single values: a region written that way owns only those and
// inherits the others from region 0. A property write remembers the region's NAME, because ids are not stable across
// bakes: set_manifest() moves such an entry to the id the name has now, or parks it while the asset lacks that region.
class Node;
class GSRegionOverrideState : public RefCounted {
    struct Entry {
        Ref<GaussianSplatRegionOverride> value;
        uint32_t fields = GaussianSplatRegionOverride::FIELD_ALL;
        StringName key; // The name a property write used; empty for a by-id override, which stays at its id.
    };
    mutable Mutex mutex;
    HashMap<int, Entry> overrides;
    HashMap<StringName, Entry> unresolved;
    HashMap<StringName, int> region_ids; // Named regions 1..65535 of the current manifest, in manifest order.
    uint32_t segment_len = 1;
    bool hidden = false;
    int _resolve(const StringName &p_region) const;
    const Entry *_find(const StringName &p_region) const;
    void _rebind_named();
public:
    struct RegionProperties {
        StringName region;
        uint32_t own_fields = 0;
    };
    static int region_id(const Dictionary &p_metadata, const StringName &p_name);
    static PackedStringArray region_names(const Dictionary &p_metadata);
    void set_manifest(const Dictionary &p_metadata);
    void set_override(int p_region, const Ref<GaussianSplatRegionOverride> &p_override);
    void clear_override(int p_region);
    void clear_all();
    void set_hidden(bool p_hidden);
    Ref<GaussianSplatRegionOverride> whole_asset();
    // Single values, for the node properties. p_region is a manifest name, or the decimal id of a region without a name;
    // an empty p_region is the whole asset. A NIL value gives a region's field back to the whole asset. Returns false
    // for a wrong field or type. r_layout_changed: an entry appeared or went, so the instance rows must be rebuilt; a
    // changed value alone is picked up by the next frame's snapshot().
    bool set_field(const StringName &p_region, const StringName &p_field, const Variant &p_value, bool &r_layout_changed);
    // The value in effect, inherited or own. False when the region is not in the manifest and was never written.
    bool get_field(const StringName &p_region, const StringName &p_field, Variant &r_value) const;
    uint32_t own_fields(const StringName &p_region) const;
    void list_regions(LocalVector<RegionProperties> &r_regions) const;
    // The same as properties of a node, regions/<region>/<field>. Named as users of BaseMaterial3D expect: the resource and
    // set_emissive() had their name before, so the field "emissive" is the property "emission".
    static constexpr const char *EMISSION_PROPERTY = "emission";
    static bool split_property(const StringName &p_name, StringName &r_region, StringName &r_field);
    bool owns_property(const StringName &p_name) const; // Reverting it changes something.
    void get_property_list(List<PropertyInfo> *p_list, const Node *p_node) const;
    // Stored with a node whose base scene sets region values that the node gave back, for example ["regions/red/tint"].
    static constexpr const char *GIVEN_BACK_PROPERTY = "inherited_region_values";
    PackedStringArray given_back(const Node *p_node) const;
    PackedStringArray unresolved_regions() const;
    PackedStringArray region_property_names() const; // The region part of every regions/<name>/ property, in list order.
    void snapshot(LocalVector<RegionOverrideGPU> &r_entries) const;
    // For the CPU ray query: the same resolution as snapshot(), one region at a time and without building the table.
    bool is_hidden() const;
    bool has_overrides() const;
    float resolve_opacity(int p_region) const;
    // Rises with every change of any state or override resource: whoever holds a snapshot() knows when to take a new one.
    static uint64_t changes();
};

#endif
