#ifndef GS_HLOD_TRANSPARENT_ORDER_BUDGET_H
#define GS_HLOD_TRANSPARENT_ORDER_BUDGET_H

#include "hlod_budget_classes.h"
#include "transparent_order_stats.h"

#include "core/string/string_name.h"
#include "core/templates/local_vector.h"
#include "core/templates/rid.h"

#include <cstdint>

// #1859: the textures that sort the splats against transparent objects are part of the memory budget of the route. The world, the
// views and the objects come first: what does not fit is drawn in the old order, the splats over the objects in front of them.
namespace gs_hlod_budget {

enum class TransparentOrderStep : uint8_t {
	DRAW, // The textures fit now.
	WAIT, // Freed memory is still in use, or a pool is on its way: ask again in the next picture.
	SHRINK_POOL, // A smaller pool, built beside the drawing one, makes the room.
	REFUSE, // There is no room without giving up what is drawn.
};

struct TransparentOrderRequest {
	uint64_t limit = 0;
	uint64_t held_bytes = 0; // Everything of the route on the device, freed bytes that are still in use included.
	uint64_t needed_bytes = 0; // The new textures, and what the frame has to allocate besides.
	uint64_t pool_bytes = 0; // The drawing pool, if it can become smaller.
	uint64_t smallest_pool_bytes = 0; // What the smallest one takes.
	bool settling = false; // Freed bytes or another pool are pending: the numbers change by themselves.
	bool gave_way = false; // A smaller pool was built for this already.
};

// Never over the limit, not even for the moment in which both pools exist.
inline TransparentOrderStep transparent_order_step(const TransparentOrderRequest &p_in) {
	const auto fits = [&](uint64_t p_held, uint64_t p_more) { return p_held <= p_in.limit && p_more <= p_in.limit - p_held; };
	if (fits(p_in.held_bytes, p_in.needed_bytes)) { return TransparentOrderStep::DRAW; }
	if (p_in.settling) { return TransparentOrderStep::WAIT; }
	if (p_in.gave_way || p_in.smallest_pool_bytes >= p_in.pool_bytes || p_in.pool_bytes > p_in.held_bytes ||
			!fits(p_in.held_bytes, p_in.smallest_pool_bytes) ||
			!fits(p_in.held_bytes - p_in.pool_bytes + p_in.smallest_pool_bytes, p_in.needed_bytes)) { return TransparentOrderStep::REFUSE; }
	return TransparentOrderStep::SHRINK_POOL;
}

struct TransparentOrder {
	struct View {
		uint64_t buffers = 0; // The object id of its RenderSceneBuffersRD.
		StringName scope;
		RID texture;
		uint64_t bytes = 0; // Measured.
	};
	LocalVector<View> views;
	uint64_t live_bytes = 0;
	uint64_t freed_bytes = 0; // In total.
	uint64_t reserve_bytes = 0; // ClassInputs::transparent_order_bytes of the next admission: the textures, or those a view asked for.
	uint64_t yield_bytes = 0; // The pool has to leave this much room; 0: none has to give way.
	bool gave_way = false;
	bool release = false; // Free the textures as soon as no view of the frame uses them.
	uint64_t used_server_frame = UINT64_MAX;
	uint64_t asked_msec = 0;
	gs_transparent_order::RetryHold hold;
	uint64_t refused_price = 0; // The hold is for this price; 0: for any.
	bool ask_when_free = false; // Given up while freed bytes were still in use: the hold ends with them, see give_up().
	uint64_t asked_early_msec = 0; // The last time it did; 0: never.
	uint64_t refusals = 0;
	uint64_t waits = 0;
	uint64_t pool_yields = 0;
	uint64_t releases = 0;

	bool may_ask(uint64_t p_price, uint64_t p_now_msec) const {
		return hold.may_try(p_now_msec) || (refused_price != 0 && refused_price != p_price);
	}
	void stop_waiting() {
		yield_bytes = 0;
		gave_way = false;
	}
	void refuse(uint64_t p_price, uint64_t p_now_msec) {
		hold.record_failure(p_now_msec);
		refused_price = p_price;
		ask_when_free = false;
		stop_waiting();
		++refusals;
	}
	// The memory is needed for something else. While freed bytes are still in use (#1949) nobody knows if it is really short: then a
	// view asks again once they are gone. Only once in a hold: if the memory is short, the hold stays.
	void give_up(bool p_settling, uint64_t p_now_msec) {
		refuse(0u, p_now_msec);
		ask_when_free = p_settling && (asked_early_msec == 0 || p_now_msec >= asked_early_msec + gs_transparent_order::RetryHold::HOLD_MSEC);
	}
	void settled(uint64_t p_now_msec) {
		if (!ask_when_free) { return; }
		ask_when_free = false;
		asked_early_msec = MAX(p_now_msec, uint64_t(1));
		hold = gs_transparent_order::RetryHold();
	}
	void pool_replaced() {
		gave_way = gave_way || yield_bytes != 0;
		yield_bytes = 0;
	}
	// The reserve outlives a pane of glass that comes and goes: without that, the pool would be rebuilt each time.
	bool reserve_expired(uint64_t p_now_msec) const {
		return reserve_bytes > live_bytes && (!hold.may_try(p_now_msec) || p_now_msec >= asked_msec + gs_transparent_order::RetryHold::HOLD_MSEC);
	}
};

} // namespace gs_hlod_budget

#endif // GS_HLOD_TRANSPARENT_ORDER_BUDGET_H
