#pragma once

#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

// GPU tests that draw through production code taking its uniform sets from UniformSetCacheRD (GsSplatShadowCaster::draw)
// need the cache, which the RD-only harness does not create (renderer_compositor_rd.cpp does). This creates one the first
// time and keeps it for the process: deleting it would leave UniformSetCacheRD::singleton dangling (its destructor does not
// clear it) for the next test case, and buffers freed after it would still call its invalidation callback.
inline bool gs_test_ensure_uniform_set_cache() {
	if (!UniformSetCacheRD::get_singleton()) {
		memnew(UniformSetCacheRD);
	}
	return UniformSetCacheRD::get_singleton() != nullptr;
}
