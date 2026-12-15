/**************************************************************************/
/*  gs_test_storage_fixture.h                                             */
/**************************************************************************/
// A RendererRD::GaussianSplatStorage for test processes that have none (the
// headless dummy rasterizer, and the --gs-gpu-test harness, which renders
// through a bare RenderingDevice). Moved out of
// test_gaussian_storage_render_thread_routing.h (#1161) so the #1700 GPU
// lifetime cases (test_hlod_present_target_gpu.cpp) can give their nodes the
// storage slot a running game gives them: the slot holds a second renderer
// Ref, which is what kept the renderer alive past its last node in #1700.

#ifndef GS_TEST_STORAGE_FIXTURE_H
#define GS_TEST_STORAGE_FIXTURE_H

#include "tests/test_macros.h"

#include "servers/rendering/renderer_rd/storage_rd/gaussian_splat_storage.h"
#include "servers/rendering/renderer_scene_cull.h"
#include "servers/rendering/rendering_server_globals.h"
#include "servers/rendering/storage/utilities.h"

namespace TestGaussianStorageRenderThreadRouting {

// Counts scene instances whose base is a Gaussian slot (any slot when p_base is
// null). r_base receives the last one found.
static uint32_t count_instances_with_gaussian_base(RID p_base, RID *r_base = nullptr) {
	RendererSceneCull *scene = static_cast<RendererSceneCull *>(RSG::scene);
	uint32_t count = 0;
	for (const RID &instance_rid : scene->instance_owner.get_owned_list()) {
		RendererSceneCull::Instance *instance = scene->instance_owner.get_or_null(instance_rid);
		if (!instance || instance->base_type != RS::INSTANCE_GAUSSIAN_SPLAT) {
			continue;
		}
		if (p_base.is_valid() && instance->base != p_base) {
			continue;
		}
		count++;
		if (r_base) {
			*r_base = instance->base;
		}
	}
	return count;
}

// Forwards to the dummy rasterizer's utilities, except for storage-owned RIDs.
class GaussianFreeWitness : public RendererUtilities {
public:
	RendererUtilities *inner = nullptr;
	RendererRD::GaussianSplatStorage *storage = nullptr;

	uint32_t frees_through_server = 0;
	uint32_t instances_naming_slot_at_free = 0;
	uint32_t renderers_held_at_free = 0;
	RID last_freed;

	RS::InstanceType get_base_type(RID p_rid) const override {
		if (storage && storage->owns_gaussian(p_rid)) {
			return RS::INSTANCE_GAUSSIAN_SPLAT;
		}
		return inner->get_base_type(p_rid);
	}
	bool free(RID p_rid) override {
		if (storage && storage->owns_gaussian(p_rid)) {
			frees_through_server++;
			instances_naming_slot_at_free += count_instances_with_gaussian_base(p_rid);
			if (storage->gaussian_get_renderer(p_rid).is_valid()) {
				renderers_held_at_free++;
			}
			last_freed = p_rid;
			storage->gaussian_free(p_rid);
			return true;
		}
		return inner->free(p_rid);
	}

	void base_update_dependency(RID p_base, DependencyTracker *p_instance) override { inner->base_update_dependency(p_base, p_instance); }
	RID visibility_notifier_allocate() override { return inner->visibility_notifier_allocate(); }
	void visibility_notifier_initialize(RID p_notifier) override { inner->visibility_notifier_initialize(p_notifier); }
	void visibility_notifier_free(RID p_notifier) override { inner->visibility_notifier_free(p_notifier); }
	void visibility_notifier_set_aabb(RID p_notifier, const AABB &p_aabb) override { inner->visibility_notifier_set_aabb(p_notifier, p_aabb); }
	void visibility_notifier_set_callbacks(RID p_notifier, const Callable &p_enter, const Callable &p_exit) override { inner->visibility_notifier_set_callbacks(p_notifier, p_enter, p_exit); }
	AABB visibility_notifier_get_aabb(RID p_notifier) const override { return inner->visibility_notifier_get_aabb(p_notifier); }
	void visibility_notifier_call(RID p_notifier, bool p_enter, bool p_deferred) override { inner->visibility_notifier_call(p_notifier, p_enter, p_deferred); }
	void capture_timestamps_begin() override { inner->capture_timestamps_begin(); }
	void capture_timestamp(const String &p_name) override { inner->capture_timestamp(p_name); }
	uint32_t get_captured_timestamps_count() const override { return inner->get_captured_timestamps_count(); }
	uint64_t get_captured_timestamps_frame() const override { return inner->get_captured_timestamps_frame(); }
	uint64_t get_captured_timestamp_gpu_time(uint32_t p_index) const override { return inner->get_captured_timestamp_gpu_time(p_index); }
	uint64_t get_captured_timestamp_cpu_time(uint32_t p_index) const override { return inner->get_captured_timestamp_cpu_time(p_index); }
	String get_captured_timestamp_name(uint32_t p_index) const override { return inner->get_captured_timestamp_name(p_index); }
	void update_dirty_resources() override { inner->update_dirty_resources(); }
	void set_debug_generate_wireframes(bool p_generate) override { inner->set_debug_generate_wireframes(p_generate); }
	bool has_os_feature(const String &p_feature) const override { return inner->has_os_feature(p_feature); }
	void update_memory_info() override { inner->update_memory_info(); }
	uint64_t get_rendering_info(RS::RenderingInfo p_info) override { return inner->get_rendering_info(p_info); }
	String get_video_adapter_name() const override { return inner->get_video_adapter_name(); }
	String get_video_adapter_vendor() const override { return inner->get_video_adapter_vendor(); }
	RenderingDevice::DeviceType get_video_adapter_type() const override { return inner->get_video_adapter_type(); }
	String get_video_adapter_api_version() const override { return inner->get_video_adapter_api_version(); }
	Size2i get_maximum_viewport_size() const override { return inner->get_maximum_viewport_size(); }
	uint32_t get_maximum_shader_varyings() const override { return inner->get_maximum_shader_varyings(); }
	uint64_t get_maximum_uniform_buffer_size() const override { return inner->get_maximum_uniform_buffer_size(); }
};

// Creates the storage and installs the witness; undoes both on destruction.
// Declare it before any node so the nodes are deleted while it is installed.
struct StorageRoutingFixture {
	RendererRD::GaussianSplatStorage *storage = nullptr;
	GaussianFreeWitness witness;
	RendererUtilities *previous_utilities = nullptr;

	// Returns an empty string on success, otherwise why it could not install.
	String install() {
		if (!RSG::scene || !RSG::utilities) {
			return "RenderingServer globals missing (the [SceneTree] harness must create RenderingServerDefault)";
		}
		if (RendererRD::GaussianSplatStorage::get_singleton() != nullptr) {
			return "a GaussianSplatStorage already exists; this test expects the headless dummy rasterizer";
		}
		storage = memnew(RendererRD::GaussianSplatStorage);
		witness.inner = RSG::utilities;
		witness.storage = storage;
		previous_utilities = RSG::utilities;
		RSG::utilities = &witness;
		return String();
	}

	~StorageRoutingFixture() {
		if (previous_utilities) {
			RSG::utilities = previous_utilities;
		}
		if (storage) {
			memdelete(storage);
		}
	}
};

} // namespace TestGaussianStorageRenderThreadRouting

#endif // GS_TEST_STORAGE_FIXTURE_H
