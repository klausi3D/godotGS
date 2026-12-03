#[compute]

#version 450

// #1544 (ADR instanced HLOD §9.3, A2b-1): audit of the depth (pre-)sort output.
//
// Recorded into the depth sort's own compute list after its last scatter pass (IGPUSorter post-sort
// recorder), when the sorted keys are back in the caller's keys buffer. It counts adjacent keys that are
// equal in every key word. The depth-sort key is (fp32 depth, identity tie), so such a pair is the only
// place where the depth stage's atomicAdd slots (depth_compute.glsl write_index) still decide the order:
// the stable radix leaves equal keys in slot order, and the overlap sort's total-order pass orders its
// ties by that depth-sorted position. Read-only on the keys; it never reorders anything.
//
// Host mirrors: GaussianSplatting::DepthSortOrderStatsGPU and DepthSortOrderControlGPU
// (renderer/sort_order_contract.h).

#define GS_DEPTH_ORDER_AUDIT_LOCAL_SIZE 256

layout(local_size_x = GS_DEPTH_ORDER_AUDIT_LOCAL_SIZE, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 0, std430) restrict readonly buffer AuditKeys {
    uint words[];
} audit_keys;

// IndirectDispatchLayout: the element count of the sort that just ran.
layout(set = 0, binding = 1, std430) restrict readonly buffer AuditCount {
    uint dispatch_xyz[3];
    uint element_count;
} audit_count;

layout(set = 0, binding = 2, std430) restrict buffer AuditStats {
    uint equal_key_pairs;
    uint passes;
    uint audited_keys;
    uint reserved;
} audit_stats;

layout(push_constant, std430) uniform AuditControl {
    uint key_words;
    uint capacity;
    uint reserved0;
    uint reserved1;
} control;

void main() {
    uint count = min(audit_count.element_count, control.capacity);
    if (gl_GlobalInvocationID.x == 0u) {
        atomicAdd(audit_stats.passes, 1u);
        atomicAdd(audit_stats.audited_keys, count);
    }
    // Grid stride: the host dispatch is bounded, not exact. Pair (i - 1, i) for every i in [1, count).
    uint stride = gl_NumWorkGroups.x * GS_DEPTH_ORDER_AUDIT_LOCAL_SIZE;
    uint pairs = 0u;
    for (uint i = gl_GlobalInvocationID.x + 1u; i < count; i += stride) {
        bool equal;
        if (control.key_words == 2u) {
            uint a = 2u * i;
            uint b = a - 2u;
            equal = audit_keys.words[a] == audit_keys.words[b] && audit_keys.words[a + 1u] == audit_keys.words[b + 1u];
        } else {
            equal = audit_keys.words[i] == audit_keys.words[i - 1u];
        }
        if (equal) {
            pairs++;
        }
    }
    if (pairs > 0u) {
        atomicAdd(audit_stats.equal_key_pairs, pairs);
    }
}
