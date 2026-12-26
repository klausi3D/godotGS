#ifndef GS_SPLAT_SCENE_DEPTH_PASS_H
#define GS_SPLAT_SCENE_DEPTH_PASS_H

#include "servers/rendering/renderer_rd/pipeline_cache_rd.h"
#include "servers/rendering/rendering_device.h"

#include <memory>

class GsSplatSceneDepthShaderRD;

// Push constants of gs_splat_scene_depth.glsl. The depth fields are those of the viewport composite (OutputCopyParams);
// only MODE_SPLATS reads them. The drawn size is the part of the splat images, from their first pixel, that holds the picture.
struct GsSplatSceneDepthPush {
    float z_near;
    float z_far;
    float depth_linearize_mul;
    float depth_linearize_add;
    int32_t depth_is_orthogonal;
    float min_coverage;
    int32_t drawn_width;
    int32_t drawn_height;
};
static_assert(sizeof(GsSplatSceneDepthPush) == 32, "GsSplatSceneDepthPush must match SplatSceneDepthParams in gs_splat_scene_depth.glsl.");

// #1859: the full-screen passes that sort the splats against Godot's transparent objects per pixel, for the objects that
// are neither wholly behind the splats nor wholly in front of them. One depth per pixel cannot be right for a half-covered
// pixel: the splats count as solid from half coverage on, at the depth where their front-to-back coverage reaches one half.
// Lives on the main RenderingDevice only; the resources of a mode are created by prepare() or at its first draw, and freed by
// clear().
class GsSplatSceneDepthPass {
public:
    static constexpr float MIN_COVERAGE = 0.5f;

    enum Mode {
        // Splat color and normal/depth image of one renderer -> depth buffer. Only nearer depths are written.
        MODE_SPLATS,
        // Splat layer, depth from MODE_SPLATS and scene depth -> depth buffer that lets only fragments in front of solid
        // splats through, and nothing where there are none.
        MODE_GATE,
        // The same with a multisampled scene depth, per sample.
        MODE_GATE_MSAA,
        // Splat layer and depth from MODE_SPLATS -> the copy of the scene depth that materials read (a color target).
        MODE_DEPTH_TEXTURE,
        MODE_MAX,
    };

    GsSplatSceneDepthPass();
    ~GsSplatSceneDepthPass();

    // For each picture in which the pass is not needed yet: the first call has the shader of the mode compiled by worker threads,
    // the next one creates the pipeline, later ones do nothing. No textures. Without this, the first pane of glass in front of the
    // splats waits for it.
    void prepare(Mode p_mode, RD::FramebufferFormatID p_format);

    // p_scene_depth is for the gate modes only. Returns false when nothing was drawn.
    bool draw(Mode p_mode, RID p_framebuffer, RID p_splat_color, RID p_splat_depth, RID p_scene_depth, const GsSplatSceneDepthPush &p_push);
    void clear();

private:
    std::unique_ptr<GsSplatSceneDepthShaderRD> shader_source;
    RID shader_version;
    PipelineCacheRD pipeline_cache[MODE_MAX];
    bool has_pipeline_cache[MODE_MAX] = {};
    RD::FramebufferFormatID prepared_format[MODE_MAX] = { RD::INVALID_ID, RD::INVALID_ID, RD::INVALID_ID, RD::INVALID_ID };

    // Returns whether the shader of the mode was requested before.
    bool _request_shader(Mode p_mode);
    RID _get_shader(Mode p_mode);
};

#endif // GS_SPLAT_SCENE_DEPTH_PASS_H
