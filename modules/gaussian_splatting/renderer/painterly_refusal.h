#ifndef GS_PAINTERLY_REFUSAL_H
#define GS_PAINTERLY_REFUSAL_H

// PR-11b (owner decision OD-4a): the old screen-space painterly pass (Sobel/brush resolve and composite) is not
// ported to the one route. Painterly is refused explicitly and renderer-wide, with one reason key, whatever the
// route and whether or not a world is drawn:
//
// - The painterly settings stay settable (GaussianSplatRenderer painterly/*, painterly_material; the node's
//   painterly/*), but they change nothing: the raster never takes the painterly path, and painterly is no route
//   refusal, demotion or paged-world materialization reason any more. The world and the objects draw as without it.
// - While painterly is enabled, get_render_stats() reports painterly_refusal_reason = PAINTERLY_REFUSAL_REASON and
//   counts the raster passes that requested painterly and drew without it (painterly_refused_frames). The legacy
//   stat stage_raster_painterly stays and is always false.
// - The first refusal (enabling painterly, or the first refused raster) warns once per renderer.
//
// The per-splat painterly data (GaussianData, GSQ, writer, PLY loader, persistence, PainterlyMaterial) is untouched:
// it is the input of the per-splat stylisation that will replace the pass on real demand (OD-4).

#include <atomic>
#include <cstdint>

namespace GaussianSplatting {

static constexpr const char *PAINTERLY_REFUSAL_REASON = "painterly_pending_per_splat_stylisation";

// Owned by RenderConfigOrchestrator next to PainterlyConfig. The counter is written on the render thread and read by
// get_render_stats(), hence atomic.
struct PainterlyRefusalState {
	std::atomic<uint64_t> refused_frames{ 0 };
	std::atomic<bool> warned{ false };

	// True exactly once per renderer: the caller prints the warning.
	bool claim_warning() { return !warned.exchange(true, std::memory_order_acq_rel); }
};

} // namespace GaussianSplatting

#endif // GS_PAINTERLY_REFUSAL_H
