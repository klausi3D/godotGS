#ifndef GS_SPLAT_SCENE_DEPTH_PASS_H
#define GS_SPLAT_SCENE_DEPTH_PASS_H

#include "servers/rendering/renderer_rd/pipeline_cache_rd.h"
#include "servers/rendering/rendering_device.h"

#include <memory>

class GsSplatSceneDepthShaderRD;

// Push constants of gs_splat_scene_depth.glsl. The depth fields are those of the viewport composite (OutputCopyParams).
struct GsSplatSceneDepthPush {
    float z_near;
    float z_far;
    float depth_linearize_mul;
    float depth_linearize_add;
    int32_t depth_is_orthogonal;
    float min_coverage;
    float pad0;
    float pad1;
};
static_assert(sizeof(GsSplatSceneDepthPush) == 32, "GsSplatSceneDepthPush must match SplatSceneDepthParams in gs_splat_scene_depth.glsl.");

// #1859: writes the depth of composited splats into the depth buffer of Godot's transparent pass, so that a transparent
// object behind the splats fails the depth test there. One depth per pixel cannot be right for a half-covered pixel: the
// splats count as solid from half coverage on, and the depth is the mean of what covers the pixel, not the nearest splat, so
// that a faint splat floating in front does not hide the transparent object behind it.
// Lives on the main RenderingDevice only; the resources are created at the first draw and freed by clear().
class GsSplatSceneDepthPass {
public:
    static constexpr float MIN_COVERAGE = 0.5f;

    GsSplatSceneDepthPass();
    ~GsSplatSceneDepthPass();

    // Draws into the depth-only framebuffer p_framebuffer; only nearer depths are written. Returns false when nothing was drawn.
    bool draw(RID p_splat_color, RID p_splat_normal_depth, RID p_framebuffer, const GsSplatSceneDepthPush &p_push);
    void clear();

private:
    std::unique_ptr<GsSplatSceneDepthShaderRD> shader_source;
    RID shader_version;
    PipelineCacheRD pipeline_cache;
};

#endif // GS_SPLAT_SCENE_DEPTH_PASS_H
