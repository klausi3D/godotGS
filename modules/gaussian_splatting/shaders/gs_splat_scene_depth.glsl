#[vertex]

#version 450

#VERSION_DEFINES

layout(location = 0) out vec2 uv_interp;

// Vertex entry point for the full-screen quad of the splat depth passes.
void main() {
    vec2 base_arr[4] = vec2[](vec2(0.0, 0.0), vec2(0.0, 1.0), vec2(1.0, 1.0), vec2(1.0, 0.0));
    uv_interp = base_arr[gl_VertexIndex];
    gl_Position = vec4(uv_interp * 2.0 - 1.0, 0.0, 1.0);
}

#[fragment]

#version 450

#VERSION_DEFINES

// One of MODE_SPLATS, MODE_GATE (with SCENE_DEPTH_MSAA for a multisampled scene depth) and MODE_DEPTH_TEXTURE: see
// GsSplatSceneDepthPass::Mode (renderer/splat_scene_depth_pass.h).

layout(location = 0) in vec2 uv_interp;

layout(set = 0, binding = 0) uniform sampler2D splat_color; // a = coverage.
layout(set = 0, binding = 1) uniform sampler2D splat_depth;
#ifdef MODE_GATE
#ifdef SCENE_DEPTH_MSAA
layout(set = 0, binding = 2) uniform sampler2DMS scene_depth;
#else
layout(set = 0, binding = 2) uniform sampler2D scene_depth;
#endif
#endif

#ifdef MODE_DEPTH_TEXTURE
layout(location = 0) out float out_depth;
#endif

// Mirrors GsSplatSceneDepthPush (renderer/splat_scene_depth_pass.h). The depth fields have the meaning they have in
// viewport_blit.glsl; MODE_SPLATS inverts gs_linearize_scene_depth().
layout(push_constant, std430) uniform SplatSceneDepthParams {
    float z_near;
    float z_far;
    float depth_linearize_mul;
    float depth_linearize_add;
    int depth_is_orthogonal;
    float min_coverage;
    int drawn_width;
    int drawn_height;
} params;

// Fragment entry point: writes a raw (reversed) depth where the splats cover enough of the pixel.
void main() {
    // A depth must not be filtered, and the splat images can have fewer pixels than the scene. Only the drawn part of them holds
    // the picture: a smaller view is rastered into a larger grid, from its first pixel (#1873).
    ivec2 size = clamp(ivec2(params.drawn_width, params.drawn_height), ivec2(1), textureSize(splat_color, 0));
    ivec2 texel = clamp(ivec2(uv_interp * vec2(size)), ivec2(0), size - 1);
    bool solid = texelFetch(splat_color, texel, 0).a >= params.min_coverage;

#ifdef MODE_SPLATS
    if (!solid) {
        discard;
    }
    float view_z = mix(params.z_near, params.z_far, clamp(texelFetch(splat_depth, texel, 0).a, 0.0, 1.0));
    float raw_depth = 0.0;
    if (params.depth_is_orthogonal != 0) {
        raw_depth = (params.z_far - view_z) / max(params.z_far - params.z_near, 1e-6);
    } else {
        raw_depth = params.depth_linearize_add - params.depth_linearize_mul / max(view_z, 1e-6);
    }
    gl_FragDepth = clamp(raw_depth, 0.0, 1.0);
#else
    float splat = texelFetch(splat_depth, texel, 0).r;
    solid = solid && splat > 0.0;
#ifdef MODE_GATE
#ifdef SCENE_DEPTH_MSAA
    float scene = texelFetch(scene_depth, ivec2(gl_FragCoord.xy), gl_SampleID).r;
#else
    float scene = texelFetch(scene_depth, ivec2(gl_FragCoord.xy), 0).r;
#endif
    // 1.0 is the near plane: nothing passes the depth test there.
    gl_FragDepth = solid ? max(splat, scene) : 1.0;
#else
    if (!solid) {
        discard;
    }
    out_depth = splat;
#endif
#endif
}
