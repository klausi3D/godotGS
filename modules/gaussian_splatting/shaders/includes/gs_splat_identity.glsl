#ifndef GS_SPLAT_IDENTITY_GLSL
#define GS_SPLAT_IDENTITY_GLSL

// The forcing define alone cannot activate a production shader.
#ifdef GS_TESTS_ENABLED
#ifdef GS_TEST_ADDRESS_IDENTITY
#define GS_ADDRESS_IDENTITY_ACTIVE
#endif
#endif
#ifndef GS_HLOD_RELATIVE_PAYLOAD
#define GS_ADDRESS_HISTORY
#endif
#ifdef GS_ADDRESS_IDENTITY_ACTIVE
#define GS_ADDRESS_HISTORY
#endif

uint gs_identity_hash_u32(uint v) {
    v ^= v >> 16u;
    v *= 0x7feb352du;
    v ^= v >> 15u;
    v *= 0x846ca68bu;
    return v ^ (v >> 16u);
}

// History tag only: node is the baked node / asset-local chunk; placement is the full ObjectID.
uint gs_splat_identity_hash(uint node, uint local, uvec2 placement) {
    uint h = gs_identity_hash_u32(node ^ 0x9e3779b9u);
    h = gs_identity_hash_u32(h ^ local);
    h = gs_identity_hash_u32(h ^ placement.x);
    return gs_identity_hash_u32(h ^ placement.y);
}

// Worlds fold the baked node ID modulo 2^(31-L), preserving the zero world
// prefix and every local bit. Below that node-count limit this is bit-identical.
// The full node ID still tags history. Instances retain the host's 1+R+C+L
// admission check and never fold their asset-local chunk ID.
uint gs_splat_composite_key(uint node, uint local, uint prefix, uint local_bits,
        uint atlas_index, bool canonical_single) {
#ifndef GS_HLOD_RELATIVE_PAYLOAD
    // #792: preserve the canonical singleton's exact global-index ordering.
    if (canonical_single) { return atlas_index; }
#endif
    if (prefix == 0u) { node &= 0x7fffffffu >> local_bits; }
    return prefix | (node << local_bits) | local;
}

uint gs_identity_tie_break(uint stable_key, uint atlas_index) {
#ifdef GS_ADDRESS_IDENTITY_ACTIVE
    return atlas_index;
#else
    return stable_key;
#endif
}

// The tie_bits (<= 16) the overlap sort key carries for a splat. Pass 4 orders equal keys by the full tie_break.
// World keys (bit 31 clear) keep their low bits (the caller masks): local index, then node.
// Instances: tie_break is rank above asset_bits bits of asset-local splat index. Two rules:
// - Within one instance the tie never falls while the index rises (#792: at equal depth the lower index is in front).
//   The index fills at most the lower half of the tie; an asset beyond 2^15 splats drops low bits, and pass 4
//   orders the neighbours that then share a key.
// - Instances of one asset must not pile up on one key: at one depth (a field seen straight from above) the run
//   would grow with their number past the total-order cap. Each instance is shifted by a hash of its placement
//   (the node's ObjectID) into the other half, so the sum cannot wrap.
// - The order of two instances must not change when another one comes or goes. The shift depends on the instance
//   alone, never on its rank: ranks are renumbered whenever an instance with a lower ObjectID leaves. Equal ties
//   fall to pass 4, which compares the full identity, and renumbering keeps the order of ranks.
// index_bits covers the asset's own splat count, so another asset in the scene changes no tie.
uint gs_identity_tile_tie(uint tie_break, uvec2 placement, uint asset_bits, uint index_bits, uint tie_bits) {
    if ((tie_break & 0x80000000u) == 0u) { return tie_break; }
    uint index = tie_break & ((1u << asset_bits) - 1u);
    uint shift = gs_identity_hash_u32(placement.x ^ gs_identity_hash_u32(placement.y ^ 0x85ebca6bu)) & 0x7fffu;
    uint tie = (index >> (max(index_bits, 15u) - 15u)) + shift;
    return tie >> (16u - tie_bits);
}

// Reverse entries are absolute forward-table slots. The selected node's slot
// interval proves ownership and recovers the local page without a forward scan.
bool gs_hlod_local_splat_index(uint atlas_index, uint reverse_slot, uint page_table_ref,
        uint atlas_base, uint splat_count, out uint local_index) {
    local_index = 0u;
    if (page_table_ref == 0u) {
        if (atlas_index < atlas_base) { return false; }
        local_index = atlas_index - atlas_base;
        return local_index < splat_count;
    }
    uint base = page_table_ref - 1u;
    if (reverse_slot == 0xffffffffu || reverse_slot < base) { return false; }
    uint local_page = reverse_slot - base;
    uint page_count = splat_count >> GS_HLOD_PAGE_SHIFT;
    if ((splat_count & GS_HLOD_PAGE_MASK) != 0u) { page_count += 1u; }
    if (local_page >= page_count) { return false; }
    local_index = (local_page << GS_HLOD_PAGE_SHIFT) | (atlas_index & GS_HLOD_PAGE_MASK);
    return local_index < splat_count;
}

#endif
