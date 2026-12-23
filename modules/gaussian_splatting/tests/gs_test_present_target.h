/**************************************************************************/
/*  gs_test_present_target.h                                              */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/

#pragma once

#include "core/string/ustring.h"
#include "servers/rendering/renderer_rd/framebuffer_cache_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/material_storage.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_buffers_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/texture_storage.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/storage/render_scene_buffers.h"
#include "servers/rendering_server.h"

namespace TestGaussianSplatting {

// PR-11a-2b: a real present target for the doctest GPU harness.
//
// Under --gs-gpu-test the RenderingServer of a [SceneTree] case is the dummy rasterizer
// (tests/display_server_mock.h), so RendererRD::TextureStorage and RendererRD::MaterialStorage do not exist, no render
// target can be created and RenderSceneBuffersRD::configure() cannot run (it reads the target's VRS mode and allocates its
// samplers there). The runner's RenderingDevice is real, though (gs_gpu_test_runner.cpp _bootstrap_rd), and it is the
// device the GS renderer draws on. This helper creates the two RD storages on that device only while none exists, creates
// a render target of the requested size and configures RenderSceneBuffersRD on it, exactly as a viewport does
// (RendererViewport::_configure_3d_render_buffers). The GS renderer then sees what it sees in a window: a view with one
// view, an internal colour texture and a render target, so the HLOD route can provision its view, the compositor scratch
// establishes the route's byte ledger, and the view gets its lifetime identity (RenderFrameContextManager::acquire_hlod_identity).
//
// No product code is involved: every call is the engine's public RD storage API.
//
// The render target's framebuffer comes from FramebufferCacheRD (TextureStorage::RenderTarget::get_framebuffer(), read by
// the compositor's present path). Its destructor does not reset its singleton, so it cannot be created and destroyed per
// case: the first helper creates it, it lives for the rest of the run, and the GPU runner deletes it after the last case
// (gs_gpu_test_runner.cpp, before the device). It holds no entry between cases: each entry is a framebuffer of a target
// texture, and RD invalidates the entry when the helper frees the target.
//
// Lifetime: declare the helper BEFORE every renderer, node or fixture that can hold the buffers (the HLOD view set keeps
// only an ObjectID, but a renderer that is still alive could render again). It is destroyed after them: buffers first, then
// the render target, then the storages it created. A storage that existed before is never touched.
inline FramebufferCacheRD *&gs_test_owned_framebuffer_cache() {
	static FramebufferCacheRD *cache = nullptr;
	return cache;
}

// The GPU runner's teardown: deletes the cache a helper created (nothing when none did).
inline void gs_test_release_framebuffer_cache() {
	FramebufferCacheRD *&cache = gs_test_owned_framebuffer_cache();
	if (cache) {
		memdelete(cache);
		cache = nullptr;
	}
}

// PR-11a-3a: what a view configures beyond its size. The defaults are the single-size target of PR-11a-2b.
//   - internal_size / target_size: the 3D (internal) resolution and the presented (target) resolution. They differ when a
//     scaling_3d_mode is active, as in a viewport with 3D scaling (RenderSceneBuffersConfiguration).
//   - internal_format: the format of the buffers' internal colour texture, which is the texture the GS frame draws into
//     (GaussianSplatRenderer::_get_viewport_color_target). DATA_FORMAT_MAX keeps the engine's default,
//     RenderSceneBuffersRD::base_data_format (RGBA16F: an HDR view). RGBA8_UNORM gives an LDR view. The presented render
//     target itself stays RGBA8: an HDR render target asks RendererSceneRenderRD for its format, and there is none here.
struct GsTestPresentTargetConfig {
	Size2i internal_size;
	Size2i target_size; // (0, 0): the internal size.
	RS::ViewportScaling3DMode scaling_3d_mode = RS::VIEWPORT_SCALING_3D_MODE_OFF;
	RD::DataFormat internal_format = RD::DATA_FORMAT_MAX;
};

class GsTestPresentTarget {
	RendererRD::MaterialStorage *owned_material_storage = nullptr;
	RendererRD::TextureStorage *owned_texture_storage = nullptr;
	RID render_target;
	Ref<RenderSceneBuffersRD> buffers;
	Size2i size; // The presented (target) size.
	Size2i internal_size;
	String failure;

	void _release() {
		buffers.unref();
		RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
		if (render_target.is_valid() && texture_storage) {
			texture_storage->render_target_free(render_target);
		}
		render_target = RID();
		if (owned_texture_storage) {
			memdelete(owned_texture_storage);
			owned_texture_storage = nullptr;
		}
		if (owned_material_storage) {
			memdelete(owned_material_storage);
			owned_material_storage = nullptr;
		}
	}

public:
	explicit GsTestPresentTarget(const Size2i &p_size) :
			GsTestPresentTarget(GsTestPresentTargetConfig{ p_size, p_size }) {}

	explicit GsTestPresentTarget(const GsTestPresentTargetConfig &p_config) :
			size(p_config.target_size.x > 0 && p_config.target_size.y > 0 ? p_config.target_size : p_config.internal_size),
			internal_size(p_config.internal_size) {
		const Size2i p_size = size;
		if (p_size.x <= 0 || p_size.y <= 0 || internal_size.x <= 0 || internal_size.y <= 0) {
			failure = "present target size must be positive";
			return;
		}
		if (!RenderingDevice::get_singleton()) {
			failure = "no RenderingDevice (run under --gs-gpu-test)";
			return;
		}
		if (!FramebufferCacheRD::get_singleton() && !gs_test_owned_framebuffer_cache()) {
			gs_test_owned_framebuffer_cache() = memnew(FramebufferCacheRD);
		}
		if (!FramebufferCacheRD::get_singleton()) {
			failure = "FramebufferCacheRD unavailable";
			return;
		}
		// The two storages are created together or not at all: TextureStorage needs no MaterialStorage, but
		// RenderSceneBuffersRD allocates its samplers there and frees them in its destructor.
		if (!RendererRD::MaterialStorage::get_singleton()) {
			owned_material_storage = memnew(RendererRD::MaterialStorage);
		}
		if (!RendererRD::TextureStorage::get_singleton()) {
			owned_texture_storage = memnew(RendererRD::TextureStorage);
		}
		RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
		if (!texture_storage || !RendererRD::MaterialStorage::get_singleton()) {
			failure = "RD texture or material storage unavailable";
			_release();
			return;
		}
		render_target = texture_storage->render_target_create();
		if (!render_target.is_valid()) {
			failure = "render_target_create() returned an invalid RID";
			_release();
			return;
		}
		// LDR (RGBA8): an HDR target asks RendererSceneRenderRD for its colour format, and there is none here.
		texture_storage->render_target_set_use_hdr(render_target, false);
		texture_storage->render_target_set_transparent(render_target, false);
		texture_storage->render_target_set_size(render_target, p_size.x, p_size.y, 1);
		if (!texture_storage->render_target_get_rd_texture(render_target).is_valid()) {
			failure = "the render target has no RD colour texture";
			_release();
			return;
		}
		Ref<RenderSceneBuffersConfiguration> config;
		config.instantiate();
		config->set_render_target(render_target);
		config->set_internal_size(internal_size);
		config->set_target_size(p_size);
		config->set_scaling_3d_mode(p_config.scaling_3d_mode);
		config->set_view_count(1);
		buffers.instantiate();
		if (p_config.internal_format != RD::DATA_FORMAT_MAX) {
			buffers->set_base_data_format(p_config.internal_format); // Before configure(): it creates the colour texture.
		}
		buffers->configure(config.ptr());
		if (!buffers->has_internal_texture() || buffers->get_render_target() != render_target ||
				buffers->get_view_count() != 1 || buffers->get_internal_size() != internal_size ||
				buffers->get_target_size() != p_size) {
			failure = "RenderSceneBuffersRD::configure() produced no single-view internal colour texture on the target";
			_release();
			return;
		}
		// #1618: the scene depth a GS frame reads (per-splat scene-depth clip, depth-aware composite) is what the opaque
		// pass of a viewport frame left: cleared to the far plane where no mesh is. No GS pass writes it, so one clear
		// here holds for every frame drawn on this target.
		if (!clear_scene_depth()) {
			failure = "the scene depth of the buffers could not be cleared to the far plane";
			_release();
			return;
		}
	}

	~GsTestPresentTarget() { _release(); }

	GsTestPresentTarget(const GsTestPresentTarget &) = delete;
	GsTestPresentTarget &operator=(const GsTestPresentTarget &) = delete;

	// Gives the same render target and the same buffers another size, as a window resize does (RendererViewport keeps both and
	// configures them again). False: the target keeps a failure and is no longer valid.
	bool resize(const Size2i &p_size) {
		RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
		if (!is_valid() || !texture_storage || p_size.x <= 0 || p_size.y <= 0) { return false; }
		texture_storage->render_target_set_size(render_target, p_size.x, p_size.y, 1);
		Ref<RenderSceneBuffersConfiguration> config;
		config.instantiate();
		config->set_render_target(render_target);
		config->set_internal_size(p_size);
		config->set_target_size(p_size);
		config->set_view_count(1);
		buffers->configure(config.ptr());
		size = internal_size = p_size;
		if (!buffers->has_internal_texture() || buffers->get_internal_size() != p_size || !clear_scene_depth()) {
			failure = "the present target could not be resized";
			return false;
		}
		return true;
	}

	// Clears the presented target to black (a colour-attachment clear: the target has no copy-to usage), so the pixels of
	// the next frame are that frame's alone.
	bool clear_to_black() const {
		RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
		RenderingDevice *rd = RenderingDevice::get_singleton();
		if (!is_valid() || !texture_storage || !rd) { return false; }
		const RID framebuffer = texture_storage->render_target_get_rd_framebuffer(render_target);
		if (!framebuffer.is_valid()) { return false; }
		const Color black(0, 0, 0, 0);
		const RenderingDevice::DrawListID list = rd->draw_list_begin(framebuffer, RenderingDevice::DRAW_CLEAR_COLOR_0, VectorView<Color>(&black, 1));
		if (list == RenderingDevice::INVALID_ID) { return false; }
		rd->draw_list_end();
		return true;
	}

	// Clears the scene depth of the buffers to the far plane (reversed Z: 0.0), as the forward renderer's opaque pass does
	// before any GS draw of a viewport frame (RenderForwardClustered, DRAW_CLEAR_DEPTH with 0.0f). Without it the depth
	// texture RenderSceneBuffersRD::configure() created holds whatever the allocation held, and the per-splat scene-depth
	// clip (render_pipeline_stages.cpp, per_splat_depth_clip) cuts the splats against it: holes and stripes whose pattern
	// changes with the allocations made before, so colours looked state dependent (#1618). The constructor calls it.
	bool clear_scene_depth() const {
		RenderingDevice *rd = RenderingDevice::get_singleton();
		if (!buffers.is_valid() || !rd || !buffers->has_depth_texture()) { return false; }
		const RID depth = buffers->get_depth_texture();
		if (!depth.is_valid()) { return false; }
		// The framebuffer comes from FramebufferCacheRD (created above), which frees it with the depth texture: the recorded
		// clear runs when the device flushes its graph, so a framebuffer freed right after draw_list_end() would be gone by then.
		FramebufferCacheRD *cache = FramebufferCacheRD::get_singleton();
		const RID framebuffer = cache ? cache->get_cache(depth) : RID();
		if (!framebuffer.is_valid()) { return false; }
		const RenderingDevice::DrawListID list = rd->draw_list_begin(framebuffer, RenderingDevice::DRAW_CLEAR_DEPTH | RenderingDevice::DRAW_CLEAR_STENCIL,
				VectorView<Color>(), 0.0f, 0u);
		if (list == RenderingDevice::INVALID_ID) { return false; }
		rd->draw_list_end();
		return true;
	}

	// PR-11a-3a: the presented target's pixels (RGBA8, row-major, size() wide), read back from the device. Empty when they
	// cannot be read, or when the read does not hold exactly one RGBA8 texel per presented pixel.
	Vector<uint8_t> read_pixels() const {
		RendererRD::TextureStorage *texture_storage = RendererRD::TextureStorage::get_singleton();
		RenderingDevice *rd = RenderingDevice::get_singleton();
		if (!is_valid() || !texture_storage || !rd) { return Vector<uint8_t>(); }
		const RID texture = texture_storage->render_target_get_rd_texture(render_target);
		if (!texture.is_valid()) { return Vector<uint8_t>(); }
		const Vector<uint8_t> bytes = rd->texture_get_data(texture, 0);
		if (bytes.size() != int64_t(size.x) * size.y * 4) { return Vector<uint8_t>(); }
		return bytes;
	}

	// The presented target's pixels that are not black (RGBA8, read back from the device); -1 when it cannot be read.
	int64_t count_lit_pixels() const {
		const Vector<uint8_t> bytes = read_pixels();
		if (bytes.is_empty()) { return -1; }
		int64_t lit = 0;
		for (int64_t i = 0; i < int64_t(size.x) * size.y; ++i) {
			if (bytes[i * 4 + 0] != 0 || bytes[i * 4 + 1] != 0 || bytes[i * 4 + 2] != 0) { ++lit; }
		}
		return lit;
	}

	bool is_valid() const { return failure.is_empty() && buffers.is_valid(); }
	const String &get_failure() const { return failure; }
	const Ref<RenderSceneBuffersRD> &get_buffers() const { return buffers; }
	RID get_render_target() const { return render_target; }
	Size2i get_size() const { return size; }
	Size2i get_internal_size() const { return internal_size; }
	// True when this helper created the RD storages (the dummy-rasterizer harness); false when a real RD renderer owns them.
	bool owns_storages() const { return owned_texture_storage != nullptr || owned_material_storage != nullptr; }
};

} // namespace TestGaussianSplatting
