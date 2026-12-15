extends Node3D

# Shared benchmark lane scene reused by the corridor-churn and boundary-crossing proof-support lanes.

const BenchmarkMetricsUtil = preload("res://scripts/benchmark_metrics.gd")
const BenchmarkVisualMetrics = preload("res://scripts/benchmark_visual_metrics.gd")
const BenchmarkSceneContract = preload("res://scripts/benchmark_scene_contract.gd")

const DEFAULT_BENCHMARK_DURATION := 20.0
const DEFAULT_BENCHMARK_WARMUP := 3.0
const DEFAULT_OUTPUT_PATH := "user://benchmark_suite_lane_results.json"
var DEFAULT_CAPTURE_PROGRESS_MARKERS := PackedFloat32Array([0.25, 0.5, 0.75])
const DEFAULT_VISUAL_SSIM_THRESHOLD := 0.95
const DEFAULT_VISUAL_PSNR_THRESHOLD := 30.0
const SETTINGS_APPLY_INTERVAL := 0.1
## Issue #669: distinct non-zero exit code for "the lane refused to benchmark a
## missing or undersized fixture", so callers can tell it apart from a crash.
const ABORT_EXIT_CODE := 3
const STREAMING_VRAM_CHUNK_CAP_MONITOR := "gaussian_splatting/streaming_vram_chunk_cap_hit"

const MONITOR_KEYS: Array[String] = [
	"gaussian_splatting/gpu_time_frame_ms",
	"gaussian_splatting/gpu_time_cull_ms",
	"gaussian_splatting/gpu_time_raster_ms",
	"gaussian_splatting/visible_splats",
	"gaussian_splatting/overflow_tile_count",
	"gaussian_splatting/streaming_total_chunks",
	"gaussian_splatting/streaming_visible_chunks",
	"gaussian_splatting/streaming_loaded_chunks",
	"gaussian_splatting/streaming_resident_chunks",
	"gaussian_splatting/streaming_atlas_published_chunks",
	"gaussian_splatting/streaming_vram_usage_mb",
	"gaussian_splatting/streaming_chunks_loaded_this_frame",
	"gaussian_splatting/streaming_chunks_evicted_this_frame",
	"gaussian_splatting/streaming_visible_count",
	"gaussian_splatting/streaming_visible_change_ratio",
	"gaussian_splatting/streaming_upload_bandwidth_cap_hit",
	"gaussian_splatting/streaming_chunk_load_cap_hit",
	"gaussian_splatting/streaming_queue_pressure_active",
	"gaussian_splatting/lod_current_level",
	"gaussian_splatting/lod_transitions_this_frame",
	"gaussian_splatting/lod_reduction_ratio_pct",
]

const PROJECT_SETTING_KEYS := [
	"rendering/gaussian_splatting/streaming/route_policy",
	"rendering/gaussian_splatting/instance_pipeline/enabled",
	"rendering/gaussian_splatting/quality/tier_preset",
	"rendering/gaussian_splatting/quality/tier_apply_pipeline_toggles",
	"rendering/gaussian_splatting/quality/tier_apply_streaming_budgets",
	"rendering/gaussian_splatting/gpu_sorting/debug_validate_prefix",
	"rendering/gaussian_splatting/gpu_sorting/enable_prefix_readback",
	"rendering/gaussian_splatting/gpu_sorting/profiling_preserve_gpu_timestamps",
	"rendering/gaussian_splatting/gpu_sorting/gpu_preset",
	"rendering/gaussian_splatting/gpu_sorting/max_overlap_records",
	"rendering/gaussian_splatting/gpu_sorting/key_bits",
	"rendering/gaussian_splatting/gpu_sorting/tile_bits",
	"rendering/gaussian_splatting/gpu_sorting/depth_bits",
	"rendering/gaussian_splatting/gpu_sorting/enable_tie_breaker",
	"rendering/gaussian_splatting/lod/splat_skip_enabled",
	"rendering/gaussian_splatting/lod/sh_reduction_enabled",
	"rendering/gaussian_splatting/lod/opacity_fade_enabled",
	"rendering/gaussian_splatting/cull/overflow_autotune_enabled",
	"rendering/gaussian_splatting/rasterization/low_pass_filter",
	"rendering/gaussian_splatting/streaming/vram_budget_mb",
	"rendering/gaussian_splatting/streaming/max_chunk_loads_per_frame",
	"rendering/gaussian_splatting/streaming/pack_worker_threads",
	"rendering/gaussian_splatting/lod/max_distance",
	"rendering/gaussian_splatting/lod/bias",
	"rendering/gaussian_splatting/lod/hysteresis_zone",
	"rendering/gaussian_splatting/lighting/direct_light_scale",
	"rendering/gaussian_splatting/lighting/indirect_sh_scale",
	"rendering/gaussian_splatting/lighting/shadow_strength",
	"rendering/gaussian_splatting/animation/wind_enabled",
	"rendering/gaussian_splatting/animation/wind_strength",
	"rendering/gaussian_splatting/animation/wind_frequency",
	"rendering/gaussian_splatting/animation/wind_direction_x",
	"rendering/gaussian_splatting/animation/wind_direction_y",
	"rendering/gaussian_splatting/animation/wind_direction_z",
	"rendering/gaussian_splatting/effects/max_effectors",
	"rendering/gaussian_splatting/effects/sphere_effector_enabled",
	"rendering/gaussian_splatting/effects/sphere_effector_center_x",
	"rendering/gaussian_splatting/effects/sphere_effector_center_y",
	"rendering/gaussian_splatting/effects/sphere_effector_center_z",
	"rendering/gaussian_splatting/effects/sphere_effector_radius",
	"rendering/gaussian_splatting/effects/sphere_effector_strength",
	"rendering/gaussian_splatting/effects/sphere_effector_falloff",
	"rendering/gaussian_splatting/effects/sphere_effector_frequency",
]

const RENDER_TELEMETRY_KEYS := [
	"instance_pipeline_execution_mode",
	"instance_pipeline_execution_path",
	"instance_pipeline_execution_reason",
	"instance_pipeline_instance_count",
	"effective_quality_preset",
	"effective_max_splats",
	"effective_lod_enabled",
	"effective_lod_bias",
	"effective_lod_max_distance",
	"effective_distance_cull_enabled",
	"effective_distance_cull_start",
	"effective_distance_cull_max_rate",
	"effective_tiny_splat_screen_radius",
	"effective_overflow_autotune_enabled",
	"sort_active_algorithm",
	"sort_switch_reason",
	"sort_sync_fallback_count",
	"instance_sort_sync_fallback_count",
	"tile_sort_sync_fallback_count",
	"sort_cached_fallback_count",
	"sort_identity_fallback_count",
	"sort_cull_order_fallback_count",
	"sort_total_route_fallback_count",
	"gpu_sorter_last_key_bits",
	"gpu_sorter_last_radix_bits",
	"gpu_sorter_last_pass_count",
	"gpu_sorter_last_sort_indirect",
	"gpu_sorter_last_element_count_known",
	"sorting_pipeline_sorter_last_key_bits",
	"sorting_pipeline_sorter_last_radix_bits",
	"sorting_pipeline_sorter_last_pass_count",
	"sorting_pipeline_sorter_last_sort_indirect",
	"gpu_frame_time_ms",
	"gpu_frame_time_valid",
	"gpu_tile_overlap_count_time_ms",
	"gpu_tile_overlap_count_time_valid",
	"gpu_tile_binning_time_ms",
	"gpu_tile_overlap_emit_time_ms",
	"gpu_tile_overlap_emit_time_valid",
	"gpu_tile_overlap_sort_time_ms",
	"gpu_tile_overlap_sort_time_valid",
	"tile_overlap_sort_cpu_dispatch_ms",
	"tile_overlap_sort_cpu_dispatch_valid",
	"gpu_tile_prefix_time_ms",
	"gpu_tile_prefix_time_valid",
	"tile_prefix_cpu_sync_fallback_ms",
	"tile_prefix_cpu_sync_fallback_valid",
	"gpu_tile_raster_time_ms",
	"gpu_tile_raster_time_valid",
	"gpu_tile_resolve_time_ms",
	"gpu_tile_resolve_time_valid",
	"gpu_timing_frame_serial",
	"gpu_timing_available",
	"gpu_frame_estimate_ms",
	"gpu_frame_time_source",
	"gpu_timeline_stall_count",
	"gpu_timeline_stall_ms",
	"gpu_timing_frames_behind",
	"gpu_timeline_inflight_frames",
	"gpu_pass_breakdown_available",
	"streaming_queue_pressure_active",
	"streaming_queue_pressure_frames",
	"streaming_vram_cap_hit_frames",
	"streaming_upload_bandwidth_cap_hit",
	"streaming_chunk_load_cap_hit",
	"streaming_vram_chunk_cap_hit",
	"stage_sort_reason",
	"stage_raster_reason",
	"stage_cull_time_ms",
	"stage_sort_time_ms",
	"stage_raster_time_ms",
	"stage_composite_time_ms",
	"overlap_records",
	"overlap_record_budget",
	"overlap_record_budget_effective",
	"overlap_record_budget_configured",
	"overlap_thinning_keep_ratio",
	"sorted_indices_blend_fallback_active",
	"sorted_indices_blend_fallback_reason",
]

signal benchmark_scene_finished(result: Dictionary)

@export var lane_id := "static_baseline"
@export var lane_name := "Static Baseline"
@export var lane_description := "Single-asset baseline lane."
@export var lane_preset := "static_baseline"
@export var placeholder_asset_path := ""
@export var default_duration_s := DEFAULT_BENCHMARK_DURATION

@onready var camera: Camera3D = $Camera3D
@onready var performance_overlay: GaussianSplatPerformanceOverlay = $PerformanceOverlay
@onready var instance_root: Node3D = $InstanceRoot
@onready var directional_light: DirectionalLight3D = $DirectionalLight3D
@onready var omni_light_a: OmniLight3D = $OmniLightA
@onready var omni_light_b: OmniLight3D = $OmniLightB
@onready var spot_light: SpotLight3D = $SpotLight

var benchmark_duration := DEFAULT_BENCHMARK_DURATION
var benchmark_warmup := DEFAULT_BENCHMARK_WARMUP
var output_path := DEFAULT_OUTPUT_PATH
var headless_summary := false
var lane_tag := ""
var asset_override_path := ""
var instancing_mode := "auto"
var capture_dir := ""
var reference_dir := ""
var capture_tag := ""
var visual_ssim_threshold := DEFAULT_VISUAL_SSIM_THRESHOLD
var visual_psnr_threshold := DEFAULT_VISUAL_PSNR_THRESHOLD
var perf_capture_enabled := false
var perf_capture_interval_frames := 1
var perf_capture_max_rows := 600
var perf_capture_include_trace_dump := false

var _elapsed_s := 0.0
var _frame_ms: Array = []
var _fps: Array = []
var _warmup_frame_ms: Array = []
var _warmup_fps: Array = []
var _steady_frame_ms: Array = []
var _steady_fps: Array = []
var _monitor_max: Dictionary = {}
var _warmup_monitor_max: Dictionary = {}
var _steady_monitor_max: Dictionary = {}
var _settings_snapshot: Dictionary = {}
var _settings_restored := false
var _settings_apply_accum := 0.0
var _result_report: Dictionary = {}
var _state_running := true
## Issue #669: set when the lane refused to run because its fixture was absent or
## undersized. Suppresses report writing so a vacuous run cannot be read as evidence.
var _lane_aborted := false
var _focus_point := Vector3.ZERO
var _primary_renderer_owner: Node3D = null
var _instance_nodes: Array = []
var _max_node_visible_splats := 0
var _max_total_visible_splats := 0
var _lane_config: Dictionary = {}
var _capture_targets: Array[Dictionary] = []
var _capture_records: Array[Dictionary] = []
var _render_perf_rows: Array[Dictionary] = []
var _render_perf_sample_index := 0
var _pending_contract: Dictionary = {}
var _orchestrated := false
var _latest_renderer_stats: Dictionary = {}
var _proof_first_visible_ms := -1.0
var _proof_visibility_metric_available := false
var _proof_queue_pressure_available := false
var _proof_streaming_state_available := false
var _proof_residency_available := false
var _proof_chunk_monitor_available := false
var _proof_vram_cap_hit_available := false
var _proof_queue_pressure_frames := 0
var _proof_queue_pressure_candidate_frames := 0
# #1086: needed-set accounting, kept per window so the proof metrics cover the same
# frames as the proof window (steady_overall when it has samples). "Needed" is the
# engine's set of visible chunks inside the load distance; see needed_chunks in
# streaming_diagnostics_surface.cpp.
var _proof_needed_set_available := false
var _proof_needed_set_all: Dictionary = {}
var _proof_needed_set_steady: Dictionary = {}
var _proof_vram_cap_hit_frames := 0
var _proof_chunk_loads_per_frame: Array = []
var _proof_chunk_evictions_per_frame: Array = []
# The same per-frame samples restricted to the steady window (#1016). The run-wide
# arrays above still back the per-frame avg/p95/max; these back the turnover TOTALS,
# which must cover the window the report labels as the proof window. Summing the
# full run let a world that churned only while populating during warm-up, and then
# stopped streaming, satisfy the chunk_loads_total / chunk_evictions_total floors.
var _proof_steady_chunk_loads_per_frame: Array = []
var _proof_steady_chunk_evictions_per_frame: Array = []
var _proof_last_uploaded_splats := 0
var _proof_last_total_splats := 0
var _proof_last_visible_splats := 0
var _proof_atlas_published_available := false
var _proof_last_loaded_chunks := 0
var _proof_last_atlas_published_chunks := 0

func apply_benchmark_contract(contract: Dictionary) -> void:
	_pending_contract = contract.duplicate(true)

func _load_scene_asset(path: String) -> GaussianSplatAsset:
	var imported := load(path)
	if imported is GaussianSplatAsset:
		return imported as GaussianSplatAsset

	var asset := GaussianSplatAsset.new()
	if asset.load_from_file(path) != OK:
		return null
	return asset

func _ready() -> void:
	_apply_contract()
	_setup_runtime_state()
	_initialize_capture_targets()
	_snapshot_project_settings()
	_lane_config = _config_for_preset(lane_preset)
	_apply_lane_project_settings(_lane_config)
	_build_instances(_lane_config)
	# Issue #669: the fixture check failed; stop before any measurement or reporting.
	if _lane_aborted:
		return
	_reload_renderer_gpu_sorting_config()
	_apply_renderer_overrides_from_config()
	_apply_perf_capture_renderer_settings()
	_focus_point = _resolve_focus_point()
	performance_overlay.visible = true
	print("[BENCH-LANE] start | lane=%s preset=%s duration=%.1fs output=%s asset=%s" % [
		lane_id,
		lane_preset,
		benchmark_duration,
		output_path,
		_resolved_asset_path(),
	])
	print("[BENCH-LANE] warmup | lane=%s warmup=%.1fs" % [lane_id, benchmark_warmup])

func _process(delta: float) -> void:
	if not _state_running:
		return
	if delta <= 0.0:
		return

	_elapsed_s += delta
	_settings_apply_accum += delta

	_update_camera()
	_animate_lane(delta)
	_sample_metrics(delta)

	if _settings_apply_accum >= SETTINGS_APPLY_INTERVAL:
		_settings_apply_accum = 0.0
		_apply_dynamic_lane_settings()

	_capture_due_frames(false)

	if _elapsed_s >= benchmark_duration:
		_finish_benchmark()

func _input(event: InputEvent) -> void:
	if event is InputEventKey and event.pressed and not event.echo:
		if event.keycode == KEY_ESCAPE:
			_restore_project_settings()
			get_tree().quit(0)
		elif event.keycode == KEY_R and not _state_running:
			get_tree().reload_current_scene()

func _exit_tree() -> void:
	_restore_project_settings()

func _apply_contract() -> void:
	var scene_id := BenchmarkSceneContract.scene_id_from_path(get_tree().current_scene.scene_file_path)
	var defaults := {
		"lane_id": lane_id,
		"lane_name": lane_name,
		"lane_description": lane_description,
		"lane_preset": lane_preset,
		"duration_s": default_duration_s,
		"warmup_s": DEFAULT_BENCHMARK_WARMUP,
		"output_path": DEFAULT_OUTPUT_PATH,
		"headless_summary": false,
		"asset_path": "",
		"placeholder_asset_path": placeholder_asset_path,
		"lane_tag": "",
		"capture_dir": "",
		"reference_dir": "",
		"capture_tag": "",
		"instancing_mode": "auto",
		"ssim_threshold": DEFAULT_VISUAL_SSIM_THRESHOLD,
		"psnr_threshold": DEFAULT_VISUAL_PSNR_THRESHOLD,
		"perf_capture": false,
		"perf_capture_interval_frames": 1,
		"perf_capture_max_rows": 600,
		"perf_capture_include_trace_dump": false,
	}
	var contract := BenchmarkSceneContract.resolve_contract(scene_id, defaults, _pending_contract)
	_orchestrated = bool(contract.get("orchestrated", false))
	lane_id = str(contract.get("lane_id", lane_id))
	lane_name = str(contract.get("lane_name", lane_name))
	lane_description = str(contract.get("lane_description", lane_description))
	lane_preset = str(contract.get("lane_preset", lane_preset))
	benchmark_duration = max(5.0, float(contract.get("duration_s", default_duration_s)))
	benchmark_warmup = max(0.0, float(contract.get("warmup_s", DEFAULT_BENCHMARK_WARMUP)))
	output_path = str(contract.get("output_path", DEFAULT_OUTPUT_PATH))
	headless_summary = bool(contract.get("headless_summary", false))
	asset_override_path = str(contract.get("asset_path", ""))
	placeholder_asset_path = str(contract.get("placeholder_asset_path", placeholder_asset_path))
	lane_tag = str(contract.get("lane_tag", ""))
	capture_dir = str(contract.get("capture_dir", ""))
	reference_dir = str(contract.get("reference_dir", ""))
	capture_tag = str(contract.get("capture_tag", ""))
	instancing_mode = _normalize_instancing_mode(str(contract.get("instancing_mode", "auto")))
	visual_ssim_threshold = maxf(0.0, minf(1.0, float(contract.get("ssim_threshold", DEFAULT_VISUAL_SSIM_THRESHOLD))))
	visual_psnr_threshold = maxf(0.0, float(contract.get("psnr_threshold", DEFAULT_VISUAL_PSNR_THRESHOLD)))
	perf_capture_enabled = bool(contract.get("perf_capture", false))
	perf_capture_interval_frames = max(1, int(contract.get("perf_capture_interval_frames", 1)))
	perf_capture_max_rows = max(1, int(contract.get("perf_capture_max_rows", 600)))
	perf_capture_include_trace_dump = bool(contract.get("perf_capture_include_trace_dump", false))

func _initialize_capture_targets() -> void:
	_capture_targets.clear()
	_capture_records.clear()
	if capture_dir.is_empty():
		return
	for i in range(DEFAULT_CAPTURE_PROGRESS_MARKERS.size()):
		_capture_targets.append({
			"index": i,
			"fraction": float(DEFAULT_CAPTURE_PROGRESS_MARKERS[i]),
			"captured": false,
		})

func _normalize_instancing_mode(value: String) -> String:
	match value.strip_edges().to_lower():
		"serial":
			return "serial"
		"single_pass", "single-pass":
			return "single_pass"
		_:
			return "auto"

func _setup_runtime_state() -> void:
	OS.set_low_processor_usage_mode(false)
	OS.set_low_processor_usage_mode_sleep_usec(0)
	Engine.max_fps = 0
	DisplayServer.window_set_vsync_mode(DisplayServer.VSYNC_DISABLED)
	_latest_renderer_stats.clear()
	_render_perf_rows.clear()
	_render_perf_sample_index = 0
	_proof_first_visible_ms = -1.0
	_proof_visibility_metric_available = false
	_proof_queue_pressure_available = false
	_proof_streaming_state_available = false
	_proof_residency_available = false
	_proof_chunk_monitor_available = false
	_proof_vram_cap_hit_available = false
	_proof_queue_pressure_frames = 0
	_proof_queue_pressure_candidate_frames = 0
	_proof_needed_set_available = false
	_proof_needed_set_all = _new_needed_set_window()
	_proof_needed_set_steady = _new_needed_set_window()
	_proof_vram_cap_hit_frames = 0
	_proof_chunk_loads_per_frame.clear()
	_proof_chunk_evictions_per_frame.clear()
	_proof_steady_chunk_loads_per_frame.clear()
	_proof_steady_chunk_evictions_per_frame.clear()
	_proof_last_uploaded_splats = 0
	_proof_last_total_splats = 0
	_proof_last_visible_splats = 0

func _config_for_preset(preset: String) -> Dictionary:
	match preset:
		"streaming_corridor":
			return {
				"camera_mode": "corridor",
				"cols": 2,
				"rows": 8,
				"spacing": 14.0,
				"max_splats": 120000,
				"lod_bias": 1.15,
				"lod_max_distance": 500.0,
				"rotate_instances": false,
				"rotate_speed": 0.0,
				"lighting_animate": false,
				"wind_enabled": false,
				"wind_strength": 0.0,
				"effects_enabled": false,
				"corridor_length": 120.0,
				"corridor_speed": 14.0,
			}
		"city_flyover":
			return {
				"camera_mode": "flyover",
				"cols": 4,
				"rows": 4,
				"spacing": 18.0,
				"max_splats": 140000,
				"lod_bias": 1.1,
				"lod_max_distance": 650.0,
				"rotate_instances": false,
				"rotate_speed": 0.0,
				"lighting_animate": false,
				"wind_enabled": false,
				"wind_strength": 0.0,
				"effects_enabled": false,
				"orbit_radius": 90.0,
				"orbit_height": 38.0,
				"orbit_speed": 0.18,
			}
		"instance_storm":
			return {
				"camera_mode": "orbit",
				"cols": 6,
				"rows": 6,
				"spacing": 10.0,
				"max_splats": 100000,
				"lod_bias": 1.2,
				"lod_max_distance": 450.0,
				"rotate_instances": true,
				"rotate_speed": 0.8,
				"lighting_animate": false,
				"wind_enabled": false,
				"wind_strength": 0.0,
				"effects_enabled": false,
				"orbit_radius": 48.0,
				"orbit_height": 14.0,
				"orbit_speed": 0.32,
			}
		"dense_resident_2m":
			# TEMPORARY: force 64-bit sort keys until the 32-bit packing has a
			# proper bit-budget (current 16 tile / 8 depth / 8 tie produces
			# wrong-depth-sort artifacts that visibly worsen on camera orbit
			# at this density). Restoring 32-bit needs either tile_bits=13 to
			# free 3 bits for tie+depth or a fundamentally different packing.
			# Per-instance LOD floor is min_splats_per_frame=10000 (see
			# modules/gaussian_splatting/core/gaussian_splat_quality_config.h:18),
			# so each instance contributes ~10k visible regardless of the asset's
			# loaded count. 14x14 = 196 instances thus yields ~1.96M visible,
			# close to the requested 2M-splat target. Distance/LOD/screen culling
			# are disabled and lod_bias is raised so the floor stays the cap.
			# Camera is pulled back enough that the full 196-instance grid fits
			# inside the frustum.
			return {
				"camera_mode": "orbit",
				"cols": 14,
				"rows": 14,
				"spacing": 12.0,
				"max_splats": 32000,
				"lod_bias": 2.0,
				"lod_max_distance": 4000.0,
				"rotate_instances": false,
				"rotate_speed": 0.0,
				"lighting_animate": false,
				"wind_enabled": false,
				"wind_strength": 0.0,
				"effects_enabled": false,
				"orbit_radius": 240.0,
				"orbit_height": 150.0,
				"orbit_speed": 0.08,
				"sort_key_bits": 64,
				"sort_tile_bits": 32,
				"sort_depth_bits": 32,
				"splat_skip_enabled": false,
				"sh_reduction_enabled": false,
				"opacity_fade_enabled": false,
				"distance_cull_enabled": false,
				"distance_cull_start": 4000.0,
				"distance_cull_max_rate": 0.0,
				"tiny_splat_screen_radius": 0.1,
				"overflow_autotune_enabled": false,
				"max_overlap_records": 50000000,
			}
		"lighting_stress":
			return {
				"camera_mode": "orbit",
				"cols": 3,
				"rows": 3,
				"spacing": 16.0,
				"max_splats": 75000,
				"lod_bias": 1.1,
				"lod_max_distance": 500.0,
				"rotate_instances": false,
				"rotate_speed": 0.0,
				"lighting_animate": true,
				"direct_light_scale": 1.0,
				"indirect_sh_scale": 0.75,
				"shadow_strength": 0.5,
				"wind_enabled": false,
				"wind_strength": 0.0,
				"effects_enabled": false,
				"orbit_radius": 42.0,
				"orbit_height": 12.0,
				"orbit_speed": 0.25,
			}
		"animation_arena":
			return {
				"camera_mode": "orbit",
				"cols": 3,
				"rows": 3,
				"spacing": 12.0,
				"max_splats": 90000,
				"lod_bias": 1.15,
				"lod_max_distance": 450.0,
				"rotate_instances": true,
				"rotate_speed": 0.5,
				"lighting_animate": true,
				"direct_light_scale": 1.0,
				"indirect_sh_scale": 0.75,
				"shadow_strength": 0.5,
				"wind_enabled": true,
				"wind_strength": 0.45,
				"effects_enabled": true,
				"orbit_radius": 34.0,
				"orbit_height": 10.0,
				"orbit_speed": 0.35,
			}
		"lod_torture":
			return {
				"camera_mode": "lod_pulse",
				"cols": 2,
				"rows": 4,
				"spacing": 18.0,
				"max_splats": 130000,
				"lod_bias": 1.0,
				"lod_max_distance": 550.0,
				"rotate_instances": false,
				"rotate_speed": 0.0,
				"lighting_animate": false,
				"wind_enabled": false,
				"wind_strength": 0.0,
				"effects_enabled": false,
				"pulse_min_radius": 20.0,
				"pulse_max_radius": 130.0,
				"pulse_speed": 1.25,
			}
		"integrity_sentinel":
			return {
				"camera_mode": "sentinel",
				"cols": 1,
				"rows": 1,
				"spacing": 1.0,
				"max_splats": 50000,
				"lod_bias": 1.1,
				"lod_max_distance": 350.0,
				"rotate_instances": false,
				"rotate_speed": 0.0,
				"lighting_animate": false,
				"wind_enabled": false,
				"wind_strength": 0.0,
				"effects_enabled": false,
			}
		"long_soak":
			return {
				"camera_mode": "orbit",
				"cols": 2,
				"rows": 2,
				"spacing": 24.0,
				"max_splats": 70000,
				"lod_bias": 1.2,
				"lod_max_distance": 600.0,
				"rotate_instances": false,
				"rotate_speed": 0.0,
				"lighting_animate": true,
				"direct_light_scale": 1.0,
				"indirect_sh_scale": 0.75,
				"shadow_strength": 0.5,
				"wind_enabled": false,
				"wind_strength": 0.0,
				"effects_enabled": false,
				"orbit_radius": 58.0,
				"orbit_height": 18.0,
				"orbit_speed": 0.08,
			}
		"parity_fidelity":
			return {
				"camera_mode": "orbit",
				"cols": 1,
				"rows": 1,
				"spacing": 1.0,
				"max_splats": 10000000,
				"lod_bias": 1.0,
				"lod_max_distance": 1500.0,
				"rotate_instances": false,
				"rotate_speed": 0.0,
				"lighting_animate": false,
				"wind_enabled": false,
				"wind_strength": 0.0,
				"effects_enabled": false,
				"orbit_radius": 26.0,
				"orbit_height": 9.0,
				"orbit_speed": 0.14,
				"splat_skip_enabled": false,
				"sh_reduction_enabled": false,
				"opacity_fade_enabled": false,
				"distance_cull_enabled": false,
				"distance_cull_start": 1000.0,
				"distance_cull_max_rate": 0.0,
				"tiny_splat_screen_radius": 0.1,
				"overflow_autotune_enabled": false,
				"max_overlap_records": 200000000,
			}
		"sort32_coplanar_alpha":
			return {
				"camera_mode": "fixed",
				"cols": 4,
				"rows": 4,
				"spacing": 0.0,
				"max_splats": 45000,
				"lod_bias": 2.0,
				"lod_max_distance": 500.0,
				"rotate_instances": false,
				"rotate_speed": 0.0,
				"lighting_animate": false,
				"wind_enabled": false,
				"wind_strength": 0.0,
				"effects_enabled": false,
				"route_policy": 0,
				"fixed_camera_position": Vector3(0.0, 6.0, 18.0),
				"fixed_camera_look_at": Vector3(0.0, 1.6, 0.0),
				"camera_near": 0.03,
				"camera_far": 400.0,
				"camera_fov": 55.0,
				"splat_skip_enabled": false,
				"sh_reduction_enabled": false,
				"opacity_fade_enabled": false,
				"distance_cull_enabled": false,
				"distance_cull_start": 500.0,
				"distance_cull_max_rate": 0.0,
				"tiny_splat_screen_radius": 0.1,
				"overflow_autotune_enabled": false,
				"max_overlap_records": 12000000,
				"sort_key_bits": 32,
				"sort_tile_bits": 16,
				"sort_depth_bits": 16,
				"sort_enable_tie_breaker": false,
			}
		"sort32_near_camera_large":
			return {
				"camera_mode": "fixed",
				"cols": 2,
				"rows": 2,
				"spacing": 1.0,
				"max_splats": 60000,
				"lod_bias": 2.0,
				"lod_max_distance": 500.0,
				"rotate_instances": false,
				"rotate_speed": 0.0,
				"lighting_animate": false,
				"wind_enabled": false,
				"wind_strength": 0.0,
				"effects_enabled": false,
				"route_policy": 0,
				"instance_scale": 5.0,
				"fixed_camera_position": Vector3(0.0, 1.5, 5.5),
				"fixed_camera_look_at": Vector3(0.0, 1.2, 0.0),
				"camera_near": 0.01,
				"camera_far": 300.0,
				"camera_fov": 70.0,
				"splat_skip_enabled": false,
				"sh_reduction_enabled": false,
				"opacity_fade_enabled": false,
				"distance_cull_enabled": false,
				"distance_cull_start": 500.0,
				"distance_cull_max_rate": 0.0,
				"tiny_splat_screen_radius": 0.1,
				"overflow_autotune_enabled": false,
				"max_overlap_records": 18000000,
				"sort_key_bits": 32,
				"sort_tile_bits": 16,
				"sort_depth_bits": 16,
				"sort_enable_tie_breaker": false,
			}
		"sort32_depth_range":
			return {
				"camera_mode": "fixed",
				"cols": 1,
				"rows": 8,
				"spacing": 1.0,
				"max_splats": 35000,
				"lod_bias": 2.0,
				"lod_max_distance": 2500.0,
				"rotate_instances": false,
				"rotate_speed": 0.0,
				"lighting_animate": false,
				"wind_enabled": false,
				"wind_strength": 0.0,
				"effects_enabled": false,
				"route_policy": 0,
				"depth_stack_start_z": -4.0,
				"depth_stack_step_z": -130.0,
				"focus_offset_z": -260.0,
				"fixed_camera_position": Vector3(0.0, 5.0, 12.0),
				"fixed_camera_look_at": Vector3(0.0, 2.0, -420.0),
				"camera_near": 0.02,
				"camera_far": 1800.0,
				"camera_fov": 42.0,
				"splat_skip_enabled": false,
				"sh_reduction_enabled": false,
				"opacity_fade_enabled": false,
				"distance_cull_enabled": false,
				"distance_cull_start": 2500.0,
				"distance_cull_max_rate": 0.0,
				"tiny_splat_screen_radius": 0.1,
				"overflow_autotune_enabled": false,
				"max_overlap_records": 12000000,
				"sort_key_bits": 32,
				"sort_tile_bits": 12,
				"sort_depth_bits": 20,
				"sort_enable_tie_breaker": false,
			}
		"sort32_tile_bit_pressure":
			return {
				"camera_mode": "fixed",
				"cols": 2,
				"rows": 2,
				"spacing": 8.0,
				"max_splats": 40000,
				"lod_bias": 2.0,
				"lod_max_distance": 600.0,
				"rotate_instances": false,
				"rotate_speed": 0.0,
				"lighting_animate": false,
				"wind_enabled": false,
				"wind_strength": 0.0,
				"effects_enabled": false,
				"route_policy": 0,
				"instance_pipeline_enabled": false,
				"fixed_camera_position": Vector3(0.0, 7.0, 24.0),
				"fixed_camera_look_at": Vector3(0.0, 2.0, 0.0),
				"camera_near": 0.03,
				"camera_far": 500.0,
				"camera_fov": 60.0,
				"splat_skip_enabled": false,
				"sh_reduction_enabled": false,
				"opacity_fade_enabled": false,
				"distance_cull_enabled": false,
				"distance_cull_start": 600.0,
				"distance_cull_max_rate": 0.0,
				"tiny_splat_screen_radius": 0.1,
				"overflow_autotune_enabled": false,
				"max_overlap_records": 12000000,
				"sort_key_bits": 32,
				"sort_tile_bits": 8,
				"sort_depth_bits": 24,
				"sort_enable_tie_breaker": false,
			}
		_:
			return {
				"camera_mode": "orbit",
				"cols": 1,
				"rows": 1,
				"spacing": 1.0,
				"max_splats": 50000,
				"lod_bias": 1.2,
				"lod_max_distance": 500.0,
				"rotate_instances": false,
				"rotate_speed": 0.0,
				"lighting_animate": false,
				"wind_enabled": false,
				"wind_strength": 0.0,
				"effects_enabled": false,
				"orbit_radius": 34.0,
				"orbit_height": 11.0,
				"orbit_speed": 0.24,
			}

func _resolved_asset_path() -> String:
	var scene_id := BenchmarkSceneContract.scene_id_from_path(get_tree().current_scene.scene_file_path)
	return BenchmarkSceneContract.resolve_asset_path(scene_id, lane_id, asset_override_path, placeholder_asset_path)

## Issue #669: abort the lane instead of measuring a workload that does not exist.
##
## Writes NO report and exits non-zero, so no downstream consumer can mistake the
## run for evidence. The message names the asset and the prep command because the
## fixture is gitignored and generated, so "missing" is the expected state of a
## fresh clone rather than an exotic failure.
func _abort_lane(reason: String, asset_path: String) -> void:
	_lane_aborted = true
	_state_running = false
	var prep_command := BenchmarkSceneContract.fixture_prep_command()
	var message := "[BENCH-LANE] FATAL | lane=%s | %s" % [lane_id, reason]
	push_error(message)
	printerr(message)
	printerr("[BENCH-LANE] FATAL | missing/invalid asset: %s" % asset_path)
	printerr("[BENCH-LANE] FATAL | generate benchmark fixtures with:")
	printerr("[BENCH-LANE] FATAL |   %s" % prep_command)
	printerr("[BENCH-LANE] FATAL | no report written; this run is NOT benchmark evidence.")
	if is_inside_tree():
		get_tree().quit(ABORT_EXIT_CODE)

func _build_instances(config: Dictionary) -> void:
	for child in instance_root.get_children():
		child.queue_free()
	_instance_nodes.clear()
	_primary_renderer_owner = null
	_max_node_visible_splats = 0
	_max_total_visible_splats = 0

	var cols := int(config.get("cols", 1))
	var rows := int(config.get("rows", 1))
	var spacing := float(config.get("spacing", 1.0))
	var max_splats := int(config.get("max_splats", 50000))
	var lod_bias := float(config.get("lod_bias", 1.1))
	var max_render_distance := float(config.get("lod_max_distance", 400.0))
	var instance_scale := float(config.get("instance_scale", 1.0))
	var depth_stack_start_z := float(config.get("depth_stack_start_z", 0.0))
	var depth_stack_step_z := float(config.get("depth_stack_step_z", 0.0))
	var asset_path := _resolved_asset_path()
	var splat_asset := _load_scene_asset(asset_path)
	# Issue #669: FAIL CLOSED on an absent fixture. Previously this pushed an error and
	# returned, leaving the lane to measure an empty scene — which renders FASTER than a
	# real one, so the failure presented as a spectacular result (0 splats, ~16k FPS,
	# score 95, "keep current settings"). A lane with no content is not a slow benchmark,
	# it is not a benchmark.
	if splat_asset == null:
		_abort_lane(
			"required benchmark fixture could not be loaded: %s" % asset_path,
			asset_path
		)
		return

	# Issue #669: FAIL CLOSED on an undersized fixture. `prepare_synthetic_assets.py`
	# without --godot-binary falls back to Python generators that write test_splats.ply
	# with 1024 splats instead of the canonical 10000, so a contributor following the
	# docs would silently benchmark a 10x-smaller workload.
	var required_splats := BenchmarkSceneContract.min_splat_count_for(asset_path)
	if required_splats > 0:
		var actual_splats := int(splat_asset.get_splat_count())
		if actual_splats < required_splats:
			_abort_lane(
				"fixture %s has %d splats but lane '%s' requires >= %d (a different workload; it will not reproduce published numbers)" % [
					asset_path, actual_splats, lane_id, required_splats
				],
				asset_path
			)
			return

	for row in range(rows):
		for col in range(cols):
			var instance_index := row * cols + col
			var node := GaussianSplatNode3D.new()
			node.name = "Lane_%02d_%02d" % [row, col]
			node.splat_asset = splat_asset
			node.position = Vector3(
				(float(col) - float(cols - 1) * 0.5) * spacing,
				0.0,
				(float(row) - float(rows - 1) * 0.5) * spacing
			)
			if not is_zero_approx(depth_stack_step_z) or not is_zero_approx(depth_stack_start_z):
				node.position = Vector3(node.position.x, node.position.y, depth_stack_start_z + float(instance_index) * depth_stack_step_z)
			if not is_equal_approx(instance_scale, 1.0):
				node.scale = Vector3.ONE * instance_scale
			node.set("quality/preset", GaussianSplatNode3D.QUALITY_CUSTOM)
			node.set("quality/max_splat_count", max_splats)
			node.set("quality/lod_bias", lod_bias)
			node.set("quality/max_render_distance", max_render_distance)
			instance_root.add_child(node)
			_instance_nodes.append(node)
			if _primary_renderer_owner == null:
				_primary_renderer_owner = node

	# Issue #669: a lane that instantiated no splat nodes measures an empty scene.
	# Catch it regardless of HOW the count reached zero (bad rows/cols config, a future
	# spawn path, etc.) rather than only on the asset-load route checked above.
	if _instance_nodes.is_empty():
		_abort_lane(
			"lane '%s' instantiated 0 splat nodes (cols=%d rows=%d); an empty scene is not a benchmark" % [
				lane_id, cols, rows
			],
			asset_path
		)
		return

func _resolve_focus_point() -> Vector3:
	return instance_root.global_position + Vector3(
		float(_lane_config.get("focus_offset_x", 0.0)),
		float(_lane_config.get("focus_offset_y", 2.0)),
		float(_lane_config.get("focus_offset_z", 0.0))
	)

func _update_camera() -> void:
	var camera_mode := str(_lane_config.get("camera_mode", "orbit"))

	if camera_mode == "fixed":
		var fixed_position: Vector3 = _lane_config.get("fixed_camera_position", _focus_point + Vector3(0.0, 8.0, 28.0))
		var fixed_look_at: Vector3 = _lane_config.get("fixed_camera_look_at", _focus_point)
		camera.global_position = fixed_position
		camera.look_at(fixed_look_at, Vector3.UP)
		return

	if camera_mode == "corridor":
		var length := float(_lane_config.get("corridor_length", 80.0))
		var speed := float(_lane_config.get("corridor_speed", 10.0))
		var z := -length + fposmod(_elapsed_s * speed, length * 2.0)
		var x := sin(_elapsed_s * 0.45) * 8.0
		camera.global_position = _focus_point + Vector3(x, 9.0, z)
		camera.look_at(_focus_point + Vector3(0.0, 0.0, z + 25.0), Vector3.UP)
		return

	if camera_mode == "flyover":
		var fly_radius := float(_lane_config.get("orbit_radius", 85.0))
		var fly_height := float(_lane_config.get("orbit_height", 36.0))
		var fly_speed := float(_lane_config.get("orbit_speed", 0.2))
		var fly_angle := _elapsed_s * fly_speed
		camera.global_position = _focus_point + Vector3(cos(fly_angle) * fly_radius, fly_height, sin(fly_angle) * fly_radius)
		camera.look_at(_focus_point + Vector3(0.0, -2.0, 0.0), Vector3.UP)
		return

	if camera_mode == "lod_pulse":
		var pulse_min := float(_lane_config.get("pulse_min_radius", 20.0))
		var pulse_max := float(_lane_config.get("pulse_max_radius", 100.0))
		var pulse_speed := float(_lane_config.get("pulse_speed", 1.0))
		var pulse := 0.5 + 0.5 * sin(_elapsed_s * pulse_speed)
		var radius := lerpf(pulse_min, pulse_max, pulse)
		var pulse_angle := _elapsed_s * 0.4
		camera.global_position = _focus_point + Vector3(cos(pulse_angle) * radius, 10.0, sin(pulse_angle) * radius)
		camera.look_at(_focus_point, Vector3.UP)
		return

	if camera_mode == "sentinel":
		var t := fposmod(_elapsed_s, 6.0)
		if t < 2.0:
			camera.global_position = _focus_point + Vector3(0.0, 11.0, 32.0)
		elif t < 4.0:
			camera.global_position = _focus_point + Vector3(22.0, 9.0, 10.0)
		else:
			camera.global_position = _focus_point + Vector3(-18.0, 13.0, -16.0)
		camera.look_at(_focus_point, Vector3.UP)
		return

	var orbit_radius := float(_lane_config.get("orbit_radius", 32.0))
	var orbit_height := float(_lane_config.get("orbit_height", 11.0))
	var orbit_speed := float(_lane_config.get("orbit_speed", 0.22))
	var angle := _elapsed_s * orbit_speed
	camera.global_position = _focus_point + Vector3(cos(angle) * orbit_radius, orbit_height, sin(angle) * orbit_radius)
	camera.look_at(_focus_point, Vector3.UP)

func _animate_lane(delta: float) -> void:
	if bool(_lane_config.get("rotate_instances", false)):
		var rotate_speed := float(_lane_config.get("rotate_speed", 0.4))
		for i in range(_instance_nodes.size()):
			var node: Node3D = _instance_nodes[i]
			if node == null:
				continue
			node.rotate_y(delta * rotate_speed * (1.0 + float(i % 5) * 0.1))

	if bool(_lane_config.get("lighting_animate", false)):
		var phase := _elapsed_s * 0.6
		omni_light_a.global_position = _focus_point + Vector3(16.0 * sin(phase), 8.0, 16.0 * cos(phase))
		omni_light_b.global_position = _focus_point + Vector3(16.0 * cos(phase + PI * 0.5), 9.5, 16.0 * sin(phase + PI * 0.5))
		spot_light.global_position = _focus_point + Vector3(20.0 * sin(phase * 0.7), 12.0, 20.0 * cos(phase * 0.7))
		spot_light.look_at(_focus_point + Vector3(0.0, 2.0, 0.0), Vector3.UP)

func _apply_dynamic_lane_settings() -> void:
	if bool(_lane_config.get("effects_enabled", false)):
		var t := _elapsed_s * 0.9
		_set_project_setting("rendering/gaussian_splatting/effects/sphere_effector_center_x", _focus_point.x + sin(t) * 12.0)
		_set_project_setting("rendering/gaussian_splatting/effects/sphere_effector_center_y", _focus_point.y + 2.0)
		_set_project_setting("rendering/gaussian_splatting/effects/sphere_effector_center_z", _focus_point.z + cos(t) * 12.0)

	if str(_lane_config.get("camera_mode", "")) == "lod_pulse":
		var bias := 1.0 + 0.25 * (0.5 + 0.5 * sin(_elapsed_s * 1.2))
		_set_project_setting("rendering/gaussian_splatting/lod/bias", bias)
		for node_variant in _instance_nodes:
			var node: Node3D = node_variant
			if node != null:
				node.set("quality/lod_bias", bias)

	_apply_renderer_overrides_from_config()

func _apply_renderer_overrides_from_config() -> void:
	var has_distance_cull_enabled := _lane_config.has("distance_cull_enabled")
	var has_distance_cull_start := _lane_config.has("distance_cull_start")
	var has_distance_cull_max_rate := _lane_config.has("distance_cull_max_rate")
	var has_tiny_radius := _lane_config.has("tiny_splat_screen_radius")
	var has_overflow_autotune := _lane_config.has("overflow_autotune_enabled")
	if not has_distance_cull_enabled and not has_distance_cull_start and not has_distance_cull_max_rate and not has_tiny_radius and not has_overflow_autotune:
		return

	for node_variant in _instance_nodes:
		var node: Node3D = node_variant
		if node == null or not node.has_method("get_renderer"):
			continue
		var renderer = node.get_renderer()
		if renderer == null:
			continue
		if has_distance_cull_enabled and renderer.has_method("set_distance_cull_enabled"):
			renderer.set_distance_cull_enabled(bool(_lane_config.get("distance_cull_enabled")))
		if has_distance_cull_start and renderer.has_method("set_distance_cull_start"):
			renderer.set_distance_cull_start(float(_lane_config.get("distance_cull_start")))
		if has_distance_cull_max_rate and renderer.has_method("set_distance_cull_max_rate"):
			renderer.set_distance_cull_max_rate(float(_lane_config.get("distance_cull_max_rate")))
		if has_tiny_radius and renderer.has_method("set_tiny_splat_screen_radius"):
			renderer.set_tiny_splat_screen_radius(float(_lane_config.get("tiny_splat_screen_radius")))
		if has_overflow_autotune and renderer.has_method("set_overflow_autotune_enabled"):
			renderer.set_overflow_autotune_enabled(bool(_lane_config.get("overflow_autotune_enabled")))

func _sample_metrics(delta: float) -> void:
	var frame_ms := delta * 1000.0
	var fps := 1.0 / delta
	_frame_ms.append(frame_ms)
	_fps.append(fps)
	if _elapsed_s < benchmark_warmup:
		_warmup_frame_ms.append(frame_ms)
		_warmup_fps.append(fps)
	else:
		_steady_frame_ms.append(frame_ms)
		_steady_fps.append(fps)

	# MONITOR_KEYS carries FULL ids so tests/ci/check_shipped_project_scripts.py
	# can check each one against the registered set; the short name is derived
	# back here, so the result dictionary keys are unchanged. Refs #833.
	for monitor_id in MONITOR_KEYS:
		var key := monitor_id.trim_prefix("gaussian_splatting/")
		if not Performance.has_custom_monitor(monitor_id):
			continue
		var value := float(Performance.get_custom_monitor(monitor_id))
		_update_monitor_peak(_monitor_max, key, value)
		if _elapsed_s < benchmark_warmup:
			_update_monitor_peak(_warmup_monitor_max, key, value)
		else:
			_update_monitor_peak(_steady_monitor_max, key, value)

	var total_visible := 0
	for node_variant in _instance_nodes:
		var node: Node3D = node_variant
		if node != null and node.has_method("get_visible_splat_count"):
			total_visible += int(node.get_visible_splat_count())
	if total_visible > _max_total_visible_splats:
		_max_total_visible_splats = total_visible

	if _primary_renderer_owner != null and _primary_renderer_owner.has_method("get_visible_splat_count"):
		var visible := int(_primary_renderer_owner.get_visible_splat_count())
		if visible > _max_node_visible_splats:
			_max_node_visible_splats = visible

	var renderer = _get_primary_renderer()
	if renderer != null and renderer.has_method("get_render_stats"):
		var renderer_stats = renderer.get_render_stats()
		if renderer_stats is Dictionary:
			_latest_renderer_stats = renderer_stats
			_sample_proof_metrics(renderer_stats)
	_capture_render_perf_row(renderer, frame_ms, fps)

func _capture_render_perf_row(renderer: Object, frame_ms: float, fps: float) -> void:
	if not perf_capture_enabled:
		return
	if renderer == null:
		return
	if _render_perf_rows.size() >= perf_capture_max_rows:
		return
	var frame_index := _frame_ms.size()
	if frame_index <= 0 or ((frame_index - 1) % perf_capture_interval_frames) != 0:
		return
	var phase := "warmup" if _elapsed_s < benchmark_warmup else "steady"
	var row := BenchmarkMetricsUtil.capture_render_perf_row(renderer, {
		"lane_id": lane_id,
		"lane_name": lane_name,
		"lane_preset": lane_preset,
		"phase": phase,
		"sample_index": _render_perf_sample_index,
		"elapsed_s": _elapsed_s,
		"frame_ms": frame_ms,
		"fps": fps,
		"camera_mode": str(_lane_config.get("camera_mode", "orbit")),
		"capture_tag": _resolved_capture_tag(),
	}, {
		"include_pipeline_trace_dump": perf_capture_include_trace_dump,
	})
	_render_perf_rows.append(row)
	_render_perf_sample_index += 1

func _update_monitor_peak(target: Dictionary, key: String, value: float) -> void:
	if not target.has(key) or value > float(target[key]):
		target[key] = value

func _read_stat_int(stats: Dictionary, keys: Array[String], default_value: int = 0) -> int:
	for key in keys:
		if stats.has(key):
			return int(stats.get(key, default_value))
	return default_value

func _read_stat_int_max(stats: Dictionary, keys: Array[String], default_value: int = 0) -> int:
	var best := default_value
	for key in keys:
		if stats.has(key):
			best = max(best, int(stats.get(key, default_value)))
	return best

func _read_stat_optional_bool(stats: Dictionary, keys: Array[String]) -> Variant:
	for key in keys:
		if stats.has(key):
			return bool(stats.get(key, false))
	return null

func _sample_proof_metrics(stats: Dictionary) -> void:
	var visible := _read_stat_int_max(stats, ["visible_after_culling", "visible_splats", "cull_cpu_visible_count"], -1)
	if visible >= 0:
		_proof_visibility_metric_available = true
		_proof_last_visible_splats = visible
		if _proof_first_visible_ms < 0.0 and visible > 0:
			_proof_first_visible_ms = _elapsed_s * 1000.0

	# The renderer resets uploaded_splat_count but nothing writes it, so its 0 is not a measurement:
	# uploaded_splats is null in the proof unless the counter ever moves (#1697).
	var uploaded := _read_stat_int_max(stats, ["uploaded_splat_count"], 0)
	var total := _read_stat_int_max(stats, ["total_splats", "uploaded_splat_count"], -1)
	if total > 0:
		_proof_residency_available = true
		_proof_last_uploaded_splats = uploaded
		_proof_last_total_splats = total

	# Same warm-up boundary as _sample_metrics, which decides what steady_overall is.
	var in_steady_window := _elapsed_s >= benchmark_warmup
	if Performance.has_custom_monitor("gaussian_splatting/streaming_chunks_loaded_this_frame"):
		_proof_chunk_monitor_available = true
		var loads := float(Performance.get_custom_monitor("gaussian_splatting/streaming_chunks_loaded_this_frame"))
		_proof_chunk_loads_per_frame.append(loads)
		if in_steady_window:
			_proof_steady_chunk_loads_per_frame.append(loads)
	if Performance.has_custom_monitor("gaussian_splatting/streaming_chunks_evicted_this_frame"):
		_proof_chunk_monitor_available = true
		var evictions := float(Performance.get_custom_monitor("gaussian_splatting/streaming_chunks_evicted_this_frame"))
		_proof_chunk_evictions_per_frame.append(evictions)
		if in_steady_window:
			_proof_steady_chunk_evictions_per_frame.append(evictions)

	if Performance.has_custom_monitor("gaussian_splatting/streaming_loaded_chunks"):
		_proof_atlas_published_available = true
		_proof_last_loaded_chunks = int(Performance.get_custom_monitor("gaussian_splatting/streaming_loaded_chunks"))
	if Performance.has_custom_monitor("gaussian_splatting/streaming_atlas_published_chunks"):
		_proof_atlas_published_available = true
		_proof_last_atlas_published_chunks = int(Performance.get_custom_monitor("gaussian_splatting/streaming_atlas_published_chunks"))

	var queue_pressure_active := false
	if Performance.has_custom_monitor("gaussian_splatting/streaming_queue_pressure_active"):
		_proof_queue_pressure_available = true
		queue_pressure_active = float(Performance.get_custom_monitor("gaussian_splatting/streaming_queue_pressure_active")) > 0.0

	var vram_cap_monitor_hit := false
	if Performance.has_custom_monitor(STREAMING_VRAM_CHUNK_CAP_MONITOR):
		_proof_vram_cap_hit_available = true
		vram_cap_monitor_hit = int(Performance.get_custom_monitor(STREAMING_VRAM_CHUNK_CAP_MONITOR)) > 0

	var stream_state: Dictionary = {}
	if stats.has("streaming_state") and stats["streaming_state"] is Dictionary:
		stream_state = stats["streaming_state"]
	if not stream_state.is_empty():
		_proof_streaming_state_available = true
		_proof_queue_pressure_available = true
		queue_pressure_active = queue_pressure_active or bool(stream_state.get("queue_pressure_active", false))
		var diagnostics: Dictionary = {}
		if stream_state.has("diagnostics") and stream_state["diagnostics"] is Dictionary:
			diagnostics = stream_state["diagnostics"]
		if queue_pressure_active:
			_proof_queue_pressure_frames += 1
			var load_candidates := _read_stat_int(stream_state, ["scheduler_load_candidates"])
			if load_candidates > 0:
				_proof_queue_pressure_candidate_frames += 1
		# #1086: no_progress and scan_starved are no longer derived here from "zero
		# completions this frame" and "scan budget <= 1". The first depends on the
		# frame rate (~37 chunks/s at 200 fps completes nothing on ~80% of frames);
		# the second is the pack-saturation throttle doing its job. The engine
		# publishes the failure conditions themselves.
		if stream_state.has("needed_chunks") and stream_state.has("needed_resident_chunks"):
			_proof_needed_set_available = true
			_accumulate_needed_set_window(_proof_needed_set_all, stream_state)
			if _elapsed_s >= benchmark_warmup:
				_accumulate_needed_set_window(_proof_needed_set_steady, stream_state)

		var vram_cap_hit: Variant = _read_stat_optional_bool(
			stream_state,
			["vram_chunk_cap_hit", "vram_cap_hit", "streaming_vram_chunk_cap_hit"]
		)
		if vram_cap_hit == null:
			vram_cap_hit = _read_stat_optional_bool(
				diagnostics,
				["vram_chunk_cap_hit", "vram_cap_hit", "streaming_vram_chunk_cap_hit"]
			)
		if vram_cap_hit != null:
			_proof_vram_cap_hit_available = true
			vram_cap_monitor_hit = vram_cap_monitor_hit or bool(vram_cap_hit)
	elif queue_pressure_active:
		_proof_queue_pressure_frames += 1

	if vram_cap_monitor_hit:
		_proof_vram_cap_hit_frames += 1

func _new_needed_set_window() -> Dictionary:
	return {
		"frames": 0,
		"unmeasured_frames": 0,
		"demand_frames": 0,
		"ratio_sum": 0.0,
		"ratio_min": 1.0,
		"full_frames": 0,
		"stall_frames_seen": 0,
		"stalled_frames": 0,
		"stall_episodes": 0,
		"stall_seconds_max": 0.0,
		"was_stalled": false,
		"starvation_frames_seen": 0,
		"starvation_eligible_frames": 0,
		"scan_starved_frames": 0,
	}

func _accumulate_needed_set_window(window: Dictionary, stream_state: Dictionary) -> void:
	window["frames"] = int(window.get("frames", 0)) + 1
	# A frame on which the engine never built the needed set (update_streaming
	# returned early) is unmeasured, not "no demand"; it is kept out of every ratio.
	if stream_state.has("needed_set_measured") and not bool(stream_state["needed_set_measured"]):
		window["unmeasured_frames"] = int(window.get("unmeasured_frames", 0)) + 1
		return
	var needed := _read_stat_int(stream_state, ["needed_chunks"])
	var resident := _read_stat_int(stream_state, ["needed_resident_chunks"])
	if needed > 0:
		# Frames with an empty needed set carry no demand, so they neither help nor
		# hurt residency; they are counted in "frames" only.
		var ratio := clampf(float(resident) / float(needed), 0.0, 1.0)
		window["demand_frames"] = int(window.get("demand_frames", 0)) + 1
		window["ratio_sum"] = float(window.get("ratio_sum", 0.0)) + ratio
		window["ratio_min"] = minf(float(window.get("ratio_min", 1.0)), ratio)
		if resident >= needed:
			window["full_frames"] = int(window.get("full_frames", 0)) + 1
	# needed_set_stalled: the needed set has been incomplete with no net needed-set
	# progress for NEEDED_SET_STALL_THRESHOLD_SECONDS (0.5 s of clamped frame deltas).
	# Each key is read only when published, so a binary without it reads null, not 0.
	if stream_state.has("needed_set_stalled"):
		window["stall_frames_seen"] = int(window.get("stall_frames_seen", 0)) + 1
		var stalled := bool(stream_state["needed_set_stalled"])
		if stalled:
			window["stalled_frames"] = int(window.get("stalled_frames", 0)) + 1
			if not bool(window.get("was_stalled", false)):
				window["stall_episodes"] = int(window.get("stall_episodes", 0)) + 1
		window["was_stalled"] = stalled
		window["stall_seconds_max"] = maxf(float(window.get("stall_seconds_max", 0.0)),
				float(stream_state.get("needed_set_stall_seconds", 0.0)))
	# Starvation: eligible = unserved needed chunks while the scan had enqueue
	# headroom; starved = eligible and the scan found no load candidate.
	if stream_state.has("scheduler_visible_scan_starved") and stream_state.has("scheduler_visible_scan_starvation_eligible"):
		window["starvation_frames_seen"] = int(window.get("starvation_frames_seen", 0)) + 1
		if bool(stream_state["scheduler_visible_scan_starvation_eligible"]):
			window["starvation_eligible_frames"] = int(window.get("starvation_eligible_frames", 0)) + 1
		if bool(stream_state["scheduler_visible_scan_starved"]):
			window["scan_starved_frames"] = int(window.get("scan_starved_frames", 0)) + 1

func _proof_metric_summary(samples: Array) -> Dictionary:
	if samples.is_empty():
		return {
			"avg": null,
			"p95": null,
			"max": null,
			# null, not 0: no samples means the run measured nothing, which must stay
			# distinguishable from a run that measured zero chunk turnover (#1016).
			"total": null,
			"sample_count": 0,
		}
	var total := 0.0
	var max_value := 0.0
	for value in samples:
		var sample := float(value)
		total += sample
		max_value = maxf(max_value, sample)
	return {
		"avg": total / float(samples.size()),
		"p95": BenchmarkMetricsUtil.percentile(samples, 95.0),
		"max": max_value,
		# Cumulative over the samples passed in, not per-frame; _build_proof_metrics
		# passes the proof-window samples for the *_total fields. Chunk turnover over a whole traversal is the
		# thing that distinguishes streaming from a static scene wearing a streaming
		# label; per-frame avg/p95/max cannot express "the working set turned over once".
		"total": total,
		"sample_count": samples.size(),
	}

func _build_proof_metrics(overall: Dictionary, steady_overall: Dictionary, renderer_stats: Dictionary) -> Dictionary:
	var proof_summary: Dictionary = overall
	var proof_window := "overall"
	if BenchmarkMetricsUtil.has_samples(steady_overall):
		proof_summary = steady_overall
		proof_window = "steady_overall"

	var chunk_loads_summary := _proof_metric_summary(_proof_chunk_loads_per_frame)
	var chunk_evictions_summary := _proof_metric_summary(_proof_chunk_evictions_per_frame)
	# Turnover totals cover the proof window, not the run (#1016): when the window is
	# steady_overall, warm-up churn must not count toward the floors the release gate
	# reads. With no steady samples the window is "overall" and the run arrays are it.
	var chunk_loads_window_summary := chunk_loads_summary
	var chunk_evictions_window_summary := chunk_evictions_summary
	if proof_window == "steady_overall":
		chunk_loads_window_summary = _proof_metric_summary(_proof_steady_chunk_loads_per_frame)
		chunk_evictions_window_summary = _proof_metric_summary(_proof_steady_chunk_evictions_per_frame)
	var proof_samples := int(proof_summary.get("sample_count", 0))
	var avg_frame_ms := float(proof_summary.get("avg_frame_ms", 0.0))
	var p95_frame_ms := float(proof_summary.get("p95_frame_ms", 0.0))
	# #1086: residency is how complete the NEEDED set was (resident needed chunks /
	# needed chunks, averaged over the proof window's frames that had demand), not
	# visible splats over the whole world. The old ratio was capped at
	# quality/max_splat_count / total_splats (120,000 / 20,000,000 = 0.006 on the
	# corridor) however well streaming worked.
	var needed_window: Dictionary = _proof_needed_set_steady if proof_window == "steady_overall" else _proof_needed_set_all
	var demand_frames := int(needed_window.get("demand_frames", 0))
	var residency_ratio = null
	var residency_ratio_min = null
	var residency_full_frame_fraction = null
	if _proof_needed_set_available and demand_frames > 0:
		residency_ratio = float(needed_window["ratio_sum"]) / float(demand_frames)
		residency_ratio_min = float(needed_window["ratio_min"])
		residency_full_frame_fraction = float(needed_window["full_frames"]) / float(demand_frames)
	var no_progress_frames = null
	if int(needed_window.get("stall_frames_seen", 0)) > 0:
		no_progress_frames = int(needed_window["stalled_frames"])
	# null unless at least one frame COULD have starved: with no eligible frame the
	# check was never exercised, and a 0 would be the absence of a signal, not a pass.
	var starvation_eligible_frames := int(needed_window.get("starvation_eligible_frames", 0))
	var scan_starved_frames = null
	if int(needed_window.get("starvation_frames_seen", 0)) > 0 and starvation_eligible_frames > 0:
		scan_starved_frames = int(needed_window["scan_starved_frames"])

	return {
		"proof_window": proof_window,
		"proof_window_sample_count": proof_samples,
		"first_visible_ms": _proof_first_visible_ms if _proof_visibility_metric_available else null,
		"residency_ratio": residency_ratio,
		"residency_ratio_min": residency_ratio_min,
		"residency_full_frame_fraction": residency_full_frame_fraction,
		"residency_demand_frames": demand_frames if _proof_needed_set_available else null,
		"needed_set_unmeasured_frames": (
			int(needed_window.get("unmeasured_frames", 0)) if _proof_needed_set_available else null
		),
		"frame_p95_ms": p95_frame_ms if proof_samples > 0 else null,
		"frame_p95_to_avg_ratio": (
			p95_frame_ms / maxf(0.001, avg_frame_ms) if proof_samples > 0 else null
		),
		"queue_pressure_frames": _proof_queue_pressure_frames if _proof_queue_pressure_available else null,
		"queue_pressure_candidate_frames": (
			_proof_queue_pressure_candidate_frames if _proof_streaming_state_available else null
		),
		# #1086: proof-window frames on which the needed set had gone >= 0.5 s without
		# net needed-set progress (engine: needed_set_stalled; churn and prefetch are not
		# progress), and on which the visible scan had headroom but reached none of the
		# unserved demand (engine: scheduler_visible_scan_starved). null when the binary
		# does not publish the key, and scan_starved_frames is also null when no frame
		# was eligible to starve. Episodes and the longest stall are time-based, unlike
		# the frame count, for a contract that wants to gate on wall time.
		"no_progress_frames": no_progress_frames,
		"no_progress_episodes": int(needed_window["stall_episodes"]) if no_progress_frames != null else null,
		"no_progress_stall_seconds_max": float(needed_window["stall_seconds_max"]) if no_progress_frames != null else null,
		"scan_starved_frames": scan_starved_frames,
		"scan_starvation_eligible_frames": (
			starvation_eligible_frames if int(needed_window.get("starvation_frames_seen", 0)) > 0 else null
		),
		"vram_cap_hit_frames": _proof_vram_cap_hit_frames if _proof_vram_cap_hit_available else null,
		"chunk_loads_per_frame_avg": chunk_loads_summary.get("avg"),
		"chunk_loads_per_frame_p95": chunk_loads_summary.get("p95"),
		"chunk_loads_per_frame_max": chunk_loads_summary.get("max"),
		"chunk_loads_per_frame_samples": chunk_loads_summary.get("sample_count"),
		"chunk_loads_total": chunk_loads_window_summary.get("total"),
		"chunk_evictions_per_frame_avg": chunk_evictions_summary.get("avg"),
		"chunk_evictions_per_frame_p95": chunk_evictions_summary.get("p95"),
		"chunk_evictions_per_frame_max": chunk_evictions_summary.get("max"),
		"chunk_evictions_per_frame_samples": chunk_evictions_summary.get("sample_count"),
		"chunk_evictions_total": chunk_evictions_window_summary.get("total"),
		"uploaded_splats": _proof_last_uploaded_splats if _proof_residency_available and _proof_last_uploaded_splats > 0 else null,
		"total_splats": _proof_last_total_splats if _proof_residency_available else null,
		"visible_splats": _proof_last_visible_splats if _proof_visibility_metric_available else null,
		"loaded_chunks": _proof_last_loaded_chunks if _proof_atlas_published_available else null,
		"atlas_published_chunks": _proof_last_atlas_published_chunks if _proof_atlas_published_available else null,
		"visibility_telemetry_available": _proof_visibility_metric_available,
		"atlas_published_telemetry_available": _proof_atlas_published_available,
		"streaming_state_telemetry_available": _proof_streaming_state_available,
		# residency_ratio, no_progress_frames and scan_starved_frames all come from the
		# engine's needed-set telemetry; uploaded/total splats above keep their own gate.
		"residency_telemetry_available": _proof_needed_set_available,
		"chunk_monitor_telemetry_available": _proof_chunk_monitor_available,
		"queue_pressure_telemetry_available": _proof_queue_pressure_available,
		"vram_cap_telemetry_available": _proof_vram_cap_hit_available,
		"renderer_stat_keys": renderer_stats.keys(),
	}

func _get_primary_renderer():
	if _primary_renderer_owner != null and _primary_renderer_owner.has_method("get_renderer"):
		return _primary_renderer_owner.get_renderer()
	return null

# Enable per-renderer settings that perf-capture relies on. Two switches:
# (1) tile-renderer runtime statistics readback, so raster_total_tiles /
#     overlap_records / max_splats_per_tile / occupancy populate. The readback
#     is async (1-2 frame latency); it would otherwise be gated to HUD/tile-
#     grid/density overlays only.
# (2) pipeline trace events, gated behind --perf-capture-trace-dump so the
#     dump payload is only included when explicitly requested.
# Subclasses that override _build_instances should call this after their own
# renderer setup completes.
func _apply_perf_capture_renderer_settings() -> void:
	if not perf_capture_enabled:
		return
	for node in _instance_nodes:
		if node == null:
			continue
		if not node.has_method("get_renderer"):
			continue
		var renderer = node.get_renderer()
		if renderer == null:
			continue
		if renderer.has_method("set_perf_capture_force_runtime_statistics"):
			renderer.set_perf_capture_force_runtime_statistics(true)
		# Shader-internal raster counters explain the per-pixel raster loop's
		# cost (iterations, contributions, alpha-break breakdown). Toggling
		# this flag triggers a raster shader recompile (GS_COLLECT_RASTER_STATS
		# is a compile-time define), so the first frame after enabling will
		# pay the recompile cost; subsequent frames carry only the per-pixel
		# atomic-counter overhead.
		if renderer.has_method("set_perf_capture_raster_shader_counters"):
			renderer.set_perf_capture_raster_shader_counters(true)
		if perf_capture_include_trace_dump and renderer.has_method("set_debug_pipeline_trace_enabled"):
			renderer.set_debug_pipeline_trace_enabled(true)

func _collect_primary_node_quality() -> Dictionary:
	var out := {}
	if _primary_renderer_owner == null:
		return out
	out["quality_preset"] = int(_primary_renderer_owner.get("quality/preset"))
	out["quality_lod_bias"] = float(_primary_renderer_owner.get("quality/lod_bias"))
	out["quality_max_splat_count"] = int(_primary_renderer_owner.get("quality/max_splat_count"))
	out["quality_max_render_distance"] = float(_primary_renderer_owner.get("quality/max_render_distance"))
	return out

func _finish_benchmark() -> void:
	# Issue #669: an aborted lane never publishes a report. Belt-and-braces — _ready
	# already returns early — so no future refactor can reintroduce a vacuous report.
	if _lane_aborted:
		return
	_state_running = false
	_capture_due_frames(true)
	_result_report = _build_report()
	_restore_project_settings()
	_write_report(_result_report)

	if _orchestrated:
		emit_signal("benchmark_scene_finished", {
			"success": true,
			"lane_id": lane_id,
			"report_path": output_path,
			"report": _result_report,
		})
		queue_free()
		return

	if headless_summary or DisplayServer.get_name() == "headless":
		_print_headless_summary(_result_report)
		get_tree().quit(0)
		return

	print("[BENCH-LANE] complete | lane=%s press Esc to quit, R to rerun." % lane_id)

## Issue #669: true when the renderer resolved at least one real per-pass GPU
## timestamp. Mirrors the module's own `gpu_pass_breakdown_available` roll-up
## (render_streaming_orchestrator.cpp) so the two agree on what "GPU timing
## resolved" means. CPU-side dispatch/sync fallbacks are deliberately excluded:
## they are not GPU timestamps.
func _has_resolved_gpu_pass_timing(renderer_stats: Dictionary) -> bool:
	if bool(renderer_stats.get("gpu_pass_breakdown_available", false)):
		return true
	const PASS_VALID_KEYS := [
		"gpu_tile_overlap_count_time_valid",
		"gpu_tile_overlap_emit_time_valid",
		"gpu_tile_overlap_sort_time_valid",
		"gpu_tile_prefix_time_valid",
		"gpu_tile_raster_time_valid",
		"gpu_tile_resolve_time_valid",
	]
	for key_variant in PASS_VALID_KEYS:
		if bool(renderer_stats.get(str(key_variant), false)):
			return true
	return false

func _build_report() -> Dictionary:
	var overall: Dictionary = BenchmarkMetricsUtil.summarize_samples(_frame_ms, _fps)
	var warmup_overall: Dictionary = BenchmarkMetricsUtil.summarize_samples(_warmup_frame_ms, _warmup_fps)
	var steady_overall: Dictionary = BenchmarkMetricsUtil.summarize_samples(_steady_frame_ms, _steady_fps)
	var renderer_stats: Dictionary = _latest_renderer_stats.duplicate(true)
	var renderer = _get_primary_renderer()
	if renderer != null and renderer.has_method("get_render_stats"):
		var stats = renderer.get_render_stats()
		if stats is Dictionary:
			renderer_stats = stats
			_latest_renderer_stats = stats

	overall["route_uid"] = renderer_stats.get("route_uid", "")
	overall["sort_route_uid"] = renderer_stats.get("sort_route_uid", "")
	overall["data_source"] = renderer_stats.get("data_source", "")
	overall["stage_cull_status"] = renderer_stats.get("stage_cull_status", "")
	overall["stage_sort_status"] = renderer_stats.get("stage_sort_status", "")
	overall["stage_raster_status"] = renderer_stats.get("stage_raster_status", "")
	# #351: the renderer publishes all four cascade stage statuses; emit composite too so
	# the candidate stage_statuses roll-up is non-null for real lanes (codex #418).
	overall["stage_composite_status"] = renderer_stats.get("stage_composite_status", "")
	if renderer_stats.has("gpu_frame_time_ms"):
		var gpu_frame_ms := float(renderer_stats.get("gpu_frame_time_ms", 0.0))
		var gpu_frame_estimate := float(renderer_stats.get("gpu_frame_estimate_ms", 0.0))
		# Issue #669: `gpu_frame_time_source` and `gpu_timing_available` had NO producer
		# anywhere in the module, so these reads always fell through to their defaults and
		# reported "unavailable"/false even when per-pass timestamps resolved correctly and
		# summed to the frame total. That reads as a measured negative — a reader discounts
		# otherwise-valid data — which is worse than an absent field.
		#
		# The renderer does publish a real signal for this: `gpu_frame_time_valid`
		# (render_diagnostics_orchestrator.cpp, render_streaming_orchestrator.cpp). Derive
		# from that, and fall back to the per-pass validity flags so a resolved pass
		# breakdown is not reported as "no GPU timing".
		# `gpu_frame_estimate_ms` has no producer either, so the previous
		# "substitute the estimate when the source is stage_estimate" branch was
		# unreachable. It is not resurrected here: the estimate stays reported in its
		# own field and `gpu_time_frame_ms` stays strictly measured, so a lane can
		# never present an estimate as a measurement.
		#
		# The source is deliberately three-state. `check_renderer_release_gates.py`
		# requires an explicit "unavailable" marker whenever timing is not available,
		# so anything not backed by a real timestamp must report exactly that.
		# A positive frame time is required before claiming availability, in either
		# direction: check_renderer_release_gates.py treats available=true with a
		# non-positive gpu_time_frame_ms as an invalid lane, and "available" with
		# nothing to report would be a second flavour of the #669 defect.
		var gpu_frame_ms_usable := gpu_frame_ms > 0.0
		var gpu_frame_valid := bool(renderer_stats.get("gpu_frame_time_valid", false))
		var gpu_frame_source := "unavailable"
		if gpu_frame_ms_usable:
			if gpu_frame_valid:
				gpu_frame_source = "gpu_timestamp"
			elif _has_resolved_gpu_pass_timing(renderer_stats):
				gpu_frame_source = "gpu_pass_timestamps"
		var gpu_timing_ok := gpu_frame_source != "unavailable"
		overall["gpu_time_frame_ms"] = gpu_frame_ms
		overall["gpu_time_frame_estimate_ms"] = gpu_frame_estimate
		overall["gpu_time_frame_source"] = gpu_frame_source
		overall["gpu_frame_time_source"] = gpu_frame_source
		overall["gpu_timing_available"] = gpu_timing_ok
	if renderer_stats.has("stage_cull_time_ms"):
		overall["gpu_time_cull_ms"] = float(renderer_stats.get("stage_cull_time_ms", 0.0))
	if renderer_stats.has("gpu_tile_raster_time_ms"):
		overall["gpu_time_raster_ms"] = float(renderer_stats.get("gpu_tile_raster_time_ms", 0.0))
	if renderer_stats.has("instance_pipeline_execution_mode"):
		overall["instance_pipeline_execution_mode"] = renderer_stats.get("instance_pipeline_execution_mode", "")
	if renderer_stats.has("instance_pipeline_execution_path"):
		overall["instance_pipeline_execution_path"] = renderer_stats.get("instance_pipeline_execution_path", "")
	if renderer_stats.has("instance_pipeline_execution_reason"):
		overall["instance_pipeline_execution_reason"] = renderer_stats.get("instance_pipeline_execution_reason", "")
	var renderer_telemetry: Dictionary = {}
	for key_variant in RENDER_TELEMETRY_KEYS:
		var key := str(key_variant)
		if renderer_stats.has(key):
			var value: Variant = renderer_stats.get(key)
			overall[key] = value
			renderer_telemetry[key] = value

	var score_summary: Dictionary = overall
	var score_source := "overall"
	var score_monitor_max: Dictionary = _monitor_max
	if BenchmarkMetricsUtil.has_samples(steady_overall):
		score_summary = steady_overall
		score_source = "steady_overall"
		score_monitor_max = _steady_monitor_max

	var settings_now := _collect_current_project_settings()
	var score: float = BenchmarkMetricsUtil.compute_score(score_summary, score_monitor_max)
	var warmup_score = null
	if BenchmarkMetricsUtil.has_samples(warmup_overall):
		warmup_score = BenchmarkMetricsUtil.compute_score(warmup_overall, _warmup_monitor_max)
	var steady_score = null
	if BenchmarkMetricsUtil.has_samples(steady_overall):
		steady_score = BenchmarkMetricsUtil.compute_score(steady_overall, _steady_monitor_max)
	var recommendations: Array[Dictionary] = BenchmarkMetricsUtil.build_recommendations({
		"overall": score_summary,
		"monitor_max": score_monitor_max,
		"project_settings": settings_now,
	})
	var visual_summary := _build_visual_summary()
	var proof_metrics := _build_proof_metrics(overall, steady_overall, renderer_stats)

	return {
		"name": "GodotGS Benchmark Lane",
		"scene": get_tree().current_scene.scene_file_path,
		"lane_id": lane_id,
		"lane_name": lane_name,
		"lane_description": lane_description,
		"lane_preset": lane_preset,
		"lane_tag": lane_tag,
		"capture_tag": _resolved_capture_tag(),
		"instancing_mode": instancing_mode,
		"instancing_execution_mode": overall.get("instance_pipeline_execution_mode", ""),
		"instancing_execution_path": overall.get("instance_pipeline_execution_path", ""),
		"instancing_execution_reason": overall.get("instance_pipeline_execution_reason", ""),
		"duration_s": _elapsed_s,
		"configured_duration_s": benchmark_duration,
		"warmup_duration_s": benchmark_warmup,
		"output_path": output_path,
		"capture_output_dir": capture_dir,
		"capture_reference_dir": reference_dir,
		"timestamp_unix": Time.get_unix_time_from_system(),
		"platform": OS.get_name(),
		"asset_path": _resolved_asset_path(),
		"instance_count": _instance_nodes.size(),
		"node_visible_splats_max": _max_total_visible_splats,
		"node_total_visible_splats_max": _max_total_visible_splats,
		"node_primary_visible_splats_max": _max_node_visible_splats,
		"warmup_frame_count": int(warmup_overall.get("sample_count", 0)),
		"steady_frame_count": int(steady_overall.get("sample_count", 0)),
		"lane_config": _lane_config,
		"primary_node_quality": _collect_primary_node_quality(),
		"overall": overall,
		"warmup_overall": warmup_overall,
		"steady_overall": steady_overall,
		"renderer_telemetry": renderer_telemetry,
		"score_source": score_source,
		"monitor_max": _monitor_max,
		"warmup_monitor_max": _warmup_monitor_max,
		"steady_monitor_max": _steady_monitor_max,
		"score_monitor_max": score_monitor_max,
		"project_settings": settings_now,
		"score": score,
		"warmup_score": warmup_score,
		"steady_score": steady_score,
		"proof_metrics": proof_metrics,
		"captures": _capture_records,
		"render_perf_capture": {
			"enabled": perf_capture_enabled,
			"interval_frames": perf_capture_interval_frames,
			"max_rows": perf_capture_max_rows,
			"include_trace_dump": perf_capture_include_trace_dump,
			"row_count": _render_perf_rows.size(),
			"row_schema_version": BenchmarkMetricsUtil.RENDER_PERF_ROW_SCHEMA_VERSION,
			"fields": BenchmarkMetricsUtil.render_perf_row_fields(),
		},
		"render_perf_rows": _render_perf_rows,
		"visual_summary": visual_summary,
		"recommendations": recommendations,
	}

func _write_report(report: Dictionary) -> void:
	var file := FileAccess.open(output_path, FileAccess.WRITE)
	if file == null:
		push_warning("[BENCH-LANE] Failed to write report: %s" % output_path)
		return
	file.store_string(JSON.stringify(report, "  "))
	print("[BENCH-LANE] report written to %s" % output_path)

func _print_headless_summary(report: Dictionary) -> void:
	var overall: Dictionary = report.get("overall", {})
	var steady: Dictionary = report.get("steady_overall", {})
	print("[BENCH-LANE] Summary | lane=%s mode=%s score=%.1f avg_fps=%.1f p1_fps=%.1f steady_p1_fps=%.1f p99_ms=%.2f gpu_ms=%.3f gpu_src=%s warmup_frames=%d steady_frames=%d visible_max=%d" % [
		lane_id,
		instancing_mode,
		float(report.get("score", 0.0)),
		float(overall.get("avg_fps", 0.0)),
		float(overall.get("p1_fps", 0.0)),
		float(steady.get("p1_fps", 0.0)),
		float(overall.get("p99_frame_ms", 0.0)),
		float(overall.get("gpu_time_frame_ms", 0.0)),
		str(overall.get("gpu_time_frame_source", "unavailable")),
		int(report.get("warmup_frame_count", 0)),
		int(report.get("steady_frame_count", 0)),
		int(report.get("node_visible_splats_max", 0)),
	])

func _snapshot_project_settings() -> void:
	for key in PROJECT_SETTING_KEYS:
		var existed := ProjectSettings.has_setting(key)
		var value = null
		if existed:
			value = ProjectSettings.get_setting(key)
		_settings_snapshot[key] = {
			"existed": existed,
			"value": value,
		}

func _setting_snapshot_value_or_default(key: String, fallback):
	if _settings_snapshot.has(key):
		var snapshot: Dictionary = _settings_snapshot[key]
		if bool(snapshot.get("existed", false)):
			return snapshot.get("value")
	return fallback

func _apply_lane_project_settings(config: Dictionary) -> void:
	_set_project_setting("rendering/gaussian_splatting/streaming/route_policy", int(config.get("route_policy", 1)))
	_set_project_setting("rendering/gaussian_splatting/instance_pipeline/enabled", bool(config.get("instance_pipeline_enabled", true)))
	# NOTE: `instancing_mode` ("auto" / "serial" / "single_pass") no longer configures any
	# renderer behavior. It used to toggle two project settings
	# (instance_pipeline/true_single_pass_enabled, instance_pipeline/benchmark_allow_serial_multi_asset)
	# that were removed by #326 (b153169114a) and had no C++ reader left; those writes were
	# deleted here as dead code (issue #561). `instancing_mode` is still threaded through as a
	# report/label field (see `instancing_mode` in the returned report dict) for lane bookkeeping,
	# but the instance_pipeline_ab_serial / instance_pipeline_ab_single_pass lanes are no longer
	# behaviorally distinguished by this script.
	_set_project_setting("rendering/gaussian_splatting/quality/tier_preset", "custom")
	_set_project_setting("rendering/gaussian_splatting/quality/tier_apply_pipeline_toggles", false)
	_set_project_setting("rendering/gaussian_splatting/quality/tier_apply_streaming_budgets", false)
	_set_project_setting("rendering/gaussian_splatting/gpu_sorting/debug_validate_prefix", false)
	_set_project_setting("rendering/gaussian_splatting/gpu_sorting/enable_prefix_readback", false)
	_set_project_setting("rendering/gaussian_splatting/gpu_sorting/profiling_preserve_gpu_timestamps", true)
	_set_project_setting("rendering/gaussian_splatting/gpu_sorting/gpu_preset", "custom")
	var overlap_budget_default := int(_setting_snapshot_value_or_default("rendering/gaussian_splatting/gpu_sorting/max_overlap_records", 100000000))
	_set_project_setting("rendering/gaussian_splatting/gpu_sorting/max_overlap_records", int(config.get("max_overlap_records", overlap_budget_default)))
	_set_project_setting("rendering/gaussian_splatting/gpu_sorting/key_bits", int(config.get("sort_key_bits", _setting_snapshot_value_or_default("rendering/gaussian_splatting/gpu_sorting/key_bits", 32))))
	_set_project_setting("rendering/gaussian_splatting/gpu_sorting/tile_bits", int(config.get("sort_tile_bits", _setting_snapshot_value_or_default("rendering/gaussian_splatting/gpu_sorting/tile_bits", 16))))
	_set_project_setting("rendering/gaussian_splatting/gpu_sorting/depth_bits", int(config.get("sort_depth_bits", _setting_snapshot_value_or_default("rendering/gaussian_splatting/gpu_sorting/depth_bits", 16))))
	_set_project_setting("rendering/gaussian_splatting/gpu_sorting/enable_tie_breaker", bool(config.get("sort_enable_tie_breaker", _setting_snapshot_value_or_default("rendering/gaussian_splatting/gpu_sorting/enable_tie_breaker", false))))
	var splat_skip_default := bool(_setting_snapshot_value_or_default("rendering/gaussian_splatting/lod/splat_skip_enabled", true))
	var sh_reduction_default := bool(_setting_snapshot_value_or_default("rendering/gaussian_splatting/lod/sh_reduction_enabled", true))
	var opacity_fade_default := bool(_setting_snapshot_value_or_default("rendering/gaussian_splatting/lod/opacity_fade_enabled", true))
	_set_project_setting("rendering/gaussian_splatting/lod/splat_skip_enabled", bool(config.get("splat_skip_enabled", splat_skip_default)))
	_set_project_setting("rendering/gaussian_splatting/lod/sh_reduction_enabled", bool(config.get("sh_reduction_enabled", sh_reduction_default)))
	_set_project_setting("rendering/gaussian_splatting/lod/opacity_fade_enabled", bool(config.get("opacity_fade_enabled", opacity_fade_default)))
	_set_project_setting("rendering/gaussian_splatting/streaming/vram_budget_mb", 1024)
	_set_project_setting("rendering/gaussian_splatting/streaming/max_chunk_loads_per_frame", 16)
	_set_project_setting("rendering/gaussian_splatting/streaming/pack_worker_threads", 4)
	_set_project_setting("rendering/gaussian_splatting/lod/max_distance", float(config.get("lod_max_distance", 500.0)))
	_set_project_setting("rendering/gaussian_splatting/lod/bias", float(config.get("lod_bias", 1.1)))
	_set_project_setting("rendering/gaussian_splatting/lod/hysteresis_zone", 0.6)
	var direct_light_default := float(_setting_snapshot_value_or_default("rendering/gaussian_splatting/lighting/direct_light_scale", 1.0))
	var indirect_sh_default := float(_setting_snapshot_value_or_default("rendering/gaussian_splatting/lighting/indirect_sh_scale", 0.0))
	var shadow_strength_default := float(_setting_snapshot_value_or_default("rendering/gaussian_splatting/lighting/shadow_strength", 0.0))
	_set_project_setting("rendering/gaussian_splatting/lighting/direct_light_scale", float(config.get("direct_light_scale", direct_light_default)))
	_set_project_setting("rendering/gaussian_splatting/lighting/indirect_sh_scale", float(config.get("indirect_sh_scale", indirect_sh_default)))
	_set_project_setting("rendering/gaussian_splatting/lighting/shadow_strength", float(config.get("shadow_strength", shadow_strength_default)))
	_set_project_setting("rendering/gaussian_splatting/animation/wind_enabled", bool(config.get("wind_enabled", false)))
	_set_project_setting("rendering/gaussian_splatting/animation/wind_strength", float(config.get("wind_strength", 0.0)))
	_set_project_setting("rendering/gaussian_splatting/animation/wind_frequency", 0.85)
	_set_project_setting("rendering/gaussian_splatting/animation/wind_direction_x", 1.0)
	_set_project_setting("rendering/gaussian_splatting/animation/wind_direction_y", 0.0)
	_set_project_setting("rendering/gaussian_splatting/animation/wind_direction_z", 0.2)
	_set_project_setting("rendering/gaussian_splatting/effects/max_effectors", 1 if bool(config.get("effects_enabled", false)) else 0)
	_set_project_setting("rendering/gaussian_splatting/effects/sphere_effector_enabled", bool(config.get("effects_enabled", false)))
	_set_project_setting("rendering/gaussian_splatting/effects/sphere_effector_radius", 12.0)
	_set_project_setting("rendering/gaussian_splatting/effects/sphere_effector_strength", 1.0)
	_set_project_setting("rendering/gaussian_splatting/effects/sphere_effector_falloff", 1.0)
	_set_project_setting("rendering/gaussian_splatting/effects/sphere_effector_frequency", 0.75)
	_set_project_setting("rendering/gaussian_splatting/effects/sphere_effector_center_x", 0.0)
	_set_project_setting("rendering/gaussian_splatting/effects/sphere_effector_center_y", 2.0)
	_set_project_setting("rendering/gaussian_splatting/effects/sphere_effector_center_z", 0.0)
	if config.has("camera_near"):
		camera.near = float(config.get("camera_near"))
	if config.has("camera_far"):
		camera.far = float(config.get("camera_far"))
	if config.has("camera_fov"):
		camera.fov = float(config.get("camera_fov"))

func _reload_renderer_gpu_sorting_config() -> void:
	for node in _instance_nodes:
		if node == null or not node.has_method("get_renderer"):
			continue
		var renderer = node.get_renderer()
		if renderer == null:
			continue
		if renderer.has_method("reload_gpu_sorting_config_from_project_settings"):
			renderer.reload_gpu_sorting_config_from_project_settings()

func _restore_project_settings() -> void:
	if _settings_restored:
		return
	_settings_restored = true
	for key in _settings_snapshot.keys():
		var snapshot: Dictionary = _settings_snapshot[key]
		if bool(snapshot.get("existed", false)):
			ProjectSettings.set_setting(key, snapshot.get("value"))

func _collect_current_project_settings() -> Dictionary:
	var out := {}
	for key in PROJECT_SETTING_KEYS:
		if ProjectSettings.has_setting(key):
			out[key] = ProjectSettings.get_setting(key)
	return out

func _set_project_setting(key: String, value) -> void:
	ProjectSettings.set_setting(key, value)

func _capture_due_frames(force_all: bool) -> void:
	if capture_dir.is_empty():
		return
	var steady_window := maxf(benchmark_duration - benchmark_warmup, 0.001)
	var steady_progress := 1.0 if force_all else clampf((_elapsed_s - benchmark_warmup) / steady_window, 0.0, 1.0)
	for i in range(_capture_targets.size()):
		var target: Dictionary = _capture_targets[i]
		if bool(target.get("captured", false)):
			continue
		var fraction := float(target.get("fraction", 1.0))
		if not force_all and (_elapsed_s < benchmark_warmup or steady_progress < fraction):
			continue
		target["captured"] = true
		_capture_targets[i] = target
		_capture_records.append(_capture_frame(int(target.get("index", i)), fraction))

func _capture_frame(slot_index: int, fraction: float) -> Dictionary:
	var capture_id := "capture_%02d" % [slot_index + 1]
	var basename := "%s__%s__%s.png" % [lane_id, _resolved_capture_tag(), capture_id]
	var capture_path := capture_dir.path_join(basename)
	var image := BenchmarkVisualMetrics.capture_viewport(get_viewport())
	var record := {
		"capture_id": capture_id,
		"capture_index": slot_index + 1,
		"capture_fraction": fraction,
		"capture_elapsed_s": _elapsed_s,
		"capture_path": capture_path,
		"reference_path": "",
		"saved": false,
		"reference_matched": false,
		"ssim": null,
		"psnr": null,
		"threshold_pass": null,
	}
	if image == null:
		record["capture_error"] = "viewport image unavailable"
		return record

	record["image_width"] = image.get_width()
	record["image_height"] = image.get_height()
	var save_error := BenchmarkVisualMetrics.save_png(image, capture_path)
	if save_error != OK:
		record["capture_error"] = "save_png failed (%s)" % [error_string(save_error)]
		return record
	record["saved"] = true

	var reference_path := _resolve_reference_path(capture_id)
	if reference_path.is_empty():
		return record
	record["reference_path"] = reference_path
	var reference_image := BenchmarkVisualMetrics.load_image(reference_path)
	if reference_image == null:
		record["comparison_error"] = "reference image could not be loaded"
		return record

	record["reference_matched"] = true
	var ssim := BenchmarkVisualMetrics.calculate_ssim(reference_image, image)
	var psnr := BenchmarkVisualMetrics.calculate_psnr(reference_image, image)
	record["ssim"] = ssim
	record["psnr"] = psnr
	record["threshold_pass"] = ssim >= visual_ssim_threshold and psnr >= visual_psnr_threshold
	return record

func _resolved_capture_tag() -> String:
	var tag := capture_tag
	if tag.is_empty():
		tag = lane_tag
	if tag.is_empty():
		tag = "default"
	return tag.replace(" ", "_").to_lower()

func _resolve_reference_path(capture_id: String) -> String:
	if reference_dir.is_empty():
		return ""
	var tagged_path := reference_dir.path_join("%s__%s__%s.png" % [lane_id, _resolved_capture_tag(), capture_id])
	if FileAccess.file_exists(tagged_path):
		return tagged_path
	var lane_default_path := reference_dir.path_join("%s__%s.png" % [lane_id, capture_id])
	if FileAccess.file_exists(lane_default_path):
		return lane_default_path
	return ""

func _build_visual_summary() -> Dictionary:
	var summary := {
		"capture_count": _capture_records.size(),
		"saved_capture_count": 0,
		"reference_match_count": 0,
		"missing_reference_count": 0,
		"capture_error_count": 0,
		"threshold_pass_count": 0,
		"ssim_threshold": visual_ssim_threshold,
		"psnr_threshold": visual_psnr_threshold,
		"ssim_min": null,
		"ssim_avg": null,
		"psnr_min": null,
		"psnr_avg": null,
	}
	var ssim_total := 0.0
	var ssim_count := 0
	var psnr_total := 0.0
	var psnr_count := 0
	for capture_variant in _capture_records:
		var capture: Dictionary = capture_variant
		if bool(capture.get("saved", false)):
			summary["saved_capture_count"] = int(summary["saved_capture_count"]) + 1
		else:
			summary["capture_error_count"] = int(summary["capture_error_count"]) + 1
		if bool(capture.get("reference_matched", false)):
			summary["reference_match_count"] = int(summary["reference_match_count"]) + 1
		elif bool(capture.get("saved", false)) and not reference_dir.is_empty():
			summary["missing_reference_count"] = int(summary["missing_reference_count"]) + 1

		var ssim_value: Variant = capture.get("ssim", null)
		if ssim_value is float or ssim_value is int:
			var ssim := float(ssim_value)
			ssim_total += ssim
			ssim_count += 1
			if summary["ssim_min"] == null or ssim < float(summary["ssim_min"]):
				summary["ssim_min"] = ssim

		var psnr_value: Variant = capture.get("psnr", null)
		if psnr_value is float or psnr_value is int:
			var psnr := float(psnr_value)
			psnr_total += psnr
			psnr_count += 1
			if summary["psnr_min"] == null or psnr < float(summary["psnr_min"]):
				summary["psnr_min"] = psnr

		if bool(capture.get("threshold_pass", false)):
			summary["threshold_pass_count"] = int(summary["threshold_pass_count"]) + 1

	if ssim_count > 0:
		summary["ssim_avg"] = ssim_total / float(ssim_count)
	if psnr_count > 0:
		summary["psnr_avg"] = psnr_total / float(psnr_count)
	return summary
