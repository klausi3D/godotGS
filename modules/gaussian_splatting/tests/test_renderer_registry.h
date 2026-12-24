#pragma once

// core/renderer_registry.h: the lists of live renderers that the performance monitors and the diagnostics walk. A reader gets
// references to complete renderers only, never to one that is still being constructed or already being destroyed.
//
// The first two cases run on one thread. They prove what hold() leaves out and that references go after the mutex is released;
// they would pass without the lock itself. The third one runs both lists on two threads.

#include "../core/performance_monitors.h"
#include "../core/renderer_registry.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/rendering_diagnostics.h"
#include "../renderer/tile_renderer.h"
#include "test_macros.h"

#include "core/os/thread.h"
#include "core/templates/safe_refcount.h"

namespace TestRendererRegistry {

// Registers as the renderers do: first thing in its life, last thing before its end. Counts what a reader gets at both moments.
class Probe : public RefCounted {
	GDSOFTCLASS(Probe, RefCounted);

public:
	static inline GaussianRendererRegistry<Probe> registry;
	static inline int held_in_constructor = 0;
	static inline int held_in_destructor = 0;
	static inline int alive = 0;

	static int count() {
		LocalVector<Ref<Probe>> probes;
		registry.hold(probes);
		return int(probes.size());
	}
	Probe() {
		++alive;
		registry.add(this);
		held_in_constructor += count();
	}
	~Probe() {
		held_in_destructor += count();
		registry.remove(this);
		--alive;
	}
};

TEST_CASE("[Gaussian Diagnostics] Renderer registry: a reader never gets a renderer under construction or in destruction") {
	Probe::held_in_constructor = Probe::held_in_destructor = 0;
	Ref<Probe> probe;
	probe.instantiate();
	CHECK(Probe::held_in_constructor == 0);
	if (Probe::alive != 1) { FAIL("the reader freed the object while it was being constructed"); return; }
	CHECK(Probe::count() == 1);
	probe.unref();
	CHECK(Probe::held_in_destructor == 0);
	CHECK(Probe::alive == 0);
	CHECK(Probe::count() == 0);
}

TEST_CASE("[Gaussian Diagnostics] Renderer registry: a held renderer outlives its last owner, and the last one added is named") {
	Ref<Probe> first, second;
	first.instantiate();
	second.instantiate();
	{
		LocalVector<Ref<Probe>> held;
		const int latest = Probe::registry.hold(held);
		if (held.size() != 2 || latest != 1) { FAIL("held ", held.size(), " of 2, latest ", latest); return; }
		CHECK(held[latest] == second);
		second.unref();
		CHECK(Probe::alive == 2);
		CHECK(held[1]->get_reference_count() == 1);
		held.clear(); // The last reference: its destructor takes the mutex, which hold() has released.
		CHECK(Probe::alive == 1);
	}
	LocalVector<Ref<Probe>> held;
	CHECK(Probe::registry.hold(held) == 0); // Another one takes over.
	CHECK(held.size() == 1);
	held.clear();
	first.unref();
	CHECK(Probe::registry.hold(held) == -1);
}

// Both lists of the module with the real classes: one thread creates and frees renderers, another one reads. Without the
// protection this reads freed memory, which does not fail reliably: a crash here is a finding, a pass is not a proof.
TEST_CASE("[Gaussian Diagnostics] Renderer registry: renderers come and go while another thread reads both lists") {
	GaussianSplattingPerformanceMonitors::create_singleton();
	GaussianRenderingDiagnostics::ensure_singleton();
	struct Reader {
		SafeFlag stop;
		SafeNumeric<uint64_t> passes;
		static void run(void *p_self) {
			Reader *self = static_cast<Reader *>(p_self);
			while (!self->stop.is_set()) {
				GaussianSplattingPerformanceMonitors::get_singleton()->test_read_renderers();
				GaussianRenderingDiagnostics::get_singleton()->test_read_renderers();
				self->passes.increment();
			}
		}
	} reader;
	const int monitored = GaussianSplattingPerformanceMonitors::get_singleton()->test_read_renderers();
	const int diagnosed = GaussianRenderingDiagnostics::get_singleton()->test_read_renderers();
	Thread thread;
	thread.start(&Reader::run, &reader);
	for (int i = 0; i < 400; ++i) {
		Ref<TileRenderer> tile;
		tile.instantiate();
		if (i % 20 == 0) {
			Ref<GaussianSplatRenderer> renderer;
			renderer.instantiate();
		}
	}
	reader.stop.set();
	thread.wait_to_finish();
	CHECK(reader.passes.get() > 0);
	CHECK(GaussianSplattingPerformanceMonitors::get_singleton()->test_read_renderers() == monitored);
	CHECK(GaussianRenderingDiagnostics::get_singleton()->test_read_renderers() == diagnosed);
}

} // namespace TestRendererRegistry
