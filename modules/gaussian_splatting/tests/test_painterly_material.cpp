/**************************************************************************/
/*  test_painterly_material.cpp                                          */
/*  Gaussian Splatting Painterly Shader Permutation Tests                 */
/**************************************************************************/

#include "test_macros.h"

#include "../painterly/painterly_material.h"

#include "core/io/file_access.h"
#include "core/io/image.h"
#include "core/object/ref_counted.h"
#include "core/string/print_string.h"
#include "scene/resources/image_texture.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_device_binds.h"
#include "servers/rendering_server.h"

#ifdef TESTS_ENABLED

namespace TestGaussianSplatting {
namespace {

static bool defines_contains(const PackedStringArray &p_defines, const String &p_define) {
    for (int i = 0; i < p_defines.size(); i++) {
        if (p_defines[i] == p_define) {
            return true;
        }
    }
    return false;
}

class PainterlyChangedCounter : public RefCounted {
    GDCLASS(PainterlyChangedCounter, RefCounted);

    int changed_count = 0;

public:
    void on_material_changed() {
        changed_count++;
    }

    int get_changed_count() const {
        return changed_count;
    }

    static void _bind_methods() {}
};

} // namespace

TEST_CASE("[GaussianSplatting] Painterly material defines follow its three switches") {
    Ref<PainterlyMaterial> material;
    material.instantiate();
    for (int switches = 0; switches < 8; ++switches) {
        const bool palette = switches & 1, brush = switches & 2, lighting = switches & 4;
        material->set_palette_quantization_enabled(palette);
        material->set_brush_modulation_enabled(brush);
        material->set_lighting_stylization_enabled(lighting);
        const PackedStringArray defines = material->get_shader_define_strings();
        CHECK_MESSAGE(defines_contains(defines, "PAINTERLY_ENABLE_PALETTE") == palette, "switches ", switches);
        CHECK_MESSAGE(defines_contains(defines, "PAINTERLY_ENABLE_BRUSH") == brush, "switches ", switches);
        CHECK_MESSAGE(defines_contains(defines, "PAINTERLY_ENABLE_LIGHTING") == lighting, "switches ", switches);
    }
}

// #636: the two cases below build an `ImageTexture` via
// `ImageTexture::create_from_image()`, which reaches
// `ImageTexture::set_image()` -> `RenderingServer::get_singleton()->texture_2d_create()`
// (scene/resources/image_texture.cpp:99) with no null check. The RenderingServer
// singleton is only bootstrapped for `[SceneTree]`/`[Editor]`-tagged cases
// (tests/test_main.cpp:333), so both carry `[SceneTree]`. They need the headless
// RenderingServerDefault only — no RenderingDevice, hence no `[RequiresGPU]`.
TEST_CASE("[GaussianSplatting][SceneTree] Painterly material validation contract") {
    Ref<PainterlyMaterial> material;
    material.instantiate();

    CHECK(!material->has_required_resources());

    Vector<String> initial_missing = material->get_missing_resources();
    CHECK(initial_missing.find("palette_textures") != -1);
    CHECK(initial_missing.find("noise_luts") != -1);
    CHECK(initial_missing.find("stroke_density_curve") != -1);

    Ref<Image> image = Image::create_empty(1, 1, false, Image::FORMAT_RGBA8);
    REQUIRE(image.is_valid());
    image->fill(Color(1.0f, 1.0f, 1.0f, 1.0f));
    Ref<ImageTexture> texture = ImageTexture::create_from_image(image);
    REQUIRE(texture.is_valid());

    TypedArray<Texture2D> palettes;
    palettes.push_back(texture);
    material->set_palette_textures(palettes);

    TypedArray<Texture2D> noise_luts;
    noise_luts.push_back(texture);
    material->set_noise_luts(noise_luts);

    Ref<Curve> curve;
    curve.instantiate();
    material->set_stroke_density_curve(curve);

    CHECK(material->has_required_resources());
    CHECK(material->get_missing_resources().is_empty());

    material->set_palette_quantization_enabled(true);
    material->set_brush_modulation_enabled(true);
    material->set_lighting_stylization_enabled(true);

    material->set_cel_band_count(999);
    CHECK(material->get_cel_band_count() == 16);
    material->set_cel_band_count(-5);
    CHECK(material->get_cel_band_count() == 1);

    material->set_temporal_stability(-1.0f);
    CHECK(material->get_temporal_stability() == 0.0f);
    material->set_temporal_stability(2.0f);
    CHECK(material->get_temporal_stability() == 1.0f);

    Dictionary serialized = material->serialize();
    Ref<PainterlyMaterial> restored;
    restored.instantiate();
    restored->deserialize(serialized);

    CHECK(restored->has_required_resources());
    CHECK(restored->is_palette_quantization_enabled());
    CHECK(restored->is_brush_modulation_enabled());
    CHECK(restored->is_lighting_stylization_enabled());
    CHECK(restored->get_shader_define_strings() == material->get_shader_define_strings());
    CHECK(restored->get_cel_band_count() == material->get_cel_band_count());
    CHECK(restored->get_temporal_stability() == material->get_temporal_stability());
}

TEST_CASE("[GaussianSplatting] Painterly material clamps stroke density settings") {
    Ref<PainterlyMaterial> material;
    material.instantiate();

    SUBCASE("Resolution clamps to property range") {
        material->set_stroke_density_resolution(4096);
        CHECK(material->get_stroke_density_resolution() == 2048);

        material->set_stroke_density_resolution(1);
        CHECK(material->get_stroke_density_resolution() == 8);
    }

    SUBCASE("Strength clamps to property range") {
        material->set_stroke_density_strength(12.5f);
        CHECK(material->get_stroke_density_strength() == doctest::Approx(10.0f));
    }
}


TEST_CASE("[GaussianSplatting][SceneTree] Painterly deserialize emits a single changed signal") {
    Ref<PainterlyMaterial> source;
    source.instantiate();

    Ref<Image> image = Image::create_empty(1, 1, false, Image::FORMAT_RGBA8);
    REQUIRE(image.is_valid());
    image->fill(Color(1.0f, 1.0f, 1.0f, 1.0f));
    Ref<ImageTexture> texture = ImageTexture::create_from_image(image);
    REQUIRE(texture.is_valid());

    TypedArray<Texture2D> palettes;
    palettes.push_back(texture);
    source->set_palette_textures(palettes);

    TypedArray<Texture2D> noise_luts;
    noise_luts.push_back(texture);
    source->set_noise_luts(noise_luts);

    Ref<Curve> curve;
    curve.instantiate();
    source->set_stroke_density_curve(curve);
    source->set_palette_quantization_enabled(true);
    source->set_brush_modulation_enabled(true);
    source->set_lighting_stylization_enabled(true);
    source->set_stroke_density_strength(0.9f);
    source->set_stroke_density_resolution(128);
    source->set_temporal_stability(0.75f);

    const Dictionary serialized = source->serialize();

    Ref<PainterlyMaterial> restored;
    restored.instantiate();
    Ref<PainterlyChangedCounter> counter;
    counter.instantiate();

    const Error connect_err = restored->connect("changed", callable_mp(counter.ptr(), &PainterlyChangedCounter::on_material_changed));
    CHECK(connect_err == OK);
    if (connect_err != OK) {
        return;
    }

    restored->deserialize(serialized);
    CHECK_MESSAGE(counter->get_changed_count() == 1,
            "deserialize should coalesce setter updates and emit exactly one changed signal");
}

} // namespace TestGaussianSplatting

#endif // TESTS_ENABLED

// Force-link anchor (#178): a doctest TEST_CASE registers via a file-scope static
// initializer; MSVC drops this whole object from the module static library when
// nothing references it, silently discarding the cases. test_gaussian_splatting.h
// calls this symbol so the linker keeps the object and the cases actually run.
extern "C" int test_painterly_material_cpp_force_link() {
    return 0;
}
