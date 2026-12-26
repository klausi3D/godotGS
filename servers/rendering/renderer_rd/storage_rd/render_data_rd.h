/**************************************************************************/
/*  render_data_rd.h                                                      */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#pragma once

#include "modules/modules_enabled.gen.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_buffers_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_data_rd.h"
#include "servers/rendering/storage/render_data.h"
#include "core/templates/local_vector.h"

#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED
#include "core/object/ref_counted.h"
#endif

#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED
#include "modules/gaussian_splatting/renderer/gaussian_splat_renderer.h"
#endif

class RenderDataRD : public RenderData {
	GDCLASS(RenderDataRD, RenderData);

public:
	// Access methods to expose data externally
	virtual Ref<RenderSceneBuffers> get_render_scene_buffers() const override;
	virtual RenderSceneData *get_render_scene_data() const override;

	virtual RID get_environment() const override;
	virtual RID get_camera_attributes() const override;

	// Members are publicly accessible within the render engine.
	Ref<RenderSceneBuffersRD> render_buffers;
	RenderSceneDataRD *scene_data = nullptr;

	const PagedArray<RenderGeometryInstance *> *instances = nullptr;
	const PagedArray<RID> *lights = nullptr;
	const PagedArray<RID> *reflection_probes = nullptr;
        const PagedArray<RID> *voxel_gi_instances = nullptr;
        const PagedArray<RID> *decals = nullptr;
        const PagedArray<RID> *lightmaps = nullptr;
	const PagedArray<RID> *fog_volumes = nullptr;
        const PagedArray<RID> *gaussian_splats = nullptr;
#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED
	LocalVector<Ref<GaussianSplatRenderer>> gaussian_splat_renderers;
	LocalVector<Ref<GaussianSplatRenderer>> gaussian_shadow_renderers;
	// Renderers at this index and after are in gaussian_shadow_renderers only through an off-screen caster (no on-screen
	// instance casts): their passes draw only what reaches the light view, and skip and count the rest.
	uint32_t gaussian_shadow_offscreen_begin = UINT32_MAX;
	// GPU-001 Option B (pre-tonemap/pre-upscale composite contract): set by the
	// forward-clustered renderer immediately before it runs the Gaussian-splat
	// render+composite at the pre-upscale seam (before FSR2/MetalFX/TAA consume
	// the internal color texture and before tonemap). Consumed by
	// (a) RendererSceneRenderRD::render_scene to skip the legacy post-scene
	// composite hook, and (b) the module's OutputCompositor to pin the composite
	// destination to the internal scene buffer and decode the LDR sRGB splat
	// source into the linear scene encoding. Stays false on renderers without the
	// pre-upscale seam (forward mobile), for multiview, and for reflection
	// probes — those keep the legacy post-scene composite path.
	bool gaussian_composite_pre_upscale = false;
	// #1859: set when the splats are composited between transparent objects. The module composites into
	// gaussian_composite_target instead of the internal scene buffer, tests against gaussian_scene_depth (if it is valid)
	// instead of the scene depth buffer, writes the depth of the splats into gaussian_splat_depth_framebuffer, and sets
	// gaussian_splats_composited when a renderer drew something.
	RID gaussian_composite_target;
	RID gaussian_scene_depth;
	RID gaussian_splat_depth_framebuffer;
	int64_t gaussian_splat_depth_prepare_format = -1; // Without that framebuffer: its format, so that the pipeline is ready in time.
	bool gaussian_splats_composited = false;
	bool gaussian_ssil_copy_made = false; // The copy that SSIL reads was made before the splats.
#endif
	RID environment;
	RID camera_attributes;
	RID compositor;
	RID shadow_atlas;
	RID occluder_debug_tex;
	RID reflection_atlas;
	RID reflection_probe;
	int reflection_probe_pass = 0;

	RID cluster_buffer;
	uint32_t cluster_size = 0;
	uint32_t cluster_max_elements = 0;

	uint32_t directional_light_count = 0;
	bool directional_light_soft_shadows = false;

	bool lightmap_bicubic_filter = false;

	RenderingMethod::RenderInfo *render_info = nullptr;

	/* Viewport data */
	bool transparent_bg = false;
	Rect2i render_region;

	/* Shadow data */
	const RendererSceneRender::RenderShadowData *render_shadows = nullptr;
	int render_shadow_count = 0;

	LocalVector<int> cube_shadows;
	LocalVector<int> shadows;
	LocalVector<int> directional_shadows;

	/* GI info */
	const RendererSceneRender::RenderSDFGIData *render_sdfgi_regions = nullptr;
	int render_sdfgi_region_count = 0;
	const RendererSceneRender::RenderSDFGIUpdateData *sdfgi_update_data = nullptr;

	uint32_t voxel_gi_count = 0;
};
