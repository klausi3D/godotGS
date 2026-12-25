#[vertex]

#version 450

layout(location = 0) out vec2 uv_interp;

// Vertex entry point for the full-screen quad that writes the splat depth.
void main() {
    vec2 base_arr[4] = vec2[](vec2(0.0, 0.0), vec2(0.0, 1.0), vec2(1.0, 1.0), vec2(1.0, 0.0));
    uv_interp = base_arr[gl_VertexIndex];
    gl_Position = vec4(uv_interp * 2.0 - 1.0, 0.0, 1.0);
}

#[fragment]

#version 450

layout(location = 0) in vec2 uv_interp;

layout(set = 0, binding = 0) uniform sampler2D splat_color; // a = coverage.
layout(set = 0, binding = 1) uniform sampler2D splat_normal_depth; // a = coverage-weighted mean of the normalized linear depth.

// Mirrors GsSplatSceneDepthPush (renderer/splat_scene_depth_pass.h). The depth fields have the meaning they have in
// viewport_blit.glsl; this pass inverts gs_linearize_scene_depth().
layout(push_constant, std430) uniform SplatSceneDepthParams {
    float z_near;
    float z_far;
    float depth_linearize_mul;
    float depth_linearize_add;
    int depth_is_orthogonal;
    float min_coverage;
    float pad0;
    float pad1;
} params;

// Fragment entry point: the depth of the splats as a raw scene depth, where they cover enough of the pixel to hide what is behind them.
void main() {
    // A depth must not be filtered, and the splat images can be smaller than the scene.
    ivec2 size = textureSize(splat_color, 0);
    ivec2 texel = clamp(ivec2(uv_interp * vec2(size)), ivec2(0), size - 1);
    if (texelFetch(splat_color, texel, 0).a < params.min_coverage) {
        discard;
    }
    float view_z = mix(params.z_near, params.z_far, clamp(texelFetch(splat_normal_depth, texel, 0).a, 0.0, 1.0));
    float raw_depth = 0.0;
    if (params.depth_is_orthogonal != 0) {
        raw_depth = (params.z_far - view_z) / max(params.z_far - params.z_near, 1e-6);
    } else {
        raw_depth = params.depth_linearize_add - params.depth_linearize_mul / max(view_z, 1e-6);
    }
    gl_FragDepth = clamp(raw_depth, 0.0, 1.0);
}
