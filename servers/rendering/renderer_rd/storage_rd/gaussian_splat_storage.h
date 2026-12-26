/**************************************************************************/
/*  gaussian_splat_storage.h                                              */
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
#include "core/templates/hash_set.h"
#include "core/templates/paged_array.h"
#include "core/templates/rid_owner.h"
#include "core/templates/vector.h"
#include "servers/rendering/storage/utilities.h"

#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED
#include "modules/gaussian_splatting/renderer/gaussian_splat_renderer.h"
#endif

namespace RendererRD {

class GaussianSplatStorage {
	struct GaussianSplat {
#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED
		Ref<GaussianSplatRenderer> renderer;
#endif
		// Instance-local bounds. The scene cull applies the instance transform (#1548).
		AABB aabb;
		// World-space bounds, for consumers that hold only the slot RID (HLOD shadow refresh).
		AABB world_aabb;
		// How far wind and effectors can move a splat out of world_aabb, in world units.
		real_t world_margin = 0.0;
		bool casts_shadow = false;
	};

        static GaussianSplatStorage *singleton;
        // #1161: slots are allocated on the scene thread and read and freed on the
        // render thread (thread_model=2), so the owner must be thread-safe, like the
        // FUNCRIDSPLIT owners in the other RD storages.
        mutable RID_Owner<GaussianSplat, true> gaussian_owner;
        // #1161: guards every read and write of a slot's fields and the slot free,
        // so a scene-thread setter cannot tear the Ref that render_scene() copies on
        // the render thread. Leaf lock: nothing is called out while it is held, and a
        // replaced or freed renderer Ref is dropped only after it is released.
        mutable Mutex slot_mutex;
        // Initialized slots, for gaussian_get_shadow_casters(). Guarded by slot_mutex; the owner's own list also names
        // allocated slots that are not initialized yet.
        HashSet<RID> initialized_slots;

public:
        static GaussianSplatStorage *get_singleton();

        GaussianSplatStorage();
        ~GaussianSplatStorage();

        RID gaussian_allocate();
        void gaussian_initialize(RID p_rid);
        void gaussian_free(RID p_rid);

        bool owns_gaussian(RID p_rid) const;

#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED
	void gaussian_set_renderer(RID p_rid, const Ref<GaussianSplatRenderer> &p_renderer);
	Ref<GaussianSplatRenderer> gaussian_get_renderer(RID p_rid) const;
#endif
	void gaussian_set_aabb(RID p_rid, const AABB &p_aabb);
	AABB gaussian_get_aabb(RID p_rid) const;
	void gaussian_set_world_aabb(RID p_rid, const AABB &p_aabb);
	AABB gaussian_get_world_aabb(RID p_rid) const;
	void gaussian_set_world_margin(RID p_rid, real_t p_margin);
	// The world bounds with that margin: no splat is drawn outside them. Bounds without a surface (unknown) stay as they are.
	AABB gaussian_get_drawn_world_aabb(RID p_rid) const;
	void gaussian_set_casts_shadow(RID p_rid, bool p_casts_shadow);
	bool gaussian_get_casts_shadow(RID p_rid) const;
#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED
	// Appends every slot that casts shadows and whose renderer belongs to p_scenario
	// (GaussianSplatRenderer::get_shadow_scenario()), on screen or not. Render thread, once per scene render.
	void gaussian_get_shadow_casters(RID p_scenario, PagedArray<RID> &r_slots) const;
	// One-route PR-5b (#1599): this scene render's directional cascades, exactly as the cull formed them for the shadow
	// passes that follow. Every shadow-casting HLOD renderer of p_scenario commits its light-view world cuts from them,
	// before any shadow pass of the frame (modules/gaussian_splatting/renderer/hlod_light_view_cut.h). Render thread.
	void gaussian_prepare_light_views(RID p_scenario, const gs_light_view_cut::FrameCascades &p_cascades) const;
#endif
};

} // namespace RendererRD
