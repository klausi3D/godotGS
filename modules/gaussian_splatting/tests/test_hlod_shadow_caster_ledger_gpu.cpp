extern "C" int test_hlod_shadow_caster_ledger_gpu_cpp_force_link() { return 0; }
#include "test_macros.h"
#include "gs_test_real_frame.h"
#include "gs_test_uniform_set_cache.h"
#include "../renderer/device_vram_ledger.h"
#include "../renderer/gaussian_gpu_layout.h"
#include "../renderer/gs_shadow_caster.h"

#include "servers/rendering/rendering_device.h"

#include <cstring>

// Audit 2026-12-13 (Lane H, item 6): the splat shadow caster's bytes in the HLOD route ledger, quantitatively. The route
// budget's coverage case (test_hlod_route_budget_gpu.cpp, "the route-owned bytes cover what the route allocated") draws no
// splat shadows, and the shadow proof in tests/runtime/test_hlod_resident_main_view.gd checks only that the caster's live
// bytes are above zero. Here the production caster (GsSplatShadowCaster::draw) runs on the harness device and its bytes are
// fed into a RouteOwnedLedger exactly as GaussianSplatRenderer::get_hlod_owned_byte_upper_bound feeds the route's ledger
// (observe(SHADOW_CASTER, get_owned_buffer_bytes(), get_freed_buffer_bytes(), frame index), then expire(frame index,
// frame delay + 1)). Oracle: the change of the device's MEMORY_BUFFERS equals the change of the ledger's total when the
// caster grows, when its buffers are replaced, and while they retire; a caster buffer the ledger does not count (a new
// caster-owned buffer outside get_owned_buffer_bytes) shows as a device change the ledger lacks.
//
// Tolerance: 0 bytes. RenderingDevice::storage_buffer_create adds the requested byte size to MEMORY_BUFFERS
// (rendering_device.cpp, `buffer_memory += buffer.size`) and _free_pending_resources subtracts the same size, with no
// driver alignment term; the caster's counters use the same requested sizes. The test's own input buffers are created
// before the baseline and live to the end, and a control phase (draws and frames without a size change) proves nothing
// else on the device moves MEMORY_BUFFERS between the measurements. The one admitted gap is the ledger's deliberate frame
// of margin while bytes retire (production expires with get_frame_delay() + 1, review L3 of PR #1677): the ledger may then
// count more than the device for exactly one frame, never less.
//
// Frames advance through the shared real-frame fixture (gs_test_real_frame.h): the device frees a buffer only when its
// frame slot comes round again, and the ledger's retire stamp is the device's frame index, so the case needs the device
// slot, the engine's drawn-frame count and the compositor frame to advance, which the fixture asserts. [SceneTree] is what
// makes the GPU harness bring up the RenderingServer (tests/test_main.cpp), without which there is no compositor frame
// to advance; the case still runs in the GpuSorting batch (`*Sort*][RequiresGPU]*`).
//
// The draws cast nothing: every row's cast flag is 0, so the shader rejects each record before it reads a payload
// (shaders/gs_shadow_caster.glsl main(): the row-cast test precedes every payload read), and the zero-filled inputs are
// never interpreted as splats. What is measured is the caster's buffer lifetime, which does not depend on what it draws.
//
// Every draw must take the per-record indirect route (shaders/gs_shadow_caster_args.glsl), because only that route
// allocates the draw-command buffer: the case checks the route after each draw, and the live bytes against a sum derived
// from the element sizes, which contains the commands. The zero-filled chunk metadata gives every record 0 splats, so the
// args pass writes empty commands; the buffer's size and lifetime do not depend on their contents.
//
// The caster binds its inputs through UniformSetCacheRD, which the engine's RendererCompositorRD creates. The GPU harness
// runs the dummy rasterizer and has none (test_shadow_pass_isolation.h, test_c_region_overrides_gpu.h note the same), so
// GsSplatShadowCaster::draw() refuses there with "uniform set cache unavailable". gs_test_uniform_set_cache.h installs one
// for the rest of the process when none exists. Uniform sets hold no buffer memory, so the cache moves no byte of
// MEMORY_BUFFERS.
namespace {

constexpr int32_t kTargetSize = 64;
constexpr uint32_t kInputBytes = 4096;

// The live bytes of a caster whose buffers hold exactly p_rows rows and p_records view records: one uint cast flag per
// row, the deformation uniform, and one DrawnNodeGPU and one VkDrawIndirectCommand (four uints) per record.
constexpr uint64_t caster_bytes(uint64_t p_rows, uint64_t p_records) {
	return p_rows * sizeof(uint32_t) + sizeof(GsSplatShadowCaster::DeformationUniform) + p_records * sizeof(DrawnNodeGPU) +
			p_records * 4u * sizeof(uint32_t);
}

struct CasterLedgerResources {
	RenderingDevice *rd;
	LocalVector<RID> owned;
	explicit CasterLedgerResources(RenderingDevice *p_rd) :
			rd(p_rd) {}
	~CasterLedgerResources() {
		for (uint32_t i = owned.size(); i-- > 0;) { rd->free(owned[i]); }
	}
	RID retain(RID p_rid) {
		if (p_rid.is_valid()) { owned.push_back(p_rid); }
		return p_rid;
	}
	RID zero_buffer(uint32_t p_bytes) {
		Vector<uint8_t> bytes;
		if (bytes.resize(p_bytes) != OK) { return RID(); }
		memset(bytes.ptrw(), 0, p_bytes);
		return retain(rd->storage_buffer_create(p_bytes, bytes));
	}
};

} // namespace

TEST_CASE("[GaussianSplatting][HLOD][Sort][SceneTree][RequiresGPU] shadow caster ledger: the device's buffer bytes follow the route ledger's shadow-caster bytes as the caster grows, is replaced and retires") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		FAIL("GPU harness RenderingDevice required");
		return;
	}
	if (!gs_test_ensure_uniform_set_cache()) {
		FAIL("no UniformSetCacheRD: the production caster cannot bind its inputs");
		return;
	}
	CasterLedgerResources resources(rd);
	RD::TextureFormat format;
	format.format = RD::DATA_FORMAT_D32_SFLOAT;
	format.width = format.height = kTargetSize;
	format.usage_bits = RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	if (!rd->texture_is_format_supported_for_usage(format.format, format.usage_bits)) {
		FAIL("a D32 shadow target is required");
		return;
	}
	const RID target = resources.retain(rd->texture_create(format, RD::TextureView()));
	Vector<RID> attachments;
	attachments.push_back(target);
	const RID framebuffer = target.is_valid() ? resources.retain(rd->framebuffer_create(attachments)) : RID();
	GsSplatShadowCaster::Inputs inputs;
	inputs.atlas_gaussian_buffer = resources.zero_buffer(kInputBytes);
	inputs.instance_buffer = resources.zero_buffer(kInputBytes);
	inputs.region_override_buffer = resources.zero_buffer(kInputBytes);
	inputs.chunk_meta_buffer = resources.zero_buffer(kInputBytes);
	inputs.page_table_buffer = resources.zero_buffer(kInputBytes);
	inputs.draw_list_buffer = resources.zero_buffer(kInputBytes);
	if (!framebuffer.is_valid() || !inputs.atlas_gaussian_buffer.is_valid() || !inputs.instance_buffer.is_valid() ||
			!inputs.region_override_buffer.is_valid() || !inputs.chunk_meta_buffer.is_valid() || !inputs.page_table_buffer.is_valid() ||
			!inputs.draw_list_buffer.is_valid()) {
		FAIL("shadow target or caster inputs unavailable");
		return;
	}
	inputs.slot_stride = 1;
	inputs.pancake = true;

	std::unique_ptr<GsSplatShadowCaster> caster = std::make_unique<GsSplatShadowCaster>();
	RouteOwnedLedger ledger;
	const uint32_t delay = rd->get_frame_delay();
	const auto device_bytes = [&]() { return rd->get_memory_usage(RenderingDevice::MEMORY_BUFFERS); };
	// As GaussianSplatRenderer::get_hlod_owned_byte_upper_bound, for the one source under test.
	const auto observe = [&]() {
		const gs_hlod_route_clock::DeviceFrame frame(rd->get_captured_timestamps_frame());
		ledger.observe(RouteOwnedLedger::SHADOW_CASTER, caster->get_owned_buffer_bytes(), caster->get_freed_buffer_bytes(), frame);
		ledger.expire(frame, delay + 1u);
	};
	LocalVector<uint32_t> row_casts;
	LocalVector<DrawnNodeGPU> view_draws;
	const auto draw = [&](uint32_t p_rows, uint32_t p_draws) {
		row_casts.resize(p_rows);
		for (uint32_t i = 0; i < p_rows; ++i) { row_casts[i] = 0u; } // Non-casting: the shader rejects every record.
		view_draws.resize(p_draws);
		for (uint32_t i = 0; i < p_draws; ++i) {
			memset(&view_draws[i], 0, sizeof(DrawnNodeGPU));
			view_draws[i].fade = 1.0f;
		}
		inputs.row_casts = &row_casts;
		inputs.view_draws = &view_draws;
		inputs.draw_count = p_draws;
		inputs.instance_slots = p_draws * inputs.slot_stride;
		String error;
		const bool drawn = caster->draw(rd, framebuffer, Rect2i(0, 0, kTargetSize, kTargetSize), Projection(), inputs, error);
		CHECK_MESSAGE(drawn, "the production caster did not record its draw: ", error);
		CHECK_MESSAGE(caster->last_draw_indirect(), "the draw took route ",
				String(GsSplatShadowCaster::indirect_route_name(caster->last_indirect_route())),
				", not the indirect one: the draw-command buffer would go unmeasured");
		observe();
		return drawn;
	};

	// Settle: whatever the harness freed before this case leaves the device first.
	for (uint32_t i = 0; i <= delay + 1; ++i) {
		if (!TestGaussianSplatting::gs_end_real_frame(rd)) { return; }
	}
	observe();
	REQUIRE(ledger.total() == 0);
	const uint64_t base = device_bytes();
	const auto compare = [&](const char *p_step) {
		const int64_t device_delta = int64_t(device_bytes()) - int64_t(base);
		const int64_t ledger_total = int64_t(ledger.total());
		MESSAGE("caster ledger ", String(p_step), ": device +", device_delta, " B, ledger ", ledger_total, " B (live ",
				int64_t(ledger.live_bytes()), ", retiring ", int64_t(ledger.retiring_bytes()), ")");
		CHECK_MESSAGE(device_delta == ledger_total, String(p_step), ": the device holds ", device_delta,
				" B more than before the caster, the route ledger counts ", ledger_total, " B for it");
		return device_delta;
	};

	// 1. The caster's first draw allocates its row casts, its deformation uniform, its view list and its draw commands.
	if (!draw(8, 4)) { return; }
	const int64_t first = compare("first draw");
	CHECK_MESSAGE(first > 0, "premise: the caster's first draw allocated no buffer bytes");
	CHECK_MESSAGE(first == int64_t(caster_bytes(8, 4)), "first draw: the device holds ", first, " B, the buffer sizes sum to ",
			int64_t(caster_bytes(8, 4)));
	CHECK(uint64_t(first) <= GsSplatShadowCaster::owned_buffer_bytes_upper_bound(8, 4));

	// Control: draws and frames without a size change move neither the device nor the ledger.
	for (int i = 0; i < 3; ++i) {
		if (!draw(8, 4) || !TestGaussianSplatting::gs_end_real_frame(rd)) { return; }
		observe();
	}
	CHECK(compare("control") == first);
	// A smaller list fits the buffers the caster holds: no device change, no ledger change.
	if (!draw(4, 2)) { return; }
	CHECK(compare("smaller draw") == first);

	// 2. Growth replaces the row-cast, view-list and draw-command buffers (48 records are more than twice the 4 held, so the
	// command buffer's geometric growth asks for exactly 48): the new ones are live at once, the old ones stay on the device
	// until their frame slot comes round again, and the ledger counts them as retiring meanwhile.
	if (!draw(64, 48)) { return; }
	const uint64_t retiring_after_growth = ledger.retiring_bytes();
	CHECK_MESSAGE(retiring_after_growth > 0, "premise: the growth replaced no caster buffer");
	compare("growth (replacement)");
	const uint64_t live_after_growth = ledger.live_bytes();
	CHECK_MESSAGE(live_after_growth == caster_bytes(64, 48), "growth: live ", int64_t(live_after_growth), " B, the buffer sizes sum to ",
			int64_t(caster_bytes(64, 48)));
	// The deformation uniform is kept; everything else of the first draw retires.
	CHECK_MESSAGE(retiring_after_growth == caster_bytes(8, 4) - sizeof(GsSplatShadowCaster::DeformationUniform), "growth: retiring ",
			int64_t(retiring_after_growth), " B");

	// Retirement of the replaced buffers: the device frees them first, the ledger one frame later, never before.
	const auto retire = [&](const char *p_step, uint64_t p_live, int &r_device_step, int &r_ledger_step) {
		String steps;
		for (uint32_t step = 1; step <= delay + 3; ++step) {
			if (!TestGaussianSplatting::gs_end_real_frame(rd)) { return false; }
			observe();
			const int64_t device_delta = int64_t(device_bytes()) - int64_t(base);
			const int64_t ledger_total = int64_t(ledger.total());
			steps += vformat("%d: device +%d, ledger %d (retiring %d); ", step, device_delta, ledger_total, int64_t(ledger.retiring_bytes()));
			CHECK_MESSAGE(ledger_total >= device_delta, String(p_step), " step ", step, ": the ledger counts fewer bytes than the device holds: ", steps);
			if (r_device_step < 0 && device_delta == int64_t(p_live)) { r_device_step = int(step); }
			if (r_ledger_step < 0 && ledger.retiring_bytes() == 0) { r_ledger_step = int(step); }
			if (r_ledger_step < 0 && r_device_step < 0) {
				CHECK_MESSAGE(ledger_total == device_delta, String(p_step), " step ", step, ": before the device frees, the ledger must equal it: ", steps);
			}
		}
		CHECK_MESSAGE(r_device_step > 0, String(p_step), ": the device never freed the caster's retired bytes: ", steps);
		CHECK_MESSAGE(r_ledger_step == r_device_step + 1, String(p_step), ": the ledger retired at step ", r_ledger_step, ", the device freed at step ",
				r_device_step, " (frame delay ", delay, ", the ledger keeps one frame of margin): ", steps);
		return true;
	};
	int device_step = -1, ledger_step = -1;
	if (!retire("growth retirement", live_after_growth, device_step, ledger_step)) { return; }
	CHECK(compare("after growth retirement") == int64_t(live_after_growth));

	// 3. The caster releases everything (GaussianSplatRenderer clears it at a device change and at teardown): all of it
	// retires, and the device and the ledger return to the baseline together.
	caster->clear();
	observe();
	CHECK_MESSAGE(ledger.live_bytes() == 0, "a cleared caster still reports ", int64_t(ledger.live_bytes()), " live bytes");
	CHECK_MESSAGE(ledger.retiring_bytes() == live_after_growth, "the clear retired ", int64_t(ledger.retiring_bytes()), " B of ",
			int64_t(live_after_growth), " live");
	compare("clear");
	device_step = -1;
	ledger_step = -1;
	if (!retire("clear retirement", 0, device_step, ledger_step)) { return; }
	CHECK(compare("after clear retirement") == 0);
	caster.reset();
}
