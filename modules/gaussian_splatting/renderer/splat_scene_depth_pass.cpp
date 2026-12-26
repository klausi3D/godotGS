#include "splat_scene_depth_pass.h"

#include "../shaders/gs_splat_scene_depth.glsl.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

GsSplatSceneDepthPass::GsSplatSceneDepthPass() {
}

GsSplatSceneDepthPass::~GsSplatSceneDepthPass() {
    clear();
}

void GsSplatSceneDepthPass::clear() {
    for (int i = 0; i < MODE_MAX; i++) {
        pipeline_cache[i].clear();
        has_pipeline_cache[i] = false;
        prepared_format[i] = RD::INVALID_ID;
    }
    if (shader_version.is_valid()) {
        shader_source->version_free(shader_version);
        shader_version = RID();
    }
    shader_source.reset();
}

bool GsSplatSceneDepthPass::_request_shader(Mode p_mode) {
    if (!shader_source) {
        shader_source = std::make_unique<GsSplatSceneDepthShaderRD>();
        Vector<ShaderRD::VariantDefine> variants; // In the order of Mode. Each is a group of its own: a view needs two of them.
        variants.push_back(ShaderRD::VariantDefine(MODE_SPLATS, "\n#define MODE_SPLATS\n", false));
        variants.push_back(ShaderRD::VariantDefine(MODE_GATE, "\n#define MODE_GATE\n", false));
        variants.push_back(ShaderRD::VariantDefine(MODE_GATE_MSAA, "\n#define MODE_GATE\n#define SCENE_DEPTH_MSAA\n", false));
        variants.push_back(ShaderRD::VariantDefine(MODE_DEPTH_TEXTURE, "\n#define MODE_DEPTH_TEXTURE\n", false));
        shader_source->initialize(variants);
        shader_version = shader_source->version_create();
        shader_source->version_is_valid(shader_version); // No group is enabled yet: this only makes room for them.
    }
    const bool requested = shader_source->is_group_enabled(p_mode);
    shader_source->enable_group(p_mode);
    return requested;
}

RID GsSplatSceneDepthPass::_get_shader(Mode p_mode) {
    _request_shader(p_mode);
    const RID shader = shader_source->version_get_shader(shader_version, p_mode);
    if (shader.is_valid() && !has_pipeline_cache[p_mode]) {
        RD::PipelineRasterizationState raster_state;
        raster_state.cull_mode = RD::POLYGON_CULL_DISABLED;
        RD::PipelineDepthStencilState depth_state;
        depth_state.enable_depth_test = p_mode != MODE_DEPTH_TEXTURE;
        depth_state.enable_depth_write = p_mode != MODE_DEPTH_TEXTURE;
        // Reversed depth: of several renderers, the nearer one stays.
        depth_state.depth_compare_operator = p_mode == MODE_SPLATS ? RD::COMPARE_OP_GREATER_OR_EQUAL : RD::COMPARE_OP_ALWAYS;
        pipeline_cache[p_mode].setup(shader, RD::RENDER_PRIMITIVE_TRIANGLES, raster_state, RD::PipelineMultisampleState(), depth_state,
                RD::PipelineColorBlendState::create_disabled(p_mode == MODE_DEPTH_TEXTURE ? 1 : 0), 0);
        has_pipeline_cache[p_mode] = true;
    }
    return shader;
}

void GsSplatSceneDepthPass::prepare(Mode p_mode, RD::FramebufferFormatID p_format) {
    if (p_format == prepared_format[p_mode] || !_request_shader(p_mode)) {
        return;
    }
    prepared_format[p_mode] = p_format; // Also if it fails: draw() reports that.
    if (_get_shader(p_mode).is_valid()) {
        pipeline_cache[p_mode].get_render_pipeline(RD::INVALID_ID, p_format);
    }
}

bool GsSplatSceneDepthPass::draw(Mode p_mode, RID p_framebuffer, RID p_splat_color, RID p_splat_depth, RID p_scene_depth, const GsSplatSceneDepthPush &p_push) {
    RenderingDevice *rd = RenderingDevice::get_singleton();
    UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
    RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
    const bool gate = p_mode == MODE_GATE || p_mode == MODE_GATE_MSAA;
    if (!rd || !uniform_set_cache || !material_storage || !rd->texture_is_valid(p_splat_color) ||
            !rd->texture_is_valid(p_splat_depth) || (gate && !rd->texture_is_valid(p_scene_depth)) ||
            !rd->framebuffer_is_valid(p_framebuffer) || p_push.drawn_width <= 0 || p_push.drawn_height <= 0) {
        return false;
    }

    const RID shader = _get_shader(p_mode);
    ERR_FAIL_COND_V(shader.is_null(), false);

    const RID sampler = material_storage->sampler_rd_get_default(RS::CANVAS_ITEM_TEXTURE_FILTER_NEAREST, RS::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
    const RD::Uniform u_color(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, Vector<RID>({ sampler, p_splat_color }));
    const RD::Uniform u_depth(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 1, Vector<RID>({ sampler, p_splat_depth }));
    RID uniform_set;
    if (gate) {
        const RD::Uniform u_scene(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 2, Vector<RID>({ sampler, p_scene_depth }));
        uniform_set = uniform_set_cache->get_cache(shader, 0, u_color, u_depth, u_scene);
    } else {
        uniform_set = uniform_set_cache->get_cache(shader, 0, u_color, u_depth);
    }

    rd->draw_command_begin_label("Gaussian Splat Depth");
    // The gate covers every pixel; the clear is for the stencil, which nothing has written there yet.
    RD::DrawListID draw_list = gate ? rd->draw_list_begin(p_framebuffer, RD::DRAW_CLEAR_ALL, Vector<Color>(), 1.0f, 0) : rd->draw_list_begin(p_framebuffer);
    rd->draw_list_bind_render_pipeline(draw_list, pipeline_cache[p_mode].get_render_pipeline(RD::INVALID_ID, rd->framebuffer_get_format(p_framebuffer)));
    rd->draw_list_bind_uniform_set(draw_list, uniform_set, 0);
    rd->draw_list_bind_index_array(draw_list, material_storage->get_quad_index_array());
    rd->draw_list_set_push_constant(draw_list, &p_push, sizeof(GsSplatSceneDepthPush));
    rd->draw_list_draw(draw_list, true);
    rd->draw_list_end();
    rd->draw_command_end_label();
    return true;
}
