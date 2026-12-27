extern "C" int test_hlod_paged_package_cpp_force_link() { return 0; }
#include "gs_import_outcome.h"
#include "test_macros.h"
#include "gs_test_pump.h"
#include "../core/gaussian_splat_hlod_runtime_data.h"
#include "../core/gaussian_splat_world.h"
#include "../core/gs_vector_alloc.h"
#include "../io/gaussian_splat_world_format.h"
#include "../io/gaussian_splat_world_io.h"
#include "../io/gaussian_splat_world_paged.h"
#include "../io/resource_importer_gsplatworld.h"
#include "../io/gsq/gsq_codec.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/hlod_node_pack.h"
#include "../renderer/hlod_node_streamer.h"
#include "core/crypto/crypto_core.h"
#include "core/error/error_macros.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_saver.h"
#include "core/io/file_access_pack.h"
#include "core/os/os.h"
#include "core/os/time.h"

#include <cstdio>
#include <string>
#include <vector>

// ADR 14.4, package E1: the V4 paged package. CPU only. These tests drive the real writer, the real strict reader and
// the real node streamer jobs; the file bytes are corrupted by hand (and re-sealed where a hash would otherwise be the
// only thing that notices) so that every refusal is shown to come from the named rule.
namespace TestHlodPagedPackage {
// Neither REQUIRE nor CHECK aborts in this build (DOCTEST_CONFIG_NO_EXCEPTIONS): a failed requirement must leave the test
// before the next line dereferences what it was guarding.
#define GS_NEED(cond) 	do { 		if (!(cond)) { 			FAIL("requirement failed: ", #cond); 			return; 		} 	} while (0)

using namespace gs_world_paged;

// Every path temp_path() hands out lives in the OS temp dir (hard-coded /tmp on Linux). Most tests here leave early
// through GS_NEED, so removal at the end of a test body would leak on exactly the failing runs. The registry removes
// every handed-out path (the importer outputs are the same `<base>.gsplatworld` names) when the test binary exits.
// Plain C++ only: it runs during static destruction, after the engine has shut down.
struct TempPathRegistry {
	std::vector<std::string> paths;
	~TempPathRegistry() {
		for (const std::string &path : paths) {
			std::remove(path.c_str());
		}
	}
};

static TempPathRegistry &temp_path_registry() {
	static TempPathRegistry registry;
	return registry;
}

static String temp_path(const String &p_prefix) {
	static int serial = 0;
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_v4_%s_%d_%d.gsplatworld", p_prefix, ++serial, int64_t(OS::get_singleton()->get_ticks_usec())));
	temp_path_registry().paths.push_back(std::string(path.utf8().get_data()));
	return path;
}

// A baked world with several leaves (more than one 16,384 splat node). Dyadic positions and scales keep every cell
// centre reconstruction exact. `p_high_order` > 0 adds SH coefficients; `p_seed` changes the content, not the layout.
static Ref<GaussianSplatWorld> make_world(uint32_t p_count, uint32_t p_high_order, float p_seed = 0.0f) {
	Ref<GaussianData> data;
	data.instantiate();
	LocalVector<Gaussian> gaussians;
	gaussians.resize(p_count);
	for (uint32_t i = 0; i < p_count; ++i) {
		Gaussian &g = gaussians[i];
		g.position = Vector3(float(i % 40) * 0.5f, float((i / 40) % 40) * 0.5f, float(i / 1600) * 0.5f);
		g.scale = Vector3(0.03125f, 0.0625f + float(i % 3) * 0.03125f, 0.125f);
		g.opacity = 0.5f + p_seed * 0.25f;
		g.sh_dc = Color(0.25f + float(i % 4) * 0.125f, 0.5f, 0.75f, 1.0f);
		g.sh_1[0] = Vector3(0.125f, float(i % 5) * 0.0625f, 0.0f);
	}
	LocalVector<Vector3> sh;
	sh.resize(size_t(p_count) * p_high_order);
	for (uint32_t i = 0; i < sh.size(); ++i) {
		sh[i] = Vector3(float(i % 7) * 0.0078125f, 0.0625f, -0.015625f);
	}
	data->set_gaussian_payload(gaussians, sh, p_high_order > 0 ? 3u : 0u, p_high_order, false, false);
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(data);
	Dictionary metadata;
	metadata["source"] = "paged_test";
	metadata["version"] = 7;
	world->set_metadata(metadata);
	return world;
}

struct Fixture {
	Ref<GaussianSplatWorld> world;
	String path;
	Ref<GaussianSplatHlodRuntimeData> resident; // The resident snapshot the paged one must match.
	bool ok = false;
};

static bool build_fixture(Fixture &r_fx, uint32_t p_count = 20000, uint32_t p_high_order = 0, float p_seed = 0.0f, const char *p_tag = "base") {
	r_fx.world = make_world(p_count, p_high_order, p_seed);
	if (r_fx.world->bake_hlod() != OK) {
		FAIL("synthetic world bake failed");
		return false;
	}
	if (r_fx.world->get_hlod_tree().nodes.size() < 2) {
		FAIL("the fixture must have more than one node");
		return false;
	}
	String reason;
	if (r_fx.world->capture_hlod_runtime_snapshot(r_fx.resident, reason) != OK) {
		FAIL("resident snapshot failed: ", reason.utf8().get_data());
		return false;
	}
	r_fx.path = temp_path(p_tag);
	if (r_fx.world->save_hlod_paged(r_fx.path) != OK) {
		FAIL("save_hlod_paged failed");
		return false;
	}
	r_fx.ok = true;
	return true;
}

static Error open_source(const String &p_path, Ref<GaussianSplatHlodPagedSource> &r_source, String &r_reason, GaussianSplatHlodTree *r_tree = nullptr) {
	r_source.instantiate();
	GaussianSplatHlodTree tree;
	Dictionary metadata;
	const Error err = r_source->open(p_path, r_tree ? *r_tree : tree, metadata, r_reason);
	return err;
}

static Vector<uint8_t> read_all(const String &p_path) {
	return FileAccess::get_file_as_bytes(p_path);
}

static void write_all(const String &p_path, const Vector<uint8_t> &p_bytes) {
	Ref<FileAccess> f = FileAccess::open(p_path, FileAccess::WRITE);
	GS_NEED(f.is_valid());
	f->store_buffer(p_bytes.ptr(), p_bytes.size());
}

static uint32_t rd32(const Vector<uint8_t> &p_f, uint64_t p_at) { uint32_t v; memcpy(&v, p_f.ptr() + p_at, 4); return v; }
static uint64_t rd64(const Vector<uint8_t> &p_f, uint64_t p_at) { uint64_t v; memcpy(&v, p_f.ptr() + p_at, 8); return v; }
static void wr32(Vector<uint8_t> &p_f, uint64_t p_at, uint32_t p_v) { memcpy(p_f.ptrw() + p_at, &p_v, 4); }
static void wr64(Vector<uint8_t> &p_f, uint64_t p_at, uint64_t p_v) { memcpy(p_f.ptrw() + p_at, &p_v, 8); }
static void wrf64(Vector<uint8_t> &p_f, uint64_t p_at, double p_v) { memcpy(p_f.ptrw() + p_at, &p_v, 8); }

static void sha(const uint8_t *p_data, size_t p_size, uint8_t *r_out) {
	CryptoCore::SHA256Context ctx;
	ctx.start();
	if (p_size) { ctx.update(p_data, p_size); }
	ctx.finish(r_out);
}

// Recomputes the index page digests, the whole-index digest and the header digest, so a semantic corruption made on
// purpose is not caught by a hash first. Byte offsets are the documented V4 layout.
static void reseal(Vector<uint8_t> &r_f) {
	const uint32_t node_count = rd32(r_f, 40);
	const uint64_t pages = rd64(r_f, 120);
	Vector<uint8_t> digests;
	digests.resize(int64_t(pages * 32));
	for (uint64_t p = 0; p < pages; ++p) {
		const uint64_t base = rd64(r_f, 112) + p * kIndexPageBytes;
		const uint32_t in_page = rd32(r_f, base + 12);
		(void)node_count;
		sha(r_f.ptr() + base + kIndexPageHeaderBytes, size_t(in_page) * kIndexRecordBytes, r_f.ptrw() + base + 32);
		memcpy(digests.ptrw() + p * 32, r_f.ptr() + base + 32, 32);
	}
	sha(digests.ptr(), digests.size(), r_f.ptrw() + 176);
	sha(r_f.ptr(), kHeaderBytes - 32, r_f.ptrw() + kHeaderBytes - 32);
}

static uint64_t index_record_at(const Vector<uint8_t> &p_f, uint32_t p_node) {
	return rd64(p_f, 112) + (p_node / kRecordsPerIndexPage) * kIndexPageBytes + kIndexPageHeaderBytes + (p_node % kRecordsPerIndexPage) * kIndexRecordBytes;
}

// Re-seals one node's payload record digest in the index (after the test changed its bytes), then the rest.
static void reseal_record(Vector<uint8_t> &r_f, uint32_t p_node) {
	const uint64_t rec = index_record_at(r_f, p_node);
	const uint64_t offset = rd64(r_f, rec + 128);
	const uint64_t stored = rd64(r_f, rec + 136);
	sha(r_f.ptr() + offset, size_t(stored), r_f.ptrw() + rec + 192);
	reseal(r_f);
}

static bool same_gaussian(const Gaussian &p_a, const Gaussian &p_b) {
	if (p_a.position != p_b.position || p_a.scale != p_b.scale || p_a.opacity != p_b.opacity || p_a.rotation != p_b.rotation ||
			p_a.sh_dc != p_b.sh_dc || p_a.render_meta != p_b.render_meta || p_a.area != p_b.area) {
		return false;
	}
	for (int k = 0; k < 3; ++k) {
		if (p_a.sh_1[k] != p_b.sh_1[k]) { return false; }
	}
	return true;
}

TEST_CASE("[GaussianSplatting][HLOD][PagedV4][WorldIO] the render statistics describe a paged world as the world does (#1878)") {
	Fixture fx;
	if (!build_fixture(fx, 20000, 0, 0.0f, "stats")) { return; }
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<GaussianSplatWorld> loaded = loader.load(fx.path);
	GS_NEED(loaded.is_valid());
	Ref<GaussianSplatHlodRuntimeData> paged;
	String reason;
	GS_NEED(loaded->capture_hlod_runtime_snapshot(paged, reason) == OK);
	GS_NEED(paged.is_valid() && paged->is_paged());
	Ref<GaussianSplatRenderer> renderer;
	renderer.instantiate();
	GS_NEED(renderer.is_valid());
	// Nothing to draw yet, and only then "empty".
	Dictionary stats = renderer->get_render_stats();
	CHECK(String(stats.get("payload_mode", String())) == "empty");
	CHECK(int64_t(stats.get("total_splats", -1)) == 0);

	renderer->get_resource_state().hlod_snapshot = paged;
	stats = renderer->get_render_stats();
	CHECK(String(stats.get("payload_mode", String())) == loaded->get_payload_mode());
	CHECK(bool(stats.get("payload_streamable", false)) == loaded->is_streamable_payload());
	CHECK(bool(stats.get("payload_source_active", false)));
	CHECK_FALSE(bool(stats.get("resident_payload_active", true)));
	CHECK(String(stats.get("payload_resident_only_reason", "missing")).is_empty());
	CHECK(int64_t(stats.get("total_splats", -1)) == int64_t(loaded->get_splat_count()));
	renderer->get_resource_state().hlod_snapshot.unref();
}

TEST_CASE("[GaussianSplatting][HLOD][PagedV4][WorldIO] a V4 package round-trips: identity, metrics and every node payload match the resident snapshot") {
	for (uint32_t high_order : { 0u, 12u }) {
		CAPTURE(high_order);
		Fixture fx;
		if (!build_fixture(fx, 20000, high_order, 0.0f, "rt")) { return; }
		{
			Ref<FileAccess> f = FileAccess::open(fx.path, FileAccess::READ);
			GS_NEED(f.is_valid());
			CHECK_EQ(f->get_32(), 0x57505347u);
			CHECK_EQ(f->get_32(), 4u);
		}
		Error load_error = ERR_BUG;
		ResourceFormatLoaderGaussianSplatWorld loader;
		Ref<GaussianSplatWorld> loaded = loader.load(fx.path, "", &load_error);
		GS_NEED(load_error == OK);
		GS_NEED(loaded.is_valid());
		CHECK(loaded->has_hlod_paged_source());
		CHECK(loaded->get_gaussian_data().is_null());
		CHECK_FALSE(loaded->has_chunk_payload_source());
		CHECK(loaded->has_renderable_payload());
		CHECK(loaded->get_payload_mode() == "hlod_paged_v4");
		CHECK(loaded->get_splat_count() == 20000u);
		CHECK(String(loaded->get_metadata()["source"]) == "paged_test");
		CHECK(int(loaded->get_metadata()["version"]) == 7);
		CHECK(loaded->get_hlod_tree().nodes.size() == fx.world->get_hlod_tree().nodes.size());
		CHECK(loaded->get_bounds().encloses(fx.world->get_bounds()));

		Ref<GaussianSplatHlodRuntimeData> paged;
		String reason;
		GS_NEED(loaded->capture_hlod_runtime_snapshot(paged, reason) == OK);
		GS_NEED(paged.is_valid());
		CHECK(paged->is_paged());
		CHECK(paged->is_current());
		CHECK(paged->parents.is_empty());
		CHECK(paged->sh_first_order_count() == fx.resident->sh_first_order_count());
		GS_NEED(paged->nodes.size() == fx.resident->nodes.size());
		// The index carries what the resident capture derives from a scan of the payload.
		for (int i = 0; i < paged->nodes.size(); ++i) {
			CAPTURE(i);
			const auto &a = paged->nodes[i];
			const auto &b = fx.resident->nodes[i];
			CHECK(a.footprint == b.footprint);
			CHECK(a.dc_encoding == b.dc_encoding);
			CHECK(a.homogeneous_dc == b.homogeneous_dc);
			CHECK(a.topology.payload_first == b.topology.payload_first);
			CHECK(a.topology.payload_count == b.topology.payload_count);
			CHECK(a.topology.radius == b.topology.radius);
			CHECK(a.bounds_center == b.bounds_center);
			CHECK(a.payload_center == b.payload_center);
		}
		// The CPU copy of the payload is gone: the paged snapshot charges only the node tables and a bounded
		// on-demand working set (independent of the splat count), and holds no payload vector.
		CHECK(paged->owned_cpu_bytes > 0);
		CHECK(paged->owned_cpu_bytes <= GaussianSplatHlodRuntimeData::CPU_BYTE_LIMIT);

		// Every node: on-demand read equals the resident payload, and packs to the same GPU bytes (raw and quantized).
		Ref<GaussianSplatHlodPagedSource> source = loaded->get_hlod_paged_source();
		for (int mode = 0; mode < 2; ++mode) {
			gs_hlod_pack::Params params;
			params.relative = true;
			params.quantized = mode == 1;
			params.position_bits = 16;
			params.scale_bits = 12;
			for (uint32_t n = 0; n < uint32_t(paged->nodes.size()); ++n) {
				CAPTURE(n);
				Vector<Gaussian> g;
				Vector<Vector3> sh;
				String why;
				GS_NEED(source->read_node_payload(n, g, sh, why) == OK);
				const auto &node = fx.resident->nodes[n].topology;
				GS_NEED(uint32_t(g.size()) == node.payload_count);
				CHECK(sh.size() == int64_t(node.payload_count) * high_order);
				if (mode == 0) {
					for (uint32_t i = 0; i < node.payload_count; ++i) {
						if (!same_gaussian(g[i], fx.resident->gaussian(node.payload_first + i))) {
							FAIL("node ", n, " splat ", i, " differs from the resident payload");
							return;
						}
					}
					for (uint32_t i = 0; i < sh.size(); ++i) {
						const Vector3 *expected = fx.resident->sh(node.payload_first + i / high_order);
						if (sh[i] != expected[i % high_order]) {
							FAIL("node ", n, " SH differs from the resident payload");
							return;
						}
					}
				}
				Vector<PackedGaussian> raw_a, raw_b;
				Vector<PackedGaussianQuantized> q_a, q_b;
				ChunkMetaGPU meta_a, meta_b;
				ChunkQuantizationGPU quant_a, quant_b;
				SHCompressionMetrics metrics_a, metrics_b;
				GS_NEED(gs_resize_or_fail(raw_a, node.payload_count, "t"));
				GS_NEED(gs_resize_or_fail(raw_b, node.payload_count, "t"));
				GS_NEED(gs_resize_or_fail(q_a, node.payload_count, "t"));
				GS_NEED(gs_resize_or_fail(q_b, node.payload_count, "t"));
				gs_hlod_pack::Output out_a;
				out_a.raw = raw_a.ptrw(); out_a.quantized = q_a.ptrw(); out_a.meta = &meta_a; out_a.quant = &quant_a; out_a.metrics = &metrics_a;
				gs_hlod_pack::Output out_b = out_a;
				out_b.raw = raw_b.ptrw(); out_b.quantized = q_b.ptrw(); out_b.meta = &meta_b; out_b.quant = &quant_b; out_b.metrics = &metrics_b;
				gs_hlod_pack::PayloadView view;
				view.gaussians = g.ptr();
				view.sh = sh.is_empty() ? nullptr : sh.ptr();
				GS_NEED(gs_hlod_pack::pack_node(*fx.resident.ptr(), n, params, n * 16384u, out_a));
				GS_NEED(gs_hlod_pack::pack_node(*paged.ptr(), n, params, n * 16384u, out_b, &view));
				CHECK(memcmp(&meta_a, &meta_b, sizeof(ChunkMetaGPU)) == 0);
				if (mode == 0) {
					CHECK(memcmp(raw_a.ptr(), raw_b.ptr(), size_t(raw_a.size()) * sizeof(PackedGaussian)) == 0);
				} else {
					CHECK(memcmp(&quant_a, &quant_b, sizeof(ChunkQuantizationGPU)) == 0);
					CHECK(memcmp(q_a.ptr(), q_b.ptr(), size_t(q_a.size()) * sizeof(PackedGaussianQuantized)) == 0);
				}
			}
		}
		// A paged snapshot refuses to be packed without a payload view (it has none).
		{
			gs_hlod_pack::Params params;
			ChunkMetaGPU meta;
			SHCompressionMetrics metrics;
			Vector<PackedGaussian> raw;
			GS_NEED(gs_resize_or_fail(raw, paged->nodes[0].topology.payload_count, "t"));
			gs_hlod_pack::Output out;
			out.raw = raw.ptrw(); out.meta = &meta; out.metrics = &metrics;
			CHECK_FALSE(gs_hlod_pack::pack_node(*paged.ptr(), 0, params, 0, out));
		}
		// Bounded reads: no read ever exceeds one record, whatever the world size.
		const GaussianSplatHlodPagedSource::Stats stats = source->get_stats();
		CHECK(stats.read_failures == 0);
		CHECK(stats.largest_read_bytes <= source->get_max_record_bytes());
		CHECK(source->get_max_record_bytes() <= 64u + uint64_t(gs_hlod::kMaxNodeSplats) * (sizeof(Gaussian) + high_order * sizeof(Vector3)));
		// Saving a paged world with the ordinary saver fails closed instead of writing an empty world.
		ResourceFormatSaverGaussianSplatWorld saver;
		ERR_PRINT_OFF;
		CHECK(saver.save(loaded, temp_path("paged_resave")) != OK);
		ERR_PRINT_ON;
		// ... and so does materializing one: V4 has no resident form.
		ERR_PRINT_OFF;
		Error resident_error = OK;
		Ref<GaussianSplatWorld> resident_load = loader.load_resident(fx.path, &resident_error);
		ERR_PRINT_ON;
		CHECK(resident_load.is_null());
		CHECK(resident_error == ERR_UNAVAILABLE);
	}
}

// A curved surface of flat splats: each lies in its own direction. `p_normal` is stored for all, or the true one for `p_true`.
static LocalVector<Gaussian> curved_splats(uint32_t p_count, const Vector3 &p_normal, bool p_true) {
	LocalVector<Gaussian> splats;
	splats.resize(p_count);
	for (uint32_t i = 0; i < p_count; ++i) {
		Gaussian &g = splats[i];
		g.position = Vector3(float(i % 40) * 0.5f, float((i / 40) % 40) * 0.5f, float(i / 1600) * 0.5f);
		g.scale = Vector3(0.25f, 0.25f, 0.03125f);
		g.rotation = Quaternion(Vector3(float(i % 7) - 3.0f, 1.0f, 0.5f).normalized(), float(i % 97) * 0.0625f);
		g.opacity = 0.5f;
		g.sh_dc = Color(0.5f, 0.5f, 0.5f, 1.0f);
		g.normal = p_true ? g.rotation.xform(Vector3(0, 0, 1)) : p_normal;
	}
	return splats;
}

TEST_CASE("[GaussianSplatting][HLOD] a file with one constant normal for splats that lie in all directions is recognised (#1862)") {
	using gs_hlod_pack::judge_stored_normals;
	using gs_hlod_pack::StoredNormals;
	for (const Vector3 &constant : { Vector3(0, 0, 1), Vector3(0, 1, 0) }) { // Of the loaders, and of GaussianData::resize().
		const LocalVector<Gaussian> lost = curved_splats(5000, constant, false);
		CHECK(judge_stored_normals(lost.ptr(), lost.size()) == StoredNormals::LOST);
		CHECK(judge_stored_normals(lost.ptr(), 20) == StoredNormals::UNKNOWN); // Too few to say.
		// One real normal among those that are read, and the constant is no constant.
		LocalVector<Gaussian> mixed = lost;
		mixed[5000 / 256 * 3].normal = Vector3(1, 0, 0);
		CHECK(judge_stored_normals(mixed.ptr(), mixed.size()) == StoredNormals::FINE);
	}
	const LocalVector<Gaussian> real = curved_splats(5000, Vector3(), true);
	CHECK(judge_stored_normals(real.ptr(), real.size()) == StoredNormals::FINE);
	const LocalVector<Gaussian> none = curved_splats(5000, Vector3(), false);
	CHECK(judge_stored_normals(none.ptr(), none.size()) == StoredNormals::FINE);
	// A real wall has one normal, and its splats lie in it.
	LocalVector<Gaussian> wall = curved_splats(5000, Vector3(0, 0, 1), false);
	for (Gaussian &g : wall) { g.rotation = Quaternion(Vector3(0, 0, 1), 0.3f); }
	CHECK(judge_stored_normals(wall.ptr(), wall.size()) == StoredNormals::FINE);
	// Round splats have no direction to compare with.
	LocalVector<Gaussian> round = curved_splats(5000, Vector3(0, 0, 1), false);
	for (Gaussian &g : round) { g.scale = Vector3(0.25f, 0.25f, 0.25f); }
	CHECK(judge_stored_normals(round.ptr(), round.size()) == StoredNormals::UNKNOWN);
	CHECK(judge_stored_normals(nullptr, 0) == StoredNormals::UNKNOWN);
}

TEST_CASE("[GaussianSplatting][HLOD][PagedV4] a loaded world without real normals says so once, however many nodes it packs (#1862)") {
	for (const bool lost : { true, false }) {
		CAPTURE(lost);
		Ref<GaussianData> data;
		data.instantiate();
		data->set_gaussian_payload(curved_splats(40000, Vector3(0, 0, 1), !lost), LocalVector<Vector3>(), 0u, 0u, false, false);
		Ref<GaussianSplatWorld> world;
		world.instantiate();
		world->set_gaussian_data(data);
		GS_NEED(world->bake_hlod() == OK);
		const String path = temp_path("lost_normals");
		GS_NEED(world->save_hlod_paged(path) == OK);
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error error = OK;
		Ref<GaussianSplatWorld> loaded = loader.load(path, path, &error);
		GS_NEED(loaded.is_valid());
		Ref<GaussianSplatHlodRuntimeData> paged;
		String reason;
		GS_NEED(loaded->capture_hlod_runtime_snapshot(paged, reason) == OK);
		GS_NEED(paged->is_paged());
		GS_NEED(paged->nodes.size() > 1);
		const uint64_t before = gs_hlod_pack::lost_normals_warnings();
		for (uint32_t n = 0; n < uint32_t(paged->nodes.size()); ++n) {
			Vector<Gaussian> g;
			Vector<Vector3> sh;
			GS_NEED(paged->paged_source->read_node_payload(n, g, sh, reason) == OK);
			gs_hlod_pack::PayloadView view;
			view.gaussians = g.ptr();
			Vector<PackedGaussian> raw;
			GS_NEED(gs_resize_or_fail(raw, g.size(), "t"));
			ChunkMetaGPU meta;
			SHCompressionMetrics metrics;
			gs_hlod_pack::Output out;
			out.raw = raw.ptrw();
			out.meta = &meta;
			out.metrics = &metrics;
			GS_NEED(gs_hlod_pack::pack_node(*paged.ptr(), n, gs_hlod_pack::Params(), 0, out, &view));
		}
		CHECK(gs_hlod_pack::lost_normals_warnings() - before == (lost ? 1u : 0u));
	}
}

TEST_CASE("[GaussianSplatting][HLOD][PagedV4][WorldIO] v2/v3 files keep loading and V4 is a separate identity") {
	Fixture fx;
	if (!build_fixture(fx, 20000, 0, 0.0f, "legacy")) { return; }
	ResourceFormatSaverGaussianSplatWorld saver;
	const String v3 = temp_path("v3");
	GS_NEED(saver.save(fx.world, v3) == OK);
	{
		Ref<FileAccess> f = FileAccess::open(v3, FileAccess::READ);
		GS_NEED(f.is_valid());
		f->seek(4);
		CHECK_EQ(f->get_32(), 3u); // The default saver still writes v3.
	}
	ResourceFormatLoaderGaussianSplatWorld loader;
	Error err = ERR_BUG;
	Ref<GaussianSplatWorld> loaded = loader.load(v3, "", &err);
	GS_NEED(err == OK);
	GS_NEED(loaded.is_valid());
	CHECK_FALSE(loaded->has_hlod_paged_source());
	CHECK(loaded->has_hlod_tree());
	CHECK(loaded->get_hlod_tree().nodes.size() == fx.world->get_hlod_tree().nodes.size());
	// A v3 file is not a V4 package: the paged reader refuses it by identity.
	Ref<GaussianSplatHlodPagedSource> source;
	String reason;
	CHECK(open_source(v3, source, reason) == ERR_FILE_UNRECOGNIZED);
	CHECK(reason == "v4_wrong_version");
	// The strict v1-v3 header selector still refuses version 4: no reinterpretation of V4 as a legacy layout.
	gs_world_format::HeaderLayout layout;
	CHECK(gs_world_format::select_header(4u, gs_world_format::kFlagHasHlod, 1u << 20, layout) == ERR_FILE_CORRUPT);
}

TEST_CASE("[GaussianSplatting][HLOD][PagedV4][WorldIO] the reader fails closed with a distinct reason for each corruption") {
	Fixture fx;
	if (!build_fixture(fx, 20000, 12, 0.0f, "corrupt")) { return; }
	const Vector<uint8_t> good = read_all(fx.path);
	GS_NEED(good.size() > int64_t(kHeaderBytes));
	const uint32_t node_count = rd32(good, 40);
	GS_NEED(node_count >= 2);

	struct Case {
		const char *name;
		const char *reason;
		Error error;
	};
	auto expect_open = [&](const char *p_name, const Vector<uint8_t> &p_bytes, const char *p_reason, Error p_error) {
		CAPTURE(String(p_name));
		const String path = temp_path("case");
		write_all(path, p_bytes);
		Ref<GaussianSplatHlodPagedSource> source;
		String reason;
		const Error err = open_source(path, source, reason);
		CHECK_MESSAGE(reason == String(p_reason), "got reason ", reason.utf8().get_data());
		CHECK(err == p_error);
		CHECK_FALSE(source->is_open());
		// The loader must not publish a world either.
		ERR_PRINT_OFF;
		Error load_error = OK;
		ResourceFormatLoaderGaussianSplatWorld loader;
		Ref<GaussianSplatWorld> world = loader.load(path, "", &load_error);
		ERR_PRINT_ON;
		CHECK(world.is_null());
		CHECK(load_error == p_error);
	};

	{ // Truncation, extension, tiny file.
		Vector<uint8_t> f = good;
		f.resize(f.size() - 1);
		expect_open("truncated by one byte", f, "v4_truncated_file", ERR_FILE_CORRUPT);
		f = good;
		f.resize(f.size() + 1);
		expect_open("one trailing byte", f, "v4_trailing_bytes", ERR_FILE_CORRUPT);
		f = good;
		f.resize(100);
		// 100 bytes cannot hold the version word dispatch's header page either: the loader sees a v1-sized file.
		const String path = temp_path("tiny");
		write_all(path, f);
		Ref<GaussianSplatHlodPagedSource> source;
		String reason;
		CHECK(open_source(path, source, reason) == ERR_FILE_CORRUPT);
		CHECK(reason == "v4_truncated_header");
	}
	{ // Identity.
		Vector<uint8_t> f = good;
		wr32(f, 0, 0x12345678u);
		expect_open("bad magic", f, "v4_bad_magic", ERR_FILE_UNRECOGNIZED);
		f = good;
		wr32(f, 4, 5u);
		const String path = temp_path("v5");
		write_all(path, f);
		Ref<GaussianSplatHlodPagedSource> source;
		String reason;
		CHECK(open_source(path, source, reason) == ERR_FILE_UNRECOGNIZED);
		CHECK(reason == "v4_wrong_version");
	}
	{ // Integrity: a flipped header / index / payload-independent byte, without re-sealing.
		Vector<uint8_t> f = good;
		f.ptrw()[36] ^= 0x01; // interior splat count, header digest not updated
		expect_open("header byte flipped", f, "v4_header_digest_mismatch", ERR_FILE_CORRUPT);
		f = good;
		f.ptrw()[index_record_at(good, 1) + 80] ^= 0x01; // a node's parent field
		expect_open("index record byte flipped", f, "v4_index_page_digest_mismatch", ERR_FILE_CORRUPT);
		f = good;
		f.ptrw()[rd64(good, 112) + 33] ^= 0x01; // the page's own stored digest
		expect_open("index page digest flipped", f, "v4_index_page_digest_mismatch", ERR_FILE_CORRUPT);
	}
	{ // Semantic checks that a matching hash would otherwise let through.
		Vector<uint8_t> f = good;
		wr32(f, index_record_at(f, 1) + 80, 77u); // parent of node 1 no longer names node 0
		reseal(f);
		const String path = temp_path("tree");
		write_all(path, f);
		Ref<GaussianSplatHlodPagedSource> source;
		String reason;
		CHECK(open_source(path, source, reason) == ERR_FILE_CORRUPT);
		CHECK_MESSAGE(reason.begins_with("v4_invalid_tree"), "got ", reason.utf8().get_data());

		f = good;
		wr64(f, index_record_at(f, 0) + 128, rd64(f, index_record_at(f, 0) + 128) + kPageBytes); // record misplaced
		reseal(f);
		expect_open("payload record offset moved", f, "v4_payload_record_misplaced", ERR_FILE_CORRUPT);

		f = good;
		wr64(f, index_record_at(f, 0) + 136, rd64(f, index_record_at(f, 0) + 136) + 1u); // size no longer count-derived
		reseal(f);
		expect_open("payload record size inflated", f, "v4_payload_record_size_inconsistent", ERR_FILE_CORRUPT);

		f = good;
		wr64(f, index_record_at(f, 0) + 120, uint64_t(1) << 8); // low byte is max_wind_weight; upper 56 bits remain reserved
		reseal(f);
		expect_open("reserved node field set", f, "v4_nonzero_reserved_node_record", ERR_FILE_CORRUPT);

		f = good;
		wrf64(f, index_record_at(f, 0) + 104, std::numeric_limits<double>::quiet_NaN());
		reseal(f);
		expect_open("non-finite footprint", f, "v4_node_metrics_invalid", ERR_FILE_CORRUPT);
	}
	{ // Counts and extents are range checked before anything is allocated or read.
		Vector<uint8_t> f = good;
		wr32(f, 40, 0xFFFFFFFFu);
		sha(f.ptr(), kHeaderBytes - 32, f.ptrw() + kHeaderBytes - 32);
		expect_open("node count overflow", f, "v4_header_field_out_of_range", ERR_FILE_CORRUPT);

		f = good;
		wr64(f, 136, UINT64_MAX - kPageBytes + 1u); // payload byte count that wraps when added to its offset
		sha(f.ptr(), kHeaderBytes - 32, f.ptrw() + kHeaderBytes - 32);
		expect_open("payload extent overflow", f, "v4_payload_region_overflow", ERR_FILE_CORRUPT);

		f = good;
		wr64(f, 160, rd64(f, 160) + kPageBytes); // declared length no longer the sum of the regions
		sha(f.ptr(), kHeaderBytes - 32, f.ptrw() + kHeaderBytes - 32);
		expect_open("declared length wrong", f, "v4_declared_length_inconsistent", ERR_FILE_CORRUPT);

		f = good;
		wr32(f, 28, 99u); // Gaussian struct layout version
		sha(f.ptr(), kHeaderBytes - 32, f.ptrw() + kHeaderBytes - 32);
		expect_open("layout mismatch", f, "v4_gaussian_layout_mismatch", ERR_FILE_UNRECOGNIZED);

		f = good;
		wr32(f, 52, 22u); // SH high-order count above the format maximum
		sha(f.ptr(), kHeaderBytes - 32, f.ptrw() + kHeaderBytes - 32);
		expect_open("high order out of range", f, "v4_header_field_out_of_range", ERR_FILE_CORRUPT);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][PagedV4][WorldIO] a damaged payload fails only its own node, at read time") {
	Fixture fx;
	if (!build_fixture(fx, 20000, 12, 0.0f, "payload")) { return; }
	const Vector<uint8_t> good = read_all(fx.path);
	const uint32_t node_count = rd32(good, 40);
	const uint32_t victim = node_count - 1;
	const uint64_t victim_offset = rd64(good, index_record_at(good, victim) + 128);

	auto read_victim_and_neighbour = [&](const Vector<uint8_t> &p_bytes, const char *p_reason) {
		const String path = temp_path("pl");
		write_all(path, p_bytes);
		Ref<GaussianSplatHlodPagedSource> source;
		String reason;
		// The index and topology are fine: the package opens (the payload is not read at open).
		GS_NEED(open_source(path, source, reason) == OK);
		Vector<Gaussian> g;
		Vector<Vector3> sh;
		String why;
		CHECK(source->read_node_payload(victim, g, sh, why) != OK);
		CHECK_MESSAGE(why.begins_with(p_reason), "got ", why.utf8().get_data());
		CHECK(g.is_empty());
		CHECK(sh.is_empty());
		CHECK(source->get_stats().read_failures >= 1);
		// Another node is unaffected.
		CHECK(source->read_node_payload(0, g, sh, why) == OK);
	};
	{
		Vector<uint8_t> f = good;
		f.ptrw()[victim_offset + kPayloadRecordHeaderBytes + 100] ^= 0x10; // body byte, digest untouched
		read_victim_and_neighbour(f, "v4_payload_digest_mismatch");
	}
	{
		Vector<uint8_t> f = good;
		const float nan = std::numeric_limits<float>::quiet_NaN();
		memcpy(f.ptrw() + victim_offset + kPayloadRecordHeaderBytes, &nan, 4); // position.x = NaN
		reseal_record(f, victim);
		read_victim_and_neighbour(f, "v4_payload_invalid");
	}
	{
		Vector<uint8_t> f = good;
		wrf64(f, index_record_at(f, victim) + 104, 12345.0); // the index promises a different footprint
		reseal(f);
		read_victim_and_neighbour(f, "v4_payload_metrics_mismatch");
	}
	{
		Vector<uint8_t> f = good;
		wr32(f, victim_offset + 4, victim - 1); // record claims to be another node
		reseal_record(f, victim);
		read_victim_and_neighbour(f, "v4_payload_record_header_mismatch");
	}
	{ // The file is replaced under an open package: same length, different content, different generation.
		Fixture other;
		if (!build_fixture(other, 20000, 12, 0.5f, "payload_other")) { return; }
		const Vector<uint8_t> other_bytes = read_all(other.path);
		GS_NEED(other_bytes.size() == good.size());
		const String path = temp_path("swap");
		write_all(path, good);
		Ref<GaussianSplatHlodPagedSource> source;
		String reason;
		GS_NEED(open_source(path, source, reason) == OK);
		write_all(path, other_bytes);
		Vector<Gaussian> g;
		Vector<Vector3> sh;
		String why;
		CHECK(source->read_node_payload(0, g, sh, why) != OK);
		CHECK_MESSAGE(why == "v4_content_generation_mismatch", "got ", why.utf8().get_data());
		// ... and a different length is caught before any record is trusted.
		Vector<uint8_t> shorter = good;
		shorter.resize(shorter.size() - int64_t(kPageBytes));
		write_all(path, shorter);
		CHECK(source->read_node_payload(0, g, sh, why) != OK);
		CHECK_MESSAGE(why == "v4_file_changed_length", "got ", why.utf8().get_data());
	}
}

TEST_CASE("[GaussianSplatting][HLOD][PagedV4][Residency] the node streamer reads exactly the requested nodes from the file, bounded, and shuts down cleanly mid-read") {
	Fixture fx;
	if (!build_fixture(fx, 20000, 0, 0.0f, "stream")) { return; }
	Error load_error = ERR_BUG;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<GaussianSplatWorld> loaded = loader.load(fx.path, "", &load_error);
	GS_NEED(load_error == OK);
	Ref<GaussianSplatHlodRuntimeData> paged;
	String reason;
	GS_NEED(loaded->capture_hlod_runtime_snapshot(paged, reason) == OK);
	const uint32_t node_total = paged->nodes.size();

	HlodNodeStreamer::Config config;
	uint32_t pages = 0;
	for (uint32_t n = 0; n < node_total; ++n) {
		pages += (paged->nodes[n].topology.payload_count + config.page_splats - 1u) / config.page_splats;
	}
	config.atlas_pages = pages;
	config.max_jobs_in_flight = 4;
	Ref<HlodNodeStreamer> streamer;
	streamer.instantiate();
	GS_NEED(streamer->init(paged, config, 1, 1));
	streamer->begin_frame();

	// Demand: the root and its children. Without a device the uploads cannot complete (the nodes end up FAILED),
	// which is irrelevant here: what is measured is that the worker jobs read the file, once per requested node.
	LocalVector<gs_hlod_runtime::DesiredRecord> desired;
	{
		gs_hlod_runtime::DesiredRecord root;
		root.node = 0;
		desired.push_back(root);
	}
	const uint64_t root_bytes = paged->paged_source->get_nodes()[0].stored_bytes;
	// The read is done by a worker job; the frames only poll for it. So the bound is wall clock, and expiry is a failure
	// that names what never happened (tests/AGENTS.md; #1439) - a frame count would race the machine's speed.
	const auto first_read = TestGaussianSplatting::gs_pump_until([&]() {
		streamer->update(nullptr, HlodNodeStreamer::Buffers(), desired.ptr(), desired.size(), nullptr, 0);
		OS::get_singleton()->delay_usec(2000);
		return streamer->get_telemetry().payload_reads_total >= 1;
	});
	if (!first_read.ready()) {
		FAIL_CHECK("the root's payload was never read by a worker job ", first_read.describe());
	}
	const HlodNodeStreamer::Telemetry t = streamer->get_telemetry();
	CHECK(t.payload_reads_total >= 1);
	CHECK(t.payload_bytes_read_total == t.payload_reads_total * root_bytes);
	CHECK(t.payload_read_failures_total == 0);
	CHECK(t.payload_largest_read_bytes == root_bytes);
	// The working set (record + packed copy) is bounded by the configured read cap, not by the tree.
	CHECK(t.payload_in_flight_bytes_peak >= root_bytes);
	CHECK(t.payload_in_flight_bytes_peak <= config.max_inflight_read_bytes);

	// Shutdown with reads possibly in flight waits for them and leaves no job behind. A failed retry of the root
	// (no device here) may have read it again, but nothing but the root was ever demanded, so nothing else was read.
	streamer->shutdown();
	CHECK_FALSE(streamer->is_active());
	const GaussianSplatHlodPagedSource::Stats final_stats = paged->paged_source->get_stats();
	CHECK(final_stats.reads >= t.payload_reads_total);
	CHECK(final_stats.bytes_read == final_stats.reads * root_bytes);
	CHECK(final_stats.read_failures == 0);
}

TEST_CASE("[GaussianSplatting][HLOD][PagedV4][Residency] a failed read marks the node failed instead of publishing a partial payload") {
	Fixture fx;
	if (!build_fixture(fx, 20000, 0, 0.0f, "failread")) { return; }
	Vector<uint8_t> bytes = read_all(fx.path);
	const uint64_t root_offset = rd64(bytes, index_record_at(bytes, 0) + 128);
	bytes.ptrw()[root_offset + kPayloadRecordHeaderBytes + 40] ^= 0x01; // damage the root's payload
	const String path = temp_path("failread_bad");
	write_all(path, bytes);
	Error load_error = ERR_BUG;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<GaussianSplatWorld> loaded = loader.load(path, "", &load_error);
	GS_NEED(load_error == OK); // the index is intact; only a read can find the damage
	Ref<GaussianSplatHlodRuntimeData> paged;
	String reason;
	GS_NEED(loaded->capture_hlod_runtime_snapshot(paged, reason) == OK);
	HlodNodeStreamer::Config config;
	uint32_t pages = 0;
	for (int n = 0; n < paged->nodes.size(); ++n) {
		pages += (paged->nodes[n].topology.payload_count + config.page_splats - 1u) / config.page_splats;
	}
	config.atlas_pages = pages;
	Ref<HlodNodeStreamer> streamer;
	streamer.instantiate();
	GS_NEED(streamer->init(paged, config, 1, 1));
	streamer->begin_frame();
	gs_hlod_runtime::DesiredRecord root;
	root.node = 0;
	// The failure is settled into the residency model by a later update (mailbox drain -> fail_load).
	// Wall-clock bound, not a frame count: the failing read happens on a worker job (#1439).
	const auto settled = TestGaussianSplatting::gs_pump_until([&]() {
		streamer->update(nullptr, HlodNodeStreamer::Buffers(), &root, 1, nullptr, 0);
		OS::get_singleton()->delay_usec(2000);
		return streamer->get_telemetry().failed_total != 0;
	});
	if (!settled.ready()) {
		FAIL_CHECK("the damaged root's read failure was never settled into the residency model ", settled.describe());
	}
	const HlodNodeStreamer::Telemetry t = streamer->get_telemetry();
	CHECK(t.payload_read_failures_total >= 1);
	CHECK(t.payload_reads_total == 0);
	CHECK(t.uploaded_bytes_total == 0);
	CHECK(t.resident == 0);
	CHECK(t.failed_total >= 1);
	streamer->shutdown();
}

TEST_CASE("[GaussianSplatting][HLOD][PagedV4][Residency] the in-flight read cap serializes reads: the CPU payload working set is the cap, not the demand") {
	Fixture fx;
	if (!build_fixture(fx, 20000, 12, 0.0f, "cap")) { return; }
	Error load_error = ERR_BUG;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<GaussianSplatWorld> loaded = loader.load(fx.path, "", &load_error);
	GS_NEED(load_error == OK);
	Ref<GaussianSplatHlodRuntimeData> paged;
	String reason;
	GS_NEED(loaded->capture_hlod_runtime_snapshot(paged, reason) == OK);
	// Demand the root and every child of the root: several records are wanted at once.
	LocalVector<gs_hlod_runtime::DesiredRecord> desired;
	LocalVector<uint32_t> wanted;
	wanted.push_back(0);
	for (uint32_t n = 1; n < uint32_t(paged->nodes.size()); ++n) {
		if (paged->nodes[n].topology.parent == 0) { wanted.push_back(n); }
	}
	GS_NEED(wanted.size() >= 3);
	for (uint32_t node : wanted) {
		gs_hlod_runtime::DesiredRecord record;
		record.node = node;
		desired.push_back(record);
	}
	uint32_t pages = 0;
	HlodNodeStreamer::Config config;
	for (int n = 0; n < paged->nodes.size(); ++n) {
		pages += (paged->nodes[n].topology.payload_count + config.page_splats - 1u) / config.page_splats;
	}
	config.atlas_pages = pages;
	config.max_inflight_read_bytes = 1; // Every read is larger: exactly one may run at a time.
	uint64_t largest_reservation = 0;
	for (uint32_t node : wanted) {
		largest_reservation = MAX(largest_reservation, paged->paged_source->get_nodes()[node].stored_bytes + uint64_t(paged->nodes[node].topology.payload_count) * sizeof(PackedGaussian));
	}
	Ref<HlodNodeStreamer> streamer;
	streamer.instantiate();
	GS_NEED(streamer->init(paged, config, 1, 1));
	streamer->begin_frame();
	uint32_t max_concurrent = 0;
	// Serialized reads take as long as the worker jobs take, one after the other; a fixed 600-frame loop made the
	// verdict depend on the machine (#1439). Pump until every wanted record was read or the wall-clock deadline expires.
	const auto all_read = TestGaussianSplatting::gs_pump_until([&]() {
		streamer->update(nullptr, HlodNodeStreamer::Buffers(), desired.ptr(), desired.size(), nullptr, 0);
		max_concurrent = MAX(max_concurrent, streamer->get_telemetry().payload_reads_in_flight);
		OS::get_singleton()->delay_usec(1000);
		return streamer->get_telemetry().payload_reads_total >= wanted.size();
	});
	if (!all_read.ready()) {
		FAIL_CHECK("the serialized reads never completed: ", streamer->get_telemetry().payload_reads_total, " of ", wanted.size(), " read ", all_read.describe());
	}
	const HlodNodeStreamer::Telemetry t = streamer->get_telemetry();
	CHECK(t.payload_reads_total >= wanted.size()); // All of them were read, one after the other.
	CHECK(max_concurrent <= 1);
	CHECK(t.payload_in_flight_bytes_peak <= largest_reservation);
	streamer->shutdown();
}

static void wrf32(Vector<uint8_t> &p_f, uint64_t p_at, float p_v) { memcpy(p_f.ptrw() + p_at, &p_v, 4); }

static void reseal_header_only(Vector<uint8_t> &r_f) {
	sha(r_f.ptr(), kHeaderBytes - 32, r_f.ptrw() + kHeaderBytes - 32);
}

TEST_CASE("[GaussianSplatting][HLOD][PagedV4][WorldIO] every remaining header, index and metadata rule refuses with its own reason") {
	Fixture fx;
	if (!build_fixture(fx, 20000, 12, 0.0f, "rules")) { return; }
	const Vector<uint8_t> good = read_all(fx.path);
	GS_NEED(good.size() > int64_t(kHeaderBytes));
	auto expect = [&](const char *p_name, const Vector<uint8_t> &p_bytes, const char *p_reason, Error p_error) {
		CAPTURE(String(p_name));
		const String path = temp_path("rule");
		write_all(path, p_bytes);
		Ref<GaussianSplatHlodPagedSource> source;
		String reason;
		const Error err = open_source(path, source, reason);
		CHECK_MESSAGE(reason == String(p_reason), "got reason ", reason.utf8().get_data());
		CHECK(err == p_error);
		CHECK_FALSE(source->is_open());
	};
	Vector<uint8_t> f = good;
	f.ptrw()[176] ^= 0x01; // the header whole-index digest; the pages themselves are intact
	reseal_header_only(f);
	expect("index digest", f, "v4_index_digest_mismatch", ERR_FILE_CORRUPT);

	f = good;
	wr32(f, rd64(good, 112) + 4, 9u); // page index inside the page header (the digest covers only the entries)
	expect("index page identity", f, "v4_index_page_identity_mismatch", ERR_FILE_CORRUPT);

	f = good;
	{
		const uint64_t base = rd64(good, 112);
		const uint32_t in_page = rd32(good, base + 12);
		f.ptrw()[base + kIndexPageHeaderBytes + uint64_t(in_page) * kIndexRecordBytes + 5] = 0x7F; // outside the digested entries
	}
	expect("index page tail", f, "v4_index_page_tail_not_zero", ERR_FILE_CORRUPT);

	f = good;
	f.ptrw()[f.size() - 1] ^= 0x01; // last byte of the metadata
	expect("metadata digest", f, "v4_metadata_digest_mismatch", ERR_FILE_CORRUPT);

	f = good;
	{
		const uint64_t size = rd64(good, 152);
		const uint64_t offset = rd64(good, 144);
		GS_NEED(size > 4);
		f.ptrw()[offset] = '[';
		for (uint64_t i = 1; i + 1 < size; ++i) { f.ptrw()[offset + i] = '1'; }
		f.ptrw()[offset + size - 1] = ']';
		sha(f.ptr() + offset, size_t(size), f.ptrw() + 208);
		reseal_header_only(f);
	}
	expect("metadata not a dictionary", f, "v4_metadata_not_a_json_dictionary", ERR_FILE_CORRUPT);

	f = good;
	wr32(f, 8, rd32(good, 8) | 0x10u);
	reseal_header_only(f);
	expect("unknown flags", f, "v4_unknown_header_flags", ERR_FILE_CORRUPT);

	f = good;
	wr32(f, 16, 8192u);
	reseal_header_only(f);
	expect("page geometry", f, "v4_unexpected_page_geometry", ERR_FILE_CORRUPT);

	// Header word 60 became the codec id in BV-C4.
	for (uint32_t codec : { 3u, 0xFFFFFFFFu }) {
		f = good;
		wr32(f, 60, codec);
		reseal_header_only(f);
		expect("unknown codec", f, "v4_unsupported_codec", ERR_FILE_CORRUPT);
	}
	{
		f = good;
		wr32(f, 60, gs_gsq::kCodecId);
		reseal_header_only(f);
		const String path = temp_path("raw_claiming_gsq");
		write_all(path, f);
		Ref<GaussianSplatHlodPagedSource> source;
		String reason;
		const Error err = open_source(path, source, reason);
		GS_NEED(source.is_valid());
		if (err != OK) {
			CHECK(err == ERR_FILE_CORRUPT);
			CHECK(reason == "v4_payload_record_size_inconsistent");
			CHECK_FALSE(source->is_open());
			CHECK(source->get_nodes().is_empty());
		} else {
			GS_NEED(source->get_nodes().size() == int64_t(rd32(good, 40)));
			GS_NEED(!source->get_nodes().is_empty());
			for (uint32_t i = 0; i < uint32_t(source->get_nodes().size()); ++i) {
				Vector<Gaussian> gaussians;
				Vector<Vector3> sh;
				gaussians.resize(1);
				sh.resize(1);
				CHECK(source->read_node_payload(i, gaussians, sh, reason) == ERR_FILE_CORRUPT);
				CHECK(reason == "v4_gsq_payload_invalid: gsq_bad_magic");
				CHECK(gaussians.is_empty());
				CHECK(sh.is_empty());
			}
		}
	}

	f = good;
	f.ptrw()[1000] = 1;
	reseal_header_only(f);
	expect("reserved header tail", f, "v4_nonzero_reserved_header", ERR_FILE_CORRUPT);

	f = good;
	wrf64(f, 64, std::numeric_limits<double>::infinity());
	reseal_header_only(f);
	expect("non-finite origin", f, "v4_nonfinite_header_geometry", ERR_FILE_CORRUPT);

	f = good;
	wr32(f, 32, 0u); // no leaves
	reseal_header_only(f);
	expect("splat counts", f, "v4_splat_counts_inconsistent", ERR_FILE_CORRUPT);

	f = good;
	wr64(f, 112, 2 * kPageBytes);
	reseal_header_only(f);
	expect("index region", f, "v4_index_region_inconsistent", ERR_FILE_CORRUPT);

	f = good;
	wr64(f, 128, rd64(good, 128) + kPageBytes);
	reseal_header_only(f);
	expect("payload region", f, "v4_payload_region_inconsistent", ERR_FILE_CORRUPT);

	f = good;
	wr64(f, 152, 0u); // flag says metadata, size says none
	reseal_header_only(f);
	expect("metadata region", f, "v4_metadata_region_inconsistent", ERR_FILE_CORRUPT);

	f = good;
	wr32(f, 8, rd32(good, 8) & ~2u); // metadata present in the file, flag says none
	reseal_header_only(f);
	expect("metadata flag cleared", f, "v4_metadata_region_inconsistent", ERR_FILE_CORRUPT);

	// The strict loader refuses header world bounds that do not enclose the HLOD root, although the package is valid.
	f = good;
	wrf32(f, 88, 1.0e6f);
	wrf32(f, 92, 1.0e6f);
	wrf32(f, 96, 1.0e6f);
	wrf32(f, 100, 0.0f);
	wrf32(f, 104, 0.0f);
	wrf32(f, 108, 0.0f);
	reseal_header_only(f);
	const String path = temp_path("bounds");
	write_all(path, f);
	Ref<GaussianSplatHlodPagedSource> source;
	String reason;
	CHECK(open_source(path, source, reason) == OK); // the reader alone accepts it
	ERR_PRINT_OFF;
	Error load_error = OK;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<GaussianSplatWorld> world = loader.load(path, "", &load_error);
	ERR_PRINT_ON;
	CHECK(world.is_null());
	CHECK(load_error == ERR_FILE_CORRUPT);

	// open() is single use.
	Ref<GaussianSplatHlodPagedSource> again;
	String again_reason;
	GS_NEED(open_source(fx.path, again, again_reason) == OK);
	GaussianSplatHlodTree tree;
	Dictionary metadata;
	CHECK(again->open(fx.path, tree, metadata, again_reason) == ERR_ALREADY_IN_USE);
	CHECK(again_reason == "v4_already_open");
	CHECK(again->is_open()); // the first open is untouched
}

// Codex P2 on #1558: the peak get_paged_materialize_peak_bytes() reports must cover everything live at once. When the leaf
// chunks are built, the materializer still holds its leaf and interior vectors (with SH) and the fill map, the world holds
// the copy GaussianData made of the leaves, and the chunks hold one uint32 index per leaf splat. A lower bound taken from
// the materialized result itself (the chunk index arrays as they were really allocated), not from the estimate's formula.
static void check_peak_covers_chunk_build(const Ref<GaussianSplatWorld> &p_world, const GaussianSplatHlodPagedSource::Info &p_info, uint64_t p_peak) {
	const uint64_t leaf = p_info.leaf_splat_count, interior = p_info.interior_splat_count, high = p_info.sh_high_order;
	uint64_t chunk_index_bytes = 0;
	for (const StaticChunk &chunk : p_world->get_static_chunks()) {
		chunk_index_bytes += uint64_t(chunk.indices.size()) * sizeof(uint32_t);
	}
	CHECK(chunk_index_bytes >= leaf * sizeof(uint32_t));
	const uint64_t live_at_chunk_build = (leaf + interior) * (sizeof(Gaussian) + high * sizeof(Vector3)) + (leaf + interior) * sizeof(bool) +
			leaf * (sizeof(Gaussian) + high * sizeof(Vector3)) + chunk_index_bytes + uint64_t(p_world->get_static_chunks().size()) * sizeof(StaticChunk);
	CHECK_MESSAGE(p_peak >= live_at_chunk_build,
			vformat("reported peak %d B < %d B live while the leaf chunks are built", int64_t(p_peak), int64_t(live_at_chunk_build)));
	// Second Codex P2 on #1558: the up-front allocation probe is a block of its own; it must not ask for more than the peak.
	CHECK(GaussianSplatWorld::materialize_probe_test_bytes > 0u);
	CHECK_MESSAGE(GaussianSplatWorld::materialize_probe_test_bytes <= p_peak,
			vformat("allocation probe %d B > reported peak %d B", int64_t(GaussianSplatWorld::materialize_probe_test_bytes), int64_t(p_peak)));
}

TEST_CASE("[GaussianSplatting][HLOD][PagedV4][WorldIO] a paged world can be materialized into the resident v3 shape, and fails closed") {
	Fixture fx;
	if (!build_fixture(fx, 20000, 12, 0.0f, "materialize")) { return; }
	Error load_error = ERR_BUG;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<GaussianSplatWorld> loaded = loader.load(fx.path, "", &load_error);
	GS_NEED(load_error == OK);
	GS_NEED(loaded.is_valid() && loaded->has_hlod_paged_source());

	// A damaged payload: the fallback refuses, names the node, and the world stays paged and usable.
	{
		Vector<uint8_t> bytes = read_all(fx.path);
		const uint32_t victim = rd32(bytes, 40) - 1;
		const uint64_t offset = rd64(bytes, index_record_at(bytes, victim) + 128);
		bytes.ptrw()[offset + kPayloadRecordHeaderBytes + 9] ^= 0x04;
		const String bad_path = temp_path("materialize_bad");
		write_all(bad_path, bytes);
		Ref<GaussianSplatWorld> bad = loader.load(bad_path, "", &load_error);
		GS_NEED(load_error == OK && bad.is_valid());
		String why;
		ERR_PRINT_OFF;
		CHECK(bad->materialize_paged_resident(UINT64_MAX, why) != OK);
		ERR_PRINT_ON;
		CHECK(why.begins_with("hlod_paged_materialize_read_failed"));
		CHECK(bad->has_hlod_paged_source());
		CHECK(bad->get_gaussian_data().is_null());
	}

	String reason;
	{
		// MF-1: the RAM budget binds every caller. One byte below the peak is refused with nothing loaded; budget 0 too.
		uint64_t peak = 0;
		GS_NEED(loaded->get_paged_materialize_peak_bytes(peak));
		CHECK(peak >= 2 * uint64_t(20000) * sizeof(Gaussian));
		for (uint64_t budget : { uint64_t(0), peak - 1 }) {
			String over;
			CHECK(loaded->materialize_paged_resident(budget, over) == ERR_OUT_OF_MEMORY);
			CHECK(over == String("hlod_paged_materialize_over_ram_budget"));
			CHECK(loaded->has_hlod_paged_source());
			CHECK(loaded->get_gaussian_data().is_null());
		}
	}
	// Exactly the peak is enough (the legal route).
	uint64_t exact_peak = 0;
	GS_NEED(loaded->get_paged_materialize_peak_bytes(exact_peak));
	GS_NEED(loaded->get_hlod_paged_source().is_valid());
	const GaussianSplatHlodPagedSource::Info paged_info = loaded->get_hlod_paged_source()->get_info();
	GS_NEED(loaded->materialize_paged_resident(exact_peak, reason) == OK);
	CHECK_FALSE(loaded->has_hlod_paged_source());
	GS_NEED(loaded->get_gaussian_data().is_valid());
	check_peak_covers_chunk_build(loaded, paged_info, exact_peak);
	CHECK(loaded->get_gaussian_data()->get_count() == 20000);
	CHECK(loaded->get_chunk_count() == fx.world->get_chunk_count());
	// The same resident HLOD world a v3 load produces: the resident snapshot equals the original bake's, node for node.
	Ref<GaussianSplatHlodRuntimeData> snapshot;
	GS_NEED(loaded->capture_hlod_runtime_snapshot(snapshot, reason) == OK);
	CHECK_FALSE(snapshot->is_paged());
	GS_NEED(snapshot->nodes.size() == fx.resident->nodes.size());
	GS_NEED(snapshot->leaf_count == fx.resident->leaf_count && snapshot->parent_count == fx.resident->parent_count);
	for (uint64_t i = 0; i < uint64_t(snapshot->leaf_count) + snapshot->parent_count; ++i) {
		if (!same_gaussian(snapshot->gaussian(i), fx.resident->gaussian(i))) {
			FAIL("materialized payload differs at ", i);
			return;
		}
		const Vector3 *a = snapshot->sh(i);
		const Vector3 *b = fx.resident->sh(i);
		for (uint32_t k = 0; k < 12; ++k) {
			if (a[k] != b[k]) {
				FAIL("materialized SH differs at ", i);
				return;
			}
		}
	}
	// And it saves as an ordinary v3 file.
	ResourceFormatSaverGaussianSplatWorld saver;
	const String v3 = temp_path("materialized_v3");
	CHECK(saver.save(loaded, v3) == OK);
	Ref<GaussianSplatWorld> reloaded = loader.load(v3, "", &load_error);
	CHECK(load_error == OK);
	CHECK((reloaded.is_valid() && !reloaded->has_hlod_paged_source() && reloaded->has_hlod_tree()));
	// Nothing paged: a second call is a no-op.
	CHECK(loaded->materialize_paged_resident(UINT64_MAX, reason) == OK);
}

// Codex P2 on #1558, its own example: one leaf of 14,563 splats, no interior splats, no high-order SH. 14,563 x 144 B is
// just below 2^21 B, so the old estimate (twice the power-of-two-rounded payload plus the fill map) had almost no slack to
// hide the chunk index array and reported less than was live.
TEST_CASE("[GaussianSplatting][HLOD][PagedV4][WorldIO] a single-leaf paged world materializes within its reported peak") {
	Ref<GaussianSplatWorld> source = make_world(14563, 0);
	GS_NEED(source->bake_hlod() == OK);
	if (source->get_hlod_tree().nodes.size() != 1) {
		FAIL("the fixture must be a single leaf, got ", source->get_hlod_tree().nodes.size(), " nodes");
		return;
	}
	const String path = temp_path("single_leaf");
	GS_NEED(source->save_hlod_paged(path) == OK);
	Error load_error = ERR_BUG;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<GaussianSplatWorld> loaded = loader.load(path, "", &load_error);
	if (load_error != OK || loaded.is_null() || !loaded->has_hlod_paged_source()) {
		FAIL("single-leaf package did not load as a V4 paged world");
		return;
	}
	const GaussianSplatHlodPagedSource::Info info = loaded->get_hlod_paged_source()->get_info();
	CHECK(info.interior_splat_count == 0u);
	uint64_t peak = 0;
	GS_NEED(loaded->get_paged_materialize_peak_bytes(peak));
	String reason;
	CHECK(loaded->materialize_paged_resident(peak, reason) == OK);
	CHECK_FALSE(loaded->has_hlod_paged_source());
	check_peak_covers_chunk_build(loaded, info, peak);
}

// Second Codex P2 on #1558, its example: 28,000 splats (leaves plus interiors, no high-order SH). The probe rounded the
// combined payload up to one power of two (5.04 MB -> 8 MiB, twice: 16 MiB) where the estimate rounds leaves and interiors
// separately (under 10 MiB): the probe alone asked for more than the reported peak.
TEST_CASE("[GaussianSplatting][HLOD][PagedV4][WorldIO] a paged world's allocation probe stays within its reported peak") {
	Ref<GaussianSplatWorld> source = make_world(28000, 0);
	GS_NEED(source->bake_hlod() == OK);
	const String path = temp_path("probe_peak");
	GS_NEED(source->save_hlod_paged(path) == OK);
	Error load_error = ERR_BUG;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<GaussianSplatWorld> loaded = loader.load(path, "", &load_error);
	if (load_error != OK || loaded.is_null() || !loaded->has_hlod_paged_source()) {
		FAIL("package did not load as a V4 paged world");
		return;
	}
	const GaussianSplatHlodPagedSource::Info info = loaded->get_hlod_paged_source()->get_info();
	MESSAGE("leaf splats ", info.leaf_splat_count, ", interior splats ", info.interior_splat_count);
	uint64_t peak = 0;
	GS_NEED(loaded->get_paged_materialize_peak_bytes(peak));
	GaussianSplatWorld::materialize_probe_test_bytes = 0;
	String reason;
	CHECK(loaded->materialize_paged_resident(peak, reason) == OK);
	CHECK_FALSE(loaded->has_hlod_paged_source());
	check_peak_covers_chunk_build(loaded, info, peak);
}

TEST_CASE("[GaussianSplatting][HLOD][PagedV4][WorldIO] installing a resident tree drops the paged source, and a tree that differs from the package is refused at capture") {
	Fixture fx;
	if (!build_fixture(fx, 20000, 0, 0.0f, "topology")) { return; }
	Ref<GaussianSplatHlodPagedSource> source;
	GaussianSplatHlodTree tree;
	String reason;
	GS_NEED(open_source(fx.path, source, reason, &tree) == OK);
	GaussianSplatHlodTree altered = tree;
	altered.nodes[1].radius += 1.0f; // still a plausible tree, no longer the package's
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	GS_NEED(world->set_hlod_paged_package(std::move(altered), source) == OK);
	Ref<GaussianSplatHlodRuntimeData> snapshot;
	CHECK(world->capture_hlod_runtime_snapshot(snapshot, reason) == ERR_INVALID_DATA);
	CHECK(reason == "hlod_paged_topology_differs_from_package");
	GS_NEED(world->set_hlod_paged_package(std::move(tree), source) == OK);
	CHECK(world->capture_hlod_runtime_snapshot(snapshot, reason) == OK);
	GaussianSplatHlodTree resident_tree = fx.world->get_hlod_tree();
	world->set_hlod_tree(std::move(resident_tree));
	CHECK_FALSE(world->has_hlod_paged_source());
}

#ifdef TOOLS_ENABLED
// #1549 (N1): the editor's world importer used to refuse every V4 package with ERR_FILE_CORRUPT (its v1-v3 header check
// ran before the loader), so a paged world could be loaded directly but never imported under res://. Now the same valid
// package imports, reimports (what an editor restart or a format-version bump runs) and loads back as a paged world the
// route can snapshot; a damaged package fails with the strict reader's own error, and the previous import is untouched.
TEST_CASE("[GaussianSplatting][HLOD][PagedV4][WorldIO][Importer] the world importer imports and reimports a V4 package; a damaged one fails with the reader's error (#1549)") {
	Fixture fx;
	if (!build_fixture(fx, 20000, 12, 0.0f, "import")) { return; }
	const Vector<uint8_t> good = read_all(fx.path);
	GS_NEED(good.size() > int64_t(kHeaderBytes));
	// Direct load: the runtime reader.
	{
		Error err = ERR_BUG;
		ResourceFormatLoaderGaussianSplatWorld loader;
		Ref<GaussianSplatWorld> direct = loader.load(fx.path, "", &err);
		GS_NEED(err == OK && direct.is_valid() && direct->has_hlod_paged_source());
	}
	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	CHECK(importer->get_format_version() == 9);
	const String save_base = temp_path("import_out").get_basename();
	const String imported_path = save_base + ".gsplatworld";
	HashMap<StringName, Variant> options;
	// The world loaded from the first import stays alive (with a snapshot) across the reimport, as a scene open in the editor
	// holds it: the paged reader opens the file per read and keeps no handle, so the atomic replace is not refused (#714).
	Ref<GaussianSplatWorld> held;
	Ref<GaussianSplatHlodRuntimeData> held_snapshot;
	for (int pass = 0; pass < 2; ++pass) { // 0: the first import; 1: the reimport over the published copy.
		CAPTURE(pass);
		Variant metadata_variant;
		const Error import_err = importer->import(ResourceUID::INVALID_ID, fx.path, save_base, options, nullptr, nullptr, &metadata_variant);
		CHECK_MESSAGE(import_err == OK, "V4 import failed with error ", int(import_err));
		if (import_err != OK) {
			DirAccess::remove_absolute(imported_path);
			return;
		}
		// The package is copied unchanged and loads back as a paged world, with the same tree.
		CHECK(read_all(imported_path) == good);
		Error load_err = ERR_BUG;
		ResourceFormatLoaderGaussianSplatWorld loader;
		Ref<GaussianSplatWorld> imported = loader.load(imported_path, "", &load_err);
		GS_NEED(load_err == OK && imported.is_valid());
		CHECK(imported->has_hlod_paged_source());
		CHECK(imported->get_hlod_tree().nodes.size() == fx.world->get_hlod_tree().nodes.size());
		Ref<GaussianSplatHlodRuntimeData> snapshot;
		String reason;
		CHECK_MESSAGE(imported->capture_hlod_runtime_snapshot(snapshot, reason) == OK, "snapshot: ", reason.utf8().get_data());
		CHECK((snapshot.is_valid() && snapshot->is_paged()));
		if (pass == 0) {
			held = imported;
			held_snapshot = snapshot;
		}
		snapshot.unref();
		imported.unref();
		GS_NEED(metadata_variant.get_type() == Variant::DICTIONARY);
		const Dictionary metadata = metadata_variant;
		CHECK(bool(metadata.get("paged_v4", false)));
		CHECK(String(metadata.get("payload_mode", String())) == String("paged_hlod"));
		CHECK(String(metadata.get("hlod_skip_reason", String())) == String("paged_v4_source"));
		CHECK(int64_t(metadata.get("splat_count", int64_t(-1))) == int64_t(fx.world->get_splat_count()));
		CHECK(int64_t(metadata.get("sh_high_order", int64_t(-1))) == 12);
	}
	// A damaged package: one byte of the first index page changed, so the strict reader refuses it by its page digest.
	Vector<uint8_t> damaged = good;
	const uint64_t index_byte = rd64(good, 112) + kIndexPageHeaderBytes + 8u;
	GS_NEED(index_byte < uint64_t(damaged.size()));
	damaged.ptrw()[index_byte] ^= 0x5Au;
	const String damaged_path = temp_path("import_damaged");
	write_all(damaged_path, damaged);
	Ref<GaussianSplatHlodPagedSource> source;
	String reader_reason;
	ERR_PRINT_OFF;
	const Error reader_err = open_source(damaged_path, source, reader_reason);
	const Error damaged_err = TestImportOutcome::import_error(importer, damaged_path, save_base);
	ERR_PRINT_ON;
	CHECK_MESSAGE(reader_err != OK, "the damaged control is not damaged");
	CHECK_FALSE(reader_reason.is_empty());
	CHECK_MESSAGE(damaged_err == reader_err, "the empty world does not record the reader's error (", int(damaged_err), " vs ", int(reader_err), ", ",
			reader_reason.utf8().get_data(), ")");
	CHECK((held.is_valid() && held->has_hlod_paged_source()));
	held_snapshot.unref();
	held.unref();
	DirAccess::remove_absolute(damaged_path);
	DirAccess::remove_absolute(imported_path);
	DirAccess::remove_absolute(fx.path);
}

// N1b (#1549), N1: the importer writes a paged package. It has the tree of bake_hlod(), and it is deterministic (a reimport, as
// after an editor restart, writes the same bytes). An in-place import is refused, and no temp file is left behind.
static String import_with(const Ref<ResourceImporterGSplatWorld> &p_importer, const String &p_source, const String &p_base, Error &r_err,
		Dictionary *r_metadata = nullptr) {
	Variant metadata;
	r_err = p_importer->import(ResourceUID::INVALID_ID, p_source, p_base, HashMap<StringName, Variant>(), nullptr, nullptr, &metadata);
	if (r_metadata && metadata.get_type() == Variant::DICTIONARY) {
		*r_metadata = metadata;
	}
	return p_base + ".gsplatworld";
}

TEST_CASE("[GaussianSplatting][HLOD][PagedV4][WorldIO][Importer] the import writes a paged package from a plain source (N1b)") {
	Ref<GaussianSplatWorld> plain = make_world(20000, 12);
	const String source = temp_path("option_source");
	GS_NEED(ResourceSaver::save(plain, source) == OK);
	const Vector<uint8_t> source_bytes = read_all(source);
	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	List<ResourceImporter::ImportOption> import_options;
	importer->get_import_options(source, &import_options, 0);
	CHECK(import_options.is_empty()); // there is one output
	CHECK(importer->get_format_version() == 9); // The new default needs the bump: existing imports run again.
	ResourceFormatLoaderGaussianSplatWorld loader;
	Error err = ERR_BUG;
	GS_NEED(plain->bake_hlod() == OK);
	const int64_t baked_nodes = int64_t(plain->get_hlod_tree().nodes.size());

	const String paged_base = temp_path("option_paged").get_basename();
	Vector<uint8_t> first_package;
	for (int pass = 0; pass < 2; ++pass) { // 1: the reimport an editor restart or a changed source runs
		CAPTURE(pass);
		Dictionary md;
		const String paged_out = import_with(importer, source, paged_base, err, &md);
		CHECK_MESSAGE(err == OK, "paged V4 import failed with error ", int(err));
		if (err != OK) { break; }
		CHECK_FALSE(FileAccess::exists(paged_out + ".v4tmp"));
		Ref<GaussianSplatWorld> paged = loader.load(paged_out, "", &err);
		GS_NEED(err == OK && paged.is_valid());
		CHECK(paged->has_hlod_paged_source());
		CHECK(int64_t(paged->get_hlod_tree().nodes.size()) == baked_nodes);
		Ref<GaussianSplatHlodRuntimeData> snapshot;
		String reason;
		CHECK_MESSAGE(paged->capture_hlod_runtime_snapshot(snapshot, reason) == OK, "snapshot: ", reason.utf8().get_data());
		CHECK((snapshot.is_valid() && snapshot->is_paged()));
		snapshot.unref();
		paged.unref();
		CHECK(bool(md.get("paged_v4", false)));
		CHECK(String(md.get("output_format", String())) == String("paged_v4"));
		CHECK(String(md.get("payload_mode", String())) == String("paged_hlod"));
		CHECK(String(md.get("hlod_skip_reason", String())) == String("paged_v4_written"));
		CHECK(int64_t(md.get("splat_count", int64_t(-1))) == 20000);
		CHECK(int64_t(md.get("sh_high_order", int64_t(-1))) == 12);
		const Vector<uint8_t> package = read_all(paged_out);
		if (pass == 0) {
			first_package = package;
		} else {
			CHECK_MESSAGE(package == first_package, "the reimport wrote different bytes");
		}
	}
	CHECK(read_all(source) == source_bytes); // the source is only read

	// In place: the option never rewrites the user's source.
	ERR_PRINT_OFF;
	const String in_place_out = import_with(importer, source, source.get_basename(), err);
	ERR_PRINT_ON;
	CHECK(in_place_out == source);
	CHECK(err == ERR_INVALID_PARAMETER);
	CHECK(read_all(source) == source_bytes);

	DirAccess::remove_absolute(paged_base + ".gsplatworld");
	DirAccess::remove_absolute(source);
}

// Captures the importer's error-level messages.
struct ScopedImportErrors : public ErrorHandlerList {
	LocalVector<String> messages;
	static void capture(void *p_userdata, const char *, const char *, int, const char *p_error, const char *p_message, bool,
			ErrorHandlerType p_type) {
		if (p_type != ERR_HANDLER_ERROR) { return; }
		static_cast<ScopedImportErrors *>(p_userdata)->messages.push_back(String::utf8(p_error ? p_error : "") + String::utf8(p_message ? p_message : ""));
	}
	ScopedImportErrors() {
		errfunc = capture;
		userdata = this;
		add_error_handler(this);
	}
	~ScopedImportErrors() { remove_error_handler(this); }
	bool any_contains(const String &p_a, const String &p_b) const {
		for (const String &m : messages) {
			if (m.contains(p_a) && m.contains(p_b)) { return true; }
		}
		return false;
	}
};

TEST_CASE("[GaussianSplatting][HLOD][PagedV4][WorldIO] save_hlod_paged() names the limit in memory and the way around it") {
	Ref<GaussianSplatWorld> world = make_world(20000, 0);
	GS_NEED(world->bake_hlod() == OK);
	// The snapshot counts what is allocated, used or not, so a small world gets over the limit without the memory for its splats.
	GaussianSplatHlodTree tree = world->get_hlod_tree();
	tree.interior_gaussians.reserve(uint32_t(GaussianSplatHlodRuntimeData::CPU_BYTE_LIMIT / sizeof(Gaussian)) + 1u);
	world->set_hlod_tree(std::move(tree));
	const String path = temp_path("over_the_limit");
	ScopedImportErrors errors;
	CHECK(world->save_hlod_paged(path) == ERR_OUT_OF_MEMORY);
	CHECK_FALSE(FileAccess::exists(path));
	CHECK(errors.any_contains("hlod_cpu_admission_limit", "20000 splats"));
	CHECK(errors.any_contains("1024 MiB", "GaussianSplatHlodAutoTree.build()"));
}

// Codex P2 on #1641: an HLOD source whose tree carries instance and top-level node tables is refused with its own reason,
// never baked again (which would drop those tables) and never written.
TEST_CASE("[GaussianSplatting][HLOD][PagedV4][WorldIO][Importer] the paged V4 import option refuses an instanced HLOD source instead of dropping its instances (N1b)") {
	Ref<GaussianSplatWorld> world = make_world(20000, 0);
	GS_NEED(world->bake_hlod() == OK);
	GaussianSplatHlodTree tree = world->get_hlod_tree();
	GaussianSplatHlodNode top;
	top.cell = tree.nodes[0].cell;
	tree.top_level_nodes.push_back(top);
	GaussianSplatHlodInstance instance;
	instance.instance_key = 42u;
	instance.asset_uid = 7;
	tree.instances.push_back(instance);
	world->set_hlod_tree(std::move(tree));
	GS_NEED(world->get_hlod_tree().instances.size() == 1u);
	const String source = temp_path("instanced_source");
	GS_NEED(ResourceSaver::save(world, source) == OK);
	{
		ResourceFormatLoaderGaussianSplatWorld loader;
		Error err = ERR_BUG;
		Ref<GaussianSplatWorld> reloaded = loader.load_resident(source, &err);
		GS_NEED(err == OK && reloaded.is_valid() && reloaded->get_hlod_tree().instances.size() == 1u); // the source keeps them
	}
	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	const String base = temp_path("instanced_out").get_basename();
	Error err = ERR_BUG;
	ScopedImportErrors errors;
	Dictionary metadata;
	const String out = import_with(importer, source, base, err, &metadata);
	CHECK(err == OK);
	CHECK_FALSE(FileAccess::exists(out + ".v4tmp"));
	CHECK_MESSAGE(errors.any_contains("show nothing in its place", "paged_v4_instanced_tree_unsupported"), "no error names the refusal");
	CHECK(String(metadata.get("paged_v4_refusal", "")) == "paged_v4_instanced_tree_unsupported");
	CHECK_FALSE(metadata.has("output_format"));
	{
		ResourceFormatLoaderGaussianSplatWorld loader;
		const Ref<GaussianSplatWorld> stand_in = loader.load(out, "", &err);
		CHECK((err == OK && stand_in.is_valid() && stand_in->get_splat_count() == 0u));
	}
	DirAccess::remove_absolute(out);
	DirAccess::remove_absolute(source);
}

// N1b: a bake, a snapshot or a package write that fails part way leaves no half-written package and no temp file. The world of
// the last import does not stay when nothing says that it was made from this source (the editor's .md5 file does). The error
// names the cause. The failures are the real allocation sites, forced.
TEST_CASE("[GaussianSplatting][HLOD][PagedV4][WorldIO][Importer] an aborted import writes the empty world and says why (N1b)") {
	Ref<GaussianSplatWorld> plain = make_world(20000, 0);
	const String source = temp_path("abort_source");
	GS_NEED(ResourceSaver::save(plain, source) == OK);
	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	const String base = temp_path("abort_out").get_basename();
	Error err = ERR_BUG;
	const String out = import_with(importer, source, base, err);
	GS_NEED(err == OK);
	struct Site {
		const char *site;
		const char *reason;
	};
	const Site sites[] = {
		{ "GaussianSplatWorld::bake_hlod snapshot_gaussians", "paged_v4_bake_failed" }, // the bake
		{ "gs_hlod::bake_world leaf_gaussians", "paged_v4_bake_failed" },
		{ "gs_hlod::bake_interior_node payload_gaussians", "paged_v4_bake_failed" },
		{ "HLOD runtime nodes", "hlod_parent_snapshot_failed" }, // the runtime snapshot the writer captures
		{ "V4 writer records", "v4_cannot_allocate_node_table" }, // the package writer itself
	};
	for (const Site &site : sites) {
		CAPTURE(String(site.site));
		ScopedImportErrors errors;
		Dictionary metadata;
		gs_vector_alloc_force_failure_at(site.site);
		// Not ERR_PRINT_OFF: it would also silence the handler that checks the message (the errors print, by design).
		const String again = import_with(importer, source, base, err, &metadata);
		const bool fired = !gs_vector_alloc_forced_failure_is_armed();
		gs_vector_alloc_clear_forced_failure();
		CHECK_MESSAGE(fired, "the forced failure never fired");
		CHECK(err == OK);
		CHECK_FALSE(metadata.has("output_format"));
		CHECK(String(metadata.get("paged_v4_refusal", "")).contains(site.reason));
		CHECK_FALSE(FileAccess::exists(again + ".v4tmp"));
		CHECK_MESSAGE(errors.any_contains("show nothing in its place", site.reason), "no error-level message names ", site.reason);
	}
	DirAccess::remove_absolute(out);
	DirAccess::remove_absolute(source);
}

// N1b measurement, not a gate (NOT_RUN unless GS_N1B_MEASURE=1). Two separate runs so the import's peak is not mixed with
// the source's construction:
//   GS_N1B_MEASURE=1 GS_N1B_MEASURE_SPLATS=<n> GS_N1B_MEASURE_SOURCE=<path>   writes a synthetic plain source and exits;
//   GS_N1B_MEASURE=1 GS_N1B_MEASURE_SOURCE=<path> GS_N1B_MEASURE_OUT=<base>    imports it with the paged V4 option and
//   prints N1B_MEASURE: the Godot allocator's peak (OS::get_static_memory_peak_usage(), all Memory:: allocations of the
//   process, not OS RSS) above the level before the import, the wall time, the result and the file sizes.
TEST_CASE("[GaussianSplatting][HLOD][PagedV4][WorldIO][Importer] env-driven paged V4 import measurement (NOT_RUN unless GS_N1B_MEASURE=1)") {
	OS *os = OS::get_singleton();
	if (os->get_environment("GS_N1B_MEASURE") != "1") {
		print_line("N1B_MEASURE NOT_RUN: set GS_N1B_MEASURE=1 with _SOURCE and either _SPLATS (write) or _OUT (import).");
		return;
	}
	const String source = os->get_environment("GS_N1B_MEASURE_SOURCE");
	GS_NEED(!source.is_empty());
	const String splats = os->get_environment("GS_N1B_MEASURE_SPLATS");
	if (!splats.is_empty()) {
		Ref<GaussianSplatWorld> plain = make_world(uint32_t(splats.to_int()), 0);
		const Error saved = ResourceSaver::save(plain, source);
		print_line(vformat("N1B_MEASURE source=%s splats=%s saved=%d bytes=%d", source, splats, int(saved), int64_t(FileAccess::get_file_as_bytes(source).size())));
		CHECK(saved == OK);
		return;
	}
	const String out_base = os->get_environment("GS_N1B_MEASURE_OUT");
	GS_NEED(!out_base.is_empty());
	Ref<ResourceImporterGSplatWorld> importer;
	importer.instantiate();
	const uint64_t before = os->get_static_memory_usage();
	const uint64_t peak_before = os->get_static_memory_peak_usage();
	const uint64_t started = os->get_ticks_usec();
	Error err = ERR_BUG;
	Dictionary md;
	const String out = import_with(importer, source, out_base, err, &md);
	const uint64_t wall = os->get_ticks_usec() - started;
	const uint64_t peak = os->get_static_memory_peak_usage();
	Ref<FileAccess> src = FileAccess::open(source, FileAccess::READ);
	Ref<FileAccess> pkg = err == OK ? FileAccess::open(out, FileAccess::READ) : Ref<FileAccess>();
	const int64_t source_bytes = src.is_valid() ? int64_t(src->get_length()) : -1;
	const int64_t package_bytes = pkg.is_valid() ? int64_t(pkg->get_length()) : -1;
	pkg.unref();
	print_line(vformat("N1B_MEASURE result=%d splats=%d source_bytes=%d package_bytes=%d alloc_before=%d alloc_peak=%d "
					   "alloc_peak_above_before=%d peak_before_import=%d wall_ms=%d builder=%s",
			int(err), int64_t(md.get("splat_count", int64_t(-1))), source_bytes, package_bytes, int64_t(before), int64_t(peak),
			int64_t(peak - before), int64_t(peak_before), int64_t(wall / 1000), String(md.get("paged_v4_builder", "none"))));
	CHECK(peak >= before);
}
#endif // TOOLS_ENABLED

// #1632: an encrypted PCK entry is decrypted whole into memory on every open (FileAccessEncrypted), so the reader refuses
// it before opening, with its own reason. The entry is registered by hand, backed by a source that serves nothing: a
// reader without the check falls through to an ordinary failed open (v4_cannot_open) and this case fails cleanly. The
// control removes the entry and gets that same open failure, so the refusal reason is the encryption and nothing else.
// The end-to-end proof is tests/runtime/run_export_smoke.py --paged-world --pck-encryption all.
struct NullPackSource : public PackSource {
	bool try_open_pack(const String &p_path, bool p_replace_files, uint64_t p_offset) override { return false; }
	Ref<FileAccess> get_file(const String &p_path, PackedData::PackedFile *p_file) override { return Ref<FileAccess>(); }
};

TEST_CASE("[GaussianSplatting][HLOD][PagedV4][WorldIO] a package stored encrypted in a PCK is refused before it is opened (#1632)") {
	PackedData *owned = nullptr;
	if (PackedData::get_singleton() == nullptr) {
		owned = memnew(PackedData);
	}
	PackedData *packed = PackedData::get_singleton();
	GS_NEED(packed != nullptr);
	const bool was_disabled = packed->is_disabled();
	packed->set_disabled(false);
	// A root-level name: a nested one would leave its directories in the pack tree after remove_path().
	const String path = "res://gs_1632_encrypted_probe.gsplatworld";
	GS_NEED(!packed->has_path(path));
	const uint8_t md5[16] = {};
	NullPackSource null_source;
	packed->add_path("gs_1632_probe.pck", path, 4096, 1024, md5, &null_source, false, true);
	CHECK(packed->is_path_encrypted(path));
	Ref<GaussianSplatHlodPagedSource> source;
	String reason;
	ERR_PRINT_OFF; // The refusal prints its remedy; the reason is what is checked.
	Error err = open_source(path, source, reason);
	ERR_PRINT_ON;
	CHECK(err == ERR_UNAVAILABLE);
	CHECK(reason == "v4_encrypted_pack_unsupported");
	CHECK_FALSE(source->is_open());
	packed->remove_path(path);
	CHECK_FALSE(packed->is_path_encrypted(path));
	err = open_source(path, source, reason);
	CHECK(err != OK);
	CHECK(reason == "v4_cannot_open");
	packed->set_disabled(was_disabled);
	if (owned != nullptr) {
		memdelete(owned);
	}
}

} // namespace TestHlodPagedPackage
