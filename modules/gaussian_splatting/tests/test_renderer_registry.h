#pragma once

// core/renderer_registry.h: the lists of live renderers that the performance monitors and the diagnostics walk. A reader gets
// references to complete renderers only, never to one that is still being constructed or already being destroyed.
//
// The first two cases run on one thread. They prove what hold() leaves out and that references go after the mutex is released;
// they would pass without the lock itself. The others run on several threads. What they would catch are races, which do not
// happen on every run: a failure there is a finding, a pass is not a proof.

#include "../core/performance_monitors.h"
#include "../core/renderer_registry.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/rendering_diagnostics.h"
#include "gs_test_threaded_rendering_server.h"
#include "test_macros.h"

#include "core/os/os.h"
#include "core/os/thread.h"
#include "core/templates/safe_refcount.h"

#include <atomic>

namespace TestRendererRegistry {

// Registers as the renderers do: first thing in its life, last thing before its end. Counts what a reader gets at both moments.
class Probe : public RefCounted {
	GDSOFTCLASS(Probe, RefCounted);

public:
	static inline GaussianRendererRegistry<Probe> registry;
	static inline SafeNumeric<int> held_in_constructor{ 0 };
	static inline SafeNumeric<int> held_in_destructor{ 0 };
	static inline SafeNumeric<int> alive{ 0 };
	static constexpr uint32_t COMPLETE = 0x600D600Du;
	std::atomic<uint32_t> state{ 0 }; // COMPLETE between the end of the constructor and the start of the destructor.

	static int count() {
		LocalVector<Ref<Probe>> probes;
		registry.hold(probes);
		return int(probes.size());
	}
	Probe() {
		alive.increment();
		registry.add(this);
		if (check_moments) { held_in_constructor.add(count()); }
		state.store(COMPLETE);
	}
	~Probe() {
		state.store(0);
		if (check_moments) { held_in_destructor.add(count()); }
		registry.remove(this);
		alive.decrement();
	}
	static inline bool check_moments = true;
};

TEST_CASE("[Gaussian Diagnostics] Renderer registry: a reader never gets a renderer under construction or in destruction") {
	Probe::held_in_constructor.set(0);
	Probe::held_in_destructor.set(0);
	Ref<Probe> probe;
	probe.instantiate();
	CHECK(Probe::held_in_constructor.get() == 0);
	if (Probe::alive.get() != 1) { FAIL("the reader freed the object while it was being constructed"); return; }
	CHECK(Probe::count() == 1);
	probe.unref();
	CHECK(Probe::held_in_destructor.get() == 0);
	CHECK(Probe::alive.get() == 0);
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
		CHECK(Probe::alive.get() == 2);
		CHECK(held[1]->get_reference_count() == 1);
		held.clear(); // The last reference: its destructor takes the mutex, which hold() has released.
		CHECK(Probe::alive.get() == 1);
	}
	LocalVector<Ref<Probe>> held;
	CHECK(Probe::registry.hold(held) == 0); // Another one takes over.
	CHECK(held.size() == 1);
	held.clear();
	first.unref();
	CHECK(Probe::registry.hold(held) == -1);
}

// One thread creates and frees, another one reads, and either of them may let the last reference go.
TEST_CASE("[Gaussian Diagnostics] Renderer registry: entries come and go while another thread reads them") {
	struct Reader {
		SafeFlag stop;
		SafeNumeric<uint64_t> held, incomplete;
		static void run(void *p_self) {
			Reader *self = static_cast<Reader *>(p_self);
			while (!self->stop.is_set()) {
				LocalVector<Ref<Probe>> probes;
				Probe::registry.hold(probes);
				for (const Ref<Probe> &probe : probes) {
					self->held.increment();
					if (probe->state.load() != Probe::COMPLETE) { self->incomplete.increment(); }
				}
			}
		}
	} reader;
	Probe::check_moments = false;
	Thread thread;
	thread.start(&Reader::run, &reader);
	// Until the reader has met some of them, at most a few seconds.
	const uint64_t deadline = OS::get_singleton()->get_ticks_usec() + 5000000;
	for (uint64_t i = 0; i < 20000 || (reader.held.get() < 1000 && OS::get_singleton()->get_ticks_usec() < deadline); ++i) {
		Ref<Probe> first, second;
		first.instantiate();
		second.instantiate();
	}
	reader.stop.set();
	thread.wait_to_finish();
	Probe::check_moments = true;
	CHECK_MESSAGE(reader.held.get() > 0, "premise: the reader never held an entry");
	CHECK(reader.incomplete.get() == 0);
	CHECK(Probe::alive.get() == 0);
	CHECK(Probe::count() == 0);
}

// What the registry is for, with real renderers and a render thread of its own: one thread lets its reference go while another
// one reads both lists, and the last reference may fall on either. (Only GaussianSplatRenderer: a TileRenderer needs a
// RenderingDevice from its constructor on, and its list is the same class.)
struct RegistryRounds {
	enum Reader { MAIN_THREAD, RENDER_THREAD, OTHER_THREAD };
	static constexpr const char *READERS[] = { "the main thread", "the render thread", "a third thread" };

	SafeNumeric<uint64_t> reads; // Held renderers that were read.
	SafeNumeric<uint64_t> last_on_reader; // The owner's reference was gone already: the reader freed the renderer.
	SafeFlag done, stop;

	// Reads both lists as a monitor and a report do.
	void read() {
		LocalVector<Ref<GaussianSplatRenderer>> held, reported;
		GaussianSplattingPerformanceMonitors::get_singleton()->test_hold_renderers(held);
		GaussianRenderingDiagnostics::get_singleton()->test_hold_renderers(reported);
		for (const Ref<GaussianSplatRenderer> &renderer : reported) { held.push_back(renderer); }
		reported.clear();
		OS::get_singleton()->delay_usec(20); // The owner's reference falls meanwhile.
		for (const Ref<GaussianSplatRenderer> &renderer : held) {
			int mine = 0;
			for (const Ref<GaussianSplatRenderer> &other : held) { mine += other == renderer ? 1 : 0; }
			reads.increment();
			if (renderer->get_reference_count() == mine) { last_on_reader.increment(); }
		}
	}

	static void drop_on_render_thread(uint64_t p_rounds, uint64_t p_renderer) {
		reinterpret_cast<Ref<GaussianSplatRenderer> *>(p_renderer)->unref();
		reinterpret_cast<RegistryRounds *>(p_rounds)->done.set();
	}
	static void read_on_render_thread(uint64_t p_rounds) {
		RegistryRounds *rounds = reinterpret_cast<RegistryRounds *>(p_rounds);
		for (int i = 0; i < 20; ++i) { rounds->read(); }
	}
	static void read_on_other_thread(void *p_rounds) {
		RegistryRounds *rounds = static_cast<RegistryRounds *>(p_rounds);
		while (!rounds->stop.is_set()) { rounds->read(); }
	}
};

static void check_registry_rounds(RegistryRounds::Reader p_reader, bool p_render_thread) {
	GaussianSplattingPerformanceMonitors::create_singleton();
	GaussianRenderingDiagnostics::ensure_singleton();
	const int monitored = GaussianSplattingPerformanceMonitors::get_singleton()->test_read_renderers();
	const int diagnosed = GaussianRenderingDiagnostics::get_singleton()->test_read_renderers();
	RenderingServer *rs = p_render_thread ? RenderingServer::get_singleton() : nullptr;
	static constexpr int ROUNDS = 300;
	RegistryRounds rounds;
	Thread other;
	if (p_reader == RegistryRounds::OTHER_THREAD) { other.start(&RegistryRounds::read_on_other_thread, &rounds); }
	int still_alive = 0;
	for (int round = 0; round < ROUNDS; ++round) {
		Ref<GaussianSplatRenderer> renderer;
		renderer.instantiate();
		const ObjectID id = renderer->get_instance_id();
		if (p_reader == RegistryRounds::MAIN_THREAD) {
			rounds.done.clear();
			rs->call_on_render_thread(callable_mp_static(&RegistryRounds::drop_on_render_thread).bind(uint64_t(&rounds), uint64_t(&renderer)));
			do { rounds.read(); } while (!rounds.done.is_set());
		} else {
			if (p_reader == RegistryRounds::RENDER_THREAD) {
				rs->call_on_render_thread(callable_mp_static(&RegistryRounds::read_on_render_thread).bind(uint64_t(&rounds)));
			}
			OS::get_singleton()->delay_usec(round % 4 * 15); // At another moment of the reader each time.
			renderer.unref();
		}
		if (rs) { rs->sync(); }
		// A third thread may still hold it for a moment; it frees it then.
		const uint64_t deadline = OS::get_singleton()->get_ticks_usec() + 1000000;
		while (p_reader == RegistryRounds::OTHER_THREAD && ObjectDB::get_instance(id) && OS::get_singleton()->get_ticks_usec() < deadline) {
			OS::get_singleton()->delay_usec(10);
			if (rs) { rs->sync(); }
		}
		still_alive += ObjectDB::get_instance(id) != nullptr ? 1 : 0;
	}
	rounds.stop.set();
	if (other.is_started()) { other.wait_to_finish(); }
	const String who = RegistryRounds::READERS[p_reader];
	CHECK_MESSAGE(rounds.last_on_reader.get() > 0, "premise: the last reference never fell on ", who);
	CHECK_MESSAGE(still_alive == 0, who, " reads: not freed after their round: ", still_alive);
	CHECK(GaussianSplattingPerformanceMonitors::get_singleton()->test_read_renderers() == monitored);
	CHECK(GaussianRenderingDiagnostics::get_singleton()->test_read_renderers() == diagnosed);
	MESSAGE("reader ", who, ": ", rounds.reads.get(), " reads of held renderers in ", ROUNDS, " rounds, ", rounds.last_on_reader.get(),
			" times with the last reference");
}

TEST_CASE("[Gaussian Diagnostics] Renderer registry: a renderer may be freed by a third thread that read the lists") {
	check_registry_rounds(RegistryRounds::OTHER_THREAD, false);
}

TEST_CASE("[GaussianSplatting][RenderThread] Renderer registry: a renderer's last reference falls on any thread while both lists are read") {
	TestGaussianSplatting::GsTestThreadedRenderingServer server;
	if (!server.is_valid()) { FAIL("no threaded RenderingServer: ", server.get_failure()); return; }
	CHECK_FALSE(RenderingServer::get_singleton()->is_on_render_thread());
	for (const RegistryRounds::Reader reader : { RegistryRounds::MAIN_THREAD, RegistryRounds::RENDER_THREAD, RegistryRounds::OTHER_THREAD }) {
		check_registry_rounds(reader, true);
	}
}

} // namespace TestRendererRegistry
