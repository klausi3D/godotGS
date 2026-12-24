#include "streaming_quantization.h"

#include "core/math/math_funcs.h"

// ==============================================================================
// ChunkQuantizationInfo Implementation (Unity Technique)
// ==============================================================================

void ChunkQuantizationInfo::compute_from_gaussians(const LocalVector<Gaussian> &gaussians,
                                                     uint32_t start_idx, uint32_t count,
                                                     uint32_t pos_bits, uint32_t sc_bits,
                                                     bool quantize_scale) {
    if (count == 0 || start_idx + count > gaussians.size()) {
        clear();
        return;
    }

    position_bits = pos_bits;
    scale_bits = sc_bits;
    scales_quantized = quantize_scale;

    // Initialize bounds with first element
    const Gaussian &first = gaussians[start_idx];
    position_min = first.position;
    position_max = first.position;
    scale_min = first.scale;
    scale_max = first.scale;

    // Compute min/max bounds for all Gaussians in the chunk
    for (uint32_t i = 1; i < count; i++) {
        const Gaussian &g = gaussians[start_idx + i];

        position_min.x = MIN(position_min.x, g.position.x);
        position_min.y = MIN(position_min.y, g.position.y);
        position_min.z = MIN(position_min.z, g.position.z);

        position_max.x = MAX(position_max.x, g.position.x);
        position_max.y = MAX(position_max.y, g.position.y);
        position_max.z = MAX(position_max.z, g.position.z);

        if (quantize_scale) {
            scale_min.x = MIN(scale_min.x, g.scale.x);
            scale_min.y = MIN(scale_min.y, g.scale.y);
            scale_min.z = MIN(scale_min.z, g.scale.z);

            scale_max.x = MAX(scale_max.x, g.scale.x);
            scale_max.y = MAX(scale_max.y, g.scale.y);
            scale_max.z = MAX(scale_max.z, g.scale.z);
        }
    }

    // Compute ranges (add small epsilon to avoid division by zero)
    const float epsilon = 1e-6f;
    position_range = position_max - position_min;
    position_range.x = MAX(position_range.x, epsilon);
    position_range.y = MAX(position_range.y, epsilon);
    position_range.z = MAX(position_range.z, epsilon);

    if (quantize_scale) {
        scale_range = scale_max - scale_min;
        scale_range.x = MAX(scale_range.x, epsilon);
        scale_range.y = MAX(scale_range.y, epsilon);
        scale_range.z = MAX(scale_range.z, epsilon);
    } else {
        scale_range = Vector3();
    }
}

void ChunkQuantizationInfo::quantize_position(const Vector3 &pos, uint32_t &out_x, uint32_t &out_y, uint32_t &out_z) const {
    uint32_t max_val = (1u << position_bits) - 1;

    // Normalize to [0, 1] then scale to [0, max_val]
    float nx = (pos.x - position_min.x) / position_range.x;
    float ny = (pos.y - position_min.y) / position_range.y;
    float nz = (pos.z - position_min.z) / position_range.z;

    // Clamp and quantize
    out_x = uint32_t(CLAMP(nx * float(max_val) + 0.5f, 0.0f, float(max_val)));
    out_y = uint32_t(CLAMP(ny * float(max_val) + 0.5f, 0.0f, float(max_val)));
    out_z = uint32_t(CLAMP(nz * float(max_val) + 0.5f, 0.0f, float(max_val)));
}

void ChunkQuantizationInfo::quantize_scale(const Vector3 &scale, uint32_t &out_x, uint32_t &out_y, uint32_t &out_z) const {
    if (!scales_quantized) {
        out_x = out_y = out_z = 0;
        return;
    }

    uint32_t max_val = (1u << scale_bits) - 1;

    // Normalize to [0, 1] then scale to [0, max_val]
    float nx = (scale.x - scale_min.x) / scale_range.x;
    float ny = (scale.y - scale_min.y) / scale_range.y;
    float nz = (scale.z - scale_min.z) / scale_range.z;

    // Clamp and quantize
    out_x = uint32_t(CLAMP(nx * float(max_val) + 0.5f, 0.0f, float(max_val)));
    out_y = uint32_t(CLAMP(ny * float(max_val) + 0.5f, 0.0f, float(max_val)));
    out_z = uint32_t(CLAMP(nz * float(max_val) + 0.5f, 0.0f, float(max_val)));
}

Vector3 ChunkQuantizationInfo::dequantize_position(uint32_t x, uint32_t y, uint32_t z) const {
    uint32_t max_val = (1u << position_bits) - 1;
    float inv_max = 1.0f / float(max_val);

    return Vector3(
        position_min.x + float(x) * inv_max * position_range.x,
        position_min.y + float(y) * inv_max * position_range.y,
        position_min.z + float(z) * inv_max * position_range.z
    );
}

Vector3 ChunkQuantizationInfo::dequantize_scale(uint32_t x, uint32_t y, uint32_t z) const {
    if (!scales_quantized) {
        return Vector3();
    }

    uint32_t max_val = (1u << scale_bits) - 1;
    float inv_max = 1.0f / float(max_val);

    return Vector3(
        scale_min.x + float(x) * inv_max * scale_range.x,
        scale_min.y + float(y) * inv_max * scale_range.y,
        scale_min.z + float(z) * inv_max * scale_range.z
    );
}

void ChunkQuantizationInfo::clear() {
    position_min = Vector3();
    position_max = Vector3();
    scale_min = Vector3();
    scale_max = Vector3();
    position_range = Vector3();
    scale_range = Vector3();
    position_bits = 16;
    scale_bits = 12;
    scales_quantized = false;
}

float ChunkQuantizationInfo::get_max_position_error() const {
    // Maximum quantization error is half the step size
    uint32_t max_val = (1u << position_bits) - 1;
    float inv_max = 1.0f / float(max_val);
    float max_err = 0.0f;
    max_err = MAX(max_err, position_range.x * inv_max * 0.5f);
    max_err = MAX(max_err, position_range.y * inv_max * 0.5f);
    max_err = MAX(max_err, position_range.z * inv_max * 0.5f);
    return max_err;
}

float ChunkQuantizationInfo::get_max_scale_error() const {
    if (!scales_quantized) {
        return 0.0f;
    }

    uint32_t max_val = (1u << scale_bits) - 1;
    float inv_max = 1.0f / float(max_val);
    float max_err = 0.0f;
    max_err = MAX(max_err, scale_range.x * inv_max * 0.5f);
    max_err = MAX(max_err, scale_range.y * inv_max * 0.5f);
    max_err = MAX(max_err, scale_range.z * inv_max * 0.5f);
    return max_err;
}
