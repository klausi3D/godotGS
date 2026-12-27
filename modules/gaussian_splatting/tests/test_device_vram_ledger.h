#pragma once

#include "../core/streaming_vram_regulator.h"
#include "test_macros.h"

// [VRAMBudgetRegulator] is the strict lane of run_module_tests.py: a case only under an unlisted tag lands in the advisory
// [untagged] net, where a failure cannot fail CI.

#include "../renderer/device_vram_ledger.h"
#include "../renderer/resident_atlas_budget.h"
#include "../renderer/hlod_budget_classes.h"

namespace DeviceVramLedgerTests {

static constexpr uint64_t kMiB = uint64_t(1) << 20;
static constexpr uint64_t kCap = 512 * kMiB;

// A ledger with a known limit of 1000 B: the heap is below the trust floor, so the limit is min(heap, fixed cap).
static void configure_1000(DeviceVramLedger &r_ledger) {
    r_ledger.configure(1000, 1000);
    REQUIRE(r_ledger.limit() == 1000);
}

TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][DeviceVramLedger] limits are the published 0.60 share, floor and fallback") {
    // 3080: 10 GiB of heap. 6 GiB of GS share, 2 GiB of atlas (the staging ceiling binds), 4 GiB of reserve.
    DeviceVramLedger ledger;
    const uint64_t heap = 10240 * kMiB;
    ledger.configure(heap, kCap);
    CHECK(ledger.limit() == uint64_t(double(heap) * 0.60));
    CHECK(ledger.atlas_limit(0) == uint64_t(2048) * kMiB);
    CHECK(ledger.atlas_limit(100) == 100 * kMiB);
    CHECK(ledger.snapshot().engine_driver_reserve_bytes == heap - ledger.limit());

    // Unknown and untrusted heaps keep the fixed cap and the staging ceiling.
    CHECK(DeviceVramLedger::gs_limit_for_device(0, kCap) == kCap);
    CHECK(DeviceVramLedger::gs_limit_for_device(200 * kMiB, 100 * kMiB) == 100 * kMiB);
    CHECK(DeviceVramLedger::gs_limit_for_device(200 * kMiB, kCap) == 200 * kMiB);
    CHECK(DeviceVramLedger::atlas_limit_for_device(200 * kMiB, 0) == uint64_t(2048) * kMiB);

    // The frame route's test clamp only ever lowers the limit.
    ledger.configure(heap, kCap, 1000);
    CHECK(ledger.limit() == 1000);
    ledger.configure(heap, kCap, UINT64_MAX);
    CHECK(ledger.limit() == uint64_t(double(heap) * 0.60));
}

// BV-17 (ADR adr-beyond-vram-worlds.md D-3): the atlas of a STREAMED HLOD world is a share of the ledger limit, not the 2 GiB
// staging ceiling of a one-shot upload, bounded by one atlas buffer (kMaxAtlasBufferBytes). The reserve below is the default route's: max_overlap_records 100M at the 32 B growth
// charge, and a 4M-splat sort at 12 B (half of the 24 B overlap record with 64-bit keys).
namespace DeviceVramLedgerTests {
static constexpr uint64_t kGiB = uint64_t(1) << 30;
static constexpr uint64_t kStride = 176; // sizeof(PackedGaussian)
static constexpr uint64_t kPageSplats = 1024;
static uint64_t default_reserve() {
    return ResidentAtlasBudget::hlod_streamed_frame_reserve_bytes(100000000u, 32u, 4000000u, 12u);
}
static uint64_t pages_for(uint64_t p_atlas_bytes) {
    const uint64_t huge = uint64_t(1) << 50;
    return ResidentAtlasBudget::hlod_stream_page_budget(p_atlas_bytes, kStride, kPageSplats, huge, 0, huge, huge, 0, 0, 0);
}
// N-c3-1 (PR-11a-3c3, plan section 2.3): the budget classes O, F and W, exact to one byte. The oracle is the arithmetic of the
// plan written out here (G = O + F + margin + W), not the function's own sum.
TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][HlodBudgetClasses] G from the setting, and O, F and W split it exactly") {
    using namespace gs_hlod_budget;
    // G: 0 = L, above L = L, below = the setting.
    CHECK(route_budget(0, 6000 * kMiB).bytes == 6000 * kMiB);
    CHECK(route_budget(0, 6000 * kMiB).source == BudgetSource::DEVICE_LIMIT);
    CHECK(route_budget(-5, 6000 * kMiB).bytes == 6000 * kMiB);
    CHECK(route_budget(1024, 6000 * kMiB).bytes == 1024 * kMiB);
    CHECK(route_budget(1024, 6000 * kMiB).source == BudgetSource::SETTING);
    CHECK(route_budget(7000, 6000 * kMiB).bytes == 6000 * kMiB);
    CHECK(route_budget(7000, 6000 * kMiB).source == BudgetSource::DEVICE_LIMIT);

    ClassInputs in;
    in.g = 100000;
    in.object_region_bytes = 1000;
    in.object_records = 10;
    in.scratch_bytes_per_record = 13;
    in.object_rows_bytes = 64;
    in.view_bytes = 20000;
    in.sort_bytes = 3000;
    in.fixed_scratch_bytes = 500;
    in.overlap_records = 100; // Under 25 % of G at the default sort (radix 4, 64-bit keys).
    in.shadow_caster_bytes = 70;
    in.cpu_view_bytes = 30;
    const uint64_t o = 1000 + 64 + 10 * 13;
    // Lane G (audit A1-2): R_F is what the overlap sort allocates for its records, not a constant 32 B per record.
    const uint64_t overlap = GPUSortingConstants::overlap_sort_total_bytes(100, GPUSortingConstants::DEFAULT_RADIX_BITS,
            GPUSortingConstants::DEFAULT_RADIX_WORKGROUP_SIZE, 64);
    const uint64_t f = 20000 + 3000 + 500 + overlap + 70 + 30;
    const uint64_t margin = 5000;
    Classes c = budget_classes(in);
    CHECK(c.o == o);
    CHECK(c.f == f);
    CHECK(c.margin == margin);
    CHECK(c.overlap == overlap);
    CHECK(c.overlap_records == 100);
    CHECK(c.w == in.g - o - f - margin);
    CHECK(c.objects_fit);
    CHECK(c.frame_fits);
    // W is what a world may take: a world of exactly W fits whole (no streamer possible), one byte more does not.
    WorldInputs world;
    world.stream_possible = false;
    world.whole_world_bytes = c.w;
    CHECK(admit_world(c, world).kind == WorldAdmission::WHOLE);
    world.whole_world_bytes = c.w + 1;
    CHECK(admit_world(c, world).kind == WorldAdmission::REFUSED);
    CHECK(admit_world(c, world).refusal == WorldRefusal::COARSEST_CUT_EXCEEDS_WORLD_CLASS);
    // O + F + margin == G: W = 0 and still frame_fits; one byte more and the frame class refuses.
    in.view_bytes += c.w;
    c = budget_classes(in);
    CHECK(c.w == 0);
    CHECK(c.frame_fits);
    in.view_bytes += 1;
    c = budget_classes(in);
    CHECK_FALSE(c.frame_fits);
    CHECK(admit_world(c, WorldInputs()).refusal == WorldRefusal::FRAME_EXCEEDS_BUDGET);
    // Objects alone over G - margin: the objects' class refuses first.
    in.view_bytes = 0;
    in.object_region_bytes = in.g - margin - 64 - 130 + 1;
    c = budget_classes(in);
    CHECK_FALSE(c.objects_fit);
    CHECK(admit_world(c, WorldInputs()).refusal == WorldRefusal::OBJECTS_EXCEED_BUDGET);
    // The overlap class is capped at 25 % of G: the most records whose storage fits it.
    in = ClassInputs();
    in.g = 100000;
    in.overlap_records = 1000000;
    c = budget_classes(in);
    CHECK(c.overlap <= 25000);
    CHECK(c.overlap == overlap_storage_bytes(c.overlap_records, in.overlap_sort));
    CHECK(overlap_storage_bytes(c.overlap_records + 1, in.overlap_sort) > 25000);
    CHECK(c.f == c.overlap);
    // Radix 8 doubles the histograms: about 56 B per record against 28 B at radix 4 (64-bit keys).
    in = ClassInputs();
    in.g = uint64_t(1) << 40;
    in.overlap_records = 1u << 20;
    const uint64_t radix4 = budget_classes(in).overlap;
    in.overlap_sort.radix_bits = 8;
    const uint64_t radix8 = budget_classes(in).overlap;
    CHECK(radix4 / (1u << 20) == 28u);
    CHECK(radix8 / (1u << 20) == 56u);
    CHECK(overlap_bytes_per_record(in.overlap_sort) == 57u);
    // Saturation: nothing wraps.
    in.view_bytes = UINT64_MAX;
    c = budget_classes(in);
    CHECK(c.f == UINT64_MAX);
    CHECK_FALSE(c.frame_fits);
    // The refusal keys carry the class prefix the refusal table derives.
    CHECK(String(world_refusal_reason(WorldRefusal::FRAME_EXCEEDS_BUDGET)) == "hlod_world_over_budget_class:frame_exceeds_budget");
    CHECK(world_refusal_reason(WorldRefusal::NONE) == nullptr);
}

TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][HlodBudgetClasses] whole needs a minimal streamer beside it; stream -> whole needs 10 % more") {
    using namespace gs_hlod_budget;
    ClassInputs in;
    in.g = 1000000;
    const Classes c = budget_classes(in); // W = G - 5 %
    REQUIRE(c.w == 950000);
    WorldInputs world;
    world.stream_min_world_bytes = 50000;
    world.whole_world_bytes = 900000; // whole + minimal streamer = W exactly
    CHECK(admit_world(c, world).kind == WorldAdmission::WHOLE);
    world.whole_world_bytes = 900001;
    CHECK(admit_world(c, world).kind == WorldAdmission::STREAM);
    // From STREAM the whole tree needs 10 % of G more: 800000 + 50000 + 100000 = W.
    world.whole_world_bytes = 800000;
    CHECK(admit_world(c, world, WorldAdmission::STREAM).kind == WorldAdmission::WHOLE);
    world.whole_world_bytes = 800001;
    CHECK(admit_world(c, world, WorldAdmission::STREAM).kind == WorldAdmission::STREAM);
    CHECK(admit_world(c, world, WorldAdmission::WHOLE).kind == WorldAdmission::WHOLE);
    // A paged world cannot be whole; its root run decides.
    world.whole_possible = false;
    world.stream_min_world_bytes = 950000;
    CHECK(admit_world(c, world).kind == WorldAdmission::STREAM);
    world.stream_min_world_bytes = 950001;
    CHECK(admit_world(c, world).refusal == WorldRefusal::COARSEST_CUT_EXCEEDS_WORLD_CLASS);
}

// N-c4-6 (plan section 5.2, P-M8): 120 re-admissions with G and the objects alternating at the whole/stream boundary. The
// admission is fed its own previous kind (as readmit_hlod_world_for_budget_change and the install do), and the pool reserve
// moves only when pool_bound_moves says so. Two-sided hysteresis: one switch at most, and a spawn at the boundary (O up by
// less than 5 % of G) never moves the pool. One-sided (no 10 % return slack, or a pool that follows every W) alternates.
TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][HlodBudgetClasses] whole and stream do not alternate at the boundary and a spawn there keeps the pool") {
    using namespace gs_hlod_budget;
    WorldInputs world;
    world.stream_min_world_bytes = 50000;
    world.whole_world_bytes = 880001;
    ClassInputs in;
    in.view_bytes = 20000;
    const uint64_t g_low = 1000000; // W = 1000000 - 50000 - 20000 = 930000 < whole + streamer (930001): stream.
    const uint64_t g_high = 1012000; // W = 941400: whole + streamer fits, but not with the 10 % return slack.
    WorldAdmission current = WorldAdmission::UNKNOWN;
    in.g = g_low;
    current = admit_world(budget_classes(in), world, current).kind;
    REQUIRE(current == WorldAdmission::STREAM);
    int switches = 0;
    uint64_t pool_w = budget_classes(in).w, pool_moves = 0, pool_g = in.g;
    for (int frame = 0; frame < 120; ++frame) {
        in.g = (frame / 10) % 2 == 0 ? g_high : g_low;
        // A spawn at the boundary every other frame: the objects' class grows by 1 % of G and shrinks again.
        in.object_region_bytes = frame % 2 == 0 ? in.g / 100u : 0u;
        const Classes classes = budget_classes(in);
        const WorldAdmission next = admit_world(classes, world, current).kind;
        REQUIRE(next != WorldAdmission::REFUSED);
        switches += next != current ? 1 : 0;
        current = next;
        const bool g_changed = pool_g != in.g;
        if (pool_bound_moves(pool_w, classes.w, classes.g, g_changed)) {
            ++pool_moves;
            pool_w = classes.w;
            pool_g = in.g;
        }
    }
    CHECK_MESSAGE(switches <= 1, "whole <-> stream switched ", switches, " times in 120 re-admissions");
    // The pool moves with each change of G (12 G changes in 120 frames) and never for a spawn of 1 % of G.
    CHECK_MESSAGE(pool_moves <= 12u, "the pool moved ", pool_moves, " times (12 G changes)");
    // A spawn alone, G fixed: the pool stays.
    in.g = g_high;
    in.object_region_bytes = 0;
    const uint64_t w_before = budget_classes(in).w;
    in.object_region_bytes = in.g / 100u * 4u;
    CHECK_FALSE(pool_bound_moves(w_before, budget_classes(in).w, in.g, false));
    in.object_region_bytes = in.g / 100u * 6u;
    CHECK(pool_bound_moves(w_before, budget_classes(in).w, in.g, false));
}

// The retire predicate (plan B11) and the route-owned ledger's accounting; N-c3-3 checks the predicate against the device.
TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][RouteOwnedLedger] freed bytes retire for the frame delay, and the peak holds them") {
    using R = RouteOwnedLedger;
    using F = gs_hlod_route_clock::DeviceFrame;
    CHECK_FALSE(R::retire_expired(F(10), F(10), 3));
    CHECK_FALSE(R::retire_expired(F(10), F(12), 3));
    CHECK(R::retire_expired(F(10), F(13), 3));
    CHECK_FALSE(R::retire_expired(F(10), F(9), 3)); // An index behind the stamp never expires.
    R ledger;
    ledger.observe(R::BUNDLE, 1000, 0, F(10));
    ledger.observe(R::SORT, 200, 0, F(10));
    ledger.sample(1500);
    CHECK(ledger.total() == 1200);
    CHECK(ledger.peak_bytes() == 1200);
    CHECK(ledger.peak_foreign_bytes() == 300);
    // A reallocation of equal size: the live bytes do not move, the owner's freed counter does.
    ledger.observe(R::SORT, 200, 200, F(11));
    CHECK(ledger.live_bytes() == 1200);
    CHECK(ledger.retiring_bytes() == 200);
    // A release seen only as a drop of the live bytes.
    ledger.observe(R::BUNDLE, 400, 0, F(11));
    CHECK(ledger.retiring_bytes() == 800);
    ledger.sample(0);
    CHECK(ledger.peak_bytes() == 1400);
    // The larger of the two, never both: a shrink of 600 reported as freed 1000 retires 1000.
    ledger.observe(R::BUNDLE, 0, 1000, F(11));
    CHECK(ledger.retiring_bytes() == 800 + 1000);
    // Expiry with the device's frame delay (3): index 13 is not enough for stamp 11, 14 is.
    ledger.expire(F(13), 3);
    CHECK(ledger.retiring_bytes() == 1800);
    ledger.expire(F(14), 3);
    CHECK(ledger.retiring_bytes() == 0);
    CHECK(ledger.total() == 200);
    // A counter below its last value is a reset, never a negative free.
    ledger.observe(R::SORT, 200, 0, F(15));
    CHECK(ledger.retiring_bytes() == 0);
    // More distinct stamps than entries fold the oldest into a later stamp (expires later, never earlier).
    for (uint32_t i = 0; i < R::kMaxRetireEntries + 4; ++i) { ledger.retire_bytes(1, F(100 + i)); }
    CHECK(ledger.retiring_bytes() == R::kMaxRetireEntries + 4);
    ledger.expire(F(100 + R::kMaxRetireEntries + 3), 1);
    CHECK(ledger.retiring_bytes() == 1);
    ledger.reset_peak();
    CHECK(ledger.peak_samples() == 0);
}

// #1709: the retiring bytes name the source that freed them, through merge, fold and expiry.
TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][RouteOwnedLedger] retiring bytes are split by the source that freed them") {
    using R = RouteOwnedLedger;
    using F = gs_hlod_route_clock::DeviceFrame;
    R ledger;
    ledger.observe(R::BUNDLE, 1000, 0, F(10));
    ledger.observe(R::TILE_BUFFERS, 90, 0, F(10));
    CHECK(ledger.retiring_bytes(R::TILE_BUFFERS) == 0);
    // Two reallocations of one source in one frame, the second while the first still retires, and a drop of another source.
    ledger.observe(R::TILE_BUFFERS, 95, 90, F(11));
    ledger.observe(R::TILE_BUFFERS, 100, 185, F(11));
    ledger.observe(R::BUNDLE, 700, 0, F(11));
    ledger.retire_bytes(7, F(12));
    CHECK(ledger.retiring_bytes(R::TILE_BUFFERS) == 185);
    CHECK(ledger.retiring_bytes(R::BUNDLE) == 300);
    CHECK(ledger.retiring_bytes(R::SORT) == 0);
    CHECK(ledger.retiring_bytes(R::SOURCE_COUNT) == 7); // No source names these.
    CHECK(ledger.retiring_bytes() == 185 + 300 + 7);
    // Expiry takes the frame's bytes from every source; the freed totals stay.
    ledger.expire(F(14), 3);
    CHECK(ledger.retiring_bytes(R::TILE_BUFFERS) == 0);
    CHECK(ledger.retiring_bytes(R::BUNDLE) == 0);
    CHECK(ledger.retiring_bytes() == 7);
    CHECK(ledger.freed_bytes(R::TILE_BUFFERS) == 185);
    CHECK(ledger.freed_bytes(R::BUNDLE) == 300);
    // Folding a full table keeps each source's bytes apart.
    R folded;
    folded.observe(R::SORT, 100, 0, F(1));
    for (uint32_t i = 0; i < R::kMaxRetireEntries + 4; ++i) {
        folded.observe(R::SORT, 100, (i + 1) * 3, F(100 + i));
        folded.retire_bytes(1, F(100 + i));
    }
    CHECK(folded.retiring_bytes(R::SORT) == (R::kMaxRetireEntries + 4) * 3);
    CHECK(folded.retiring_bytes(R::SOURCE_COUNT) == R::kMaxRetireEntries + 4);
}

// PR-11a-3c4 (plan section 2.4): resize quantization and debounce, brake backoff, pool hysteresis.
TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][HlodBudgetClasses] resize is quantized and debounced, brakes back off, the pool moves only past its band") {
    using namespace gs_hlod_budget;
    CHECK(quantize_view_extent(0) == 0);
    CHECK(quantize_view_extent(1) == 128);
    CHECK(quantize_view_extent(128) == 128);
    CHECK(quantize_view_extent(129) == 256);
    CHECK(quantize_view_extent(1920) == 1920);
    CHECK(quantize_view_extent(1080) == 1152);
    ViewExtentState view;
    CHECK(next_view_extent(view, 1920, 1080));
    CHECK(view.width == 1920);
    CHECK(view.height == 1152);
    // A drag inside the quantum allocates nothing.
    CHECK_FALSE(next_view_extent(view, 1900, 1100));
    // Growth is at once.
    CHECK(next_view_extent(view, 1930, 1100));
    CHECK(view.width == 2048);
    // A smaller size takes VIEW_SHRINK_STABLE_FRAMES frames in a row; one frame back at the size restarts the count.
    for (uint32_t i = 0; i + 1 < VIEW_SHRINK_STABLE_FRAMES; ++i) { CHECK_FALSE(next_view_extent(view, 1280, 720)); }
    CHECK_FALSE(next_view_extent(view, 2048, 1152));
    for (uint32_t i = 0; i + 1 < VIEW_SHRINK_STABLE_FRAMES; ++i) { CHECK_FALSE(next_view_extent(view, 1280, 720)); }
    CHECK(next_view_extent(view, 1280, 720));
    CHECK(view.width == 1280);
    CHECK(view.height == 768);
    // Backoff 1, 2, 4 ... 64.
    CHECK(brake_backoff_frames(0) == 0);
    CHECK(brake_backoff_frames(1) == 1);
    CHECK(brake_backoff_frames(2) == 2);
    CHECK(brake_backoff_frames(7) == 64);
    CHECK(brake_backoff_frames(40) == 64);
    // Pool hysteresis: 5 % of G.
    CHECK_FALSE(pool_bound_moves(1000, 1050, 1000, false));
    CHECK(pool_bound_moves(1000, 1051, 1000, false));
    CHECK(pool_bound_moves(1000, 1000, 1000, true));
    CHECK(String(budget_change_refusal_reason(WorldRefusal::FRAME_EXCEEDS_BUDGET)) == "hlod_budget_change_refused:frame_exceeds_budget");
}

} // namespace DeviceVramLedgerTests

TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][DeviceVramLedger][HLOD] a 24 GiB device streams more than the 2 GiB staging ceiling; the atlas buffer binds (BV-17)") {
    using namespace DeviceVramLedgerTests;
    using Bound = DeviceVramLedger::StreamedAtlasBound;
    const uint64_t heap = 24 * kGiB; // RTX 3090
    const uint64_t limit = DeviceVramLedger::gs_limit_for_device(heap, kCap);
    CHECK(limit == uint64_t(double(heap) * 0.60));
    // The resident and whole-tree atlas keeps the staging ceiling (one-shot upload): unchanged.
    CHECK(DeviceVramLedger::atlas_limit_for_device(heap, 0) == DeviceVramLedger::kResidentStagingCeilingBytes);
    // The streamed atlas: 14.4 GiB of ledger less 3.25 GB of frame reserve is more than five atlas buffers, so the one
    // buffer binds, and it is named as what binds (not the staging ceiling, and not the ledger).
    const uint64_t share = limit - default_reserve();
    CHECK(share > 2 * DeviceVramLedger::kMaxAtlasBufferBytes);
    const DeviceVramLedger::StreamedAtlasLimit streamed = DeviceVramLedger::streamed_atlas_limit_for_device(heap, limit, 0, default_reserve());
    CHECK(streamed.bytes > DeviceVramLedger::kResidentStagingCeilingBytes);
    CHECK(streamed.bytes == DeviceVramLedger::kMaxAtlasBufferBytes);
    CHECK(streamed.bound == Bound::BUFFER_LIMIT);
    CHECK(String(DeviceVramLedger::streamed_atlas_bound_name(streamed.bound)) == "buffer_limit");
    // In 176 B records: 23,831 pages (24.4M record slots) where the staging ceiling allowed 11,915.
    CHECK(pages_for(DeviceVramLedger::kResidentStagingCeilingBytes) == 11915);
    CHECK(pages_for(streamed.bytes) == 23831);
    CHECK(pages_for(streamed.bytes) * kPageSplats * kStride <= DeviceVramLedger::kMaxAtlasBufferBytes);
}

TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][DeviceVramLedger][HLOD] an 8 GiB device streams the ledger share left after the frame reserve (BV-17)") {
    using namespace DeviceVramLedgerTests;
    using Bound = DeviceVramLedger::StreamedAtlasBound;
    const uint64_t heap = 8 * kGiB;
    const uint64_t limit = DeviceVramLedger::gs_limit_for_device(heap, kCap);
    const uint64_t reserve = default_reserve();
    CHECK(reserve == uint64_t(100000000) * 32 + uint64_t(4000000) * 12);
    const DeviceVramLedger::StreamedAtlasLimit streamed = DeviceVramLedger::streamed_atlas_limit_for_device(heap, limit, 0, reserve);
    CHECK(streamed.bound == Bound::LEDGER_SHARE);
    // Exactly the share: the pool and the frame reserve together fill the ledger limit, never more.
    CHECK(streamed.bytes + reserve == limit);
    CHECK(streamed.bytes == uint64_t(double(heap) * 0.60) - reserve);
    // On this device the overlap storage at its cap leaves less than the staging ceiling: the share is the honest bound.
    CHECK(streamed.bytes < DeviceVramLedger::kResidentStagingCeilingBytes);
    // A smaller overlap cap (a lower quality tier) leaves the pool more, through the same accounting.
    const uint64_t low_reserve = ResidentAtlasBudget::hlod_streamed_frame_reserve_bytes(30000000u, 32u, 4000000u, 12u);
    const DeviceVramLedger::StreamedAtlasLimit low = DeviceVramLedger::streamed_atlas_limit_for_device(heap, limit, 0, low_reserve);
    CHECK(low.bound == Bound::LEDGER_SHARE);
    CHECK(low.bytes == limit - low_reserve);
    CHECK(low.bytes > DeviceVramLedger::kResidentStagingCeilingBytes);
}

TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][DeviceVramLedger][HLOD] the streamed atlas clamps at one storage buffer, exactly at the bound (BV-17)") {
    using namespace DeviceVramLedgerTests;
    using Bound = DeviceVramLedger::StreamedAtlasBound;
    const uint64_t heap = 64 * kGiB;
    const uint64_t buffer = 1000 * kMiB;
    // Share == buffer: not clamped. Share == buffer + 1: clamped to the buffer and named.
    DeviceVramLedger::StreamedAtlasLimit at = DeviceVramLedger::streamed_atlas_limit_for_device(heap, buffer + 77, 0, 77, buffer);
    CHECK(at.bytes == buffer);
    CHECK(at.bound == Bound::LEDGER_SHARE);
    at = DeviceVramLedger::streamed_atlas_limit_for_device(heap, buffer + 78, 0, 77, buffer);
    CHECK(at.bytes == buffer);
    CHECK(at.bound == Bound::BUFFER_LIMIT);
    // An override above the buffer is clamped too: never a buffer above the 32-bit size hlod_create_buffer accepts.
    const DeviceVramLedger::StreamedAtlasLimit big = DeviceVramLedger::streamed_atlas_limit_for_device(heap, 40 * kGiB, 8192, 0);
    CHECK(big.bytes == DeviceVramLedger::kMaxAtlasBufferBytes);
    CHECK(big.bound == Bound::BUFFER_LIMIT);
    // The pages of the clamped limit fit the buffer and a 32-bit record count; one more page would not fit the buffer.
    const uint64_t pages = pages_for(big.bytes);
    CHECK(pages * kPageSplats * kStride <= DeviceVramLedger::kMaxAtlasBufferBytes);
    CHECK((pages + 1) * kPageSplats * kStride > DeviceVramLedger::kMaxAtlasBufferBytes);
    CHECK(pages * kPageSplats <= UINT32_MAX);
    // The default bound is the 32-bit buffer size hlod_create_buffer accepts.
    CHECK(DeviceVramLedger::kMaxAtlasBufferBytes == uint64_t(UINT32_MAX));
}

TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][DeviceVramLedger][HLOD] the override pins the streamed atlas in both directions (BV-17)") {
    using namespace DeviceVramLedgerTests;
    using Bound = DeviceVramLedger::StreamedAtlasBound;
    const uint64_t reserve = default_reserve();
    // Down on a 24 GiB device: the forced-streaming lever (512 MiB) keeps working.
    const uint64_t big_heap = 24 * kGiB;
    DeviceVramLedger::StreamedAtlasLimit l = DeviceVramLedger::streamed_atlas_limit_for_device(big_heap,
            DeviceVramLedger::gs_limit_for_device(big_heap, kCap), 512, reserve);
    CHECK(l.bytes == 512 * kMiB);
    CHECK(l.bound == Bound::OVERRIDE);
    // Up on an 8 GiB device: above the derived share (1.78 GiB). The page budget's ledger term still bounds the pool by the
    // live device bytes.
    const uint64_t heap = 8 * kGiB;
    const uint64_t limit = DeviceVramLedger::gs_limit_for_device(heap, kCap);
    l = DeviceVramLedger::streamed_atlas_limit_for_device(heap, limit, 2000, reserve);
    CHECK(l.bytes == 2000 * kMiB);
    CHECK(l.bytes > limit - reserve);
    CHECK(l.bound == Bound::OVERRIDE);
    // Up past the atlas buffer: clamped and named.
    l = DeviceVramLedger::streamed_atlas_limit_for_device(heap, limit, 4096, reserve);
    CHECK(l.bytes == DeviceVramLedger::kMaxAtlasBufferBytes);
    CHECK(l.bound == Bound::BUFFER_LIMIT);
    // The whole-tree and resident atlas keep the MIN semantics: an override only lowers it.
    CHECK(DeviceVramLedger::atlas_limit_for_device(heap, 3072) == DeviceVramLedger::kResidentStagingCeilingBytes);
    CHECK(DeviceVramLedger::atlas_limit_for_device(heap, 512) == 512 * kMiB);
}

TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][DeviceVramLedger][HLOD] the streamed atlas fails closed: unknown heap, no ledger share, unprovable reserve (BV-17)") {
    using namespace DeviceVramLedgerTests;
    using Bound = DeviceVramLedger::StreamedAtlasBound;
    // Unknown or untrusted heap: the staging ceiling, as before.
    for (uint64_t heap : { uint64_t(0), uint64_t(200) * kMiB }) {
        const DeviceVramLedger::StreamedAtlasLimit l = DeviceVramLedger::streamed_atlas_limit_for_device(heap,
                DeviceVramLedger::gs_limit_for_device(heap, kCap), 0, default_reserve());
        CHECK(l.bytes == DeviceVramLedger::kResidentStagingCeilingBytes);
        CHECK(l.bound == Bound::UNKNOWN_HEAP);
    }
    // The reserve alone fills the ledger (at and above the limit): no share, named, and no page is admissible.
    const uint64_t heap = 4 * kGiB;
    const uint64_t limit = DeviceVramLedger::gs_limit_for_device(heap, kCap);
    for (uint64_t reserve : { limit, limit + 1, uint64_t(UINT64_MAX) }) {
        const DeviceVramLedger::StreamedAtlasLimit l = DeviceVramLedger::streamed_atlas_limit_for_device(heap, limit, 0, reserve);
        CHECK(l.bytes == 0);
        CHECK(l.bound == Bound::NO_LEDGER_SHARE);
        CHECK(String(DeviceVramLedger::streamed_atlas_bound_name(l.bound)) == "no_ledger_share");
        CHECK(pages_for(l.bytes) == 0);
    }
    // One byte of share left: LEDGER_SHARE, but below one page, so still no page.
    const DeviceVramLedger::StreamedAtlasLimit one = DeviceVramLedger::streamed_atlas_limit_for_device(heap, limit, 0, limit - 1);
    CHECK(one.bytes == 1);
    CHECK(one.bound == Bound::LEDGER_SHARE);
    CHECK(pages_for(one.bytes) == 0);
    // The reserve saturates instead of wrapping.
    CHECK(ResidentAtlasBudget::hlod_streamed_frame_reserve_bytes(UINT64_MAX / 2, 32u, 0, 0) == UINT64_MAX);
    CHECK(ResidentAtlasBudget::hlod_streamed_frame_reserve_bytes(UINT64_MAX / 32, 32u, UINT64_MAX / 12, 12u) == UINT64_MAX);
}

TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][DeviceVramLedger] the publication decision equals hlod_candidate_fits at the boundary") {
    for (uint64_t device_bytes : { uint64_t(0), uint64_t(899), uint64_t(900), uint64_t(901), uint64_t(1000), uint64_t(1001) }) {
        for (uint64_t candidate : { uint64_t(0), uint64_t(99), uint64_t(100), uint64_t(101), uint64_t(1001) }) {
            DeviceVramLedger ledger;
            configure_1000(ledger);
            ledger.observe_device_bytes(device_bytes);
            CHECK(ledger.reserve(DeviceVramLedger::POOL, candidate) ==
                    ResidentAtlasBudget::hlod_candidate_fits(candidate, device_bytes, 1000, UINT64_MAX));
        }
    }
}

TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][DeviceVramLedger] nothing is counted twice") {
    DeviceVramLedger ledger;
    configure_1000(ledger);

    // The same memory reported again replaces itself.
    ledger.report(DeviceVramLedger::SORT, 100);
    ledger.report(DeviceVramLedger::SORT, 100);
    CHECK(ledger.headroom() == 900);
    CHECK(ledger.snapshot().attributed_bytes == 100);

    // A retried reservation replaces itself.
    CHECK(ledger.reserve(DeviceVramLedger::POOL, 300));
    CHECK(ledger.reserve(DeviceVramLedger::POOL, 300));
    CHECK(ledger.headroom() == 600);
    CHECK(ledger.snapshot().pending_bytes == 300);

    // The measurement already holds the live categories: they explain it, they do not add to it.
    ledger.observe_device_bytes(250);
    CHECK(ledger.headroom() == 450); // 1000 - 250 measured - 300 pending, not 350.
    const DeviceVramLedger::Snapshot before = ledger.snapshot();
    CHECK(before.attributed_bytes == 100);
    CHECK(before.unattributed_bytes == 150);

    // The reserved allocation lands: it moves from pending into the next measurement, it is not held in both.
    ledger.release(DeviceVramLedger::POOL);
    ledger.observe_device_bytes(550);
    ledger.report(DeviceVramLedger::POOL, 300);
    CHECK(ledger.headroom() == 450);
    CHECK(ledger.snapshot().unattributed_bytes == 150);
}

TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][DeviceVramLedger] a release gives the bytes back on every path") {
    DeviceVramLedger ledger;
    configure_1000(ledger);
    ledger.observe_device_bytes(400);
    {
        DeviceVramLedger::ScopedReservation held(ledger, DeviceVramLedger::POOL);
        CHECK(held.acquire(500));
        CHECK(ledger.headroom() == 100);
        // Other categories see the reservation.
        CHECK_FALSE(ledger.reserve(DeviceVramLedger::OVERLAP, 101));
        CHECK(ledger.snapshot().refused_reservations == 1);
        // A refused growth keeps what was held.
        CHECK_FALSE(held.acquire(601));
        CHECK(ledger.headroom() == 100);
    }
    CHECK(ledger.headroom() == 600);
    CHECK(ledger.snapshot().pending_bytes == 0);
    {
        // A refused first reservation holds nothing and must not release someone else's bytes.
        CHECK(ledger.reserve(DeviceVramLedger::POOL, 100));
        DeviceVramLedger::ScopedReservation refused(ledger, DeviceVramLedger::OVERLAP);
        CHECK_FALSE(refused.acquire(501));
    }
    CHECK(ledger.headroom() == 500);
    ledger.release(DeviceVramLedger::POOL);

    // A shrinking measurement gives bytes back too, and an exceeded limit has no headroom at all.
    ledger.observe_device_bytes(1200);
    CHECK(ledger.headroom() == 0);
    ledger.observe_device_bytes(0);
    CHECK(ledger.headroom() == 1000);

    // Released HLOD bundles leave no stale category behind; the chunk route keeps its report.
    ledger.report(DeviceVramLedger::POOL, 100);
    ledger.report(DeviceVramLedger::CHUNK_POOL, 50);
    ledger.clear_hlod_reports();
    CHECK(ledger.snapshot().live[DeviceVramLedger::POOL] == 0);
    CHECK(ledger.snapshot().attributed_bytes == 50);
}

TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][DeviceVramLedger] enforced on the HLOD route, report-only on the chunk route, fail closed") {
    DeviceVramLedger unconfigured;
    CHECK_FALSE(unconfigured.reserve(DeviceVramLedger::POOL, 1));
    unconfigured.report(DeviceVramLedger::CHUNK_POOL, 1000);
    CHECK(unconfigured.snapshot().report_only_overruns == 0); // No limit known: nothing to overrun.

    DeviceVramLedger ledger;
    configure_1000(ledger);
    ledger.observe_device_bytes(950);
    CHECK_FALSE(ledger.reserve(DeviceVramLedger::POOL, 100));
    CHECK(ledger.snapshot().report_only_overruns == 0);

    // The chunk route is never refused, and every overrun is visible.
    CHECK(ledger.reserve(DeviceVramLedger::CHUNK_POOL, 100));
    CHECK(ledger.snapshot().report_only_overruns == 1);
    ledger.release(DeviceVramLedger::CHUNK_POOL);
    ledger.report(DeviceVramLedger::CHUNK_POOL, 900);
    CHECK(ledger.snapshot().report_only_overruns == 1); // 950 measured <= 1000.
    ledger.observe_device_bytes(1001);
    ledger.report(DeviceVramLedger::CHUNK_POOL, 900);
    CHECK(ledger.snapshot().report_only_overruns == 2);
}

// Codex F7 (ADR BV-33): the atlas and every bundle buffer are bound whole, so the device's storage-buffer binding range
// bounds them, not only the 32-bit creation size. The range is injected here; the GPU case reads it from the device.
TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][DeviceVramLedger][HLOD] the device's storage-buffer binding range bounds every atlas limit") {
    using Bound = DeviceVramLedger::StreamedAtlasBound;
    const uint64_t heap = 24 * 1024 * kMiB;
    const uint64_t range = 1536 * kMiB; // below the 2 GiB staging ceiling and below the 32-bit size
    // The binding limit is the reported range, never above the 32-bit creation size; a device reporting 0 binds nothing.
    CHECK(DeviceVramLedger::binding_limit_for_device(range) == range);
    CHECK(DeviceVramLedger::binding_limit_for_device(uint64_t(UINT32_MAX)) == uint64_t(UINT32_MAX));
    CHECK(DeviceVramLedger::binding_limit_for_device(uint64_t(UINT32_MAX) + 1) == DeviceVramLedger::kMaxAtlasBufferBytes);
    CHECK(DeviceVramLedger::binding_limit_for_device(uint64_t(1) << 40) == DeviceVramLedger::kMaxAtlasBufferBytes);
    CHECK(DeviceVramLedger::binding_limit_for_device(0) == 0);
    // Just below, at and just above the limit.
    CHECK(DeviceVramLedger::binding_fits(range - 1, range));
    CHECK(DeviceVramLedger::binding_fits(range, range));
    CHECK_FALSE(DeviceVramLedger::binding_fits(range + 1, range));
    CHECK_FALSE(DeviceVramLedger::binding_fits(1, 0));

    DeviceVramLedger ledger;
    ledger.configure(heap, kCap, 0, range);
    CHECK(ledger.max_buffer_bytes() == range);
    CHECK(ledger.snapshot().max_buffer_bytes == range);
    // The resident / whole-tree atlas: the 2 GiB staging ceiling would admit more than one binding can cover.
    CHECK(ledger.atlas_limit(0) == range);
    CHECK(ledger.atlas_limit(1024) == 1024 * kMiB); // an override below the range still binds
    CHECK(ledger.atlas_limit(4096) == range); // an override above it is clamped
    // A range just above the staging ceiling leaves the ceiling in charge.
    ledger.configure(heap, kCap, 0, uint64_t(2048) * kMiB + 1);
    CHECK(ledger.atlas_limit(0) == uint64_t(2048) * kMiB);
    // The streamed atlas: one byte below, at and above the injected range.
    const uint64_t reserve = 77;
    DeviceVramLedger::StreamedAtlasLimit l = DeviceVramLedger::streamed_atlas_limit_for_device(heap, range - 1 + reserve, 0, reserve, range);
    CHECK(l.bytes == range - 1);
    CHECK(l.bound == Bound::LEDGER_SHARE);
    l = DeviceVramLedger::streamed_atlas_limit_for_device(heap, range + reserve, 0, reserve, range);
    CHECK(l.bytes == range);
    CHECK(l.bound == Bound::LEDGER_SHARE);
    l = DeviceVramLedger::streamed_atlas_limit_for_device(heap, range + 1 + reserve, 0, reserve, range);
    CHECK(l.bytes == range);
    CHECK(l.bound == Bound::BUFFER_LIMIT);
    // Unconfigured, the ledger keeps the 32-bit size (the publisher always configures it with the device's range).
    DeviceVramLedger fresh;
    CHECK(fresh.max_buffer_bytes() == DeviceVramLedger::kMaxAtlasBufferBytes);
}


// Review M1 (PR #1677 round 1): F prices min(48, measured) B/px only from a complete measurement. The compositor scratch is a
// term of it: with its ledger missing (no scratch yet) the textures alone under-price F, so the estimate stays. Mutation: the
// scratch's validity ignored (the textures alone used) makes the second check red.
TEST_CASE("[GaussianSplatting][VRAMBudgetRegulator][HLOD] the view bytes per pixel are measured only with the compositor scratch measured too") {
    using gs_hlod_budget::VIEW_BYTES_PER_PIXEL_ESTIMATE;
    using gs_hlod_budget::view_bytes_per_pixel;
    // Complete: (textures + scratch) / grid pixels, rounded up.
    CHECK(view_bytes_per_pixel(true, 20000, true, 4000, 1000, 1000) == 24u);
    CHECK(view_bytes_per_pixel(true, 20001, true, 4000, 1000, 1000) == 25u);
    // The compositor scratch not measured: the estimate, never 20 B/px from the textures alone.
    CHECK(view_bytes_per_pixel(true, 20000, false, 0, 1000, 1000) == VIEW_BYTES_PER_PIXEL_ESTIMATE);
    // The textures not measured, or none: the estimate.
    CHECK(view_bytes_per_pixel(false, 20000, true, 4000, 1000, 1000) == VIEW_BYTES_PER_PIXEL_ESTIMATE);
    CHECK(view_bytes_per_pixel(true, 0, true, 4000, 1000, 1000) == VIEW_BYTES_PER_PIXEL_ESTIMATE);
    // A grid below a quarter of the priced pixels: the estimate.
    CHECK(view_bytes_per_pixel(true, 20000, true, 4000, 1000, 4001) == VIEW_BYTES_PER_PIXEL_ESTIMATE);
    CHECK(view_bytes_per_pixel(true, 20000, true, 4000, 1000, 4000) == 24u);
    // Capped at the estimate.
    CHECK(view_bytes_per_pixel(true, 100000, true, 4000, 1000, 1000) == VIEW_BYTES_PER_PIXEL_ESTIMATE);
}

} // namespace DeviceVramLedgerTests
