#ifndef GS_LIGHTING_COMMON_GLSL
#define GS_LIGHTING_COMMON_GLSL

// Read the packed item range for one clustered-light record.
void cluster_get_item_range(uint offset, out uint item_min, out uint item_max, out uint item_from, out uint item_to) {
    uint item_min_max = cluster_buffer.data[offset];
    item_min = item_min_max & 0xFFFFu;
    item_max = item_min_max >> 16;
    item_from = item_min >> 5;
    item_to = (item_max == 0u) ? 0u : ((item_max - 1u) >> 5) + 1u;
}

// Compute the clip mask used to reject clustered-light slices outside range.
uint cluster_get_range_clip_mask(uint i, uint z_min, uint z_max) {
    int local_min = clamp(int(z_min) - int(i) * 32, 0, 31);
    int mask_width = min(int(z_max) - int(z_min), 32 - local_min);
    return bitfieldInsert(uint(0), uint(0xFFFFFFFFu), local_min, mask_width);
}

// Return whether clustered lights are active for this frame.
bool gs_use_clustered_lights() {
    return (params.light_counts.z != 0u) && (params.cluster_config.z != 0u);
}

// Computes the canonical receiver bias for shadow sampling.
// Per the contract documented in gs_render_params.glsl:77-80 and
// gaussian_gpu_layout.h:456-459: shadow_bias_config.x is the
// scale-by-radius multiplier, .y is the minimum bias, .z is the
// optional maximum clamp (>0.0 enables it).
//
// Pass representative_radius = max(g.scale.x, g.scale.y, g.scale.z)
// from the per-splat path. Pass 0.0 from paths without a radius
// source — the result collapses to the .y minimum, clamped by .z.
float gs_compute_receiver_bias(float representative_radius) {
    float bias = max(params.shadow_bias_config.y, params.shadow_bias_config.x * representative_radius);
    if (params.shadow_bias_config.z > 0.0) {
        bias = min(bias, params.shadow_bias_config.z);
    }
    return bias;
}

// From this light energy on, a full shadow removes all of a splat's captured colour (#1860). It is the weakest sun that the
// project's shadow tests are set up with, so they, the quick-start scene (1) and the starter template (2) look as before.
const float GS_CAPTURED_LIGHT_REFERENCE_ENERGY = 0.5;

// The largest share of a splat's captured colour that the shadow of this light may remove, 0 to 1 (#1860).
// p_light_color is the light's linear colour times its energy, as Godot hands it to the shaders: with exposure, distance
// fade and, without physical light units, a factor of PI. Divided by PI it is the brightness of a white surface that faces
// the light, before distance attenuation. The strongest channel counts, so a tint with one channel at 1 changes nothing.
// The captured light of a scan has an unknown share from each light, so this is a model and not a measurement: see "Shadows
// on the captured colour" in docs/architecture/lighting-system.md. A negative light brings no light and gets no share.
float gs_captured_light_share(vec3 p_light_color) {
    float strongest = max(p_light_color.r, max(p_light_color.g, p_light_color.b));
    return clamp(strongest / (GS_CAPTURED_LIGHT_REFERENCE_ENERGY * M_PI), 0.0, 1.0);
}

void gs_get_cluster_params(vec2 pixel_pos, vec3 view_pos, out uint cluster_offset, out uint cluster_z,
        out uint cluster_type_size, out uint max_cluster_element_count_div_32) {
    uint cluster_shift = params.cluster_config.x;
    uint cluster_width = params.cluster_config.y;
    cluster_type_size = params.cluster_config.z;
    max_cluster_element_count_div_32 = params.cluster_config.w;

    vec2 viewport_size = max(params.viewport_size, vec2(1.0));
    vec2 clamped_pos = clamp(pixel_pos, vec2(0.0), viewport_size - vec2(1.0));
    // #1078: the engine built the cluster grid for the scene render size. A
    // raster running at another size (painterly internal_scale / low_end_mode)
    // maps its pixel into that grid; lighting_mode.yz carries the scale (1.0
    // when the sizes match, which keeps this an identity for the baseline).
    vec2 cluster_px_scale = uintBitsToFloat(params.lighting_mode.yz);
    if (!(cluster_px_scale.x > 0.0) || !(cluster_px_scale.y > 0.0)) {
        cluster_px_scale = vec2(1.0);
    }
    vec2 grid_size = max(viewport_size * cluster_px_scale, vec2(1.0));
    vec2 grid_pos = clamp(clamped_pos * cluster_px_scale, vec2(0.0), grid_size - vec2(1.0));
    uvec2 cluster_pos = uvec2(grid_pos) >> cluster_shift;
    cluster_offset = (cluster_width * cluster_pos.y + cluster_pos.x) * (max_cluster_element_count_div_32 + 32u);
    cluster_z = uint(clamp((-view_pos.z / scene_data_block.data.z_far) * 32.0, 0.0, 31.0));
}

// shadow_occlusion is the plain shadow, sh_occlusion the part of the captured colour that the shadows remove.
void gs_accumulate_directional_lights(vec3 view_pos, vec3 normal, float receiver_bias, bool shadow_sampling_enabled,
        uint light_mask, hvec3 h_normal_base, hvec3 h_view, hvec3 h_albedo, half roughness, half metallic, hvec3 f0,
        half alpha, vec2 uv, hvec3 energy_compensation, inout hvec3 diffuse_light, inout hvec3 specular_light,
        inout float shadow_occlusion, inout float sh_occlusion) {
    uint dir_count = min(scene_data_block.data.directional_light_count, uint(MAX_DIRECTIONAL_LIGHT_DATA_STRUCTS));
    for (uint i = 0u; i < dir_count; ++i) {
        DirectionalLightData light = directional_lights.data[i];
        if ((light.mask & light_mask) == 0u) {
            continue;
        }
        vec3 light_dir_f = normalize(light.direction);
        vec3 shadow_normal = normal;
        if (dot(shadow_normal, light_dir_f) < 0.0) {
            shadow_normal = -shadow_normal;
        }
        float shadow = shadow_sampling_enabled
                ? gs_directional_shadow(i, view_pos, shadow_normal, scene_data_block.data.taa_frame_count, receiver_bias)
                : 1.0;
        shadow_occlusion = max(shadow_occlusion, 1.0 - shadow);
        sh_occlusion = max(sh_occlusion, (1.0 - shadow) * gs_captured_light_share(light.color * light.energy));
        hvec3 light_dir = normalize(hvec3(light_dir_f));
        hvec3 light_color = hvec3(light.color) * half(light.energy);
        hvec3 h_normal = h_normal_base;
        if (dot(h_normal, light_dir) < half(0.0)) {
            h_normal = -h_normal;
        }
        light_compute(h_normal, light_dir, h_view, half(0.0), light_color, true, half(shadow), f0, roughness,
                metallic, half(light.specular), h_albedo, alpha, uv, energy_compensation,
                diffuse_light, specular_light);
    }
}

// A grid can vary one shadow. Pick the strongest arriving shadow-casting lamp
// after layer and cluster rejection, independently of visibility at the centre.
struct GsOmniReceiver {
    uint index;
    float score;
    float visibility;
    float attenuation;
    float other_occlusion;
};

// Start a receiver with no selected omni and no background occlusion.
GsOmniReceiver gs_empty_receiver() {
    GsOmniReceiver receiver;
    receiver.index = 0u;
    receiver.score = 0.0;
    receiver.visibility = 1.0;
    receiver.attenuation = 0.0;
    receiver.other_occlusion = 0.0;
    return receiver;
}

// Use the same attenuation cutoff as the omni shadow atlas sampler.
bool gs_omni_reaches(float attenuation) {
    return attenuation > float(HALF_FLT_MIN);
}

// Rank shadow-casting omnis by incident light before centre visibility.
float gs_omni_score(vec3 color, float attenuation, float opacity) {
    if (!gs_omni_reaches(attenuation) || opacity <= 0.001) { return 0.0; }
    vec3 magnitude = abs(color);
    return max(magnitude.r, max(magnitude.g, magnitude.b)) * attenuation * opacity;
}

// Keep the strongest omni for grid sampling and retain the other shadows at the centre.
void gs_consider_omni(inout GsOmniReceiver receiver, uint index, float visibility, float attenuation,
        float removed, float previous_occlusion) {
    float score = gs_omni_score(omni_lights.data[index].color, attenuation, omni_lights.data[index].shadow_opacity);
    if (score > receiver.score) {
        // Every preceding lamp, including the previous winner, now belongs to the background.
        receiver.index = index;
        receiver.score = score;
        receiver.visibility = visibility;
        receiver.attenuation = attenuation;
        receiver.other_occlusion = previous_occlusion;
    } else {
        receiver.other_occlusion = max(receiver.other_occlusion, removed);
    }
}

GsOmniReceiver gs_accumulate_clustered_omni_spot_sh_occlusion(uint cluster_offset, uint cluster_z, uint cluster_type_size,
        uint max_cluster_element_count_div_32, vec3 view_pos, vec3 normal, bool shadow_sampling_enabled,
        uint light_mask, bool select_omni, inout float sh_occlusion) {
    GsOmniReceiver receiver = gs_empty_receiver();
    if (!select_omni && sh_occlusion >= 1.0) {
        return receiver;
    }
    uint item_min, item_max, item_from, item_to;
    cluster_get_item_range(cluster_offset + max_cluster_element_count_div_32 + cluster_z,
            item_min, item_max, item_from, item_to);
    for (uint i = item_from; i < item_to; ++i) {
        if (!select_omni && sh_occlusion >= 1.0) {
            break;
        }
        uint mask = cluster_buffer.data[cluster_offset + i];
        mask &= cluster_get_range_clip_mask(i, item_min, item_max);
        while (mask != 0u) {
            uint bit = uint(findMSB(mask));
            mask &= ~(1u << bit);
            uint omni_index = 32u * i + bit;
            if (omni_index >= params.light_counts.x) continue;
            if ((omni_lights.data[omni_index].mask & light_mask) == 0u) continue;
            float omni_atten = 0.0;
            vec3 light_rel_vec = omni_lights.data[omni_index].position - view_pos;
            vec3 light_rel_vec_norm = light_rel_vec / max(length(light_rel_vec), 1e-6);
            vec3 shadow_normal = normal;
            if (dot(shadow_normal, light_rel_vec_norm) < 0.0) {
                shadow_normal = -shadow_normal;
            }
            float omni_shadow = shadow_sampling_enabled
                    ? gs_omni_shadow_factor(omni_index, view_pos, shadow_normal, scene_data_block.data.taa_frame_count, omni_atten)
                    : 1.0;
            float removed = (1.0 - omni_shadow) * clamp(omni_atten, 0.0, 1.0) *
                    gs_captured_light_share(omni_lights.data[omni_index].color);
            if (select_omni) {
                gs_consider_omni(receiver, omni_index, omni_shadow, omni_atten, removed, sh_occlusion);
            }
            sh_occlusion = max(sh_occlusion, removed);
            if (!select_omni && sh_occlusion >= 1.0) {
                break;
            }
        }
    }

    uint cluster_spot_offset = cluster_offset + cluster_type_size;
    cluster_get_item_range(cluster_spot_offset + max_cluster_element_count_div_32 + cluster_z,
            item_min, item_max, item_from, item_to);
    for (uint i = item_from; i < item_to; ++i) {
        if (!select_omni && sh_occlusion >= 1.0) {
            break;
        }
        uint mask = cluster_buffer.data[cluster_spot_offset + i];
        mask &= cluster_get_range_clip_mask(i, item_min, item_max);
        while (mask != 0u) {
            uint bit = uint(findMSB(mask));
            mask &= ~(1u << bit);
            uint spot_index = 32u * i + bit;
            if (spot_index >= params.light_counts.y) continue;
            if ((spot_lights.data[spot_index].mask & light_mask) == 0u) continue;
            float spot_atten = 0.0;
            vec3 light_rel_vec = spot_lights.data[spot_index].position - view_pos;
            vec3 light_rel_vec_norm = light_rel_vec / max(length(light_rel_vec), 1e-6);
            vec3 shadow_normal = normal;
            if (dot(shadow_normal, light_rel_vec_norm) < 0.0) {
                shadow_normal = -shadow_normal;
            }
            float spot_shadow = shadow_sampling_enabled
                    ? gs_spot_shadow_factor(spot_index, view_pos, shadow_normal, scene_data_block.data.taa_frame_count, spot_atten)
                    : 1.0;
            float removed = (1.0 - spot_shadow) * clamp(spot_atten, 0.0, 1.0) *
                    gs_captured_light_share(spot_lights.data[spot_index].color);
            receiver.other_occlusion = max(receiver.other_occlusion, removed);
            sh_occlusion = max(sh_occlusion, removed);
            if (!select_omni && sh_occlusion >= 1.0) {
                break;
            }
        }
    }
    return receiver;
}

GsOmniReceiver gs_accumulate_unclustered_omni_spot_sh_occlusion(vec3 view_pos, vec3 normal, bool shadow_sampling_enabled,
        uint light_mask, bool select_omni, inout float sh_occlusion) {
    GsOmniReceiver receiver = gs_empty_receiver();
    if (!select_omni && sh_occlusion >= 1.0) {
        return receiver;
    }
    uint omni_count = min(params.light_counts.x, uint(GS_MAX_OMNI_LIGHTS));
    for (uint i = 0u; i < omni_count; ++i) {
        if (!select_omni && sh_occlusion >= 1.0) {
            break;
        }
        if ((omni_lights.data[i].mask & light_mask) == 0u) continue;
        float omni_atten = 0.0;
        vec3 light_rel_vec = omni_lights.data[i].position - view_pos;
        vec3 light_rel_vec_norm = light_rel_vec / max(length(light_rel_vec), 1e-6);
        vec3 shadow_normal = normal;
        if (dot(shadow_normal, light_rel_vec_norm) < 0.0) {
            shadow_normal = -shadow_normal;
        }
        float omni_shadow = shadow_sampling_enabled
                ? gs_omni_shadow_factor(i, view_pos, shadow_normal, scene_data_block.data.taa_frame_count, omni_atten)
                : 1.0;
        float removed = (1.0 - omni_shadow) * clamp(omni_atten, 0.0, 1.0) *
                gs_captured_light_share(omni_lights.data[i].color);
        if (select_omni) {
            gs_consider_omni(receiver, i, omni_shadow, omni_atten, removed, sh_occlusion);
        }
        sh_occlusion = max(sh_occlusion, removed);
    }

    uint spot_count = min(params.light_counts.y, uint(GS_MAX_SPOT_LIGHTS));
    for (uint i = 0u; i < spot_count; ++i) {
        if (!select_omni && sh_occlusion >= 1.0) {
            break;
        }
        if ((spot_lights.data[i].mask & light_mask) == 0u) continue;
        float spot_atten = 0.0;
        vec3 light_rel_vec = spot_lights.data[i].position - view_pos;
        vec3 light_rel_vec_norm = light_rel_vec / max(length(light_rel_vec), 1e-6);
        vec3 shadow_normal = normal;
        if (dot(shadow_normal, light_rel_vec_norm) < 0.0) {
            shadow_normal = -shadow_normal;
        }
        float spot_shadow = shadow_sampling_enabled
                ? gs_spot_shadow_factor(i, view_pos, shadow_normal, scene_data_block.data.taa_frame_count, spot_atten)
                : 1.0;
        float removed = (1.0 - spot_shadow) * clamp(spot_atten, 0.0, 1.0) *
                gs_captured_light_share(spot_lights.data[i].color);
        receiver.other_occlusion = max(receiver.other_occlusion, removed);
        sh_occlusion = max(sh_occlusion, removed);
    }
    return receiver;
}

void gs_accumulate_clustered_omni_spot_direct(uint cluster_offset, uint cluster_z, uint cluster_type_size,
        uint max_cluster_element_count_div_32, vec3 view_pos, hvec3 h_normal_base, hvec3 h_view,
        hvec3 h_albedo, half roughness, half metallic, hvec3 f0, half alpha, vec2 uv, hvec3 energy_compensation,
        uint light_mask, inout hvec3 diffuse_light, inout hvec3 specular_light) {
    uint item_min, item_max, item_from, item_to;
    cluster_get_item_range(cluster_offset + max_cluster_element_count_div_32 + cluster_z,
            item_min, item_max, item_from, item_to);
    for (uint i = item_from; i < item_to; ++i) {
        uint mask = cluster_buffer.data[cluster_offset + i];
        mask &= cluster_get_range_clip_mask(i, item_min, item_max);
        while (mask != 0u) {
            uint bit = uint(findMSB(mask));
            mask &= ~(1u << bit);
            uint omni_index = 32u * i + bit;
            if (omni_index >= params.light_counts.x) continue;
            if ((omni_lights.data[omni_index].mask & light_mask) == 0u) continue;
            vec3 light_rel_vec = omni_lights.data[omni_index].position - view_pos;
            vec3 light_rel_vec_norm = light_rel_vec / max(length(light_rel_vec), 1e-6);
            hvec3 h_normal = h_normal_base;
            if (dot(h_normal, hvec3(light_rel_vec_norm)) < half(0.0)) {
                h_normal = -h_normal;
            }
            light_process_omni(omni_index, view_pos, h_view, h_normal, vec3(0.0), vec3(0.0), f0, roughness, metallic,
                    scene_data_block.data.taa_frame_count, h_albedo, alpha, uv, energy_compensation,
                    diffuse_light, specular_light);
        }
    }

    uint cluster_spot_offset = cluster_offset + cluster_type_size;
    cluster_get_item_range(cluster_spot_offset + max_cluster_element_count_div_32 + cluster_z,
            item_min, item_max, item_from, item_to);
    for (uint i = item_from; i < item_to; ++i) {
        uint mask = cluster_buffer.data[cluster_spot_offset + i];
        mask &= cluster_get_range_clip_mask(i, item_min, item_max);
        while (mask != 0u) {
            uint bit = uint(findMSB(mask));
            mask &= ~(1u << bit);
            uint spot_index = 32u * i + bit;
            if (spot_index >= params.light_counts.y) continue;
            if ((spot_lights.data[spot_index].mask & light_mask) == 0u) continue;
            vec3 light_rel_vec = spot_lights.data[spot_index].position - view_pos;
            vec3 light_rel_vec_norm = light_rel_vec / max(length(light_rel_vec), 1e-6);
            hvec3 h_normal = h_normal_base;
            if (dot(h_normal, hvec3(light_rel_vec_norm)) < half(0.0)) {
                h_normal = -h_normal;
            }
            light_process_spot(spot_index, view_pos, h_view, h_normal, vec3(0.0), vec3(0.0), f0, roughness, metallic,
                    scene_data_block.data.taa_frame_count, h_albedo, alpha, uv, energy_compensation,
                    diffuse_light, specular_light);
        }
    }
}

void gs_accumulate_unclustered_omni_spot_direct(vec3 view_pos, hvec3 h_normal_base, hvec3 h_view,
        hvec3 h_albedo, half roughness, half metallic, hvec3 f0, half alpha, vec2 uv, hvec3 energy_compensation,
        uint light_mask, inout hvec3 diffuse_light, inout hvec3 specular_light) {
    uint omni_count = min(params.light_counts.x, uint(GS_MAX_OMNI_LIGHTS));
    for (uint i = 0u; i < omni_count; ++i) {
        if ((omni_lights.data[i].mask & light_mask) == 0u) continue;
        vec3 light_rel_vec = omni_lights.data[i].position - view_pos;
        vec3 light_rel_vec_norm = light_rel_vec / max(length(light_rel_vec), 1e-6);
        hvec3 h_normal = h_normal_base;
        if (dot(h_normal, hvec3(light_rel_vec_norm)) < half(0.0)) {
            h_normal = -h_normal;
        }
        light_process_omni(i, view_pos, h_view, h_normal, vec3(0.0), vec3(0.0), f0, roughness, metallic,
                scene_data_block.data.taa_frame_count, h_albedo, alpha, uv, energy_compensation,
                diffuse_light, specular_light);
    }

    uint spot_count = min(params.light_counts.y, uint(GS_MAX_SPOT_LIGHTS));
    for (uint i = 0u; i < spot_count; ++i) {
        if ((spot_lights.data[i].mask & light_mask) == 0u) continue;
        vec3 light_rel_vec = spot_lights.data[i].position - view_pos;
        vec3 light_rel_vec_norm = light_rel_vec / max(length(light_rel_vec), 1e-6);
        hvec3 h_normal = h_normal_base;
        if (dot(h_normal, hvec3(light_rel_vec_norm)) < half(0.0)) {
            h_normal = -h_normal;
        }
        light_process_spot(i, view_pos, h_view, h_normal, vec3(0.0), vec3(0.0), f0, roughness, metallic,
                scene_data_block.data.taa_frame_count, h_albedo, alpha, uv, energy_compensation,
                diffuse_light, specular_light);
    }
}

#endif // GS_LIGHTING_COMMON_GLSL
