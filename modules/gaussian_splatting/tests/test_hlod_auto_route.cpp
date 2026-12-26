extern "C" int test_hlod_auto_route_cpp_force_link() { return 0; }
#include "test_macros.h"
#include "../core/gaussian_data.h"
#include "../core/gaussian_dc_display.h"
#include "../core/gaussian_splat_asset.h"
#include "../core/gaussian_splat_ray_query.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/gaussian_splat_world.h"
#include "../core/gaussian_splat_hlod_bake.h"
#include "../core/gaussian_splat_hlod_job.h"
#include "../core/gs_low_pass_compensation.h"
#include "../core/gs_project_settings.h"
#include "../io/gaussian_splat_world_io.h"
#include "../lod/hlod_auto_route.h"
#include "../lod/hlod_resident_auto_tree.h"
#include "../lod/hlod_runtime_edit_state.h"
#include "../lod/hlod_world_route_check.h"
#include "../lod/lod_config.h"
#include "../nodes/gaussian_splat_world_3d.h"
#include "../renderer/quantization_config.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/hlod_node_pack.h"
#include "../renderer/hlod_world_placement.h"
#include "core/config/project_settings.h"
#include "core/error/error_macros.h"
#include "core/io/config_file.h"
#include "core/io/dir_access.h"
#include "core/io/resource_saver.h"
#include "core/object/message_queue.h"
#include "core/object/ref_counted.h"
#include "core/os/os.h"
#include "scene/3d/node_3d.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "scene/resources/3d/world_3d.h"
#include "servers/rendering_server.h"

#include <cmath>
#include <cstring>
#include <functional>

// The automatic HLOD route (docs/architecture/adr-one-route-many-producers.md §4.7, decision 5): a world with an HLOD
// tree takes the HLOD route with no project setting changed; there is no opt-out; a world
// without a tree is unchanged. CPU only: the pure plan (lod/hlod_auto_route.h) and the real GaussianSplatWorld3D
// submission it drives, read back from the director (no RenderingDevice, so no renderer is created).
namespace TestHlodAutoRoute {
using gs_hlod_auto_route::WorldInputs;
using gs_hlod_auto_route::WorldPlan;
using gs_hlod_auto_route::plan_world;

#define GS_NEED(cond) \
	do { \
		if (!(cond)) { \
			FAIL("requirement failed: ", #cond); \
			return; \
		} \
	} while (0)

// Spelled out (not the header constant) so that the red half of the budget case compiles on a base without the setting.
static const char *MATERIALIZE_BUDGET_KEY = "rendering/gaussian_splatting/lod/hlod_paged_materialize_ram_budget_mb";

TEST_CASE("[GaussianSplatting][HLOD] automatic route: the plan over tree x payload x paged x transform") {
	// LOD off and painterly are no refusal of the route (one-route PR-7, PR-11b). There is no opt-out and no policy (PR-13).
	for (int kind = 0; kind < 4; ++kind) { // 0 no tree, 1 tree over a resident payload, 2 paged package, 3 tree over a file-backed payload
		for (bool rigid : { true, false }) {
			WorldInputs in;
			in.has_hlod_tree = kind == 1 || kind == 3;
			in.resident_payload = kind != 3;
			in.paged = kind == 2;
			in.rigid_transform = rigid;
			const WorldPlan plan = plan_world(in);
			const String what = vformat("kind=%d rigid=%d", kind, int(rigid));
			// No tree, splats in memory: no snapshot and no reason. A file-backed tree cannot be snapshotted and says so whatever
			// the transform (N1, #1549).
			const String reason = kind == 0 ? String() : kind == 3 ? String("hlod_file_backed_tree_needs_paged_bake")
					: rigid                                        ? String()
																   : String("hlod_world_transform_unsupported");
			CHECK_MESSAGE(plan.reason == reason, what, ": ", plan.reason);
			CHECK_MESSAGE(plan.capture_snapshot == (rigid && (kind == 1 || kind == 2)), what);
		}
	}
	CHECK(String("hlod_file_backed_tree_needs_paged_bake") == String(gs_hlod_auto_route::FILE_BACKED_TREE_REASON));
	// A file-backed world without a tree names itself, and so does the empty world of a failed import, whatever else is true of it.
	WorldInputs in;
	in.file_backed = true;
	CHECK(plan_world(in).reason == String("hlod_file_backed_world_needs_paged_package"));
	CHECK(plan_world(in).reason == String(gs_hlod_auto_route::FILE_BACKED_WORLD_REASON));
	CHECK_FALSE(plan_world(in).capture_snapshot);
	in.has_hlod_tree = true; // With a tree, the tree's reason: its remedy is another one.
	CHECK(plan_world(in).reason == String(gs_hlod_auto_route::FILE_BACKED_TREE_REASON));
	in.has_hlod_tree = false;
	in.import_failed = true;
	CHECK(plan_world(in).reason == String(gs_hlod_auto_route::IMPORT_FAILED_REASON));
	CHECK_FALSE(plan_world(in).capture_snapshot);
	in.import_failed = false;
	in.paged = true; // A V4 package has a file too, and its own route.
	CHECK(plan_world(in).reason.is_empty());
}

static Ref<GaussianSplatAsset> node_asset() {
	Ref<GaussianSplatAsset> asset;
	asset.instantiate();
	asset->set_splat_count(4);
	PackedFloat32Array positions, scales, rotations, dc, opacity;
	for (uint32_t i = 0; i < 4; ++i) {
		positions.push_back(0.01f * float(i));
		positions.push_back(0.0f);
		positions.push_back(0.0f);
		for (int a = 0; a < 3; ++a) { scales.push_back(0.05f); }
		rotations.push_back(1.0f);
		rotations.push_back(0.0f);
		rotations.push_back(0.0f);
		rotations.push_back(0.0f);
		for (int a = 0; a < 3; ++a) { dc.push_back(1.0f); }
		opacity.push_back(10.0f);
	}
	asset->set_positions(positions);
	asset->set_scales(scales);
	asset->set_rotations(rotations);
	asset->set_sh_dc_coefficients(dc);
	asset->set_opacity_logits(opacity);
	return asset;
}

// The visible colour of splat i of a wall with mixed encodings. Red rises with i.
static Color mixed_colour(uint32_t p_i, uint32_t p_count) {
	const float t = float(p_i) / float(p_count);
	return Color(0.1f + 0.8f * t, 0.9f - 0.7f * t, 0.3f, 1.0f);
}

static Ref<GaussianData> wall_data(uint32_t p_count, bool p_mixed_dc = false) {
	Ref<GaussianData> data;
	data.instantiate();
	LocalVector<Gaussian> splats;
	splats.resize(p_count);
	for (uint32_t i = 0; i < p_count; ++i) {
		splats[i].position = Vector3(0.125f + float(i) * 0.25f, 0.125f, -4.0f);
		splats[i].scale = Vector3(0.125f, 0.125f, 0.125f);
		splats[i].rotation = Quaternion();
		splats[i].opacity = 0.75f;
		if (p_mixed_dc) {
			// Alternating DC encodings in one node (N5: packed quantized all the same, renderer/hlod_node_pack.h).
			const GaussianDCEncoding encoding = (i % 2u) == 0u ? GAUSSIAN_DC_ENCODING_LEGACY_BIAS : GAUSSIAN_DC_ENCODING_LINEAR_RGB;
			splats[i].render_meta = gaussian_set_dc_encoding(splats[i].render_meta, encoding);
			splats[i].sh_dc = gaussian_display_to_dc(mixed_colour(i, p_count), encoding);
		}
	}
	LocalVector<Vector3> sh;
	data->set_gaussian_payload(splats, sh, 0u, 0u, false, false);
	return data;
}

// RESIDENT_NONE (one-route PR-6): a resident world without a tree, never saved - what set_gaussian_data() builds (case C2b).
enum class Tree { NONE, RESIDENT, PAGED, FILE_BACKED, RESIDENT_NONE };

// Every world is loaded from a file, as an imported world is. NONE and FILE_BACKED: the streamable v3 file a generic
// ResourceSaver::save() writes (without / with the baked tree), loaded as ResourceLoader does (file-backed payload).
// RESIDENT: the same file with its baked tree loaded through load_resident(), the world importer's own path. PAGED: a
// V4 package (save_hlod_paged). r_path is the file, removed by the caller.
static Ref<GaussianSplatWorld> load_world(Tree p_tree, String &r_path, bool p_mixed_dc = false, uint32_t p_splats = 4) {
	Ref<GaussianSplatWorld> source;
	source.instantiate();
	source->set_gaussian_data(wall_data(p_splats, p_mixed_dc));
	if (p_tree == Tree::RESIDENT_NONE) {
		return source;
	}
	const bool tree = p_tree != Tree::NONE;
	if (tree && source->bake_hlod() != OK) { return Ref<GaussianSplatWorld>(); }
	r_path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_auto_route_%d_%d.gsplatworld", int(p_tree), int64_t(OS::get_singleton()->get_ticks_usec())));
	const Error saved = p_tree == Tree::PAGED ? source->save_hlod_paged(r_path) : ResourceSaver::save(source, r_path);
	if (saved != OK) { return Ref<GaussianSplatWorld>(); }
	Error err = ERR_BUG;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<GaussianSplatWorld> loaded = p_tree == Tree::RESIDENT ? loader.load_resident(r_path, &err) : Ref<GaussianSplatWorld>(loader.load(r_path, "", &err));
	const bool paged = p_tree == Tree::PAGED;
	if (err != OK || loaded.is_null() || loaded->has_hlod_paged_source() != paged || (!paged && loaded->has_hlod_tree() != tree) ||
			loaded->has_resident_gaussian_data() != (p_tree == Tree::RESIDENT)) {
		return Ref<GaussianSplatWorld>();
	}
	return loaded;
}

struct RouteCase {
	Tree tree = Tree::NONE;
	uint32_t nodes = 0;
	bool lod_disabled = false; // quality/lod_enabled = false: a leaves cut on the HLOD route (one-route PR-7, OD-3)
	bool moved = false; // a rigid, non-identity world transform (translation + rotation + uniform scale; one-route PR-8)
	bool non_rigid = false; // a world transform with a non-uniform scale
	int apply_again = 0; // more submissions of the same world, as a moving node makes them
	bool mixed_dc = false; // the tree's node mixes DC encodings
	bool quantized = false; // per-chunk quantization on (g_quantization_config) while the world submits
	bool wind = false;
	GaussianSplatWorld3D::WindMode wind_mode = GaussianSplatWorld3D::WIND_MODE_AUTO;
	bool effectors = false;
	String demote_cause; // non-empty: then call the submission's demotion callback with it, as the renderer's request does
	String import_refusal; // non-empty: the file has an .import that names this refusal, as an automatic import leaves it
	bool import_logged = false; // the import said so in this session
	int64_t materialize_budget_mb = -1; // >= 0: lod/hlod_paged_materialize_ram_budget_mb for the case; -1: left as it is
};

// The largest difference between the colours that the leaves of p_snapshot show on the GPU when they are packed quantized, and
// those of the wall with mixed encodings. 1000: they could not be read, or their number is wrong.
static double mixed_colour_error(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot, uint32_t p_count) {
	LocalVector<Color> shown;
	for (int n = 0; p_snapshot.is_valid() && n < p_snapshot->nodes.size(); ++n) {
		if (p_snapshot->nodes[n].topology.child_count != 0u) { continue; }
		const uint32_t count = p_snapshot->nodes[n].topology.payload_count;
		Vector<Gaussian> gaussians;
		Vector<Vector3> sh;
		String reason;
		if (p_snapshot->is_paged() && p_snapshot->paged_source->read_node_payload(uint32_t(n), gaussians, sh, reason) != OK) { return 1000.0; }
		gs_hlod_pack::PayloadView view;
		view.gaussians = gaussians.ptr();
		view.sh = sh.ptr();
		LocalVector<PackedGaussianQuantized> records;
		records.resize(count);
		ChunkMetaGPU meta;
		ChunkQuantizationGPU quant;
		SHCompressionMetrics metrics;
		gs_hlod_pack::Params params;
		params.relative = params.quantized = true;
		params.position_bits = 16;
		params.scale_bits = 12;
		gs_hlod_pack::Output out;
		out.quantized = records.ptr();
		out.meta = &meta;
		out.quant = &quant;
		out.metrics = &metrics;
		if (!gs_hlod_pack::pack_node(*p_snapshot.ptr(), uint32_t(n), params, 0, out, p_snapshot->is_paged() ? &view : nullptr)) { return 1000.0; }
		const bool linear = (meta.flags & gs_pack_asset_gpu_flags(false, GAUSSIAN_DC_ENCODING_LINEAR_RGB)) != 0u;
		for (const PackedGaussianQuantized &record : records) {
			shown.push_back(gaussian_dc_to_display(Color(record.sh_dc[0], record.sh_dc[1], record.sh_dc[2]),
					linear ? GAUSSIAN_DC_ENCODING_LINEAR_RGB : GAUSSIAN_DC_ENCODING_LEGACY_BIAS));
		}
	}
	if (shown.size() != p_count) { return 1000.0; }
	shown.sort(); // By red first.
	double worst = 0.0;
	for (uint32_t i = 0; i < p_count; ++i) {
		const Color expected = mixed_colour(i, p_count);
		for (int c = 0; c < 3; ++c) { worst = MAX(worst, std::abs(double(shown[i][c]) - double(expected[c]))); }
	}
	return worst;
}

struct RouteResult {
	double mixed_colour_error = 1000.0; // of the snapshot of a world with mixed encodings, see the function
	bool ok = false;
	String failure;
	GaussianSplatSceneDirector::WorldSubmission submission;
	// The director's HLOD ownership predicate (an active submission by this owner, PR1b: whatever the nodes). The route
	// needs it and the snapshot; without a snapshot the publisher never runs, so it is only asserted where one exists.
	bool hlod_world_submission = false;
	bool has_snapshot = false; // read before the snapshot (and the paged file it reads) is released
	bool snapshot_paged = false;
	bool still_paged = false;
	String configuration_warnings; // what the scene tree shows
	int world_count = 0;
	bool had_demotion_callback = false; // the first submission carried the node's demotion callback
	bool before_had_snapshot = false; // the first submission (before demote_cause) carried a snapshot
	// One-route PR-6: the node submitted a private auto-tree candidate, and the source world after the submission.
	bool auto_tree_candidate = false;
	bool source_has_tree = false;
	bool source_data_unchanged = false;
	// N1 (#1549): refusals counted by file_backed_tree_refusals() and warnings naming the paged bake, over the case.
	uint64_t file_backed_refusals = 0;
	uint64_t file_backed_world_refusals = 0; // The same for a world without a tree (file_backed_world_refusals()).
	int file_backed_warnings = 0;
	int fallback_errors = 0; // errors that a paged world could not be loaded into memory, over the case
	int import_refusal_warnings = 0; // warnings that name the import's refusal, over the case
	int transform_errors = 0; // errors that name the node's transform, over the case
	int tree_less_warnings = 0; // warnings that a streamed world has no tree, over the case
};

// Counts the engine messages that name the paged-bake way for a file-backed tree.
struct ScopedFileBackedWarnings : public ErrorHandlerList {
	int count = 0;
	int tree_less = 0;
	int fallback_errors = 0; // that a paged world could not be loaded into memory
	int import_refusal = 0;
	int transform = 0; // that name the node's transform, with the transform's key
	static void capture(void *p_userdata, const char *, const char *, int, const char *p_error, const char *p_message, bool,
			ErrorHandlerType p_type) {
		const String text = String::utf8(p_error ? p_error : "") + String::utf8(p_message ? p_message : "");
		if (p_type == ERR_HANDLER_ERROR && text.contains("Paged-world fallback failed")) {
			++static_cast<ScopedFileBackedWarnings *>(p_userdata)->fallback_errors;
		}
		if (p_type != ERR_HANDLER_WARNING && p_type != ERR_HANDLER_ERROR) { return; } // An old file is an error: nothing draws it.
		if (p_type == ERR_HANDLER_ERROR && text.contains("(hlod_world_transform_unsupported): This node's transform")) {
			++static_cast<ScopedFileBackedWarnings *>(p_userdata)->transform;
		}
		if (text.contains("streamed from its file and has no HLOD tree")) {
			++static_cast<ScopedFileBackedWarnings *>(p_userdata)->tree_less;
		}
		if (text.contains("paged_v4_test_refusal")) { ++static_cast<ScopedFileBackedWarnings *>(p_userdata)->import_refusal; }
		if (text.contains("hlod_file_backed_tree_needs_paged_bake") && text.contains("save_hlod_paged()")) {
			++static_cast<ScopedFileBackedWarnings *>(p_userdata)->count;
		}
	}
	ScopedFileBackedWarnings() {
		errfunc = capture;
		userdata = this;
		add_error_handler(this);
	}
	~ScopedFileBackedWarnings() { remove_error_handler(this); }
};

static RouteResult run_case(const RouteCase &p_case) {
	RouteResult result;
	ScopedFileBackedWarnings file_backed_warnings;
	const uint64_t file_backed_before = gs_hlod_auto_route::file_backed_tree_refusals().load();
	const uint64_t file_backed_world_before = gs_hlod_auto_route::file_backed_world_refusals().load();
	SceneTree *tree = SceneTree::get_singleton();
	Window *root = tree ? tree->get_root() : nullptr;
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!root || !ps || root->get_world_3d().is_null()) { result.failure = "SceneTree root with a World3D required"; return result; }
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	const bool owns_director = director == nullptr;
	if (owns_director) { director = memnew(GaussianSplatSceneDirector); }
	const char *wind_key = gs::settings::WIND_ENABLED_PATH;
	const char *effectors_key = "rendering/gaussian_splatting/effects/sphere_effector_enabled";
	const Variant prev_wind = ps->get_setting(wind_key), prev_effectors = ps->get_setting(effectors_key);
	ps->set_setting(wind_key, p_case.wind);
	ps->set_setting(effectors_key, p_case.effectors);
	const bool had_budget = ps->has_setting(MATERIALIZE_BUDGET_KEY);
	const Variant prev_budget = had_budget ? ps->get_setting(MATERIALIZE_BUDGET_KEY) : Variant();
	if (p_case.materialize_budget_mb >= 0) { ps->set_setting(MATERIALIZE_BUDGET_KEY, p_case.materialize_budget_mb); }
	String path;
	const bool previous_quantized = g_quantization_config.per_chunk_quantization;
	g_quantization_config.per_chunk_quantization = p_case.quantized;
	Ref<GaussianSplatWorld> world = load_world(p_case.tree, path, p_case.mixed_dc);
	const Ref<GaussianData> source_data = world.is_valid() ? world->get_gaussian_data() : Ref<GaussianData>();
	const uint64_t source_revision = source_data.is_valid() ? source_data->get_content_revision() : 0u;
	if (world.is_valid() && !p_case.import_refusal.is_empty()) {
		Dictionary metadata;
		metadata["paged_v4_refusal"] = p_case.import_refusal;
		Ref<ConfigFile> config;
		config.instantiate();
		config->set_value("remap", "importer", "gaussian_splat_world");
		config->set_value("remap", "type", "GaussianSplatWorld");
		config->set_value("remap", "path", path);
		config->set_value("remap", "metadata", metadata);
		if (config->save(path + ".import") != OK) { world.unref(); } else { world->set_path_cache(path); }
		if (p_case.import_logged) { gs_hlod_world_route_check::first_log_of_import_refusal(path, p_case.import_refusal); }
	}
	LocalVector<Node3D *> nodes;
	GaussianSplatWorld3D *world_node = nullptr;
	if (world.is_null()) {
		result.failure = "world fixture save/load failed";
	} else {
		// Nodes first: the decision is made when the world submits, and nodes must not change it.
		Ref<GaussianSplatAsset> asset = node_asset();
		for (uint32_t i = 0; i < p_case.nodes; ++i) {
			Node3D *node = memnew(Node3D);
			root->add_child(node);
			nodes.push_back(node);
			Transform3D t;
			t.origin = Vector3(float(i), 0.0f, -6.0f);
			director->register_instance(node->get_instance_id(), asset, t, 1.0f, 0.0f, 0u);
		}
		world_node = memnew(GaussianSplatWorld3D);
		world_node->set_auto_apply_on_ready(false);
		world_node->set_wind_mode(p_case.wind_mode);
		world_node->set_lod_enabled(!p_case.lod_disabled);
		world_node->set_world(world);
		if (p_case.moved) {
			world_node->set_transform(Transform3D(Basis(Vector3(0.0f, 1.0f, 0.0f), 0.7f).scaled(Vector3(1.5f, 1.5f, 1.5f)), Vector3(1.0f, 0.0f, 0.0f)));
		}
		if (p_case.non_rigid) { world_node->set_scale(Vector3(1.0f, 2.0f, 1.0f)); }
		root->add_child(world_node);
		tree->process(0.0);
		world_node->apply_world();
		for (int i = 0; i < p_case.apply_again; ++i) { world_node->apply_world(); }
		bool submitted = director->get_world_submission(world_node->get_instance_id(), &result.submission);
		result.had_demotion_callback = submitted && result.submission.hlod_demotion_callback.is_valid();
		result.before_had_snapshot = submitted && result.submission.hlod_snapshot.is_valid();
		if (submitted && !p_case.demote_cause.is_empty()) {
			if (!result.had_demotion_callback) {
				result.failure = "the submission carries no demotion callback";
				submitted = false;
			} else {
				// The main-thread half of the renderer's request (the director queues exactly this call).
				result.submission.hlod_demotion_callback.call(p_case.demote_cause);
				result.submission = GaussianSplatSceneDirector::WorldSubmission();
				submitted = director->get_world_submission(world_node->get_instance_id(), &result.submission);
			}
		}
		if (!submitted) {
			if (result.failure.is_empty()) { result.failure = "the world submitted nothing"; }
		} else {
			result.ok = true;
			result.hlod_world_submission = director->test_has_hlod_world_submission_for_scenario(root->get_world_3d()->get_scenario(),
					uint64_t(world_node->get_instance_id()));
			result.still_paged = world->has_hlod_paged_source();
			result.configuration_warnings = String("\n").join(world_node->get_configuration_warnings());
			result.auto_tree_candidate = world_node->get_hlod_auto_tree_world_for_testing().is_valid();
			result.source_has_tree = world->has_hlod_tree();
			result.source_data_unchanged = world->get_gaussian_data() == source_data &&
					(source_data.is_null() || source_data->get_content_revision() == source_revision);
			result.world_count = world->get_gaussian_data().is_valid() ? world->get_gaussian_data()->get_count() : 0;
		}
	}
	for (Node3D *node : nodes) {
		director->unregister_instance(node->get_instance_id());
		root->remove_child(node);
		memdelete(node);
	}
	if (world_node) {
		root->remove_child(world_node);
		memdelete(world_node);
	}
	tree->process(0.0);
	if (owns_director) { memdelete(director); }
	g_quantization_config.per_chunk_quantization = previous_quantized;
	ps->set_setting(wind_key, prev_wind);
	ps->set_setting(effectors_key, prev_effectors);
	if (had_budget) { ps->set_setting(MATERIALIZE_BUDGET_KEY, prev_budget); } else { ps->clear(MATERIALIZE_BUDGET_KEY); }
	result.file_backed_refusals = gs_hlod_auto_route::file_backed_tree_refusals().load() - file_backed_before;
	result.file_backed_world_refusals = gs_hlod_auto_route::file_backed_world_refusals().load() - file_backed_world_before;
	result.file_backed_warnings = file_backed_warnings.count;
	result.tree_less_warnings = file_backed_warnings.tree_less;
	result.fallback_errors = file_backed_warnings.fallback_errors;
	result.has_snapshot = result.submission.hlod_snapshot.is_valid();
	result.snapshot_paged = result.has_snapshot && result.submission.hlod_snapshot->is_paged();
	if (p_case.mixed_dc) { result.mixed_colour_error = mixed_colour_error(result.submission.hlod_snapshot, 4); }
	result.submission.hlod_snapshot.unref();
	result.submission.payload_source.unref();
	result.submission.hlod_demotion_callback = Callable();
	world.unref();
	if (!path.is_empty()) { DirAccess::remove_absolute(path); }
	if (!p_case.import_refusal.is_empty()) { DirAccess::remove_absolute(path + ".import"); }
	result.import_refusal_warnings = file_backed_warnings.import_refusal;
	result.transform_errors = file_backed_warnings.transform;
	return result;
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] a world the import kept in the old format is named with the import's reason, and the log does not repeat what the import said") {
	for (Tree tree : { Tree::NONE, Tree::FILE_BACKED }) {
		for (bool logged : { false, true }) {
			RouteCase c;
			c.tree = tree;
			c.import_refusal = "paged_v4_test_refusal";
			c.import_logged = logged;
			const RouteResult r = run_case(c);
			const String what = vformat("tree=%d logged=%d", int(tree), int(logged));
			if (!r.ok) { FAIL(what, ": ", r.failure); return; }
			CHECK_MESSAGE(r.import_refusal_warnings == (logged ? 0 : 1), what, ": ", r.import_refusal_warnings, " warnings");
			CHECK_MESSAGE(r.tree_less_warnings == (tree == Tree::NONE && !logged ? 1 : 0), what);
			CHECK_MESSAGE(r.file_backed_warnings == 0, what); // The usual advice is what led here.
			CHECK_MESSAGE(r.configuration_warnings.contains("paged_v4_test_refusal"), what, ": ", r.configuration_warnings); // stays in the scene tree
			CHECK_MESSAGE(!r.submission.hlod_reason.is_empty(), what); // and in the stats
		}
	}
	// Two faults at once: the text about the transform carries the transform's key, not the file's.
	RouteCase c;
	c.non_rigid = true;
	const RouteResult r = run_case(c);
	if (!r.ok) { FAIL("non-rigid: ", r.failure); return; }
	CHECK(r.submission.hlod_reason == String("hlod_file_backed_world_needs_paged_package"));
	CHECK(r.transform_errors == 1);
	CHECK(r.tree_less_warnings == 1);
}

// Red by assertion on pre-P2: project wind/effectors refuse the resident route and materialize V4 pages.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] project wind and sphere effectors preserve the streamed HLOD world route and V4 pages") {
	for (Tree tree : { Tree::RESIDENT, Tree::PAGED }) {
		for (bool wind : { false, true }) {
			for (bool effectors : { false, true }) {
				RouteCase c;
				c.tree = tree;
				c.wind = wind;
				c.effectors = effectors;
				const RouteResult r = run_case(c);
				if (!r.ok) { FAIL("wind route: ", r.failure); return; }
				CHECK_MESSAGE(r.has_snapshot, "wind=", wind, " effectors=", effectors, " reason=", r.submission.hlod_reason);
				CHECK(r.hlod_world_submission);
				CHECK(r.submission.hlod_reason.is_empty());
				CHECK(r.still_paged == (tree == Tree::PAGED));
			}
		}
	}
}

TEST_CASE("[GaussianSplatting][HLOD] publisher allows wind, effectors and painterly (PR-11b: painterly is refused renderer-wide, never by the route)") {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!ps) { FAIL("ProjectSettings required"); return; }
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	const bool owns_director = !director;
	if (owns_director) { director = memnew(GaussianSplatSceneDirector); }
	const char *wind_key = gs::settings::WIND_ENABLED_PATH;
	const char *effectors_key = "rendering/gaussian_splatting/effects/sphere_effector_enabled";
	const Variant prev_wind = ps->get_setting(wind_key), prev_effectors = ps->get_setting(effectors_key);
	ps->set_setting(wind_key, true);
	ps->set_setting(effectors_key, true);
	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	renderer->set_lod_enabled(true);
	CHECK(renderer->hlod_streaming_unsupported_reason(nullptr) == nullptr);
	// PR-11b (OD-4a): painterly no longer keeps a world off the cut (it was unsupported_view_or_material here).
	renderer->get_painterly_config().enabled = true;
	const char *painterly = renderer->hlod_streaming_unsupported_reason(nullptr);
	CHECK_MESSAGE(painterly == nullptr, (String("painterly refused the HLOD cut: ") + String(painterly ? painterly : "")));
	CHECK(renderer->get_painterly_refusal_reason() == String("painterly_pending_per_splat_stylisation"));
	renderer->get_painterly_config().enabled = false;
	CHECK(renderer->get_painterly_refusal_reason().is_empty());
	// One-route PR-2: the canonical shadow pass and its instance filter are gone; nothing else refuses here.
	CHECK(renderer->hlod_streaming_unsupported_reason(nullptr) == nullptr);
	renderer.unref();
	ps->set_setting(wind_key, prev_wind);
	ps->set_setting(effectors_key, prev_effectors);
	if (owns_director) { memdelete(director); }
}

// New public API: compile-error red on pre-P2 (the row default assertion elsewhere does not require this API).
TEST_CASE("[GaussianSplatting][HLOD] World3D AUTO ON OFF wind and effectors remain independent") {
	GaussianSplatWorld3D *node = memnew(GaussianSplatWorld3D);
	CHECK(node->get_wind_mode() == GaussianSplatWorld3D::WIND_MODE_AUTO);
	CHECK_FALSE(node->is_effectors_enabled());
	CHECK(node->get_wind_intensity() == doctest::Approx(1.0f));
	node->set_wind_mode(GaussianSplatWorld3D::WIND_MODE_ON);
	CHECK(node->get_wind_mode() == GaussianSplatWorld3D::WIND_MODE_ON);
	CHECK_FALSE(node->is_effectors_enabled());
	node->set_effectors_enabled(true);
	CHECK(node->is_effectors_enabled());
	node->set_wind_mode(GaussianSplatWorld3D::WIND_MODE_OFF);
	CHECK(node->get_wind_mode() == GaussianSplatWorld3D::WIND_MODE_OFF);
	CHECK(node->is_effectors_enabled());
	node->set_wind_intensity(-0.25f);
	CHECK(node->get_wind_intensity() == 0.0f);
	node->set_wind_intensity(0.8f);
	CHECK(node->get_wind_intensity() == doctest::Approx(0.8f));
	memdelete(node);
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] automatic route: a loaded world with an HLOD tree takes the HLOD route with no flag set, with or without nodes") {
	const int32_t RESIDENT = GaussianSplatSceneDirector::SUBMISSION_RESIDENCY_HINT_RESIDENT;
	for (Tree tree : { Tree::NONE, Tree::RESIDENT, Tree::PAGED, Tree::FILE_BACKED }) {
		for (uint32_t nodes : { 0u, 2u }) {
			RouteCase c;
			c.tree = tree;
			c.nodes = nodes;
			const RouteResult r = run_case(c);
			const String what = vformat("tree=%d nodes=%d", int(tree), nodes);
			if (!r.ok) { FAIL(what, ": ", r.failure); return; }
			const GaussianSplatSceneDirector::WorldSubmission &s = r.submission;
			CHECK_MESSAGE(s.has_desired_residency_hint, what);
			if (tree == Tree::NONE || tree == Tree::FILE_BACKED) {
				// A world whose splats are only in its file takes no snapshot. Both kinds report why, counted per submission and
				// warned once with the way to a paged package (N1, #1549).
				CHECK_MESSAGE(!r.has_snapshot, what);
				CHECK_MESSAGE(s.desired_residency_hint == RESIDENT, what);
				if (tree == Tree::NONE) {
					CHECK_MESSAGE(s.hlod_reason == String("hlod_file_backed_world_needs_paged_package"), what);
					CHECK_MESSAGE(r.file_backed_world_refusals == 1u, what);
					CHECK_MESSAGE(r.file_backed_refusals == 0u, what);
					CHECK_MESSAGE(r.file_backed_warnings == 0, what);
					CHECK_MESSAGE(r.tree_less_warnings == 1, what, ": the log does not say once that the world has no tree"); // plan 2.8
				} else {
					CHECK_MESSAGE(r.tree_less_warnings == 0, what);
					CHECK_MESSAGE(r.file_backed_world_refusals == 0u, what);
					CHECK_MESSAGE(s.hlod_reason == String("hlod_file_backed_tree_needs_paged_bake"), what);
					CHECK_MESSAGE(r.file_backed_refusals == 1u, what);
					CHECK_MESSAGE(r.file_backed_warnings == 1, what, ": the refusal names the paged bake once");
				}
			} else {
				// The automatic route: a snapshot and the resident backend, the world's HLOD submission whatever the nodes.
				if (!r.has_snapshot) { FAIL(what, ": no HLOD snapshot, reason ", s.hlod_reason); continue; }
				CHECK_MESSAGE(r.snapshot_paged == (tree == Tree::PAGED), what);
				CHECK_MESSAGE(s.hlod_reason.is_empty(), what);
				CHECK_MESSAGE(s.desired_residency_hint == RESIDENT, what);
				CHECK_MESSAGE(r.hlod_world_submission, what);
				CHECK_MESSAGE(r.still_paged == (tree == Tree::PAGED), what);
				CHECK_MESSAGE(r.had_demotion_callback, what); // the renderer can demote it
			}
		}
	}
	// Verify the public enum reaches the submitted row mode on the resident,
	// resident HLOD and paged HLOD routes, with project wind active.
	for (Tree tree : { Tree::NONE, Tree::RESIDENT, Tree::PAGED }) {
		for (const auto mode : { GaussianSplatWorld3D::WIND_MODE_AUTO, GaussianSplatWorld3D::WIND_MODE_ON, GaussianSplatWorld3D::WIND_MODE_OFF }) {
			RouteCase c;
			c.tree = tree;
			c.wind = true;
			c.wind_mode = mode;
			const RouteResult r = run_case(c);
			if (!r.ok) { FAIL("wind-mode route fixture: ", r.failure); return; }
			switch (mode) {
				case GaussianSplatWorld3D::WIND_MODE_AUTO:
					CHECK(r.submission.wind_mode == GaussianSplatSceneDirector::INSTANCE_WIND_SEMANTIC_INHERIT);
					break;
				case GaussianSplatWorld3D::WIND_MODE_ON:
					CHECK(r.submission.wind_mode == GaussianSplatSceneDirector::INSTANCE_WIND_INHERIT);
					break;
				case GaussianSplatWorld3D::WIND_MODE_OFF:
					CHECK(r.submission.wind_mode == GaussianSplatSceneDirector::INSTANCE_WIND_FORCE_DISABLED);
					break;
			}
		}
	}
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] automatic route: LOD off and a rigid transform take the HLOD route, a non-rigid one is refused") {
	const int32_t RESIDENT = GaussianSplatSceneDirector::SUBMISSION_RESIDENCY_HINT_RESIDENT;
	{
		// One-route PR-7 (OD-3): LOD off takes the HLOD route (a leaves cut there), with the node
		// instances as rows of the same bundle. It no longer keeps the chunk route (hlod_auto_route_unavailable:lod_disabled).
		RouteCase c;
		c.tree = Tree::RESIDENT;
		c.nodes = 2;
		c.lod_disabled = true;
		const RouteResult r = run_case(c);
		if (!r.ok) { FAIL("lod off: ", r.failure); return; }
		CHECK(r.has_snapshot);
		CHECK(r.hlod_world_submission);
		CHECK(r.submission.hlod_reason.is_empty());
		CHECK(r.submission.desired_residency_hint == RESIDENT);
	}
	{
		// A paged package with LOD off keeps its paged HLOD route: nothing is loaded into memory (no hlod_paged_lod_disabled).
		RouteCase c;
		c.tree = Tree::PAGED;
		c.lod_disabled = true;
		const RouteResult r = run_case(c);
		if (!r.ok) { FAIL("paged lod off: ", r.failure); return; }
		CHECK(r.has_snapshot);
		CHECK(r.snapshot_paged);
		CHECK(r.still_paged);
		CHECK(r.world_count == 0);
		CHECK(r.submission.hlod_reason.is_empty());
		CHECK(r.submission.desired_residency_hint == RESIDENT);
	}
	{
		// One-route PR-8: a world moved rigidly (translation, rotation, uniform scale) takes the route, placed by its
		// transform, which the submission carries for row 0.
		RouteCase c;
		c.tree = Tree::RESIDENT;
		c.moved = true;
		const RouteResult r = run_case(c);
		if (!r.ok) { FAIL("moved: ", r.failure); return; }
		CHECK(r.has_snapshot);
		CHECK(r.submission.hlod_reason.is_empty());
		CHECK(r.submission.desired_residency_hint == RESIDENT);
		CHECK(r.submission.transform.origin.is_equal_approx(Vector3(1.0f, 0.0f, 0.0f)));
		CHECK(r.submission.transform.basis.get_scale().is_equal_approx(Vector3(1.5f, 1.5f, 1.5f)));
	}
	// A non-uniform scale cannot be placed: the world keeps its place without splats, and says why once. It is never drawn at its
	// authored positions, and a paged one is never loaded into memory for it, however much it might.
	for (Tree kind : { Tree::RESIDENT, Tree::PAGED }) {
		const uint64_t refusals_before = gs_hlod_world_placement::transform_refusals().load();
		RouteCase c;
		c.tree = kind;
		c.non_rigid = true;
		c.apply_again = 2;
		c.materialize_budget_mb = 2048;
		const RouteResult r = run_case(c);
		if (!r.ok) { FAIL("non-rigid: ", r.failure); return; }
		CAPTURE(int(kind));
		CHECK_FALSE(r.has_snapshot);
		CHECK(r.submission.gaussian_data.is_null());
		CHECK(r.submission.payload_source.is_null());
		CHECK(r.submission.static_chunks.is_empty());
		CHECK(r.still_paged == (kind == Tree::PAGED));
		CHECK(r.submission.hlod_reason == String("hlod_world_transform_unsupported"));
		CHECK(r.submission.desired_residency_hint == RESIDENT);
		CHECK(gs_hlod_world_placement::transform_refusals().load() == refusals_before + 3); // one for each of the three submissions
		CHECK(r.transform_errors == 1);
		CHECK(r.configuration_warnings.count("It is not drawn.") == 1);
		CHECK(r.configuration_warnings.contains("Bake Transform Into World"));
	}
}

} // namespace TestHlodAutoRoute

namespace TestHlodAutoRoute {

TEST_CASE("[GaussianSplatting][HLOD] automatic route: the demotion state machine - which refusals demote, once per snapshot") {
	using gs_hlod_auto_route::DemotionLatch;
	using gs_hlod_auto_route::RefusalInputs;
	using gs_hlod_auto_route::RefusalStage;
	using gs_hlod_auto_route::demotion_cause;
	auto cause = [](RefusalStage p_stage, const char *p_reason, bool p_main, bool p_no_copy, bool p_edit, bool p_view_only = false) -> String {
		RefusalInputs in;
		in.stage = p_stage;
		in.reason = p_reason;
		in.main_view = p_main;
		in.no_canonical_copy = p_no_copy;
		in.committed_edit = p_edit;
		in.view_only = p_view_only;
		const char *c = demotion_cause(in);
		return c ? String(c) : String();
	};
	const RefusalStage F = RefusalStage::FRAME, P = RefusalStage::PUBLISH;
	// Per frame, on a streamed or paged world (no canonical copy), in the main view: the view domains and late domains.
	// Wind and effectors refuse nothing (above); their former key deformation_or_instance_domain is emitted by no source,
	// so its mappings are gone (one-route PR-2; tests/ci/test_hlod_refusal_table.py keeps every mapping live).
	// PR-11b (OD-4a): the gate's key belongs to the view only (orthographic, multi-view/XR, no render target); painterly,
	// which shared it and demoted under painterly_enabled, is refused renderer-wide. MF-1: a view never demotes, whatever
	// else holds: it would move the world off the route for every view and load a paged world into memory.
	CHECK(cause(F, "unsupported_view_or_material", true, true, false).is_empty());
	CHECK(cause(F, "unsupported_view_or_material", true, true, false, true).is_empty());
	CHECK(cause(P, "unsupported_view_or_material", true, true, false, false).is_empty());
	CHECK(cause(F, "deformation_or_instance_domain", true, true, false).is_empty());
	CHECK(cause(F, "hlod_paged_deformation_or_instance_domain", true, true, false).is_empty());
	// One-route PR-7 (OD-3): no source emits the LOD-off keys any more, so nothing demotes for them.
	CHECK(cause(F, "lod_disabled_canonical_leaves", true, true, false).is_empty());
	CHECK(cause(F, "hlod_paged_lod_disabled", true, true, false).is_empty());
	CHECK(cause(F, "hlod_lod_off_leaves_not_admitted", true, true, false).is_empty()); // A refused leaves cut never demotes.
	// Never: a whole-tree world (its canonical copy draws the frame), a shadow or manual pass, an edited world, a transient
	// or budget refusal, no reason.
	CHECK(cause(F, "unsupported_view_or_material", true, false, false).is_empty());
	CHECK(cause(F, "unsupported_view_or_material", false, true, false).is_empty());
	CHECK(cause(F, "unsupported_view_or_material", true, true, true).is_empty());
	for (const char *transient : { "tile_device_unavailable", "resource_ledger_unavailable", "hlod_world_submission_lost",
				 "hlod_paged_world_submission_lost", "hlod_instance_rows_inconsistent", "active" }) {
		CHECK_MESSAGE(cause(F, transient, true, true, false).is_empty(), transient);
		CHECK_MESSAGE(cause(P, transient, true, true, false).is_empty(), transient);
	}
	CHECK(cause(F, nullptr, true, true, false).is_empty());
	// At publish, a paged world or one too large for its whole tree, in a setup that cannot stream.
	CHECK(cause(P, "lod_disabled_canonical_leaves", true, true, false).is_empty());
	CHECK(cause(P, "shadow_instance_filter", true, true, false).is_empty()); // deleted with the canonical shadow pass
	CHECK(cause(P, "deformation_or_instance_domain", true, true, false).is_empty());
	CHECK(cause(P, "unsupported_instance_transform_domain", true, true, false) == "unsupported_instance_transform_domain");
	CHECK(cause(P, "unsupported_view_or_material", true, false, false).is_empty()); // a whole tree that fits builds and draws
	CHECK(cause(P, "unsupported_view_or_material", true, true, true).is_empty());
	CHECK(cause(P, "unsupported_instance_transform_domain", true, false, false).is_empty());
	CHECK(cause(P, "unsupported_instance_transform_domain", true, true, true).is_empty());
	CHECK(cause(F, "unsupported_instance_transform_domain", true, true, false).is_empty());
	// The latch: the first demoting refusal asks, later frames do not; a new snapshot re-arms it.
	DemotionLatch latch;
	CHECK_FALSE(latch.request(nullptr));
	CHECK_FALSE(latch.requested);
	CHECK(latch.request("unsupported_view_or_material"));
	CHECK(latch.requested);
	CHECK(latch.cause == String("unsupported_view_or_material"));
	CHECK_FALSE(latch.request("unsupported_instance_transform_domain"));
	CHECK(latch.cause == String("unsupported_view_or_material"));
	latch.rearm();
	CHECK_FALSE(latch.requested);
	CHECK(latch.cause.is_empty());
	CHECK(latch.request("unsupported_instance_transform_domain"));
	// A demoted world plans no snapshot and no reason of its own (the node states hlod_auto_route_demoted:<cause>).
	WorldInputs in;
	in.has_hlod_tree = true;
	in.resident_payload = true;
	in.demoted = true;
	for (bool paged : { false, true }) {
		in.paged = paged;
		const WorldPlan plan = plan_world(in);
		CHECK_FALSE(plan.capture_snapshot);
		CHECK(plan.reason.is_empty());
	}
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] automatic route: a demoted world resubmits on the route it has without the automatic route and stays there") {
	const int32_t RESIDENT = GaussianSplatSceneDirector::SUBMISSION_RESIDENCY_HINT_RESIDENT;
	for (Tree tree : { Tree::RESIDENT, Tree::PAGED }) {
		// The node takes any cause the renderer asks for (today only unsupported_instance_transform_domain; a view
		// never asks, MF-1); this one is the gate's key, kept as a generic cause.
		RouteCase c;
		c.tree = tree;
		c.nodes = 2;
		c.demote_cause = "unsupported_view_or_material";
		const RouteResult r = run_case(c);
		const String what = vformat("tree=%d", int(tree));
		if (!r.ok) { FAIL(what, ": ", r.failure); return; }
		CHECK_MESSAGE(r.before_had_snapshot, what);
		CHECK_MESSAGE(!r.has_snapshot, what);
		CHECK_MESSAGE(r.submission.hlod_reason == String("hlod_auto_route_demoted:unsupported_view_or_material"), what);
		CHECK_MESSAGE(!r.submission.hlod_demotion_callback.is_valid(), what); // nothing left to demote
		// Drawn from memory; a paged world loaded its payload into memory.
		CHECK_MESSAGE(r.submission.desired_residency_hint == RESIDENT, what);
		CHECK_MESSAGE(!r.still_paged, what);
		CHECK_MESSAGE(r.world_count > 0, what);
	}
	{
		// Decision N5: a quantized tree that mixes DC encodings takes the route like any other; a paged package stays paged.
		// Before, it was demoted at submission and loaded into memory for the chunk route.
		RouteCase c;
		c.tree = Tree::PAGED;
		c.mixed_dc = true;
		c.quantized = true;
		const RouteResult r = run_case(c);
		if (!r.ok) { FAIL("paged mixed dc: ", r.failure); return; }
		CHECK(r.has_snapshot);
		CHECK_MESSAGE(r.mixed_colour_error < 1.0e-4, r.mixed_colour_error);
		CHECK(r.submission.hlod_reason.is_empty());
		CHECK(r.submission.desired_residency_hint == RESIDENT);
		CHECK(r.still_paged);
		CHECK(r.world_count == 0);
	}
	{
		// The same tree without quantization takes the route; a uniform tree with quantization takes it too.
		RouteCase c;
		c.tree = Tree::PAGED;
		c.mixed_dc = true;
		const RouteResult r = run_case(c);
		if (!r.ok) { FAIL("paged mixed dc unquantized: ", r.failure); return; }
		CHECK(r.has_snapshot);
		CHECK_MESSAGE(r.mixed_colour_error < 1.0e-4, r.mixed_colour_error);
		CHECK(r.had_demotion_callback);
		RouteCase q;
		q.tree = Tree::PAGED;
		q.quantized = true;
		const RouteResult rq = run_case(q);
		if (!rq.ok) { FAIL("paged uniform quantized: ", rq.failure); return; }
		CHECK(rq.has_snapshot);
	}
	{
		// A resident world with a mixed-DC tree under quantization: the same.
		RouteCase c;
		c.tree = Tree::RESIDENT;
		c.mixed_dc = true;
		c.quantized = true;
		const RouteResult r = run_case(c);
		if (!r.ok) { FAIL("resident mixed dc: ", r.failure); return; }
		CHECK(r.has_snapshot);
		CHECK_MESSAGE(r.mixed_colour_error < 1.0e-4, r.mixed_colour_error);
		CHECK(r.submission.hlod_reason.is_empty());
		CHECK(r.submission.desired_residency_hint == RESIDENT);
	}
}

// MF-1 (production review 2026-11-25, ADR beyond-VRAM I-8): the one way by which the node loads a V4 paged world into
// memory (a demotion) is held to lod/hlod_paged_materialize_ram_budget_mb. Over the budget the world stays paged and says so; it never loads. On a base
// without the budget every case below loads the payload (still_paged false): red by assertion.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] automatic route: a paged world never loads into memory beyond the RAM budget") {
	{
		RouteCase c;
		c.tree = Tree::PAGED;
		c.demote_cause = "unsupported_instance_transform_domain";
		// 1. Budget 0 (never load): the demotion is refused, the world keeps its HLOD route (the refused frames draw nothing, with
		// their own reason) instead of being demoted to a route that draws nothing for good.
		RouteCase over = c;
		over.materialize_budget_mb = 0;
		over.apply_again = 2;
		const RouteResult r = run_case(over);
		if (!r.ok) { FAIL("over the budget: ", r.failure); return; }
		CHECK_MESSAGE(r.still_paged, "a paged world loaded its payload into memory beyond the RAM budget");
		CHECK(r.world_count == 0);
		CHECK(r.has_snapshot);
		CHECK_MESSAGE(!r.submission.hlod_reason.begins_with(gs_hlod_auto_route::AUTO_ROUTE_DEMOTED_PREFIX), r.submission.hlod_reason);
		// 2. The legal route (discrimination): the same case at the default budget loads the small fixture.
		const RouteResult d = run_case(c);
		if (!d.ok) { FAIL("default budget: ", d.failure); return; }
		CHECK_MESSAGE(!d.still_paged, "the default budget refused a fixture of a few splats");
		CHECK(d.world_count > 0);
	}
	{
		// The budget concerns loading only: a resident world with a tree demotes as before at budget 0 (nothing to load).
		RouteCase c;
		c.tree = Tree::RESIDENT;
		c.demote_cause = "unsupported_instance_transform_domain";
		c.materialize_budget_mb = 0;
		const RouteResult r = run_case(c);
		if (!r.ok) { FAIL("resident demotion: ", r.failure); return; }
		CHECK_FALSE(r.has_snapshot);
		CHECK(r.submission.hlod_reason == String("hlod_auto_route_demoted:unsupported_instance_transform_domain"));
		CHECK(r.world_count > 0);
	}
}

} // namespace TestHlodAutoRoute

namespace TestHlodAutoRoute {

TEST_CASE("[GaussianSplatting][HLOD] automatic route: installing a replacement snapshot re-arms the demotion latch, before the held one is overwritten") {
	using gs_hlod_auto_route::DemotionLatch;
	using gs_hlod_auto_route::install_snapshot;
	Ref<RefCounted> first;
	first.instantiate();
	Ref<RefCounted> replacement;
	replacement.instantiate();
	Ref<RefCounted> held;
	DemotionLatch latch;
	CHECK(install_snapshot(held, first, latch));
	CHECK(held == first);
	CHECK(latch.request("unsupported_view_or_material"));
	// The same snapshot again (a same-input resubmission): still requested, never every frame.
	CHECK_FALSE(install_snapshot(held, first, latch));
	CHECK(latch.requested);
	// A replacement world on the same renderer (no demoted resubmission between): re-armed, a later refusal asks again.
	CHECK(install_snapshot(held, replacement, latch));
	CHECK(held == replacement);
	CHECK_FALSE(latch.requested);
	CHECK(latch.request("unsupported_view_or_material"));
	// The demoted world resubmits without a snapshot: the latch and its cause stay (the render stat reports it).
	CHECK(install_snapshot(held, Ref<RefCounted>(), latch));
	CHECK(held.is_null());
	CHECK(latch.requested);
	CHECK(latch.cause == String("unsupported_view_or_material"));
	// apply_world() again: a new snapshot re-arms it.
	CHECK(install_snapshot(held, first, latch));
	CHECK_FALSE(latch.requested);
	CHECK(latch.cause.is_empty());
}

// A demotion request belongs to the submission whose snapshot was refused. Codex P2 on #1309: a request queued from the
// render thread and delivered after set_world()/apply_world() demoted the newly applied submission instead (a supported
// replacement world moved off the HLOD route for good, a paged one loaded into memory). Two halves: the director queues
// only for the record's own snapshot, and the node drops a call bound to an older submission generation.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] automatic route: a demotion request for a replaced submission is dropped") {
	SceneTree *tree = SceneTree::get_singleton();
	Window *root = tree ? tree->get_root() : nullptr;
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!root || !ps || root->get_world_3d().is_null()) { FAIL("SceneTree root with a World3D required"); return; }
	GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
	const bool owns_director = director == nullptr;
	if (owns_director) { director = memnew(GaussianSplatSceneDirector); }
	const String CAUSE = "unsupported_view_or_material";
	const String DEMOTED = String("hlod_auto_route_demoted:") + CAUSE;
	const RID scenario = root->get_world_3d()->get_scenario();
	for (Tree kind : { Tree::RESIDENT, Tree::PAGED }) {
		const String what = vformat("tree=%d", int(kind));
		String path, replacement_path;
		Ref<GaussianSplatWorld> world = load_world(kind, path);
		Ref<GaussianSplatWorld> replacement = load_world(kind, replacement_path);
		GaussianSplatWorld3D *world_node = nullptr;
		if (world.is_null() || replacement.is_null()) {
			FAIL(what, ": world fixture save/load failed");
		} else {
			world_node = memnew(GaussianSplatWorld3D);
			world_node->set_auto_apply_on_ready(false);
			world_node->set_world(world);
			root->add_child(world_node);
			tree->process(0.0);
			world_node->apply_world();
			const uint64_t owner = uint64_t(world_node->get_instance_id());
			auto submitted = [&](GaussianSplatSceneDirector::WorldSubmission &r_s) {
				r_s = GaussianSplatSceneDirector::WorldSubmission();
				return director->get_world_submission(world_node->get_instance_id(), &r_s);
			};
			GaussianSplatSceneDirector::WorldSubmission first;
			if (!submitted(first) || first.hlod_snapshot.is_null() || !first.hlod_demotion_callback.is_valid()) {
				FAIL(what, ": the world did not take the HLOD route (reason ", first.hlod_reason, ")");
			} else {
				// 1. The exact race: the renderer's request is queued for the current snapshot, then apply_world() runs
				//    before the deferred call is delivered. The replacement submission keeps its snapshot.
				CHECK_MESSAGE(director->test_request_hlod_auto_route_demotion_for_scenario(scenario, owner, first.hlod_snapshot, CAUSE), what);
				world_node->apply_world();
				MessageQueue::get_singleton()->flush();
				GaussianSplatSceneDirector::WorldSubmission second;
				CHECK_MESSAGE(submitted(second), what);
				CHECK_MESSAGE(second.hlod_snapshot.is_valid(), String(what + ": a request queued before apply_world() demoted its replacement"));
				CHECK_MESSAGE(second.hlod_reason != DEMOTED, what);
				CHECK_MESSAGE(second.hlod_snapshot != first.hlod_snapshot, what);
				if (kind == Tree::PAGED) {
					CHECK_MESSAGE(world->has_hlod_paged_source(), String(what + ": a stale request loaded the paged world into memory"));
				}
				// 2. The renderer still holds the replaced snapshot (the new contract has not reached it): the director
				//    queues nothing for the new submission.
				CHECK_FALSE_MESSAGE(director->test_request_hlod_auto_route_demotion_for_scenario(scenario, owner, first.hlod_snapshot, CAUSE), what);
				CHECK_FALSE_MESSAGE(director->test_request_hlod_auto_route_demotion_for_scenario(scenario, owner, Ref<GaussianSplatHlodRuntimeData>(), CAUSE), what);
				// 3. The previous submission's callback, called directly, is dropped as well.
				first.hlod_demotion_callback.call(CAUSE);
				GaussianSplatSceneDirector::WorldSubmission after_stale;
				CHECK_MESSAGE((submitted(after_stale) && after_stale.hlod_snapshot.is_valid() && after_stale.hlod_reason != DEMOTED), what);
				// 4. A replacement world (set_world()) with a request of the old world in flight: the same.
				CHECK_MESSAGE(director->test_request_hlod_auto_route_demotion_for_scenario(scenario, owner, after_stale.hlod_snapshot, CAUSE), what);
				world_node->set_world(replacement);
				MessageQueue::get_singleton()->flush();
				GaussianSplatSceneDirector::WorldSubmission replaced;
				CHECK_MESSAGE((submitted(replaced) && replaced.hlod_snapshot.is_valid() && replaced.hlod_reason != DEMOTED), String(what + ": a request of the old world demoted the replacement"));
				if (kind == Tree::PAGED) {
					CHECK_MESSAGE(replacement->has_hlod_paged_source(), String(what + ": a stale request loaded the replacement paged world into memory"));
				}
				// 5. A request for the current submission still demotes it (discrimination: the drop is not a blanket no).
				CHECK_MESSAGE(director->test_request_hlod_auto_route_demotion_for_scenario(scenario, owner, replaced.hlod_snapshot, CAUSE), what);
				MessageQueue::get_singleton()->flush();
				GaussianSplatSceneDirector::WorldSubmission demoted;
				CHECK_MESSAGE((submitted(demoted) && demoted.hlod_snapshot.is_null() && demoted.hlod_reason == DEMOTED), String(what + ": a current request did not demote"));
				first = second = after_stale = replaced = demoted = GaussianSplatSceneDirector::WorldSubmission();
			}
		}
		if (world_node) {
			root->remove_child(world_node);
			memdelete(world_node);
		}
		tree->process(0.0);
		MessageQueue::get_singleton()->flush();
		world.unref();
		replacement.unref();
		if (!path.is_empty()) { DirAccess::remove_absolute(path); }
		if (!replacement_path.is_empty()) { DirAccess::remove_absolute(replacement_path); }
	}
	if (owns_director) { memdelete(director); }
}

} // namespace TestHlodAutoRoute

namespace TestHlodWorldPlacement {
namespace wp = gs_hlod_world_placement;

static Transform3D placed_transform() {
	return Transform3D(Basis(Vector3(0.3f, 1.0f, -0.2f).normalized(), 0.9f).scaled(Vector3(1.75f, 1.75f, 1.75f)), Vector3(12.5f, -3.0f, 40.25f));
}

// R s c + T - camera in double, from a float transform (the reference the placement must reproduce).
static void reference_offset(const Transform3D &p_t, const double p_c[3], const double p_camera[3], double r_out[3]) {
	for (int r = 0; r < 3; ++r) {
		r_out[r] = double(p_t.basis[r][0]) * p_c[0] + double(p_t.basis[r][1]) * p_c[1] + double(p_t.basis[r][2]) * p_c[2] +
				double(p_t.origin[r]) - p_camera[r];
	}
}

TEST_CASE("[GaussianSplatting][HLOD] world placement (one-route PR-8): which transforms the HLOD route places") {
	CHECK(wp::transform_supported(Transform3D()));
	CHECK(wp::transform_supported(Transform3D(Basis(), Vector3(3, -2, 9))));
	CHECK(wp::transform_supported(Transform3D(Basis(Vector3(0, 1, 0), 1.2f), Vector3(3, -2, 9))));
	CHECK(wp::transform_supported(placed_transform())); // Rotation, translation and a uniform scale.
	CHECK_FALSE(wp::transform_supported(Transform3D(Basis().scaled(Vector3(1, 2, 1)), Vector3())));
	Basis shear;
	shear.set_column(1, Vector3(0.3f, 1.0f, 0.0f));
	CHECK_FALSE(wp::transform_supported(Transform3D(shear, Vector3())));
	CHECK_FALSE(wp::transform_supported(Transform3D(Basis().scaled(Vector3(-1, 1, 1)), Vector3()))); // A reflection.
	CHECK_FALSE(wp::transform_supported(Transform3D(Basis().scaled(Vector3(-2, -2, -2)), Vector3()))); // Negative uniform.
	CHECK_FALSE(wp::transform_supported(Transform3D(Basis().scaled(Vector3(0, 0, 0)), Vector3())));
	CHECK_FALSE(wp::transform_supported(Transform3D(Basis(), Vector3(NAN, 0, 0))));
}

TEST_CASE("[GaussianSplatting][HLOD] world placement (one-route PR-8): the world's row, its placement and the per-draw offset") {
	// The identity transform is exactly the identity row the route drew before PR-8 (GC1 and every unmoved world unchanged).
	InstanceDataGPU identity = {};
	identity.ids[1] = GS_INSTANCE_FLAG_ANTIALIASED;
	wp::fill_row(Transform3D(), identity);
	const float unit_quat[4] = { 0, 0, 0, 1 };
	const float unit_ts[4] = { 0, 0, 0, 1 };
	CHECK(std::memcmp(identity.rotation, unit_quat, sizeof(unit_quat)) == 0);
	CHECK(std::memcmp(identity.inv_rotation, unit_quat, sizeof(unit_quat)) == 0);
	CHECK(std::memcmp(identity.translation_scale, unit_ts, sizeof(unit_ts)) == 0);
	CHECK(identity.ids[1] == (GS_INSTANCE_FLAG_ANTIALIASED | wp::IDENTITY_FLAGS)); // Other flag bits are kept.
	CHECK(wp::row_is_identity(identity));
	gs_world_frame::PrecisePlacement identity_placement;
	CHECK(wp::row_placement(identity, gs_world_frame::PreciseCoord(), identity_placement));
	CHECK(identity_placement.basis == Basis());
	CHECK(identity_placement.translation == gs_world_frame::PreciseCoord());

	// A pure rotation keeps a unit scale exactly (the column lengths round to 1 +- ulp).
	InstanceDataGPU rotated = {};
	wp::fill_row(Transform3D(Basis(Vector3(1, 0, 0), 0.4f), Vector3()), rotated);
	CHECK(rotated.translation_scale[3] == 1.0f);
	CHECK((rotated.ids[1] & GS_INSTANCE_FLAG_SCALE_IDENTITY) != 0u);
	CHECK((rotated.ids[1] & GS_INSTANCE_FLAG_ROTATION_IDENTITY) == 0u);
	CHECK((rotated.ids[1] & GS_INSTANCE_FLAG_TRANSLATION_ZERO) != 0u);

	const Transform3D t = placed_transform();
	InstanceDataGPU row = {};
	row.ids[1] = wp::IDENTITY_FLAGS; // A stale identity flag must not survive a placement.
	wp::fill_row(t, row);
	CHECK((row.ids[1] & wp::IDENTITY_FLAGS) == 0u);
	CHECK(wp::row_supported(row));
	Transform3D back;
	if (!wp::row_transform(row, back)) {
		FAIL("row_transform refused a placed row");
		return;
	}
	for (int c = 0; c < 3; ++c) {
		CHECK(back.basis.get_column(c).distance_to(t.basis.get_column(c)) < 1e-5f);
	}
	CHECK(back.origin == t.origin);
	// Rotation then uniform scale, exactly as gs_hlod_camera_relative_position applies them.
	const Vector3 p(0.25f, -1.5f, 2.0f);
	const Quaternion q(row.rotation[0], row.rotation[1], row.rotation[2], row.rotation[3]);
	CHECK(back.basis.xform(p).distance_to(q.xform(p * row.translation_scale[3])) < 1e-5f);

	// The ViewSet's per-draw offset for the placed row equals R s c + T - camera (double reference), to float rounding.
	gs_world_frame::PrecisePlacement placement;
	if (!wp::row_placement(row, gs_world_frame::PreciseCoord(), placement)) {
		FAIL("row_placement refused a placed row");
		return;
	}
	const double c[3] = { 3.5, -0.75, 10.0 };
	const double camera[3] = { 20.0, 4.0, 30.0 };
	gs_world_frame::PreciseCoord center, cam;
	CHECK(gs_world_frame::PreciseCoord::from_doubles(c, center));
	CHECK(gs_world_frame::PreciseCoord::from_doubles(camera, cam));
	Vector3 offset;
	CHECK(gs_world_frame::camera_relative_offset(placement, center, cam, offset));
	double expected[3];
	reference_offset(back, c, camera, expected);
	for (int a = 0; a < 3; ++a) { CHECK(std::abs(double(offset[a]) - expected[a]) < 1e-4); }

	// A non-finite or degenerate row is not supported (the publisher's unsupported_instance_transform_domain).
	InstanceDataGPU broken = row;
	broken.translation_scale[3] = 0.0f;
	CHECK_FALSE(wp::row_supported(broken));
	broken = row;
	broken.rotation[0] = NAN;
	CHECK_FALSE(wp::row_supported(broken));
	broken = row;
	broken.rotation[3] *= 3.0f; // Not a unit quaternion.
	CHECK_FALSE(wp::row_supported(broken));
}

TEST_CASE("[GaussianSplatting][HLOD] world placement (one-route PR-8): a moved world's retained offsets are re-formed for the current row") {
	InstanceDataGPU from = {}, to = {};
	wp::fill_row(placed_transform(), from);
	const Transform3D moved(Basis(Vector3(0, 0, 1), -0.5f).scaled(Vector3(0.8f, 0.8f, 0.8f)), Vector3(-6.0f, 2.0f, 15.0f));
	wp::fill_row(moved, to);
	Transform3D tf, tt;
	if (!wp::row_transform(from, tf) || !wp::row_transform(to, tt)) {
		FAIL("row_transform refused a placed row");
		return;
	}
	const double c[3] = { -4.0, 1.25, 7.5 };
	const Vector3 camera(10.0f, 3.0f, -2.0f);
	const double cam[3] = { camera.x, camera.y, camera.z };
	double formed[3], wanted[3];
	reference_offset(tf, c, cam, formed);
	reference_offset(tt, c, cam, wanted);
	float offset[3] = { float(formed[0]), float(formed[1]), float(formed[2]) };
	const float unchanged[3] = { offset[0], offset[1], offset[2] };
	// Same placement: the offset is left byte for byte (the unmoved and identity worlds draw what they drew).
	CHECK(wp::reform_offset(from, from, camera, offset));
	CHECK(std::memcmp(offset, unchanged, sizeof(offset)) == 0);
	CHECK(wp::reform_offset(from, to, camera, offset));
	for (int a = 0; a < 3; ++a) { CHECK(std::abs(double(offset[a]) - wanted[a]) < 1e-4); }
	// Discriminating: the retained offset is far from the moved one, so a missing re-form would show.
	CHECK(std::abs(double(unchanged[0]) - wanted[0]) + std::abs(double(unchanged[1]) - wanted[1]) + std::abs(double(unchanged[2]) - wanted[2]) > 1.0);
	InstanceDataGPU broken = to;
	broken.translation_scale[3] = -1.0f;
	CHECK_FALSE(wp::reform_offset(from, broken, camera, offset));
}

} // namespace TestHlodWorldPlacement

// One-route PR-6 (owner decision OD-1, ADR one-route section 12.7.2 case C2b): a resident world without an HLOD tree gets
// an automatic in-core rule-1 tree at submission (lod/hlod_resident_auto_tree.h) and takes the HLOD route; over the
// budget, or when the bake fails, it is refused loudly with an hlod_auto_tree_* key and counted. CPU only (no
// RenderingDevice). Red proof: GODOTGS_TEST_RESIDENT_AUTO_TREE_OFF=1 restores the base submission (no candidate), and
// the success and refusal expectations below fail; the determinism case does not depend on the switch.
namespace TestHlodResidentAutoTree {
namespace art = gs_hlod_resident_auto_tree;
using TestHlodAutoRoute::RouteCase;
using TestHlodAutoRoute::RouteResult;
using TestHlodAutoRoute::Tree;
using TestHlodAutoRoute::run_case;
using TestHlodAutoRoute::wall_data;

// Deterministic splats spread over a 64 m box: more than kMaxNodeSplats, so the tree has interior payloads.
static Ref<GaussianData> spread_data(uint32_t p_count, uint32_t p_seed) {
	Ref<GaussianData> data;
	data.instantiate();
	LocalVector<Gaussian> splats;
	splats.resize(p_count);
	uint32_t state = p_seed;
	auto next = [&state]() {
		state = state * 1664525u + 1013904223u;
		return float(state >> 8) / float(1u << 24);
	};
	for (uint32_t i = 0; i < p_count; ++i) {
		// Centres on a 1/1024 m lattice: the resident snapshot admits only centres that its node-relative float form
		// reconstructs exactly (hlod_center_reconstruction_not_exact); that contract is the route's, not this bake's.
		auto snap = [](float p_value) { return std::round(p_value * 1024.0f) / 1024.0f; };
		splats[i].position = Vector3(snap(next() * 64.0f - 32.0f), snap(next() * 8.0f), snap(next() * 64.0f - 32.0f));
		const float s = 0.02f + next() * 0.1f;
		splats[i].scale = Vector3(s, s * 0.5f, s);
		splats[i].rotation = Quaternion();
		splats[i].opacity = 0.25f + next() * 0.7f;
		splats[i].sh_dc = Color(next(), next(), next(), 1.0f);
	}
	LocalVector<Vector3> sh;
	data->set_gaussian_payload(splats, sh, 0u, 0u, false, false);
	return data;
}

static bool same_node(const GaussianSplatHlodNode &a, const GaussianSplatHlodNode &b) {
	return a.cell.ix == b.cell.ix && a.cell.iy == b.cell.iy && a.cell.iz == b.cell.iz && a.cell.e == b.cell.e &&
			a.aabb_min == b.aabb_min && a.aabb_max == b.aabb_max && a.radius == b.radius && a.geometric_error == b.geometric_error &&
			a.parent == b.parent && a.first_child == b.first_child && a.child_count == b.child_count &&
			a.payload_first == b.payload_first && a.payload_count == b.payload_count && a.flags == b.flags;
}

// Byte-equal trees and payloads (leaves in leaf order, interiors).
static String compare_worlds(const Ref<GaussianSplatWorld> &a, const Ref<GaussianSplatWorld> &b) {
	if (a.is_null() || b.is_null() || !a->has_hlod_tree() || !b->has_hlod_tree()) { return "a world has no tree"; }
	const GaussianSplatHlodTree &ta = a->get_hlod_tree();
	const GaussianSplatHlodTree &tb = b->get_hlod_tree();
	if (ta.nodes.size() != tb.nodes.size()) { return vformat("node count %d vs %d", ta.nodes.size(), tb.nodes.size()); }
	if (ta.leaf_splat_count != tb.leaf_splat_count || ta.interior_splat_count != tb.interior_splat_count) { return "splat counts differ"; }
	for (uint32_t i = 0; i < ta.nodes.size(); ++i) {
		if (!same_node(ta.nodes[i], tb.nodes[i])) { return vformat("node %d differs", i); }
	}
	if (ta.interior_gaussians.size() != tb.interior_gaussians.size() ||
			(ta.interior_gaussians.size() > 0 &&
					std::memcmp(ta.interior_gaussians.ptr(), tb.interior_gaussians.ptr(), ta.interior_gaussians.size() * sizeof(Gaussian)) != 0)) {
		return "interior payloads differ";
	}
	const Ref<GaussianData> da = a->get_gaussian_data(), db = b->get_gaussian_data();
	if (da.is_null() || db.is_null() || da->get_count() != db->get_count()) { return "leaf payload counts differ"; }
	if (std::memcmp(da->get_gaussians(), db->get_gaussians(), size_t(da->get_count()) * sizeof(Gaussian)) != 0) { return "leaf payloads differ"; }
	return String();
}

TEST_CASE("[GaussianSplatting][HLOD] resident auto tree (one-route PR-6): the in-core tree is the public rule-1 bake, deterministic, and leaves the source alone") {
	Ref<GaussianSplatWorld> source;
	source.instantiate();
	const Ref<GaussianData> data = spread_data(40000u, 7u);
	source->set_gaussian_data(data);
	const uint64_t revision = data->get_content_revision();
	CHECK(art::applies(**source));
	const art::Build first = art::build(source, art::Budget());
	const art::Build second = art::build(source, art::Budget());
	if (first.world.is_null() || second.world.is_null()) {
		FAIL("the in-core bake was refused: ", art::refusal_reason(first.refusal) ? art::refusal_reason(first.refusal) : "", " ", first.detail, " / ",
				art::refusal_reason(second.refusal) ? art::refusal_reason(second.refusal) : "", " ", second.detail);
		return;
	}
	CHECK(first.refusal == art::Refusal::NONE);
	CHECK(first.reserved_bytes > 0u);
	CHECK(first.world != second.world);
	// Not vacuous: a tree with interior payloads over every source splat.
	CHECK(first.world->get_hlod_tree().interior_splat_count > 0u);
	CHECK(first.world->get_hlod_tree().nodes.size() > 1u);
	CHECK(first.world->get_gaussian_data()->get_count() == 40000);
	// Deterministic: two bakes of the same source are byte-equal.
	const String repeat = compare_worlds(first.world, second.world);
	CHECK_MESSAGE(repeat.is_empty(), repeat);
	// The same tree as the public rule-1 bake (GaussianSplatWorld::bake_hlod()) outside any job.
	Ref<GaussianSplatWorld> reference;
	reference.instantiate();
	reference->set_gaussian_data(data);
	if (reference->bake_hlod() != OK) { FAIL("the reference bake failed"); return; }
	const String identity = compare_worlds(first.world, reference);
	CHECK_MESSAGE(identity.is_empty(), identity);
	// The candidate's runtime snapshot is admitted (what the node submits).
	Ref<GaussianSplatHlodRuntimeData> snapshot;
	String reason;
	CHECK_MESSAGE(first.world->capture_hlod_runtime_snapshot(snapshot, reason) == OK, reason);
	// The source is untouched: no tree, the same payload object and revision.
	CHECK_FALSE(source->has_hlod_tree());
	CHECK(source->get_gaussian_data() == data);
	CHECK(data->get_content_revision() == revision);
	CHECK(art::applies(**source));
}

TEST_CASE("[GaussianSplatting][HLOD] resident auto tree (one-route PR-6): each budget refuses before publishing, with its key") {
	Ref<GaussianSplatWorld> source;
	source.instantiate();
	source->set_gaussian_data(spread_data(20000u, 3u));
	struct Case {
		art::Budget budget;
		art::Refusal refusal;
		const char *key;
	};
	art::Budget splats, bytes, wall;
	splats.max_splats = 19999u;
	bytes.max_bake_bytes = 1u << 20; // far below the reservation of 20000 splats
	wall.max_wall_usec = 0u; // the deadline has passed at the job's first check
	const Case cases[] = {
		{ splats, art::Refusal::OVER_SPLAT_BUDGET, "hlod_auto_tree_over_splat_budget" },
		{ bytes, art::Refusal::OVER_MEMORY_BUDGET, "hlod_auto_tree_over_memory_budget" },
		{ wall, art::Refusal::OVER_TIME_BUDGET, "hlod_auto_tree_over_time_budget" },
	};
	for (const Case &c : cases) {
		const art::Build b = art::build(source, c.budget);
		CHECK_MESSAGE(b.world.is_null(), c.key);
		CHECK_MESSAGE(b.refusal == c.refusal, c.key, " got ", art::refusal_reason(b.refusal) ? art::refusal_reason(b.refusal) : "none", " ", b.detail);
		CHECK(String(art::refusal_reason(b.refusal) ? art::refusal_reason(b.refusal) : "") == String(c.key));
		CHECK_FALSE(source->has_hlod_tree());
	}
	// At the budget, not over it: the same world bakes.
	art::Budget exact;
	exact.max_splats = 20000u;
	CHECK(art::build(source, exact).world.is_valid());
	// The process-wide job slot is held by another offline job: refused, not waited for.
	gs_hlod::OfflineJob other;
	{
		gs_hlod::OfflineJobScope held(other);
		if (!held.acquired) { FAIL("the offline job slot is busy before the case"); return; }
		const art::Build b = art::build(source, art::Budget());
		CHECK(b.refusal == art::Refusal::BAKE_BUSY);
		CHECK(b.world.is_null());
	}
	CHECK(art::refusal_reason(art::Refusal::NONE) == nullptr);
}

// A SceneTree with the director, a resident world without a tree and its node, at the registered settings defaults.
struct C2bScene {
	SceneTree *tree = nullptr;
	Window *root = nullptr;
	ProjectSettings *ps = nullptr;
	GaussianSplatSceneDirector *director = nullptr;
	bool owns_director = false;
	Ref<GaussianSplatWorld> world;
	GaussianSplatWorld3D *node = nullptr;
	String failure;

	// p_baked: the world has a tree of its own before the node shows it.
	explicit C2bScene(const art::Budget *p_budget, uint32_t p_splats = 4, bool p_baked = false) {
		tree = SceneTree::get_singleton();
		root = tree ? tree->get_root() : nullptr;
		ps = ProjectSettings::get_singleton();
		if (!root || !ps || root->get_world_3d().is_null()) { failure = "SceneTree root with a World3D required"; return; }
		director = GaussianSplatSceneDirector::get_singleton();
		owns_director = director == nullptr;
		if (owns_director) { director = memnew(GaussianSplatSceneDirector); }
		art::set_budget_override_for_test(p_budget);
		world.instantiate();
		world->set_gaussian_data(wall_data(p_splats));
		if (p_baked && world->bake_hlod() != OK) { failure = "bake_hlod() failed"; return; }
		node = memnew(GaussianSplatWorld3D);
		node->set_auto_apply_on_ready(false);
		node->set_world(world);
		root->add_child(node);
		tree->process(0.0);
		node->apply_world();
	}
	bool submission(GaussianSplatSceneDirector::WorldSubmission &r_submission) const {
		r_submission = GaussianSplatSceneDirector::WorldSubmission();
		return director && node && director->get_world_submission(node->get_instance_id(), &r_submission);
	}
	void flush() const {
		if (CallQueue *queue = MessageQueue::get_main_singleton()) { queue->flush(); }
	}
	// The frames until the tree that a worker bakes for edited splats is submitted. False when no bake is started.
	bool finish_rebuild() const {
		node->check_hlod_edits_for_testing();
		const bool started = node->is_hlod_rebuild_running_for_testing();
		node->wait_for_hlod_rebuild_for_testing();
		node->check_hlod_edits_for_testing();
		flush();
		return started;
	}
	~C2bScene() {
		if (node) {
			root->remove_child(node);
			memdelete(node);
		}
		if (tree) { tree->process(0.0); }
		world.unref();
		art::set_budget_override_for_test(nullptr);
		if (owns_director) { memdelete(director); }
		if (ps) {
		}
	}
};

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] resident auto tree (one-route PR-6): a resident world without a tree takes the HLOD route; a streamed one is refused by name") {
	const int32_t RESIDENT = GaussianSplatSceneDirector::SUBMISSION_RESIDENCY_HINT_RESIDENT;
	for (uint32_t nodes : { 0u, 2u }) {
		const uint64_t builds_before = art::builds().load();
		const uint64_t refusals_before = art::refusals().load();
		RouteCase c;
		c.tree = Tree::RESIDENT_NONE;
		c.nodes = nodes;
		const RouteResult r = run_case(c);
		const String what = vformat("nodes=%d", nodes);
		if (!r.ok) { FAIL(what, ": ", r.failure); return; }
		const GaussianSplatSceneDirector::WorldSubmission &s = r.submission;
		// The source world is never modified.
		CHECK_MESSAGE(!r.source_has_tree, what);
		CHECK_MESSAGE(r.source_data_unchanged, what);
		CHECK_MESSAGE(art::refusals().load() == refusals_before, what);
		// C2b: the automatic in-core tree, then the automatic route - a snapshot, the resident backend, the world's HLOD
		// submission whatever the nodes, and the renderer can demote it.
		if (!r.has_snapshot) { FAIL(what, ": no HLOD snapshot, reason ", s.hlod_reason); continue; }
		CHECK_MESSAGE(r.auto_tree_candidate, what);
		CHECK_MESSAGE(!r.snapshot_paged, what);
		CHECK_MESSAGE(s.hlod_reason.is_empty(), what);
		CHECK_MESSAGE(s.desired_residency_hint == RESIDENT, what);
		CHECK_MESSAGE(r.hlod_world_submission, what);
		CHECK_MESSAGE(r.had_demotion_callback, what);
		CHECK_MESSAGE(art::builds().load() == builds_before + 1, what);
		CHECK_MESSAGE((s.gaussian_data.is_valid() && s.gaussian_data->get_count() == 4), what);
	}
	{
		// LOD off (one-route PR-7, OD-3): no longer a domain the route refuses, so the resident world without a tree gets
		// its automatic in-core tree and takes the HLOD route, where LOD off draws the leaves cut (renderer/hlod_lod_off_cut.h).
		const uint64_t builds_before = art::builds().load();
		RouteCase c;
		c.tree = Tree::RESIDENT_NONE;
		c.lod_disabled = true;
		const RouteResult r = run_case(c);
		if (!r.ok) { FAIL("lod off: ", r.failure); return; }
		CHECK(r.has_snapshot);
		CHECK(r.auto_tree_candidate);
		CHECK_FALSE(r.snapshot_paged);
		CHECK(r.hlod_world_submission);
		CHECK(r.submission.hlod_reason.is_empty());
		CHECK(r.submission.desired_residency_hint == RESIDENT);
		CHECK(art::builds().load() == builds_before + 1);
		CHECK(!r.source_has_tree);
		CHECK(r.source_data_unchanged);
	}
	{
		// A streamed (file-backed) world without a tree is case C2a: refused by name, no bake.
		const uint64_t builds_before = art::builds().load();
		RouteCase c;
		c.tree = Tree::NONE;
		const RouteResult r = run_case(c);
		if (!r.ok) { FAIL("streamed: ", r.failure); return; }
		CHECK_FALSE(r.has_snapshot);
		CHECK_FALSE(r.auto_tree_candidate);
		CHECK(r.submission.hlod_reason == String("hlod_file_backed_world_needs_paged_package"));
		CHECK(r.submission.desired_residency_hint == RESIDENT);
		CHECK(art::builds().load() == builds_before);
	}
}

// The renderer takes another snapshot object for another world: it releases and uploads everything (#1817).
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] a setting of the world node reaches the director without a new snapshot (#1817)") {
	C2bScene scene(nullptr);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	GaussianSplatSceneDirector::WorldSubmission before;
	if (!scene.submission(before) || before.hlod_snapshot.is_null()) { FAIL("the world has to be on the HLOD route"); return; }
	const auto override_of = [](const GaussianSplatSceneDirector::WorldSubmission &p_submission, const char *p_name) {
		return double(p_submission.desired_renderer_overrides.get(StringName(p_name), -1.0));
	};
	using Submission = GaussianSplatSceneDirector::WorldSubmission;
	struct Change {
		String name; // Not const char *: doctest prints that as an address.
		std::function<void(GaussianSplatWorld3D *)> apply;
		std::function<bool(const Submission &)> arrived;
		bool row;
	};
	const Change changes[] = {
		{ "opacity", [](GaussianSplatWorld3D *w) { w->set_opacity(0.25f); }, [&](const Submission &s) { return override_of(s, "opacity_multiplier") == 0.25; }, false },
		{ "hlod_tau_px", [](GaussianSplatWorld3D *w) { w->set_hlod_tau_px(3.5f); }, [](const Submission &s) { return s.hlod_tau_px == 3.5f; }, false },
		{ "lod_bias", [](GaussianSplatWorld3D *w) { w->set_lod_bias(1.5f); }, [&](const Submission &s) { return override_of(s, "lod_bias") == 1.5; }, false },
		{ "max_render_distance", [](GaussianSplatWorld3D *w) { w->set_max_render_distance(77.0f); }, [&](const Submission &s) { return override_of(s, "lod_max_distance") == 77.0; }, false },
		{ "frustum_culling", [](GaussianSplatWorld3D *w) { w->set_use_frustum_culling(!w->is_frustum_culling_enabled()); },
				[](const Submission &s) { return !bool(s.desired_renderer_overrides.get(StringName("frustum_culling"), true)); }, false },
		{ "strength of the wind", [](GaussianSplatWorld3D *w) { w->set_wind_intensity(0.5f); }, [](const Submission &s) { return s.wind_intensity == 0.5f; }, true },
		{ "mode of the wind", [](GaussianSplatWorld3D *w) { w->set_wind_mode(GaussianSplatWorld3D::WIND_MODE_OFF); },
				[&](const Submission &s) { return s.wind_mode != before.wind_mode; }, true },
		{ "async_upload_enabled", [](GaussianSplatWorld3D *w) { w->set_async_upload_enabled(!w->is_async_upload_enabled()); },
				[&](const Submission &s) { return s.desired_renderer_overrides.get(StringName("async_upload_enabled"), Variant()) !=
						before.desired_renderer_overrides.get(StringName("async_upload_enabled"), Variant()); }, false },
		{ "effectors_enabled", [](GaussianSplatWorld3D *w) { w->set_effectors_enabled(!w->is_effectors_enabled()); },
				[&](const Submission &s) { return s.scene_effectors_enabled != before.scene_effectors_enabled; }, true },
	};
	const RID scenario = scene.root->get_world_3d()->get_scenario();
	for (const Change &change : changes) {
		const uint64_t rows = scene.director->test_instance_generation_for_scenario(scenario);
		change.apply(scene.node);
		Submission after;
		if (!scene.submission(after)) { FAIL(change.name, ": the world left the director"); return; }
		CHECK_MESSAGE(after.hlod_snapshot == before.hlod_snapshot, change.name, ": the world was submitted again");
		CHECK_MESSAGE(change.arrived(after), change.name, ": the value did not arrive");
		CHECK_MESSAGE((scene.director->test_instance_generation_for_scenario(scenario) != rows) == change.row, change.name, ": rows");
		change.apply(scene.node); // The same value again, or back: still the same world.
		if (scene.submission(after)) { CHECK_MESSAGE(after.hlod_snapshot == before.hlod_snapshot, change.name, " again: the world was submitted again"); }
	}
	// What the memory budget has to admit still submits the world again.
	scene.node->set_max_splat_count(123456);
	Submission after;
	if (!scene.submission(after)) { FAIL("max_splat_count: the world left the director"); return; }
	CHECK(after.hlod_snapshot != before.hlod_snapshot);
	CHECK(after.hlod_tau_px == 3.5f); // With the values set before.
	CHECK(override_of(after, "opacity_multiplier") == 0.25);
	CHECK(override_of(after, "max_splats") == 123456.0);
	const Ref<GaussianSplatHlodRuntimeData> resubmitted = after.hlod_snapshot;
	scene.node->set_lod_enabled(false);
	if (!scene.submission(after)) { FAIL("lod_enabled: the world left the director"); return; }
	CHECK(after.hlod_snapshot != resubmitted);
	CHECK_FALSE(bool(after.desired_renderer_overrides.get(StringName("lod_enabled"), true)));
}

// Every later setting used to submit the world again and to be refused with it: a fade never reached the picture, and each step
// cost a full capture (review of #1829).
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] a refused value of the world node does not hold back its other settings (#1817)") {
	C2bScene scene(nullptr);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	ProjectSettings *ps = ProjectSettings::get_singleton();
	const StringName preset("rendering/gaussian_splatting/quality/tier_preset");
	struct RestoreSetting {
		ProjectSettings *ps;
		StringName key;
		Variant saved;
		~RestoreSetting() { ps->set_setting(key, saved); }
	} restore{ ps, preset, ps->get_setting(preset, "custom") };
	ps->set_setting(preset, "custom");
	using Submission = GaussianSplatSceneDirector::WorldSubmission;
	const auto override_of = [](const Submission &p_submission, const char *p_name) {
		return double(p_submission.desired_renderer_overrides.get(StringName(p_name), -1.0));
	};
	scene.node->set_max_splat_count(1000000);
	Submission before, after;
	if (!scene.submission(before) || before.hlod_snapshot.is_null()) { FAIL("the world has to be on the HLOD route"); return; }
	const auto check = [&](const String &p_what, float p_opacity, double p_max_splats, double p_lod) {
		scene.node->set_opacity(p_opacity);
		if (!scene.submission(after)) { FAIL(p_what, ": the world left the director"); return; }
		CHECK_MESSAGE(after.hlod_snapshot == before.hlod_snapshot, p_what, ": the world was submitted again");
		CHECK_MESSAGE(override_of(after, "opacity_multiplier") == double(p_opacity), p_what, ": the opacity did not arrive");
		CHECK_MESSAGE(override_of(after, "max_splats") == p_max_splats, p_what);
		CHECK_MESSAGE(override_of(after, "lod_enabled") == p_lod, p_what);
	};
	scene.director->test_fail_next_world_submission(ERR_INVALID_PARAMETER);
	scene.node->set_max_splat_count(2000);
	check("max_splat_count refused", 0.75f, 1000000.0, 1.0);
	// The world that stays goes on following its node.
	const Transform3D moved(Basis(), Vector3(3, 0, 0));
	scene.node->set_transform(moved);
	scene.tree->process(0.0);
	if (scene.submission(after)) { CHECK(after.transform == moved); }
	scene.director->test_fail_next_world_submission(ERR_INVALID_PARAMETER);
	scene.node->set_lod_enabled(false);
	check("lod_enabled refused", 0.5f, 1000000.0, 1.0);
	// Asked again by its own setter, and admitted now, with the value refused before.
	scene.node->set_lod_enabled(false);
	if (!scene.submission(before)) { FAIL("the world left the director"); return; }
	check("admitted", 0.25f, 2000.0, 0.0);
	scene.node->set_max_splat_count(1000000);
	// A tier preset lowers max_splats: the next setting submits the world, once.
	const Ref<GaussianSplatHlodRuntimeData> custom = before.hlod_snapshot;
	ps->set_setting(preset, "low");
	scene.node->set_opacity(0.5f);
	if (!scene.submission(before)) { FAIL("the world left the director"); return; }
	CHECK(before.hlod_snapshot != custom);
	check("tier preset", 0.75f, 300000.0, 0.0);
}

// The region tables of the splat objects follow the world's, and each row holds where its table starts.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] more regions in a world's metadata renew the rows of the splat objects beside it") {
	C2bScene scene(nullptr);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const RID scenario = scene.root->get_world_3d()->get_scenario();
	GaussianSplatSceneDirector::WorldSubmission submission;
	if (!scene.submission(submission)) { FAIL("the world is not submitted"); return; }
	const uint64_t before = scene.director->test_instance_generation_for_scenario(scenario);
	Dictionary region, metadata = scene.world->get_metadata();
	region["id"] = 40;
	region["name"] = "roof";
	Array regions;
	regions.push_back(region);
	metadata["regions"] = regions;
	scene.world->set_metadata(metadata);
	scene.flush();
	CHECK(scene.node->get_region_id("roof") == 40);
	CHECK(scene.director->test_instance_generation_for_scenario(scenario) != before);
}

TEST_CASE("[GaussianSplatting][HLOD] only the changed settings of a world are written into the renderer, and those that choose splats drop its cached sort order (#1817)") {
	using Settings = GaussianSplatWorldSubmissionSettings;
	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	renderer->set_static_sort_cache_enabled(true);
	Settings settings;
	settings.lod_bias = 2.0f;
	settings.lod_max_distance = 77.0f;
	settings.frustum_culling = !renderer->get_frustum_culling();
	settings.opacity_multiplier = 0.25f;
	const float bias = renderer->get_lod_bias(), distance = renderer->get_lod_max_distance();
	if (bias == settings.lod_bias || distance == settings.lod_max_distance) { FAIL("the values have to differ from the defaults"); return; }
	const struct {
		String name;
		uint32_t value;
		bool keeps_order;
	} cases[] = {
		{ "opacity", Settings::OPACITY_MULTIPLIER, true },
		{ "uploads", Settings::ASYNC_UPLOAD_ENABLED, true },
		{ "lod_bias", Settings::LOD_BIAS, false },
		{ "lod_max_distance", Settings::LOD_MAX_DISTANCE, false },
		{ "frustum_culling", Settings::FRUSTUM_CULLING, false },
	};
	uint32_t written = 0;
	for (const auto &c : cases) {
		renderer->test_fill_instance_sort_cache();
		if (!renderer->test_has_instance_sort_cache()) { FAIL("no cached order to drop"); return; }
		renderer->apply_world_submission_settings(settings, c.value);
		written |= c.value;
		CHECK_MESSAGE(renderer->test_has_instance_sort_cache() == c.keeps_order, c.name);
		CHECK_MESSAGE(renderer->get_opacity_multiplier() == 0.25f, c.name);
		CHECK_MESSAGE(renderer->get_lod_bias() == ((written & Settings::LOD_BIAS) ? 2.0f : bias), c.name);
		CHECK_MESSAGE(renderer->get_lod_max_distance() == ((written & Settings::LOD_MAX_DISTANCE) ? 77.0f : distance), c.name);
		CHECK_MESSAGE((renderer->get_frustum_culling() == settings.frustum_culling) == bool(written & Settings::FRUSTUM_CULLING), c.name);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] resident auto tree (one-route PR-6): over the budget the world is refused loudly, counted once, and keeps its route") {
	const int32_t RESIDENT = GaussianSplatSceneDirector::SUBMISSION_RESIDENCY_HINT_RESIDENT;
	art::Budget splats, bytes, wall;
	splats.max_splats = 3u; // the world has 4
	bytes.max_bake_bytes = 1u;
	wall.max_wall_usec = 0u;
	const struct {
		art::Budget budget;
		const char *key;
	} cases[] = {
		{ splats, "hlod_auto_tree_over_splat_budget" },
		{ bytes, "hlod_auto_tree_over_memory_budget" },
		{ wall, "hlod_auto_tree_over_time_budget" },
	};
	for (const auto &c : cases) {
		const uint64_t builds_before = art::builds().load();
		const uint64_t refusals_before = art::refusals().load();
		C2bScene scene(&c.budget);
		if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
		GaussianSplatSceneDirector::WorldSubmission s;
		if (!scene.submission(s)) { FAIL(c.key, ": the world submitted nothing"); return; }
		// Loud: its own key as the submission's hlod_reason (render stat hlod_reason), counted; never a silent fallback.
		CHECK_MESSAGE(s.hlod_reason == String(c.key), c.key, " got ", s.hlod_reason);
		CHECK_MESSAGE(s.hlod_snapshot.is_null(), c.key);
		CHECK_MESSAGE(s.desired_residency_hint == RESIDENT, c.key);
		CHECK_MESSAGE((s.gaussian_data.is_valid() && s.gaussian_data == scene.world->get_gaussian_data()), c.key); // the world itself, whole
		CHECK_MESSAGE(scene.node->get_hlod_auto_tree_world_for_testing().is_null(), c.key);
		CHECK_MESSAGE(art::refusals().load() == refusals_before + 1, c.key);
		CHECK_MESSAGE(art::builds().load() == builds_before, c.key);
		// A resubmission (a property change) neither bakes nor counts again. Only a submission delivers max_splats.
		scene.node->set_max_splat_count(123000);
		if (!scene.submission(s)) { FAIL(c.key, ": no submission after the resubmit"); return; }
		CHECK_MESSAGE(int64_t(s.desired_renderer_overrides.get(StringName("max_splats"), 0)) == 123000, c.key, ": not submitted again");
		CHECK_MESSAGE(s.hlod_reason == String(c.key), c.key);
		CHECK_MESSAGE(art::refusals().load() == refusals_before + 1, c.key);
		CHECK_MESSAGE(art::builds().load() == builds_before, c.key);
		// Within the budget again, apply_world() bakes and the world takes the HLOD route.
		art::set_budget_override_for_test(nullptr);
		scene.node->apply_world();
		if (!scene.submission(s)) { FAIL(c.key, ": no submission after apply_world()"); return; }
		CHECK_MESSAGE(s.hlod_snapshot.is_valid(), c.key, " reason ", s.hlod_reason);
		CHECK_MESSAGE(s.hlod_reason.is_empty(), c.key);
		CHECK_MESSAGE(s.desired_residency_hint == RESIDENT, c.key);
		CHECK_MESSAGE(art::builds().load() == builds_before + 1, c.key);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] resident auto tree (one-route PR-6): the tree of an unchanged payload is kept; a replaced payload bakes again") {
	C2bScene scene(nullptr);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	GaussianSplatSceneDirector::WorldSubmission s;
	if (!scene.submission(s) || s.hlod_snapshot.is_null()) { FAIL("the resident world did not take the HLOD route: ", s.hlod_reason); return; }
	const Ref<GaussianSplatWorld> candidate = scene.node->get_hlod_auto_tree_world_for_testing();
	CHECK(candidate.is_valid());
	// Unchanged source: the frame check resubmits nothing and the candidate stays.
	const uint64_t builds_before = art::builds().load();
	const uint64_t refusals_before = art::refusals().load();
	CHECK_FALSE(scene.finish_rebuild());
	CHECK(scene.node->get_hlod_auto_tree_world_for_testing() == candidate);
	// A reparent-style re-apply of the same source reuses the candidate (no second bake).
	scene.node->apply_world();
	CHECK(scene.node->get_hlod_auto_tree_world_for_testing() == candidate);
	CHECK(art::builds().load() == builds_before);
	// A replaced payload (set_gaussian_data, a `changed` emission) is a new source: baked again, not refused.
	scene.world->set_gaussian_data(wall_data(6));
	scene.flush();
	if (!scene.submission(s)) { FAIL("no submission after the replacement"); return; }
	CHECK_MESSAGE(s.hlod_snapshot.is_valid(), s.hlod_reason);
	CHECK((s.gaussian_data.is_valid() && s.gaussian_data->get_count() == 6));
	CHECK(art::builds().load() == builds_before + 1);
	CHECK(art::refusals().load() == refusals_before);
	CHECK_FALSE(scene.world->has_hlod_tree());
}

// Edits of the splats of a shown world (lod/hlod_runtime_edit_state.h). What a snapshot draws and what a payload has: the
// colours and opacities, sorted, because the tree orders the leaves in its own way.
static Vector<String> drawn_splats(const Ref<GaussianSplatHlodRuntimeData> &p_snapshot) {
	Vector<String> out;
	for (uint32_t i = 0; p_snapshot.is_valid() && i < p_snapshot->leaf_count; ++i) {
		const Gaussian &g = p_snapshot->gaussian(i);
		out.push_back(vformat("%f %f %f %f", g.sh_dc.r, g.sh_dc.g, g.sh_dc.b, g.opacity));
	}
	out.sort();
	return out;
}

static Vector<String> splats_of(const Ref<GaussianData> &p_data) {
	Vector<String> out;
	for (int i = 0; p_data.is_valid() && i < p_data->get_count(); ++i) {
		const Gaussian g = p_data->get_gaussian(i);
		out.push_back(vformat("%f %f %f %f", g.sh_dc.r, g.sh_dc.g, g.sh_dc.b, g.opacity));
	}
	out.sort();
	return out;
}

static void commit_colour(const Ref<GaussianData> &p_data, int p_splat, float p_red) {
	p_data->set_runtime_color(p_splat, Color(p_red, 0.0f, 0.0f, 1.0f));
	p_data->commit_runtime_changes();
}

// Holds a background bake after it copied the splats, so that a case decides what happens meanwhile.
struct BakeGate {
	Semaphore copied, go;
	BakeGate() {
		art::set_background_hook_for_test([](void *p_gate) {
			BakeGate *gate = static_cast<BakeGate *>(p_gate);
			gate->copied.post();
			gate->go.wait();
		}, this);
	}
	~BakeGate() { art::set_background_hook_for_test(nullptr, nullptr); }
};

// A ray through the first splat of the wall: true if the world leaves the answer open.
static bool ray_is_partial(const C2bScene &p_scene) {
	Ref<GaussianSplatRayQueryParameters3D> ray;
	ray.instantiate();
	ray->set_from(Vector3(0.125f, 0.125f, 2.0f));
	ray->set_to(Vector3(0.125f, 0.125f, -10.0f));
	Ref<GaussianSplatRayQueryResult3D> result;
	result.instantiate();
	p_scene.director->intersect_ray(p_scene.root->get_world_3d(), ray, result);
	return result->is_partial();
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] runtime edits: a worker bakes the edited world while the old one is drawn, once for all edits of a frame") {
	namespace edits = gs_hlod_runtime_edit_state;
	C2bScene scene(nullptr, 300);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	GaussianSplatSceneDirector::WorldSubmission s;
	if (!scene.submission(s) || s.hlod_snapshot.is_null()) { FAIL("the resident world did not take the HLOD route: ", s.hlod_reason); return; }
	const Ref<GaussianSplatHlodRuntimeData> first = s.hlod_snapshot;
	const Ref<GaussianSplatWorld> old_tree = scene.node->get_hlod_auto_tree_world_for_testing();
	const Ref<GaussianData> data = scene.world->get_gaussian_data();
	const Vector<String> before = splats_of(data);
	const uint64_t builds = art::builds().load(), background = art::background_builds().load(), refusals = art::refusals().load();
	const int64_t outdated_worlds = edits::outdated.now.load();
	const uint64_t outdated_total = edits::outdated.total.load();
	BakeGate gate;
	for (int i = 0; i < 10; ++i) { commit_colour(data, i, 0.1f * float(i + 1)); }
	const Vector<String> ten_edits = splats_of(data);
	CHECK(ten_edits != before);
	CHECK(first->is_current()); // Nothing is taken off the screen for an edit.
	scene.node->check_hlod_edits_for_testing();
	if (!scene.node->is_hlod_rebuild_running_for_testing()) { FAIL("no bake was started for the edits"); return; }
	gate.copied.wait();
	// While it runs: the world before the edits, also after a new submission, and said so.
	scene.node->check_hlod_edits_for_testing();
	scene.flush();
	scene.node->set_max_splat_count(1000000);
	if (!scene.submission(s)) { gate.go.post(); FAIL("no submission during the bake"); return; }
	CHECK_MESSAGE(s.hlod_snapshot.is_valid(), s.hlod_reason);
	CHECK(s.hlod_reason.is_empty());
	CHECK(drawn_splats(s.hlod_snapshot) == before);
	CHECK(scene.node->get_hlod_auto_tree_world_for_testing() == old_tree);
	CHECK(scene.node->is_hlod_outdated_for_testing());
	CHECK(edits::outdated.now.load() == outdated_worlds + 1);
	CHECK(edits::outdated.total.load() == outdated_total + 1);
	CHECK(art::builds().load() == builds);
	CHECK(scene.node->get_edit_status() == GaussianSplatWorld3D::EDIT_STATUS_UPDATING);
	CHECK(ray_is_partial(scene)); // The world that is drawn meanwhile answers a ray, and its leaf is not loaded yet.
	{
		// A world that is shown for the first time meanwhile gets its tree at once, not a refusal.
		Ref<GaussianSplatWorld> other;
		other.instantiate();
		other->set_gaussian_data(wall_data(4));
		CHECK(art::build(other, art::Budget()).world.is_valid());
	}
	// An edit while the bake runs is not in it. Its result is shown all the same, and the next bake follows at once.
	commit_colour(data, 20, 0.75f);
	const Vector<String> eleven_edits = splats_of(data);
	gate.go.post();
	scene.node->wait_for_hlod_rebuild_for_testing();
	scene.node->check_hlod_edits_for_testing();
	scene.flush();
	if (!scene.submission(s) || s.hlod_snapshot.is_null()) { gate.go.post(); FAIL("the baked world is not submitted: ", s.hlod_reason); return; }
	CHECK(drawn_splats(s.hlod_snapshot) == ten_edits);
	CHECK(s.hlod_snapshot->is_current());
	CHECK(art::builds().load() == builds + 1); // One for ten edits.
	CHECK(art::background_builds().load() == background + 1);
	CHECK(scene.node->is_hlod_outdated_for_testing());
	if (!scene.node->is_hlod_rebuild_running_for_testing()) { FAIL("no bake was started for the edit during the first one"); return; }
	gate.copied.wait();
	gate.go.post();
	scene.node->wait_for_hlod_rebuild_for_testing();
	scene.node->check_hlod_edits_for_testing();
	scene.flush();
	if (!scene.submission(s)) { FAIL("no submission after the second bake"); return; }
	CHECK(drawn_splats(s.hlod_snapshot) == eleven_edits);
	CHECK(scene.node->submitted_payload_is_for_testing(s.gaussian_data, data));
	CHECK(art::builds().load() == builds + 2);
	CHECK(art::background_builds().load() == background + 2); // None on the main thread.
	CHECK(art::refusals().load() == refusals);
	CHECK_FALSE(scene.node->is_hlod_rebuild_running_for_testing());
	CHECK_FALSE(scene.node->is_hlod_outdated_for_testing());
	CHECK(edits::outdated.now.load() == outdated_worlds);
	CHECK(edits::outdated.total.load() == outdated_total + 1); // It never caught up in between.
	CHECK(edits::last_outdated_usec.load() > 0);
	// The same tree as a bake on the main thread gives, and the user's world is left alone.
	CHECK(compare_worlds(scene.node->get_hlod_auto_tree_world_for_testing(), art::build(scene.world, art::Budget()).world).is_empty());
	CHECK_FALSE(scene.world->has_hlod_tree());
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] runtime edits: a refused bake keeps the old world, says so once, and the next edit or apply_world() tries again") {
	C2bScene scene(nullptr);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	GaussianSplatSceneDirector::WorldSubmission s;
	if (!scene.submission(s) || s.hlod_snapshot.is_null()) { FAIL("the resident world did not take the HLOD route: ", s.hlod_reason); return; }
	const Ref<GaussianData> data = scene.world->get_gaussian_data();
	const Vector<String> before = splats_of(data);
	const uint64_t builds = art::builds().load(), refusals = art::refusals().load();
	art::Budget tiny;
	tiny.max_splats = 3u; // The world has 4.
	art::set_budget_override_for_test(&tiny);
	commit_colour(data, 0, 0.5f);
	CHECK(scene.finish_rebuild());
	CHECK(art::refusals().load() == refusals + 1);
	CHECK_FALSE(scene.finish_rebuild()); // Not again every frame.
	scene.node->set_max_splat_count(1000000);
	if (!scene.submission(s)) { FAIL("no submission after the refusal"); return; }
	CHECK_MESSAGE(s.hlod_snapshot.is_valid(), s.hlod_reason);
	CHECK(s.hlod_reason.is_empty());
	CHECK(drawn_splats(s.hlod_snapshot) == before);
	CHECK(scene.node->is_hlod_outdated_for_testing());
	commit_colour(data, 1, 0.5f);
	CHECK(scene.finish_rebuild());
	CHECK(art::refusals().load() == refusals + 2);
	CHECK(art::builds().load() == builds);
	art::set_budget_override_for_test(nullptr);
	CHECK_FALSE(scene.finish_rebuild());
	scene.node->apply_world();
	CHECK(art::builds().load() == builds); // Not on the main thread either.
	CHECK(scene.finish_rebuild());
	if (!scene.submission(s)) { FAIL("no submission after apply_world()"); return; }
	CHECK(drawn_splats(s.hlod_snapshot) == splats_of(data));
	CHECK(art::builds().load() == builds + 1);
	CHECK_FALSE(scene.node->is_hlod_outdated_for_testing());
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] runtime edits: splats added after a bake read their number are in its tree, and its budget holds for them") {
	for (const bool over_budget : { false, true }) {
		C2bScene scene(nullptr);
		if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
		const Ref<GaussianData> data = scene.world->get_gaussian_data();
		const Vector<String> before = splats_of(data);
		const uint64_t builds = art::builds().load(), refusals = art::refusals().load();
		art::Budget five;
		five.max_splats = 5u; // The world has 4, then 6.
		if (over_budget) { art::set_budget_override_for_test(&five); }
		struct Growth {
			Ref<GaussianData> data;
			int calls = 0;
			Growth() {
				art::set_layout_hook_for_test([](void *p_growth) {
					Growth *growth = static_cast<Growth *>(p_growth);
					if (growth->calls++ == 0) {
						LocalVector<Gaussian> splats;
						const Ref<GaussianData> six = wall_data(6);
						for (int i = 0; i < 6; ++i) { splats.push_back(six->get_gaussian(i)); }
						growth->data->set_gaussians(splats);
					}
				}, this);
			}
			~Growth() { art::set_layout_hook_for_test(nullptr, nullptr); }
		} growth;
		growth.data = data;
		commit_colour(data, 0, 0.5f);
		CHECK(scene.finish_rebuild());
		CHECK(data->get_count() == 6);
		GaussianSplatSceneDirector::WorldSubmission s;
		if (!scene.submission(s) || s.hlod_snapshot.is_null()) { FAIL("the world left the HLOD route: ", s.hlod_reason); return; }
		CHECK_MESSAGE(drawn_splats(s.hlod_snapshot) == (over_budget ? before : splats_of(data)), "over the budget: ", over_budget);
		CHECK_MESSAGE(scene.node->is_hlod_outdated_for_testing() == over_budget, "over the budget: ", over_budget);
		CHECK_MESSAGE(art::builds().load() == builds + (over_budget ? 0 : 1), "over the budget: ", over_budget);
		CHECK_MESSAGE(art::refusals().load() == refusals + (over_budget ? 1 : 0), "over the budget: ", over_budget);
		CHECK_FALSE(scene.finish_rebuild()); // Nothing is left to do, and a refusal is not tried again every frame.
		CHECK_MESSAGE(growth.calls == (over_budget ? 1 : 2), "over the budget: ", over_budget);
		art::set_budget_override_for_test(nullptr);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] runtime edits: a bake for a world that is no longer shown is dropped, and one runs at a time") {
	const uint64_t builds = art::builds().load(), refusals = art::refusals().load();
	enum { CLEARED, REPLACED, DELETED, ENDS };
	for (int end = 0; end < ENDS; ++end) {
		C2bScene scene(nullptr);
		if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
		const uint64_t shown = art::builds().load();
		BakeGate gate;
		commit_colour(scene.world->get_gaussian_data(), 0, 0.5f);
		scene.node->check_hlod_edits_for_testing();
		if (!scene.node->is_hlod_rebuild_running_for_testing()) { FAIL("no bake was started, end ", end); return; }
		gate.copied.wait();
		art::BackgroundBuild second;
		CHECK_FALSE(second.start(scene.world, art::Budget(), art::BuildOptions()));
		Ref<GaussianSplatWorld> other;
		other.instantiate();
		other->set_gaussian_data(wall_data(6));
		if (end == CLEARED) {
			scene.node->clear_world();
		} else if (end == REPLACED) {
			scene.node->set_world(other);
		}
		gate.go.post();
		if (end == DELETED) {
			scene.root->remove_child(scene.node);
			memdelete(scene.node);
			scene.node = nullptr;
		} else {
			scene.node->wait_for_hlod_rebuild_for_testing();
			scene.node->check_hlod_edits_for_testing();
			scene.flush();
			CHECK_FALSE(scene.node->is_hlod_rebuild_running_for_testing());
			CHECK_FALSE(scene.node->is_hlod_outdated_for_testing());
			GaussianSplatSceneDirector::WorldSubmission s;
			CHECK(scene.submission(s) == (end == REPLACED));
			if (end == REPLACED) { CHECK((s.gaussian_data.is_valid() && s.gaussian_data->get_count() == 6)); }
		}
		CHECK_MESSAGE(art::builds().load() == shown + (end == REPLACED ? 1 : 0), "end ", end); // The one of the other world.
		// The place is free again.
		art::set_background_hook_for_test(nullptr, nullptr);
		CHECK_MESSAGE(second.start(other, art::Budget(), art::BuildOptions()), "end ", end);
		second.wait();
		art::Build build;
		CHECK(second.take(build));
		CHECK_FALSE(build.cancelled);
		CHECK((build.world.is_valid() && build.snapshot.is_valid() && build.snapshot->is_current()));
		CHECK_FALSE(second.take(build));
	}
	CHECK(art::builds().load() > builds);
	CHECK(art::refusals().load() == refusals);
}

TEST_CASE("[GaussianSplatting][HLOD][SceneTree] runtime edits: worlds that are edited all the time take turns, and a bake that is given up stays so") {
	const auto world_of = [](uint32_t p_splats) {
		Ref<GaussianSplatWorld> world;
		world.instantiate();
		world->set_gaussian_data(wall_data(p_splats));
		return world;
	};
	const Ref<GaussianSplatWorld> one = world_of(4), two = world_of(6), three = world_of(8);
	BakeGate gate; // Every bake waits for its go: a few splats are baked before the next line asks for the place.
	art::BackgroundBuild a, b, c;
	const auto start = [](art::BackgroundBuild &r_build, const Ref<GaussianSplatWorld> &p_world) {
		return r_build.start(p_world, art::Budget(), art::BuildOptions());
	};
	const auto finish = [&gate](art::BackgroundBuild &r_build) {
		gate.go.post();
		r_build.wait();
		art::Build build;
		return r_build.take(build) && build.world.is_valid() ? int(build.world->get_splat_count()) : -1;
	};
	if (!start(a, one)) { FAIL("the place for a background bake is not free"); return; }
	CHECK_FALSE(start(b, two));
	CHECK_FALSE(start(c, three));
	CHECK_FALSE(start(b, two)); // Asking again is no second place in the queue.
	CHECK(finish(a) == 4);
	CHECK_FALSE(start(a, one)); // Its next edit waits behind the others.
	CHECK_FALSE(start(c, three));
	CHECK(start(b, two));
	CHECK(finish(b) == 6);
	c.cancel(); // Gives up its place, or everybody would wait for it.
	CHECK(start(a, one));
	CHECK(finish(a) == 4);
	{
		art::BackgroundBuild gone;
		CHECK(start(a, one));
		CHECK_FALSE(start(gone, two));
		CHECK(finish(a) == 4);
	}
	CHECK(start(a, one)); // `gone` was deleted while it waited.
	gate.go.post();
	a.wait();
	a.cancel(); // The bake is over, but nobody took it.
	art::Build late;
	CHECK(a.take(late));
	CHECK(late.cancelled);
	CHECK(late.world.is_null());
	// More splats than are copied at once arrive whole and in order.
	const Ref<GaussianSplatWorld> large = world_of(40000);
	CHECK(start(a, large));
	gate.go.post();
	a.wait();
	art::Build build;
	CHECK(a.take(build));
	CHECK((build.world.is_valid() && splats_of(build.world->get_gaussian_data()) == splats_of(large->get_gaussian_data())));
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] runtime edits: the node says what is shown of an edit, and a script can wait for it") {
	using Node = GaussianSplatWorld3D;
	C2bScene scene(nullptr);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianData> data = scene.world->get_gaussian_data();
	scene.flush();
	const uint64_t background = art::background_builds().load();
	const auto said = [](int p_status) {
		Array arguments, calls;
		arguments.push_back(p_status);
		calls.push_back(arguments);
		return calls;
	};
	SIGNAL_WATCH(scene.node, "edit_status_changed");
	CHECK(scene.node->get_edit_status() == Node::EDIT_STATUS_SHOWN);
	commit_colour(data, 0, 0.5f);
	CHECK(scene.node->get_edit_status() == Node::EDIT_STATUS_UPDATING); // At once, so that a script does not wait for nothing.
	scene.node->check_hlod_edits_for_testing();
	scene.flush();
	SIGNAL_CHECK("edit_status_changed", said(Node::EDIT_STATUS_UPDATING));
	scene.finish_rebuild(); // The one that the frame check above started.
	scene.flush();
	CHECK(art::background_builds().load() == background + 1);
	CHECK_FALSE(scene.node->is_hlod_rebuild_running_for_testing());
	CHECK(scene.node->get_edit_status() == Node::EDIT_STATUS_SHOWN);
	SIGNAL_CHECK("edit_status_changed", said(Node::EDIT_STATUS_SHOWN));
	art::Budget tiny;
	tiny.max_splats = 3u; // The world has 4.
	art::set_budget_override_for_test(&tiny);
	commit_colour(data, 1, 0.5f);
	scene.node->check_hlod_edits_for_testing();
	scene.flush();
	SIGNAL_CHECK("edit_status_changed", said(Node::EDIT_STATUS_UPDATING));
	scene.finish_rebuild();
	scene.flush();
	CHECK(scene.node->get_edit_status() == Node::EDIT_STATUS_FAILED); // No wait is endless.
	SIGNAL_CHECK("edit_status_changed", said(Node::EDIT_STATUS_FAILED));
	art::set_budget_override_for_test(nullptr);
	scene.node->clear_world();
	scene.flush();
	CHECK(scene.node->get_edit_status() == Node::EDIT_STATUS_NOT_TRACKED);
	SIGNAL_CHECK("edit_status_changed", said(Node::EDIT_STATUS_NOT_TRACKED));
	SIGNAL_UNWATCH(scene.node, "edit_status_changed");
	C2bScene baked(nullptr, 4, true);
	if (!baked.failure.is_empty()) { FAIL(baked.failure); return; }
	CHECK(baked.node->get_edit_status() == Node::EDIT_STATUS_SHOWN);
	commit_colour(baked.world->get_gaussian_data(), 0, 0.5f);
	CHECK(baked.node->get_edit_status() == Node::EDIT_STATUS_NEEDS_BAKE);
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] runtime edits: a baked world that was edited comes back to the HLOD route after it left it") {
	C2bScene scene(nullptr, 4, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	GaussianSplatSceneDirector::WorldSubmission s;
	if (!scene.submission(s) || s.hlod_snapshot.is_null()) { FAIL("the baked world did not take the HLOD route: ", s.hlod_reason); return; }
	const Ref<GaussianSplatHlodRuntimeData> old_tree = s.hlod_snapshot;
	commit_colour(scene.world->get_gaussian_data(), 0, 1.0f);
	scene.node->set_scale(Vector3(1, 2, 1)); // The route cannot place that.
	scene.node->set_max_splat_count(1000000);
	scene.flush();
	if (!scene.submission(s)) { FAIL("no submission off the route"); return; }
	CHECK(s.hlod_snapshot.is_null());
	CHECK(scene.node->get_edit_status() == GaussianSplatWorld3D::EDIT_STATUS_NOT_TRACKED);
	scene.node->set_scale(Vector3(1, 1, 1));
	scene.node->set_max_splat_count(1000001);
	scene.flush();
	if (!scene.submission(s)) { FAIL("no submission after the way back"); return; }
	CHECK_MESSAGE(s.hlod_snapshot == old_tree, s.hlod_reason);
	CHECK(scene.node->is_hlod_outdated_for_testing());
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] runtime edits: a baked world that left the HLOD route before the edit comes back to it") {
	using Node = GaussianSplatWorld3D;
	// Off the route: edited, or baked again and then edited, or baked again only.
	enum { EDITED, BAKED_AND_EDITED, BAKED, KINDS };
	for (int kind = 0; kind < KINDS; ++kind) {
		C2bScene scene(nullptr, 4, true);
		if (!scene.failure.is_empty()) { FAIL("kind ", kind, ": ", scene.failure); return; }
		GaussianSplatSceneDirector::WorldSubmission s;
		if (!scene.submission(s) || s.hlod_snapshot.is_null()) { FAIL("kind ", kind, ": not on the HLOD route: ", s.hlod_reason); return; }
		const Ref<GaussianSplatHlodRuntimeData> old_tree = s.hlod_snapshot;
		const Vector<String> before = splats_of(scene.world->get_gaussian_data());
		scene.node->set_scale(Vector3(1, 2, 1)); // The route cannot place that.
		scene.node->set_max_splat_count(1000000);
		scene.flush();
		if (!scene.submission(s)) { FAIL("kind ", kind, ": no submission off the route"); return; }
		CHECK_MESSAGE(s.hlod_snapshot.is_null(), "kind ", kind);
		CHECK_MESSAGE(s.gaussian_data.is_null(), "kind ", kind); // Nothing of it is drawn.
		s = GaussianSplatSceneDirector::WorldSubmission();
		if (kind != EDITED && scene.world->bake_hlod() != OK) { FAIL("kind ", kind, ": bake_hlod() failed"); return; }
		if (kind != BAKED) { commit_colour(scene.world->get_gaussian_data(), 0, 1.0f); }
		scene.flush();
		scene.node->set_scale(Vector3(1, 1, 1));
		scene.node->set_max_splat_count(1000001);
		scene.flush();
		if (!scene.submission(s)) { FAIL("kind ", kind, ": no submission after the way back"); return; }
		CHECK_MESSAGE((s.hlod_snapshot == old_tree) == (kind != BAKED), "kind ", kind, ": ", s.hlod_reason);
		CHECK_MESSAGE((s.hlod_snapshot.is_valid() && s.hlod_snapshot->is_current() && s.hlod_snapshot->source_data == s.gaussian_data), "kind ", kind);
		CHECK_MESSAGE(drawn_splats(s.hlod_snapshot) == before, "kind ", kind);
		CHECK_MESSAGE(scene.node->get_edit_status() == (kind == BAKED ? Node::EDIT_STATUS_SHOWN : Node::EDIT_STATUS_NEEDS_BAKE), "kind ", kind);
		if (scene.world->bake_hlod() != OK) { FAIL("kind ", kind, ": the last bake_hlod() failed"); return; }
		scene.flush();
		if (!scene.submission(s)) { FAIL("kind ", kind, ": no submission after bake_hlod()"); return; }
		CHECK_MESSAGE(drawn_splats(s.hlod_snapshot) == splats_of(scene.world->get_gaussian_data()), "kind ", kind);
		CHECK_MESSAGE(scene.node->get_edit_status() == Node::EDIT_STATUS_SHOWN, "kind ", kind);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] runtime edits: a committed edit is still there after a frame with a transform that nothing can place") {
	using Node = GaussianSplatWorld3D;
	for (int kind = 0; kind < 4; ++kind) {
		const bool baked = (kind & 1) != 0;
		const bool shown_first = (kind & 2) != 0; // The edit was on the screen before, or the transform came in the same frame.
		const String what = vformat("%s, %s", baked ? "baked world" : "automatic tree", shown_first ? "shown first" : "same frame");
		C2bScene scene(nullptr, 4, baked);
		if (!scene.failure.is_empty()) { FAIL(what, ": ", scene.failure); return; }
		const auto scale = [&](const Vector3 &p_scale) { // And a frame, as the engine does it.
			scene.node->set_scale(p_scale);
			SceneTree::get_singleton()->flush_transform_notifications();
			scene.flush();
			RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
			scene.flush();
		};
		const Vector<String> before = splats_of(scene.world->get_gaussian_data());
		commit_colour(scene.world->get_gaussian_data(), 0, 1.0f);
		const Vector<String> edited = splats_of(scene.world->get_gaussian_data());
		CHECK_MESSAGE(edited != before, what);
		if (baked && scene.world->bake_hlod() != OK) { FAIL(what, ": bake_hlod() failed"); return; }
		GaussianSplatSceneDirector::WorldSubmission s;
		if (shown_first) {
			if (baked) { scene.flush(); } else { CHECK_MESSAGE(scene.finish_rebuild(), what); }
			if (!scene.submission(s)) { FAIL(what, ": no submission of the edit"); return; }
			CHECK_MESSAGE(drawn_splats(s.hlod_snapshot) == edited, what);
		}
		scale(Vector3(1, 2, 1));
		if (!scene.submission(s)) { FAIL(what, ": no submission while stretched"); return; }
		CHECK_MESSAGE((s.hlod_snapshot.is_null() && s.gaussian_data.is_null() && s.payload_source.is_null() && s.static_chunks.is_empty()), what, ": a stretched world is drawn");
		CHECK_MESSAGE(scene.node->get_edit_status() == Node::EDIT_STATUS_NOT_TRACKED, what);
		scale(Vector3(1, 1, 1));
		if (!scene.submission(s) || s.hlod_snapshot.is_null()) { FAIL(what, ": the world did not come back: ", s.hlod_reason); return; }
		CHECK_MESSAGE(s.hlod_snapshot->is_current(), what);
		CHECK_MESSAGE(drawn_splats(s.hlod_snapshot) == edited, what, ": the edit is lost");
		CHECK_MESSAGE(scene.node->get_edit_status() == Node::EDIT_STATUS_SHOWN, what);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] runtime edits: a busy render thread neither takes the world away after bake_hlod() nor costs a second copy") {
	using Node = GaussianSplatWorld3D;
	GaussianSplatSceneDirector::WorldSubmission s;
	{
		C2bScene scene(nullptr, 4, true);
		if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
		if (!scene.submission(s) || s.hlod_snapshot.is_null()) { FAIL("the baked world did not take the HLOD route: ", s.hlod_reason); return; }
		const Ref<GaussianSplatHlodRuntimeData> old_tree = s.hlod_snapshot;
		commit_colour(scene.world->get_gaussian_data(), 0, 1.0f);
		if (scene.world->bake_hlod() != OK) { FAIL("bake_hlod() failed"); return; }
		CHECK(scene.node->get_edit_status() == Node::EDIT_STATUS_UPDATING); // Baked, but nobody draws it yet.
		scene.director->test_fail_next_world_submission(ERR_BUSY);
		scene.flush();
		if (!scene.submission(s)) { FAIL("the old submission is gone"); return; }
		CHECK(s.hlod_snapshot == old_tree);
		CHECK(old_tree->is_current()); // The renderer draws nothing for one that is not.
		CHECK(scene.node->get_edit_status() == Node::EDIT_STATUS_UPDATING);
		CHECK(scene.node->is_hlod_outdated_for_testing());
		scene.node->set_max_splat_count(1000000);
		scene.flush();
		if (!scene.submission(s)) { FAIL("no submission after the busy one"); return; }
		CHECK(s.hlod_snapshot != old_tree);
		CHECK(drawn_splats(s.hlod_snapshot) == splats_of(scene.world->get_gaussian_data()));
		CHECK(scene.node->get_edit_status() == Node::EDIT_STATUS_SHOWN);
		CHECK_FALSE(scene.node->is_hlod_outdated_for_testing());
	}
	C2bScene scene(nullptr);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const Ref<GaussianData> data = scene.world->get_gaussian_data();
	commit_colour(data, 0, 0.5f);
	scene.director->test_fail_next_world_submission(ERR_BUSY);
	CHECK(scene.finish_rebuild());
	const Ref<GaussianSplatHlodRuntimeData> from_worker = scene.node->get_hlod_rebuild_snapshot_for_testing();
	if (from_worker.is_null()) { FAIL("the snapshot of the worker is lost after ERR_BUSY"); return; }
	CHECK(scene.node->get_edit_status() == Node::EDIT_STATUS_UPDATING);
	if (!scene.submission(s) || s.hlod_snapshot.is_null()) { FAIL("the old submission is gone"); return; }
	CHECK(s.hlod_snapshot != from_worker);
	CHECK(s.hlod_snapshot->is_current());
	scene.node->set_max_splat_count(1000000);
	scene.flush();
	if (!scene.submission(s)) { FAIL("no submission after the busy one"); return; }
	CHECK(s.hlod_snapshot == from_worker);
	CHECK(drawn_splats(s.hlod_snapshot) == splats_of(data));
	CHECK(scene.node->get_hlod_rebuild_snapshot_for_testing().is_null()); // It is not kept beside the submitted one.
	CHECK(scene.node->get_edit_status() == Node::EDIT_STATUS_SHOWN);
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] runtime edits: a new tree that is refused for good is FAILED, one that meets a busy renderer is not") {
	using Node = GaussianSplatWorld3D;
	for (const bool baked : { false, true }) {
		const String what = baked ? "baked world" : "automatic tree";
		C2bScene scene(nullptr, 4, baked);
		if (!scene.failure.is_empty()) { FAIL(what, ": ", scene.failure); return; }
		// Edits splat p_splat and submits the new tree, which the director answers with p_answer.
		const auto submit_edit = [&](int p_splat, Error p_answer) {
			commit_colour(scene.world->get_gaussian_data(), p_splat, 1.0f);
			if (baked && scene.world->bake_hlod() != OK) { return false; }
			scene.director->test_fail_next_world_submission(p_answer);
			if (baked) { scene.flush(); } else { scene.finish_rebuild(); }
			return scene.director->test_next_submission_error == OK; // It was asked.
		};
		// As the engine does it. After ERR_BUSY the director asks again in the messages after the signal.
		const auto frame = [&]() {
			RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
			scene.flush();
		};
		const Vector<String> before = splats_of(scene.world->get_gaussian_data());
		GaussianSplatSceneDirector::WorldSubmission s;
		if (!submit_edit(0, ERR_INVALID_PARAMETER)) { FAIL(what, ": the new tree was not submitted"); return; }
		CHECK_MESSAGE(scene.node->get_edit_status() == Node::EDIT_STATUS_UPDATING, what);
		for (int i = 0; i < 3; ++i) { frame(); }
		CHECK_MESSAGE(scene.node->get_edit_status() == Node::EDIT_STATUS_FAILED, what); // No wait is endless.
		CHECK_MESSAGE(scene.node->is_hlod_outdated_for_testing(), what);
		if (!scene.submission(s)) { FAIL(what, ": the old submission is gone"); return; }
		CHECK_MESSAGE(drawn_splats(s.hlod_snapshot) == before, what);
		// Tried again, it is admitted.
		scene.node->apply_world();
		if (!scene.submission(s)) { FAIL(what, ": no submission after apply_world()"); return; }
		CHECK_MESSAGE(drawn_splats(s.hlod_snapshot) == splats_of(scene.world->get_gaussian_data()), what);
		CHECK_MESSAGE(scene.node->get_edit_status() == Node::EDIT_STATUS_SHOWN, what);
		// A refused setting takes nothing back: the edits are shown.
		scene.director->test_fail_next_world_submission(ERR_INVALID_PARAMETER);
		scene.node->set_max_splat_count(1000000);
		scene.flush();
		CHECK_MESSAGE(scene.director->test_next_submission_error == OK, what); // It was asked.
		for (int i = 0; i < 3; ++i) { frame(); }
		CHECK_MESSAGE(scene.node->get_edit_status() == Node::EDIT_STATUS_SHOWN, what);
		// Refused, and then a new edit: that one is on its way.
		if (!submit_edit(1, ERR_INVALID_PARAMETER)) { FAIL(what, ": the second tree was not submitted"); return; }
		for (int i = 0; i < 3; ++i) { frame(); }
		CHECK_MESSAGE(scene.node->get_edit_status() == Node::EDIT_STATUS_FAILED, what);
		if (!submit_edit(2, ERR_BUSY)) { FAIL(what, ": the third tree was not submitted"); return; }
		CHECK_MESSAGE(scene.node->get_edit_status() == Node::EDIT_STATUS_UPDATING, what);
		RenderingServer::get_singleton()->emit_signal(SNAME("frame_pre_draw"));
		CHECK_MESSAGE(scene.node->get_edit_status() == Node::EDIT_STATUS_UPDATING, what);
		scene.flush(); // It is asked again here, by itself.
		CHECK_MESSAGE(scene.node->get_edit_status() == Node::EDIT_STATUS_SHOWN, what);
		if (!scene.submission(s)) { FAIL(what, ": no submission after the busy one"); return; }
		CHECK_MESSAGE(drawn_splats(s.hlod_snapshot) == splats_of(scene.world->get_gaussian_data()), what);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] runtime edits: a world that the node no longer has is not kept on the screen") {
	enum { REFUSED, BUSY_THEN_REFUSED, BUSY_THEN_NO_WORLD, BUSY_THEN_OUT_OF_TREE, KINDS };
	for (int kind = 0; kind < KINDS; ++kind) {
		C2bScene scene(nullptr, 4, true);
		if (!scene.failure.is_empty()) { FAIL("kind ", kind, ": ", scene.failure); return; }
		GaussianSplatSceneDirector::WorldSubmission s;
		if (!scene.submission(s) || s.hlod_snapshot.is_null()) { FAIL("kind ", kind, ": not on the HLOD route: ", s.hlod_reason); return; }
		const Ref<GaussianSplatHlodRuntimeData> old_tree = s.hlod_snapshot;
		if (kind != REFUSED) {
			commit_colour(scene.world->get_gaussian_data(), 0, 1.0f);
			if (scene.world->bake_hlod() != OK) { FAIL("kind ", kind, ": bake_hlod() failed"); return; }
			scene.director->test_fail_next_world_submission(ERR_BUSY);
			scene.flush();
			CHECK_MESSAGE(old_tree->is_current(), "kind ", kind); // The node still has this world.
		}
		if (kind == BUSY_THEN_NO_WORLD) {
			scene.node->set_world(Ref<GaussianSplatWorld>());
			CHECK_FALSE(scene.submission(s));
			continue;
		}
		if (kind == BUSY_THEN_OUT_OF_TREE) {
			scene.root->remove_child(scene.node);
			CHECK_FALSE(scene.submission(s));
			scene.root->add_child(scene.node); // C2bScene takes it out again.
			continue;
		}
		Ref<GaussianSplatWorld> other;
		other.instantiate();
		other->set_gaussian_data(wall_data(6));
		scene.director->test_fail_next_world_submission(ERR_INVALID_PARAMETER); // For good: nothing tries it again.
		scene.node->set_world(other);
		if (!scene.submission(s)) { FAIL("kind ", kind, ": the old submission is gone"); return; }
		CHECK_MESSAGE(s.hlod_snapshot == old_tree, "kind ", kind);
		if (kind == REFUSED) {
			CHECK(old_tree->is_current()); // As before: what was drawn stays while its world is as it was.
			if (scene.world->bake_hlod() != OK) { FAIL("the second bake_hlod() failed"); return; }
		}
		CHECK_FALSE_MESSAGE(old_tree->is_current(), "kind ", kind);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] runtime edits: what is not committed is not drawn, keeps the world on the HLOD route and is reported") {
	namespace edits = gs_hlod_runtime_edit_state;
	for (const bool baked : { false, true }) {
		const String what = baked ? "baked world" : "world without a tree";
		C2bScene scene(nullptr, 4, baked);
		if (!scene.failure.is_empty()) { FAIL(what, ": ", scene.failure); return; }
		GaussianSplatSceneDirector::WorldSubmission s;
		if (!scene.submission(s) || s.hlod_snapshot.is_null()) { FAIL(what, ": not on the HLOD route: ", s.hlod_reason); return; }
		const Ref<GaussianData> data = scene.world->get_gaussian_data();
		const Vector<String> before = splats_of(data);
		CHECK_MESSAGE(scene.node->get_hlod_auto_tree_world_for_testing().is_valid() != baked, what);
		const uint64_t builds = art::builds().load(), refusals = art::refusals().load();
		const int64_t worlds = edits::uncommitted.now.load();
		const uint64_t total = edits::uncommitted.total.load();
		data->set_runtime_color(0, Color(1.0f, 0.0f, 0.0f, 1.0f));
		data->set_runtime_opacity(1, 0.125f);
		CHECK_FALSE_MESSAGE(scene.finish_rebuild(), what);
		scene.node->set_max_splat_count(1000000); // Captures the snapshot again.
		if (!scene.submission(s)) { FAIL(what, ": no submission after the edit"); return; }
		CHECK_MESSAGE(s.hlod_reason.is_empty(), what, ": ", s.hlod_reason);
		CHECK_MESSAGE((s.hlod_snapshot.is_valid() && s.hlod_snapshot->is_current()), what);
		CHECK_MESSAGE(drawn_splats(s.hlod_snapshot) == before, what);
		CHECK_MESSAGE(art::builds().load() == builds, what);
		CHECK_MESSAGE(art::refusals().load() == refusals, what);
		CHECK_MESSAGE(scene.node->has_uncommitted_edits_for_testing(), what);
		CHECK_FALSE_MESSAGE(scene.node->is_hlod_outdated_for_testing(), what);
		CHECK_MESSAGE(edits::uncommitted.now.load() == worlds + 1, what);
		CHECK_MESSAGE(edits::uncommitted.total.load() == total + 1, what);
		if (baked) { // The file would lack the edits without a word.
			const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_uncommitted_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
			ERR_PRINT_OFF;
			const Error saved = scene.world->save_hlod_paged(path);
			ERR_PRINT_ON;
			CHECK(saved != OK);
			CHECK_FALSE(FileAccess::exists(path));
			if (FileAccess::exists(path)) { DirAccess::remove_absolute(path); }
		}
		data->revert_runtime_changes();
		scene.node->check_hlod_edits_for_testing();
		CHECK_FALSE_MESSAGE(scene.node->has_uncommitted_edits_for_testing(), what);
		CHECK_MESSAGE(edits::uncommitted.now.load() == worlds, what);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] runtime edits: a world with a baked tree is drawn as before the edit, reported, until bake_hlod()") {
	namespace edits = gs_hlod_runtime_edit_state;
	C2bScene scene(nullptr, 4, true);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	GaussianSplatSceneDirector::WorldSubmission s;
	if (!scene.submission(s) || s.hlod_snapshot.is_null()) { FAIL("the baked world did not take the HLOD route: ", s.hlod_reason); return; }
	const Ref<GaussianSplatHlodRuntimeData> old_tree = s.hlod_snapshot;
	const Ref<GaussianData> data = scene.world->get_gaussian_data();
	const Vector<String> before = splats_of(data);
	const int64_t worlds = edits::outdated.now.load();
	const uint64_t total = edits::outdated.total.load();
	commit_colour(data, 0, 1.0f);
	CHECK_FALSE(scene.world->is_hlod_payload_current());
	CHECK_FALSE(scene.finish_rebuild()); // Its tree is the user's.
	CHECK(old_tree->is_current());
	CHECK(scene.node->is_hlod_outdated_for_testing());
	scene.node->set_max_splat_count(1000000);
	if (!scene.submission(s)) { FAIL("no submission after the edit"); return; }
	CHECK_MESSAGE(s.hlod_snapshot == old_tree, s.hlod_reason);
	CHECK(s.hlod_reason.is_empty());
	CHECK(s.desired_residency_hint == GaussianSplatSceneDirector::SUBMISSION_RESIDENCY_HINT_RESIDENT);
	CHECK(drawn_splats(old_tree) == before);
	CHECK(edits::outdated.now.load() == worlds + 1);
	CHECK(edits::outdated.total.load() == total + 1);
	{
		// What is drawn is the state before the edit. It is never written into a file.
		const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_edited_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
		ERR_PRINT_OFF;
		const Error saved = scene.world->save_hlod_paged(path);
		ERR_PRINT_ON;
		CHECK(saved != OK);
		CHECK_FALSE(FileAccess::exists(path));
		if (FileAccess::exists(path)) { DirAccess::remove_absolute(path); }
	}
	if (scene.world->bake_hlod() != OK) { FAIL("bake_hlod() after the edit failed"); return; }
	{
		const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_edited_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
		CHECK(scene.world->save_hlod_paged(path) == OK);
		CHECK(FileAccess::exists(path));
		DirAccess::remove_absolute(path);
	}
	CHECK_FALSE(old_tree->is_current()); // A snapshot of a tree that was replaced.
	scene.flush();
	if (!scene.submission(s)) { FAIL("no submission after bake_hlod()"); return; }
	CHECK_MESSAGE((s.hlod_snapshot.is_valid() && s.hlod_snapshot != old_tree), s.hlod_reason);
	CHECK(drawn_splats(s.hlod_snapshot) == splats_of(data));
	CHECK_FALSE(scene.node->is_hlod_outdated_for_testing());
	CHECK(edits::outdated.now.load() == worlds);
	// Nothing that is drawn no longer counts.
	commit_colour(scene.world->get_gaussian_data(), 1, 1.0f);
	scene.node->check_hlod_edits_for_testing();
	CHECK(edits::outdated.now.load() == worlds + 1);
	scene.node->clear_world();
	CHECK(edits::outdated.now.load() == worlds);
}

} // namespace TestHlodResidentAutoTree

// #1582 / centre snap: unquantized, off-centre float centres, as a scan has them.
namespace TestHlodResidentAutoTreeSnap {
namespace art = gs_hlod_resident_auto_tree;

static Ref<GaussianData> float_scan_data(uint32_t p_count, uint32_t p_seed) {
	Ref<GaussianData> data;
	data.instantiate();
	LocalVector<Gaussian> splats;
	splats.resize(p_count);
	uint32_t state = p_seed;
	auto next = [&state]() {
		state = state * 1664525u + 1013904223u;
		return float(state >> 8) / float(1u << 24);
	};
	for (uint32_t i = 0; i < p_count; ++i) {
		// Full-precision floats in [-24, 24) m; a third of them close to a world axis plane, at magnitudes from 1 m down to
		// about 15 um, as the centres of a scan around the origin (their float ulp is far finer than a metre cell's).
		const float near_plane = (next() < 0.5f ? -1.0f : 1.0f) * std::exp2(-16.0f * next());
		const float x = (i % 3u) == 0u ? near_plane : next() * 48.0f - 24.0f;
		const float y = next() * 6.0f - 3.0f;
		const float z = next() * 48.0f - 24.0f;
		// Off-centre, as a scan is: the tree's lattice then anchors at a non-dyadic origin (choose_root_cell()), so a cell
		// centre is not a short binary fraction and the float cell-relative form of these centres is not exact.
		splats[i].position = Vector3(x, y, z) + Vector3(37.123457f, -11.765432f, 5.432101f);
		const float s = 0.02f + next() * 0.08f;
		splats[i].scale = Vector3(s, s, s);
		splats[i].rotation = Quaternion();
		splats[i].opacity = 0.3f + next() * 0.6f;
		splats[i].sh_dc = Color(next(), next(), next(), 1.0f);
	}
	LocalVector<Vector3> sh;
	data->set_gaussian_payload(splats, sh, 0u, 0u, false, false);
	return data;
}

// #1737: the automatic low-pass compensation leaves out a world with merged levels, leaves included, and only it.
TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] low-pass compensation: a world row follows its merged levels, the mode and a replaced payload; a scan beside it keeps its own flag") {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	if (!ps) { FAIL("ProjectSettings required"); return; }
	const StringName key("rendering/gaussian_splatting/rasterization/antialiasing_compensation");
	struct RestoreSetting {
		ProjectSettings *ps;
		StringName key;
		Variant saved;
		~RestoreSetting() { ps->set_setting(key, saved); }
	} restore{ ps, key, ps->get_setting(key) };
	ps->set_setting(key, false); // As an old project file stores the default.
	const uint32_t small = 4u, large = gs_hlod::kMaxNodeSplats + 1u; // One leaf; leaves under a merged parent.

	TestHlodResidentAutoTree::C2bScene scene(nullptr, large);
	if (!scene.failure.is_empty()) { FAIL(scene.failure); return; }
	const RID scenario = scene.root->get_world_3d()->get_scenario();
	Node3D *scan = memnew(Node3D);
	scene.root->add_child(scan);
	scene.director->register_instance(scan->get_instance_id(), TestHlodAutoRoute::node_asset(), Transform3D(Basis(), Vector3(0, 0, -6)), 1.0f, 0.0f,
			GS_INSTANCE_FLAG_ANTIALIASED);
	GaussianSplatSceneDirector::WorldSubmission s;
	// The flag of the world's row and of the scan's, from the rows the HLOD route uploads. -1: no such row.
	auto flags = [&](int &r_world, int &r_scan) {
		LocalVector<InstanceDataGPU> rows;
		LocalVector<InstanceGradingGPU> grading;
		LocalVector<uint64_t> asset_ids, keys;
		scene.director->test_build_hlod_instance_rows_for_scenario(scenario, rows, grading, asset_ids, keys);
		r_world = rows.size() == 2 ? int((rows[0].ids[1] & GS_INSTANCE_FLAG_ANTIALIASED) != 0u) : -1;
		if (rows.is_empty()) { // A world that is not drawn: the route draws the objects alone, behind an empty first row.
			scene.director->test_build_hlod_instance_rows_for_scenario(scenario, rows, grading, asset_ids, keys, true);
		}
		r_scan = rows.size() == 2 ? int((rows[1].ids[1] & GS_INSTANCE_FLAG_ANTIALIASED) != 0u) : -1;
	};
	auto expect = [&](const String &p_what, bool p_snapshot, bool p_merged, bool p_drawn = true) {
		int world_flag = -1, scan_flag = -1;
		if (!scene.submission(s)) { FAIL(p_what, ": no submission"); return; }
		CHECK_MESSAGE(s.hlod_snapshot.is_valid() == p_snapshot, p_what);
		CHECK_MESSAGE(s.has_merged_levels == p_merged, p_what);
		flags(world_flag, scan_flag);
		CHECK_MESSAGE(world_flag == (p_drawn ? int(!p_merged) : -1), p_what);
		CHECK_MESSAGE(scan_flag == 1, p_what);
	};
	expect("merged world", true, true);
	// The project modes reach the world row whatever its levels.
	int world_flag = -1, scan_flag = -1;
	ps->set_setting(key, true);
	flags(world_flag, scan_flag);
	CHECK(world_flag == 1);
	ps->set_setting(key, 2);
	flags(world_flag, scan_flag);
	CHECK(world_flag == 0);
	ps->set_setting(key, false);

	// An edit of the shown world gives it a new automatic tree with the same levels: no brightness jump.
	auto edit = [&](float p_opacity) {
		const Ref<GaussianData> data = scene.world->get_gaussian_data();
		Gaussian g = data->get_gaussian(0);
		g.opacity = p_opacity;
		data->set_gaussian(0, g);
		scene.finish_rebuild();
	};
	edit(0.25f);
	expect("merged world, edited", true, true);
	scene.node->apply_world();
	expect("merged world, applied again", true, true);
	// A demotion keeps it as well.
	s.hlod_demotion_callback.call("unsupported_view_or_material");
	expect("merged world, demoted", false, true);
	auto scale = [&](const Vector3 &p_scale) {
		scene.node->set_scale(p_scale);
		SceneTree::get_singleton()->flush_transform_notifications(); // As the next frame does.
		scene.flush();
	};
	// A ray through the wall: true if the world leaves the answer open.
	auto open = [&]() {
		Ref<GaussianSplatRayQueryParameters3D> ray;
		ray.instantiate();
		ray->set_from(Vector3(0.125f, 0.125f, 2.0f));
		ray->set_to(Vector3(0.125f, 0.125f, -10.0f));
		Ref<GaussianSplatRayQueryResult3D> result;
		result.instantiate();
		scene.director->intersect_ray(scene.root->get_world_3d(), ray, result);
		return result->is_partial();
	};
	// So does a stretch the route cannot place, there and back; applied while stretched, the world is decided anew. While
	// stretched it is not drawn: no row of its own, and the scan beside it stays.
	scene.node->apply_world();
	scale(Vector3(1, 2, 1));
	expect("merged world, stretched", false, true, false);
	CHECK_FALSE_MESSAGE(open(), "a script that waits for the complete answer of a ray would wait for ever for a world that is not drawn");
	scene.node->set_scale(Vector3(1, 1, 1));
	CHECK_MESSAGE(open(), "the world comes back with the next frame");
	scale(Vector3(1, 1, 1));
	expect("merged world, placed again", true, true);
	scale(Vector3(1, 2, 1));
	scene.node->apply_world();
	expect("merged world, applied while stretched", false, false, false);
	scale(Vector3(1, 1, 1));
	expect("merged world, applied and placed again", true, true);
	// A payload replaced while stretched is not the one the kept answer was about.
	scale(Vector3(1, 2, 1));
	scene.world->set_gaussian_data(TestHlodAutoRoute::wall_data(large));
	scene.flush();
	expect("merged world, replaced while stretched", false, false, false);
	scale(Vector3(1, 1, 1));
	// Nor is one replaced while demoted, whether the new one has merged levels or not.
	scene.node->apply_world();
	expect("merged world, before the second demotion", true, true);
	s.hlod_demotion_callback.call("unsupported_view_or_material");
	expect("merged world, demoted again", false, true);
	scene.world->set_gaussian_data(TestHlodAutoRoute::wall_data(large));
	scene.flush();
	expect("demoted world, replaced by a scan without levels", false, false);
	edit(0.25f);
	expect("demoted world without levels, edited", false, false);
	{
		const Ref<GaussianSplatWorld> levels = memnew(GaussianSplatWorld);
		levels->set_gaussian_data(TestHlodAutoRoute::wall_data(large));
		CHECK(levels->bake_hlod() == OK);
		GaussianSplatHlodTree tree = levels->get_hlod_tree();
		scene.world->set_gaussian_data(levels->get_gaussian_data());
		scene.world->set_hlod_tree(std::move(tree));
		scene.flush();
		expect("demoted world, replaced by one with merged levels", false, true);
	}
	// A replaced payload is decided anew, in both directions.
	scene.node->apply_world();
	scene.world->set_gaussian_data(TestHlodAutoRoute::wall_data(small));
	scene.flush();
	expect("single-leaf world", true, false);
	edit(0.25f);
	expect("single-leaf world, edited", true, false);
	scene.node->apply_world();
	scene.world->set_gaussian_data(TestHlodAutoRoute::wall_data(large));
	scene.flush();
	expect("merged world again", true, true);
	// A streamed file can bring a tree along that the HLOD route does not take: its levels decide all the same.
	// A paged world has no payload object until a demotion loads it: its own tree decides before and after.
	{
		String path;
		Ref<GaussianSplatWorld> paged = TestHlodAutoRoute::load_world(TestHlodAutoRoute::Tree::PAGED, path, false, large);
		if (paged.is_null()) { FAIL("no paged world"); return; }
		scene.node->set_world(paged);
		scene.node->apply_world();
		expect("paged world", true, true);
		CHECK(paged->get_gaussian_data().is_null());
		s.hlod_demotion_callback.call("unsupported_view_or_material");
		expect("paged world, demoted", false, true);
		CHECK(paged->get_gaussian_data().is_valid());
		paged->set_gaussian_data(TestHlodAutoRoute::wall_data(large));
		scene.flush();
		expect("paged world, demoted and replaced by a scan without levels", false, false);
		s = GaussianSplatSceneDirector::WorldSubmission();
		scene.node->set_world(scene.world);
		paged.unref();
		DirAccess::remove_absolute(path);
	}
	for (uint32_t splats : { small, large }) {
		String path;
		Ref<GaussianSplatWorld> streamed = TestHlodAutoRoute::load_world(TestHlodAutoRoute::Tree::FILE_BACKED, path, false, splats);
		if (streamed.is_null()) { FAIL("no streamed world with a tree"); return; }
		scene.node->set_world(streamed);
		scene.node->apply_world();
		expect(splats == small ? "streamed world, single-leaf tree" : "streamed world, merged tree", false, splats == large);
		s = GaussianSplatSceneDirector::WorldSubmission();
		scene.node->set_world(scene.world);
		streamed.unref();
		DirAccess::remove_absolute(path);
	}

	s = GaussianSplatSceneDirector::WorldSubmission();
	scene.director->unregister_instance(scan->get_instance_id());
	scene.root->remove_child(scan);
	memdelete(scan);

	// A leaf alone and no tree at all are not merged, any level above a leaf is; another world starts fresh.
	GaussianSplatHlodTree none, leaf, merged, selected;
	leaf.nodes.push_back(GaussianSplatHlodNode());
	for (GaussianSplatHlodTree *tree : { &merged, &selected }) {
		tree->nodes.push_back(GaussianSplatHlodNode());
		tree->nodes.push_back(GaussianSplatHlodNode());
		tree->nodes[1].flags = tree == &merged ? gs_hlod::NODE_KIND_MERGED : gs_hlod::NODE_KIND_SELECTED;
	}
	CHECK_FALSE(gs_low_pass::has_merged_levels(none));
	CHECK_FALSE(gs_low_pass::has_merged_levels(leaf));
	CHECK(gs_low_pass::has_merged_levels(selected));
	gs_low_pass::WorldAnswer answer;
	const ObjectID a = scene.world->get_instance_id(), b = scene.node->get_instance_id();
	CHECK(answer.resolve(a, a, merged));
	CHECK(answer.resolve(a, a, none)); // The same payload lost its tree: kept.
	CHECK_FALSE(answer.resolve(a, b, none)); // Another payload.
	CHECK(answer.resolve(a, b, merged)); // Merged levels always count.
	CHECK_FALSE(answer.resolve(b, b, none)); // Another world.
	CHECK(answer.resolve(b, ObjectID(), merged));
	CHECK_FALSE(answer.resolve(b, ObjectID(), none)); // No payload object: nothing to recognise.
	CHECK(GaussianSplatSceneDirector::WorldSubmission().has_merged_levels); // A submitter that does not say: left out.
}

TEST_CASE("[GaussianSplatting][HLOD] resident auto tree (one-route PR-6, #1582): float centres are snapped to the route's form, under 1 ulp, deterministically") {
	Ref<GaussianSplatWorld> source;
	source.instantiate();
	const Ref<GaussianData> data = float_scan_data(30000u, 11u);
	source->set_gaussian_data(data);
	const uint64_t revision = data->get_content_revision();
	// Without the snap: the bake's own centres, which the route's snapshot refuses.
	art::BuildOptions raw;
	raw.snap_centres = false;
	const art::Build unsnapped = art::build(source, art::Budget(), raw);
	if (unsnapped.world.is_null()) { FAIL("the unsnapped bake was refused: ", unsnapped.detail); return; }
	{
		Ref<GaussianSplatHlodRuntimeData> snapshot;
		String reason;
		CHECK(unsnapped.world->capture_hlod_runtime_snapshot(snapshot, reason) != OK);
		CHECK_MESSAGE(reason == String("hlod_center_reconstruction_not_exact"), reason);
	}
	// With the snap: admitted.
	const art::Build first = art::build(source, art::Budget());
	const art::Build second = art::build(source, art::Budget());
	if (first.world.is_null() || second.world.is_null()) { FAIL("the snapped bake was refused: ", first.detail, " / ", second.detail); return; }
	CHECK(first.snapped_splats > 0u);
	CHECK(first.max_snap_ulps <= 1.0);
	{
		Ref<GaussianSplatHlodRuntimeData> snapshot;
		String reason;
		CHECK_MESSAGE(first.world->capture_hlod_runtime_snapshot(snapshot, reason) == OK, reason);
		String validation;
		CHECK_MESSAGE(gs_hlod_validate_tree(first.world->get_hlod_tree(), &validation), validation);
	}
	// Deterministic: byte-equal across two bakes.
	const String repeat = TestHlodResidentAutoTree::compare_worlds(first.world, second.world);
	CHECK_MESSAGE(repeat.is_empty(), repeat);
	// The move, measured independently of build(): the same topology and leaf order as the unsnapped bake (the bake snaps
	// before it derives bounds, so bounds and interiors follow the snapped centres), every leaf centre within 1 ulp of its
	// cell-relative float position, and exactly what both of the route's reconstructions give back.
	const GaussianSplatHlodTree &tree = unsnapped.world->get_hlod_tree();
	const GaussianSplatHlodTree &snapped_tree = first.world->get_hlod_tree();
	if (tree.nodes.size() != snapped_tree.nodes.size()) { FAIL("the snap changed the topology"); return; }
	for (uint32_t i = 0; i < tree.nodes.size(); ++i) {
		const GaussianSplatHlodNode &a = tree.nodes[i];
		const GaussianSplatHlodNode &b = snapped_tree.nodes[i];
		CHECK((a.cell.ix == b.cell.ix && a.cell.iy == b.cell.iy && a.cell.iz == b.cell.iz && a.cell.e == b.cell.e &&
				a.parent == b.parent && a.first_child == b.first_child && a.child_count == b.child_count &&
				a.payload_first == b.payload_first && a.payload_count == b.payload_count && a.flags == b.flags));
	}
	CHECK(tree.interior_gaussians.size() == snapped_tree.interior_gaussians.size());
	const Gaussian *before = unsnapped.world->get_gaussian_data()->get_gaussians();
	const Gaussian *after = first.world->get_gaussian_data()->get_gaussians();
	double max_ulps = 0.0;
	uint64_t moved = 0, inexact_after = 0, other_fields_changed = 0;
	for (uint32_t i = 0; i < tree.nodes.size(); ++i) {
		const GaussianSplatHlodNode &node = tree.nodes[i];
		if (node.child_count != 0u) { continue; }
		double c[3];
		tree.node_cell_center(node, c);
		for (uint32_t j = 0; j < node.payload_count; ++j) {
			const Gaussian &b = before[node.payload_first + j];
			const Gaussian &a = after[node.payload_first + j];
			bool any = false;
			for (int axis = 0; axis < 3; ++axis) {
				const float rel = float(double(b.position[axis]) - c[axis]);
				const double ulp = double(std::nextafter(std::fabs(rel), INFINITY)) - double(std::fabs(rel));
				const double d = std::fabs(double(a.position[axis]) - double(b.position[axis]));
				max_ulps = MAX(max_ulps, d / ulp);
				any = any || d != 0.0;
				const float rel_after = float(double(a.position[axis]) - c[axis]);
				if (float(float(c[axis]) + rel_after) != a.position[axis]) { ++inexact_after; } // the resident snapshot's rule
				if (float(double(rel_after) + c[axis]) != a.position[axis]) { ++inexact_after; } // the V4 package's rule
			}
			moved += any ? 1u : 0u;
			Gaussian a_pos_free = a, b_pos_free = b;
			a_pos_free.position = Vector3();
			b_pos_free.position = Vector3();
			if (std::memcmp(&a_pos_free, &b_pos_free, sizeof(Gaussian)) != 0) { ++other_fields_changed; }
		}
	}
	CHECK(moved == first.snapped_splats);
	CHECK(moved > 0u);
	CHECK_MESSAGE(max_ulps <= 1.0, "max move ", max_ulps, " ulp");
	CHECK(max_ulps == doctest::Approx(first.max_snap_ulps));
	CHECK(inexact_after == 0u);
	CHECK(other_fields_changed == 0u);
	MESSAGE("snapped ", moved, " of 30000 centres, max ", max_ulps, " ulp of the cell-relative float form");
	// The source is untouched.
	CHECK_FALSE(source->has_hlod_tree());
	CHECK(source->get_gaussian_data() == data);
	CHECK(data->get_content_revision() == revision);
}

TEST_CASE("[GaussianSplatting][HLOD][SceneDirector][SceneTree] resident auto tree (one-route PR-6, #1582): a float-centred world takes the HLOD route only with the snap") {
	for (bool snap : { true, false }) {
		art::BuildOptions options;
		options.snap_centres = snap;
		art::set_options_override_for_test(&options);
		const uint64_t refusals_before = art::refusals().load();
		TestHlodResidentAutoTree::C2bScene scene(nullptr);
		if (!scene.failure.is_empty()) { art::set_options_override_for_test(nullptr); FAIL(scene.failure); return; }
		scene.world->set_gaussian_data(float_scan_data(20000u, 5u));
		scene.flush();
		GaussianSplatSceneDirector::WorldSubmission s;
		const bool submitted = scene.submission(s);
		art::set_options_override_for_test(nullptr);
		if (!submitted) { FAIL("no submission"); return; }
		if (snap) {
			CHECK_MESSAGE(s.hlod_snapshot.is_valid(), s.hlod_reason);
			CHECK(s.hlod_reason.is_empty());
			CHECK(art::refusals().load() == refusals_before);
		} else {
			CHECK(s.hlod_snapshot.is_null());
			CHECK(s.hlod_reason == String("hlod_auto_tree_snapshot_refused"));
			CHECK(art::refusals().load() == refusals_before + 1);
		}
	}
}

// #1582: an explicitly baked world (bake_hlod(), as the importer and scripts bake) and the paged V4 package saved from it
// take the HLOD route with unquantized float centres. Before the bake snapped its leaf centres the resident snapshot
// refused them (hlod_center_reconstruction_not_exact), and save_hlod_paged() refused through that snapshot.
TEST_CASE("[GaussianSplatting][HLOD] #1582: a baked and a paged float-centred world take the HLOD route (bake-time centre snap)") {
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(float_scan_data(30000u, 11u));
	if (world->bake_hlod() != OK || !world->has_hlod_tree()) { FAIL("bake_hlod() failed"); return; }
	{
		Ref<GaussianSplatHlodRuntimeData> snapshot;
		String reason;
		CHECK_MESSAGE(world->capture_hlod_runtime_snapshot(snapshot, reason) == OK, "resident baked snapshot: ", reason);
		CHECK_MESSAGE(reason.is_empty(), reason);
	}
	// The paged V4 package from the same bake: written (its writer applies the same reconstruction rule), loaded, and its
	// paged snapshot admitted.
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_1582_paged_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	const Error saved = world->save_hlod_paged(path);
	CHECK_MESSAGE(saved == OK, "save_hlod_paged() returned ", int(saved));
	if (saved == OK) {
		Error err = ERR_BUG;
		ResourceFormatLoaderGaussianSplatWorld loader;
		Ref<GaussianSplatWorld> loaded = loader.load(path, "", &err);
		CHECK(err == OK);
		if (loaded.is_valid() && loaded->has_hlod_paged_source()) {
			Ref<GaussianSplatHlodRuntimeData> snapshot;
			String reason;
			CHECK_MESSAGE(loaded->capture_hlod_runtime_snapshot(snapshot, reason) == OK, "paged snapshot: ", reason);
			CHECK((snapshot.is_valid() && snapshot->is_paged()));
		} else {
			FAIL("the paged package did not load as a paged HLOD world");
		}
		loaded.unref();
	}
	DirAccess::remove_absolute(path);
}

// #1582, the negative control and the move: the same bake with the test-only snap switch off is the behaviour before the
// fix (the resident snapshot refuses, and save_hlod_paged() refuses through it); with it on, every leaf centre moved by at
// most 1 ulp of its cell-relative float form, measured here independently of the bake, and nothing else changed.
TEST_CASE("[GaussianSplatting][HLOD] #1582: bake_hlod() snaps leaf centres under 1 ulp; the snap switched off (tests only) is refused as before") {
	const Ref<GaussianData> data = float_scan_data(30000u, 23u);
	Ref<GaussianSplatWorld> raw_world;
	raw_world.instantiate();
	raw_world->set_gaussian_data(data);
	gs_hlod::set_leaf_centre_snap_enabled_for_test(false);
	const Error raw_baked = raw_world->bake_hlod();
	gs_hlod::set_leaf_centre_snap_enabled_for_test(true);
	if (raw_baked != OK) { FAIL("the unsnapped bake failed"); return; }
	CHECK(raw_world->get_hlod_bake_centre_snap().snapped_leaf_splats == 0u);
	{
		Ref<GaussianSplatHlodRuntimeData> snapshot;
		String reason;
		CHECK(raw_world->capture_hlod_runtime_snapshot(snapshot, reason) != OK);
		CHECK_MESSAGE(reason == String("hlod_center_reconstruction_not_exact"), reason);
		const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_1582_raw_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
		ERR_PRINT_OFF;
		CHECK(raw_world->save_hlod_paged(path) != OK);
		ERR_PRINT_ON;
		DirAccess::remove_absolute(path);
	}
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(data);
	if (world->bake_hlod() != OK) { FAIL("the snapped bake failed"); return; }
	const GaussianSplatWorld::HlodBakeCentreSnap snap = world->get_hlod_bake_centre_snap();
	CHECK(snap.snapped_leaf_splats > 0u);
	CHECK(snap.unsnapped_leaf_splats == 0u);
	{
		Ref<GaussianSplatHlodRuntimeData> snapshot;
		String reason;
		CHECK_MESSAGE(world->capture_hlod_runtime_snapshot(snapshot, reason) == OK, reason);
		String validation;
		CHECK_MESSAGE(gs_hlod_validate_tree(world->get_hlod_tree(), &validation), validation);
	}
	// Independent measurement: same leaf order (the snap runs after the partition), so leaf i of both bakes is one splat.
	const GaussianSplatHlodTree &tree = raw_world->get_hlod_tree();
	const GaussianSplatHlodTree &snapped_tree = world->get_hlod_tree();
	if (tree.nodes.size() != snapped_tree.nodes.size() || tree.leaf_splat_count != snapped_tree.leaf_splat_count) {
		FAIL("the snap changed the topology");
		return;
	}
	const Gaussian *before = raw_world->get_gaussian_data()->get_gaussians();
	const Gaussian *after = world->get_gaussian_data()->get_gaussians();
	double max_ulps = 0.0;
	uint64_t moved = 0, inexact_before = 0, inexact_after = 0, other_fields_changed = 0;
	for (uint32_t i = 0; i < tree.nodes.size(); ++i) {
		const GaussianSplatHlodNode &node = tree.nodes[i];
		const GaussianSplatHlodNode &snapped_node = snapped_tree.nodes[i];
		if (node.child_count != 0u) { continue; }
		if (snapped_node.payload_first != node.payload_first || snapped_node.payload_count != node.payload_count) {
			FAIL("leaf ", i, " moved in the payload");
			return;
		}
		double c[3];
		tree.node_cell_center(node, c);
		for (uint32_t j = 0; j < node.payload_count; ++j) {
			const Gaussian &b = before[node.payload_first + j];
			const Gaussian &a = after[node.payload_first + j];
			bool any = false;
			for (int axis = 0; axis < 3; ++axis) {
				const float rel = float(double(b.position[axis]) - c[axis]);
				const double ulp = double(std::nextafter(std::fabs(rel), INFINITY)) - double(std::fabs(rel));
				const double d = std::fabs(double(a.position[axis]) - double(b.position[axis]));
				max_ulps = MAX(max_ulps, d / ulp);
				any = any || d != 0.0;
				if (float(float(c[axis]) + rel) != b.position[axis]) { ++inexact_before; }
				const float rel_after = float(double(a.position[axis]) - c[axis]);
				if (float(float(c[axis]) + rel_after) != a.position[axis]) { ++inexact_after; } // the resident snapshot's rule
				if (float(double(rel_after) + c[axis]) != a.position[axis]) { ++inexact_after; } // the V4 package's rule
			}
			moved += any ? 1u : 0u;
			Gaussian a_pos_free = a, b_pos_free = b;
			a_pos_free.position = Vector3();
			b_pos_free.position = Vector3();
			if (std::memcmp(&a_pos_free, &b_pos_free, sizeof(Gaussian)) != 0) { ++other_fields_changed; }
		}
	}
	CHECK(inexact_before > 0u); // fixture proof: without inexact centres this case tests nothing
	CHECK(moved == snap.snapped_leaf_splats);
	CHECK_MESSAGE(max_ulps <= 1.0, "max move ", max_ulps, " ulp");
	CHECK(max_ulps == doctest::Approx(snap.max_snap_ulps));
	CHECK(inexact_after == 0u);
	CHECK(other_fields_changed == 0u);
	MESSAGE("bake_hlod(): snapped ", moved, " of 30000 centres (", inexact_before, " inexact axes before), max ", max_ulps, " ulp");
}

} // namespace TestHlodResidentAutoTreeSnap
