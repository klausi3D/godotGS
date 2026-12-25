#include "gaussian_splat_region_override.h"
#include "../core/gs_project_settings.h"
#include "core/object/class_db.h"
#include "scene/main/node.h"
#include "scene/resources/packed_scene.h"
#include "core/templates/safe_refcount.h"

static SafeNumeric<uint64_t> region_changes{ 1 };
uint64_t GSRegionOverrideState::changes() { return region_changes.get(); }

#define GS_REGION_PROPERTY(type, name) \
    void GaussianSplatRegionOverride::set_##name(type p_value) { { MutexLock lock(mutex); name = p_value; } region_changes.increment(); emit_changed(); } \
    type GaussianSplatRegionOverride::get_##name() const { MutexLock lock(mutex); return name; }
// Color getters return by value; setters take const references.
void GaussianSplatRegionOverride::set_tint(const Color &p_value) { { MutexLock lock(mutex); tint = p_value; } region_changes.increment(); emit_changed(); }
Color GaussianSplatRegionOverride::get_tint() const { MutexLock lock(mutex); return tint; }
void GaussianSplatRegionOverride::set_emissive(const Color &p_value) { { MutexLock lock(mutex); emissive = p_value; } region_changes.increment(); emit_changed(); }
Color GaussianSplatRegionOverride::get_emissive() const { MutexLock lock(mutex); return emissive; }
GS_REGION_PROPERTY(float, tint_strength)
GS_REGION_PROPERTY(float, opacity)
GS_REGION_PROPERTY(bool, wind_enabled)
GS_REGION_PROPERTY(bool, cast_shadow)
GS_REGION_PROPERTY(bool, highlight)
#undef GS_REGION_PROPERTY

void GaussianSplatRegionOverride::_bind_methods() {
    ClassDB::bind_method(D_METHOD("set_tint", "value"), &GaussianSplatRegionOverride::set_tint);
    ClassDB::bind_method(D_METHOD("get_tint"), &GaussianSplatRegionOverride::get_tint);
    ClassDB::bind_method(D_METHOD("set_tint_strength", "value"), &GaussianSplatRegionOverride::set_tint_strength);
    ClassDB::bind_method(D_METHOD("get_tint_strength"), &GaussianSplatRegionOverride::get_tint_strength);
    ClassDB::bind_method(D_METHOD("set_emissive", "value"), &GaussianSplatRegionOverride::set_emissive);
    ClassDB::bind_method(D_METHOD("get_emissive"), &GaussianSplatRegionOverride::get_emissive);
    ClassDB::bind_method(D_METHOD("set_opacity", "value"), &GaussianSplatRegionOverride::set_opacity);
    ClassDB::bind_method(D_METHOD("get_opacity"), &GaussianSplatRegionOverride::get_opacity);
    ClassDB::bind_method(D_METHOD("set_wind_enabled", "value"), &GaussianSplatRegionOverride::set_wind_enabled);
    ClassDB::bind_method(D_METHOD("get_wind_enabled"), &GaussianSplatRegionOverride::get_wind_enabled);
    ClassDB::bind_method(D_METHOD("set_cast_shadow", "value"), &GaussianSplatRegionOverride::set_cast_shadow);
    ClassDB::bind_method(D_METHOD("get_cast_shadow"), &GaussianSplatRegionOverride::get_cast_shadow);
    ClassDB::bind_method(D_METHOD("set_highlight", "value"), &GaussianSplatRegionOverride::set_highlight);
    ClassDB::bind_method(D_METHOD("get_highlight"), &GaussianSplatRegionOverride::get_highlight);
    ADD_PROPERTY(PropertyInfo(Variant::COLOR, "tint"), "set_tint", "get_tint");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "tint_strength", PROPERTY_HINT_RANGE, "0,1,0.01"), "set_tint_strength", "get_tint_strength");
    ADD_PROPERTY(PropertyInfo(Variant::COLOR, "emissive", PROPERTY_HINT_COLOR_NO_ALPHA), "set_emissive", "get_emissive");
    ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "opacity", PROPERTY_HINT_RANGE, "0,1,0.01"), "set_opacity", "get_opacity");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, gs::settings::REGION_WIND_ENABLED_PROPERTY), "set_wind_enabled", "get_wind_enabled");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "cast_shadow"), "set_cast_shadow", "get_cast_shadow");
    ADD_PROPERTY(PropertyInfo(Variant::BOOL, "highlight"), "set_highlight", "get_highlight");
}

RegionOverrideGPU GaussianSplatRegionOverride::pack_for_upload() const {
    MutexLock lock(mutex);
    RegionOverrideGPU entry = {};
    entry.tint[0] = tint.r; entry.tint[1] = tint.g; entry.tint[2] = tint.b;
    entry.tint[3] = CLAMP(tint_strength, 0.0f, 1.0f);
    // Binary16 cannot represent a finite value above 65504. Keep authoring
    // floats intact and clamp only at the upload boundary.
    const uint32_t r = Math::make_half_float(CLAMP(emissive.r, 0.0f, 65504.0f));
    const uint32_t g = Math::make_half_float(CLAMP(emissive.g, 0.0f, 65504.0f));
    const uint32_t b = Math::make_half_float(CLAMP(emissive.b, 0.0f, 65504.0f));
    entry.emissive_opacity[0] = r | (g << 16);
    entry.emissive_opacity[1] = b | (uint32_t(Math::make_half_float(CLAMP(opacity, 0.0f, 1.0f))) << 16);
    entry.flags = (opacity <= 0 ? GS_REGION_HIDE : 0u) | (!wind_enabled ? GS_REGION_NO_WIND : 0u) |
            (highlight ? GS_REGION_HIGHLIGHT : 0u) | (!cast_shadow ? GS_REGION_NO_SHADOW : 0u);
    return entry;
}

uint32_t GaussianSplatRegionOverride::field_bit(const StringName &p_property) {
    if (p_property == SNAME("tint")) { return FIELD_TINT; }
    if (p_property == SNAME("tint_strength")) { return FIELD_TINT_STRENGTH; }
    if (p_property == SNAME("emissive")) { return FIELD_EMISSIVE; }
    if (p_property == SNAME("opacity")) { return FIELD_OPACITY; }
    if (p_property == StringName(gs::settings::REGION_WIND_ENABLED_PROPERTY)) { return FIELD_WIND_ENABLED; }
    if (p_property == SNAME("cast_shadow")) { return FIELD_CAST_SHADOW; }
    if (p_property == SNAME("highlight")) { return FIELD_HIGHLIGHT; }
    return 0;
}

RegionOverrideGPU GaussianSplatRegionOverride::merge_packed(const RegionOverrideGPU &p_own, const RegionOverrideGPU &p_inherited, uint32_t p_fields) {
    RegionOverrideGPU entry = p_inherited;
    if (p_fields & FIELD_TINT) { for (int i = 0; i < 3; ++i) { entry.tint[i] = p_own.tint[i]; } }
    if (p_fields & FIELD_TINT_STRENGTH) { entry.tint[3] = p_own.tint[3]; }
    // emissive_opacity[1] holds two halves: emissive blue (low) and opacity (high).
    if (p_fields & FIELD_EMISSIVE) {
        entry.emissive_opacity[0] = p_own.emissive_opacity[0];
        entry.emissive_opacity[1] = (entry.emissive_opacity[1] & 0xffff0000u) | (p_own.emissive_opacity[1] & 0xffffu);
    }
    uint32_t own_flags = 0;
    if (p_fields & FIELD_OPACITY) {
        entry.emissive_opacity[1] = (entry.emissive_opacity[1] & 0xffffu) | (p_own.emissive_opacity[1] & 0xffff0000u);
        own_flags |= GS_REGION_HIDE;
    }
    if (p_fields & FIELD_WIND_ENABLED) { own_flags |= GS_REGION_NO_WIND; }
    if (p_fields & FIELD_CAST_SHADOW) { own_flags |= GS_REGION_NO_SHADOW; }
    if (p_fields & FIELD_HIGHLIGHT) { own_flags |= GS_REGION_HIGHLIGHT; }
    entry.flags = (entry.flags & ~own_flags) | (p_own.flags & own_flags);
    return entry;
}

int GSRegionOverrideState::region_id(const Dictionary &p_metadata, const StringName &p_name) {
    const Array regions = p_metadata.get("regions", Array());
    for (int i = 0; i < regions.size(); ++i) {
        if (regions[i].get_type() != Variant::DICTIONARY) { continue; }
        const Dictionary region = regions[i];
        const int id = region.get("id", -1);
        if (id >= 0 && id <= 65535 && StringName(String(region.get("name", String()))) == p_name) { return id; }
    }
    return -1;
}
PackedStringArray GSRegionOverrideState::region_names(const Dictionary &p_metadata) {
    PackedStringArray names;
    const Array regions = p_metadata.get("regions", Array());
    for (int i = 0; i < regions.size(); ++i) {
        if (regions[i].get_type() != Variant::DICTIONARY) { continue; }
        const Dictionary region = regions[i];
        const int id = region.get("id", -1);
        const String name = region.get("name", String());
        if (id >= 0 && id <= 65535 && !name.is_empty()) { names.push_back(name); }
    }
    return names;
}
void GSRegionOverrideState::set_manifest(const Dictionary &p_metadata) {
    MutexLock lock(mutex);
    region_changes.increment();
    segment_len = 1;
    region_ids.clear();
    const Array regions = p_metadata.get("regions", Array());
    for (int i = 0; i < regions.size(); ++i) {
        if (regions[i].get_type() != Variant::DICTIONARY) { continue; }
        const Dictionary region = regions[i];
        const int id = region.get("id", -1);
        if (id >= 0 && id <= 65535) { segment_len = MAX(segment_len, uint32_t(id + 1)); }
        // Id 0 is the whole asset, which has its own properties. The first of two equal names wins, as in region_id().
        const StringName name = String(region.get("name", String()));
        if (id > 0 && id <= 65535 && name != StringName() && !region_ids.has(name)) { region_ids[name] = id; }
    }
    _rebind_named();
}
int GSRegionOverrideState::_resolve(const StringName &p_region) const {
    if (const int *id = region_ids.getptr(p_region)) { return *id; }
    // A region that only the PLY column region_id defines has no name yet: its decimal id addresses it.
    const String text = p_region;
    if (!text.is_valid_int()) { return -1; }
    const int64_t id = text.to_int();
    return id > 0 && id <= 65535 && itos(id) == text ? int(id) : -1;
}
const GSRegionOverrideState::Entry *GSRegionOverrideState::_find(const StringName &p_region) const {
    if (p_region == StringName()) { return overrides.getptr(0); }
    const int id = _resolve(p_region);
    return id > 0 ? overrides.getptr(id) : unresolved.getptr(p_region);
}
void GSRegionOverrideState::_rebind_named() {
    LocalVector<Entry> moved;
    LocalVector<int> left;
    for (const auto &item : overrides) {
        if (item.value.key != StringName() && _resolve(item.value.key) != item.key) { moved.push_back(item.value); left.push_back(item.key); }
    }
    for (const auto &item : unresolved) {
        if (_resolve(item.key) > 0) { moved.push_back(item.value); }
    }
    if (moved.is_empty()) { return; }
    // Take everything out first: two regions may have swapped ids.
    for (int id : left) { overrides.erase(id); }
    for (const Entry &entry : moved) {
        const int id = _resolve(entry.key);
        if (id > 0) { overrides[id] = entry; unresolved.erase(entry.key); }
        else { unresolved[entry.key] = entry; }
    }
}
bool GSRegionOverrideState::set_field(const StringName &p_region, const StringName &p_field, const Variant &p_value, bool &r_layout_changed) {
    r_layout_changed = false;
    const uint32_t bit = GaussianSplatRegionOverride::field_bit(p_field);
    if (bit == 0) { return false; }
    const bool whole = p_region == StringName();
    Ref<GaussianSplatRegionOverride> value;
    uint32_t fields = 0;
    {
        MutexLock lock(mutex);
        if (const Entry *entry = _find(p_region)) { value = entry->value; fields = entry->fields; }
        if (p_value.get_type() == Variant::NIL) {
            if (whole) { return false; }
            fields &= ~bit;
            const int id = _resolve(p_region);
            if (value.is_null()) { return true; }
            if (fields == 0) {
                if (id > 0) { overrides.erase(id); } else { unresolved.erase(p_region); }
                r_layout_changed = true;
            } else {
                (id > 0 ? overrides[id] : unresolved[p_region]).fields = fields;
            }
            region_changes.increment(); // No override resource changed that would count.
            return true;
        }
    }
    const bool created = value.is_null();
    if (created) { value.instantiate(); }
    // As the resource will hold it: a track gives 64-bit floats, a script may give an integer, and neither equals the stored value.
    const Variant current = value->get(p_field);
    Variant wanted = p_value;
    if (current.get_type() == Variant::FLOAT && p_value.is_num()) {
        wanted = double(float(p_value));
    } else if (current.get_type() == Variant::BOOL && p_value.is_num()) {
        wanted = bool(p_value);
    }
    if ((fields & bit) || (created && whole)) {
        // Nothing to do: no signal, no entry, and for a node at its defaults no table row beyond the neutral one.
        if (current == wanted) { return true; }
    }
    // Outside the lock: the Resource has its own, and it emits `changed`. The field counts as own only afterwards.
    bool valid = false;
    value->set(p_field, wanted, &valid);
    if (!valid) { return false; }
    MutexLock lock(mutex);
    const int id = whole ? 0 : _resolve(p_region);
    Entry &entry = id >= 0 ? overrides[id] : unresolved[p_region];
    entry.value = value;
    entry.fields = whole ? uint32_t(GaussianSplatRegionOverride::FIELD_ALL) : (fields | bit);
    entry.key = p_region;
    r_layout_changed = created;
    return true;
}
bool GSRegionOverrideState::get_field(const StringName &p_region, const StringName &p_field, Variant &r_value) const {
    const uint32_t bit = GaussianSplatRegionOverride::field_bit(p_field);
    if (bit == 0) { return false; }
    Ref<GaussianSplatRegionOverride> value;
    {
        MutexLock lock(mutex);
        const Entry *entry = _find(p_region);
        if (!entry && p_region != StringName() && _resolve(p_region) < 0) { return false; }
        if (!entry || !(entry->fields & bit)) { entry = overrides.getptr(0); }
        if (entry) { value = entry->value; }
    }
    if (value.is_null()) { value.instantiate(); }
    r_value = value->get(p_field);
    return true;
}
uint32_t GSRegionOverrideState::own_fields(const StringName &p_region) const {
    MutexLock lock(mutex);
    const Entry *entry = _find(p_region);
    return entry ? entry->fields : 0u;
}
void GSRegionOverrideState::list_regions(LocalVector<RegionProperties> &r_regions) const {
    MutexLock lock(mutex);
    r_regions.clear();
    HashSet<int> listed;
    for (const auto &item : region_ids) {
        if (listed.has(item.value)) { continue; }
        listed.insert(item.value);
        const Entry *entry = overrides.getptr(item.value);
        r_regions.push_back({ item.key, entry ? entry->fields : 0u });
    }
    for (const auto &item : overrides) {
        if (item.key > 0 && !listed.has(item.key)) { r_regions.push_back({ StringName(itos(item.key)), item.value.fields }); }
    }
    for (const auto &item : unresolved) { r_regions.push_back({ item.key, item.value.fields }); }
}
static const char *EMISSION_FIELD = "emissive";
bool GSRegionOverrideState::split_property(const StringName &p_name, StringName &r_region, StringName &r_field) {
    const String name = p_name;
    if (!name.begins_with("regions/")) { return false; }
    const int region_start = 8;
    const int field_slash = name.rfind_char('/'); // A region name may itself contain slashes: the field is what follows the last one.
    if (field_slash <= region_start) { return false; }
    r_region = name.substr(region_start, field_slash - region_start);
    const String field = name.substr(field_slash + 1);
    r_field = field == EMISSION_PROPERTY ? String(EMISSION_FIELD) : field;
    return field != EMISSION_FIELD && GaussianSplatRegionOverride::field_bit(r_field) != 0;
}
bool GSRegionOverrideState::owns_property(const StringName &p_name) const {
    StringName region, field;
    return split_property(p_name, region, field) && (own_fields(region) & GaussianSplatRegionOverride::field_bit(field)) != 0;
}
// A scene stores only what a region owns: an inherited value keeps following the object, and a scene without overrides stores
// nothing.
void GSRegionOverrideState::get_property_list(List<PropertyInfo> *p_list, const Node *p_node) const {
    if (!given_back(p_node).is_empty()) {
        p_list->push_back(PropertyInfo(Variant::PACKED_STRING_ARRAY, GIVEN_BACK_PROPERTY, PROPERTY_HINT_NONE, "", PROPERTY_USAGE_STORAGE));
    }
    LocalVector<RegionProperties> regions;
    list_regions(regions);
    if (regions.is_empty()) { return; }
    List<PropertyInfo> fields;
    ClassDB::get_property_list(GaussianSplatRegionOverride::get_class_static(), &fields, true);
    for (const RegionProperties &region : regions) {
        for (const PropertyInfo &field : fields) {
            const uint32_t bit = GaussianSplatRegionOverride::field_bit(field.name);
            if (bit == 0) { continue; }
            PropertyInfo property = field;
            property.name = "regions/" + String(region.region) + "/" + (field.name == EMISSION_FIELD ? String(EMISSION_PROPERTY) : field.name);
            property.usage = PROPERTY_USAGE_EDITOR | ((region.own_fields & bit) ? PROPERTY_USAGE_STORAGE : PROPERTY_USAGE_NONE);
            p_list->push_back(property);
        }
    }
}
// The regions/ values that a scene below this one sets and p_node gave back: an instance or an inherited scene has to store that
// they are gone, or loading brings them back. The property itself cannot say it: read, it gives the value in effect.
PackedStringArray GSRegionOverrideState::given_back(const Node *p_node) const {
    PackedStringArray names;
    for (const Node *node = p_node; node; node = node->get_owner()) {
        // As PropertyUtils::get_node_states_stack(): the root of the scene that is saved has its own old state as the instance state.
        Ref<SceneState> state = node->get_owner() ? node->get_scene_instance_state() : node->get_scene_inherited_state();
        for (; state.is_valid(); state = state->get_base_scene_state()) {
            const int index = state->find_node_by_path(node->get_path_to(p_node));
            if (index < 0 || index >= state->get_node_count()) { continue; }
            for (int i = 0; i < state->get_node_property_count(index); ++i) {
                const String name = state->get_node_property_name(index, i);
                StringName region, field;
                if (split_property(name, region, field) && !names.has(name) && !owns_property(name)) {
                    names.push_back(name);
                }
            }
        }
    }
    return names;
}
PackedStringArray GSRegionOverrideState::region_property_names() const {
    LocalVector<RegionProperties> regions;
    list_regions(regions);
    PackedStringArray names;
    for (const RegionProperties &region : regions) { names.push_back(region.region); }
    return names;
}
PackedStringArray GSRegionOverrideState::unresolved_regions() const {
    MutexLock lock(mutex);
    PackedStringArray names;
    for (const auto &item : unresolved) { names.push_back(item.key); }
    return names;
}
void GSRegionOverrideState::set_override(int p_region, const Ref<GaussianSplatRegionOverride> &p_override) {
    ERR_FAIL_COND(p_region < 0 || p_region > 65535 || p_override.is_null());
    MutexLock lock(mutex); overrides[p_region] = { p_override, GaussianSplatRegionOverride::FIELD_ALL, StringName() };
    region_changes.increment();
}
void GSRegionOverrideState::clear_override(int p_region) { MutexLock lock(mutex); overrides.erase(p_region); region_changes.increment(); }
void GSRegionOverrideState::clear_all() { MutexLock lock(mutex); overrides.clear(); unresolved.clear(); hidden = false; region_changes.increment(); }
void GSRegionOverrideState::set_hidden(bool p_hidden) { MutexLock lock(mutex); hidden = p_hidden; region_changes.increment(); }
Ref<GaussianSplatRegionOverride> GSRegionOverrideState::whole_asset() {
    MutexLock lock(mutex);
    Entry &entry = overrides[0];
    if (entry.value.is_null()) { entry.value.instantiate(); region_changes.increment(); }
    return entry.value;
}
bool GSRegionOverrideState::is_hidden() const { MutexLock lock(mutex); return hidden; }
bool GSRegionOverrideState::has_overrides() const { MutexLock lock(mutex); return hidden || !overrides.is_empty(); }
float GSRegionOverrideState::resolve_opacity(int p_region) const {
    MutexLock lock(mutex);
    if (hidden) { return 0.0f; }
    const auto *value = overrides.getptr(p_region);
    // Missing regions, and regions that do not own their opacity, inherit the whole-asset default.
    if (!value || !(value->fields & GaussianSplatRegionOverride::FIELD_OPACITY)) { value = overrides.getptr(0); }
    return value ? CLAMP(value->value->get_opacity(), 0.0f, 1.0f) : 1.0f;
}
void GSRegionOverrideState::snapshot(LocalVector<RegionOverrideGPU> &r_entries) const {
    MutexLock lock(mutex);
    r_entries.clear();
    // The renderer asks every node in every frame, and most have no override: no Resource is built for them.
    static const RegionOverrideGPU neutral = GaussianSplatRegionOverride().pack_for_upload();
    const auto *whole = overrides.getptr(0);
    const RegionOverrideGPU fallback = whole ? whole->value->pack_for_upload() : neutral;
    uint32_t length = segment_len;
    for (const auto &item : overrides) { length = MAX(length, uint32_t(item.key + 1)); }
    r_entries.resize(length);
    for (uint32_t region = 0; region < length; ++region) {
        const auto *value = overrides.getptr(int(region));
        r_entries[region] = value ? GaussianSplatRegionOverride::merge_packed(value->value->pack_for_upload(), fallback, value->fields) : fallback;
        if (hidden) { r_entries[region].flags |= GS_REGION_HIDE; }
    }
}
