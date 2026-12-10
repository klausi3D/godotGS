// gs_shadow_caster_args.glsl -- per-record indirect draw commands for the HLOD splat shadow caster.
//
// The caster (gs_shadow_caster.glsl) maps splat slot = record * stride + local to one quad. Drawn directly it issues
// draw_count * stride instanced quads and rejects every slot past its record's payload in the vertex shader. This pass
// writes one VkDrawIndirectCommand per record instead, so only the slots the vertex shader can keep are issued:
//   vertexCount   = 6 * n, n = min(chunk.splat_count, stride) (0 for a record or chunk the caster rejects anyway)
//   instanceCount = n > 0 ? 1 : 0
//   firstVertex   = 6 * record * stride (the caster reads slot = gl_VertexIndex / 6 in this mode)
//   firstInstance = 0
// Every slot this skips is one the caster rejects (record >= draw records or entries.length(), chunk_id out of range,
// local_index >= chunk.splat_count); every slot it issues still runs all of the caster's other tests. With the depth
// test keeping the maximum (reverse-Z) independent of draw order, the shadow depth is identical to the direct draw.
// Host side: GsSplatShadowCaster::indirect_fits (renderer/gs_shadow_caster.h) guarantees 6 * draw_count * stride < 2^32 and
// at most kMaxIndirectRecords records; the caster reads gl_VertexIndex as uint, so firstVertex past 2^31 is fine.

#[compute]

#version 450

#include "includes/gs_instance_layout.glsl"

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 0, std430) readonly buffer ChunkMetaBuffer {
    ChunkMetaGPU chunk_meta[];
} chunk_meta_buffer;

layout(set = 0, binding = 1, std430) readonly buffer HlodDrawListBuffer {
    DrawnNodeGPU entries[];
} hlod_draw_list_buffer;

// uint[4] per record: VkDrawIndirectCommand.
layout(set = 0, binding = 2, std430) writeonly buffer DrawArgsBuffer {
    uint args[];
} draw_args_buffer;

layout(push_constant, std430) uniform Params {
    uint draw_count; // Records in the bound list (the caster's counts.x).
    uint stride; // Slot stride (the caster's counts.y, max_chunk_splats).
    uint pad0;
    uint pad1;
} params;

void main() {
    uint record = gl_GlobalInvocationID.x;
    if (record >= params.draw_count || record >= uint(draw_args_buffer.args.length()) / 4u) {
        return;
    }
    uint n = 0u;
    if (record < uint(hlod_draw_list_buffer.entries.length())) {
        uint chunk_id = hlod_draw_list_buffer.entries[record].chunk_id;
        if (chunk_id < uint(chunk_meta_buffer.chunk_meta.length())) {
            n = min(chunk_meta_buffer.chunk_meta[chunk_id].splat_count, params.stride);
        }
    }
    uint base = record * 4u;
    draw_args_buffer.args[base + 0u] = 6u * n;
    draw_args_buffer.args[base + 1u] = n > 0u ? 1u : 0u;
    draw_args_buffer.args[base + 2u] = 6u * record * params.stride;
    draw_args_buffer.args[base + 3u] = 0u;
}
