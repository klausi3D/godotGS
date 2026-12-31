/**************************************************************************/
/*  test_gaussian_storage_render_thread_routing.h                         */
/**************************************************************************/
// #1161: GaussianSplatNode3D / GaussianSplatWorld3D must release their
// RendererRD::GaussianSplatStorage slot in the order
//     instance_set_base(render_instance, RID()) -> clear renderer -> free,
// with the free issued through RenderingServer::free(), never as a direct
// GaussianSplatStorage::gaussian_free() from the scene thread.
//
// WHY THE SERVER PATH IS THE PROPERTY UNDER TEST
//
// Under rendering/driver/threads/thread_model=2 (the starter template),
// instance_set_base() is a queued RenderingServer command while a direct
// gaussian_free() runs immediately, so the slot was freed while the render
// thread's cull list could still name it as a base. RenderingServer::free() is
// queued behind the unset on the same command queue, so it cannot overtake it.
//
// WHAT THESE TESTS CAN AND CANNOT SEE
//
// Every doctest process runs `--headless --test`: RenderingServerDefault is
// created without a render thread and with the dummy rasterizer, whose
// utilities know nothing about Gaussian slots, and no GaussianSplatStorage
// exists. The fixture (gs_test_storage_fixture.h) therefore (1) creates the storage and (2) wraps
// RSG::utilities so that, as RendererRD::Utilities does in a real build, a
// storage-owned RID reports INSTANCE_GAUSSIAN_SPLAT (so RendererSceneCull
// really binds it as the instance base) and RenderingServer::free() on it frees
// the slot. The wrapper records, at the instant the free arrives, whether any
// scene instance still names the slot and whether the slot still holds a
// renderer.
//
// It cannot reproduce the thread_model=2 race itself: with no render thread
// both a queued and a direct call run synchronously. What it pins is the
// routing (the free reaches the server) and the order (nothing names the slot
// when it is freed). On the base tree both node types call gaussian_free()
// directly, so frees_through_server stays 0 and the first assertion after
// remove_child() fails; GaussianSplatWorld3D additionally freed the slot while
// its instance still named it. The windowed thread_model=2 lane (#1148) is the
// runtime proof and is not part of this file.

#ifndef TEST_GAUSSIAN_STORAGE_RENDER_THREAD_ROUTING_H
#define TEST_GAUSSIAN_STORAGE_RENDER_THREAD_ROUTING_H

#include "tests/test_macros.h"

#include "core/os/os.h"
#include "core/os/thread.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "servers/rendering/renderer_rd/storage_rd/gaussian_splat_storage.h"
#include "servers/rendering/renderer_scene_cull.h"
#include "servers/rendering/rendering_server_globals.h"
#include "servers/rendering/storage/utilities.h"

#include "gs_test_storage_fixture.h"

#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../nodes/gaussian_splat_node_3d.h"
#include "../nodes/gaussian_splat_world_3d.h"
#include "../renderer/gaussian_splat_renderer.h"

#include <atomic>

namespace TestGaussianStorageRenderThreadRouting {

TEST_CASE("[GaussianSplatting][Lifetime][SceneTree] GaussianSplatNode3D unsets its instance base before freeing its storage slot through the RenderingServer") {
	SceneTree *tree = SceneTree::get_singleton();
	if (!tree || !tree->get_root()) {
		FAIL("SceneTree with a root window required (provided by the [SceneTree] tag)");
		return;
	}
	StorageRoutingFixture fixture;
	const String install_error = fixture.install();
	if (!install_error.is_empty()) {
		FAIL(install_error.utf8().get_data());
		return;
	}

	Window *root = tree->get_root();
	GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
	// Two cycles: re-entering the tree allocates a fresh slot, which must be
	// released the same way.
	for (int cycle = 0; cycle < 2; cycle++) {
		CAPTURE(cycle);
		root->add_child(node);
		tree->process(0.0);

		// Positive signals. Without them every assertion after remove_child()
		// would also hold for a node that never bound a slot. (The build has no
		// exceptions, so a failed REQUIRE would not stop the case; fail and
		// return instead.)
		RID base;
		const uint32_t bound = count_instances_with_gaussian_base(RID(), &base);
		if (bound != 1) {
			FAIL("the node's render instance must name exactly one Gaussian slot while in the tree");
			root->remove_child(node);
			memdelete(node);
			return;
		}
		CHECK(fixture.storage->owns_gaussian(base));
		// Headless lanes have no RenderingDevice, so the shared renderer may be
		// null; the release ORDER under test does not depend on it. When it is
		// present the slot must hold it (and the renderers_held_at_free check
		// below is then a real signal rather than a vacuous one).
		const Ref<GaussianSplatRenderer> renderer = node->get_existing_renderer();
		if (renderer.is_valid()) {
			CHECK(fixture.storage->gaussian_get_renderer(base) == renderer);
		} else {
			MESSAGE("shared renderer unavailable (headless): the renderer-cleared check is vacuous in this lane");
		}

		const uint32_t frees_before = fixture.witness.frees_through_server;
		root->remove_child(node);

		CHECK_MESSAGE(fixture.witness.frees_through_server == frees_before + 1,
				"EXIT_TREE must free the slot through RenderingServer::free(), not GaussianSplatStorage::gaussian_free() directly");
		CHECK(fixture.witness.last_freed == base);
		CHECK_MESSAGE(fixture.witness.instances_naming_slot_at_free == 0,
				"no render instance may still name the slot when it is freed");
		CHECK_MESSAGE(fixture.witness.renderers_held_at_free == 0,
				"the renderer Ref must be cleared before the slot is freed");
		CHECK_FALSE(fixture.storage->owns_gaussian(base));
		CHECK(count_instances_with_gaussian_base(RID()) == 0);
	}
	memdelete(node);
}

TEST_CASE("[GaussianSplatting][Lifetime][SceneTree] GaussianSplatWorld3D unsets its instance base before freeing its storage slot through the RenderingServer") {
	SceneTree *tree = SceneTree::get_singleton();
	if (!tree || !tree->get_root()) {
		FAIL("SceneTree with a root window required (provided by the [SceneTree] tag)");
		return;
	}
	StorageRoutingFixture fixture;
	const String install_error = fixture.install();
	if (!install_error.is_empty()) {
		FAIL(install_error.utf8().get_data());
		return;
	}

	Window *root = tree->get_root();
	GaussianSplatWorld3D *world_node = memnew(GaussianSplatWorld3D);
	// No GaussianSplatWorld resource is assigned; READY still binds the slot.
	world_node->set_auto_apply_on_ready(false);
	root->add_child(world_node);
	tree->process(0.0);

	RID base;
	const uint32_t bound = count_instances_with_gaussian_base(RID(), &base);
	if (bound != 1) {
		FAIL("the world node must bind exactly one Gaussian slot while in the tree");
		root->remove_child(world_node);
		memdelete(world_node);
		return;
	}
	CHECK(fixture.storage->owns_gaussian(base));
	// See the Node3D case: the renderer may be null headless; the release order
	// under test does not depend on it.
	const Ref<GaussianSplatRenderer> renderer = world_node->get_renderer();
	if (renderer.is_valid()) {
		CHECK(fixture.storage->gaussian_get_renderer(base) == renderer);
	} else {
		MESSAGE("shared renderer unavailable (headless): the renderer-cleared check is vacuous in this lane");
	}

	root->remove_child(world_node);

	CHECK_MESSAGE(fixture.witness.frees_through_server == 1,
			"EXIT_TREE must free the slot through RenderingServer::free(), not GaussianSplatStorage::gaussian_free() directly");
	CHECK(fixture.witness.last_freed == base);
	CHECK_MESSAGE(fixture.witness.instances_naming_slot_at_free == 0,
			"no render instance may still name the slot when it is freed");
	CHECK_MESSAGE(fixture.witness.renderers_held_at_free == 0,
			"the renderer Ref must be cleared before the slot is freed");
	CHECK_FALSE(fixture.storage->owns_gaussian(base));

	memdelete(world_node);
}

// The renderer of a splat object is that of the world beside it, and to set it in the slot reads every splat of that world.
TEST_CASE("[GaussianSplatting][Node][SceneTree] A splat object reads the splats of the world beside it only when its renderer changes (#2049)") {
	SceneTree *tree = SceneTree::get_singleton();
	if (!tree || !tree->get_root()) {
		FAIL("SceneTree with a root window required (provided by the [SceneTree] tag)");
		return;
	}
	StorageRoutingFixture fixture;
	const String install_error = fixture.install();
	if (!install_error.is_empty()) {
		FAIL(install_error.utf8().get_data());
		return;
	}
	GaussianSplatSceneDirector *owned_director = GaussianSplatSceneDirector::get_singleton() ? nullptr : memnew(GaussianSplatSceneDirector);
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	const RID scenario = tree->get_root()->find_world_3d()->get_scenario();
	Ref<GaussianData> world_splats;
	world_splats.instantiate();
	world_splats->resize(1000);
	Ref<GaussianSplatAsset> object;
	object.instantiate();
	object->set_splat_count(1);
	object->set_positions(PackedFloat32Array({ 0.0f, 0.0f, 0.0f }));
	object->set_scales(PackedFloat32Array({ 0.1f, 0.1f, 0.1f }));
	object->set_rotations(PackedFloat32Array({ 0.0f, 0.0f, 0.0f, 1.0f }));
	object->set_colors(PackedColorArray({ Color(1, 1, 1) }));
	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	(void)renderer->apply_submission_payload(world_splats);
	// force_update() is what process_gaussian_render() runs in every frame, only that one stops without a device.
	const auto scans_since = [&](uint32_t p_before) { return world_splats->test_aabb_scans.load() - p_before; };

	// Without a device the scene has no renderer yet, so the slot starts without one.
	GaussianSplatNode3D *node = memnew(GaussianSplatNode3D);
	tree->get_root()->add_child(node);
	node->set_splat_asset(object);
	node->force_update();
	RID slot;
	const bool bound = count_instances_with_gaussian_base(RID(), &slot) == 1;
	CHECK(bound);
	CHECK(fixture.storage->gaussian_get_renderer(slot).is_null());

	// The renderer comes while the slot is in use.
	uint32_t before = world_splats->test_aabb_scans.load();
	director->test_set_renderer_for_scenario(scenario, renderer);
	node->force_update();
	CHECK_MESSAGE(fixture.storage->gaussian_get_renderer(slot) == renderer, "a new renderer must reach the slot in use");
	CHECK_MESSAGE(scans_since(before) == 1, "control: the change is counted, scans: ", scans_since(before));

	before = world_splats->test_aabb_scans.load();
	for (int frame = 0; frame < 5; ++frame) { node->force_update(); }
	CHECK_MESSAGE(scans_since(before) == 0, "frames without a change must not read the world, scans in 5 frames: ", scans_since(before));
	CHECK_MESSAGE(fixture.storage->gaussian_get_aabb(slot) == node->get_aabb(), "the slot has the bounds of the object, not of the world");

	// Out and in again: another slot, which gets the renderer too.
	tree->get_root()->remove_child(node);
	tree->get_root()->add_child(node);
	node->force_update();
	CHECK(count_instances_with_gaussian_base(RID(), &slot) == 1);
	CHECK_MESSAGE(fixture.storage->gaussian_get_renderer(slot) == renderer, "a new slot must get the renderer");

	tree->get_root()->remove_child(node);
	memdelete(node);
	director->test_set_renderer_for_scenario(scenario, Ref<GaussianSplatRenderer>());
	if (owned_director) { memdelete(owned_director); }
}

// Storage hardening. The reference-count checks are deterministic. The
// concurrent part is a smoke test: without TSAN it passes on the base tree
// too unless the race happens to crash, so it is evidence only in a TSAN build.
struct ConcurrentSlotReader {
	RendererRD::GaussianSplatStorage *storage = nullptr;
	const GaussianSplatRenderer *renderer_a = nullptr;
	const GaussianSplatRenderer *renderer_b = nullptr;
	std::atomic<uint64_t> published_id{ 0 };
	std::atomic<uint64_t> observed_id{ 0 };
	std::atomic<bool> stop{ false };
	std::atomic<uint32_t> foreign_pointers{ 0 };

	static void run(void *p_self) {
		ConcurrentSlotReader *self = static_cast<ConcurrentSlotReader *>(p_self);
		while (!self->stop.load(std::memory_order_acquire)) {
			const uint64_t id = self->published_id.load(std::memory_order_acquire);
			if (id == 0) {
				continue;
			}
			const RID rid = RID::from_uint64(id);
			const Ref<GaussianSplatRenderer> seen = self->storage->gaussian_get_renderer(rid);
			(void)self->storage->gaussian_get_aabb(rid);
			(void)self->storage->gaussian_get_casts_shadow(rid);
			if (seen.is_valid()) {
				if (seen.ptr() != self->renderer_a && seen.ptr() != self->renderer_b) {
					self->foreign_pointers.fetch_add(1, std::memory_order_relaxed);
				}
				self->observed_id.store(id, std::memory_order_release);
			}
		}
	}
};

TEST_CASE("[GaussianSplatting][Lifetime] GaussianSplatStorage releases swapped and freed renderer references and survives a concurrent reader") {
	if (RendererRD::GaussianSplatStorage::get_singleton() != nullptr) {
		FAIL("a GaussianSplatStorage already exists; this test expects the headless dummy rasterizer");
		return;
	}
	RendererRD::GaussianSplatStorage *storage = memnew(RendererRD::GaussianSplatStorage);
	Ref<GaussianSplatRenderer> renderer_a;
	renderer_a.instantiate();
	Ref<GaussianSplatRenderer> renderer_b;
	renderer_b.instantiate();
	const int refs_a = renderer_a->get_reference_count();
	const int refs_b = renderer_b->get_reference_count();

	RID rid = storage->gaussian_allocate();
	storage->gaussian_initialize(rid);
	storage->gaussian_set_renderer(rid, renderer_a);
	CHECK(renderer_a->get_reference_count() == refs_a + 1);
	storage->gaussian_set_renderer(rid, renderer_b);
	CHECK_MESSAGE(renderer_a->get_reference_count() == refs_a, "a swap must release the previous renderer");
	CHECK(renderer_b->get_reference_count() == refs_b + 1);
	storage->gaussian_free(rid);
	CHECK_MESSAGE(renderer_b->get_reference_count() == refs_b, "a free must release the held renderer");
	CHECK_FALSE(storage->owns_gaussian(rid));

	ConcurrentSlotReader reader;
	reader.storage = storage;
	reader.renderer_a = renderer_a.ptr();
	reader.renderer_b = renderer_b.ptr();
	// Reads that land after a free return defaults and print `!splat`; that is
	// expected here and would flood the log.
	ERR_PRINT_OFF;
	Thread thread;
	thread.start(&ConcurrentSlotReader::run, &reader);
	uint32_t overlapped = 0;
	OS *os = OS::get_singleton();
	for (int i = 0; i < 200; i++) {
		rid = storage->gaussian_allocate();
		storage->gaussian_initialize(rid);
		storage->gaussian_set_renderer(rid, (i & 1) ? renderer_a : renderer_b);
		reader.published_id.store(rid.get_id(), std::memory_order_release);
		// Bounded wait until the reader has seen this slot live, so the swap and
		// the free below race a reader that is known to be reading it.
		const uint64_t deadline = os ? os->get_ticks_msec() + 1000 : 0;
		while (reader.observed_id.load(std::memory_order_acquire) != rid.get_id() && os && os->get_ticks_msec() < deadline) {
			os->delay_usec(10);
		}
		if (reader.observed_id.load(std::memory_order_acquire) == rid.get_id()) {
			overlapped++;
		}
		storage->gaussian_set_renderer(rid, (i & 1) ? renderer_b : renderer_a);
		storage->gaussian_set_aabb(rid, AABB(Vector3(i, 0, 0), Vector3(1, 1, 1)));
		storage->gaussian_set_casts_shadow(rid, (i & 1) != 0);
		storage->gaussian_set_renderer(rid, Ref<GaussianSplatRenderer>());
		storage->gaussian_free(rid);
	}
	reader.stop.store(true, std::memory_order_release);
	thread.wait_to_finish();
	ERR_PRINT_ON;

	CHECK_MESSAGE(overlapped > 0, "the reader never observed a live slot; the concurrent part did not run");
	CHECK(reader.foreign_pointers.load() == 0);
	CHECK(renderer_a->get_reference_count() == refs_a);
	CHECK(renderer_b->get_reference_count() == refs_b);

	memdelete(storage);
}

} // namespace TestGaussianStorageRenderThreadRouting

#endif // TEST_GAUSSIAN_STORAGE_RENDER_THREAD_ROUTING_H
