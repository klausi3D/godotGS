/**************************************************************************/
/*  test_gaussian_splatting.h                                            */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/

#pragma once

// This file is included by the generated modules_tests.gen.h.
//
// IT IS NOT THE REGISTRATION MECHANISM FOR `.h` TESTS, and the `#include` list
// below is NOT a complete index of the module's test headers (PR #881 review
// filed a P1 on that reading, and it is worth stating once, here, where the
// misreading starts).
//
// `modules/SCsub` globs EVERY `modules/gaussian_splatting/tests/*.h` straight
// into `modules_tests.gen.h`:
//
//     module_tests = sorted(glob.glob(os.path.join(base_path, "tests", "*.h")))
//
// so a test header registers its TEST_CASEs by EXISTING in this directory,
// whether or not it is listed below. Ten case-carrying headers are not listed
// here today and all of them run: `test_ply_importer.h` is the whole of the
// strict `[PLY]` lane (27 cases), `test_gaussian_splat_container.h` the whole of
// `[Container]`, plus `[Animation]`, `[Config]`, `[Persistence]` and others.
// Check the generated `modules/modules_tests.gen.h`, not this list, to answer
// "is my header compiled?".
//
// What DOES require an entry here is a test `.cpp`: those are compiled into the
// module static library and are linker-dropped unless the `force_link` anchor
// block at the bottom of this file references them. `check_test_linkage.py`
// guards exactly that, and only that.
//
// A header that is present but produces no registered case is caught at run
// time, not here: a STRICT lane with no executed coverage FAILS
// (`run_module_tests.py::_handle_no_executed_coverage`), and a
// `STRICT_COVERAGE_CONTRACTS` corpus that contributes zero cases FAILS
// (`check_test_lane_coverage.py`). Both were mutation-proved in PR #881.

#include "tests/test_macros.h"

// Test suites included explicitly below. This list is redundant with the glob
// above (`#pragma once` makes the double include a no-op); it is not a registry,
// and omission from it is not a defect.
#include "test_gaussian_data.h"
#include "test_data_authority_hardening.h"
#include "test_gpu_streaming.h"
#include "test_gpu_sorting.h"
#include "test_render_device_manager_ownership.h"
#include "test_compute_infrastructure.h"
#include "test_gpu_sorting_pipeline_readback.h"
#include "test_overflow_auto_tuner_stale_stats.h"
#include "test_render_validation.h"
#include "test_diagnostics.h"
#include "visual_compare.h"
#include "test_output_compositor_composite_hazard.h"
#include "test_logger_rate_limit.h"
#include "test_vram_budget_regulator.h"
#include "test_resident_atlas_budget.h"
#include "test_device_vram_ledger.h"
#include "test_hlod_route_clock.h"
#include "test_hlod_route_policy.h"
#include "test_hlod_source_counters.h"
#include "test_renderer_registry.h"
#include "test_streaming_pool_growth_policy.h"
#include "test_async_stall_fallback_policy.h"
#include "test_gaussian_importance.h"
#include "test_gaussian_importance_prune.h"
#include "test_gaussian_splat_asset_prune.h"
#include "test_spz_importer.h"
#include "test_renderer_pipeline.h"
#include "test_quantized_packing.h"
#include "test_tile_lighting_abi.h"
#include "test_tile_buffer_resize.h"
#include "test_overlap_bootstrap_policy.h"
#include "test_tile_descriptor_cache.h"
#include "test_sort_fallback_policy.h"
#include "test_sort_benchmark_metrics.h"
#include "test_sorter_metrics_metadata.h"
#include "test_gaussian_splat_world_io.h"
#include "test_import_source_guard.h"
#include "test_embedded_splats.h"
#include "test_gs_atomic_file_writer.h"
#include "test_gs_payload_read_service.h"
#include "test_gs_atomic_file_transaction.h"
#include "test_gs_world_writer.h"
#include "test_gs_world_writer_v4.h"
#include "test_gs_world_writer_v4_gsq.h"
#include "test_b1_format.h"
#include "test_b2_bake.h"
#include "test_hlod_merge_energy.h"
#include "test_b3_wind.h"
#include "test_b3_wind_gpu.h"
#include "test_c_region_overrides.h"
#include "test_c_region_overrides_gpu.h"
#include "test_hlod_atlas_above_2gib_gpu.h"
#include "test_d_island_nodes.h"
#include "test_gsq_codec.h"
#include "test_gsq_codec_hardening.h"
#include "test_gsq_page_builder.h"
#include "test_view_transform.h"
#include "test_memory_leak_detection.h"
#include "test_renderer_lifetime_proof.h"
#include "test_synthetic_splat_generators.h"
#include "test_synthetic_uniform_generator.h"
#include "test_synthetic_clustered_generator.h"
#include "test_synthetic_surface_generator.h"
#include "test_synthetic_cloud_generator.h"
#include "test_synthetic_mandelbrot_generator.h"
#include "test_synthetic_bml_traffic_generator.h"
#include "test_gaussian_splat_node.h"
#include "test_debug_hud_lifecycle.h"
#include "test_performance_overlay.h"
#include "test_node_bootstrap.h"
#include "test_node_surface_cleanup.h"
#include "test_shadow_pass_isolation.h"
#include "test_shadow_instance_subset.h"
#include "test_scene_director_submission_scaffolding.h"
#include "test_scene_director_asset_id_collision.h"
#include "test_gaussian_splat_ray_query.h"
#include "test_gaussian_splat_ray_query_world.h"
#include "test_collision_baker.h"
#include "test_collision_world.h"
#include "test_scene_director_lod_walk_cache.h"
#include "test_scene_director_generation_bump.h"
#include "test_scene_director_renderer_contract_lock.h"
#include "test_sentinel_tier_defaults.h"
#include "test_manager_singleton_guard.h"
#include "test_gaussian_thumbnail_generator.h"
#include "generate_synthetic_ply_fixtures.h"

	extern "C" int test_gpu_streaming_cpp_force_link();
	static const volatile int test_gpu_streaming_cpp_force_link_anchor = test_gpu_streaming_cpp_force_link();
	extern "C" int test_gaussian_streaming_lifecycle_cpp_force_link();
	static const volatile int test_gaussian_streaming_lifecycle_cpp_force_link_anchor = test_gaussian_streaming_lifecycle_cpp_force_link();
	// #178: standalone test .cpp objects (compiled separately into the module
	// static lib) are silently linker-dropped by MSVC unless a symbol they export
	// is referenced. Each anchor below forces its object into the link so its
	// TEST_CASE registrations actually run. The check_test_linkage.py CI guard
	// fails if a test .cpp with TEST_CASEs lacks an anchor here (or an explicit
	// KNOWN_UNLINKED allow-list entry). test_gpu_sorting.cpp is NOT anchored and
	// is allow-listed instead - that exclusion is an OPEN QUESTION awaiting
	// maintainer disposition, not a demonstrated defect; see the entry in
	// check_test_linkage.py and #622.
	extern "C" int test_gaussian_splatting_cpp_force_link();
	static const volatile int test_gaussian_splatting_cpp_force_link_anchor = test_gaussian_splatting_cpp_force_link();
	extern "C" int test_hlod_runtime_gpu_identity_cpp_force_link();
	static const volatile int test_hlod_runtime_gpu_identity_cpp_force_link_anchor = test_hlod_runtime_gpu_identity_cpp_force_link();
	extern "C" int test_hlod_present_target_gpu_cpp_force_link();
	static const volatile int test_hlod_present_target_gpu_cpp_force_link_anchor = test_hlod_present_target_gpu_cpp_force_link();
	extern "C" int test_shared_route_contracts_cpp_force_link();
	static const volatile int test_shared_route_contracts_cpp_force_link_anchor = test_shared_route_contracts_cpp_force_link();
	extern "C" int test_hlod_streamed_promises_cpp_force_link();
	static const volatile int test_hlod_streamed_promises_cpp_force_link_anchor = test_hlod_streamed_promises_cpp_force_link();
	extern "C" int test_hlod_route_budget_gpu_cpp_force_link();
	static const volatile int test_hlod_route_budget_gpu_cpp_force_link_anchor = test_hlod_route_budget_gpu_cpp_force_link();
	extern "C" int test_hlod_runtime_publication_cpp_force_link();
	static const volatile int test_hlod_runtime_publication_cpp_force_link_anchor = test_hlod_runtime_publication_cpp_force_link();
	extern "C" int test_hlod_runtime_selection_cpp_force_link();
	static const volatile int test_hlod_runtime_selection_cpp_force_link_anchor = test_hlod_runtime_selection_cpp_force_link();
	extern "C" int test_hlod_lod_off_cut_cpp_force_link();
	static const volatile int test_hlod_lod_off_cut_cpp_force_link_anchor = test_hlod_lod_off_cut_cpp_force_link();
	extern "C" int test_hlod_view_distance_limit_cpp_force_link();
	static const volatile int test_hlod_view_distance_limit_cpp_force_link_anchor = test_hlod_view_distance_limit_cpp_force_link();
	extern "C" int test_splat_count_sample_cpp_force_link();
	static const volatile int test_splat_count_sample_cpp_force_link_anchor = test_splat_count_sample_cpp_force_link();
	extern "C" int test_hlod_paged_package_cpp_force_link();
	static const volatile int test_hlod_paged_package_cpp_force_link_anchor = test_hlod_paged_package_cpp_force_link();
	extern "C" int test_hlod_page_store_identity_cpp_force_link();
	static const volatile int test_hlod_page_store_identity_cpp_force_link_anchor = test_hlod_page_store_identity_cpp_force_link();
	extern "C" int test_hlod_page_store_streamer_cpp_force_link();
	static const volatile int test_hlod_page_store_streamer_cpp_force_link_anchor = test_hlod_page_store_streamer_cpp_force_link();
	extern "C" int test_d3_5_telemetry_cpp_force_link();
	static const volatile int test_d3_5_telemetry_cpp_force_link_anchor = test_d3_5_telemetry_cpp_force_link();
	extern "C" int test_hlod_page_store_gpu_cpp_force_link();
	static const volatile int test_hlod_page_store_gpu_cpp_force_link_anchor = test_hlod_page_store_gpu_cpp_force_link();
	extern "C" int test_hlod_subpixel_leaf_gpu_cpp_force_link();
	static const volatile int test_hlod_subpixel_leaf_gpu_cpp_force_link_anchor = test_hlod_subpixel_leaf_gpu_cpp_force_link();
	extern "C" int test_hlod_scale_caps_cpp_force_link();
	static const volatile int test_hlod_scale_caps_cpp_force_link_anchor = test_hlod_scale_caps_cpp_force_link();
	extern "C" int test_hlod_node_residency_cpp_force_link();
	static const volatile int test_hlod_node_residency_cpp_force_link_anchor = test_hlod_node_residency_cpp_force_link();
	extern "C" int test_hlod_editable_regions_cpp_force_link();
	static const volatile int test_hlod_editable_regions_cpp_force_link_anchor = test_hlod_editable_regions_cpp_force_link();
	extern "C" int test_hlod_edit_shadow_transfer_cpp_force_link();
	static const volatile int test_hlod_edit_shadow_transfer_cpp_force_link_anchor = test_hlod_edit_shadow_transfer_cpp_force_link();
	extern "C" int test_hlod_edit_shadow_transfer_gpu_cpp_force_link();
	static const volatile int test_hlod_edit_shadow_transfer_gpu_cpp_force_link_anchor = test_hlod_edit_shadow_transfer_gpu_cpp_force_link();
	extern "C" int test_gs_upload_sizing_cpp_force_link();
	static const volatile int test_gs_upload_sizing_cpp_force_link_anchor = test_gs_upload_sizing_cpp_force_link();
	extern "C" int test_hlod_upload_sizing_cpp_force_link();
	static const volatile int test_hlod_upload_sizing_cpp_force_link_anchor = test_hlod_upload_sizing_cpp_force_link();
	extern "C" int test_hlod_stream_priority_cpp_force_link();
	static const volatile int test_hlod_stream_priority_cpp_force_link_anchor = test_hlod_stream_priority_cpp_force_link();
	extern "C" int test_hlod_upload_sizing_gpu_cpp_force_link();
	static const volatile int test_hlod_upload_sizing_gpu_cpp_force_link_anchor = test_hlod_upload_sizing_gpu_cpp_force_link();
	extern "C" int test_hlod_view_set_cpp_force_link();
	static const volatile int test_hlod_view_set_cpp_force_link_anchor = test_hlod_view_set_cpp_force_link();
	extern "C" int test_hlod_world_frame_cpp_force_link();
	static const volatile int test_hlod_world_frame_cpp_force_link_anchor = test_hlod_world_frame_cpp_force_link();
	extern "C" int test_hlod_bundle_rows_cpp_force_link();
	static const volatile int test_hlod_bundle_rows_cpp_force_link_anchor = test_hlod_bundle_rows_cpp_force_link();
	extern "C" int test_hlod_world_instances_cpp_force_link();
	static const volatile int test_hlod_world_instances_cpp_force_link_anchor = test_hlod_world_instances_cpp_force_link();
	extern "C" int test_hlod_wind_cpp_force_link();
	static const volatile int test_hlod_wind_cpp_force_link_anchor = test_hlod_wind_cpp_force_link();
	extern "C" int test_hlod_shadow_casters_cpp_force_link();
	static const volatile int test_hlod_shadow_casters_cpp_force_link_anchor = test_hlod_shadow_casters_cpp_force_link();
	extern "C" int test_hlod_light_view_cut_cpp_force_link();
	static const volatile int test_hlod_light_view_cut_cpp_force_link_anchor = test_hlod_light_view_cut_cpp_force_link();
	extern "C" int test_hlod_shadow_face_cull_cpp_force_link();
	static const volatile int test_hlod_shadow_face_cull_cpp_force_link_anchor = test_hlod_shadow_face_cull_cpp_force_link();
	extern "C" int test_hlod_shadow_face_cull_gpu_cpp_force_link();
	static const volatile int test_hlod_shadow_face_cull_gpu_cpp_force_link_anchor = test_hlod_shadow_face_cull_gpu_cpp_force_link();
	extern "C" int test_hlod_shadow_caster_indirect_gpu_cpp_force_link();
	static const volatile int test_hlod_shadow_caster_indirect_gpu_cpp_force_link_anchor = test_hlod_shadow_caster_indirect_gpu_cpp_force_link();
	extern "C" int test_hlod_shadow_caster_quantized_gpu_cpp_force_link();
	static const volatile int test_hlod_shadow_caster_quantized_gpu_cpp_force_link_anchor = test_hlod_shadow_caster_quantized_gpu_cpp_force_link();
	extern "C" int test_hlod_shadow_caster_ledger_gpu_cpp_force_link();
	static const volatile int test_hlod_shadow_caster_ledger_gpu_cpp_force_link_anchor = test_hlod_shadow_caster_ledger_gpu_cpp_force_link();
	extern "C" int test_hlod_world_kinds_cpp_force_link();
	static const volatile int test_hlod_world_kinds_cpp_force_link_anchor = test_hlod_world_kinds_cpp_force_link();
	extern "C" int test_deformation_margin_cpp_force_link();
	static const volatile int test_deformation_margin_cpp_force_link_anchor = test_deformation_margin_cpp_force_link();
	extern "C" int test_transparent_order_cpp_force_link();
	static const volatile int test_transparent_order_cpp_force_link_anchor = test_transparent_order_cpp_force_link();
	extern "C" int test_node_region_properties_cpp_force_link();
	static const volatile int test_node_region_properties_cpp_force_link_anchor = test_node_region_properties_cpp_force_link();
	extern "C" int test_hlod_auto_route_cpp_force_link();
	static const volatile int test_hlod_auto_route_cpp_force_link_anchor = test_hlod_auto_route_cpp_force_link();
	extern "C" int test_integration_cpp_force_link();
	static const volatile int test_integration_cpp_force_link_anchor = test_integration_cpp_force_link();
	extern "C" int test_lod_system_cpp_force_link();
	static const volatile int test_lod_system_cpp_force_link_anchor = test_lod_system_cpp_force_link();
	extern "C" int test_painterly_material_cpp_force_link();
	static const volatile int test_painterly_material_cpp_force_link_anchor = test_painterly_material_cpp_force_link();
	extern "C" int test_phase1_integration_cpp_force_link();
	static const volatile int test_phase1_integration_cpp_force_link_anchor = test_phase1_integration_cpp_force_link();
	extern "C" int test_tile_async_readback_freshness_cpp_force_link();
	static const volatile int test_tile_async_readback_freshness_cpp_force_link_anchor = test_tile_async_readback_freshness_cpp_force_link();
	extern "C" int test_tile_prefix_scan_renderer_limit_cpp_force_link();
	static const volatile int test_tile_prefix_scan_renderer_limit_cpp_force_link_anchor = test_tile_prefix_scan_renderer_limit_cpp_force_link();
	extern "C" int test_tile_prefix_scan_utils_cpp_force_link();
	static const volatile int test_tile_prefix_scan_utils_cpp_force_link_anchor = test_tile_prefix_scan_utils_cpp_force_link();
	extern "C" int test_tile_renderer_cpp_force_link();
	static const volatile int test_tile_renderer_cpp_force_link_anchor = test_tile_renderer_cpp_force_link();
	extern "C" int tile_renderer_regression_test_cpp_force_link();
	static const volatile int tile_renderer_regression_test_cpp_force_link_anchor = tile_renderer_regression_test_cpp_force_link();

namespace TestGaussianSplatting {

// Main test runner that executes all tests when called with --test
void test();

} // namespace TestGaussianSplatting
