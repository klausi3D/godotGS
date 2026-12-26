/**************************************************************************/
/*  gaussian_splat_storage.cpp                                            */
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

#include "gaussian_splat_storage.h"

using namespace RendererRD;

GaussianSplatStorage *GaussianSplatStorage::singleton = nullptr;

GaussianSplatStorage *GaussianSplatStorage::get_singleton() {
        return singleton;
}

GaussianSplatStorage::GaussianSplatStorage() {
        ERR_FAIL_COND(singleton != nullptr);
        singleton = this;
}

GaussianSplatStorage::~GaussianSplatStorage() {
        singleton = nullptr;
}

RID GaussianSplatStorage::gaussian_allocate() {
        return gaussian_owner.allocate_rid();
}

void GaussianSplatStorage::gaussian_initialize(RID p_rid) {
        gaussian_owner.initialize_rid(p_rid, GaussianSplat());
        MutexLock lock(slot_mutex);
        initialized_slots.insert(p_rid);
}

void GaussianSplatStorage::gaussian_free(RID p_rid) {
#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED
        // Dropped after the lock is released: ~GaussianSplatRenderer can block on a
        // render-thread dispatch, and the render thread takes this lock in
        // render_scene().
        Ref<GaussianSplatRenderer> released;
#endif
        MutexLock lock(slot_mutex);
#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED
        GaussianSplat *splat = gaussian_owner.get_or_null(p_rid);
        if (splat) {
                released = splat->renderer;
                splat->renderer.unref();
        }
#endif
        initialized_slots.erase(p_rid);
        gaussian_owner.free(p_rid);
}

bool GaussianSplatStorage::owns_gaussian(RID p_rid) const {
        return gaussian_owner.owns(p_rid);
}

#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED
void GaussianSplatStorage::gaussian_set_renderer(RID p_rid, const Ref<GaussianSplatRenderer> &p_renderer) {
        const AABB renderer_aabb = p_renderer.is_valid() ? p_renderer->get_aabb() : AABB();
        // Dropped after the lock is released, as in gaussian_free().
        Ref<GaussianSplatRenderer> previous;
        MutexLock lock(slot_mutex);
        GaussianSplat *splat = gaussian_owner.get_or_null(p_rid);
        ERR_FAIL_NULL(splat);
        previous = splat->renderer;
        splat->renderer = p_renderer;
        if (p_renderer.is_valid()) {
                splat->aabb = renderer_aabb;
        }
}

Ref<GaussianSplatRenderer> GaussianSplatStorage::gaussian_get_renderer(RID p_rid) const {
        MutexLock lock(slot_mutex);
        const GaussianSplat *splat = gaussian_owner.get_or_null(p_rid);
        ERR_FAIL_NULL_V(splat, Ref<GaussianSplatRenderer>());
        return splat->renderer;
}
#endif

void GaussianSplatStorage::gaussian_set_aabb(RID p_rid, const AABB &p_aabb) {
        MutexLock lock(slot_mutex);
        GaussianSplat *splat = gaussian_owner.get_or_null(p_rid);
        ERR_FAIL_NULL(splat);
        splat->aabb = p_aabb;
}

AABB GaussianSplatStorage::gaussian_get_aabb(RID p_rid) const {
	MutexLock lock(slot_mutex);
	const GaussianSplat *splat = gaussian_owner.get_or_null(p_rid);
	ERR_FAIL_NULL_V(splat, AABB());
	return splat->aabb;
}

void GaussianSplatStorage::gaussian_set_world_aabb(RID p_rid, const AABB &p_aabb) {
	MutexLock lock(slot_mutex);
	GaussianSplat *splat = gaussian_owner.get_or_null(p_rid);
	ERR_FAIL_NULL(splat);
	splat->world_aabb = p_aabb;
}

AABB GaussianSplatStorage::gaussian_get_world_aabb(RID p_rid) const {
	MutexLock lock(slot_mutex);
	const GaussianSplat *splat = gaussian_owner.get_or_null(p_rid);
	ERR_FAIL_NULL_V(splat, AABB());
	return splat->world_aabb;
}

void GaussianSplatStorage::gaussian_set_world_margin(RID p_rid, real_t p_margin) {
	MutexLock lock(slot_mutex);
	GaussianSplat *splat = gaussian_owner.get_or_null(p_rid);
	ERR_FAIL_NULL(splat);
	splat->world_margin = p_margin;
}

AABB GaussianSplatStorage::gaussian_get_drawn_world_aabb(RID p_rid) const {
	MutexLock lock(slot_mutex);
	const GaussianSplat *splat = gaussian_owner.get_or_null(p_rid);
	ERR_FAIL_NULL_V(splat, AABB());
	return splat->world_aabb.has_surface() ? splat->world_aabb.grow(splat->world_margin) : splat->world_aabb;
}

void GaussianSplatStorage::gaussian_set_casts_shadow(RID p_rid, bool p_casts_shadow) {
	MutexLock lock(slot_mutex);
	GaussianSplat *splat = gaussian_owner.get_or_null(p_rid);
	ERR_FAIL_NULL(splat);
	splat->casts_shadow = p_casts_shadow;
}

bool GaussianSplatStorage::gaussian_get_casts_shadow(RID p_rid) const {
	MutexLock lock(slot_mutex);
	const GaussianSplat *splat = gaussian_owner.get_or_null(p_rid);
	ERR_FAIL_NULL_V(splat, false);
	return splat->casts_shadow;
}

#ifdef MODULE_GAUSSIAN_SPLATTING_ENABLED
void GaussianSplatStorage::gaussian_get_shadow_casters(RID p_scenario, PagedArray<RID> &r_slots) const {
	if (!p_scenario.is_valid()) {
		return;
	}
	// Copy under the leaf lock, decide after it: no renderer call while slot_mutex is held. The Refs are dropped after
	// the lock is released, as in gaussian_free().
	LocalVector<RID> slots;
	LocalVector<Ref<GaussianSplatRenderer>> renderers;
	{
		MutexLock lock(slot_mutex);
		for (const RID &rid : initialized_slots) {
			const GaussianSplat *splat = gaussian_owner.get_or_null(rid);
			if (splat && splat->casts_shadow && splat->renderer.is_valid()) {
				slots.push_back(rid);
				renderers.push_back(splat->renderer);
			}
		}
	}
	for (uint32_t i = 0; i < slots.size(); i++) {
		if (renderers[i]->get_shadow_scenario() == p_scenario) {
			r_slots.push_back(slots[i]);
		}
	}
}

void GaussianSplatStorage::gaussian_prepare_light_views(RID p_scenario, const gs_light_view_cut::FrameCascades &p_cascades) const {
	if (!p_scenario.is_valid()) {
		return;
	}
	// As gaussian_get_shadow_casters(): copy under the leaf lock, call the renderers after it, once per shared renderer.
	LocalVector<Ref<GaussianSplatRenderer>> renderers;
	{
		MutexLock lock(slot_mutex);
		for (const RID &rid : initialized_slots) {
			const GaussianSplat *splat = gaussian_owner.get_or_null(rid);
			if (splat && splat->casts_shadow && splat->renderer.is_valid() && !renderers.has(splat->renderer)) {
				renderers.push_back(splat->renderer);
			}
		}
	}
	for (const Ref<GaussianSplatRenderer> &renderer : renderers) {
		if (renderer->get_shadow_scenario() == p_scenario && renderer->uses_hlod_shadow_casters()) {
			renderer->prepare_hlod_light_views(p_cascades);
		}
	}
}
#endif
