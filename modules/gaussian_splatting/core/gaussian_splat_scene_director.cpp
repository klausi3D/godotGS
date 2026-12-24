#include "gaussian_splat_scene_director.h"
#include "scene_director_world_registry.h"

#include "../renderer/gaussian_splat_renderer.h"
#include "gs_low_pass_compensation.h"
#include "gs_project_settings.h"
#include "core/config/project_settings.h"
#include "core/object/callable_method_pointer.h"
#include "core/error/error_macros.h"
#include "core/math/math_funcs.h"
#include "../logger/gs_logger.h"
#include "../logger/gs_debug_trace.h"
#include "gaussian_splat_manager.h"
#include "gaussian_splat_ray_query.h"
#include "gaussian_splat_ray_world_cache.h"
#include "../renderer/gaussian_gpu_layout.h"
#include "../renderer/gs_wind_bounds.h"
#include "../renderer/hlod_world_placement.h"
#include "../renderer/splat_identity.h"
#include "gs_chunk_constants.h"
#include <algorithm>
#include "../renderer/render_debug_state_orchestrator.h"
#include "../resources/color_grading_resource.h"
#include "scene/3d/node_3d.h"
#include "scene/main/node.h"
#include "scene/main/scene_tree.h"
#include "servers/rendering_server.h"
#include "core/os/os.h"

#include <cstring>
#include <utility>

static bool _is_scene_director_log_enabled() {
	// Canonical gate: all_debug || frame || data, honoring GS_SILENCE_LOGS.
	return gs::settings::is_any_debug_log_enabled();
}

static void _bump_instance_generation(uint64_t &r_generation) {
	r_generation++;
	if (r_generation == 0) {
		r_generation = 1;
	}
}

static void _bump_instance_asset_generation(uint64_t &r_generation) {
	r_generation++;
	if (r_generation == 0) {
		r_generation = 1;
	}
}

static bool _dict_get_bool(const Dictionary &p_dict, const StringName &p_key, bool p_default) {
	if (!p_dict.has(p_key)) {
		return p_default;
	}
	const Variant value = p_dict[p_key];
	if (value.get_type() == Variant::BOOL) {
		return (bool)value;
	}
	if (value.get_type() == Variant::INT) {
		return int64_t(value) != 0;
	}
	return p_default;
}

static int _dict_get_int(const Dictionary &p_dict, const StringName &p_key, int p_default) {
	if (!p_dict.has(p_key)) {
		return p_default;
	}
	const Variant value = p_dict[p_key];
	if (value.get_type() == Variant::FLOAT) {
		return int((double)value);
	}
	return int(value);
}

static float _dict_get_float(const Dictionary &p_dict, const StringName &p_key, float p_default) {
	if (!p_dict.has(p_key)) {
		return p_default;
	}
	const Variant value = p_dict[p_key];
	if (value.get_type() == Variant::INT) {
		return (float)int64_t(value);
	}
	return (float)(double)value;
}

static String _dict_get_string(const Dictionary &p_dict, const StringName &p_key, const String &p_default = String()) {
	if (!p_dict.has(p_key)) {
		return p_default;
	}
	return String(p_dict[p_key]);
}

static Dictionary _dict_get_dictionary(const Dictionary &p_dict, const StringName &p_key) {
	if (!p_dict.has(p_key)) {
		return Dictionary();
	}
	const Variant value = p_dict[p_key];
	return value.get_type() == Variant::DICTIONARY ? Dictionary(value) : Dictionary();
}

static const StringName &WORLD_OVERRIDE_LOD_ENABLED() { static const StringName s("lod_enabled"); return s; }
static const StringName &WORLD_OVERRIDE_LOD_BIAS() { static const StringName s("lod_bias"); return s; }
static const StringName &WORLD_OVERRIDE_LOD_MAX_DISTANCE() { static const StringName s("lod_max_distance"); return s; }
static const StringName &WORLD_OVERRIDE_MAX_SPLATS() { static const StringName s("max_splats"); return s; }
static const StringName &WORLD_OVERRIDE_FRUSTUM_CULLING() { static const StringName s("frustum_culling"); return s; }
static const StringName &WORLD_OVERRIDE_ASYNC_UPLOAD_ENABLED() { static const StringName s("async_upload_enabled"); return s; }
static const StringName &WORLD_OVERRIDE_OPACITY_MULTIPLIER() { static const StringName s("opacity_multiplier"); return s; }
static const StringName &WORLD_OVERRIDE_STREAMING() { static const StringName s("streaming"); return s; }
static const StringName &WORLD_STREAMING_OVERRIDE_PREFETCH() { static const StringName s("override_prefetch"); return s; }
static const StringName &WORLD_STREAMING_PREDICTIVE_PREFETCH_ENABLED() { static const StringName s("predictive_prefetch_enabled"); return s; }
static const StringName &WORLD_STREAMING_PREFETCH_LOOKAHEAD_DISTANCE() { static const StringName s("prefetch_lookahead_distance"); return s; }
static const StringName &WORLD_STREAMING_OVERRIDE_VRAM_BUDGET() { static const StringName s("override_vram_budget"); return s; }
static const StringName &WORLD_STREAMING_VRAM_BUDGET_MB() { static const StringName s("vram_budget_mb"); return s; }
static const StringName &WORLD_STREAMING_VRAM_MIN_CHUNKS() { static const StringName s("vram_min_chunks"); return s; }
static const StringName &WORLD_STREAMING_VRAM_MAX_CHUNKS() { static const StringName s("vram_max_chunks"); return s; }
static const StringName &WORLD_STREAMING_OVERRIDE_IO_SOURCE() { static const StringName s("override_io_source"); return s; }
static const StringName &EFFECTOR_ENABLED_PROPERTY() { static const StringName s("enabled"); return s; }
static const StringName &EFFECTOR_RADIUS_PROPERTY() { static const StringName s("radius"); return s; }
static const StringName &EFFECTOR_STRENGTH_PROPERTY() { static const StringName s("strength"); return s; }
static const StringName &EFFECTOR_FALLOFF_PROPERTY() { static const StringName s("falloff"); return s; }
static const StringName &EFFECTOR_FREQUENCY_PROPERTY() { static const StringName s("frequency"); return s; }
static const StringName &EFFECTOR_AFFECT_POSITION_PROPERTY() { static const StringName s("affect_position"); return s; }
static const StringName &EFFECTOR_AFFECT_OPACITY_PROPERTY() { static const StringName s("affect_opacity"); return s; }
static const StringName &EFFECTOR_OPACITY_STRENGTH_PROPERTY() { static const StringName s("opacity_strength"); return s; }
static const StringName &EFFECTOR_LAYER_MASK_PROPERTY() { static const StringName s("layer_mask"); return s; }
static const StringName &EFFECTOR_SCOPE_MODE_PROPERTY() { static const StringName s("scope_mode"); return s; }
static const StringName &EFFECTOR_SCOPE_ROOT_PROPERTY() { static const StringName s("scope_root"); return s; }
static const StringName &EFFECTOR_PRIORITY_PROPERTY() { static const StringName s("priority"); return s; }

static float _sanitize_finite_float(float p_value, float p_default, const String &p_context, const char *p_field) {
	if (Math::is_finite(p_value)) {
		return p_value;
	}
	WARN_PRINT(vformat("[GaussianSplatSceneDirector] Non-finite %s for %s; using %.3f.", p_field, p_context, p_default));
	return p_default;
}

static float _sanitize_non_negative_float(float p_value, float p_default, const String &p_context, const char *p_field) {
	const float value = _sanitize_finite_float(p_value, p_default, p_context, p_field);
	if (value < 0.0f) {
		WARN_PRINT(vformat("[GaussianSplatSceneDirector] Negative %s for %s; clamping to 0.", p_field, p_context));
		return 0.0f;
	}
	return value;
}

static float _sanitize_min_float(float p_value, float p_default, float p_min, const String &p_context, const char *p_field) {
	const float value = _sanitize_finite_float(p_value, p_default, p_context, p_field);
	if (value < p_min) {
		WARN_PRINT(vformat("[GaussianSplatSceneDirector] %s for %s below %.3f; clamping.", p_field, p_context, p_min));
		return p_min;
	}
	return value;
}

static float _encode_u32_as_float_bits(uint32_t p_value) {
	float encoded = 0.0f;
	static_assert(sizeof(encoded) == sizeof(p_value), "Expected float/u32 bit widths to match");
	memcpy(&encoded, &p_value, sizeof(encoded));
	return encoded;
}

GaussianSplatRenderer::WorldSubmissionContract GaussianSplatSceneDirector::SubmissionStore::build_contract(
		const GaussianSplatRenderer::WorldSubmissionRuntimeStateSnapshot &p_renderer_state,
		const WorldSubmissionRecord &p_record) {
	GaussianSplatRenderer::WorldSubmissionContract contract;
	contract.gaussian_data = p_record.gaussian_data;
	contract.payload_source = p_record.payload_source;
	contract.static_chunks = p_record.static_chunks;
	contract.hlod_snapshot = p_record.hlod_snapshot;
	contract.hlod_reason = p_record.hlod_reason;
	contract.hlod_tau_px = p_record.hlod_tau_px;
	contract.hlod_owner_key = uint64_t(p_record.owner_id);
	contract.hlod_world_key = p_record.hlod_world_key;
	contract.debug_label = _dict_get_string(p_record.metadata, StringName("world_path"));
	contract.has_desired_residency_hint = p_record.has_desired_residency_hint;
	contract.desired_residency_hint = p_record.desired_residency_hint;

	const Dictionary &overrides = p_record.desired_renderer_overrides;
	contract.lod_enabled = _dict_get_bool(overrides, WORLD_OVERRIDE_LOD_ENABLED(), p_renderer_state.lod_enabled);
	contract.lod_bias = _dict_get_float(overrides, WORLD_OVERRIDE_LOD_BIAS(), p_renderer_state.lod_bias);
	contract.lod_max_distance = _dict_get_float(overrides, WORLD_OVERRIDE_LOD_MAX_DISTANCE(), p_renderer_state.lod_max_distance);
	contract.frustum_culling = _dict_get_bool(overrides, WORLD_OVERRIDE_FRUSTUM_CULLING(), p_renderer_state.frustum_culling);
	contract.async_upload_enabled = _dict_get_bool(overrides, WORLD_OVERRIDE_ASYNC_UPLOAD_ENABLED(), p_renderer_state.async_upload_enabled);
	contract.opacity_multiplier = _dict_get_float(overrides, WORLD_OVERRIDE_OPACITY_MULTIPLIER(), p_renderer_state.opacity_multiplier);
	contract.streaming_overrides = p_renderer_state.streaming_overrides;

	if (overrides.has(WORLD_OVERRIDE_STREAMING())) {
		const Dictionary streaming_dict = _dict_get_dictionary(overrides, WORLD_OVERRIDE_STREAMING());
		contract.streaming_overrides.override_prefetch =
				_dict_get_bool(streaming_dict, WORLD_STREAMING_OVERRIDE_PREFETCH(), contract.streaming_overrides.override_prefetch);
		contract.streaming_overrides.predictive_prefetch_enabled =
				_dict_get_bool(streaming_dict, WORLD_STREAMING_PREDICTIVE_PREFETCH_ENABLED(),
						contract.streaming_overrides.predictive_prefetch_enabled);
		contract.streaming_overrides.prefetch_lookahead_distance =
				_dict_get_float(streaming_dict, WORLD_STREAMING_PREFETCH_LOOKAHEAD_DISTANCE(),
						contract.streaming_overrides.prefetch_lookahead_distance);
		contract.streaming_overrides.override_vram_budget =
				_dict_get_bool(streaming_dict, WORLD_STREAMING_OVERRIDE_VRAM_BUDGET(),
						contract.streaming_overrides.override_vram_budget);
		contract.streaming_overrides.vram_budget_config.budget_mb =
				MAX(0, _dict_get_int(streaming_dict, WORLD_STREAMING_VRAM_BUDGET_MB(),
						int(contract.streaming_overrides.vram_budget_config.budget_mb)));
		contract.streaming_overrides.vram_budget_config.min_chunks =
				MAX(0, _dict_get_int(streaming_dict, WORLD_STREAMING_VRAM_MIN_CHUNKS(),
						int(contract.streaming_overrides.vram_budget_config.min_chunks)));
		contract.streaming_overrides.vram_budget_config.max_chunks =
				MAX(0, _dict_get_int(streaming_dict, WORLD_STREAMING_VRAM_MAX_CHUNKS(),
						int(contract.streaming_overrides.vram_budget_config.max_chunks)));
		contract.streaming_overrides.override_io_source =
				_dict_get_bool(streaming_dict, WORLD_STREAMING_OVERRIDE_IO_SOURCE(),
						contract.streaming_overrides.override_io_source);
		if (contract.streaming_overrides.override_vram_budget) {
			contract.streaming_overrides.vram_budget_config.min_chunks =
					MIN(contract.streaming_overrides.vram_budget_config.min_chunks,
							contract.streaming_overrides.vram_budget_config.max_chunks);
		}
	}

	const uint32_t data_count = p_record.gaussian_data.is_valid() ? p_record.gaussian_data->get_count() : 0;
	const int baseline_max_splats = MAX(1, p_renderer_state.max_splats);
	const int requested_max_splats = _dict_get_int(overrides, WORLD_OVERRIDE_MAX_SPLATS(), baseline_max_splats);
	int effective_max_splats = requested_max_splats;
	if (effective_max_splats <= 0) {
		effective_max_splats = data_count > 0 ? int(data_count) : baseline_max_splats;
	}
	// The view's cap before the clamp (PR1b): the clamp bounds what the WORLD can draw, but node instances drawn on the
	// world's HLOD route reserve from the view's cap, not from the world's own splat count.
	contract.view_max_splats = MAX(1, requested_max_splats > 0 ? requested_max_splats : baseline_max_splats);
	if (data_count > 0) {
		effective_max_splats = MIN(effective_max_splats, int(data_count));
	}
	contract.max_splats = MAX(1, effective_max_splats);
	return contract;
}

GaussianSplatSceneDirector *GaussianSplatSceneDirector::singleton = nullptr;

// #611: see the declaration in the header for what a non-zero value means.
SafeNumeric<uint64_t> GaussianSplatSceneDirector::renderer_contract_lock_violations{ 0 };

uint64_t GaussianSplatSceneDirector::get_renderer_contract_lock_violation_count() {
	return renderer_contract_lock_violations.get();
}

void GaussianSplatSceneDirector::reset_renderer_contract_lock_violation_count() {
	renderer_contract_lock_violations.set(0);
}

void GaussianSplatSceneDirector::_report_renderer_contract_lock_violation(const char *p_site) const {
	if (!GaussianSplatting::report_lock_held_at_boundary(world_mutex, renderer_contract_lock_violations)) {
		return;
	}
	// Reported, not aborted: the one remaining known violation is
	// submit_world_submission's apply, whose result gates a commit/reject
	// decision that a fail-fast return would silently turn into a rejection on
	// every live-render-thread submission. See #611 (PR B).
	ERR_PRINT_ONCE(vformat(
			"[GaussianSplatSceneDirector] #611: %s entered while this thread holds world_mutex. "
			"The blocking render-thread dispatch it performs can stall for the full dispatch "
			"timeout because the render thread may be waiting for world_mutex. Queue the work "
			"on DeferredRendererWork instead.",
			String(p_site)));
}

void GaussianSplatSceneDirector::DeferredRendererWork::queue_apply(const Ref<GaussianSplatRenderer> &p_renderer,
		const GaussianSplatRenderer::WorldSubmissionContract &p_contract) {
	if (p_renderer.is_null()) {
		return;
	}
	Entry entry;
	entry.renderer = p_renderer;
	entry.contract = p_contract;
	entry.kind = Kind::APPLY;
	entries.push_back(entry);
}

void GaussianSplatSceneDirector::DeferredRendererWork::queue_restore(const Ref<GaussianSplatRenderer> &p_renderer,
		const GaussianSplatRenderer::WorldSubmissionRuntimeStateSnapshot &p_snapshot) {
	if (p_renderer.is_null()) {
		return;
	}
	Entry entry;
	entry.renderer = p_renderer;
	entry.restore_state = p_snapshot;
	entry.kind = Kind::RESTORE;
	entries.push_back(entry);
}

void GaussianSplatSceneDirector::DeferredRendererWork::queue_restore_first(const Ref<GaussianSplatRenderer> &p_renderer,
		const GaussianSplatRenderer::WorldSubmissionRuntimeStateSnapshot &p_snapshot) {
	if (p_renderer.is_null()) {
		return;
	}
	Entry entry;
	entry.renderer = p_renderer;
	entry.restore_state = p_snapshot;
	entry.kind = Kind::RESTORE;
	// Front-insert: see the contract in the header. The rollback has to precede a
	// stale apply queued by _get_or_create_world_for_scenario, or that apply would
	// be undone and the renderer left cleared while the director still holds the
	// previous record. LocalVector has no insert-at-front and the queue is at most
	// a couple of entries deep, so rebuild it -- same shape as queue_initialize.
	LocalVector<Entry> reordered;
	reordered.push_back(entry);
	for (Entry &existing : entries) {
		reordered.push_back(existing);
	}
	entries = std::move(reordered);
}

void GaussianSplatSceneDirector::DeferredRendererWork::queue_initialize(const Ref<GaussianSplatRenderer> &p_renderer) {
	if (p_renderer.is_null()) {
		return;
	}
	Entry entry;
	entry.renderer = p_renderer;
	entry.kind = Kind::INITIALIZE;
	// Front-insert, not push_back: see queue_initialize's contract in the header.
	// The inline call this replaces ran under the lock, i.e. ahead of any apply
	// _get_or_create_world_for_scenario had already queued for the same renderer.
	// LocalVector has no insert-at-front, and the queue is at most a couple of
	// entries deep, so rebuild it.
	LocalVector<Entry> reordered;
	reordered.push_back(entry);
	for (Entry &existing : entries) {
		reordered.push_back(existing);
	}
	entries = std::move(reordered);
}

GaussianSplatSceneDirector::DeferredRendererWork::Kind
GaussianSplatSceneDirector::DeferredRendererWork::get_entry_kind(uint32_t p_index) const {
	ERR_FAIL_COND_V(p_index >= entries.size(), Kind::APPLY);
	return entries[p_index].kind;
}

void GaussianSplatSceneDirector::DeferredRendererWork::cancel() {
	entries.clear();
}

void GaussianSplatSceneDirector::_initialize_world_renderer(SharedWorld &p_world, RendererContractWorkQueue *r_deferred_work) {
	if (p_world.renderer_owner.is_null()) {
		return;
	}
	// Guard first, boundary check second: when the renderer is already up (or an
	// initialization is already queued on the render thread) there is no dispatch
	// to invert, so reporting a violation here would be noise. This mirrors where
	// PR A placed the check in the other two boundary functions.
	const auto &resource_state = p_world.renderer_owner.ref()->get_resource_state();
	if (resource_state.gpu_resources_initialized || resource_state.gpu_initialization_pending) {
		return;
	}
	if (r_deferred_work) {
		r_deferred_work->queue_initialize(p_world.renderer_owner.ref());
		return;
	}
	// No queue supplied: keep the historical inline behaviour rather than
	// silently skipping the initialization, and report the inversion so the
	// counter sees this route instead of under-reporting it.
	_report_renderer_contract_lock_violation("GaussianSplatSceneDirector::_initialize_world_renderer");
	p_world.renderer_owner.ref()->initialize();
}

void GaussianSplatSceneDirector::DeferredRendererWork::flush() {
	if (entries.is_empty()) {
		return;
	}
	// Move first: an entry's own destructor (dropping the last renderer Ref) must
	// not run against a queue that is still being iterated.
	LocalVector<Entry> pending = std::move(entries);
	entries.clear();
	rest_render_thread();
	for (Entry &entry : pending) {
		GaussianSplatRenderer *renderer = entry.renderer.ptr();
		if (!renderer) {
			continue;
		}
		if (entry.kind == Kind::INITIALIZE) {
			// Re-evaluate the guard here rather than trusting the decision made
			// under the lock: the check and the call were atomic inline, and
			// deferring split them apart. Skipping is the correct outcome when
			// something initialized this renderer in the gap -- that is what the
			// guard is for -- so a skip is deliberately NOT counted as dispatched.
			const auto &resource_state = renderer->get_resource_state();
			if (resource_state.gpu_resources_initialized || resource_state.gpu_initialization_pending) {
				continue;
			}
			dispatched_entry_count++;
			renderer->initialize();
			continue;
		}
		dispatched_entry_count++;
		if (entry.kind == Kind::RESTORE) {
			// Mirrors _restore_world_submission_renderer exactly.
			if (!entry.restore_state.valid) {
				renderer->clear_world_submission_contract();
				continue;
			}
			const Error err = renderer->restore_world_submission_runtime_state(entry.restore_state);
			if (err != OK) {
				GS_LOG_RENDERER_ERROR(vformat("[GaussianSplatSceneDirector] Failed to restore world submission renderer state (err=%d).", err));
			}
			continue;
		}
		// Mirrors _apply_world_submission_to_renderer's error path exactly; the
		// callers this queue replaces all discarded the boolean result.
		const Error err = renderer->apply_world_submission_contract(entry.contract);
		if (err != OK) {
			GS_LOG_RENDERER_ERROR(vformat("[GaussianSplatSceneDirector] Failed to apply world submission contract (err=%d).", err));
		}
	}
}

GaussianSplatSceneDirector *GaussianSplatSceneDirector::get_singleton() {
    return singleton;
}

bool GaussianSplatSceneDirector::set_world_origin(const gs_world_frame::PreciseCoord &p_origin) {
    MutexLock lock(world_origin_mutex);
    return world_origin.set_origin(p_origin);
}

bool GaussianSplatSceneDirector::shift_world_origin_by(const double p_delta[3]) {
    MutexLock lock(world_origin_mutex);
    return world_origin.shift_origin_by(p_delta);
}

void GaussianSplatSceneDirector::get_world_origin(gs_world_frame::PreciseCoord &r_origin, uint64_t &r_revision) const {
    MutexLock lock(world_origin_mutex);
    const bool drawn = drawn_origin_valid && _is_drawing_thread();
    r_origin = drawn ? drawn_origin : world_origin.get_origin();
    r_revision = drawn ? drawn_origin_revision : world_origin.get_revision();
}

uint64_t GaussianSplatSceneDirector::get_world_origin_revision() const {
    MutexLock lock(world_origin_mutex);
    return drawn_origin_valid && _is_drawing_thread() ? drawn_origin_revision : world_origin.get_revision();
}

void GaussianSplatSceneDirector::add_world_origin_hook(gs_world_frame::OriginShiftHook *p_hook) {
    MutexLock lock(world_origin_mutex);
    world_origin.add_hook(p_hook);
}

void GaussianSplatSceneDirector::remove_world_origin_hook(gs_world_frame::OriginShiftHook *p_hook) {
    MutexLock lock(world_origin_mutex);
    world_origin.remove_hook(p_hook);
}

GaussianSplatSceneDirector::GaussianSplatSceneDirector() {
    if (!singleton) {
        singleton = this;
    }
    ray_world_cache = memnew(GaussianSplatRayWorldCache);
    _ensure_deformation_pre_draw_connected();
    static bool on_idle = false; // The callbacks belong to the class and cannot be removed.
    if (!on_idle) {
        on_idle = true;
        SceneTree::add_idle_callback(&GaussianSplatSceneDirector::on_scene_processed);
    }
}

void GaussianSplatSceneDirector::_ensure_deformation_pre_draw_connected() {
    if (RenderingServer *rs = RenderingServer::get_singleton()) {
        const Callable callback = callable_mp(this, &GaussianSplatSceneDirector::_on_deformation_frame_pre_draw);
        if (!rs->is_connected(SNAME("frame_pre_draw"), callback)) { rs->connect(SNAME("frame_pre_draw"), callback); }
        if (!rs->is_connected(SNAME("frame_pre_draw"), callable_mp(this, &GaussianSplatSceneDirector::_publish_drawn_state))) { _connect_publish_last(); }
    }
}

bool GaussianSplatSceneDirector::_is_drawing_thread() {
    const RenderingServer *rs = RenderingServer::get_singleton();
    return rs && !Thread::is_main_thread() && const_cast<RenderingServer *>(rs)->is_on_render_thread();
}

// Main thread. In which process frame the render thread was last known to rest, and in which one a drawn state was last
// published. draw() queues its frame after that publication, and nothing tells when: from then on, until the next process
// frame, the thread may be drawing, whoever asks. A receiver of frame_pre_draw that runs after the publication asks, too.
static uint64_t rested_in_frame = UINT64_MAX;
static uint64_t published_in_frame = UINT64_MAX;
#ifdef TESTS_ENABLED
// How often, and how long, the main thread waited for the frame before because a renderer's own state changed. Not the
// publication: the main loop has just waited there itself (Main::iteration() calls sync() before draw()).
static uint64_t change_waits = 0;
static uint64_t change_wait_usec = 0;
static uint64_t publications = 0; // And what the publications cost, and the wait before each of them.
static uint64_t publication_usec = 0;
static uint64_t publication_wait_usec = 0;
static const String &drawn_state_test() { // "1" compares at every publication; that and "count" print the waits at the end.
    static const String test = OS::get_singleton()->get_environment("GODOTGS_TEST_VERIFY_DRAWN_STATE");
    return test;
}
#endif

void GaussianSplatSceneDirector::rest_render_thread() {
    if (singleton) { singleton->_report_renderer_contract_lock_violation("rest_render_thread"); } // Counted in every mode.
    RenderingServer *rs = RenderingServer::get_singleton();
    if (!rs || !Thread::is_main_thread() || rs->is_on_render_thread()) { return; }
    const uint64_t frame = Engine::get_singleton()->get_process_frames();
    if (rested_in_frame == frame && published_in_frame != frame) { return; }
#ifdef TESTS_ENABLED
    const uint64_t begin = OS::get_singleton()->get_ticks_usec();
#endif
    RenderingServer::get_singleton()->sync();
    rested_in_frame = frame;
#ifdef TESTS_ENABLED
    ++change_waits;
    change_wait_usec += OS::get_singleton()->get_ticks_usec() - begin;
#endif
}

#ifdef TESTS_ENABLED
uint64_t GaussianSplatSceneDirector::test_waits_for_render_thread() { return change_waits; }
#endif

void GaussianSplatSceneDirector::on_scene_processed() {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (rs && !rs->is_on_render_thread()) { keep_publication_last(); }
}

void GaussianSplatSceneDirector::keep_publication_last() {
    if (singleton && RenderingServer::get_singleton()) { singleton->_connect_publish_last(); }
}

void GaussianSplatSceneDirector::_connect_publish_last() {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (!rs) { return; }
    const Callable callback = callable_mp(this, &GaussianSplatSceneDirector::_publish_drawn_state);
    if (rs->is_connected(SNAME("frame_pre_draw"), callback)) { rs->disconnect(SNAME("frame_pre_draw"), callback); }
    rs->connect(SNAME("frame_pre_draw"), callback); // Receivers are called in the order in which they connected.
}

#ifdef TESTS_ENABLED
// The stores note their own changes. This compares what the render thread would build with what the main thread would, row by
// row, so a change that nobody noted is found in any scene, not only in the one that moves the right thing.
void GaussianSplatSceneDirector::_verify_drawn_state(const SharedWorld &p_world, const SharedWorld &p_drawn) {
    static uint64_t compared = 0;
    LocalVector<SphereEffectorSelection> payload, drawn_payload;
    _build_sorted_sphere_effector_payload(p_world, payload);
    _build_sorted_sphere_effector_payload(p_drawn, drawn_payload);
    String what;
    if (payload.size() != drawn_payload.size()) { what = "effectors"; }
    for (uint32_t i = 0; what.is_empty() && i < payload.size(); ++i) {
        const SphereEffectorSelection &a = payload[i], &b = drawn_payload[i];
        if (a.effector_id != b.effector_id || a.transform != b.transform || a.radius != b.radius || a.strength != b.strength ||
                a.falloff != b.falloff || a.frequency != b.frequency || a.opacity_strength != b.opacity_strength ||
                a.target_opacity != b.target_opacity || a.layer_mask != b.layer_mask || a.scope_root_id != b.scope_root_id ||
                a.affect_position != b.affect_position || a.affect_opacity != b.affect_opacity) { what = "effector"; }
    }
    const LocalVector<InstanceRecord> &live = p_world.instance_store.records(), &drawn = p_drawn.instance_store.records();
    if (live.size() != drawn.size()) { what = "number of objects"; }
    for (uint32_t i = 0; what.is_empty() && i < live.size(); ++i) {
        InstanceDataGPU row, drawn_row;
        _fill_instance_row(live[i], payload, row);
        _fill_instance_row(drawn[i], drawn_payload, drawn_row);
        drawn_row.lod[0] = row.lod[0]; // The render thread's own.
        LocalVector<RegionOverrideGPU> regions;
        if (live[i].region_overrides.is_valid()) { live[i].region_overrides->snapshot(regions); }
        const InstanceGradingGPU grading = _grading_of(&p_world, &live[i], Ref<ColorGradingResource>());
        if (memcmp(&row, &drawn_row, sizeof(row)) != 0) { what = "row"; }
        if (live[i].node_id != drawn[i].node_id || live[i].asset_id != drawn[i].asset_id || live[i].visible != drawn[i].visible ||
                live[i].frustum_culled != drawn[i].frustum_culled || live[i].casts_shadow != drawn[i].casts_shadow ||
                live[i].sort_identity_refusal != drawn[i].sort_identity_refusal) { what = "record"; }
        if (live[i].color_grading.is_valid() && memcmp(&grading, &drawn[i].drawn_grading, sizeof(grading)) != 0) { what = "colour"; }
        if (regions.size() != drawn[i].drawn_regions.size() ||
                (!regions.is_empty() && memcmp(regions.ptr(), drawn[i].drawn_regions.ptr(), regions.size() * sizeof(RegionOverrideGPU)) != 0)) { what = "regions"; }
        ++compared;
    }
    if (p_world.instance_store.asset_count() != p_drawn.instance_store.asset_count()) { what = "assets"; }
    for (const KeyValue<uint64_t, AssetRecord> &E : p_world.instance_store.assets()) {
        const AssetRecord *asset = p_drawn.instance_store.find_asset(E.key);
        if (!asset || asset->data != E.value.data || asset->edited_version != E.value.edited_version) { what = "asset"; }
    }
    const WorldSubmissionRecord &record = p_world.submission_store.get_record(), &drawn_record = p_drawn.submission_store.get_record();
    if (record.active != drawn_record.active || record.owner_id != drawn_record.owner_id || record.transform != drawn_record.transform ||
            record.visible != drawn_record.visible || record.casts_shadow != drawn_record.casts_shadow ||
            record.hlod_snapshot != drawn_record.hlod_snapshot || record.wind_intensity != drawn_record.wind_intensity) { what = "world"; }
    if (!what.is_empty()) {
        ERR_PRINT("[DRAWN_STATE] differs from the scene: " + what);
        OS::get_singleton()->set_environment("GODOTGS_TEST_DRAWN_STATE_DIFFERS", what); // For a scene to check.
    }
    static uint64_t frames = 0;
    OS::get_singleton()->set_environment("GODOTGS_TEST_DRAWN_STATE_COMPARED", String::num_uint64(++frames));
    if (frames == 100) { print_line(vformat("[DRAWN_STATE] verified: %d publications, %d objects", frames, compared)); }
}
#endif

void GaussianSplatSceneDirector::_publish_world(SharedWorld &p_world, SharedWorld &r_drawn, const GaussianSplatRenderer *p_renderer, bool p_regions_changed) {
    const auto freeze = [](InstanceRecord &r_record, bool p_regions_known) {
        fill_instance_grading_entry(r_record.color_grading, r_record.drawn_grading);
        if (!p_regions_known) {
            r_record.drawn_regions.clear();
            if (r_record.region_overrides.is_valid()) { r_record.region_overrides->snapshot(r_record.drawn_regions); }
        }
    };
    if (!r_drawn.drawn || !p_world.instance_store.has_drawn_state()) { // One of the two is new: everything is a change.
        p_world.instance_store.note_all();
        p_world.sphere_effector_store.note_all();
        p_world.submission_store.note_all();
    }
    r_drawn.scenario = p_world.scenario;
    r_drawn.drawn = true;
    r_drawn.drawn_for = p_renderer;
    r_drawn.drawn_for_id = p_renderer ? p_renderer->get_instance_id() : ObjectID();
    p_world.instance_store.publish_to(r_drawn.instance_store, freeze);
    if (p_regions_changed) {
        for (InstanceRecord &record : r_drawn.instance_store.mutable_records()) { freeze(record, false); }
    }
    if (p_world.sphere_effector_store.refresh_scope_roots()) { p_world.sphere_effector_store.bump_generation(); }
    p_world.sphere_effector_store.publish_to(r_drawn.sphere_effector_store);
    if (p_world.submission_store.publish_to(r_drawn.submission_store) || p_regions_changed) {
        r_drawn.drawn_world_regions.clear();
        const Ref<GSRegionOverrideState> &regions = r_drawn.submission_store.get_record().region_overrides;
        if (regions.is_valid()) { regions->snapshot(r_drawn.drawn_world_regions); }
    }
    fill_instance_grading_entry(p_renderer ? p_renderer->get_color_grading() : Ref<ColorGradingResource>(), r_drawn.drawn_default_grading);
}

#ifdef TESTS_ENABLED
void GaussianSplatSceneDirector::test_publish_drawn_world(const RID &p_scenario) {
    GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
    SharedWorld *world = world_registry.find(p_scenario);
    if (!world) {
        drawn_worlds.erase(p_scenario);
        return;
    }
    const uint64_t region_changes = GSRegionOverrideState::changes();
    SharedWorld *drawn = drawn_worlds.find(p_scenario);
    if (!drawn) { drawn = drawn_worlds.insert(p_scenario, SharedWorld()); }
    _publish_world(*world, *drawn, world->renderer_owner.ptr(), region_changes != drawn_region_changes);
    drawn_region_changes = region_changes;
}

bool GaussianSplatSceneDirector::test_get_drawn_world(const RID &p_scenario, WorldSubmission *r_submission) const {
    GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
    const SharedWorld *drawn = drawn_worlds.find(p_scenario);
    if (!drawn || !drawn->submission_store.is_active()) { return false; }
    _copy_world_submission_record(*drawn, drawn->submission_store.get_record(), r_submission);
    return true;
}
Ref<GaussianData> GaussianSplatSceneDirector::test_get_drawn_asset(const RID &p_scenario, uint64_t p_asset_id) const {
    GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
    const SharedWorld *drawn = drawn_worlds.find(p_scenario);
    const AssetRecord *asset = drawn ? drawn->instance_store.find_asset(p_asset_id) : nullptr;
    return asset ? asset->data : Ref<GaussianData>();
}
void GaussianSplatSceneDirector::test_collect_live_regions(const RID &p_scenario, LocalVector<RegionOverrideGPU> &r_regions) const {
    GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
    r_regions.clear();
    const SharedWorld *world = world_registry.find(p_scenario);
    if (!world) { return; }
    for (const InstanceRecord &record : world->instance_store.records()) {
        LocalVector<RegionOverrideGPU> own;
        if (record.region_overrides.is_valid()) { record.region_overrides->snapshot(own); }
        for (const RegionOverrideGPU &entry : own) { r_regions.push_back(entry); }
    }
}
uint32_t GaussianSplatSceneDirector::test_changes_noted(const RID &p_scenario) const {
    GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
    const SharedWorld *world = world_registry.find(p_scenario);
    return world ? world->instance_store.get_changes_noted() : 0;
}
uint64_t GaussianSplatSceneDirector::test_build_drawn_rows(const RID &p_scenario, LocalVector<InstanceDataGPU> &r_rows, LocalVector<InstanceGradingGPU> &r_grading,
        LocalVector<uint64_t> &r_keys, LocalVector<SphereEffectorSelection> &r_effectors, LocalVector<RegionOverrideGPU> &r_regions) {
    GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
    LocalVector<uint64_t> asset_ids;
    const SharedWorld *drawn = drawn_worlds.find(p_scenario);
    if (!drawn) { return 0; }
    _build_hlod_instance_rows_locked(drawn, Ref<ColorGradingResource>(), r_rows, r_grading, asset_ids, r_keys, true);
    _build_sorted_sphere_effector_payload(*drawn, r_effectors);
    r_regions.clear();
    for (const InstanceRecord &record : drawn->instance_store.records()) {
        for (const RegionOverrideGPU &entry : record.drawn_regions) { r_regions.push_back(entry); }
    }
    return drawn->instance_store.get_records_published();
}
#endif

void GaussianSplatSceneDirector::_publish_drawn_state() {
    RenderingServer *rs = RenderingServer::get_singleton();
    if (!rs || rs->is_on_render_thread()) { return; } // The main thread draws: it reads the registry itself.
#ifdef TESTS_ENABLED
    const uint64_t wait_begin = OS::get_singleton()->get_ticks_usec();
#endif
    // Always: force_draw() and the editor's previews come here without the main loop's sync().
    RenderingServer::get_singleton()->sync();
#ifdef TESTS_ENABLED
    const uint64_t begin = OS::get_singleton()->get_ticks_usec();
    publication_wait_usec += begin - wait_begin;
#endif
    struct PendingSettings {
        Ref<GaussianSplatRenderer> renderer;
        GaussianSplatWorldSubmissionSettings settings;
        uint32_t values;
    };
    LocalVector<PendingSettings> settings;
    {
        GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
        const uint64_t region_changes = GSRegionOverrideState::changes();
        const bool regions_changed = region_changes != drawn_region_changes;
        drawn_region_changes = region_changes;
        for (KeyValue<RID, SharedWorld> &E : world_registry) {
            SharedWorld &world = E.value;
            const GaussianSplatRenderer *renderer = world.renderer_owner.ptr();
            if (!renderer) { continue; }
            SharedWorld *drawn = drawn_worlds.find(E.key);
            if (!drawn || drawn->drawn_for_id != renderer->get_instance_id()) { // Another world for the same scenario: nothing of the old one may stay.
                drawn_worlds.erase(E.key);
                drawn = drawn_worlds.insert(E.key, SharedWorld());
            }
            if (world.submission_store.get_record().settings_pending != 0) {
                WorldSubmissionRecord &record = world.submission_store.mutable_record();
                settings.push_back({ world.renderer_owner.ref(), SubmissionStore::build_contract(record.renderer_restore_state, record),
                        record.settings_pending });
                record.settings_pending = 0;
            }
            _publish_world(world, *drawn, renderer, regions_changed);
#ifdef TESTS_ENABLED
            if (drawn_state_test() == "1") { _verify_drawn_state(world, *drawn); }
#endif
        }
        LocalVector<RID> gone;
        for (const KeyValue<RID, SharedWorld> &E : drawn_worlds) {
            const SharedWorld *world = world_registry.find(E.key);
            if (!world || !world->renderer_owner.is_valid() || world->renderer_owner.ptr()->get_instance_id() != E.value.drawn_for_id) { gone.push_back(E.key); }
        }
        for (const RID &scenario : gone) { drawn_worlds.erase(scenario); }
    }
    for (const PendingSettings &entry : settings) { // The render thread rests.
        entry.renderer->apply_world_submission_settings(entry.settings, entry.values);
    }
    {
        MutexLock lock(world_origin_mutex);
        drawn_origin = world_origin.get_origin();
        drawn_origin_revision = world_origin.get_revision();
        drawn_origin_valid = true;
    }
    _connect_publish_last();
    // And again at the end of every SceneTree::process(), on_scene_processed(): a script can connect in every frame.
    published_in_frame = Engine::get_singleton()->get_process_frames();
#ifdef TESTS_ENABLED
    ++publications;
    publication_usec += OS::get_singleton()->get_ticks_usec() - begin;
#endif
}

GaussianSplatSceneDirector::~GaussianSplatSceneDirector() {
#ifdef TESTS_ENABLED
    if (!drawn_state_test().is_empty()) { print_line(vformat("[DRAWN_STATE] waits for a changed setting: %d, %d us; publications: %d, %d us, and %d us of waiting before them", change_waits, change_wait_usec, publications, publication_usec, publication_wait_usec)); }
#endif
    rest_render_thread();
    if (RenderingServer *rs = RenderingServer::get_singleton()) {
        const Callable callback = callable_mp(this, &GaussianSplatSceneDirector::_on_deformation_frame_pre_draw);
        if (rs->is_connected(SNAME("frame_pre_draw"), callback)) { rs->disconnect(SNAME("frame_pre_draw"), callback); }
        const Callable publish = callable_mp(this, &GaussianSplatSceneDirector::_publish_drawn_state);
        if (rs->is_connected(SNAME("frame_pre_draw"), publish)) { rs->disconnect(SNAME("frame_pre_draw"), publish); }
    }
    drawn_worlds.clear();
    // Release all SharedWorld entries so their Ref<GaussianSplatRenderer>
    // instances are unreferenced, allowing GPU resources (compute/shader
    // RIDs, buffers) to be freed.  Without this, each F6 runtime cycle
    // leaks an entire renderer's worth of GPU allocations.
    world_registry.clear();
    if (ray_index_cache) {
        memdelete(ray_index_cache);
        ray_index_cache = nullptr;
    }
    memdelete(ray_world_cache);
    ray_world_cache = nullptr;
    if (singleton == this) {
        singleton = nullptr;
    }
}

void GaussianSplatSceneDirector::_on_deformation_frame_pre_draw() {
    // RenderingServer emits this synchronously on the main thread, before its draw is queued. This is an invalidation
    // sequence owned by the director, not a rendering statistic, and its connection is removed before teardown.
    GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
    for (const Callable &callback : busy_worlds) { callback.call_deferred(); }
    busy_worlds.clear();
    ++deformation_pre_draw_epoch;
    if (deformation_pre_draw_epoch == 0) { ++deformation_pre_draw_epoch; }
}

void GaussianSplatSceneDirector::_bind_methods() {
    ClassDB::bind_method(D_METHOD("intersect_ray", "world_3d", "parameters", "result"), &GaussianSplatSceneDirector::intersect_ray);
    ClassDB::bind_method(D_METHOD("prepare_ray_query", "world_3d"), &GaussianSplatSceneDirector::prepare_ray_query);
    ClassDB::bind_method(D_METHOD("prepare_ray_query_region", "world_3d", "region"), &GaussianSplatSceneDirector::prepare_ray_query_region);
}

GaussianSplatSceneDirector::SharedWorld *GaussianSplatSceneDirector::_get_or_create_world_for_scenario(const RID &p_scenario, bool p_require_renderer,
		RendererContractWorkQueue *r_deferred_work) {
	if (!p_scenario.is_valid()) {
		return nullptr;
	}

	SharedWorld *entry = world_registry.find(p_scenario);
	if (!entry) {
		SharedWorld world;
		world.scenario = p_scenario;
		entry = world_registry.insert(p_scenario, world);
	}

	if (entry && p_require_renderer && !entry->renderer_owner.is_valid()) {
		GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
		RenderingDevice *device = manager ? manager->get_primary_rendering_device() : nullptr;
		if (!device) {
			static bool warned_missing_device = false;
			if (!warned_missing_device) {
				warned_missing_device = true;
				GS_LOG_RENDERER_ERROR(
						"[GaussianSplatSceneDirector] Unable to acquire primary RenderingDevice for shared renderer (scenario=" +
						String::num_uint64((uint64_t)p_scenario.get_id()) +
						"). Gaussian splat instances in this world will be collected but skipped because no renderer can be attached.");
			}
			return entry;
		}

		entry->renderer_owner.create(device);
		// Off-screen shadow casters (owner decision 34): GaussianSplatStorage matches a slot to the scenario being rendered
		// by its renderer. Set once, before any node names this renderer in a slot.
		entry->renderer_owner.ref()->set_shadow_scenario(p_scenario);
		if (_is_scene_director_log_enabled()) {
			GS_LOG_RENDERER_DEBUG("[SceneDirector] Created shared renderer (deferred initialization)");
		}
		if (entry->submission_store.is_active()) {
			const GaussianSplatRenderer::WorldSubmissionRuntimeStateSnapshot renderer_state =
					entry->renderer_owner.ref()->snapshot_world_submission_runtime_state();
			if (!entry->submission_store.get_record().renderer_restore_state.valid) {
				entry->submission_store.mutable_record().renderer_restore_state = renderer_state;
			}
			// #611: every caller of this function holds world_mutex, and the apply
			// below reaches a blocking render-thread dispatch. Its result was always
			// discarded here, so it can be split: build the contract now (pure
			// bookkeeping, needs the map entry) and dispatch it after the lock is
			// released. The queued entry holds its own renderer Ref, so it survives a
			// prune of this world in the meantime.
			if (r_deferred_work) {
				r_deferred_work->queue_apply(entry->renderer_owner.ref(),
						SubmissionStore::build_contract(entry->submission_store.get_record().renderer_restore_state,
								entry->submission_store.get_record()));
			} else {
				// No queue supplied: keep the historical inline behaviour rather than
				// silently skipping the apply. The boundary check inside will report
				// the inversion.
				_apply_world_submission_to_renderer(*entry, entry->submission_store.get_record(),
						entry->submission_store.get_record().renderer_restore_state);
			}
		}
	}

	return entry;
}

GaussianSplatSceneDirector::SharedWorld *GaussianSplatSceneDirector::_get_or_create_world(World3D *p_world, bool p_require_renderer,
		RendererContractWorkQueue *r_deferred_work) {
	ERR_FAIL_NULL_V(p_world, nullptr);
	return _get_or_create_world_for_scenario(p_world->get_scenario(), p_require_renderer, r_deferred_work);
}

GaussianSplatSceneDirector::SharedWorld *GaussianSplatSceneDirector::_get_world_for_instance(ObjectID p_node_id,
		RendererContractWorkQueue *r_deferred_work) {
	Object *obj = ObjectDB::get_instance(p_node_id);
	Node3D *node = Object::cast_to<Node3D>(obj);
	if (!node) {
		return nullptr;
	}
	if (!node->is_inside_world()) {
		return nullptr;
	}
	World3D *world = node->get_world_3d().ptr();
	if (!world) {
		return nullptr;
	}
	return _get_or_create_world(world, true, r_deferred_work);
}

// #1700: an update or an unregister acts only on an existing record, and a record lives in an existing SharedWorld, so
// these paths must never create one. _get_world_for_instance() did: a node freed inside the tree runs PREDELETE (which
// unregisters it and may prune its world) before EXIT_TREE, and EXIT_TREE then pushed its visibility through
// update_instance_params(). The lookup re-created the SharedWorld with a fresh renderer, found no record and returned,
// leaving an empty world and a renderer that no node and no prune would ever reach again. r_in_world reproduces when the
// old lookup returned a world (the caller's fallback to _find_world_for_instance() runs only when it did not).
GaussianSplatSceneDirector::SharedWorld *GaussianSplatSceneDirector::_existing_world_for_instance(ObjectID p_node_id, bool &r_in_world) {
	r_in_world = false;
	Node3D *node = Object::cast_to<Node3D>(ObjectDB::get_instance(p_node_id));
	if (!node || !node->is_inside_world()) {
		return nullptr;
	}
	const Ref<World3D> world = node->get_world_3d();
	if (world.is_null() || !world->get_scenario().is_valid()) {
		return nullptr;
	}
	r_in_world = true;
	return world_registry.find(world->get_scenario());
}

GaussianSplatSceneDirector::SharedWorld *GaussianSplatSceneDirector::_find_world_for_instance(ObjectID p_node_id) {
	for (KeyValue<RID, SharedWorld> &E : world_registry) {
		if (E.value.instance_store.has_instance(p_node_id)) {
			return &E.value;
		}
	}
	return nullptr;
}

GaussianSplatSceneDirector::SharedWorld *GaussianSplatSceneDirector::_get_world_for_effector(ObjectID p_effector_id) {
	Object *obj = ObjectDB::get_instance(p_effector_id);
	Node3D *node = Object::cast_to<Node3D>(obj);
	if (!node || !node->is_inside_world()) {
		return nullptr;
	}
	World3D *world = node->get_world_3d().ptr();
	if (!world) {
		return nullptr;
	}
	return _get_or_create_world(world, false);
}

GaussianSplatSceneDirector::SharedWorld *GaussianSplatSceneDirector::_find_world_for_effector(ObjectID p_effector_id) {
	for (KeyValue<RID, SharedWorld> &E : world_registry) {
		if (E.value.sphere_effector_store.has_effector(p_effector_id)) {
			return &E.value;
		}
	}
	return nullptr;
}

uint32_t GaussianSplatSceneDirector::_build_scene_effector_mask_for_record(const InstanceRecord &p_record,
		const LocalVector<SphereEffectorSelection> &p_payload) {
	if (p_payload.is_empty() || !p_record.scene_effectors_enabled || p_record.scene_effector_layer_mask == 0u) {
		return 0u;
	}
	if (p_record.scene_effector_scope_filter_present && !p_record.scene_effector_scope_filter_valid) {
		return 0u;
	}

	uint32_t mask = 0u;
	for (uint32_t i = 0; i < p_payload.size(); i++) {
		const SphereEffectorSelection &selection = p_payload[i];
		if ((selection.layer_mask & p_record.scene_effector_layer_mask) == 0u) {
			continue;
		}
		if (p_record.scene_effector_scope_filter_present) {
			if (selection.scope_root_id == ObjectID() || selection.scope_root_id != p_record.scene_effector_scope_root_id) {
				continue;
			}
		} else if (selection.scope_mode != SPHERE_EFFECTOR_SCOPE_WORLD) {
			// Implicit subtree containment: the effector carries its resolved
			// scope_root ObjectID (SCOPE_SUBTREE → effector's parent;
			// SCOPE_EXPLICIT_ROOT → the configured root). Check against the
			// cached ancestor chain on the record instead of walking the
			// live tree.
			if (selection.scope_root_id == ObjectID()) {
				continue;
			}
			bool in_scope = false;
			for (const ObjectID &ancestor_id : p_record.scene_tree_ancestor_ids) {
				if (ancestor_id == selection.scope_root_id) {
					in_scope = true;
					break;
				}
			}
			if (!in_scope) {
				continue;
			}
		}
		mask |= (1u << i);
	}
	return mask;
}

GaussianSplatSceneDirector::SharedWorld *GaussianSplatSceneDirector::_find_world_for_renderer(const GaussianSplatRenderer *p_renderer) {
	if (!p_renderer) {
		return nullptr;
	}
	if (_is_drawing_thread()) {
		for (KeyValue<RID, SharedWorld> &E : drawn_worlds) {
			if (E.value.drawn_for == p_renderer) {
				return &E.value;
			}
		}
		// Never published: the main thread waits for this call (a dispatch before the first frame), so its state stands still.
	}
	for (KeyValue<RID, SharedWorld> &E : world_registry) {
		if (E.value.renderer_owner.ptr() == p_renderer) {
			return &E.value;
		}
	}
	if (GaussianSplatting::debug_trace_is_enabled()) {
		GaussianSplatting::debug_trace_record_event("world_lookup",
				vformat("renderer=%d not found (worlds=%d)",
						(int64_t)(uintptr_t)p_renderer, (int)world_registry.size()),
				true);
	}
	return nullptr;
}

const GaussianSplatSceneDirector::SharedWorld *GaussianSplatSceneDirector::_find_world_for_renderer(const GaussianSplatRenderer *p_renderer) const {
	if (!p_renderer) {
		GaussianSplatting::debug_trace_record_event("world_lookup", "renderer=NULL", true);
		return nullptr;
	}
	if (_is_drawing_thread()) {
		for (const KeyValue<RID, SharedWorld> &E : drawn_worlds) {
			if (E.value.drawn_for == p_renderer) {
				return &E.value;
			}
		}
		// Never published: the main thread waits for this call (a dispatch before the first frame), so its state stands still.
	}
	for (const KeyValue<RID, SharedWorld> &E : world_registry) {
		if (E.value.renderer_owner.ptr() == p_renderer) {
			return &E.value;
		}
	}
	if (GaussianSplatting::debug_trace_is_enabled()) {
		GaussianSplatting::debug_trace_record_event("world_lookup",
				vformat("renderer=%d not found (worlds=%d)",
						(int64_t)(uintptr_t)p_renderer, (int)world_registry.size()),
				true);
	}
	return nullptr;
}

GaussianSplatSceneDirector::SharedWorld *GaussianSplatSceneDirector::_find_world_for_world_submission(ObjectID p_owner_id) {
	if (p_owner_id == ObjectID()) {
		return nullptr;
	}
	for (KeyValue<RID, SharedWorld> &E : world_registry) {
		if (E.value.submission_store.is_active() && E.value.submission_store.owner_id() == p_owner_id) {
			return &E.value;
		}
	}
	return nullptr;
}

const GaussianSplatSceneDirector::SharedWorld *GaussianSplatSceneDirector::_find_world_for_world_submission(ObjectID p_owner_id) const {
	if (p_owner_id == ObjectID()) {
		return nullptr;
	}
	for (const KeyValue<RID, SharedWorld> &E : world_registry) {
		if (E.value.submission_store.is_active() && E.value.submission_store.owner_id() == p_owner_id) {
			return &E.value;
		}
	}
	return nullptr;
}

bool GaussianSplatSceneDirector::InstanceStore::_populate_gaussian_data_from_asset(const Ref<GaussianSplatAsset> &p_asset, Ref<GaussianData> &r_data) {
	if (p_asset.is_null()) {
		return false;
	}

	if (p_asset->get_asset_type() == GaussianSplatAsset::ASSET_TYPE_DYNAMIC) {
		return p_asset->populate_gaussian_data(r_data);
	}

	Ref<GaussianData> shared_data = p_asset->get_gaussian_data();
	if (shared_data.is_null()) {
		return false;
	}
	r_data = shared_data;
	return true;
}

// #798 review round 4: drop a record's cached payload after a FAILED rebuild.
//
// retain_asset()/refresh_asset() used to `return false` straight out of the failed
// _populate_gaussian_data_from_asset() call, leaving `record->data` holding the
// PREVIOUS, still-valid GaussianData. Their sole caller, register_instance(), only
// early-returns on that false -- it neither retries nor unregisters -- so the record
// stayed in the store with its stale payload and every render-path builder kept
// consuming it. The asset then read splat_count == 0 while the renderer went on
// drawing the geometry the asset no longer had: exactly the divergence the
// payload_version bump added to populate_from_gaussian_data()'s failure branch was
// meant to end. That bump only makes the failure *reachable* here; without this
// eviction it does not make it *observable*, because the rebuild it triggers fails
// and the old data survives the failure untouched.
//
// Clearing the Ref is the whole fix: every consumer of an AssetRecord already treats
// `data.is_null()` as "skip this instance"
// (build_instance_buffer_for_renderer/_build_instance_grading_rows/
// _mix_instance_grading_seed/collect_instance_asset_registrations all share the same
// null check), so an evicted record drops out of the instance buffer, the grading rows
// and the asset registrations coherently and 1:1 -- no new shape is introduced.
//
// The version fields are deliberately NOT advanced to the payload that failed to
// build. Leaving them behind keeps the record honest ("what I cached was built for
// version X, and it is gone"), and the null `data` alone already defeats the
// short-circuit at the top of refresh_asset(), so the next retain/refresh retries the
// rebuild instead of concluding it is current.
void GaussianSplatSceneDirector::InstanceStore::_evict_asset_data(AssetRecord &r_record) {
	if (r_record.data.is_null()) {
		// Already evicted (or never built). Bumping here would emit a cache-invalidation
		// signal for a state change that did not happen.
		return;
	}
	r_record.data = Ref<GaussianData>();
	_bump_instance_generation(instance_generation);
	bump_asset_generation();
}

void GaussianSplatSceneDirector::InstanceStore::rebuild_sort_identity() {
    // Registration topology, including invisible and software-culled records.
    // The HLOD instance packer uses these same contiguous CHUNK_SIZE descriptors.
    LocalVector<uint32_t> order;
    uint32_t chunks = 1, local_splats = 1;
    for (uint32_t i = 0; i < instances.size(); ++i) {
        order.push_back(i);
        const AssetRecord *asset = find_asset(instances[i].asset_id);
        if (!asset || asset->data.is_null()) { continue; }
        const uint64_t count = uint64_t(MAX(0, asset->data->get_count()));
        chunks = MAX(chunks, uint32_t((count + gs_chunk::CHUNK_SIZE - 1u) / gs_chunk::CHUNK_SIZE));
        local_splats = MAX(local_splats, uint32_t(MIN<uint64_t>(count, gs_chunk::CHUNK_SIZE)));
    }
    if (order.size() > 1) {
        std::sort(order.ptr(), order.ptr() + order.size(), [&](uint32_t a, uint32_t b) { return instances[a].node_id < instances[b].node_id; });
    }
    static_assert(gs_chunk::CHUNK_SIZE == (1u << GS_INSTANCE_SORT_MAX_LOCAL_BITS), "Instance local tie width mismatch");
    const auto layout = gs_splat_identity::instance_layout(instances.size(), chunks, local_splats);
    const String reason = layout.refusal();
    for (uint32_t i = 0; i < order.size(); ++i) {
        auto &record = instances[order[i]];
        if (!reason.is_empty() && record.sort_identity_refusal != reason) {
            GS_LOG_WARN_DEFAULT(vformat("[GaussianSplatSceneDirector] instance=%s %s", String::num_uint64(uint64_t(record.node_id)), reason));
        }
        const uint32_t flags = reason.is_empty() ? gs_splat_identity::instance_sort_flags(i + 1u, layout, instances.size() == 1 && chunks == 1) : 0u;
        if (record.sort_identity_refusal != reason || record.sort_identity_flags != flags) { _note_change(order[i]); }
        record.sort_identity_refusal = reason;
        record.sort_identity_flags = flags;
    }
}

void GaussianSplatSceneDirector::InstanceStore::bump_generation() {
	_bump_instance_generation(instance_generation);
	if (drawn) { ++drawn_bumps; } // The render thread's LOD walk; see publish_to().
}

void GaussianSplatSceneDirector::InstanceStore::bump_generation_same_margin() {
	_bump_instance_generation(instance_generation);
	same_margin_bumps++;
}

void GaussianSplatSceneDirector::InstanceStore::bump_asset_generation() {
	_bump_instance_asset_generation(instance_asset_generation);
	_bump_instance_asset_generation(instance_canonical_asset_generation);
}

void GaussianSplatSceneDirector::InstanceStore::bump_canonical_asset_generation() {
	_bump_instance_asset_generation(instance_canonical_asset_generation);
}

void GaussianSplatSceneDirector::SphereEffectorStore::bump_generation() {
	_bump_instance_generation(sphere_effector_generation);
}

// #610 S7: the two renderer-Ref lifecycle mutations. Defined out-of-line (rather
// than inline in the header) so the header stays free of the memnew / <utility>
// dependencies, mirroring where the sibling stores keep their non-trivial bodies.
void GaussianSplatSceneDirector::RendererLifecycleOwner::create(RenderingDevice *p_device) {
	// A pure move of the former inline creation in _get_or_create_world_for_scenario;
	// the caller still owns the "renderer is absent" precondition and the device
	// acquisition. No GPU work happens here -- initialize() stays on the director's
	// instrumented _initialize_world_renderer.
	renderer = Ref<GaussianSplatRenderer>(memnew(GaussianSplatRenderer(p_device)));
}

int GaussianSplatSceneDirector::RendererLifecycleOwner::reference_count() const {
    return renderer.is_null() ? 0 : renderer->get_reference_count();
}

Ref<GaussianSplatRenderer> GaussianSplatSceneDirector::RendererLifecycleOwner::release() {
	// Hand the strong Ref to the caller by move, leaving the owner empty. Mirrors
	// `std::move(world->renderer)`; the caller is responsible for dropping it only
	// after world_mutex is released (#628).
	return std::move(renderer);
}

namespace {
static bool _asset_requests_full_fidelity_runtime(const Ref<GaussianSplatAsset> &p_asset);
}

bool GaussianSplatSceneDirector::InstanceStore::retain_asset(const Ref<GaussianSplatAsset> &p_asset, uint64_t p_asset_id) {
	assets_changed = true;
	if (p_asset.is_null()) {
		return false;
	}
	uint32_t edited_version = 0;
#ifdef TOOLS_ENABLED
	edited_version = p_asset->get_edited_version();
#endif
	// DATA-001: procedural repopulation bumps the asset's payload_version but NOT
	// edited_version (TOOLS-only, a compile-time 0 in exports), so gate the cached
	// GaussianData on payload_version too -- otherwise a re-populated DYNAMIC asset keeps
	// rendering its first payload.
	const uint32_t payload_version = p_asset->get_payload_version();
	AssetRecord *record = asset_records.getptr(p_asset_id);
	if (!record) {
		AssetRecord new_record;
		new_record.asset = p_asset;
		if (!_populate_gaussian_data_from_asset(p_asset, new_record.data)) {
			GS_LOG_WARN_DEFAULT("[GaussianSplatSceneDirector] Failed to build GaussianData from asset.");
			return false;
		}
		new_record.edited_version = edited_version;
		new_record.payload_version = payload_version;
		new_record.refcount = 1;
		new_record.full_fidelity = _asset_requests_full_fidelity_runtime(p_asset);
		asset_records.insert(p_asset_id, new_record);
		_bump_instance_generation(instance_generation);
		bump_asset_generation();
		return true;
	}

	record->asset = p_asset;
	record->full_fidelity = _asset_requests_full_fidelity_runtime(p_asset);
	if (record->data.is_null() || record->edited_version != edited_version || record->payload_version != payload_version) {
		Ref<GaussianData> refreshed_data;
		if (!_populate_gaussian_data_from_asset(p_asset, refreshed_data)) {
			GS_LOG_WARN_DEFAULT("[GaussianSplatSceneDirector] Failed to rebuild GaussianData from asset.");
			// #798 review round 4: a failed rebuild must EVICT, not preserve. See
			// _evict_asset_data() for why returning with the previous payload still
			// installed is the worse of the two outcomes.
			_evict_asset_data(*record);
			return false;
		}
		record->data = refreshed_data;
		record->edited_version = edited_version;
		record->payload_version = payload_version;
		_bump_instance_generation(instance_generation);
		bump_asset_generation();
	}
	record->refcount++;
	return true;
}

bool GaussianSplatSceneDirector::InstanceStore::refresh_asset(const Ref<GaussianSplatAsset> &p_asset, uint64_t p_asset_id) {
	assets_changed = true;
	if (p_asset.is_null()) {
		return false;
	}
	AssetRecord *record = asset_records.getptr(p_asset_id);
	if (!record) {
		return false;
	}
	record->full_fidelity = _asset_requests_full_fidelity_runtime(p_asset); // The metadata can change without a new version.
	uint32_t edited_version = 0;
#ifdef TOOLS_ENABLED
	edited_version = p_asset->get_edited_version();
#endif
	// DATA-001: also gate on payload_version so a procedurally re-populated DYNAMIC asset
	// (which never bumps the TOOLS-only edited_version) rebuilds its cached data.
	const uint32_t payload_version = p_asset->get_payload_version();
	if (!record->data.is_null() && record->edited_version == edited_version && record->payload_version == payload_version) {
		return true;
	}
	Ref<GaussianData> refreshed_data;
	if (!_populate_gaussian_data_from_asset(p_asset, refreshed_data)) {
		GS_LOG_WARN_DEFAULT("[GaussianSplatSceneDirector] Failed to refresh GaussianData from asset.");
		// #798 review round 4: same eviction contract as retain_asset() above.
		_evict_asset_data(*record);
		return false;
	}
	record->asset = p_asset;
	record->data = refreshed_data;
	record->edited_version = edited_version;
	record->payload_version = payload_version;
	_bump_instance_generation(instance_generation);
	bump_asset_generation();
	return true;
}

void GaussianSplatSceneDirector::InstanceStore::release_asset(uint64_t p_asset_id) {
	assets_changed = true;
	AssetRecord *record = asset_records.getptr(p_asset_id);
	if (!record) {
		return;
	}
	if (record->refcount > 0) {
		record->refcount--;
	}
	if (record->refcount == 0) {
		asset_records.erase(p_asset_id);
		bump_asset_generation();
	}
}

bool GaussianSplatSceneDirector::_is_world_submission_owner_live(ObjectID p_owner_id) {
	if (p_owner_id == ObjectID()) {
		return false;
	}
	Object *owner = ObjectDB::get_instance(p_owner_id);
	if (!owner) {
		return false;
	}
	for (const Node *node = Object::cast_to<Node>(owner); node; node = node->get_parent()) {
		if (node->is_queued_for_deletion()) {
			return false;
		}
	}
	return !owner->is_queued_for_deletion();
}

const GaussianSplatSceneDirector::WaitingWorld *GaussianSplatSceneDirector::_next_waiting_world_locked(const RID &p_scenario) {
	SharedWorld *world = world_registry.find(p_scenario);
	const bool drawn = world && world->submission_store.is_active() && _is_world_submission_owner_live(world->submission_store.owner_id());
	if (drawn && world->submission_store.get_record().visible) {
		return nullptr;
	}
	const uint64_t now = OS::get_singleton()->get_ticks_msec();
	bool held = false;
	const WaitingWorld *next = nullptr;
	for (uint32_t i = 0; i < waiting_worlds.size();) {
		const WaitingWorld &waiting = waiting_worlds[i];
		if (waiting.scenario != p_scenario) {
			++i;
			continue;
		}
		if (!_is_world_submission_owner_live(waiting.owner_id)) {
			waiting_worlds.remove_at(i); // Never the one in `next`, which stands before it.
			continue;
		}
		++i;
		if (drawn && waiting.visible && waiting.hold_until_msec > now) {
			held = true;
		} else if (waiting.visible) {
			next = &waiting;
			break;
		} else if (!drawn && !next) {
			next = &waiting;
		}
	}
	if (!next && held) {
		_ask_held_worlds_next_frame();
	}
	return next && drawn && _keeps_renderer_edits_locked(*world, next->owner_id) ? nullptr : next;
}

bool GaussianSplatSceneDirector::_keeps_renderer_edits_locked(SharedWorld &p_world, ObjectID p_next) {
	if (!p_world.renderer_owner.is_valid() || !p_world.renderer_owner.ptr()->has_unsaved_hlod_edits()) {
		return false;
	}
	_ask_held_worlds_next_frame(); // Nobody tells when the edits end.
	WorldSubmissionRecord &record = p_world.submission_store.mutable_record();
	if (!record.warned_keeps_edits) {
		record.warned_keeps_edits = true;
		const Node *kept = ObjectDB::get_instance<Node>(record.owner_id);
		const Node *next = ObjectDB::get_instance<Node>(p_next);
		WARN_PRINT(vformat("[GaussianSplatWorld3D] '%s' is hidden but does not make way for '%s': it has runtime edits that exist only "
						   "while it is drawn and would be lost. '%s' is drawn once the other one is freed, leaves the tree or calls clear_world().",
				kept ? String(kept->get_name()) : String("a world"), next ? String(next->get_name()) : String("another one"),
				next ? String(next->get_name()) : String("It")));
	}
	return true;
}

void GaussianSplatSceneDirector::_ask_held_worlds_next_frame() {
	SceneTree *tree = SceneTree::get_singleton();
	const Callable callback = callable_mp(this, &GaussianSplatSceneDirector::_on_held_world_frame);
	if (tree && !tree->is_connected(SNAME("process_frame"), callback)) {
		tree->connect(SNAME("process_frame"), callback, CONNECT_ONE_SHOT);
	}
}

void GaussianSplatSceneDirector::_on_held_world_frame() {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	LocalVector<RID> scenarios;
	for (const WaitingWorld &waiting : waiting_worlds) {
		if (waiting.visible && scenarios.find(waiting.scenario) < 0) {
			scenarios.push_back(waiting.scenario);
		}
	}
	for (const RID &scenario : scenarios) {
		_offer_world_slot_locked(scenario);
	}
}

// A scenario draws one world. If that one is hidden, it gives its place, its GPU data and its streaming state to a visible one
// and waits. It goes BEFORE the new one is applied: the memory budget then never prices both, and a refusal of the new one
// cannot leave it behind an old one that nobody sees.
void GaussianSplatSceneDirector::_make_way_for_visible_world(const WorldSubmission &p_submission) {
	RendererContractWorkQueue deferred_renderer_work; // Runs after world_mutex is released.
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	SharedWorld *world = p_submission.visible ? world_registry.find(p_submission.scenario) : nullptr;
	if (!world || !world->submission_store.is_active()) {
		return;
	}
	const WorldSubmissionRecord record = world->submission_store.get_record();
	if (record.visible || record.owner_id == p_submission.owner_id || !_is_world_submission_owner_live(record.owner_id)) {
		return;
	}
	const WaitingWorld *next = _next_waiting_world_locked(p_submission.scenario);
	if (next ? next->owner_id != p_submission.owner_id : is_world_waiting(p_submission.owner_id) || _keeps_renderer_edits_locked(*world, p_submission.owner_id)) {
		return;
	}
	world->submission_store.reset();
	_drop_unused_ray_leaves();
	deferred_renderer_work.queue_restore(world->renderer_owner.ref(), record.renderer_restore_state);
	waiting_worlds.push_back({ p_submission.scenario, record.owner_id, record.slot_free_callback, false, record.hidden_msec, 0 });
	if (record.slot_lost_callback.is_valid()) {
		record.slot_lost_callback.call_deferred();
	}
}

void GaussianSplatSceneDirector::_wait_for_world_slot_locked(const WorldSubmission &p_submission) {
	for (WaitingWorld &waiting : waiting_worlds) {
		if (waiting.owner_id == p_submission.owner_id && waiting.scenario == p_submission.scenario) {
			waiting.slot_free_callback = p_submission.slot_free_callback; // Asking again keeps the place.
			waiting.visible = p_submission.visible;
			return;
		}
	}
	_stop_waiting_locked(p_submission.owner_id);
	waiting_worlds.push_back({ p_submission.scenario, p_submission.owner_id, p_submission.slot_free_callback, p_submission.visible, 0, 0 });
}

RID GaussianSplatSceneDirector::_stop_waiting_locked(ObjectID p_owner_id) {
	for (uint32_t i = 0; i < waiting_worlds.size(); ++i) {
		if (waiting_worlds[i].owner_id == p_owner_id) {
			const RID scenario = waiting_worlds[i].scenario;
			waiting_worlds.remove_at(i);
			return scenario;
		}
	}
	return RID();
}

void GaussianSplatSceneDirector::_offer_world_slot_locked(const RID &p_scenario, ObjectID p_returning) {
	if (!p_scenario.is_valid() || !_next_waiting_world_locked(p_scenario)) {
		return;
	}
	if (p_returning.is_valid()) {
		returning_worlds[p_scenario] = p_returning;
	}
	callable_mp(this, &GaussianSplatSceneDirector::_call_waiting_world).bind(p_scenario).call_deferred();
}

void GaussianSplatSceneDirector::_call_waiting_world(const RID &p_scenario) {
	Callable callback;
	{
		GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
		returning_worlds.erase(p_scenario);
		if (const WaitingWorld *next = _next_waiting_world_locked(p_scenario)) {
			callback = next->slot_free_callback;
		}
	}
	if (callback.is_valid()) {
		callback.call(); // Submits again, which takes the lock.
	}
}

bool GaussianSplatSceneDirector::is_world_waiting(ObjectID p_owner_id) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	for (const WaitingWorld &waiting : waiting_worlds) {
		if (waiting.owner_id == p_owner_id) {
			return true;
		}
	}
	return false;
}

void GaussianSplatSceneDirector::SubmissionStore::store_submission(WorldSubmissionRecord &r_record,
		const WorldSubmission &p_submission) {
	r_record.owner_id = p_submission.owner_id;
	r_record.gaussian_data = p_submission.gaussian_data;
	r_record.payload_source = p_submission.payload_source;
	r_record.static_chunks = p_submission.static_chunks;
	r_record.hlod_snapshot = p_submission.hlod_snapshot;
	r_record.hlod_reason = p_submission.hlod_reason;
	r_record.hlod_tau_px = p_submission.hlod_tau_px;
	r_record.hlod_world_key = p_submission.hlod_world_key;
	r_record.bounds = p_submission.bounds;
	r_record.metadata = p_submission.metadata;
    r_record.region_overrides = p_submission.region_overrides;
	r_record.has_desired_residency_hint = p_submission.has_desired_residency_hint;
	r_record.desired_residency_hint = p_submission.desired_residency_hint;
	r_record.desired_renderer_overrides = p_submission.desired_renderer_overrides;
	r_record.casts_shadow = p_submission.casts_shadow;
	r_record.visible = p_submission.visible;
	r_record.transform = p_submission.transform;
	r_record.wind_intensity = MAX(0.0f, p_submission.wind_intensity);
	r_record.wind_mode = MIN(p_submission.wind_mode, uint32_t(INSTANCE_WIND_SEMANTIC_INHERIT));
	r_record.scene_effectors_enabled = p_submission.scene_effectors_enabled;
	r_record.has_merged_levels = p_submission.has_merged_levels;
	r_record.hlod_demotion_callback = p_submission.hlod_demotion_callback;
	r_record.slot_free_callback = p_submission.slot_free_callback;
	r_record.slot_lost_callback = p_submission.slot_lost_callback;
	r_record.renderer_restore_state = GaussianSplatRenderer::WorldSubmissionRuntimeStateSnapshot();
	r_record.active = true;
}

bool GaussianSplatSceneDirector::SubmissionStore::record_has_renderable_payload(
		const WorldSubmissionRecord &p_record) {
	const bool has_resident_data = p_record.gaussian_data.is_valid() &&
			p_record.gaussian_data->get_count() > 0;
	const bool has_file_backed_payload = p_record.payload_source.is_valid() &&
			p_record.payload_source->is_valid() &&
			p_record.payload_source->get_count() > 0;
	// Package E1: a V4 paged HLOD world has neither; its runtime snapshot is the renderable payload.
	const bool has_paged_hlod = p_record.hlod_snapshot.is_valid() && p_record.hlod_snapshot->is_paged();
	return has_resident_data || has_file_backed_payload || has_paged_hlod;
}

void GaussianSplatSceneDirector::_copy_world_submission_record(const SharedWorld &p_world,
		const SubmissionStore::WorldSubmissionRecord &p_record, WorldSubmission *r_submission) {
	ERR_FAIL_NULL(r_submission);

	r_submission->owner_id = p_record.owner_id;
	r_submission->scenario = p_world.scenario;
	r_submission->gaussian_data = p_record.gaussian_data;
	r_submission->payload_source = p_record.payload_source;
	r_submission->static_chunks = p_record.static_chunks;
	r_submission->hlod_snapshot = p_record.hlod_snapshot;
	r_submission->hlod_reason = p_record.hlod_reason;
	r_submission->hlod_tau_px = p_record.hlod_tau_px;
	r_submission->hlod_world_key = p_record.hlod_world_key;
	r_submission->bounds = p_record.bounds;
	r_submission->metadata = p_record.metadata;
    r_submission->region_overrides = p_record.region_overrides;
	r_submission->has_desired_residency_hint = p_record.has_desired_residency_hint;
	r_submission->desired_residency_hint = p_record.desired_residency_hint;
	r_submission->desired_renderer_overrides = p_record.desired_renderer_overrides;
	r_submission->casts_shadow = p_record.casts_shadow;
	r_submission->visible = p_record.visible;
	r_submission->transform = p_record.transform;
	r_submission->wind_intensity = p_record.wind_intensity;
	r_submission->wind_mode = p_record.wind_mode;
	r_submission->scene_effectors_enabled = p_record.scene_effectors_enabled;
	r_submission->has_merged_levels = p_record.has_merged_levels;
	r_submission->hlod_demotion_callback = p_record.hlod_demotion_callback;
}

void GaussianSplatSceneDirector::_restore_world_submission_renderer(SharedWorld &p_world,
		const GaussianSplatRenderer::WorldSubmissionRuntimeStateSnapshot &p_snapshot) {
	if (!p_world.renderer_owner.is_valid()) {
		return;
	}
	// #611: checked AFTER the early-out. With no renderer this function performs
	// no dispatch at all, so counting it would make the violation counter fire on
	// every headless run and stop meaning anything.
	_report_renderer_contract_lock_violation("_restore_world_submission_renderer");
	GaussianSplatRenderer *renderer = p_world.renderer_owner.ptr();
	ERR_FAIL_NULL(renderer);

	if (!p_snapshot.valid) {
		renderer->clear_world_submission_contract();
		return;
	}

	const Error err = renderer->restore_world_submission_runtime_state(p_snapshot);
	if (err != OK) {
		GS_LOG_RENDERER_ERROR(vformat("[GaussianSplatSceneDirector] Failed to restore world submission renderer state (err=%d).", err));
	}
}

bool GaussianSplatSceneDirector::_apply_world_submission_to_renderer(SharedWorld &p_world,
		const SubmissionStore::WorldSubmissionRecord &p_record,
		const GaussianSplatRenderer::WorldSubmissionRuntimeStateSnapshot &p_renderer_state) {
	if (!p_record.active || !p_world.renderer_owner.is_valid()) {
		return true;
	}
	// #611: checked AFTER the early-out — see the note in
	// _restore_world_submission_renderer.
	_report_renderer_contract_lock_violation("_apply_world_submission_to_renderer");

	GaussianSplatRenderer *renderer = p_world.renderer_owner.ptr();
	ERR_FAIL_NULL_V(renderer, false);
	const GaussianSplatRenderer::WorldSubmissionContract contract =
			SubmissionStore::build_contract(p_renderer_state, p_record);
	const Error err = renderer->apply_world_submission_contract(contract);
	if (err != OK) {
		GS_LOG_RENDERER_ERROR(vformat("[GaussianSplatSceneDirector] Failed to apply world submission contract (err=%d).", err));
		return false;
	}
	return true;
}

Error GaussianSplatSceneDirector::_apply_world_submission_contract_unlocked(
		const Ref<GaussianSplatRenderer> &p_renderer,
		const GaussianSplatRenderer::WorldSubmissionContract &p_contract) {
	if (p_renderer.is_null()) {
		// Matches _apply_world_submission_to_renderer's early-out for a world with
		// no renderer: nothing to apply is not a failure, and must not be turned
		// into a rejected submission.
		return OK;
	}
	// #611 PR B2: the inverse sense of the other boundary checks. Those report
	// when the lock IS held because they are still on the locked path; this one is
	// the path that fixed it, so the report is a regression alarm — it fires only
	// if someone reintroduces the inversion by calling this under world_mutex.
	// Either way the counter's meaning is unchanged: non-zero means a blocking
	// render-thread dispatch was issued from inside the critical section the
	// render thread itself needs.
	_report_renderer_contract_lock_violation("_apply_world_submission_contract_unlocked");
	rest_render_thread();

	// Identical error handling to _apply_world_submission_to_renderer, and that is
	// load-bearing rather than incidental: the two failure behaviours #611 requires
	// to stay distinct are produced INSIDE apply_world_submission_contract and are
	// carried out solely by this Error.
	//
	//   set_max_splats      -> warns and returns void on dispatch timeout, so the
	//                          contract still returns OK -> the caller
	//                          COMMITS and the max_splats change is silently
	//                          dropped (renderer/render_quality_orchestrator.cpp).
	//   apply_submission_payload -> returns ERR_BUSY on dispatch timeout, so the
	//                          contract returns non-OK -> the caller
	//                          ROLLS BACK and REJECTS the submission
	//                          (renderer/render_data_orchestrator.cpp).
	//
	// Collapsing them — for example by treating any timeout uniformly, or by
	// returning OK here on error — is a behavioural regression even though it
	// would still remove the lock inversion.
	const Error err = p_renderer->apply_world_submission_contract(p_contract);
	if (err != OK) {
		GS_LOG_RENDERER_ERROR(vformat("[GaussianSplatSceneDirector] Failed to apply world submission contract (err=%d).", err));
	}
	return err;
}

bool GaussianSplatSceneDirector::_world_has_no_instances(const SharedWorld &p_world) const {
	return p_world.instance_store.is_empty();
}

bool GaussianSplatSceneDirector::_world_has_no_sphere_effectors(const SharedWorld &p_world) const {
	return p_world.sphere_effector_store.is_empty();
}

bool GaussianSplatSceneDirector::_world_submission_idle(const SharedWorld &p_world) const {
	return !p_world.submission_store.is_active();
}

bool GaussianSplatSceneDirector::_world_renderer_unshared(const SharedWorld &p_world) const {
	// A null renderer is trivially unshared (prune). Otherwise preserve the
	// SharedWorld while some external owner (for example a node that temporarily
	// left the tree, an active world node, or editor tooling) still holds the
	// shared renderer Ref -- re-registration can otherwise desynchronize the
	// director from that retained renderer. The `is_null()` short-circuit guards
	// the deref, so this is safe to evaluate in any order.
	return p_world.renderer_owner.is_null() || p_world.renderer_owner.reference_count() <= 1;
}

bool GaussianSplatSceneDirector::_should_prune_world(const SharedWorld &p_world) const {
	// #610 S2: prune iff every per-concern predicate agrees. `&&` preserves the
	// original short-circuit exactly -- the renderer predicate (the only one that
	// dereferences) is reached only after the first three pass, and it internally
	// short-circuits the null case, so behavior is byte-identical to the prior
	// sequential early-returns.
	return _world_has_no_instances(p_world) &&
			_world_has_no_sphere_effectors(p_world) &&
			_world_submission_idle(p_world) &&
			_world_renderer_unshared(p_world);
}

void GaussianSplatSceneDirector::_prune_world_if_unused(const RID &p_scenario,
		LocalVector<Ref<GaussianSplatRenderer>> &r_deferred_release) {
	SharedWorld *world = world_registry.find(p_scenario);
	if (!world) {
		return;
	}
	if (!_should_prune_world(*world)) {
		return;
	}
	// #611: move the renderer Ref out of the map entry BEFORE erasing so that
	// ~GaussianSplatRenderer (which blocks on a render-thread dispatch) does not
	// run while world_mutex is held. r_deferred_release is owned by the caller and
	// destroyed only after world_mutex is released, so the actual teardown happens
	// outside the critical section.
	if (world->renderer_owner.is_valid()) {
		r_deferred_release.push_back(world->renderer_owner.release());
	}
	world_registry.erase(p_scenario);
}


void GaussianSplatSceneDirector::register_instance(ObjectID p_node_id, const Ref<GaussianSplatAsset> &p_asset,
        const Transform3D &p_transform, float p_opacity, float p_lod_bias, uint32_t p_flags, bool p_casts_shadow,
        float p_wind_intensity, uint32_t p_wind_mode, const Vector3 &p_wind_direction, float p_wind_frequency,
        bool p_visible, bool p_has_desired_residency_hint, int32_t p_desired_residency_hint,
        float p_effect_position_scale, float p_effect_opacity_scale) {
	_ensure_deformation_pre_draw_connected();
	// #611: declared before the lock so the apply that
	// _get_or_create_world_for_scenario may queue (when it lazily creates this
	// world's renderer) dispatches to the render thread only after world_mutex is
	// released. See RendererContractWorkQueue in the header for the ordering rules.
	RendererContractWorkQueue deferred_renderer_work;
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	SharedWorld *world = _get_world_for_instance(p_node_id, &deferred_renderer_work);
	if (!world) {
		GaussianSplatting::debug_trace_record_event("instance_reg", "FAIL: world=NULL", true);
		return;
	}
	// World-switch migration: if the node is already registered in a DIFFERENT
	// SharedWorld (the node's `World3D` changed without a tree removal), evict
	// the stale record first. Without this, `register_instance` called with
	// the node's new world leaves the record pinned in both worlds — stale
	// renderer state, duplicate instances, and effector matching against the
	// wrong world's ancestor chain.
	for (KeyValue<RID, SharedWorld> &E : world_registry) {
		SharedWorld &other = E.value;
		if (&other == world) {
			continue;
		}
		uint64_t stale_asset_id = 0;
		if (!other.instance_store.remove(p_node_id, stale_asset_id)) {
			continue;
		}
		other.instance_store.bump_generation();
		other.instance_store.bump_asset_generation();
		if (stale_asset_id != 0) {
			other.instance_store.release_asset(stale_asset_id);
		}
		other.instance_store.rebuild_sort_identity();
		break; // an instance can only live in one SharedWorld at a time
	}
	// #611 PR B1: this used to call world->renderer->initialize() inline, which
	// opens with a blocking render-thread dispatch
	// (renderer/gaussian_splat_renderer.cpp:1613-1618) -- issued while this thread
	// holds world_mutex, which the render thread itself needs inside the
	// *_for_renderer builders. The call is deferred to the flush below (after the
	// lock is released) instead. Nothing between here and the end of this function
	// touches the renderer or GPU state -- the remainder is instance/asset record
	// bookkeeping -- and the flush still happens before register_instance returns,
	// so no caller can observe the difference.
	_initialize_world_renderer(*world, &deferred_renderer_work);
	if (p_asset.is_null()) {
		GaussianSplatting::debug_trace_record_event("instance_reg", "FAIL: asset=null", true);
		return;
	}
	// Use the full 64-bit ObjectID as the asset_records key. Truncating to
	// uint32_t (the old behaviour) made two assets whose ObjectIDs share the
	// low 32 bits alias the same asset record.
	const uint64_t asset_id = _asset_records_key(p_asset->get_instance_id());
	const float wind_intensity = MAX(0.0f, p_wind_intensity);
	const uint32_t wind_mode = MIN(p_wind_mode, (uint32_t)INSTANCE_WIND_FORCE_ENABLED);
	const float wind_frequency = MAX(0.0f, p_wind_frequency);
	const float effect_position_scale = MAX(0.0f, p_effect_position_scale);
	const float effect_opacity_scale = MAX(0.0f, p_effect_opacity_scale);
	if (asset_id == 0) {
		GaussianSplatting::debug_trace_record_event("instance_reg", "FAIL: asset_id=0", true);
		return;
	}
	GaussianSplatting::debug_trace_record_event("instance_reg",
			vformat("OK: asset_id=%s instances_before=%d", String::num_uint64(asset_id), world->instance_store.instance_count()),
			false);

	InstanceRecord *existing_record = world->instance_store.find_mutable(p_node_id);
	if (existing_record) {
		InstanceRecord &record = *existing_record;
		bool dirty = false;
		bool asset_selection_dirty = false;
		if (record.transform != p_transform) {
			record.transform = p_transform;
			dirty = true;
		}
		if (!Math::is_equal_approx(record.opacity, p_opacity)) {
			record.opacity = p_opacity;
			dirty = true;
		}
		if (!Math::is_equal_approx(record.lod_bias, p_lod_bias)) {
			record.lod_bias = p_lod_bias;
			dirty = true;
		}
		if (record.flags != p_flags) {
			record.flags = p_flags;
			dirty = true;
		}
		if (record.casts_shadow != p_casts_shadow) {
			record.casts_shadow = p_casts_shadow;
			dirty = true;
			asset_selection_dirty = true;
		}
		if (record.visible != p_visible) {
			record.visible = p_visible;
			dirty = true;
			asset_selection_dirty = true;
		}
		if (!Math::is_equal_approx(record.wind_intensity, wind_intensity)) {
			record.wind_intensity = wind_intensity;
			dirty = true;
		}
		if (record.wind_mode != wind_mode) {
			record.wind_mode = wind_mode;
			dirty = true;
		}
		if (!record.wind_direction.is_equal_approx(p_wind_direction)) {
			record.wind_direction = p_wind_direction;
			dirty = true;
		}
		if (!Math::is_equal_approx(record.wind_frequency, wind_frequency)) {
			record.wind_frequency = wind_frequency;
			dirty = true;
		}
		if (!Math::is_equal_approx(record.effect_position_scale, effect_position_scale)) {
			record.effect_position_scale = effect_position_scale;
			dirty = true;
		}
		if (!Math::is_equal_approx(record.effect_opacity_scale, effect_opacity_scale)) {
			record.effect_opacity_scale = effect_opacity_scale;
			dirty = true;
		}
		if (record.has_desired_residency_hint != p_has_desired_residency_hint) {
			record.has_desired_residency_hint = p_has_desired_residency_hint;
			dirty = true;
		}
		if (record.desired_residency_hint != p_desired_residency_hint) {
			record.desired_residency_hint = p_desired_residency_hint;
			dirty = true;
		}
		if (record.asset_id == asset_id) {
			if (world->instance_store.has_asset(asset_id)) {
				if (!world->instance_store.refresh_asset(p_asset, asset_id)) {
					return;
				}
			} else {
				if (!world->instance_store.retain_asset(p_asset, asset_id)) {
					return;
				}
			}
		}
		if (record.asset_id != asset_id) {
			if (!world->instance_store.retain_asset(p_asset, asset_id)) {
				return;
			}
			world->instance_store.release_asset(record.asset_id);
			record.asset_id = asset_id;
			record.last_lod = 0;
			dirty = true;
			asset_selection_dirty = true;
		}
		record.dirty = record.dirty || dirty;
		if (dirty) {
			world->instance_store.bump_generation();
		}
		if (asset_selection_dirty) {
			world->instance_store.bump_asset_generation();
		}
		world->instance_store.rebuild_sort_identity();
		return;
	}

	if (!world->instance_store.retain_asset(p_asset, asset_id)) {
		return;
	}

	InstanceRecord record;
	record.node_id = p_node_id;
	record.transform = p_transform;
	record.opacity = p_opacity;
	record.lod_bias = p_lod_bias;
	record.wind_intensity = wind_intensity;
	record.wind_mode = wind_mode;
	record.wind_direction = p_wind_direction;
	record.wind_frequency = wind_frequency;
	record.effect_position_scale = effect_position_scale;
	record.effect_opacity_scale = effect_opacity_scale;
	record.asset_id = asset_id;
	record.flags = p_flags;
	record.last_lod = 0;
	record.casts_shadow = p_casts_shadow;
	record.visible = p_visible;
	record.has_desired_residency_hint = p_has_desired_residency_hint;
	record.desired_residency_hint = p_desired_residency_hint;
	record.dirty = true;

	world->instance_store.append(record);
	world->instance_store.rebuild_sort_identity();
	world->instance_store.bump_generation();
	world->instance_store.bump_asset_generation();
	GaussianSplatting::debug_trace_record_event("instance_reg",
			vformat("ADDED: instances_after=%d", world->instance_store.instance_count()),
			false);
}

void GaussianSplatSceneDirector::update_instance_transform(ObjectID p_node_id, const Transform3D &p_transform) {
	// #1700: no RendererContractWorkQueue. The lookup below never creates a world or a renderer, so nothing is applied
	// or released here.
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	bool in_world = false;
	SharedWorld *world = _existing_world_for_instance(p_node_id, in_world); // #1700: never creates one.
	if (!world && !in_world) {
		world = _find_world_for_instance(p_node_id);
	}
	if (!world) {
		return;
	}

	InstanceRecord *record_ptr = world->instance_store.find_mutable(p_node_id);
	if (!record_ptr) {
		return;
	}

	InstanceRecord &record = *record_ptr;
	// Exactly: is_equal_approx() is relative, 2 cm at 2 km, more than an interpolated step.
	if (record.transform == p_transform) {
		return;
	}
	record.transform = p_transform;
	record.dirty = true;
	// The margin is in scene units and the same for every row; each node converts it with its own scale.
	world->instance_store.bump_generation_same_margin();
}

void GaussianSplatSceneDirector::update_instance_scene_effector_filter(ObjectID p_node_id, bool p_enabled,
		uint32_t p_layer_mask, bool p_scope_filter_present, bool p_scope_filter_valid,
		ObjectID p_scope_root_id, const LocalVector<ObjectID> &p_scene_tree_ancestor_ids) {
	// #1700: no RendererContractWorkQueue; see update_instance_transform().
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	bool in_world = false;
	SharedWorld *world = _existing_world_for_instance(p_node_id, in_world); // #1700: never creates one.
	if (!world && !in_world) {
		world = _find_world_for_instance(p_node_id);
	}
	if (!world) {
		return;
	}
	InstanceRecord *record_ptr = world->instance_store.find_mutable(p_node_id);
	if (!record_ptr) {
		return;
	}
	InstanceRecord &record = *record_ptr;
	bool ancestors_changed = record.scene_tree_ancestor_ids.size() != p_scene_tree_ancestor_ids.size();
	if (!ancestors_changed) {
		for (uint32_t i = 0; i < p_scene_tree_ancestor_ids.size(); ++i) {
			if (record.scene_tree_ancestor_ids[i] != p_scene_tree_ancestor_ids[i]) {
				ancestors_changed = true;
				break;
			}
		}
	}
	const bool changed = ancestors_changed ||
			record.scene_effectors_enabled != p_enabled ||
			record.scene_effector_layer_mask != p_layer_mask ||
			record.scene_effector_scope_filter_present != p_scope_filter_present ||
			record.scene_effector_scope_filter_valid != p_scope_filter_valid ||
			record.scene_effector_scope_root_id != p_scope_root_id;
	if (!changed) {
		return;
	}
	record.scene_effectors_enabled = p_enabled;
	record.scene_effector_layer_mask = p_layer_mask;
	record.scene_effector_scope_filter_present = p_scope_filter_present;
	record.scene_effector_scope_filter_valid = p_scope_filter_valid;
	record.scene_effector_scope_root_id = p_scope_root_id;
	record.scene_tree_ancestor_ids = p_scene_tree_ancestor_ids;
	record.dirty = true;
	world->instance_store.bump_generation();
}

void GaussianSplatSceneDirector::update_instance_params(ObjectID p_node_id, float p_opacity, float p_lod_bias,
		uint32_t p_flags, bool p_casts_shadow, float p_wind_intensity, uint32_t p_wind_mode,
		const Vector3 &p_wind_direction, float p_wind_frequency, bool p_visible,
		bool p_has_desired_residency_hint, int32_t p_desired_residency_hint,
		float p_effect_position_scale, float p_effect_opacity_scale) {
	// #1700: no RendererContractWorkQueue; see update_instance_transform().
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	bool in_world = false;
	SharedWorld *world = _existing_world_for_instance(p_node_id, in_world); // #1700: never creates one.
	if (!world && !in_world) {
		world = _find_world_for_instance(p_node_id);
	}
	if (!world) {
		return;
	}

	InstanceRecord *record_ptr = world->instance_store.find_mutable(p_node_id);
	if (!record_ptr) {
		return;
	}

	InstanceRecord &record = *record_ptr;
	const float wind_intensity = MAX(0.0f, p_wind_intensity);
	const uint32_t wind_mode = MIN(p_wind_mode, (uint32_t)INSTANCE_WIND_FORCE_ENABLED);
	const float wind_frequency = MAX(0.0f, p_wind_frequency);
	const float effect_position_scale = MAX(0.0f, p_effect_position_scale);
	const float effect_opacity_scale = MAX(0.0f, p_effect_opacity_scale);
	bool dirty = false;
	bool margin_dirty = false; // An input of InstanceStore::margin_generation() changed.
	bool asset_selection_dirty = false;
	if (!Math::is_equal_approx(record.opacity, p_opacity)) {
		record.opacity = p_opacity;
		dirty = true;
	}
	if (!Math::is_equal_approx(record.lod_bias, p_lod_bias)) {
		record.lod_bias = p_lod_bias;
		dirty = true;
	}
	if (record.flags != p_flags) {
		record.flags = p_flags;
		dirty = true;
	}
	if (record.casts_shadow != p_casts_shadow) {
		record.casts_shadow = p_casts_shadow;
		dirty = true;
		asset_selection_dirty = true;
	}
	if (record.visible != p_visible) {
		record.visible = p_visible;
		dirty = true;
		asset_selection_dirty = true;
	}
	if (!Math::is_equal_approx(record.wind_intensity, wind_intensity)) {
		record.wind_intensity = wind_intensity;
		dirty = margin_dirty = true;
	}
	if (record.wind_mode != wind_mode) {
		record.wind_mode = wind_mode;
		dirty = margin_dirty = true;
	}
	if (!record.wind_direction.is_equal_approx(p_wind_direction)) {
		record.wind_direction = p_wind_direction;
		dirty = true;
	}
	if (!Math::is_equal_approx(record.wind_frequency, wind_frequency)) {
		record.wind_frequency = wind_frequency;
		dirty = true;
	}
	if (!Math::is_equal_approx(record.effect_position_scale, effect_position_scale)) {
		record.effect_position_scale = effect_position_scale;
		dirty = margin_dirty = true;
	}
	if (!Math::is_equal_approx(record.effect_opacity_scale, effect_opacity_scale)) {
		record.effect_opacity_scale = effect_opacity_scale;
		dirty = true;
	}
	if (record.has_desired_residency_hint != p_has_desired_residency_hint) {
		record.has_desired_residency_hint = p_has_desired_residency_hint;
		dirty = true;
	}
	if (record.desired_residency_hint != p_desired_residency_hint) {
		record.desired_residency_hint = p_desired_residency_hint;
		dirty = true;
	}
	record.dirty = record.dirty || dirty;
	if (margin_dirty) {
		world->instance_store.bump_generation();
	} else if (dirty) {
		world->instance_store.bump_generation_same_margin();
	}
	if (asset_selection_dirty) {
		world->instance_store.bump_asset_generation();
	}
}

void GaussianSplatSceneDirector::set_instance_frustum_culled(ObjectID p_node_id, bool p_frustum_culled) {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	SharedWorld *world = _find_world_for_instance(p_node_id);
	if (!world) {
		return;
	}
	InstanceRecord *record = world->instance_store.find_mutable(p_node_id);
	if (!record || record->frustum_culled == p_frustum_culled) {
		return;
	}
	record->frustum_culled = p_frustum_culled;
	// The same invalidation a visibility flip had before the split for the canonical consumers, which draw
	// `visible && !frustum_culled`: the row generation and their own asset generation. The HLOD asset generation stays,
	// because HLOD rows, caster keys and asset selection ignore frustum_culled: a camera pan rebuilds no bundle, and the
	// off-screen shadow route keeps a current bundle with no main view (owner decision 34).
	record->dirty = true;
	world->instance_store.bump_generation_same_margin(); // The margin counts culled rows too.
	world->instance_store.bump_canonical_asset_generation();
}

void GaussianSplatSceneDirector::unregister_instance(ObjectID p_node_id) {
	// #611/#628: declared before the lock so the blocking teardown of any renderer
	// the prune below frees runs only after world_mutex is released. The
	// RendererContractWorkQueue owns the release vector the prune fills; see the
	// header. (#1700: the lookup below no longer creates a world, so nothing is
	// applied here.)
	RendererContractWorkQueue deferred_renderer_work;
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	bool in_world = false;
	SharedWorld *world = _existing_world_for_instance(p_node_id, in_world); // #1700: never creates one.
	if (!world && !in_world) {
		world = _find_world_for_instance(p_node_id);
	}
	if (!world) {
		return;
	}

	uint64_t asset_id = 0;
	if (!world->instance_store.remove(p_node_id, asset_id)) {
		return;
	}
	world->instance_store.release_asset(asset_id);
	world->instance_store.rebuild_sort_identity();
	world->instance_store.bump_generation();
	world->instance_store.bump_asset_generation();

	_prune_world_if_unused(world->scenario, deferred_renderer_work.release_vector());
}

void GaussianSplatSceneDirector::register_instance_submission(ObjectID p_node_id, const Ref<GaussianSplatAsset> &p_asset,
		const Transform3D &p_transform, float p_opacity, float p_lod_bias, uint32_t p_flags, bool p_casts_shadow,
		float p_wind_intensity, uint32_t p_wind_mode, const Vector3 &p_wind_direction, float p_wind_frequency,
		bool p_visible, bool p_has_desired_residency_hint, int32_t p_desired_residency_hint,
		float p_effect_position_scale, float p_effect_opacity_scale) {
	register_instance(p_node_id, p_asset, p_transform, p_opacity, p_lod_bias, p_flags, p_casts_shadow,
			p_wind_intensity, p_wind_mode, p_wind_direction, p_wind_frequency, p_visible,
			p_has_desired_residency_hint, p_desired_residency_hint, p_effect_position_scale,
			p_effect_opacity_scale);
}

void GaussianSplatSceneDirector::update_instance_submission_transform(ObjectID p_node_id, const Transform3D &p_transform) {
	update_instance_transform(p_node_id, p_transform);
}

void GaussianSplatSceneDirector::update_instance_submission_params(ObjectID p_node_id, float p_opacity, float p_lod_bias,
		uint32_t p_flags, bool p_casts_shadow, float p_wind_intensity, uint32_t p_wind_mode,
		const Vector3 &p_wind_direction, float p_wind_frequency, bool p_visible,
		bool p_has_desired_residency_hint, int32_t p_desired_residency_hint,
		float p_effect_position_scale, float p_effect_opacity_scale) {
	update_instance_params(p_node_id, p_opacity, p_lod_bias, p_flags, p_casts_shadow, p_wind_intensity,
			p_wind_mode, p_wind_direction, p_wind_frequency, p_visible,
			p_has_desired_residency_hint, p_desired_residency_hint, p_effect_position_scale,
			p_effect_opacity_scale);
}

void GaussianSplatSceneDirector::unregister_instance_submission(ObjectID p_node_id) {
	unregister_instance(p_node_id);
}

bool GaussianSplatSceneDirector::get_instance_submission(ObjectID p_node_id, InstanceSubmission *r_submission) const {
	ERR_FAIL_NULL_V(r_submission, false);

	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	for (const KeyValue<RID, SharedWorld> &E : world_registry) {
		const SharedWorld &world = E.value;
		const InstanceRecord *record_ptr = world.instance_store.find(p_node_id);
		if (!record_ptr) {
			continue;
		}

		const InstanceRecord &record = *record_ptr;
		const AssetRecord *asset_record = world.instance_store.find_asset(record.asset_id);

		r_submission->node_id = record.node_id;
		r_submission->scenario = world.scenario;
		r_submission->renderer = world.renderer_owner.ref();
		r_submission->asset = asset_record ? asset_record->asset : Ref<GaussianSplatAsset>();
		r_submission->transform = record.transform;
		r_submission->opacity = record.opacity;
		r_submission->lod_bias = record.lod_bias;
		r_submission->wind_intensity = record.wind_intensity;
		r_submission->wind_mode = record.wind_mode;
		r_submission->wind_direction = record.wind_direction;
		r_submission->wind_frequency = record.wind_frequency;
		r_submission->effect_position_scale = record.effect_position_scale;
		r_submission->effect_opacity_scale = record.effect_opacity_scale;
		r_submission->flags = record.flags;
		r_submission->last_lod = record.last_lod;
		r_submission->casts_shadow = record.casts_shadow;
		r_submission->visible = record.visible && !record.frustum_culled;
		r_submission->has_desired_residency_hint = record.has_desired_residency_hint;
		r_submission->desired_residency_hint = record.desired_residency_hint;
		return true;
	}

	return false;
}

void GaussianSplatSceneDirector::LODCacheOwner::update(InstanceStore &p_store,
		const Vector3 &p_camera_pos, const LODConfig &p_lod_config, float p_hysteresis_zone) {
	// Skip the whole O(instances) walk when nothing that affects LOD moved since
	// the last walk. The store's generation already bumps on every instance
	// add/remove/transform/param(bias) change, so animating content can never be
	// frozen here; camera position, LODConfig and the hysteresis zone are compared
	// directly. Exact (non-epsilon) comparison is intentional: any real change
	// must re-walk, and an epsilon could let a slow camera drift stall LOD.
	if (lod_walk_cache_valid &&
			lod_walk_last_generation == p_store.generation() &&
			lod_walk_last_camera_pos == p_camera_pos &&
			lod_walk_last_hysteresis == p_hysteresis_zone &&
			lod_walk_last_config == p_lod_config) {
		return;
	}

	const int max_lod = MAX(0, p_lod_config.num_levels - 1);
	const bool use_fallback = p_hysteresis_zone <= 0.0f;
	// Computed lazily AFTER the early-out (as before the S9 extraction) so the hot
	// no-op path never pays for it; _is_scene_director_log_enabled() is a file-scope
	// static in this TU, so the owner can call it directly.
	const bool log_enabled = _is_scene_director_log_enabled();
	bool any_changed = false;

	LocalVector<InstanceRecord> &instance_records = p_store.mutable_records();
	for (uint32_t i = 0; i < instance_records.size(); i++) {
		InstanceRecord &record = instance_records[i];
		const float distance = p_camera_pos.distance_to(record.transform.origin);
		const float bias = MAX(record.lod_bias, 0.0001f);
		const float effective_distance = distance * bias;
		int desired_lod = p_lod_config.calculate_lod_level(effective_distance);
		desired_lod = CLAMP(desired_lod, 0, max_lod);

		uint32_t current_lod = record.last_lod;
		if (current_lod > static_cast<uint32_t>(max_lod)) {
			current_lod = static_cast<uint32_t>(max_lod);
			record.last_lod = current_lod;
			record.dirty = true;
			any_changed = true;
		}
		if (desired_lod == static_cast<int>(current_lod)) {
			if (log_enabled) {
				GS_LOG_RENDERER_DEBUG(vformat("[InstanceLOD] node=%s asset=%s dist=%.3f bias=%.3f eff=%.3f lod=%u desired=%d (no change)",
						String::num_uint64((uint64_t)record.node_id), String::num_uint64(record.asset_id), distance, bias, effective_distance, current_lod, desired_lod));
			}
			continue;
		}

		if (desired_lod > static_cast<int>(current_lod)) {
			const float threshold = p_lod_config.get_distance_threshold(desired_lod);
			const float zone = use_fallback ? MAX(0.5f, 0.05f * threshold) : p_hysteresis_zone;
			if (effective_distance < threshold + zone) {
				if (log_enabled) {
					GS_LOG_RENDERER_DEBUG(vformat("[InstanceLOD] node=%s asset=%s dist=%.3f bias=%.3f eff=%.3f lod=%u desired=%d (hold-up)",
							String::num_uint64((uint64_t)record.node_id), String::num_uint64(record.asset_id), distance, bias, effective_distance, current_lod, desired_lod));
				}
				continue;
			}
		} else {
			const float threshold = p_lod_config.get_distance_threshold(static_cast<int>(current_lod));
			const float zone = use_fallback ? MAX(0.5f, 0.05f * threshold) : p_hysteresis_zone;
			if (effective_distance > threshold - zone) {
				if (log_enabled) {
					GS_LOG_RENDERER_DEBUG(vformat("[InstanceLOD] node=%s asset=%s dist=%.3f bias=%.3f eff=%.3f lod=%u desired=%d (hold-down)",
							String::num_uint64((uint64_t)record.node_id), String::num_uint64(record.asset_id), distance, bias, effective_distance, current_lod, desired_lod));
				}
				continue;
			}
		}

		record.last_lod = static_cast<uint32_t>(desired_lod);
		record.dirty = true;
		any_changed = true;
		if (log_enabled) {
			GS_LOG_RENDERER_DEBUG(vformat("[InstanceLOD] node=%s asset=%s dist=%.3f bias=%.3f eff=%.3f lod=%u -> %u",
					String::num_uint64((uint64_t)record.node_id), String::num_uint64(record.asset_id), distance, bias, effective_distance,
					current_lod, record.last_lod));
		}
	}
	if (any_changed) {
		p_store.bump_generation();
	}

	// Memoize the inputs for next frame's early-out. Capture the generation AFTER
	// the potential bump above so the walk's own change doesn't force a redundant
	// re-walk next frame.
	lod_walk_cache_valid = true;
	lod_walk_last_camera_pos = p_camera_pos;
	lod_walk_last_generation = p_store.generation();
	lod_walk_last_hysteresis = p_hysteresis_zone;
	lod_walk_last_config = p_lod_config;
}

void GaussianSplatSceneDirector::update_instance_lods_for_renderer(const GaussianSplatRenderer *p_renderer,
		const Vector3 &p_camera_pos, const LODConfig &p_lod_config, float p_hysteresis_zone) {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	SharedWorld *world = _find_world_for_renderer(p_renderer);
	if (!world || world->instance_store.is_empty()) {
		return;
	}
	// #610 S9: the memoized O(instances) LOD walk lives in LODCacheOwner; this
	// wrapper owns only the lock, the renderer->world lookup and the empty guard.
	// Called on the render thread; world_mutex serializes it against main-thread
	// instance mutations, so the render-thread write-back inside update() is safe.
	world->lod_cache_owner.update(world->instance_store, p_camera_pos, p_lod_config,
			p_hysteresis_zone);
}

void GaussianSplatSceneDirector::build_instance_buffer(LocalVector<InstanceDataGPU> &out) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	out.clear();

	uint32_t total_instances = 0;
	for (const KeyValue<RID, SharedWorld> &E : world_registry) {
		total_instances += E.value.instance_store.instance_count();
	}
	if (total_instances == 0) {
		return;
	}
	out.reserve(total_instances);

	for (const KeyValue<RID, SharedWorld> &E : world_registry) {
		const SharedWorld &world_const_ref = E.value;
		LocalVector<SphereEffectorSelection> scene_payload;
		_build_sorted_sphere_effector_payload(world_const_ref, scene_payload);
		for (const InstanceRecord &record : world_const_ref.instance_store.records()) {
			if (!record.visible || record.frustum_culled || !record.sort_identity_refusal.is_empty()) {
				continue;
			}
			const AssetRecord *asset_record = world_const_ref.instance_store.find_asset(record.asset_id);
			if (!asset_record || asset_record->data.is_null()) {
				continue;
			}
			InstanceDataGPU entry = {};

			const Basis &basis = record.transform.basis;
			const Vector3 scale = basis.get_scale();
			const float sx = Math::abs(scale.x);
			const float sy = Math::abs(scale.y);
			const float sz = Math::abs(scale.z);
			const float uniform_scale = MAX(sx, MAX(sy, sz));

			Quaternion rotation = basis.get_rotation_quaternion().normalized();
			Quaternion inv_rotation = rotation.inverse();

			entry.rotation[0] = rotation.x;
			entry.rotation[1] = rotation.y;
			entry.rotation[2] = rotation.z;
			entry.rotation[3] = rotation.w;

			entry.inv_rotation[0] = inv_rotation.x;
			entry.inv_rotation[1] = inv_rotation.y;
			entry.inv_rotation[2] = inv_rotation.z;
			entry.inv_rotation[3] = inv_rotation.w;

			entry.translation_scale[0] = record.transform.origin.x;
			entry.translation_scale[1] = record.transform.origin.y;
			entry.translation_scale[2] = record.transform.origin.z;
			entry.translation_scale[3] = uniform_scale;

			entry.params[0] = record.opacity;
			entry.params[1] = record.lod_bias;
			entry.params[2] = record.wind_intensity;
			entry.params[3] = float(record.wind_mode);

			// GPU instance slot is a 32-bit opaque tag used only for dense-id
			// remapping; the collision-free identity lives in the 64-bit
			// asset_records key, so truncation here is intentional.
			entry.ids[0] = static_cast<uint32_t>(record.asset_id);
			uint32_t flags = record.flags;
			if (rotation.is_equal_approx(Quaternion())) {
				flags |= GS_INSTANCE_FLAG_ROTATION_IDENTITY;
			}
			if (Math::is_equal_approx(uniform_scale, 1.0f)) {
				flags |= GS_INSTANCE_FLAG_SCALE_IDENTITY;
			}
			if (record.transform.origin.is_zero_approx()) {
				flags |= GS_INSTANCE_FLAG_TRANSLATION_ZERO;
			}
			entry.ids[1] = (flags & GS_INSTANCE_FLAGS_MASK) | record.sort_identity_flags;

			entry.lod[0] = record.last_lod;
			entry.lod[1] = UINT32_MAX;
			entry.wind_params[0] = record.wind_direction.x;
			entry.wind_params[1] = record.wind_direction.y;
			entry.wind_params[2] = record.wind_direction.z;
			entry.wind_params[3] = record.wind_frequency;
			entry.effect_params[0] = record.effect_position_scale;
			entry.effect_params[1] = record.effect_opacity_scale;
			entry.effect_params[2] = _encode_u32_as_float_bits(_build_scene_effector_mask_for_record(record, scene_payload));
			entry.effect_params[3] = float(scene_payload.size());
			const uint64_t placement_key = uint64_t(record.node_id);
			entry.placement_key[0] = uint32_t(placement_key);
			entry.placement_key[1] = uint32_t(placement_key >> 32);

			out.push_back(entry);
		}
	}
}

void GaussianSplatSceneDirector::_fill_world_identity_row(const WorldSubmissionRecord &p_record,
		const LocalVector<SphereEffectorSelection> &p_payload, InstanceDataGPU &r_entry) {
	InstanceDataGPU &entry = r_entry;
	entry = InstanceDataGPU{};
	entry.rotation[3] = 1.0f;
	entry.inv_rotation[3] = 1.0f;
	entry.translation_scale[3] = 1.0f;
	entry.params[0] = 1.0f; // opacity
	entry.params[1] = 1.0f; // lod_bias
	entry.params[2] = p_record.wind_intensity;
	entry.params[3] = float(p_record.wind_mode);
	entry.ids[0] = 0u; // primary asset id
	entry.ids[1] = GS_INSTANCE_FLAG_ROTATION_IDENTITY |
			GS_INSTANCE_FLAG_SCALE_IDENTITY |
			GS_INSTANCE_FLAG_TRANSLATION_ZERO;
	// No node states the training mode here, and a world does not pass on what its data records (#1244).
	if (gs_low_pass::compensates(gs::settings::get_antialiasing_compensation_mode(ProjectSettings::get_singleton()),
				gs_low_pass::TRAINING_UNRECORDED, p_record.has_merged_levels)) {
		entry.ids[1] |= GS_INSTANCE_FLAG_ANTIALIASED;
	}
	entry.lod[0] = 0;
	entry.lod[1] = UINT32_MAX;
	entry.wind_params[0] = 0.0f;
	entry.wind_params[1] = 0.0f;
	entry.wind_params[2] = 0.0f;
	entry.wind_params[3] = 1.0f;
	entry.effect_params[0] = p_record.scene_effectors_enabled ? 1.0f : 0.0f;
	entry.effect_params[1] = p_record.scene_effectors_enabled ? 1.0f : 0.0f;
	// A legacy world has no baked semantic weights. Its own explicit effector opt-in admits WORLD-scope effectors;
	// node instances retain their independent scope/layer masks. A disabled world always carries an empty row mask.
	uint32_t world_scope_mask = 0u;
	for (uint32_t i = 0; i < p_payload.size(); ++i) {
		if (p_record.scene_effectors_enabled && p_payload[i].scope_mode == SPHERE_EFFECTOR_SCOPE_WORLD) {
			world_scope_mask |= (1u << i);
		}
	}
	entry.effect_params[2] = _encode_u32_as_float_bits(world_scope_mask);
	entry.effect_params[3] = float(p_payload.size());
	// World identity is carried by the drawn node, with no separate placement.
	entry.placement_key[0] = 0u;
	entry.placement_key[1] = 0u;
}

double GaussianSplatSceneDirector::_deformation_visibility_margin_locked(const SharedWorld *p_world,
		const InstanceDataGPU &p_fallback_row, const gs::settings::GSWindSettings &p_wind,
		const gs::settings::GSSphereEffectorSettings &p_project, uint64_t p_pre_draw_epoch) {
	// Caller holds world_mutex. Build masks against one ordered payload; do not call the locking public getters here.
	const gs::settings::GSSphereEffectorSettings &project = p_project;
	if (p_world) {
		const auto &cache = p_world->deformation_visibility_cache;
		const auto &cached_project = cache.project_effector;
		if (cache.valid && cache.pre_draw_epoch == p_pre_draw_epoch && cache.row_generation == p_world->instance_store.margin_generation() &&
				cache.effector_generation == p_world->sphere_effector_store.generation() &&
				cache.wind_enabled == p_wind.enabled && cache.wind_strength == p_wind.strength &&
				cached_project.enabled == project.enabled && cached_project.max_effectors == project.max_effectors &&
				cached_project.affect_position == project.affect_position && cached_project.radius == project.radius &&
				cached_project.strength == project.strength) {
			return cache.margin;
		}
	}
	LocalVector<SphereEffectorSelection> payload;
	LocalVector<InstanceDataGPU> rows;
	if (p_world) {
		_build_sorted_sphere_effector_payload(*p_world, payload);
		if (p_world->submission_store.is_active() && SubmissionStore::record_has_renderable_payload(p_world->submission_store.get_record())) {
			InstanceDataGPU row = {};
			_fill_world_identity_row(p_world->submission_store.get_record(), payload, row);
			rows.push_back(row);
		}
		for (const InstanceRecord &record : p_world->instance_store.records()) {
			// Include currently software-culled rows: their displacement can bring the rest bounds back into the view.
			InstanceDataGPU row = {};
			_fill_instance_row(record, payload, row);
			rows.push_back(row);
		}
	}
	if (rows.is_empty()) { rows.push_back(p_fallback_row); }
	double push = 0.0;
	for (const SphereEffectorSelection &effector : payload) {
		if (effector.enabled && effector.affect_position && effector.radius > 0.0f && std::isfinite(effector.strength)) {
			push += std::abs(double(effector.strength));
		}
	}
	const bool project_fallback = payload.is_empty() && project.enabled && project.max_effectors > 0;
	if (project_fallback && project.affect_position && project.radius > 0.0f && std::isfinite(project.strength)) {
		push = std::abs(double(project.strength));
	}
	const double margin = gs_wind::frame_displacement_bound(p_wind, rows.ptr(), rows.size(), push, project_fallback);
	if (p_world) {
		auto &cache = p_world->deformation_visibility_cache;
		cache.valid = true;
		cache.pre_draw_epoch = p_pre_draw_epoch;
		cache.row_generation = p_world->instance_store.margin_generation();
		cache.rows_built += rows.size();
		cache.effector_generation = p_world->sphere_effector_store.generation();
		cache.wind_enabled = p_wind.enabled;
		cache.wind_strength = p_wind.strength;
		cache.project_effector = project;
		cache.margin = margin;
	}
	return margin;
}

double GaussianSplatSceneDirector::deformation_visibility_margin_for_renderer(const GaussianSplatRenderer *p_renderer,
		const InstanceDataGPU &p_fallback_row) {
	const ProjectSettings *settings = ProjectSettings::get_singleton();
	GaussianSplatSceneDirector *director = get_singleton();
	if (!director || !settings) {
		return _deformation_visibility_margin_locked(nullptr, p_fallback_row, gs::settings::get_wind_settings(ProjectSettings::get_singleton()),
				gs::settings::get_sphere_effector_settings(ProjectSettings::get_singleton()), 0);
	}
	GaussianSplatting::ThreadOwnedMutexLock lock(director->world_mutex);
	// Every node asks, and the two structs take 18 lookups by name. Every ProjectSettings::set_setting()
	// raises the version, also one that removes a setting with a nil value. ProjectSettings::clear() does not.
	DeformationSettings &known = director->deformation_settings;
	if (known.version != settings->get_version()) {
		known.version = settings->get_version();
		known.wind = gs::settings::get_wind_settings(ProjectSettings::get_singleton());
		known.project_effector = gs::settings::get_sphere_effector_settings(ProjectSettings::get_singleton());
	}
	return _deformation_visibility_margin_locked(p_renderer ? director->_find_world_for_renderer(p_renderer) : nullptr,
			p_fallback_row, known.wind, known.project_effector, director->deformation_pre_draw_epoch);
}

void GaussianSplatSceneDirector::_fill_instance_row(const InstanceRecord &p_record, const LocalVector<SphereEffectorSelection> &p_payload,
		InstanceDataGPU &r_entry) {
	const InstanceRecord &record = p_record;
	InstanceDataGPU &entry = r_entry;
	entry = InstanceDataGPU{};

	const Basis &basis = record.transform.basis;
	const Vector3 scale = basis.get_scale();
	const float sx = Math::abs(scale.x);
	const float sy = Math::abs(scale.y);
	const float sz = Math::abs(scale.z);
	const float uniform_scale = MAX(sx, MAX(sy, sz));

	Quaternion rotation = basis.get_rotation_quaternion().normalized();
	Quaternion inv_rotation = rotation.inverse();

	entry.rotation[0] = rotation.x;
	entry.rotation[1] = rotation.y;
	entry.rotation[2] = rotation.z;
	entry.rotation[3] = rotation.w;

	entry.inv_rotation[0] = inv_rotation.x;
	entry.inv_rotation[1] = inv_rotation.y;
	entry.inv_rotation[2] = inv_rotation.z;
	entry.inv_rotation[3] = inv_rotation.w;

	entry.translation_scale[0] = record.transform.origin.x;
	entry.translation_scale[1] = record.transform.origin.y;
	entry.translation_scale[2] = record.transform.origin.z;
	entry.translation_scale[3] = uniform_scale;

	entry.params[0] = record.opacity;
	entry.params[1] = record.lod_bias;
	entry.params[2] = record.wind_intensity;
	entry.params[3] = float(record.wind_mode);

	// GPU tag is only 32 bits; it carries a TRANSIENT truncated asset id that
	// update_instance_buffer() overwrites with the resolved dense slot. The
	// collision-free 64-bit submission identity is published in parallel via
	// r_submission_asset_ids below (and lives authoritatively in asset_records).
	entry.ids[0] = static_cast<uint32_t>(record.asset_id);
	uint32_t flags = record.flags;
	if (rotation.is_equal_approx(Quaternion())) {
		flags |= GS_INSTANCE_FLAG_ROTATION_IDENTITY;
	}
	if (Math::is_equal_approx(uniform_scale, 1.0f)) {
		flags |= GS_INSTANCE_FLAG_SCALE_IDENTITY;
	}
	if (record.transform.origin.is_zero_approx()) {
		flags |= GS_INSTANCE_FLAG_TRANSLATION_ZERO;
	}
	entry.ids[1] = (flags & GS_INSTANCE_FLAGS_MASK) | record.sort_identity_flags;

	entry.lod[0] = record.last_lod;
	entry.lod[1] = UINT32_MAX;
	entry.wind_params[0] = record.wind_direction.x;
	entry.wind_params[1] = record.wind_direction.y;
	entry.wind_params[2] = record.wind_direction.z;
	entry.wind_params[3] = record.wind_frequency;
	entry.effect_params[0] = record.effect_position_scale;
	entry.effect_params[1] = record.effect_opacity_scale;
	entry.effect_params[2] = _encode_u32_as_float_bits(_build_scene_effector_mask_for_record(record, p_payload));
	entry.effect_params[3] = float(p_payload.size());
	// ObjectID survives dense-row reorder and is already the director's HLOD
	// instance key. Publish both halves; the dense row/asset slots are transient.
	const uint64_t placement_key = uint64_t(record.node_id);
	entry.placement_key[0] = uint32_t(placement_key);
	entry.placement_key[1] = uint32_t(placement_key >> 32);
}

void GaussianSplatSceneDirector::build_hlod_instance_rows_for_renderer(const GaussianSplatRenderer *p_renderer,
		LocalVector<InstanceDataGPU> &r_rows, LocalVector<InstanceGradingGPU> &r_grading, LocalVector<uint64_t> &r_asset_ids,
		LocalVector<uint64_t> &r_instance_keys, bool p_empty_world_row) const {
	Ref<ColorGradingResource> renderer_default;
	if (p_renderer && !_is_drawing_thread()) { // There _grading_of() has the value of the frame.
		renderer_default = const_cast<GaussianSplatRenderer *>(p_renderer)->get_color_grading();
	}
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	_build_hlod_instance_rows_locked(_find_world_for_renderer(p_renderer), renderer_default, r_rows, r_grading, r_asset_ids, r_instance_keys,
			p_empty_world_row);
}

bool GaussianSplatSceneDirector::collect_hlod_shadow_caster_keys_for_renderer(const GaussianSplatRenderer *p_renderer,
		LocalVector<uint64_t> &r_keys) const {
	r_keys.clear();
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = _find_world_for_renderer(p_renderer);
	if (!world) {
		return false;
	}
	for (const InstanceRecord &record : world->instance_store.records()) {
		if (record.visible && record.casts_shadow) {
			r_keys.push_back(uint64_t(record.node_id));
		}
	}
	// #1719: a hidden world casts no shadow, as it draws no splat.
	return world->submission_store.is_active() && world->submission_store.get_record().casts_shadow &&
			world->submission_store.get_record().visible;
}

void GaussianSplatSceneDirector::collect_unprepared_instances_for_renderer(const GaussianSplatRenderer *p_renderer,
		const LocalVector<uint64_t> &p_prepared_keys, LocalVector<Plane> &r_spheres) const {
	r_spheres.clear();
	HashSet<uint64_t> prepared;
	for (uint64_t key : p_prepared_keys) {
		prepared.insert(key);
	}
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = _find_world_for_renderer(p_renderer);
	if (!world) {
		return;
	}
	for (const InstanceRecord &record : world->instance_store.records()) {
		if (!record.visible || prepared.has(uint64_t(record.node_id))) {
			continue;
		}
		const AssetRecord *asset = world->instance_store.find_asset(record.asset_id);
		if (!asset || asset->data.is_null() || asset->data->get_count() <= 0) {
			continue; // Nothing to draw.
		}
		// The same placement and bounds as a prepared row's (prepare_hlod_frame, hlod_pack_instance_assets).
		InstanceDataGPU row = {};
		_fill_instance_row(record, LocalVector<SphereEffectorSelection>(), row);
		const float scale = Math::abs(row.translation_scale[3]);
		const AABB bounds = asset->data->get_aabb();
		const Quaternion rotation(row.rotation[0], row.rotation[1], row.rotation[2], row.rotation[3]);
		const Vector3 center = rotation.xform(bounds.get_center() * scale) +
				Vector3(row.translation_scale[0], row.translation_scale[1], row.translation_scale[2]);
		r_spheres.push_back(Plane(center, (bounds.size * 0.5f).length() * scale));
	}
}

void GaussianSplatSceneDirector::set_world_submission_casts_shadow(ObjectID p_owner_id, bool p_casts_shadow) {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	SharedWorld *world = _find_world_for_world_submission(p_owner_id);
	if (world && world->submission_store.is_active()) {
		world->submission_store.mutable_record().casts_shadow = p_casts_shadow;
	}
}

void GaussianSplatSceneDirector::set_world_submission_visible(ObjectID p_owner_id, bool p_visible) {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	SharedWorld *world = _find_world_for_world_submission(p_owner_id);
	const uint64_t now = OS::get_singleton()->get_ticks_msec();
	if (world && world->submission_store.is_active() && world->submission_store.get_record().visible != p_visible) {
		WorldSubmissionRecord &record = world->submission_store.mutable_record();
		record.visible = p_visible;
		if (!p_visible) {
			record.hidden_msec = now;
			_offer_world_slot_locked(world->scenario);
		}
	}
	for (WaitingWorld &waiting : waiting_worlds) {
		if (waiting.owner_id != p_owner_id || waiting.visible == p_visible) {
			continue;
		}
		waiting.visible = p_visible;
		if (!p_visible) {
			if (waiting.hidden_msec != 0) { waiting.hidden_msec = now; } // A world that never had the place cannot flicker.
			break;
		}
		waiting.hold_until_msec = waiting.hidden_msec != 0 && now - waiting.hidden_msec < WORLD_HOLD_MSEC ? now + WORLD_HOLD_MSEC : 0;
		_offer_world_slot_locked(waiting.scenario);
		break; // The offer may have removed entries.
	}
}

bool GaussianSplatSceneDirector::is_hlod_world_visible_for_renderer(const GaussianSplatRenderer *p_renderer) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = _find_world_for_renderer(p_renderer);
	if (!world || !world->submission_store.is_active()) {
		return true;
	}
	return world->submission_store.get_record().visible;
}

bool GaussianSplatSceneDirector::update_world_submission_transform(ObjectID p_owner_id, const Transform3D &p_transform) {
	if (!gs_hlod_world_placement::transform_supported(p_transform)) {
		return false;
	}
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	SharedWorld *world = _find_world_for_world_submission(p_owner_id);
	if (!world || !world->submission_store.is_active()) {
		return false;
	}
	Transform3D &transform = world->submission_store.mutable_record().transform;
	if (transform != p_transform) {
		transform = p_transform;
		// The rows' generation (hlod_row_generation): the renderer re-uploads the rows, never rebuilds the bundle. The margin
		// does not depend on where the world is.
		world->instance_store.bump_generation_same_margin();
	}
	return true;
}

bool GaussianSplatSceneDirector::update_world_submission_settings(ObjectID p_owner_id, const WorldSettings &p_settings) {
	MutexLock submission_lock(world_submission_apply_mutex); // As submit_world_submission(): the renderer gets what the record says.
	Ref<GaussianSplatRenderer> renderer;
	GaussianSplatWorldSubmissionSettings settings;
	uint32_t values = 0;
	{
		GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
		SharedWorld *world = _find_world_for_world_submission(p_owner_id);
		if (!world || !world->submission_store.is_active()) {
			return false;
		}
		const WorldSubmissionRecord &before = world->submission_store.get_record();
		const Dictionary &old_overrides = before.desired_renderer_overrides;
		Dictionary overrides = p_settings.renderer_overrides.duplicate();
		for (const StringName &admitted : { WORLD_OVERRIDE_LOD_ENABLED(), WORLD_OVERRIDE_MAX_SPLATS() }) {
			if (old_overrides.has(admitted)) {
				overrides[admitted] = old_overrides[admitted];
			} else {
				overrides.erase(admitted);
			}
		}
		using Settings = GaussianSplatWorldSubmissionSettings;
		const struct {
			StringName key;
			Settings::Value value;
		} plain[] = {
			{ WORLD_OVERRIDE_LOD_BIAS(), Settings::LOD_BIAS },
			{ WORLD_OVERRIDE_LOD_MAX_DISTANCE(), Settings::LOD_MAX_DISTANCE },
			{ WORLD_OVERRIDE_FRUSTUM_CULLING(), Settings::FRUSTUM_CULLING },
			{ WORLD_OVERRIDE_ASYNC_UPLOAD_ENABLED(), Settings::ASYNC_UPLOAD_ENABLED },
			{ WORLD_OVERRIDE_OPACITY_MULTIPLIER(), Settings::OPACITY_MULTIPLIER },
			{ WORLD_OVERRIDE_STREAMING(), Settings::STREAMING_OVERRIDES },
		};
		for (const auto &entry : plain) {
			if (old_overrides.get(entry.key, Variant()) != overrides.get(entry.key, Variant())) { values |= entry.value; }
		}
		if (before.hlod_tau_px != p_settings.hlod_tau_px) { values |= Settings::HLOD_TAU_PX; }
		const bool row = before.wind_intensity != p_settings.wind_intensity || before.wind_mode != p_settings.wind_mode ||
				before.scene_effectors_enabled != p_settings.scene_effectors_enabled;
		if (!row && values == 0) {
			return true;
		}
		WorldSubmissionRecord &record = world->submission_store.mutable_record();
		record.desired_renderer_overrides = overrides;
		record.hlod_tau_px = p_settings.hlod_tau_px;
		record.wind_intensity = p_settings.wind_intensity;
		record.wind_mode = p_settings.wind_mode;
		record.scene_effectors_enabled = p_settings.scene_effectors_enabled;
		if (row) {
			world->instance_store.bump_generation(); // Uploads the rows again; the deformation margin depends on both, too.
		}
		RenderingServer *rs = RenderingServer::get_singleton();
		if (values != 0 && rs && !rs->is_on_render_thread()) {
			record.settings_pending |= values;
		} else if (values != 0 && world->renderer_owner.is_valid()) {
			renderer = world->renderer_owner.ref();
			settings = SubmissionStore::build_contract(record.renderer_restore_state, record);
		}
	}
	if (renderer.is_valid()) {
		renderer->apply_world_submission_settings(settings, values);
	}
	return true;
}

void GaussianSplatSceneDirector::_build_hlod_instance_rows_locked(const SharedWorld *p_world, const Ref<ColorGradingResource> &p_renderer_default,
		LocalVector<InstanceDataGPU> &r_rows, LocalVector<InstanceGradingGPU> &r_grading, LocalVector<uint64_t> &r_asset_ids,
		LocalVector<uint64_t> &r_instance_keys, bool p_empty_world_row) {
	r_rows.clear();
	r_grading.clear();
	r_asset_ids.clear();
	r_instance_keys.clear();
	const SharedWorld *world = p_world;
	if (!world) {
		return;
	}
	if (!p_empty_world_row && (!world->submission_store.is_active() ||
			!SubmissionStore::record_has_renderable_payload(world->submission_store.get_record()))) {
		return;
	}
	const Ref<ColorGradingResource> &renderer_default = p_renderer_default;
	LocalVector<SphereEffectorSelection> scene_payload;
	_build_sorted_sphere_effector_payload(*world, scene_payload);
	r_rows.reserve(world->instance_store.instance_count() + 1);
	// Row 0: the world, the row build_instance_buffer_for_renderer emits for a world without node instances, placed by the
	// world node's transform (below). In the P0-absent mode it is the identity row of an empty submission (no wind, no
	// effectors): nothing draws against it.
	InstanceDataGPU world_row = {};
	if (p_empty_world_row) {
		WorldSubmissionRecord empty_world;
		empty_world.wind_intensity = 0.0f;
		empty_world.casts_shadow = false;
		_fill_world_identity_row(empty_world, LocalVector<SphereEffectorSelection>(), world_row);
	} else {
		const WorldSubmissionRecord &record = world->submission_store.get_record();
		_fill_world_identity_row(record, scene_payload, world_row);
		// One-route PR-8: the HLOD route places the world by its node's transform (the canonical rows above and in
		// build_instance_buffer_for_renderer stay identity: those routes draw the world at its authored positions). A
		// snapshot is only ever captured for a placeable transform, and update_world_submission_transform() keeps it so.
		bool place = gs_hlod_world_placement::transform_supported(record.transform);
#ifdef TESTS_ENABLED
		// PR-8 FORCING control, a runtime switch: the world's row ignores the node transform (the world draws at its
		// authored positions, as every route did before PR-8), so the placed-world equivalence gate must turn red.
		if (OS::get_singleton() && OS::get_singleton()->get_environment("GODOTGS_TEST_WORLD_ROW_IGNORES_TRANSFORM") == "1") {
			place = false;
		}
#endif
		if (place) {
			gs_hlod_world_placement::fill_row(record.transform, world_row);
		}
	}
	r_rows.push_back(world_row);
	r_grading.push_back(_grading_of(world, nullptr, renderer_default));
	r_asset_ids.push_back(0ULL);
	r_instance_keys.push_back(0ULL);
	// Rows 1..N: the visible node instances with data, with the same skip rule and the same row and grading content as
	// build_instance_buffer_for_renderer / build_instance_grading_buffer_for_renderer (no shadow-caster filter: the HLOD
	// route refuses the shadow instance filter domain).
	// The pipeline trace's instance flags (identity-transform handling, what qa_static_fast_path pins) describe the node
	// rows this route uploads, exactly as build_instance_buffer_for_renderer records them for the canonical routes.
	const bool trace_enabled = GaussianSplatting::debug_trace_is_enabled();
	uint32_t traced_total = 0, traced_rotation_identity = 0, traced_scale_identity = 0, traced_translation_zero = 0, traced_fully_identity = 0;
	for (const InstanceRecord &record : world->instance_store.records()) {
		if (!record.visible || !record.sort_identity_refusal.is_empty()) {
			continue;
		}
		const AssetRecord *asset_record = world->instance_store.find_asset(record.asset_id);
		if (!asset_record || asset_record->data.is_null()) {
			continue;
		}
		InstanceDataGPU entry = {};
		_fill_instance_row(record, scene_payload, entry);
		r_rows.push_back(entry);
		r_grading.push_back(_grading_of(world, &record, renderer_default));
		r_asset_ids.push_back(record.asset_id);
		r_instance_keys.push_back(uint64_t(record.node_id));
		if (trace_enabled) {
			const uint32_t flags = entry.ids[1];
			const bool rotation_identity = (flags & GS_INSTANCE_FLAG_ROTATION_IDENTITY) != 0u;
			const bool scale_identity = (flags & GS_INSTANCE_FLAG_SCALE_IDENTITY) != 0u;
			const bool translation_zero = (flags & GS_INSTANCE_FLAG_TRANSLATION_ZERO) != 0u;
			++traced_total;
			traced_rotation_identity += rotation_identity ? 1u : 0u;
			traced_scale_identity += scale_identity ? 1u : 0u;
			traced_translation_zero += translation_zero ? 1u : 0u;
			traced_fully_identity += (rotation_identity && scale_identity && translation_zero) ? 1u : 0u;
		}
	}
	if (trace_enabled && traced_total > 0) {
		GaussianSplatting::debug_trace_record_instance_flags(traced_total, traced_rotation_identity, traced_scale_identity,
				traced_translation_zero, traced_fully_identity);
	}
}

String GaussianSplatSceneDirector::get_hlod_instance_refusal_for_node(ObjectID p_node_id) const {
	Ref<GaussianSplatRenderer> renderer;
	{
		GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
		const SharedWorld *world = const_cast<GaussianSplatSceneDirector *>(this)->_find_world_for_instance(p_node_id);
		if (!world) {
			return String();
		}
        const InstanceRecord *record = world->instance_store.find(p_node_id);
        if (record && !record->sort_identity_refusal.is_empty()) { return record->sort_identity_refusal; }
		renderer = world->renderer_owner.ref();
	}
	return renderer.is_valid() ? renderer->get_hlod_instance_refusal(uint64_t(p_node_id)) : String();
}

void GaussianSplatSceneDirector::build_instance_buffer_for_renderer(const GaussianSplatRenderer *p_renderer,
		LocalVector<InstanceDataGPU> &out, bool p_shadow_casters_only,
		LocalVector<uint64_t> *r_submission_asset_ids) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	out.clear();
	if (r_submission_asset_ids) {
		r_submission_asset_ids->clear();
	}

	const SharedWorld *world = _find_world_for_renderer(p_renderer);
	if (!world) {
		return;
	}

	// Build the scene-effector payload once up front so the world-submission
	// shim (below) and the per-instance path (further down) can encode masks
	// against the same slot ordering.
	LocalVector<SphereEffectorSelection> scene_payload;
	_build_sorted_sphere_effector_payload(*world, scene_payload);

	// World submission instance: when the world has an active world submission with
	// renderable data and no normal instances, produce a proper identity-transform
	// instance referencing the primary asset (id=0).  This replaces the synthetic
	// fallback shim that render_streaming_orchestrator previously injected.
	if (world->instance_store.is_empty()) {
		if (world->submission_store.is_active() &&
				SubmissionStore::record_has_renderable_payload(world->submission_store.get_record())) {
			InstanceDataGPU entry = {};
			_fill_world_identity_row(world->submission_store.get_record(), scene_payload, entry);
			if (p_shadow_casters_only) { entry.ids[1] |= GS_INSTANCE_FLAG_SHADOW_PASS; }
            out.push_back(entry);
			if (r_submission_asset_ids) {
				// Primary/world-submission asset id is 0 (kPrimary*AssetId).
				r_submission_asset_ids->push_back(0ULL);
			}
		}
		return;
	}

	const bool log_enabled = _is_scene_director_log_enabled();
	const bool trace_enabled = GaussianSplatting::debug_trace_is_enabled();
	out.reserve(world->instance_store.instance_count());
	uint32_t skipped_instances = 0;
	uint32_t traced_total = 0;
	uint32_t traced_rotation_identity = 0;
	uint32_t traced_scale_identity = 0;
	uint32_t traced_translation_zero = 0;
	uint32_t traced_fully_identity = 0;
	for (const InstanceRecord &record : world->instance_store.records()) {
		if (!record.visible || record.frustum_culled || !record.sort_identity_refusal.is_empty()) {
			continue;
		}
		if (p_shadow_casters_only && !record.casts_shadow) {
			continue;
		}
		const AssetRecord *asset_record = world->instance_store.find_asset(record.asset_id);
		if (!asset_record || asset_record->data.is_null()) {
			if (log_enabled) {
				GS_LOG_RENDERER_DEBUG(vformat("[InstanceBuffer] SKIP asset_id=%s record=%s data=%s",
						String::num_uint64(record.asset_id),
						asset_record ? "found" : "NULL",
						(asset_record && asset_record->data.is_valid()) ? "valid" : "null"));
			}
			skipped_instances++;
			continue;
		}
		InstanceDataGPU entry = {};
		_fill_instance_row(record, scene_payload, entry);
		const uint32_t flags = entry.ids[1];

		if (p_shadow_casters_only) { entry.ids[1] |= GS_INSTANCE_FLAG_SHADOW_PASS; }
            out.push_back(entry);
		if (r_submission_asset_ids) {
			r_submission_asset_ids->push_back(record.asset_id);
		}
		if (trace_enabled) {
			const bool rotation_identity = (flags & GS_INSTANCE_FLAG_ROTATION_IDENTITY) != 0u;
			const bool scale_identity = (flags & GS_INSTANCE_FLAG_SCALE_IDENTITY) != 0u;
			const bool translation_zero = (flags & GS_INSTANCE_FLAG_TRANSLATION_ZERO) != 0u;
			traced_total++;
			traced_rotation_identity += rotation_identity ? 1u : 0u;
			traced_scale_identity += scale_identity ? 1u : 0u;
			traced_translation_zero += translation_zero ? 1u : 0u;
			traced_fully_identity += (rotation_identity && scale_identity && translation_zero) ? 1u : 0u;
		}
		if (log_enabled) {
			GS_LOG_RENDERER_DEBUG(vformat("[InstanceBuffer] idx=%d node=%s asset=%s lod=%u flags=0x%08X pos=(%.3f,%.3f,%.3f) scale=%.3f",
					out.size() - 1,
					String::num_uint64((uint64_t)record.node_id), String::num_uint64(record.asset_id), record.last_lod, record.flags,
					entry.translation_scale[0], entry.translation_scale[1], entry.translation_scale[2], entry.translation_scale[3]));
		}
	}

	if (log_enabled) {
		GS_LOG_RENDERER_DEBUG(vformat("[InstanceBuffer] total_instances=%d (world=%d)",
				out.size(), world->instance_store.instance_count()));
	}

	if (trace_enabled) {
		GaussianSplatting::debug_trace_record_instance_buffer(out.size(), world->instance_store.instance_count(), skipped_instances);
		GaussianSplatting::debug_trace_record_instance_flags(traced_total, traced_rotation_identity, traced_scale_identity,
				traced_translation_zero, traced_fully_identity);
		if (skipped_instances > 0 || out.size() != world->instance_store.instance_count()) {
			GaussianSplatting::debug_trace_record_event("instance_buffer",
					vformat("build out=%d world=%d skipped=%d",
							out.size(), world->instance_store.instance_count(), skipped_instances),
					skipped_instances > 0);
		}
	}
}

// Shared grading→GPU conversion. Mirrors the enabled/disabled logic used by
// TileRenderParamsBuilder::build_params so the binding-stage shader sees identical
// parameter semantics whether it reads the legacy UBO default or the new SSBO.
void GaussianSplatSceneDirector::fill_instance_grading_entry(const Ref<ColorGradingResource> &p_grading, InstanceGradingGPU &r_entry) {
	if (p_grading.is_valid() && p_grading->get_enabled()) {
		r_entry.primary[0] = 1.0f; // enabled = true
		r_entry.primary[1] = p_grading->get_exposure();
		r_entry.primary[2] = p_grading->get_contrast();
		r_entry.primary[3] = p_grading->get_saturation();
		r_entry.secondary[0] = p_grading->get_temperature();
		r_entry.secondary[1] = p_grading->get_tint();
		r_entry.secondary[2] = p_grading->get_hue_shift();
		r_entry.secondary[3] = 0.0f; // reserved
	} else {
		r_entry.primary[0] = 0.0f; // enabled = false
		r_entry.primary[1] = 0.0f; // exposure = 0
		r_entry.primary[2] = 1.0f; // contrast = 1
		r_entry.primary[3] = 1.0f; // saturation = 1
		r_entry.secondary[0] = 0.0f; // temperature
		r_entry.secondary[1] = 0.0f; // tint
		r_entry.secondary[2] = 0.0f; // hue_shift
		r_entry.secondary[3] = 0.0f; // reserved
	}
}

// The grading of one row: the node's own or the renderer's default. In the drawn state both are values of the frame, because a
// resource can be edited while the frame is drawn.
InstanceGradingGPU GaussianSplatSceneDirector::_grading_of(const SharedWorld *p_world, const InstanceRecord *p_record,
		const Ref<ColorGradingResource> &p_renderer_default) {
	const bool own = p_record && p_record->color_grading.is_valid();
	if (p_world && p_world->drawn) {
		return own ? p_record->drawn_grading : p_world->drawn_default_grading;
	}
	InstanceGradingGPU grading = {};
	fill_instance_grading_entry(own ? p_record->color_grading : p_renderer_default, grading);
	return grading;
}

void GaussianSplatSceneDirector::build_instance_grading_buffer_for_renderer(const GaussianSplatRenderer *p_renderer,
		LocalVector<InstanceGradingGPU> &out, bool p_shadow_casters_only) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	out.clear();

	const SharedWorld *world = _find_world_for_renderer(p_renderer);
	// Renderer-wide fallback; mirrors the legacy single-slot RenderConfig::color_grading
	// semantics when a record has no per-instance grading ref. Passed by value to the
	// helper so the renderer read is confined to this function.
	Ref<ColorGradingResource> renderer_default;
	if (p_renderer && !_is_drawing_thread()) { // There _grading_of() has the value of the frame.
		renderer_default = const_cast<GaussianSplatRenderer *>(p_renderer)->get_color_grading();
	}

	if (!world) {
		return;
	}

	// World-submission single-instance shim: mirrors the same path in
	// build_instance_buffer_for_renderer so the shader always has a 1-row
	// grading buffer indexable at splat_ref.instance_id == 0.
	if (world->instance_store.is_empty()) {
		if (world->submission_store.is_active() &&
				SubmissionStore::record_has_renderable_payload(world->submission_store.get_record())) {
			out.push_back(_grading_of(world, nullptr, renderer_default));
		}
		return;
	}

	out.reserve(world->instance_store.instance_count());
	for (const InstanceRecord &record : world->instance_store.records()) {
		if (!record.visible || record.frustum_culled || !record.sort_identity_refusal.is_empty()) {
			continue;
		}
		if (p_shadow_casters_only && !record.casts_shadow) {
			continue;
		}
		const AssetRecord *asset_record = world->instance_store.find_asset(record.asset_id);
		if (!asset_record || asset_record->data.is_null()) {
			// Must match build_instance_buffer_for_renderer's skip logic exactly
			// so rows stay 1:1 with instance_id.
			continue;
		}
		out.push_back(_grading_of(world, &record, renderer_default));
	}
}

bool GaussianSplatSceneDirector::update_instance_color_grading(ObjectID p_node_id,
		const Ref<ColorGradingResource> &p_grading, bool p_force_refresh) {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	SharedWorld *world = _find_world_for_instance(p_node_id);
	if (!world) {
		return false;
	}
	InstanceRecord *record_ptr = world->instance_store.find_mutable(p_node_id);
	if (!record_ptr) {
		return false;
	}
	InstanceRecord &record = *record_ptr;
	const bool ref_changed = record.color_grading != p_grading;
	if (!ref_changed && !p_force_refresh) {
		// Per-frame apply / repeat-push path on an unchanged ref. Skip the
		// generation bump entirely — every frame would otherwise bust sort/
		// raster caches just because an unrelated setting re-ran settings apply.
		return true;
	}
	record.color_grading = p_grading;
	record.dirty = true;
	// Bump the instance generation so downstream caches (sort/raster) see the
	// change. Fires when the ref actually changes, or when the caller explicitly
	// asserts "values behind this ref just mutated" via p_force_refresh=true
	// (used by the ColorGradingResource `changed` signal handler for slider edits).
	world->instance_store.bump_generation();
	return true;
}

Ref<ColorGradingResource> GaussianSplatSceneDirector::get_instance_color_grading(ObjectID p_node_id) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = const_cast<GaussianSplatSceneDirector *>(this)->_find_world_for_instance(p_node_id);
	if (!world) {
		return Ref<ColorGradingResource>();
	}
	const InstanceRecord *record_ptr = world->instance_store.find(p_node_id);
	if (!record_ptr) {
		return Ref<ColorGradingResource>();
	}
	return record_ptr->color_grading;
}

void GaussianSplatSceneDirector::invalidate_grading_for_renderer(const GaussianSplatRenderer *p_renderer) {
	// Always bump the renderer-wide grading defaults counter, even when there is
	// no SharedWorld for this renderer. Renderer-only / direct-data flows (no
	// director instances) need this so the streaming upload fingerprint changes
	// on default grading edits — their fallback rows read from the renderer's
	// get_color_grading() value and must refresh.
	if (p_renderer) {
		// Atomic increment — the streaming orchestrator reads this from the
		// render thread to compute upload fingerprints without holding the
		// director's world_mutex. Relaxed ordering is fine: the counter is
		// a monotonic "did anything change since last frame" beacon.
		const_cast<GaussianSplatRenderer *>(p_renderer)
				->get_resource_state().instance_grading_defaults_generation
				.fetch_add(1, std::memory_order_relaxed);
	}
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	SharedWorld *world = const_cast<SharedWorld *>(_find_world_for_renderer(p_renderer));
	if (!world) {
		return;
	}
	// Bump the instance generation so build_instance_grading_buffer_for_renderer
	// re-runs next frame. Records without per-instance grading fall back to the
	// renderer-wide default at build time, so those rows need to re-upload when
	// the default changes even though no per-instance ref mutated.
	world->instance_store.bump_generation();
}

uint64_t GaussianSplatSceneDirector::compute_color_grading_signature_for_renderer(
		const GaussianSplatRenderer *p_renderer, bool p_shadow_casters_only) const {
	// FNV-1a-esque rolling hash over every per-instance grading tied to the renderer,
	// including the renderer-wide default used as the fallback. The sort/raster cache
	// invalidation path hashes this in, so any node grading edit busts the cache.
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	uint64_t seed = 1469598103934665603ull;
	auto mix_u64 = [&](uint64_t v) {
		seed ^= v;
		seed *= 1099511628211ull;
	};
	auto mix_f = [&](float f) {
		union {
			float f;
			uint32_t u;
		} c = { f };
		mix_u64(uint64_t(c.u));
	};
	auto mix_grading = [&](const Ref<ColorGradingResource> &p_identity, const InstanceGradingGPU &p_values) {
		mix_u64(reinterpret_cast<uint64_t>(p_identity.ptr()));
		for (int i = 0; i < 4; ++i) {
			mix_f(p_values.primary[i]);
			mix_f(p_values.secondary[i]);
		}
	};

	Ref<ColorGradingResource> renderer_default;
	if (p_renderer && !_is_drawing_thread()) { // There _grading_of() has the value of the frame.
		renderer_default = const_cast<GaussianSplatRenderer *>(p_renderer)->get_color_grading();
	}
	const SharedWorld *world = _find_world_for_renderer(p_renderer);
	mix_grading(renderer_default, _grading_of(world, nullptr, renderer_default));
	if (!world) {
		return seed;
	}

	if (world->instance_store.is_empty()) {
		// World-submission shim uses the renderer default; already mixed.
		return seed;
	}

	for (const InstanceRecord &record : world->instance_store.records()) {
		// Mirror the visibility/shadow/asset filters from
		// build_instance_grading_buffer_for_renderer so signature reflects the exact
		// set of gradings the shader will actually see. Without the shadow filter,
		// grading edits on non-shadow-caster nodes would spuriously bust the shadow
		// sort/raster cache.
		if (!record.visible || record.frustum_culled || !record.sort_identity_refusal.is_empty()) {
			continue;
		}
		if (p_shadow_casters_only && !record.casts_shadow) {
			continue;
		}
		const AssetRecord *asset_record = world->instance_store.find_asset(record.asset_id);
		if (!asset_record || asset_record->data.is_null()) {
			continue;
		}
		mix_grading(record.color_grading.is_valid() ? record.color_grading : renderer_default, _grading_of(world, &record, renderer_default));
	}
	return seed;
}

void GaussianSplatSceneDirector::collect_instance_node_ids_for_renderer(const GaussianSplatRenderer *p_renderer,
		LocalVector<ObjectID> &r_node_ids) const {
	r_node_ids.clear();
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = _find_world_for_renderer(p_renderer);
	if (!world) {
		return;
	}
	const LocalVector<InstanceRecord> &instance_records = world->instance_store.records();
	r_node_ids.reserve(instance_records.size());
	for (uint32_t i = 0; i < instance_records.size(); i++) {
		const ObjectID node_id = instance_records[i].node_id;
		if (node_id == ObjectID()) {
			continue;
		}
		r_node_ids.push_back(node_id);
	}
}

// #839 round 3, thread C. Plain function pointer, installed once from
// register_types.cpp and cleared at module shutdown, so there is no lifetime
// question: it points at a static member of GaussianSplatNode3D, not at any
// instance. Null (no node layer registered, or post-teardown) is a no-op.
static GaussianSplatSceneDirector::RendererDebugHudSourcesChangedCallback g_renderer_debug_hud_sources_changed_callback = nullptr;

void GaussianSplatSceneDirector::set_renderer_debug_hud_sources_changed_callback(RendererDebugHudSourcesChangedCallback p_callback) {
	g_renderer_debug_hud_sources_changed_callback = p_callback;
}

void GaussianSplatSceneDirector::notify_renderer_debug_hud_sources_changed(GaussianSplatRenderer *p_renderer) {
	if (!p_renderer || !g_renderer_debug_hud_sources_changed_callback) {
		return;
	}
	g_renderer_debug_hud_sources_changed_callback(p_renderer);
}

uint64_t GaussianSplatSceneDirector::get_instance_generation_for_renderer(const GaussianSplatRenderer *p_renderer) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = _find_world_for_renderer(p_renderer);
	if (!world) {
		return 0;
	}
	return world->instance_store.generation();
}

uint64_t GaussianSplatSceneDirector::get_instance_asset_generation_for_renderer(const GaussianSplatRenderer *p_renderer) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = _find_world_for_renderer(p_renderer);
	if (!world) {
		return 0;
	}
	return world->instance_store.asset_generation();
}

uint64_t GaussianSplatSceneDirector::get_instance_canonical_asset_generation_for_renderer(const GaussianSplatRenderer *p_renderer) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = _find_world_for_renderer(p_renderer);
	if (!world) {
		return 0;
	}
	return world->instance_store.canonical_asset_generation();
}

uint32_t GaussianSplatSceneDirector::get_instance_count_for_renderer(const GaussianSplatRenderer *p_renderer) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = _find_world_for_renderer(p_renderer);
	if (!world) {
		return 0;
	}
	return world->instance_store.instance_count();
}

void GaussianSplatSceneDirector::register_sphere_effector(ObjectID p_effector_id, const Transform3D &p_transform,
		float p_radius, float p_strength, float p_falloff, float p_frequency, bool p_enabled,
		bool p_affect_position, bool p_affect_opacity, float p_opacity_strength, float p_target_opacity,
		uint32_t p_layer_mask, uint32_t p_scope_mode, ObjectID p_scope_root_id, int32_t p_priority) {
	update_sphere_effector(p_effector_id, p_transform, p_radius, p_strength, p_falloff, p_frequency,
			p_enabled, p_affect_position, p_affect_opacity, p_opacity_strength, p_target_opacity,
			p_layer_mask, p_scope_mode, p_scope_root_id, p_priority);
}

void GaussianSplatSceneDirector::update_sphere_effector(ObjectID p_effector_id, const Transform3D &p_transform,
		float p_radius, float p_strength, float p_falloff, float p_frequency, bool p_enabled,
		bool p_affect_position, bool p_affect_opacity, float p_opacity_strength, float p_target_opacity,
		uint32_t p_layer_mask, uint32_t p_scope_mode, ObjectID p_scope_root_id, int32_t p_priority) {
	_ensure_deformation_pre_draw_connected();
	if (p_effector_id == ObjectID()) {
		return;
	}

	// #611/#628: declared before the lock so the blocking teardown of any renderer
	// the prune below frees runs only after world_mutex is released. The
	// RendererContractWorkQueue owns the release vector the prune fills; see the header.
	RendererContractWorkQueue deferred_renderer_work;
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	SharedWorld *target_world = _get_world_for_effector(p_effector_id);
	SharedWorld *existing_world = _find_world_for_effector(p_effector_id);
	if (!target_world) {
		target_world = existing_world;
	}
	if (!target_world) {
		return;
	}

	auto remove_effector_from_world = [&](SharedWorld *p_world) {
		if (!p_world) {
			return;
		}
		if (!p_world->sphere_effector_store.remove(p_effector_id)) {
			return;
		}
		p_world->sphere_effector_store.bump_generation();
		_prune_world_if_unused(p_world->scenario, deferred_renderer_work.release_vector());
	};

	if (existing_world && existing_world != target_world) {
		remove_effector_from_world(existing_world);
	}

	const String effector_context = "sphere effector " + String::num_uint64((uint64_t)p_effector_id);
	const float radius = _sanitize_non_negative_float(p_radius, 0.0f, effector_context, "radius");
	const float strength = _sanitize_finite_float(p_strength, 0.0f, effector_context, "strength");
	const float falloff = _sanitize_min_float(p_falloff, 2.0f, 0.001f, effector_context, "falloff");
	const float frequency = _sanitize_min_float(p_frequency, 2.0f, 0.1f, effector_context, "frequency");
	const float opacity_strength = CLAMP(
			_sanitize_finite_float(p_opacity_strength, 1.0f, effector_context, "opacity_strength"),
			0.0f, 1.0f);
	if (!Math::is_equal_approx(opacity_strength, p_opacity_strength) && Math::is_finite(p_opacity_strength)) {
		WARN_PRINT(vformat("[GaussianSplatSceneDirector] opacity_strength for %s was clamped to [0, 1].", effector_context));
	}
	const float target_opacity = CLAMP(
			_sanitize_finite_float(p_target_opacity, 0.0f, effector_context, "target_opacity"),
			0.0f, 1.0f);
	if (!Math::is_equal_approx(target_opacity, p_target_opacity) && Math::is_finite(p_target_opacity)) {
		WARN_PRINT(vformat("[GaussianSplatSceneDirector] target_opacity for %s was clamped to [0, 1].", effector_context));
	}
	uint32_t scope_mode = p_scope_mode;
	if (scope_mode > SPHERE_EFFECTOR_SCOPE_EXPLICIT_ROOT) {
		WARN_PRINT(vformat("[GaussianSplatSceneDirector] Invalid scope_mode %u for %s; falling back to SUBTREE.",
				scope_mode, effector_context));
		scope_mode = SPHERE_EFFECTOR_SCOPE_SUBTREE;
	}
	if (scope_mode == SPHERE_EFFECTOR_SCOPE_EXPLICIT_ROOT && p_scope_root_id == ObjectID()) {
		WARN_PRINT(vformat("[GaussianSplatSceneDirector] Explicit scope requested for %s without a scope root. The effector will not match until a root is provided.",
				effector_context));
	}

	if (SphereEffectorRecord *record_ptr = target_world->sphere_effector_store.find_mutable(p_effector_id)) {
		SphereEffectorRecord &record = *record_ptr;
		bool dirty = false;
		if (record.transform != p_transform) { // Exactly, as in update_instance_transform().
			record.transform = p_transform;
			dirty = true;
		}
		if (!Math::is_equal_approx(record.radius, radius)) {
			record.radius = radius;
			dirty = true;
		}
		if (!Math::is_equal_approx(record.strength, strength)) {
			record.strength = strength;
			dirty = true;
		}
		if (!Math::is_equal_approx(record.falloff, falloff)) {
			record.falloff = falloff;
			dirty = true;
		}
		if (!Math::is_equal_approx(record.frequency, frequency)) {
			record.frequency = frequency;
			dirty = true;
		}
		if (!Math::is_equal_approx(record.opacity_strength, opacity_strength)) {
			record.opacity_strength = opacity_strength;
			dirty = true;
		}
		if (!Math::is_equal_approx(record.target_opacity, target_opacity)) {
			record.target_opacity = target_opacity;
			dirty = true;
		}
		if (record.enabled != p_enabled) {
			record.enabled = p_enabled;
			dirty = true;
		}
		if (record.affect_position != p_affect_position) {
			record.affect_position = p_affect_position;
			dirty = true;
		}
		if (record.affect_opacity != p_affect_opacity) {
			record.affect_opacity = p_affect_opacity;
			dirty = true;
		}
		if (record.layer_mask != p_layer_mask) {
			record.layer_mask = p_layer_mask;
			dirty = true;
		}
		if (record.scope_mode != scope_mode) {
			record.scope_mode = scope_mode;
			dirty = true;
		}
		if (record.scope_root_id != p_scope_root_id) {
			record.scope_root_id = p_scope_root_id;
			dirty = true;
		}
		if (record.priority != p_priority) {
			record.priority = p_priority;
			dirty = true;
		}
		if (dirty) {
			target_world->sphere_effector_store.bump_generation();
		}
		return;
	}

	SphereEffectorRecord record;
	record.effector_id = p_effector_id;
	record.transform = p_transform;
	record.radius = radius;
	record.strength = strength;
	record.falloff = falloff;
	record.frequency = frequency;
	record.opacity_strength = opacity_strength;
	record.target_opacity = target_opacity;
	record.layer_mask = p_layer_mask;
	record.scope_mode = scope_mode;
	record.scope_root_id = p_scope_root_id;
	record.priority = p_priority;
	record.enabled = p_enabled;
	record.affect_position = p_affect_position;
	record.affect_opacity = p_affect_opacity;

	// append() stamps registration_serial (from the store-owned counter) and the
	// lookup slot before storing the copy, matching the prior inline order.
	target_world->sphere_effector_store.append(record);
	target_world->sphere_effector_store.bump_generation();
}

void GaussianSplatSceneDirector::unregister_sphere_effector(ObjectID p_effector_id) {
	if (p_effector_id == ObjectID()) {
		return;
	}

	// #611/#628: declared before the lock so the blocking teardown of any renderer
	// the prune below frees runs only after world_mutex is released. The
	// RendererContractWorkQueue owns the release vector the prune fills; see the header.
	RendererContractWorkQueue deferred_renderer_work;
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	SharedWorld *world = _find_world_for_effector(p_effector_id);
	if (!world) {
		return;
	}

	if (!world->sphere_effector_store.remove(p_effector_id)) {
		return;
	}
	world->sphere_effector_store.bump_generation();
	_prune_world_if_unused(world->scenario, deferred_renderer_work.release_vector());
}

bool GaussianSplatSceneDirector::submit_world_submission(const WorldSubmission &p_submission) {
	_ensure_deformation_pre_draw_connected();
	if (p_submission.owner_id == ObjectID() || !p_submission.scenario.is_valid()) {
		return false;
	}

	// Runtime world path: renderer mutation, ownership arbitration, and rollback stay centralized here.
	//
	// #611 PR B2 — THREE-PHASE STRUCTURE. This function used to hold `world_mutex`
	// across `_apply_world_submission_to_renderer`, which reaches a *blocking*
	// render-thread dispatch while the render thread needs that same mutex inside
	// the `*_for_renderer` builders. Every other such site is now deferred past the
	// unlock (PR A, PR B1); this one cannot be, because its result gates the
	// commit/reject decision and a destructor cannot feed a value back into a
	// function that has already chosen its return value.
	//
	//   Phase 1  arbitrate  under world_mutex   -- decide, snapshot, build contract
	//   Phase 2  apply      world_mutex RELEASED -- the blocking dispatch
	//   Phase 3  commit     under world_mutex   -- RE-VALIDATE, then commit or reject
	//
	// serialized end-to-end by `world_submission_apply_mutex`, which the render
	// thread never acquires and which is always taken before `world_mutex`.
	//
	// Phase 0: serialize. Two concurrent submissions must not interleave their
	// phases, or the committed record could be one whose contract was not the last
	// applied to the renderer. Declared FIRST so it is released LAST — after the
	// deferred queue below has flushed.
	MutexLock submission_lock(world_submission_apply_mutex);
	_make_way_for_visible_world(p_submission);

	// #611: declared before every lock scope below so the apply that
	// _get_or_create_world_for_scenario may queue (when it lazily creates this
	// world's renderer), and the rollback queued on the reject paths, dispatch to
	// the render thread only after world_mutex is released. See
	// RendererContractWorkQueue in the header for the ordering rules.
	RendererContractWorkQueue deferred_renderer_work;

	const RID scenario = p_submission.scenario;
	// Carried across the phases. Deliberately NOT a `SharedWorld *`: no pointer
	// into `worlds` survives the unlocked gap (the world may be pruned, and an
	// insert may rehash the map), which is why phase 3 re-looks-up by scenario RID.
	Ref<GaussianSplatRenderer> target_renderer;
	SubmissionStore::WorldSubmissionRecord candidate_record;
	GaussianSplatRenderer::WorldSubmissionRuntimeStateSnapshot target_previous_renderer_state;
	GaussianSplatRenderer::WorldSubmissionContract contract;
	bool needs_apply = false;

	// ---------------- Phase 1: arbitrate, under world_mutex ----------------
	{
		GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
		SharedWorld *world = _get_or_create_world_for_scenario(scenario, true, &deferred_renderer_work);
		if (!world) {
			return false;
		}

		const SubmissionStore::WorldSubmissionRecord target_previous_record = world->submission_store.get_record();
		const bool same_owner = target_previous_record.active && target_previous_record.owner_id == p_submission.owner_id;
		if (target_previous_record.active && !same_owner) {
			if (_is_world_submission_owner_live(world->submission_store.owner_id())) {
				// Arbitration reject. No renderer mutation has happened, so there is
				// nothing to roll back — and the apply that
				// _get_or_create_world_for_scenario may have queued is still the
				// correct one (the previous record is still live), so it is
				// deliberately left to flush.
				_wait_for_world_slot_locked(p_submission);
				return false;
			}
		}
		if (!same_owner) {
			// The place is free, or its world is about to be freed. A world that has waited for it longer goes first, but a
			// visible one before a hidden one.
			const WaitingWorld *next = _next_waiting_world_locked(scenario);
			const ObjectID *returning = returning_worlds.getptr(scenario);
			if (next && next->owner_id != p_submission.owner_id && (next->visible || !p_submission.visible) &&
					!(returning && *returning == p_submission.owner_id)) {
				_wait_for_world_slot_locked(p_submission);
				_offer_world_slot_locked(scenario);
				return false;
			}
		}

		target_previous_renderer_state = world->renderer_owner.is_valid()
				? world->renderer_owner.ref()->snapshot_world_submission_runtime_state()
				: GaussianSplatRenderer::WorldSubmissionRuntimeStateSnapshot();
		SubmissionStore::store_submission(candidate_record, p_submission);
		if (same_owner) {
			candidate_record.hidden_msec = target_previous_record.hidden_msec;
			candidate_record.warned_keeps_edits = target_previous_record.warned_keeps_edits;
		}
		candidate_record.renderer_restore_state = target_previous_record.active
				? (target_previous_record.renderer_restore_state.valid
						? target_previous_record.renderer_restore_state
						: target_previous_renderer_state)
				: target_previous_renderer_state;

		// Mirrors _apply_world_submission_to_renderer's early-out: an inactive
		// record or a renderer-less world applies nothing and is not a failure.
		if (candidate_record.active && world->renderer_owner.is_valid()) {
			// A strong Ref, so the renderer cannot be freed under phase 2 if this
			// world is pruned in the gap. See the prune retry at the end of this
			// function for the reference-count consequence of holding it.
			target_renderer = world->renderer_owner.ref();
			contract = SubmissionStore::build_contract(candidate_record.renderer_restore_state, candidate_record);
			needs_apply = true;
		}
	}

	// ---------------- Phase 2: apply, with world_mutex RELEASED ----------------
	// This is the whole point of the restructure: the blocking render-thread
	// dispatch now happens with the mutex the render thread needs left free.
	Error apply_error = needs_apply
			? _apply_world_submission_contract_unlocked(target_renderer, contract)
			: OK;
#if defined(TESTS_ENABLED) || defined(TOOLS_ENABLED)
	if (test_next_submission_error != OK) {
		apply_error = test_next_submission_error;
		test_next_submission_error = OK;
	}
#endif
	const bool applied = apply_error == OK;

	// ---------------- Phase 3: commit, under world_mutex ----------------
	//
	// RE-VALIDATION. Phase 1's arbitration was true when it was made, and it is
	// still true with respect to other submissions (they are serialized behind
	// `submission_lock`). It is NOT necessarily still true with respect to
	// everything else that can run on the main thread while phase 2 was unlocked,
	// so each fact phase 1 relied on is re-established here rather than assumed:
	//
	//   R1  the world still exists          -- re-looked-up by scenario RID, because
	//                                          it may have been pruned and because
	//                                          a rehash invalidates stale pointers.
	//   R2  it still has the SAME renderer  -- phase 2 mutated `target_renderer`;
	//                                          if the world's renderer was swapped,
	//                                          committing would record a contract
	//                                          the live renderer never received.
	//   R3  the submission slot is still    -- a different, live owner may have
	//       ours to take                       taken it in the gap; stomping it
	//                                          would silently evict a live world.
	//   R4  the owner's previous world      -- re-resolved, not carried from phase
	//       is re-resolved                     1: the owner may have been re-homed.
	//
	// When re-validation fails the outcome is the SAME as an apply failure —
	// rollback and reject — because the renderer has already been mutated and we
	// have decided not to commit. That is deliberate: it keeps `false` meaning
	// exactly one thing to GaussianSplatWorld3D ("your submission was not
	// installed, and the renderer was put back"), rather than inventing a third
	// outcome the caller has no handling for.
	bool committed = false;
	{
		GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
		SharedWorld *world = world_registry.find(scenario); // R1
		const bool world_still_valid = world != nullptr;
		// R2: pointer identity, not Ref equality — we care whether this is the very
		// object phase 2 dispatched against.
		//
		// SCOPED TO `needs_apply` DELIBERATELY. When phase 2 dispatched nothing
		// (the world had no renderer, the only way needs_apply is false — see
		// SubmissionStore::store_submission, which always sets active = true), there is
		// no mutation for a renderer swap to invalidate, and the commit is pure
		// bookkeeping. Checking identity anyway would reject whenever a renderer
		// merely *appeared* in the gap, and a rejection is not a retry: it reads to
		// GaussianSplatWorld3D as "another world owns this scenario"
		// (nodes/gaussian_splat_world_3d.cpp), which stops it registering until some
		// unrelated event re-triggers _resubmit_world_submission_if_registered().
		// Inventing that stall would be worse than the inversion being fixed here.
		//
		// It also keeps every headless lane bit-identical to the pre-change
		// behaviour: with no RenderingDevice no world ever has a renderer, so
		// needs_apply is always false and this check never runs.
		const bool renderer_unchanged = !needs_apply ||
				(world_still_valid && world->renderer_owner.ptr() == target_renderer.ptr());
		bool slot_still_available = false;
		// Another world is still registered. It stays, or it is about to be freed: then its level still counts in the
		// renderer's memory budget, and what was refused beside it may fit once it is gone.
		bool another_registered = false;
		bool still_drawn = false; // This world itself, with what it submitted before.
		if (world_still_valid) {
			// R3: re-run phase 1's arbitration predicate against the CURRENT record.
			const SubmissionStore::WorldSubmissionRecord &current = world->submission_store.get_record();
			const bool same_owner = current.active && current.owner_id == p_submission.owner_id;
			another_registered = current.active && !same_owner;
			still_drawn = same_owner;
			slot_still_available = !another_registered || !_is_world_submission_owner_live(current.owner_id);
		}

		if (applied && world_still_valid && renderer_unchanged && slot_still_available) {
			// #611: if _get_or_create_world_for_scenario lazily created this world's
			// renderer in phase 1, it queued an apply of the PREVIOUS record. The
			// commit about to be made supersedes it, and the queue flushes after
			// world_mutex is released, so leaving it in place would re-apply the old
			// contract on top of the new one. On every failure exit the previous
			// record is still the live one, so their queued apply is correct and is
			// deliberately left alone.
			//
			// ORDER: cancel() clears the ENTIRE queue, so it must run BEFORE the
			// previous-world restore is queued below — otherwise it would silently
			// drop that restore too, and the evicted world's renderer would keep a
			// contract it no longer owns.
			deferred_renderer_work.cancel();

			// R4: re-resolve the owner's previous world under this lock rather than
			// carrying phase 1's pointer across the gap.
			SharedWorld *previous_world = _find_world_for_world_submission(p_submission.owner_id);
			if (previous_world && previous_world != world) {
				// Read the restore state BEFORE clearing the record it lives in.
				// Result-discarded restore, so it fits the deferral pattern exactly and
				// goes on the queue instead of dispatching under the lock.
				deferred_renderer_work.queue_restore(previous_world->renderer_owner.ref(),
						previous_world->submission_store.get_record().renderer_restore_state);
				previous_world->submission_store.reset();
				_offer_world_slot_locked(previous_world->scenario);
			}
			_stop_waiting_locked(p_submission.owner_id);
			returning_worlds.erase(scenario);

			const WorldSubmissionRecord &previous_record = world->submission_store.get_record();
			if (!previous_record.active || !Math::is_equal_approx(previous_record.wind_intensity, candidate_record.wind_intensity) ||
					previous_record.wind_mode != candidate_record.wind_mode ||
					previous_record.scene_effectors_enabled != candidate_record.scene_effectors_enabled) {
				// Row-only edits refresh prepared HLOD/resident rows without repacking the immutable asset payload.
				world->instance_store.bump_generation();
			}
			world->submission_store.mutable_record() = candidate_record;
			_drop_unused_ray_leaves();
			committed = true;
		} else {
			// Rollback + reject. Queued rather than dispatched inline, because a
			// restore's result is discarded and the queue flushes with the lock
			// released.
			//
			// ORDER — front-inserted, and this is load-bearing. A rejection leaves
			// the director's previous record P active, so the renderer must end up
			// holding P's contract or the two diverge. When phase 1 lazily created
			// this renderer it queued an apply of P, and
			// `target_previous_renderer_state` was snapshotted from the still-blank
			// renderer BEFORE that apply ran. The pre-#611 code restored inline and
			// let the queued apply(P) flush afterwards, making P the last writer.
			// Appending here would invert that — (apply(P), restore(blank)) — and
			// leave the renderer cleared under a live record. Front-insertion
			// reproduces the original ordering exactly, and degenerates to a plain
			// append when nothing else is queued.
			//
			// `target_renderer` is the renderer phase 2 actually mutated. On an R2
			// failure that is no longer the world's renderer, and restoring it — not
			// the new one — is precisely right: we undo what we did, and leave what
			// we never touched alone.
			if (target_renderer.is_valid()) {
				deferred_renderer_work.queue_restore_first(target_renderer, target_previous_renderer_state);
			}
			if (another_registered) {
				_wait_for_world_slot_locked(p_submission); // The release of the other one calls it.
			} else if (apply_error == ERR_BUSY) {
				if (!still_drawn) { _wait_for_world_slot_locked(p_submission); }
				if (p_submission.slot_free_callback.is_valid() && busy_worlds.find(p_submission.slot_free_callback) < 0) {
					busy_worlds.push_back(p_submission.slot_free_callback);
				}
			} else {
				// Refused for another reason: it must not stand in the way of the next one.
				_offer_world_slot_locked(_stop_waiting_locked(p_submission.owner_id));
			}
		}
	}
	// world_mutex is released here.

	// LOAD-BEARING INVARIANT for the reject exit (carried forward from PR A):
	// deferring the queued apply means `target_previous_renderer_state` is
	// snapshotted from a renderer that has NOT yet had the previous record applied.
	// That divergence cannot reach the committed record only because
	// `snapshot_world_submission_runtime_state()` hardcodes `snapshot.valid = true`
	// (renderer/render_data_orchestrator.cpp). `valid` being unconditionally true
	// is what makes `candidate_record.renderer_restore_state` resolve to
	// `target_previous_record.renderer_restore_state` — captured before any of this
	// — and therefore byte-identical to the pre-change value. If `valid` ever
	// becomes conditional, re-derive this; the reject path would otherwise silently
	// start restoring to a different state.

	// Flush explicitly rather than leaving it to the destructor: the renderer Ref
	// below must be dropped BEFORE the prune retry, and the queued restore must run
	// before that Ref potentially frees the renderer.
	deferred_renderer_work.flush();

	// #611 PR B2 — REFERENCE-COUNT CONSEQUENCE, and why the prune retry exists.
	//
	// Holding `target_renderer` across phase 2 pushes the renderer's reference
	// count to 2 (the world's Ref plus ours). `_should_prune_world` prunes only at
	// `get_reference_count() <= 1`, so a concurrent `release_world_submission` in
	// the unlocked gap would have found the count inflated and skipped its prune —
	// leaking an empty SharedWorld, which is the exact trap release_world_submission
	// documents at its own capture-after-prune-decision site.
	//
	// Dropping the Ref here is safe (world_mutex is released, so the potentially
	// blocking ~GaussianSplatRenderer cannot invert), and the retry afterwards is a
	// no-op whenever the world is still in use.
	target_renderer.unref();
	if (needs_apply) {
		try_prune_world_if_unused(scenario);
	}

	return committed;
}

void GaussianSplatSceneDirector::release_world_submission(ObjectID p_owner_id) {
	// #611/#628: declared before the lock so both the queued restore and the
	// blocking teardown of any renderer the prune below frees dispatch/run only
	// after world_mutex is released. The single RendererContractWorkQueue owns the
	// deferred work AND the release vector, and destroys them in the load-bearing
	// order (the queued restore flushes first, THEN the released Ref drops) — the
	// order the pre-deferral inline code had (restore, then prune/free). See the
	// header.
	RendererContractWorkQueue deferred_renderer_work;
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	SharedWorld *world = _find_world_for_world_submission(p_owner_id);
	const RID waited_for = _stop_waiting_locked(p_owner_id);
	if (!world) {
		_offer_world_slot_locked(waited_for); // It may have been its turn: the next one's, then.
		return;
	}
	const RID scenario = world->scenario;
	const GaussianSplatRenderer::WorldSubmissionRuntimeStateSnapshot restore_state =
			world->submission_store.get_record().renderer_restore_state;
	world->submission_store.reset();
	_drop_unused_ray_leaves();
	// Alias the queue's owned release vector so the delicate capture-after-prune
	// logic below reads exactly as the reviewed pre-S6 code did. This is a
	// reference, not an owning local: it runs no ~GaussianSplatRenderer at scope
	// exit (the queue does, in the load-bearing order documented on its declaration).
	LocalVector<Ref<GaussianSplatRenderer>> &deferred_renderer_release = deferred_renderer_work.release_vector();
	const uint32_t released_before = deferred_renderer_release.size();
	_prune_world_if_unused(scenario, deferred_renderer_release);
	// #611: capture the renderer for the deferred restore only AFTER the prune
	// decision. Holding a Ref across _should_prune_world would push the renderer's
	// reference count past its `<= 1` threshold and silently stop pruning — the
	// deferral would then leak a SharedWorld per release.
	if (deferred_renderer_release.size() > released_before) {
		// Pruned: the world entry is gone and its last renderer Ref now lives in
		// the queue's release vector. Restore it before that Ref drops (the queue
		// flushes the restore before its release vector destructs).
		deferred_renderer_work.queue_restore(deferred_renderer_release[released_before], restore_state);
	} else if (SharedWorld *surviving = world_registry.find(scenario)) {
		deferred_renderer_work.queue_restore(surviving->renderer_owner.ref(), restore_state);
	}
	_offer_world_slot_locked(scenario, p_owner_id);
}

void GaussianSplatSceneDirector::try_prune_world_if_unused(const RID &p_scenario) {
	if (!p_scenario.is_valid()) {
		return;
	}
	// #611/#628: declared before the lock so the blocking teardown of any renderer
	// the prune below frees runs only after world_mutex is released. The
	// RendererContractWorkQueue owns the release vector the prune fills; see the header.
	RendererContractWorkQueue deferred_renderer_work;
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	_prune_world_if_unused(p_scenario, deferred_renderer_work.release_vector());
}

bool GaussianSplatSceneDirector::has_shared_world_for_scenario(const RID &p_scenario) const {
	if (!p_scenario.is_valid()) {
		return false;
	}
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	return world_registry.has(p_scenario);
}

#if defined(TESTS_ENABLED) || defined(TOOLS_ENABLED)
uint32_t GaussianSplatSceneDirector::test_asset_record_count_for_scenario(const RID &p_scenario) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = world_registry.find(p_scenario);
	if (!world) {
		return 0;
	}
	return world->instance_store.asset_count();
}

bool GaussianSplatSceneDirector::test_has_asset_record_for_scenario(const RID &p_scenario, ObjectID p_asset_object_id) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = world_registry.find(p_scenario);
	if (!world) {
		return false;
	}
	return world->instance_store.has_asset(_asset_records_key(p_asset_object_id));
}

int GaussianSplatSceneDirector::test_asset_record_splat_count_for_scenario(const RID &p_scenario, ObjectID p_asset_object_id) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = world_registry.find(p_scenario);
	if (!world) {
		return -1;
	}
	const auto *record = world->instance_store.find_asset(_asset_records_key(p_asset_object_id));
	if (!record || record->data.is_null()) {
		return -1;
	}
	return (int)record->data->get_count();
}

uint64_t GaussianSplatSceneDirector::test_instance_generation_for_scenario(const RID &p_scenario) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = world_registry.find(p_scenario);
	if (!world) {
		return 0;
	}
	return world->instance_store.generation();
}

uint64_t GaussianSplatSceneDirector::test_instance_asset_generation_for_scenario(const RID &p_scenario) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = world_registry.find(p_scenario);
	if (!world) {
		return 0;
	}
	return world->instance_store.asset_generation();
}

uint64_t GaussianSplatSceneDirector::test_instance_canonical_asset_generation_for_scenario(const RID &p_scenario) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = world_registry.find(p_scenario);
	if (!world) {
		return 0;
	}
	return world->instance_store.canonical_asset_generation();
}
#endif

void GaussianSplatSceneDirector::teardown_world_for_scenario(const RID &p_scenario) {
	// Explicit, idempotent F6-reload teardown. See header comment for rationale.
	// Drops every Ref the SharedWorld holds (renderer, asset records, world-submission
	// data) so the renderer dtor can run as soon as the about-to-be-deleted scene
	// tree nodes drop their own Refs (which they do in the dtors that follow
	// PREDELETE). Bypasses _should_prune_world() on purpose -- that check is
	// designed for in-tree unregistration where reference-holding peers may still
	// rebind; in the PREDELETE/F6 case the holders themselves are being destroyed.
	if (!p_scenario.is_valid()) {
		return;
	}
	// #611: the renderer's world-submission clear + teardown both block on a
	// render-thread dispatch, and the render thread can be blocked acquiring
	// world_mutex inside a *_for_renderer builder. Move the renderer Ref out of
	// the map under the lock, then run those blocking calls AFTER releasing the
	// lock. Declared before the lock so it drops after the MutexLock scope ends.
	Ref<GaussianSplatRenderer> deferred_renderer_release;
	{
		GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
		SharedWorld *entry = world_registry.find(p_scenario);
		if (!entry) {
			// Already torn down (e.g. another peer on the same scenario beat us to
			// the punch) or never existed -- both are no-ops.
			return;
		}

		// Clear every Ref-holding field on the SharedWorld and move the renderer
		// Ref out so the map entry is no longer the owner. The moved-out Ref is the
		// last owner and is released only after world_mutex is dropped, below.
		entry->instance_store.clear();
		entry->sphere_effector_store.clear();
		entry->submission_store.reset();
		deferred_renderer_release = entry->renderer_owner.release();

		// Erase the map entry -- last reference holder for everything above.
		world_registry.erase(p_scenario);
		_drop_unused_ray_leaves();
		_offer_world_slot_locked(p_scenario);
	}

	// world_mutex is released. Drop the renderer's world-submission contract (so it
	// no longer points at the gaussian_data / payload_source) and then the renderer
	// itself; both may block waiting on the render thread.
	if (deferred_renderer_release.is_valid()) {
		deferred_renderer_release->clear_world_submission_contract();
	}
	// deferred_renderer_release drops here -> ~GaussianSplatRenderer runs outside
	// world_mutex.
}

void GaussianSplatSceneDirector::release_all_worlds() {
	// #329: same teardown `~GaussianSplatSceneDirector` performs via world_registry.clear(),
	// but callable while the surrounding engine is still fully alive.
	//
	// The --gs-gpu-test harness owns the RenderingDevice it created, and that device
	// must be destroyed before Main::test_cleanup() deletes the Engine singleton
	// (RenderingDevice::~RenderingDevice reads Engine for GPU memory tracking).
	// Module uninitialization inside test_cleanup() is where the director would
	// otherwise drop its renderers -- i.e. strictly after the device is gone. Neither
	// teardown order works on its own; the harness therefore calls this first, while
	// BOTH the device and the GaussianSplatManager are live, which is exactly the
	// ordering #589 requires for renderer teardown.
	//
	// Snapshot the scenario keys under the lock, then reuse teardown_world_for_scenario()
	// per key with the lock released: that path already implements the #611 deferred
	// renderer-release discipline (dropping a renderer Ref under world_mutex is a
	// lock-order inversion against the render thread).
	LocalVector<RID> scenarios;
	{
		GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
		scenarios.reserve(world_registry.size());
		for (const KeyValue<RID, SharedWorld> &E : world_registry) {
			scenarios.push_back(E.key);
		}
	}

	for (const RID &scenario : scenarios) {
		teardown_world_for_scenario(scenario);
	}
}

bool GaussianSplatSceneDirector::get_world_submission(ObjectID p_owner_id, WorldSubmission *r_submission) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = _find_world_for_world_submission(p_owner_id);
	if (!world || !world->submission_store.is_active()) {
		return false;
	}

	if (r_submission) { _copy_world_submission_record(*world, world->submission_store.get_record(), r_submission); }
	return true;
}

bool GaussianSplatSceneDirector::get_world_submission_for_scenario(const RID &p_scenario, WorldSubmission *r_submission) const {
	ERR_FAIL_NULL_V(r_submission, false);

	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = world_registry.find(p_scenario);
	if (!world || !world->submission_store.is_active()) {
		return false;
	}

	_copy_world_submission_record(*world, world->submission_store.get_record(), r_submission);
	return true;
}

bool GaussianSplatSceneDirector::has_world_submission_for_renderer(const GaussianSplatRenderer *p_renderer) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = _find_world_for_renderer(p_renderer);
	if (!world || !world->submission_store.is_active()) {
		return false;
	}

	return SubmissionStore::record_has_renderable_payload(world->submission_store.get_record());
}

bool GaussianSplatSceneDirector::get_world_submission_hlod_reason_for_renderer(const GaussianSplatRenderer *p_renderer,
		String &r_hlod_reason, bool *r_renderable) const {
	r_hlod_reason = String();
	if (r_renderable) { *r_renderable = false; }
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = _find_world_for_renderer(p_renderer);
	if (!world || !world->submission_store.is_active()) {
		return false;
	}
	r_hlod_reason = world->submission_store.get_record().hlod_reason;
	if (r_renderable) { *r_renderable = SubmissionStore::record_has_renderable_payload(world->submission_store.get_record()); }
	return true;
}

bool GaussianSplatSceneDirector::get_submission_residency_hint_for_renderer(const GaussianSplatRenderer *p_renderer,
		int32_t *r_hint, String *r_source) const {
	ERR_FAIL_NULL_V(r_hint, false);

	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	if (const SharedWorld *world = _find_world_for_renderer(p_renderer)) {
		const bool world_submission_has_renderable_data =
				SubmissionStore::record_has_renderable_payload(world->submission_store.get_record());
		if (world->submission_store.is_active() && world_submission_has_renderable_data &&
				world->submission_store.get_record().has_desired_residency_hint) {
			*r_hint = world->submission_store.get_record().desired_residency_hint;
			if (r_source) {
				*r_source = "world_submission";
			}
			return true;
		}

		bool found_instance_hint = false;
		int32_t instance_hint = SUBMISSION_RESIDENCY_HINT_RESIDENT;
		for (const InstanceRecord &record : world->instance_store.records()) {
			if (!record.has_desired_residency_hint) {
				continue;
			}
			if (!found_instance_hint) {
				found_instance_hint = true;
				instance_hint = record.desired_residency_hint;
				continue;
			}
			if (instance_hint != record.desired_residency_hint) {
				if (r_source) {
					*r_source = "mixed_instance_submissions";
				}
				return false;
			}
		}
		if (found_instance_hint) {
			*r_hint = instance_hint;
			if (r_source) {
				*r_source = "instance_submission";
			}
			return true;
		}
	}

	if (r_source) {
		*r_source = "none";
	}
	return false;
}

GaussianSplatSceneDirector::SubmissionCounts GaussianSplatSceneDirector::get_submission_counts() const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);

	SubmissionCounts counts;
	for (const KeyValue<RID, SharedWorld> &E : world_registry) {
		counts.instance_submissions += E.value.instance_store.instance_count();
		if (E.value.submission_store.is_active()) {
			counts.world_submissions++;
		}
	}
	return counts;
}

namespace {

static int _metadata_int(const Dictionary &p_metadata, const StringName &p_key, int p_default) {
	if (!p_metadata.has(p_key)) {
		return p_default;
	}
	const Variant value = p_metadata[p_key];
	if (value.get_type() == Variant::FLOAT) {
		return int((double)value);
	}
	return int(value);
}

static double _metadata_double(const Dictionary &p_metadata, const StringName &p_key, double p_default) {
	if (!p_metadata.has(p_key)) {
		return p_default;
	}
	const Variant value = p_metadata[p_key];
	if (value.get_type() == Variant::INT) {
		return double(int64_t(value));
	}
	return (double)value;
}

static bool _asset_requests_full_fidelity_runtime(const Ref<GaussianSplatAsset> &p_asset) {
	if (p_asset.is_null()) {
		return false;
	}
	const Dictionary import_metadata = p_asset->get_import_metadata();
	const int import_max_splats = _metadata_int(import_metadata, StringName("max_splats"), -1);
	const double density_multiplier = _metadata_double(import_metadata, StringName("density_multiplier"), 1.0);
	return import_max_splats == 0 && density_multiplier >= 0.999;
}

} // namespace

void GaussianSplatSceneDirector::collect_instance_assets_for_renderer(const GaussianSplatRenderer *p_renderer,
		LocalVector<InstanceAssetRegistration> &out, bool p_shadow_casters_only) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	out.clear();

	const SharedWorld *world = _find_world_for_renderer(p_renderer);
	if (!world || world->instance_store.assets_empty()) {
		return;
	}

	HashSet<uint64_t> selected_asset_ids;
	selected_asset_ids.reserve(world->instance_store.asset_count());
	for (const InstanceRecord &record : world->instance_store.records()) {
		if (!record.visible || record.frustum_culled || !record.sort_identity_refusal.is_empty()) {
			continue;
		}
		if (p_shadow_casters_only && !record.casts_shadow) {
			continue;
		}
		if (record.asset_id != 0) {
			selected_asset_ids.insert(record.asset_id);
		}
	}

	out.reserve(selected_asset_ids.size());
	for (const uint64_t &asset_id : selected_asset_ids) {
		const AssetRecord *record = world->instance_store.find_asset(asset_id);
		if (!record || record->data.is_null()) {
			continue;
		}
		InstanceAssetRegistration entry;
		// Carry the FULL 64-bit submission identity through to the renderer remap.
		// This is the collision-free key into PublishedInstanceAssetRemap; truncating
		// it here would alias two assets whose ObjectIDs share the low 32 bits.
		entry.asset_id = asset_id;
		entry.data = record->data;
		entry.edited_version = record->edited_version;
		entry.requests_full_fidelity_runtime = record->full_fidelity;
		out.push_back(entry);
	}
}

void GaussianSplatSceneDirector::collect_registered_assets_for_renderer(const GaussianSplatRenderer *p_renderer,
		LocalVector<InstanceAssetRegistration> &out) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	out.clear();

	const SharedWorld *world = _find_world_for_renderer(p_renderer);
	if (!world || world->instance_store.assets_empty()) {
		return;
	}

	out.reserve(world->instance_store.asset_count());
	for (const KeyValue<uint64_t, AssetRecord> &E : world->instance_store.assets()) {
		if (E.key == 0 || E.value.data.is_null()) {
			continue;
		}
		InstanceAssetRegistration entry;
		// Carry the FULL 64-bit asset_records key (host submission identity) through
		// to the renderer remap so distinct ObjectIDs never alias a dense slot.
		entry.asset_id = E.key;
		entry.data = E.value.data;
		entry.edited_version = E.value.edited_version;
		entry.requests_full_fidelity_runtime = E.value.full_fidelity;
		out.push_back(entry);
	}
}



Ref<GaussianSplatRenderer> GaussianSplatSceneDirector::get_shared_renderer(World3D *p_world) {
	// #611: declared before the lock so the apply that
	// _get_or_create_world_for_scenario may queue (when it lazily creates this
	// world's renderer) dispatches to the render thread only after world_mutex is
	// released. See RendererContractWorkQueue in the header for the ordering rules.
	RendererContractWorkQueue deferred_renderer_work;
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	SharedWorld *world = _get_or_create_world(p_world, true, &deferred_renderer_work);
	if (!world) {
		return Ref<GaussianSplatRenderer>();
	}
	return world->renderer_owner.ref();
}


bool GaussianSplatSceneDirector::has_hlod_world_submission(const GaussianSplatRenderer *p_renderer, uint64_t p_owner) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	return _world_has_hlod_submission(_find_world_for_renderer(p_renderer), p_owner);
}

bool GaussianSplatSceneDirector::request_hlod_auto_route_demotion(const GaussianSplatRenderer *p_renderer, uint64_t p_owner,
		const Ref<GaussianSplatHlodRuntimeData> &p_refused_snapshot, const String &p_cause) {
	Callable callback;
	{
		GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
		callback = _hlod_demotion_callback_locked(_find_world_for_renderer(p_renderer), p_owner, p_refused_snapshot);
	}
	if (!callback.is_valid()) {
		return false;
	}
	// Deferred: the request comes from the render thread, and the node resubmits on the main thread (a callable_mp
	// to a freed node is dropped by the queue). The callback is bound to the node's submission generation, so a
	// set_world()/apply_world() that runs before it is delivered makes the node drop it.
	callback.call_deferred(p_cause);
	return true;
}

Callable GaussianSplatSceneDirector::_hlod_demotion_callback_locked(const SharedWorld *p_world, uint64_t p_owner,
		const Ref<GaussianSplatHlodRuntimeData> &p_refused_snapshot) {
	if (!_world_has_hlod_submission(p_world, p_owner)) {
		return Callable();
	}
	// The renderer refused the snapshot it holds. A newer submission (set_world(), apply_world()) that has not reached
	// the renderer yet carries another one: the refusal is not about it, and its callback must not be queued for it.
	const SubmissionStore::WorldSubmissionRecord &record = p_world->submission_store.get_record();
	if (p_refused_snapshot.is_null() || record.hlod_snapshot != p_refused_snapshot) {
		return Callable();
	}
	return record.hlod_demotion_callback;
}

bool GaussianSplatSceneDirector::_world_has_hlod_submission(const SharedWorld *p_world, uint64_t p_owner) {
	// PR1b: no instance_store.is_empty() term. Node instances are rows 1..N of the same bundle (one draw list, one sort,
	// one byte ledger); they no longer take the world off the HLOD route.
	return p_world && p_world->submission_store.is_active() &&
			uint64_t(p_world->submission_store.get_record().owner_id) == p_owner;
}

#ifdef TESTS_ENABLED
bool GaussianSplatSceneDirector::test_has_hlod_world_submission_for_scenario(const RID &p_scenario, uint64_t p_owner) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	return _world_has_hlod_submission(world_registry.find(p_scenario), p_owner);
}

bool GaussianSplatSceneDirector::test_request_hlod_auto_route_demotion_for_scenario(const RID &p_scenario, uint64_t p_owner,
		const Ref<GaussianSplatHlodRuntimeData> &p_refused_snapshot, const String &p_cause) {
	Callable callback;
	{
		GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
		callback = _hlod_demotion_callback_locked(world_registry.find(p_scenario), p_owner, p_refused_snapshot);
	}
	if (!callback.is_valid()) {
		return false;
	}
	callback.call_deferred(p_cause);
	return true;
}

GaussianSplatRenderer::WorldSubmissionContract GaussianSplatSceneDirector::test_build_world_contract(const WorldSubmission &p_submission,
		int p_renderer_max_splats) {
	SubmissionStore::WorldSubmissionRecord record;
	SubmissionStore::store_submission(record, p_submission);
	GaussianSplatRenderer::WorldSubmissionRuntimeStateSnapshot state;
	state.valid = true;
	state.max_splats = p_renderer_max_splats;
	return SubmissionStore::build_contract(state, record);
}

void GaussianSplatSceneDirector::test_build_hlod_instance_rows_for_scenario(const RID &p_scenario, LocalVector<InstanceDataGPU> &r_rows,
		LocalVector<InstanceGradingGPU> &r_grading, LocalVector<uint64_t> &r_asset_ids, LocalVector<uint64_t> &r_instance_keys,
		bool p_empty_world_row) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	_build_hlod_instance_rows_locked(world_registry.find(p_scenario), Ref<ColorGradingResource>(), r_rows, r_grading, r_asset_ids,
			r_instance_keys, p_empty_world_row);
}

double GaussianSplatSceneDirector::test_deformation_visibility_margin_for_scenario(const RID &p_scenario,
		const gs::settings::GSWindSettings &p_wind) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	InstanceDataGPU fallback = {};
	fallback.params[3] = float(INSTANCE_WIND_FORCE_DISABLED);
	return _deformation_visibility_margin_locked(world_registry.find(p_scenario), fallback, p_wind,
			gs::settings::get_sphere_effector_settings(ProjectSettings::get_singleton()), deformation_pre_draw_epoch);
}

double GaussianSplatSceneDirector::test_uncached_deformation_visibility_margin_for_scenario(const RID &p_scenario,
		const gs::settings::GSWindSettings &p_wind) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = world_registry.find(p_scenario);
	if (!world) {
		return -1.0;
	}
	InstanceDataGPU fallback = {};
	fallback.params[3] = float(INSTANCE_WIND_FORCE_DISABLED);
	const SharedWorld::DeformationVisibilityCache kept = world->deformation_visibility_cache;
	world->deformation_visibility_cache.valid = false;
	const double margin = _deformation_visibility_margin_locked(world, fallback, p_wind,
			gs::settings::get_sphere_effector_settings(ProjectSettings::get_singleton()), deformation_pre_draw_epoch);
	world->deformation_visibility_cache = kept;
	return margin;
}

Transform3D GaussianSplatSceneDirector::test_sphere_effector_transform_for_scenario(const RID &p_scenario, ObjectID p_effector_id) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = world_registry.find(p_scenario);
	if (world) {
		for (const SphereEffectorRecord &record : world->sphere_effector_store.records()) {
			if (record.effector_id == p_effector_id) { return record.transform; }
		}
	}
	return Transform3D();
}

uint64_t GaussianSplatSceneDirector::test_deformation_margin_rows_built_for_scenario(const RID &p_scenario) const {
	GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
	const SharedWorld *world = world_registry.find(p_scenario);
	return world ? world->deformation_visibility_cache.rows_built : 0u;
}
#endif

void GaussianSplatSceneDirector::update_region_overrides(ObjectID p_owner, const Ref<GSRegionOverrideState> &p_state) {
    GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
    SharedWorld *world = _find_world_for_instance(p_owner);
    if (world) {
        if (auto *record = world->instance_store.find_mutable(p_owner)) { record->region_overrides = p_state; world->instance_store.bump_generation(); }
        return;
    }
    world = _find_world_for_world_submission(p_owner);
    if (world && world->submission_store.is_active()) {
        world->submission_store.mutable_record().region_overrides = p_state;
        world->instance_store.bump_generation();
    }
}

void GaussianSplatSceneDirector::collect_region_overrides(const GaussianSplatRenderer *p_renderer,
        LocalVector<RegionOverrideSource> &r_sources) const {
    GaussianSplatting::ThreadOwnedMutexLock lock(world_mutex);
    r_sources.clear();
    const SharedWorld *world = _find_world_for_renderer(p_renderer);
    if (!world) { return; }
    const auto add = [&](uint64_t p_placement, const Ref<GSRegionOverrideState> &p_state, const LocalVector<RegionOverrideGPU> &p_drawn) {
        RegionOverrideSource source;
        source.placement = p_placement;
        if (world->drawn) { source.entries = p_drawn; } else { p_state->snapshot(source.entries); }
        r_sources.push_back(source);
    };
    if (world->submission_store.is_active() && world->submission_store.get_record().region_overrides.is_valid()) {
        add(0, world->submission_store.get_record().region_overrides, world->drawn_world_regions);
    }
    for (const auto &record : world->instance_store.records()) {
        if (record.region_overrides.is_valid()) { add(uint64_t(record.node_id), record.region_overrides, record.drawn_regions); }
    }
}
