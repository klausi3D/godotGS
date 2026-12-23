#ifndef GS_CHUNK_CONSTANTS_H
#define GS_CHUNK_CONSTANTS_H

#include <cstdint>

// Splat-count constants shared by the chunk streaming route, the baked chunk records and the HLOD route.
namespace gs_chunk {

// Splats per full chunk; also the width of the local part of the instance sort identity.
static constexpr uint32_t CHUNK_SIZE = 65536;

// #1088: atlas allocation granularity. A chunk owns ceil(count / ATLAS_PAGE_SPLATS)
// contiguous pages instead of a fixed CHUNK_SIZE slot. 1,024 was chosen by measurement on
// the corridor layout (mean 12.8k splats/chunk): fill 0.96 vs 0.85 at 4,096 and 0.20 for
// the old fixed slot, with no worse fragmentation in an eviction simulation.
static constexpr uint32_t ATLAS_PAGE_SPLATS = 1024;

static_assert(CHUNK_SIZE % ATLAS_PAGE_SPLATS == 0, "CHUNK_SIZE must be a whole number of atlas pages");

} // namespace gs_chunk

#endif // GS_CHUNK_CONSTANTS_H
