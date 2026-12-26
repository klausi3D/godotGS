#ifndef GS_TRANSPARENT_ORDER_STATS_H
#define GS_TRANSPARENT_ORDER_STATS_H

#include "core/variant/dictionary.h"

#include <atomic>
#include <cstdint>

// #1859: how often the splats were sorted against Godot's transparent objects, and how often and why that did not work out, so
// that splats were drawn over transparent objects in front of them. Process-wide, all views. Written on the render thread,
// read by get_render_stats() on any thread, hence atomic.
namespace gs_transparent_order {

enum Fallback : uint32_t {
	FALLBACK_VIEW_NOT_SORTED, // Multiview, a reflection probe: the splats are composited after the scene.
	FALLBACK_COMPOSITE_SIZE, // The composite had another size than the view, so its depth does not fit.
	FALLBACK_SPLAT_DEPTH, // The depth of the splats could not be written.
	FALLBACK_GATE, // The depth buffer for the objects around the splats could not be written.
	FALLBACK_DEPTH_TEXTURE, // Materials that read the depth texture do not see the splats.
	FALLBACK_TEXTURE, // One of the textures below could not be made, for example because the device memory is full.
	FALLBACK_BUDGET, // Those textures do not fit the memory budget of the splats.
	FALLBACK_BUDGET_WAITS, // They will: the pool of the splats becomes smaller first, or freed memory is still in use.
	FALLBACK_COUNT,
};

inline const char *fallback_name(uint32_t p_fallback) {
	switch (p_fallback) {
		case FALLBACK_VIEW_NOT_SORTED:
			return "view_not_sorted";
		case FALLBACK_COMPOSITE_SIZE:
			return "composite_size_differs_from_view";
		case FALLBACK_SPLAT_DEPTH:
			return "splat_depth_pass_failed";
		case FALLBACK_GATE:
			return "gate_pass_failed";
		case FALLBACK_DEPTH_TEXTURE:
			return "depth_texture_pass_failed";
		case FALLBACK_TEXTURE:
			return "texture_not_created";
		case FALLBACK_BUDGET:
			return "route_budget_refused";
		case FALLBACK_BUDGET_WAITS:
			return "route_budget_waits";
		default:
			return "";
	}
}

// The textures that the ordering needs beside those of the view.
enum OrderTexture : int32_t {
	TEXTURE_LAYER, // The splats of the view. With MSAA the resolved color serves for it.
	TEXTURE_SPLAT_DEPTH,
	TEXTURE_GATE, // The depth buffer for the objects around the splats.
	TEXTURE_SCREEN, // For materials that read the screen.
	TEXTURE_DEPTH_COPY, // The opaque depth, if a transparent object writes depth and no material reads the depth texture.
	TEXTURE_COUNT,
};

// What one of them takes at most: 8 bytes per pixel and sample (half floats, or a 32-bit depth with a stencil), and the
// alignment of the device.
inline uint64_t texture_bytes_upper_bound(uint32_t p_width, uint32_t p_height, uint32_t p_samples) {
	return uint64_t(p_width) * p_height * p_samples * 8u + 4u * 65536u;
}

// After a failure, a view waits before it asks for the textures again: each try costs time and prints errors.
struct RetryHold {
	static constexpr uint64_t HOLD_MSEC = 60'000;
	uint64_t until_msec = 0;

	bool may_try(uint64_t p_now_msec) const { return p_now_msec >= until_msec; }
	void record_failure(uint64_t p_now_msec) { until_msec = p_now_msec + HOLD_MSEC; }
};

struct Stats {
	std::atomic<uint64_t> sorted_views{ 0 }; // Views whose splats were composited between transparent objects.
	std::atomic<uint64_t> between_views{ 0 }; // Those with an object drawn twice, because it is neither in front nor behind.
	std::atomic<uint32_t> between_objects{ 0 }; // Surfaces drawn twice in the last sorted view.
	std::atomic<uint64_t> fallbacks[FALLBACK_COUNT] = {};
	std::atomic<uint32_t> last_fallback{ FALLBACK_COUNT };
	std::atomic<uint64_t> texture_failures{ 0 }; // Tries, not views: a view does not try again in each picture.
	// An OrderTexture that gets an impossible size; only the test functions of the renderer set it. Not under TESTS_ENABLED:
	// servers/ is compiled without that define, and the struct must be the same there.
	std::atomic<int32_t> test_failing_texture{ -1 };

	void record_view(uint32_t p_between_objects) {
		sorted_views.fetch_add(1, std::memory_order_relaxed);
		between_views.fetch_add(p_between_objects > 0 ? 1 : 0, std::memory_order_relaxed);
		between_objects.store(p_between_objects, std::memory_order_relaxed);
	}
	void record_fallback(Fallback p_fallback) {
		fallbacks[p_fallback].fetch_add(1, std::memory_order_relaxed);
		last_fallback.store(p_fallback, std::memory_order_relaxed);
	}
	void append_to_dictionary(Dictionary &r_stats) const {
		r_stats["transparent_order_sorted_views_total"] = int64_t(sorted_views.load(std::memory_order_relaxed));
		r_stats["transparent_order_between_views_total"] = int64_t(between_views.load(std::memory_order_relaxed));
		r_stats["transparent_order_between_objects_last"] = int64_t(between_objects.load(std::memory_order_relaxed));
		Dictionary by_reason;
		int64_t total = 0;
		for (uint32_t i = 0; i < FALLBACK_COUNT; i++) {
			const int64_t count = int64_t(fallbacks[i].load(std::memory_order_relaxed));
			by_reason[fallback_name(i)] = count;
			total += count;
		}
		r_stats["transparent_order_fallbacks_total"] = total;
		r_stats["transparent_order_texture_failures_total"] = int64_t(texture_failures.load(std::memory_order_relaxed));
		r_stats["transparent_order_fallbacks_by_reason"] = by_reason;
		r_stats["transparent_order_last_fallback_reason"] = fallback_name(last_fallback.load(std::memory_order_relaxed));
	}
};

inline Stats &stats() {
	static Stats instance;
	return instance;
}

} // namespace gs_transparent_order

#endif // GS_TRANSPARENT_ORDER_STATS_H
