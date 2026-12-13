#ifndef GS_ROUTE_RETIRE_SCOPE_H
#define GS_ROUTE_RETIRE_SCOPE_H

// PR-11a-3c3 (plan section 4, K2): how an owner of HLOD route resources counts what it frees, for the route-owned ledger
// (RouteOwnedLedger in device_vram_ledger.h).
//
// RenderingDevice counts a buffer or texture in get_memory_usage() the moment it is created, and uncounts it only when it is
// destroyed, frames after free() (rendering_device.cpp, _free_pending_resources). So inside one mutating call of an owner,
// the device counter's growth is exactly what the call allocated, and
//     freed = live_before + allocated - live_after
// is what the call freed, whatever mix of free and create it ran (a reallocation of equal size included, which a drop of the
// live bytes alone cannot see). The scope adds that to the owner's cumulative freed counter. Nested scopes of the same owner
// count once (the outermost). A device that changed in between counts nothing (its resources are gone with it).
//
// Render thread only, like every allocation it measures.

#include "servers/rendering/rendering_device.h"

#include <cstdint>
#include <functional>

class RouteRetireScope {
	RenderingDevice *rd = nullptr;
	uint64_t &freed_total;
	uint32_t &depth;
	std::function<uint64_t()> live;
	uint64_t live_before = 0;
	uint64_t device_before = 0;
	bool outer = false;

	static uint64_t device_bytes(RenderingDevice *p_rd) {
		return p_rd ? p_rd->get_memory_usage(RenderingDevice::MEMORY_BUFFERS) + p_rd->get_memory_usage(RenderingDevice::MEMORY_TEXTURES) : 0u;
	}

public:
	RouteRetireScope(RenderingDevice *p_rd, uint64_t &r_freed_total, uint32_t &r_depth, std::function<uint64_t()> p_live) :
			rd(p_rd), freed_total(r_freed_total), depth(r_depth), live(std::move(p_live)) {
		outer = depth++ == 0;
		if (outer && rd) {
			live_before = live();
			device_before = device_bytes(rd);
		}
	}
	RouteRetireScope(const RouteRetireScope &) = delete;
	RouteRetireScope &operator=(const RouteRetireScope &) = delete;
	~RouteRetireScope() {
		--depth;
		if (!outer || !rd) { return; }
		const uint64_t device_after = device_bytes(rd);
		// A destruction inside the call (a device teardown) lowers the counter: nothing can be attributed then.
		if (device_after < device_before) { return; }
		const uint64_t allocated = device_after - device_before;
		const uint64_t live_after = live();
		if (live_before > UINT64_MAX - allocated) { return; }
		const uint64_t held = live_before + allocated;
		if (held > live_after) { freed_total += held - live_after; }
	}
};

#endif // GS_ROUTE_RETIRE_SCOPE_H
