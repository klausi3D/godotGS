#ifndef GS_HLOD_BUDGET_CLASSES_H
#define GS_HLOD_BUDGET_CLASSES_H

#include "gpu_sorting_constants.h"
#include "hlod_route_policy.h"

#include <cstdint>

// PR-11a-3c (docs/architecture/adr-one-route-many-producers.md section 13): the HLOD route's budget rules, pure, so every
// boundary is a CPU doctest. c1 adds the object admission at registration; c3 the route budget G, the classes O/F/W and the
// world admission (section 13.4); c4 the resize, backoff and hysteresis helpers.
//
// Object admission (c1, plan section 2.1). A changed object set (an object spawned or its asset replaced) is admitted BEFORE
// the sorter grows and before any table is allocated: the old bundle stays where it is, so the check is old + new against
// the route's limit. "New" is what the refresh adds next to the live bytes:
// - the candidate's region tables (the new bundle's bytes without the atlas it takes over from the old one),
// - the growth of the sort buffers (the sorter frees and reallocates on growth, so the growth is new bytes),
// - the frame scratch of the added records (prepare_hlod_scratch sizes it from world + region).
// What does not fit is refused as a whole asset with INSTANCE_OVER_ROUTE_BUDGET; the bundle contract covers the admitted set,
// so the old bundle stays current and keeps drawing (no brake, no rebuild). In c1 the limit is the route's existing ledger
// limit (L, or the test override); c3 replaces it with G.
namespace gs_hlod_budget {

// The key of an object the route refused at registration (GaussianSplatRenderer::get_hlod_instance_refusal()).
static constexpr const char *INSTANCE_OVER_ROUTE_BUDGET = "hlod_instance_over_route_budget";

struct ObjectAdmissionInputs {
	uint64_t limit = 0; // The route's ledger limit (DeviceVramLedger::limit()).
	uint64_t live_bytes = 0; // The live measurement: the old bundle, its sort buffers and every deferred free included.
	uint64_t owned_cap = 0; // The HLOD-owned cap of a streamed bundle (hlod_owned_cap_for(true, limit)).
	uint64_t candidate_bundle_bytes = 0; // The new bundle's bytes, atlas included (hlod_bundle_bytes()).
	uint64_t retained_atlas_bytes = 0; // The atlas the candidate takes over from the old bundle (not allocated again).
	uint64_t sort_bytes = 0; // The sort buffers allocated now (GpuSortingPipeline::get_allocated_buffer_bytes()).
	uint32_t sort_capacity = 0; // Their capacity in elements.
	uint32_t needed_sort_capacity = 0; // What the candidate's relative capacity needs.
	uint64_t scratch_bytes_per_record = 0; // TileRenderer::get_hlod_scratch_reservation() per record.
	uint64_t old_region_records = 0; // Region records of the old bundle.
	uint64_t new_region_records = 0; // Region records of the candidate.
};

struct ObjectAdmission {
	bool admitted = false;
	uint64_t required_bytes = 0; // live + new; UINT64_MAX when an input overflows or is malformed.
	uint64_t new_bytes = 0; // What the refresh adds next to the live bytes.
};

// What a sort growth to p_needed elements adds next to the live bytes, scaled from the bytes allocated now (the sorter's
// buffers are linear in their capacity). PR-11a-3c2 (review MED-1): the new sort is built next to the old one and the old
// one is freed only after the frames in flight, so the WHOLE new sort is charged on top of the live bytes, which still hold
// the old one (old + new, not new - old). Nothing when the capacity suffices; a sorter with nothing allocated yet charges
// nothing (the caller's after-allocation measurement still bounds it).
inline uint64_t sort_rebuild_bytes(uint64_t p_sort_bytes, uint32_t p_capacity, uint32_t p_needed) {
	if (p_needed <= p_capacity || p_capacity == 0 || p_sort_bytes == 0) { return 0; }
	const uint64_t per_element = (p_sort_bytes + p_capacity - 1) / p_capacity;
	return uint64_t(p_needed) * per_element;
}

inline ObjectAdmission admit_registered_objects(const ObjectAdmissionInputs &p_in) {
	ObjectAdmission out;
	if (p_in.candidate_bundle_bytes < p_in.retained_atlas_bytes || p_in.candidate_bundle_bytes > p_in.owned_cap) {
		out.required_bytes = UINT64_MAX;
		return out;
	}
	const uint64_t tables = p_in.candidate_bundle_bytes - p_in.retained_atlas_bytes;
	const uint64_t sort = sort_rebuild_bytes(p_in.sort_bytes, p_in.sort_capacity, p_in.needed_sort_capacity);
	const uint64_t added_records = p_in.new_region_records > p_in.old_region_records ? p_in.new_region_records - p_in.old_region_records : 0;
	if (p_in.scratch_bytes_per_record != 0 && added_records > UINT64_MAX / p_in.scratch_bytes_per_record) {
		out.required_bytes = UINT64_MAX;
		return out;
	}
	const uint64_t scratch = added_records * p_in.scratch_bytes_per_record;
	if (sort > UINT64_MAX - tables || scratch > UINT64_MAX - tables - sort) {
		out.required_bytes = UINT64_MAX;
		return out;
	}
	out.new_bytes = tables + sort + scratch;
	if (out.new_bytes > UINT64_MAX - p_in.live_bytes) {
		out.required_bytes = UINT64_MAX;
		return out;
	}
	out.required_bytes = p_in.live_bytes + out.new_bytes;
	out.admitted = out.required_bytes <= p_in.limit;
	return out;
}

// The refusal key of an admission (tests/ci/test_hlod_refusal_table.py derives it from the literal returns below).
inline const char *object_admission_refusal_reason(const ObjectAdmission &p_admission) {
	if (p_admission.admitted) { return nullptr; }
	return "hlod_instance_over_route_budget";
}

// PR-11a-3c2 (plan section 2.2, owner decision 10): why a max_splats value (set_max_splats, a quality preset, LOD off, a
// world contract) was refused on the HLOD route. The old value stays. tests/ci/test_hlod_refusal_table.py derives the keys
// from the literal returns below.
enum class MaxSplatsRefusal {
	NONE,
	// The world's coarsest complete cut (the production selector, frustum off, every node visible; LOD off: every leaf)
	// does not fit the value.
	BELOW_COARSEST_CUT,
	// As above, but because the nodes the coarsest cut needs are not resident (a paged world before its children stream).
	BELOW_COARSEST_CUT_MISSING_RESIDENCY,
	// Above the route's splat reserve K_res, and a sort of the new reserve next to the old one does not fit the limit.
	ABOVE_ROUTE_RESERVE,
};

inline const char *max_splats_refusal_reason(MaxSplatsRefusal p_refusal) {
	switch (p_refusal) {
		case MaxSplatsRefusal::BELOW_COARSEST_CUT:
			return "max_splats_below_coarsest_cut";
		case MaxSplatsRefusal::BELOW_COARSEST_CUT_MISSING_RESIDENCY:
			return "max_splats_below_coarsest_cut:missing_residency";
		case MaxSplatsRefusal::ABOVE_ROUTE_RESERVE:
			return "max_splats_above_route_reserve";
		case MaxSplatsRefusal::NONE:
			break;
	}
	return nullptr;
}

// ---------------------------------------------------------------------------------------------------------------------------
// PR-11a-3c3 (plan section 2.3, ADR section 13.2): the route budget G and its classes.
//
// G is rendering/gaussian_splatting/hlod/route_vram_budget_mb: 0 = the device ledger limit L, > 0 = min(value, L). It binds
// the HLOD route only (the chunk route keeps L until PR-13) and is charged with the route's OWN bytes (RouteOwnedLedger in
// device_vram_ledger.h), never with the device-wide measurement.
//
// The classes split G before anything of a world is installed:
//   O (objects)  the node instances' region, their per-record frame scratch and their rows;
//   F (frame)    ONE route view's grid textures, grid buffers and compositor scratch, reserved for the size the route
//                renders (owner decision 12, revised 2026-12-11: not the screen's; a view that grows after the admission
//                re-prices the pool). Multi-view pricing (the sum over registered route views and the retire of their grid
//                reallocations) is a follow-up of PR #1677: a second route view of another size in the same frame is counted
//                and warned by name (hlod_route_multi_view_frames), not priced. And once: the sort at the splat reserve, the
//                fixed frame scratch, the overlap storage R_F, the shadow caster's buffers at their upper bound
//                (gs_shadow_caster::owned_buffer_bytes_upper_bound, review P-M2) and the CPU view-set reservation;
//   W (world)    G - O - F - margin. Whole when the whole bundle with its scratch fits W next to a minimal streamer (so a
//                later whole -> stream switch is always old + new feasible), else streamed with the pool min(W, override).
// ---------------------------------------------------------------------------------------------------------------------------

static constexpr const char *ROUTE_VRAM_BUDGET_SETTING = "rendering/gaussian_splatting/hlod/route_vram_budget_mb";
static constexpr uint64_t MIB = uint64_t(1) << 20;
// The margin W keeps free inside G: 5 % (plan section 2.3).
static constexpr uint32_t MARGIN_PERCENT = 5;
// R_F, the overlap storage a world is admitted with, is at most this share of G.
static constexpr uint32_t OVERLAP_MAX_PERCENT = 25;
// Lane G (audit A1-2): what the overlap storage costs is what its sort allocates (GPUSortingConstants::overlap_sort_total_bytes:
// keys, values, the radix temporaries, histograms and bins), at the configuration that sorts it. About 28 B per record at
// radix 4 and 56 B at radix 8 with 64-bit keys; a constant 32 B under-priced radix 8 by 24 B per record.
struct OverlapSort {
	uint32_t radix_bits = GPUSortingConstants::DEFAULT_RADIX_BITS;
	uint32_t workgroup_size = GPUSortingConstants::DEFAULT_RADIX_WORKGROUP_SIZE;
	uint32_t key_bits = 64;
};
// The bytes of an overlap storage of p_records (a full allocation). UINT64_MAX for an unsupported radix (never fits).
inline uint64_t overlap_storage_bytes(uint64_t p_records, const OverlapSort &p_sort) {
	return GPUSortingConstants::overlap_sort_total_bytes(p_records, p_sort.radix_bits, p_sort.workgroup_size, p_sort.key_bits);
}
// The same per record, rounded up over a representative capacity (2^20 records): what a capacity in bytes holds in records.
inline uint64_t overlap_bytes_per_record(const OverlapSort &p_sort) {
	constexpr uint64_t SAMPLE_RECORDS = uint64_t(1) << 20;
	const uint64_t bytes = overlap_storage_bytes(SAMPLE_RECORDS, p_sort);
	if (bytes == GPUSortingConstants::SORT_PATH_SIZE_UNSUPPORTED) { return UINT64_MAX; }
	return (bytes + SAMPLE_RECORDS - 1u) / SAMPLE_RECORDS;
}
// The records whose storage fits p_bytes (the fixed bins and the last workgroup's histograms included).
inline uint64_t overlap_records_within(uint64_t p_bytes, const OverlapSort &p_sort) {
	const uint64_t per_record = overlap_bytes_per_record(p_sort);
	uint64_t records = per_record == UINT64_MAX ? 0u : p_bytes / per_record;
	while (records > 0 && overlap_storage_bytes(records, p_sort) > p_bytes) { --records; }
	return records;
}
// The most records R_F is admitted with under G.
inline uint64_t overlap_cap_records(uint64_t p_g, const OverlapSort &p_sort) {
	return overlap_records_within(p_g / 100u * OVERLAP_MAX_PERCENT, p_sort);
}
// What one view pixel costs in F before a grid of the reserved size was measured, and the cap on the measured value
// (min(estimate, measured), owner decision 12 as revised 2026-12-11): the tile renderer's HLOD textures and the compositor
// scratch per pixel (review K-m3). Measured, not assumed: the GPU test "the view bytes per pixel F prices bound
// the grid and the compositor scratch the route holds" checks it against the route ledger's live bytes at 512 x 512.
static constexpr uint64_t VIEW_BYTES_PER_PIXEL_ESTIMATE = 48;

inline uint64_t sat_add(uint64_t p_a, uint64_t p_b) { return p_b > UINT64_MAX - p_a ? UINT64_MAX : p_a + p_b; }
inline uint64_t sat_mul(uint64_t p_a, uint64_t p_b) { return p_a != 0 && p_b > UINT64_MAX / p_a ? UINT64_MAX : p_a * p_b; }

// Where G came from (render stat hlod_budget_g_source).
enum class BudgetSource : uint8_t {
	DEVICE_LIMIT, // The setting is 0, or above L: G = L.
	SETTING, // The setting binds: G = value < L.
};
inline const char *budget_source_name(BudgetSource p_source) { return p_source == BudgetSource::SETTING ? "setting" : "device_limit"; }

struct RouteBudget {
	uint64_t bytes = 0;
	BudgetSource source = BudgetSource::DEVICE_LIMIT;
};
// G from the setting (MiB, negative values read as 0) and the device ledger limit L.
inline RouteBudget route_budget(int64_t p_setting_mb, uint64_t p_device_limit) {
	if (p_setting_mb <= 0) { return { p_device_limit, BudgetSource::DEVICE_LIMIT }; }
	const uint64_t setting = sat_mul(uint64_t(p_setting_mb), MIB);
	if (setting >= p_device_limit) { return { p_device_limit, BudgetSource::DEVICE_LIMIT }; }
	return { setting, BudgetSource::SETTING };
}

struct ClassInputs {
	uint64_t g = 0;
	// O
	uint64_t object_region_bytes = 0; // The region's atlas records x stride (the objects' payload in the atlas tail).
	uint64_t object_records = 0; // Their records, each with its frame scratch.
	uint64_t object_rows_bytes = 0; // Rows and asset metadata.
	uint64_t scratch_bytes_per_record = 0; // TileRenderer::get_hlod_scratch_reservation(): per atlas record.
	// F
	uint64_t view_bytes = 0; // Every registered view: grid textures + grid buffers + compositor scratch at its reserved size.
	uint64_t sort_bytes = 0; // The sort at the splat reserve, sorter internals included.
	uint64_t fixed_scratch_bytes = 0; // TileRenderer::get_hlod_scratch_reservation(): the part that does not scale with records.
	uint64_t overlap_records = 0; // max(seed at the reserve, measured demand of the last admission), clamped to the cap.
	OverlapSort overlap_sort; // The sort configuration R_F is priced at (Lane G, audit A1-2).
	uint64_t shadow_caster_bytes = 0;
	uint64_t transparent_order_bytes = 0; // The textures that sort the splats against transparent objects, once a view asked for them.
	uint64_t cpu_view_bytes = 0; // The CPU view-set reservation, charged against G as before (pub: ViewSet reservation).
	// Informational (render stat hlod_budget_f_terms): the pixels view_bytes was priced for and the splat reserve K_res.
	uint64_t view_pixels = 0;
	uint64_t splat_reserve = 0;
	bool view_measured = false; // view_bytes is what the grid and the scratch of these pixels cost, not the estimate (#1927).
};

struct Classes {
	uint64_t g = 0;
	uint64_t o = 0;
	uint64_t f = 0;
	uint64_t overlap = 0; // R_F in bytes (part of F).
	uint64_t overlap_records = 0; // The records R_F holds (inputs.overlap_records, or fewer at the overlap cap).
	uint64_t margin = 0;
	uint64_t w = 0; // 0 when O + F + margin fill G.
	bool objects_fit = false; // O + margin <= G
	bool frame_fits = false; // O + F + margin <= G
	ClassInputs inputs; // The terms O and F were summed from (render stat hlod_budget_f_terms).
	uint32_t streamed_world_target = 0; // A complete growth priced for the world alone, independent of a measured peak.
};

inline Classes budget_classes(const ClassInputs &p_in) {
	Classes out;
	out.inputs = p_in;
	out.g = p_in.g;
	out.margin = p_in.g / 100u * MARGIN_PERCENT + (p_in.g % 100u) * MARGIN_PERCENT / 100u;
	out.o = sat_add(sat_add(p_in.object_region_bytes, p_in.object_rows_bytes), sat_mul(p_in.object_records, p_in.scratch_bytes_per_record));
	const uint64_t overlap_cap = p_in.g / 100u * OVERLAP_MAX_PERCENT;
	out.overlap_records = p_in.overlap_records;
	out.overlap = overlap_storage_bytes(out.overlap_records, p_in.overlap_sort);
	if (out.overlap > overlap_cap) {
		out.overlap_records = overlap_records_within(overlap_cap, p_in.overlap_sort);
		out.overlap = overlap_storage_bytes(out.overlap_records, p_in.overlap_sort);
	}
	out.f = sat_add(sat_add(sat_add(p_in.view_bytes, p_in.sort_bytes), sat_add(p_in.fixed_scratch_bytes, out.overlap)),
			sat_add(sat_add(p_in.shadow_caster_bytes, p_in.transparent_order_bytes), p_in.cpu_view_bytes));
	const uint64_t o_margin = sat_add(out.o, out.margin);
	out.objects_fit = o_margin <= p_in.g;
	const uint64_t used = sat_add(o_margin, out.f);
	out.frame_fits = used <= p_in.g;
	out.w = out.frame_fits ? p_in.g - used : 0u;
	return out;
}

// The world's kind after its admission (render stat hlod_budget_admission).
enum class WorldAdmission : uint8_t {
	UNKNOWN, // Not admitted yet (no RenderingDevice: the admission follows with the first frame), or no world.
	WHOLE,
	STREAM,
	REFUSED,
};
inline const char *world_admission_name(WorldAdmission p_kind) {
	switch (p_kind) {
		case WorldAdmission::WHOLE: return "whole";
		case WorldAdmission::STREAM: return "stream";
		case WorldAdmission::REFUSED: return "refused";
		case WorldAdmission::UNKNOWN: break;
	}
	return "unknown";
}

enum class WorldRefusal : uint8_t {
	NONE,
	OBJECTS_EXCEED_BUDGET, // O + margin > G.
	FRAME_EXCEEDS_BUDGET, // O + F + margin > G.
	COARSEST_CUT_EXCEEDS_WORLD_CLASS, // Not even the minimal streamer (root run) fits W.
	NO_DEVICE, // No RenderingDevice: the admission is UNKNOWN and follows with the first RD frame (not a load error).
};

// The refusal key (prefix hlod_world_over_budget_class:). tests/ci/test_hlod_refusal_table.py derives the keys from the
// literal returns below.
inline const char *world_refusal_reason(WorldRefusal p_refusal) {
	switch (p_refusal) {
		case WorldRefusal::OBJECTS_EXCEED_BUDGET:
			return "hlod_world_over_budget_class:objects_exceed_budget";
		case WorldRefusal::FRAME_EXCEEDS_BUDGET:
			return "hlod_world_over_budget_class:frame_exceeds_budget";
		case WorldRefusal::COARSEST_CUT_EXCEEDS_WORLD_CLASS:
			return "hlod_world_over_budget_class:coarsest_cut_exceeds_world_class";
		case WorldRefusal::NO_DEVICE:
			return "hlod_budget_no_device";
		case WorldRefusal::NONE:
			break;
	}
	return nullptr;
}

struct WorldInputs {
	uint64_t whole_world_bytes = 0; // The whole-tree bundle without the region, plus the scratch of its records.
	uint64_t stream_min_world_bytes = 0; // w_stream_min: the streamed bundle's fixed tables, the root run and its scratch.
	bool whole_possible = true; // The whole tree fits the atlas limits and the setup can build it (a paged world cannot).
	bool stream_possible = true; // The setup can stream (a world that cannot stream has only the whole tree).
};

struct WorldDecision {
	WorldAdmission kind = WorldAdmission::UNKNOWN;
	WorldRefusal refusal = WorldRefusal::NONE;
	Classes classes;
	// The G setting (MiB) and source this decision was priced under; applied only with the decision (review K-M1: the
	// admission itself changes no state). -1: no setting was read (no device).
	int64_t g_setting_mb = -1;
	BudgetSource g_source = BudgetSource::DEVICE_LIMIT;
	// What one pool record costs (review P-M1): its atlas stride and its per-record frame scratch.
	uint64_t pool_stride_bytes = 0;
	uint64_t pool_scratch_bytes_per_record = 0;
	bool drops_transparent_order = false; // The world fits only without ClassInputs::transparent_order_bytes: those textures have to go.
};

// Whole -> stream is decided by the class alone; stream -> whole needs the whole bundle next to a minimal streamer with a
// further 10 % of G to spare (hysteresis, plan section 2.4 / P-M8), so a world at the boundary never alternates.
static constexpr uint32_t WHOLE_RETURN_SLACK_PERCENT = 10;

inline WorldDecision admit_world(const Classes &p_classes, const WorldInputs &p_world, WorldAdmission p_current = WorldAdmission::UNKNOWN) {
	WorldDecision out;
	out.classes = p_classes;
	if (!p_classes.objects_fit) {
		out.kind = WorldAdmission::REFUSED;
		out.refusal = WorldRefusal::OBJECTS_EXCEED_BUDGET;
		return out;
	}
	if (!p_classes.frame_fits) {
		out.kind = WorldAdmission::REFUSED;
		out.refusal = WorldRefusal::FRAME_EXCEEDS_BUDGET;
		return out;
	}
	const uint64_t w = p_classes.w;
	const uint64_t whole_beside_stream = sat_add(p_world.whole_world_bytes, p_world.stream_min_world_bytes);
	const uint64_t slack = p_current == WorldAdmission::STREAM ? p_classes.g / 100u * WHOLE_RETURN_SLACK_PERCENT : 0u;
	const bool whole_fits = p_world.whole_possible && (!p_world.stream_possible ? p_world.whole_world_bytes <= w
			: (slack <= w && whole_beside_stream <= w - slack));
	if (whole_fits) {
		out.kind = WorldAdmission::WHOLE;
		return out;
	}
	if (p_world.stream_possible && p_world.stream_min_world_bytes <= w) {
		out.kind = WorldAdmission::STREAM;
		return out;
	}
	out.kind = WorldAdmission::REFUSED;
	out.refusal = WorldRefusal::COARSEST_CUT_EXCEEDS_WORLD_CLASS;
	return out;
}

// ---------------------------------------------------------------------------------------------------------------------------
// PR-11a-3c4 (plan section 2.4): re-admission, emergency brake, hysteresis, resize.
// ---------------------------------------------------------------------------------------------------------------------------

// Resize quantization (P-M7): the grid and the compositor scratch are allocated in 128-px steps (rounded up), so a drag
// inside one step allocates nothing. A smaller size is taken only after it held this many frames.
static constexpr int32_t VIEW_QUANTUM_PX = 128;
static constexpr uint32_t VIEW_SHRINK_STABLE_FRAMES = 30;
inline int32_t quantize_view_extent(int32_t p_extent) {
	if (p_extent <= 0) { return 0; }
	const int64_t q = (int64_t(p_extent) + VIEW_QUANTUM_PX - 1) / VIEW_QUANTUM_PX * VIEW_QUANTUM_PX;
	return q > INT32_MAX ? INT32_MAX : int32_t(q);
}

// The provisioned extent of a view (one axis pair) given the requested one, with the shrink debounce. Grows at once (to the
// quantized size), shrinks only after VIEW_SHRINK_STABLE_FRAMES frames that all asked for less.
struct ViewExtentState {
	int32_t width = 0;
	int32_t height = 0;
	uint32_t smaller_frames = 0;
};
inline bool next_view_extent(ViewExtentState &r_state, int32_t p_width, int32_t p_height) {
	const int32_t qw = quantize_view_extent(p_width), qh = quantize_view_extent(p_height);
	if (r_state.width == 0 || r_state.height == 0) {
		r_state.width = qw;
		r_state.height = qh;
		r_state.smaller_frames = 0;
		return true;
	}
	if (qw > r_state.width || qh > r_state.height) {
		// Grow each axis that needs it; the other keeps its (larger) quantum until the debounce shrinks both.
		r_state.width = qw > r_state.width ? qw : r_state.width;
		r_state.height = qh > r_state.height ? qh : r_state.height;
		r_state.smaller_frames = 0;
		return true;
	}
	if (qw < r_state.width || qh < r_state.height) {
		if (++r_state.smaller_frames >= VIEW_SHRINK_STABLE_FRAMES) {
			r_state.width = qw;
			r_state.height = qh;
			r_state.smaller_frames = 0;
			return true;
		}
		return false;
	}
	r_state.smaller_frames = 0;
	return false;
}

// The bytes per view pixel F prices (owner decision 12 as revised 2026-12-11): min(estimate, measured) where a measurement
// holds, else the estimate. The measurement is (HLOD textures + compositor scratch) / grid pixels of a grid of at least a quarter
// of the priced pixels (a small grid's fixed parts would overstate it). Review M1 (PR #1677 round 1): both terms must be
// measured; the textures alone (no compositor scratch ledger yet) would under-price F.
inline uint64_t view_bytes_per_pixel(bool p_textures_measured, uint64_t p_texture_bytes, bool p_scratch_measured, uint64_t p_scratch_bytes,
		uint64_t p_grid_pixels, uint64_t p_priced_pixels) {
	if (!p_textures_measured || p_texture_bytes == 0 || !p_scratch_measured || p_grid_pixels == 0 ||
			sat_mul(p_grid_pixels, 4u) < p_priced_pixels) {
		return VIEW_BYTES_PER_PIXEL_ESTIMATE;
	}
	const uint64_t sum = sat_add(p_texture_bytes, p_scratch_bytes);
	const uint64_t measured = sum / p_grid_pixels + (sum % p_grid_pixels != 0 ? 1u : 0u);
	return measured < 1u ? 1u : (measured < VIEW_BYTES_PER_PIXEL_ESTIMATE ? measured : VIEW_BYTES_PER_PIXEL_ESTIMATE);
}

#ifdef TESTS_ENABLED
// The brake's wait after its n-th refusal in a row (P-M6), by the name the route's tests use (hlod_route_policy.h).
inline uint32_t brake_backoff_frames(uint32_t p_consecutive_brakes) {
	return p_consecutive_brakes == 0 ? 0u : gs_hlod_route_policy::BRAKE_BACKOFF.wait(p_consecutive_brakes);
}
#endif

// Pool hysteresis (P-M8): the streamed pool follows the world class only when that moved by more than 5 % of G, or when G
// or the view size changed. A spawn at the boundary therefore leaves the page budget as it is.
static constexpr uint32_t POOL_HYSTERESIS_PERCENT = 5;
inline bool pool_bound_moves(uint64_t p_current_w, uint64_t p_new_w, uint64_t p_g, bool p_g_or_view_changed) {
	if (p_g_or_view_changed) { return true; }
	const uint64_t band = p_g / 100u * POOL_HYSTERESIS_PERCENT;
	const uint64_t delta = p_current_w > p_new_w ? p_current_w - p_new_w : p_new_w - p_current_w;
	return delta > band;
}

// The key of a G change the route refused (the old G stays): the minimal representation does not fit the new one.
inline const char *budget_change_refusal_reason(WorldRefusal p_refusal) {
	switch (p_refusal) {
		case WorldRefusal::OBJECTS_EXCEED_BUDGET:
			return "hlod_budget_change_refused:objects_exceed_budget";
		case WorldRefusal::FRAME_EXCEEDS_BUDGET:
			return "hlod_budget_change_refused:frame_exceeds_budget";
		case WorldRefusal::COARSEST_CUT_EXCEEDS_WORLD_CLASS:
			return "hlod_budget_change_refused:coarsest_cut_exceeds_world_class";
		case WorldRefusal::NO_DEVICE:
		case WorldRefusal::NONE:
			break;
	}
	return nullptr;
}

} // namespace gs_hlod_budget

#endif // GS_HLOD_BUDGET_CLASSES_H
