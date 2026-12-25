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
    pipeline_cache.clear();
    if (shader_version.is_valid()) {
        shader_source->version_free(shader_version);
        shader_version = RID();
    }
    shader_source.reset();
}

bool GsSplatSceneDepthPass::draw(RID p_splat_color, RID p_splat_normal_depth, RID p_framebuffer, const GsSplatSceneDepthPush &p_push) {
    RenderingDevice *rd = RenderingDevice::get_singleton();
    UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
    RendererRD::MaterialStorage *material_storage = RendererRD::MaterialStorage::get_singleton();
    if (!rd || !uniform_set_cache || !material_storage || !rd->texture_is_valid(p_splat_color) ||
            !rd->texture_is_valid(p_splat_normal_depth) || !rd->framebuffer_is_valid(p_framebuffer)) {
        return false;
    }

    if (!shader_source) {
        shader_source = std::make_unique<GsSplatSceneDepthShaderRD>();
        Vector<String> variants;
        variants.push_back(String());
        shader_source->initialize(variants);
        shader_version = shader_source->version_create();
        RD::PipelineRasterizationState raster_state;
        raster_state.cull_mode = RD::POLYGON_CULL_DISABLED;
        RD::PipelineDepthStencilState depth_state;
        depth_state.enable_depth_test = true;
        depth_state.enable_depth_write = true;
        depth_state.depth_compare_operator = RD::COMPARE_OP_GREATER_OR_EQUAL; // Reversed depth: the nearer one stays.
        pipeline_cache.setup(shader_source->version_get_shader(shader_version, 0), RD::RENDER_PRIMITIVE_TRIANGLES, raster_state,
                RD::PipelineMultisampleState(), depth_state, RD::PipelineColorBlendState::create_disabled(0), 0);
    }
    const RID shader = shader_source->version_get_shader(shader_version, 0);
    ERR_FAIL_COND_V(shader.is_null(), false);

    const RID sampler = material_storage->sampler_rd_get_default(RS::CANVAS_ITEM_TEXTURE_FILTER_NEAREST, RS::CANVAS_ITEM_TEXTURE_REPEAT_DISABLED);
    const RD::Uniform u_color(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, Vector<RID>({ sampler, p_splat_color }));
    const RD::Uniform u_normal_depth(RD::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 1, Vector<RID>({ sampler, p_splat_normal_depth }));

    rd->draw_command_begin_label("Gaussian Splat Depth");
    RD::DrawListID draw_list = rd->draw_list_begin(p_framebuffer);
    rd->draw_list_bind_render_pipeline(draw_list, pipeline_cache.get_render_pipeline(RD::INVALID_ID, rd->framebuffer_get_format(p_framebuffer)));
    rd->draw_list_bind_uniform_set(draw_list, uniform_set_cache->get_cache(shader, 0, u_color, u_normal_depth), 0);
    rd->draw_list_bind_index_array(draw_list, material_storage->get_quad_index_array());
    rd->draw_list_set_push_constant(draw_list, &p_push, sizeof(GsSplatSceneDepthPush));
    rd->draw_list_draw(draw_list, true);
    rd->draw_list_end();
    rd->draw_command_end_label();
    return true;
}
