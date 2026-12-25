extern "C" int test_node_region_properties_cpp_force_link() { return 0; }
#include "test_macros.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_world.h"
#include "../nodes/gaussian_splat_node_3d.h"
#include "../nodes/gaussian_splat_world_3d.h"
#include "../resources/gaussian_splat_region_override.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "scene/animation/animation_player.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "scene/resources/animation_library.h"
#include "scene/resources/packed_scene.h"
#include "tests/test_utils.h"
#include <cstring>

// GaussianSplatNode3D: tint, tint_strength, emission and regions/<name>/<field> as properties. Judged on the rows
// GaussianSplatRenderer::sync_region_overrides() uploads (GSRegionOverrideState::snapshot), not on what the getters say.
// The pixels are judged by tests/runtime/test_splat_region_animation.gd.
namespace TestNodeRegionProperties {

using Rows = LocalVector<RegionOverrideGPU>;

static Dictionary manifest(int p_red, int p_green) {
    Array regions;
    for (int i = 0; i < 2; ++i) {
        Dictionary region;
        region["id"] = i == 0 ? p_red : p_green;
        region["name"] = i == 0 ? "red" : "green";
        regions.push_back(region);
    }
    Dictionary metadata;
    metadata["regions"] = regions;
    return metadata;
}

static Ref<GaussianSplatAsset> make_asset(int p_red = 1, int p_green = 2) {
    Ref<GaussianSplatAsset> asset;
    asset.instantiate();
    asset->set_import_metadata(manifest(p_red, p_green));
    return asset;
}

struct Lamp {
    GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
    Lamp() { node->set_name("Lamp"); node->set_splat_asset(make_asset()); }
    ~Lamp() { memdelete(node); }
};

static Rows rows_of(const GaussianSplatNode3D *p_node) {
    Rows rows;
    p_node->test_region_overrides()->snapshot(rows);
    return rows;
}

static bool same(const Rows &p_a, const Rows &p_b) {
    return p_a.size() == p_b.size() && (p_a.is_empty() || memcmp(p_a.ptr(), p_b.ptr(), p_a.size() * sizeof(RegionOverrideGPU)) == 0);
}

static bool write(Object *p_object, const char *p_property, const Variant &p_value) {
    bool valid = false;
    p_object->set(p_property, p_value, &valid);
    return valid;
}

static float red_glow(const RegionOverrideGPU &p_row) { return Math::half_to_float(uint16_t(p_row.emissive_opacity[0])); }
static float green_glow(const RegionOverrideGPU &p_row) { return Math::half_to_float(uint16_t(p_row.emissive_opacity[0] >> 16)); }
static float opacity_of(const RegionOverrideGPU &p_row) { return Math::half_to_float(uint16_t(p_row.emissive_opacity[1] >> 16)); }

TEST_CASE("[GaussianSplatting][Node] region properties give the same GPU table rows as the methods") {
    Lamp by_method, by_property;
    by_method.node->set_tint(Color(0.2, 0.4, 0.6), 0.5);
    by_method.node->set_emissive(Color(0, 3, 0));
    Ref<GaussianSplatRegionOverride> value;
    value.instantiate();
    value->set_tint(Color(1, 0, 0));
    value->set_tint_strength(0.75);
    value->set_emissive(Color(4, 2, 1));
    value->set_opacity(0.25);
    value->set_wind_enabled(false);
    value->set_cast_shadow(false);
    value->set_highlight(true);
    by_method.node->set_region_override(by_method.node->get_region_id("red"), value);

    CHECK(write(by_property.node, "tint", Color(0.2, 0.4, 0.6)));
    CHECK(write(by_property.node, "tint_strength", 0.5));
    CHECK(write(by_property.node, "emission", Color(0, 3, 0)));
    CHECK(write(by_property.node, "regions/red/tint", Color(1, 0, 0)));
    CHECK(write(by_property.node, "regions/red/tint_strength", 0.75));
    CHECK(write(by_property.node, "regions/red/emission", Color(4, 2, 1)));
    CHECK(write(by_property.node, "regions/red/opacity", 0.25));
    CHECK(write(by_property.node, "regions/red/wind_enabled", false));
    CHECK(write(by_property.node, "regions/red/cast_shadow", false));
    CHECK_FALSE(same(rows_of(by_method.node), rows_of(by_property.node))); // One value short: the comparison can fail.
    CHECK(write(by_property.node, "regions/red/highlight", true));
    CHECK(same(rows_of(by_method.node), rows_of(by_property.node)));
    const Rows rows = rows_of(by_property.node);
    if (rows.size() != 3) { FAIL("one row per region id, got ", rows.size()); return; }
    CHECK(red_glow(rows[1]) == 4.0f);
    CHECK(green_glow(rows[2]) == 3.0f);

    // What a method wrote, the properties read, also after the held resource changes.
    CHECK(Color(by_method.node->get("tint")) == Color(0.2, 0.4, 0.6));
    CHECK(float(by_method.node->get("tint_strength")) == 0.5f);
    CHECK(Color(by_method.node->get("regions/red/emission")) == Color(4, 2, 1));
    CHECK(Color(by_method.node->get("regions/green/emission")) == Color(0, 3, 0)); // Inherited.
    value->set_emissive(Color(5, 5, 5));
    CHECK(Color(by_method.node->get("regions/red/emission")) == Color(5, 5, 5));

    CHECK(write(by_property.node, "regions/red/emission", Color(5, 5, 5)));
    CHECK(same(rows_of(by_method.node), rows_of(by_property.node)));
    by_method.node->clear_all_region_overrides();
    CHECK(Color(by_method.node->get("regions/red/emission")) == Color(0, 0, 0));
}

TEST_CASE("[GaussianSplatting][Node] the glow of a region has one property name") {
    Lamp lamp;
    CHECK(write(lamp.node, "regions/red/emission", Color(1, 0, 0)));
    CHECK_FALSE(write(lamp.node, "regions/red/emissive", Color(2, 0, 0))); // The name of the override resource's own property.
    CHECK(Color(lamp.node->get("regions/red/emission")) == Color(1, 0, 0));
    List<PropertyInfo> properties;
    lamp.node->get_property_list(&properties);
    int listed = 0;
    for (const PropertyInfo &property : properties) {
        CHECK_FALSE_MESSAGE(property.name.ends_with("emissive"), property.name);
        listed += property.name == "emission" || property.name == "regions/red/emission" || property.name == "regions/green/emission";
    }
    CHECK(listed == 3);
}

TEST_CASE("[GaussianSplatting][Node] a region owns only the properties written to it and inherits the others") {
    Lamp lamp;
    CHECK(write(lamp.node, "regions/red/emission", Color(2, 0, 0)));
    // The object changes AFTER the region was written, as when both are animated.
    CHECK(write(lamp.node, "tint", Color(0, 0, 1)));
    CHECK(write(lamp.node, "tint_strength", 1.0));
    CHECK(write(lamp.node, "emission", Color(0, 7, 0)));
    Rows rows = rows_of(lamp.node);
    if (rows.size() != 3) { FAIL("one row per region id, got ", rows.size()); return; }
    CHECK(rows[1].tint[2] == 1.0f);
    CHECK(rows[1].tint[0] == 0.0f);
    CHECK(rows[1].tint[3] == 1.0f);
    CHECK(red_glow(rows[1]) == 2.0f);
    CHECK(green_glow(rows[1]) == 0.0f);
    CHECK(green_glow(rows[2]) == 7.0f);

    // Zero opacity hides the region; the ray query resolves the same value as the table.
    CHECK(write(lamp.node, "regions/red/opacity", 0.0));
    rows = rows_of(lamp.node);
    CHECK((rows[1].flags & GS_REGION_HIDE) != 0);
    CHECK((rows[2].flags & GS_REGION_HIDE) == 0);
    CHECK(opacity_of(rows[1]) == 0.0f);
    CHECK(lamp.node->test_region_overrides()->resolve_opacity(1) == 0.0f);
    CHECK(lamp.node->test_region_overrides()->resolve_opacity(2) == 1.0f);

    // Reverting is null: the region follows the object again, and with its last own value the entry goes too.
    CHECK(lamp.node->property_can_revert("regions/red/opacity"));
    CHECK(lamp.node->property_get_revert("regions/red/opacity").get_type() == Variant::NIL);
    CHECK_FALSE(lamp.node->property_can_revert("regions/red/tint"));
    CHECK(write(lamp.node, "regions/red/opacity", Variant()));
    CHECK(write(lamp.node, "regions/red/emission", Variant()));
    rows = rows_of(lamp.node);
    CHECK(memcmp(&rows[1], &rows[2], sizeof(RegionOverrideGPU)) == 0);
    CHECK(lamp.node->test_region_overrides()->own_fields("red") == 0u);
}

TEST_CASE("[GaussianSplatting][Node] region properties follow the name when a new bake moves the ids") {
    Lamp lamp;
    CHECK(write(lamp.node, "regions/red/emission", Color(2, 0, 0)));
    CHECK(write(lamp.node, "regions/green/emission", Color(0, 3, 0)));
    // The ids are swapped in place, as by a re-import.
    lamp.node->get_splat_asset()->set_import_metadata(manifest(2, 1));
    Rows rows = rows_of(lamp.node);
    if (rows.size() != 3) { FAIL("one row per region id, got ", rows.size()); return; }
    CHECK(red_glow(rows[2]) == 2.0f);
    CHECK(green_glow(rows[1]) == 3.0f);

    // No region of that name: no effect, but not lost, and the node says so.
    lamp.node->set_splat_asset(Ref<GaussianSplatAsset>());
    CHECK(rows_of(lamp.node).size() == 1);
    CHECK(Color(lamp.node->get("regions/red/emission")) == Color(2, 0, 0));
    CHECK(String("\n").join(lamp.node->get_configuration_warnings()).contains("green"));
    lamp.node->set_splat_asset(make_asset(5, 9));
    rows = rows_of(lamp.node);
    if (rows.size() != 10) { FAIL("one row per region id, got ", rows.size()); return; }
    CHECK(red_glow(rows[5]) == 2.0f);
    CHECK(green_glow(rows[9]) == 3.0f);
    CHECK_FALSE(String("\n").join(lamp.node->get_configuration_warnings()).contains("green"));

    // A region without a name is addressed by its id; other spellings of a number are names.
    CHECK(write(lamp.node, "regions/7/tint_strength", 1.0));
    CHECK(rows_of(lamp.node)[7].tint[3] == 1.0f);
    bool known = true;
    lamp.node->get("regions/07/tint_strength", &known);
    CHECK_FALSE(known);
    lamp.node->get("regions/blue/tint", &known);
    CHECK_FALSE(known);
    CHECK_FALSE(write(lamp.node, "regions/red/no_such_value", 1.0));
    CHECK_FALSE(write(lamp.node, "regions/red", 1.0));
}

TEST_CASE("[GaussianSplatting][Node] a node without overrides holds none, and a changed value rebuilds no rows") {
    Lamp lamp;
    const Ref<GSRegionOverrideState> state = lamp.node->test_region_overrides();
    // Loading a scene that stores the defaults, or a track that holds them, must not create an override.
    CHECK(write(lamp.node, "tint", Color(1, 1, 1)));
    CHECK(write(lamp.node, "tint_strength", 0.0));
    CHECK(write(lamp.node, "emission", Color(0, 0, 0)));
    CHECK_FALSE(write(lamp.node, "hidden", false)); // No property: Node3D.visible can be animated.
    CHECK_FALSE(state->has_overrides());
    // Only the first write of a region reports a new layout (the director then rebuilds the instance rows once).
    bool layout_changed = false;
    CHECK(state->set_field("red", "emissive", Color(1, 0, 0), layout_changed));
    CHECK(layout_changed);
    CHECK(state->set_field("red", "emissive", Color(2, 0, 0), layout_changed));
    CHECK_FALSE(layout_changed);
    CHECK(state->set_field("red", "opacity", 0.5, layout_changed));
    CHECK_FALSE(layout_changed);
    CHECK(state->has_overrides());
}

TEST_CASE("[GaussianSplatting][Node][SceneTree] an AnimationPlayer value track interpolates a region and leaves its neighbour") {
    SceneTree *tree = SceneTree::get_singleton();
    if (!tree || !tree->get_root()) { FAIL("the SceneTree root is required"); return; }
    for (const bool enabled : { true, false }) {
        Node3D *scene = memnew(Node3D);
        GaussianSplatNode3D *lamp = memnew(GaussianSplatNode3D);
        lamp->set_name("Lamp");
        lamp->set_splat_asset(make_asset());
        scene->add_child(lamp);
        Ref<Animation> animation;
        animation.instantiate();
        animation->set_length(1.0);
        const struct {
            const char *path;
            Variant from, to;
        } tracks[] = {
            { "Lamp:regions/red/emission", Color(0, 0, 0), Color(4, 2, 0) },
            { "Lamp:regions/red/opacity", 1.0, 0.5 },
            { "Lamp:tint_strength", 0.0, 1.0 },
        };
        for (const auto &track : tracks) {
            const int index = animation->add_track(Animation::TYPE_VALUE);
            animation->track_set_path(index, NodePath(track.path));
            animation->track_insert_key(index, 0.0, track.from);
            animation->track_insert_key(index, 1.0, track.to);
            animation->track_set_enabled(index, enabled);
        }
        Ref<AnimationLibrary> library;
        library.instantiate();
        library->add_animation("glow", animation);
        AnimationPlayer *player = memnew(AnimationPlayer);
        scene->add_child(player);
        player->add_animation_library("", library);
        player->set_callback_mode_process(AnimationMixer::ANIMATION_CALLBACK_MODE_PROCESS_MANUAL);
        tree->get_root()->add_child(scene);
        const Rows before = rows_of(lamp);
        player->play("glow");
        player->advance(0.0);
        player->advance(0.5);
        const Rows halfway = rows_of(lamp);
        if (halfway.size() != 3) {
            FAIL_CHECK("one row per region id, got ", halfway.size());
        } else if (enabled) {
            CHECK(red_glow(halfway[1]) == doctest::Approx(2.0f).epsilon(0.001));
            CHECK(green_glow(halfway[1]) == doctest::Approx(1.0f).epsilon(0.001));
            CHECK(opacity_of(halfway[1]) == doctest::Approx(0.75f).epsilon(0.001));
            CHECK(halfway[1].tint[3] == doctest::Approx(0.5f).epsilon(0.001)); // The object's track reaches the region too.
            CHECK(red_glow(halfway[2]) == 0.0f);
            CHECK(opacity_of(halfway[2]) == 1.0f);
            CHECK(Color(lamp->get("regions/red/emission")).is_equal_approx(Color(2, 1, 0)));
        } else {
            CHECK(same(before, halfway));
            CHECK_FALSE(lamp->test_region_overrides()->has_overrides());
        }
        tree->get_root()->remove_child(scene);
        memdelete(scene);
    }
}

TEST_CASE("[GaussianSplatting][Node][SceneTree] region properties survive a scene file and an untouched node stores none") {
    const String path = TestUtils::get_temp_path("node_region_properties.tscn");
    Rows expected;
    {
        Lamp lamp;
        CHECK(write(lamp.node, "tint", Color(0.5, 0.25, 1)));
        CHECK(write(lamp.node, "tint_strength", 0.5));
        CHECK(write(lamp.node, "regions/green/emission", Color(0, 3, 0)));
        // The object's value written into the region: own, so it must be stored although nothing looks different today.
        CHECK(write(lamp.node, "regions/green/opacity", 1.0));
        GaussianSplatNode3D *plain = memnew(GaussianSplatNode3D);
        plain->set_name("Plain");
        plain->set_splat_asset(make_asset());
        lamp.node->add_child(plain);
        plain->set_owner(lamp.node);
        expected = rows_of(lamp.node);
        Ref<PackedScene> scene;
        scene.instantiate();
        if (scene->pack(lamp.node) != OK || ResourceSaver::save(scene, path) != OK) { FAIL("the scene must save to ", path); return; }
    }
    const Ref<PackedScene> loaded = ResourceLoader::load(path, "PackedScene", ResourceFormatLoader::CACHE_MODE_IGNORE);
    if (loaded.is_null()) { FAIL("the scene must load from ", path); return; }
    const Ref<SceneState> state = loaded->get_state();
    HashSet<String> stored;
    for (int node = 0; node < state->get_node_count(); ++node) {
        for (int i = 0; i < state->get_node_property_count(node); ++i) {
            const String name = state->get_node_property_name(node, i);
            if (name.begins_with("regions/") || name == "tint" || name == "tint_strength" || name == "emission") {
                stored.insert(String(state->get_node_name(node)) + ":" + name);
            }
        }
    }
    CHECK(stored.size() == 4);
    for (const String name : { "Lamp:tint", "Lamp:tint_strength", "Lamp:regions/green/emission", "Lamp:regions/green/opacity" }) {
        CHECK_MESSAGE(stored.has(name), name);
    }
    Node *root = loaded->instantiate();
    GaussianSplatNode3D *lamp = Object::cast_to<GaussianSplatNode3D>(root);
    if (!lamp) {
        FAIL("the scene root must be the node");
    } else {
        CHECK(same(expected, rows_of(lamp)));
        CHECK(lamp->test_region_overrides()->own_fields("green") ==
                (GaussianSplatRegionOverride::FIELD_EMISSIVE | GaussianSplatRegionOverride::FIELD_OPACITY));
        Node *copy = lamp->duplicate();
        CHECK(same(expected, rows_of(Object::cast_to<GaussianSplatNode3D>(copy))));
        memdelete(copy);
    }
    if (root) { memdelete(root); }
}

static Ref<PackedScene> save_and_load(Node *p_root, const String &p_name) {
    const String path = TestUtils::get_temp_path(p_name);
    Ref<PackedScene> scene;
    scene.instantiate();
    if (scene->pack(p_root) != OK || ResourceSaver::save(scene, path) != OK) { return Ref<PackedScene>(); }
    return ResourceLoader::load(path, "PackedScene", ResourceFormatLoader::CACHE_MODE_REPLACE);
}


TEST_CASE("[GaussianSplatting][Node] writing the same value again is no change, whatever number type it comes as") {
    Lamp lamp;
    const auto changes = [&](const char *p_property, const Variant &p_value) {
        const uint64_t before = GSRegionOverrideState::changes();
        CHECK(write(lamp.node, p_property, p_value));
        return GSRegionOverrideState::changes() - before;
    };
    CHECK(changes("regions/red/opacity", 0.3) > 0u);
    CHECK(changes("regions/red/opacity", 0.3) == 0u); // A track writes 64-bit floats, the resource holds 32 bits.
    CHECK(changes("regions/red/opacity", 1) > 0u);
    CHECK(changes("regions/red/opacity", 1) == 0u);
    CHECK(changes("regions/red/opacity", 1.0) == 0u);
    CHECK(changes("regions/red/highlight", true) > 0u);
    CHECK(changes("regions/red/highlight", 1) == 0u);
    CHECK(changes("tint_strength", 0) == 0u); // The default: no override.
    CHECK(lamp.node->test_region_overrides()->own_fields("") == 0u);
}

static Ref<GaussianSplatWorld> make_world(int p_red = 1, int p_green = 2) {
    Ref<GaussianSplatWorld> world;
    world.instantiate();
    world->set_metadata(manifest(p_red, p_green));
    return world;
}

static Rows rows_of(const GaussianSplatWorld3D *p_node) {
    Rows rows;
    p_node->test_region_overrides()->snapshot(rows);
    return rows;
}

TEST_CASE("[GaussianSplatting][Node] a splat world has the region properties of a splat object") {
    Lamp lamp;
    GaussianSplatWorld3D *world = memnew(GaussianSplatWorld3D);
    world->set_world(make_world());
    const Rows untouched = rows_of(world);
    for (Object *node : { static_cast<Object *>(lamp.node), static_cast<Object *>(world) }) {
        CHECK(write(node, "tint", Color(0.5, 0.25, 1)));
        CHECK(write(node, "tint_strength", 0.5));
        CHECK(write(node, "emission", Color(0, 3, 0)));
        CHECK(write(node, "regions/red/emission", Color(4, 2, 1)));
        CHECK(write(node, "regions/green/opacity", 0.25));
        CHECK_FALSE(write(node, "regions/red/emissive", Color(1, 1, 1)));
        CHECK_FALSE(write(node, "hidden", true));
    }
    CHECK(same(rows_of(lamp.node), rows_of(world)));
    CHECK_FALSE(same(rows_of(world), untouched));
    // The methods are the same values.
    CHECK(Color(world->get("regions/green/emission")) == Color(0, 3, 0)); // Inherited.
    world->set_emissive(Color(1, 1, 0));
    CHECK(Color(world->get("emission")) == Color(1, 1, 0));
    // Both list the same properties: a value that is set is stored, an inherited one is not.
    const auto listed = [](const Object *p_node) {
        List<PropertyInfo> properties;
        p_node->get_property_list(&properties);
        String names;
        for (const PropertyInfo &property : properties) {
            if (property.name.begins_with("regions/")) { names += property.name + ((property.usage & PROPERTY_USAGE_STORAGE) ? "+ " : " "); }
        }
        return names;
    };
    CHECK(listed(world) == listed(lamp.node));
    CHECK(listed(world).contains("regions/red/emission+ "));
    CHECK(listed(world).contains("regions/green/emission "));
    // null gives a value back.
    CHECK(world->property_can_revert("regions/red/emission"));
    CHECK(write(world, "regions/red/emission", Variant()));
    CHECK_FALSE(world->property_can_revert("regions/red/emission"));
    CHECK(Color(world->get("regions/red/emission")) == Color(1, 1, 0));
    memdelete(world);
}

TEST_CASE("[GaussianSplatting][Node] the region properties of a splat world follow the names of the world it shows") {
    GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
    // A scene file can set the values before the world.
    CHECK(write(node, "regions/red/emission", Color(2, 0, 0)));
    CHECK(node->test_region_overrides()->unresolved_regions().size() == 1);
    CHECK_MESSAGE(String("\n").join(node->get_configuration_warnings()).contains("red"), "the node does not warn");
    node->set_world(make_world(3, 5));
    CHECK(node->test_region_overrides()->unresolved_regions().is_empty());
    Rows rows = rows_of(node);
    if (rows.size() != 6) { FAIL("rows: ", rows.size()); memdelete(node); return; }
    CHECK(red_glow(rows[3]) == 2.0f);
    node->set_world(make_world(5, 3)); // Another world, with the names on other ids.
    rows = rows_of(node);
    if (rows.size() != 6) { FAIL("rows: ", rows.size()); memdelete(node); return; }
    CHECK(red_glow(rows[5]) == 2.0f);
    CHECK(red_glow(rows[3]) == 0.0f);
    memdelete(node);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree] region properties of a splat world survive a scene file") {
    const String path = TestUtils::get_temp_path("world_region_properties.tscn");
    Rows expected;
    {
        GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
        node->set_name("World");
        node->set_world(make_world());
        CHECK(write(node, "tint", Color(0.5, 0.25, 1)));
        CHECK(write(node, "tint_strength", 0.5));
        CHECK(write(node, "regions/green/emission", Color(0, 3, 0)));
        expected = rows_of(node);
        Ref<PackedScene> scene;
        scene.instantiate();
        const bool saved = scene->pack(node) == OK && ResourceSaver::save(scene, path) == OK;
        memdelete(node);
        if (!saved) { FAIL("the scene must save to ", path); return; }
    }
    const Ref<PackedScene> loaded = ResourceLoader::load(path, "PackedScene", ResourceFormatLoader::CACHE_MODE_IGNORE);
    if (loaded.is_null()) { FAIL("the scene must load from ", path); return; }
    GaussianSplatWorld3D *node = Object::cast_to<GaussianSplatWorld3D>(loaded->instantiate());
    if (!node) { FAIL("the scene root must be the node"); return; }
    CHECK(same(expected, rows_of(node)));
    memdelete(node);
}

TEST_CASE("[GaussianSplatting][Node] a lamp's shadow depends on opacity and flags of a region, not on its colour or glow") {
    Lamp lamp;
    CHECK(write(lamp.node, "regions/red/opacity", 1.0));
    const auto word = [&]() {
        const Rows rows = rows_of(lamp.node);
        return rows.size() > 1 ? GaussianSplatRegionOverride::shadow_word(rows[1]) : 0u;
    };
    const uint64_t before = word();
    CHECK(before != 0u);
    for (const char *property : { "regions/red/tint", "regions/red/emission" }) {
        CHECK(write(lamp.node, property, Color(0.25, 2, 3)));
        CHECK_MESSAGE(word() == before, String(property));
    }
    CHECK(write(lamp.node, "regions/red/tint_strength", 1.0));
    CHECK(write(lamp.node, "regions/red/highlight", true));
    CHECK(word() == before);
    CHECK(write(lamp.node, "regions/red/opacity", 0.5));
    CHECK(word() != before);
    CHECK(write(lamp.node, "regions/red/opacity", 1.0));
    CHECK(word() == before);
    CHECK(write(lamp.node, "regions/red/cast_shadow", false));
    CHECK(word() != before);
}

// p_lamp: a node with the regions red and green, which is freed here.
template <typename T>
static void check_given_back(T *p_lamp, const String &p_file) {
    Ref<PackedScene> lamp_scene;
    {
        CHECK(write(p_lamp, "regions/red/tint", Color(1, 0, 0)));
        CHECK(write(p_lamp, "regions/red/emission", Color(2, 0, 0)));
        CHECK(write(p_lamp, "regions/green/emission", Color(0, 3, 0)));
        lamp_scene = save_and_load(p_lamp, p_file + "_lamp.tscn");
        memdelete(p_lamp);
    }
    if (lamp_scene.is_null()) { FAIL("the lamp's scene must save and load"); return; }
    const auto stores = [](const T *p_node) {
        List<PropertyInfo> properties;
        p_node->get_property_list(&properties);
        for (const PropertyInfo &property : properties) { if (property.name == "inherited_region_values") { return true; } }
        return false;
    };
    {
        // The lamp's own scene, opened to be edited: there the value is just gone.
        Node *root = lamp_scene->instantiate(PackedScene::GEN_EDIT_STATE_MAIN);
        T *lamp = Object::cast_to<T>(root);
        if (!lamp) { FAIL("no lamp"); memdelete(root); return; }
        CHECK(write(lamp, "regions/red/tint", Variant()));
        CHECK_FALSE_MESSAGE(stores(lamp), "the scene itself has no base that sets a value");
        memdelete(root);
    }
    // A level with the lamp in it, as an instance and as the root of an inherited scene.
    for (const bool inherited : { false, true }) {
        const String what = inherited ? "inherited scene" : "instance";
        Node *root = inherited ? lamp_scene->instantiate(PackedScene::GEN_EDIT_STATE_MAIN_INHERITED) : memnew(Node3D);
        if (inherited) { // As EditorNode does for "New Inherited Scene".
            root->set_scene_inherited_state(lamp_scene->get_state());
            root->set_scene_file_path(String());
        } else {
            root->set_name("Level");
            Node *instance = lamp_scene->instantiate(PackedScene::GEN_EDIT_STATE_INSTANCE);
            root->add_child(instance);
            instance->set_owner(root);
        }
        T *lamp = Object::cast_to<T>(inherited ? root : root->get_child(0));
        if (!lamp) { FAIL(what, ": no lamp"); memdelete(root); return; }
        CHECK_FALSE_MESSAGE(stores(lamp), what, " without a change of its own stores a list");
        CHECK(write(lamp, "regions/red/tint", Variant())); // One value of the region ...
        CHECK(write(lamp, "regions/green/emission", Variant())); // ... and the only one.
        CHECK(write(lamp, "tint", Color(0, 0, 1)));
        const Rows expected = rows_of(lamp);
        const Ref<PackedScene> level = save_and_load(root, p_file + (inherited ? "_inherited.tscn" : "_level.tscn"));
        memdelete(root);
        if (level.is_null()) { FAIL(what, ": must save and load"); return; }
        const bool has_base = inherited ? level->get_state()->get_base_scene_state().is_valid() : level->get_state()->get_node_instance(1).is_valid();
        CHECK_MESSAGE(has_base, what, ": saved as a copy, so there is no base to come back from");
        root = level->instantiate();
        lamp = Object::cast_to<T>(inherited ? root : root->get_child(0));
        if (!lamp) { FAIL(what, ": no lamp after loading"); memdelete(root); return; }
        CHECK_MESSAGE(same(expected, rows_of(lamp)), what, ": the scene's value is back");
        CHECK_MESSAGE(Color(lamp->get("regions/red/tint")) == Color(0, 0, 1), what);
        CHECK_MESSAGE(Color(lamp->get("regions/red/emission")) == Color(2, 0, 0), what);
        CHECK_MESSAGE(lamp->test_region_overrides()->own_fields("green") == 0u, what);
        memdelete(root);
    }
}

TEST_CASE("[GaussianSplatting][Node][SceneTree] an instance that gives back a region value of its scene keeps it given back: splat object") {
    GaussianSplatNode3D *lamp = memnew(GaussianSplatNode3D);
    lamp->set_name("Lamp");
    lamp->set_splat_asset(make_asset());
    check_given_back(lamp, "region_object");
}

TEST_CASE("[GaussianSplatting][Node][SceneTree] an instance that gives back a region value of its scene keeps it given back: splat world") {
    GaussianSplatWorld3D *lamp = memnew(GaussianSplatWorld3D);
    lamp->set_name("Lamp");
    lamp->set_world(make_world());
    check_given_back(lamp, "region_world");
}

} // namespace TestNodeRegionProperties
