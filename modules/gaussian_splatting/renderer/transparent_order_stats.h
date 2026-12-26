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
		default:
			return "";
	}
}

struct Stats {
	std::atomic<uint64_t> sorted_views{ 0 }; // Views whose splats were composited between transparent objects.
	std::atomic<uint64_t> between_views{ 0 }; // Those with an object drawn twice, because it is neither in front nor behind.
	std::atomic<uint32_t> between_objects{ 0 }; // Surfaces drawn twice in the last sorted view.
	std::atomic<uint64_t> fallbacks[FALLBACK_COUNT] = {};
	std::atomic<uint32_t> last_fallback{ FALLBACK_COUNT };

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
