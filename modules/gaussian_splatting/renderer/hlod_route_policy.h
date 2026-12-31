/**
 * @file hlod_route_policy.h
 * @brief When the HLOD route tries again what it refused (one-route plan v2, PR 1.2a).
 */

#ifndef GS_HLOD_ROUTE_POLICY_H
#define GS_HLOD_ROUTE_POLICY_H

#include "hlod_route_clock.h"

#include <cstdint>

// One rule for every refusal of the route, in place of one latch per mechanism:
//   1. A change of what the attempt prices (the Fingerprint) is tried at once, and starts a new series.
//   2. The same Fingerprint is tried again only after a wait in publication attempts, which doubles with every refusal of the
//      same cause (first_wait, 2 x, 4 x ... up to max_wait). Another cause starts a new series.
//   3. A success ends the series.
//
//   phase \ event   decide(same, before due)  decide(same, due)  decide(new fingerprint)  refused()             admitted()
//   OPEN            TRY                       TRY                TRY                      WAITING, streak 1     OPEN
//   WAITING         WAIT                      TRYING, RETRY      OPEN, TRY                WAITING, streak 1 (*) OPEN
//   TRYING          TRY                       TRY                OPEN, TRY                WAITING, streak + 1   OPEN
//   (*) something else was refused while the series waited: the wait starts over.
//
// Attempts in N publication attempts of one series: at most log2(N) + 1 while the wait doubles; from max_wait on one more in
// every max_wait attempts (the limit bounds how late a recovery that changes no fingerprint is noticed).
//
// What is NOT a refusal of a series, and stays with the publisher (resident_instance_contract_publisher.cpp):
//   - a view refused by calculation (hlod_view_size_memory_limit, #1716): builds nothing, so it may repeat in every attempt; it
//     is no brake and ends the brake series;
//   - the one refinement of a re-priced pool (#1716): an optional rebuild that waits for freed bytes, in DeviceFrame;
//   - the light view that leaves its shadow rows unlatched (#1714): a due retry asks for it, the policy only keeps it due;
//   - a hold of a frame over budget: decided before the series is asked, and neither consults nor changes it.
//
// Pure: no RenderingDevice, no engine singletons. Only states with a user are here: the brake series and the object admission.
// PR 1.2b adds the admitted kind and capacity (G and overlap readmission, hysteresis, splat latch), and the splat cap and the
// device to the fingerprint; PR 1.3 the view set in place of one view size; PR 1.7 the replacing candidate (ready commit).
namespace gs_hlod_route_policy {

using RouteAttempt = gs_hlod_route_clock::RouteAttempt;

// What an attempt prices. Only changes from outside the attempt belong here: a value the attempt itself moves (the grid it
// releases, the bundle's instance generation) would end its own wait in every attempt. `objects` is the director's ASSET
// generation, never its row generation, which every transform update and frustum flip moves.
struct Fingerprint {
	uint64_t world = 0; // Snapshot instance id.
	uint64_t limit = 0; // The G setting (or its test override).
	uint64_t view = 0; // The size the frame asks for.
	uint64_t objects = 0;
	uint32_t detail_cap = 0;
	uint32_t detail_atlas_mb = 0;
	uint32_t detail_owned_mb = 0;
	bool detail_quantized = false;

	friend constexpr bool operator==(const Fingerprint &p_a, const Fingerprint &p_b) {
		return p_a.world == p_b.world && p_a.limit == p_b.limit && p_a.view == p_b.view && p_a.objects == p_b.objects &&
				p_a.detail_cap == p_b.detail_cap && p_a.detail_atlas_mb == p_b.detail_atlas_mb &&
				p_a.detail_owned_mb == p_b.detail_owned_mb && p_a.detail_quantized == p_b.detail_quantized;
	}
	friend constexpr bool operator!=(const Fingerprint &p_a, const Fingerprint &p_b) { return !(p_a == p_b); }
};

// Waits in publication attempts.
struct Backoff {
	uint32_t first_wait = 1;
	uint32_t max_wait = 64;

	constexpr uint32_t wait(uint32_t p_streak) const {
		uint64_t length = first_wait > 0 ? first_wait : 1u;
		for (uint32_t i = 1; i < p_streak && length < max_wait; ++i) { length *= 2u; }
		return uint32_t(length < max_wait ? length : max_wait);
	}
};

// The brake series (P-M6) and the object admission (review M2). The admission's first wait is the device's frame delay + 1: a
// rebuild's frees count against the route until the device has carried them out.
static constexpr Backoff BRAKE_BACKOFF{ 1, 64 };
static constexpr uint32_t ADMISSION_MAX_WAIT = 240;

enum class Phase : uint8_t {
	OPEN, // Nothing refused.
	WAITING, // Refused; the wait runs.
	TRYING, // Refused before; the wait is over and the retry is this attempt (or the first that can make one).
};

enum class Decision : uint8_t {
	TRY, // No wait stands in the way.
	RETRY, // The wait ended with this attempt.
	WAIT, // Repeat the refusal; build nothing.
};

// One series of refusals. Render thread only.
class RetrySeries {
	Phase phase_now = Phase::OPEN;
	Fingerprint key;
	uint32_t cause_now = 0;
	uint32_t streak_now = 0; // Refusals in a row of one cause and one fingerprint.
	uint32_t wait_now = 0;
	RouteAttempt due_at;

public:
	Phase phase() const { return phase_now; }
	bool waiting() const { return phase_now == Phase::WAITING; }
	uint32_t cause() const { return cause_now; }
	const uint32_t &streak() const { return streak_now; }
	const uint32_t &wait_length() const { return wait_now; }
	const RouteAttempt &due() const { return due_at; }
	const Fingerprint &fingerprint() const { return key; }

	// Before an attempt. p_can_try = false: the attempt could not carry a retry out (no render target, shadow rows already
	// latched); a due retry stays due.
	Decision decide(const Fingerprint &p_key, RouteAttempt p_now, bool p_can_try = true) {
		if (phase_now == Phase::OPEN) { return Decision::TRY; }
		if (p_key != key) {
			admitted();
			return Decision::TRY;
		}
		if (phase_now == Phase::TRYING) { return Decision::TRY; }
		if (!p_can_try || p_now < due_at) { return Decision::WAIT; }
		phase_now = Phase::TRYING;
		return Decision::RETRY;
	}

	// The attempt p_now was refused for p_cause.
	void refused(const Fingerprint &p_key, uint32_t p_cause, RouteAttempt p_now, const Backoff &p_backoff) {
		const bool again = phase_now == Phase::TRYING && p_key == key && p_cause == cause_now;
		streak_now = again ? streak_now + 1u : 1u;
		key = p_key;
		cause_now = p_cause;
		wait_now = p_backoff.wait(streak_now);
		due_at = p_now.after(wait_now);
		phase_now = Phase::WAITING;
	}

	// The attempt succeeded, or the cause went away by itself.
	void admitted() { *this = RetrySeries(); }
};

} // namespace gs_hlod_route_policy

#endif // GS_HLOD_ROUTE_POLICY_H
