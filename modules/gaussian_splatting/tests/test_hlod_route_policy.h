#pragma once

#include "test_macros.h"

#include "../renderer/hlod_route_policy.h"

// PR 1.2a (one-route plan v2): the whole state table of the retry rule, and its bound on the number of attempts.
namespace TestHlodRoutePolicy {

using namespace gs_hlod_route_policy;

static constexpr uint32_t CAUSE_A = 3, CAUSE_B = 7;
static constexpr Backoff BRAKE = BRAKE_BACKOFF;

static Fingerprint price() { return Fingerprint{ 11, 22, 33, 44 }; }

// A series in the given phase: refused once at attempt 100 (due at 100 + wait), or that and its wait over.
static RetrySeries series_in(Phase p_phase, const Backoff &p_backoff = BRAKE) {
	RetrySeries series;
	if (p_phase == Phase::OPEN) { return series; }
	series.refused(price(), CAUSE_A, RouteAttempt(100), p_backoff);
	if (p_phase == Phase::TRYING) { series.decide(price(), series.due()); }
	return series;
}

TEST_CASE("[GaussianSplatting][HLOD][RoutePolicy] decide: every phase against the same and a new fingerprint, before and at the due attempt") {
	const Backoff backoff{ 4, 64 };
	struct Row {
		Phase phase;
		bool same;
		uint64_t at;
		bool can_try;
		Decision decision;
		Phase after;
	};
	const Row rows[] = {
		{ Phase::OPEN, true, 101, true, Decision::TRY, Phase::OPEN },
		{ Phase::OPEN, false, 101, true, Decision::TRY, Phase::OPEN },
		{ Phase::OPEN, true, 101, false, Decision::TRY, Phase::OPEN },
		{ Phase::WAITING, true, 101, true, Decision::WAIT, Phase::WAITING },
		{ Phase::WAITING, true, 103, true, Decision::WAIT, Phase::WAITING }, // One attempt early.
		{ Phase::WAITING, true, 104, true, Decision::RETRY, Phase::TRYING }, // Due.
		{ Phase::WAITING, true, 900, true, Decision::RETRY, Phase::TRYING },
		{ Phase::WAITING, true, 104, false, Decision::WAIT, Phase::WAITING }, // Due, but nothing can be drawn.
		{ Phase::WAITING, false, 101, true, Decision::TRY, Phase::OPEN }, // Rule 1: at once.
		{ Phase::WAITING, false, 101, false, Decision::TRY, Phase::OPEN },
		{ Phase::TRYING, true, 105, true, Decision::TRY, Phase::TRYING },
		{ Phase::TRYING, true, 105, false, Decision::TRY, Phase::TRYING },
		{ Phase::TRYING, false, 105, true, Decision::TRY, Phase::OPEN },
	};
	for (const Row &row : rows) {
		RetrySeries series = series_in(row.phase, backoff);
		REQUIRE(series.phase() == row.phase);
		Fingerprint key = price();
		if (!row.same) { ++key.objects; }
		const Decision decision = series.decide(key, RouteAttempt(row.at), row.can_try);
		CHECK_MESSAGE(decision == row.decision, "phase ", int(row.phase), " same ", row.same, " at ", row.at, " can_try ", row.can_try, ": decision ", int(decision));
		CHECK_MESSAGE(series.phase() == row.after, "phase ", int(row.phase), " same ", row.same, " at ", row.at, " can_try ", row.can_try, ": phase after ", int(series.phase()));
	}
}

TEST_CASE("[GaussianSplatting][HLOD][RoutePolicy] refused: every phase with the same and another cause or fingerprint") {
	struct Row {
		Phase phase;
		bool same_cause;
		bool same_key;
		uint32_t streak;
	};
	const Row rows[] = {
		{ Phase::OPEN, true, true, 1 },
		{ Phase::WAITING, true, true, 1 }, // Refused beside the waiting series: the wait starts over.
		{ Phase::WAITING, false, true, 1 },
		{ Phase::WAITING, true, false, 1 },
		{ Phase::TRYING, true, true, 2 }, // Rule 2: only the refused retry of the same cause backs off.
		{ Phase::TRYING, false, true, 1 },
		{ Phase::TRYING, true, false, 1 },
	};
	for (const Row &row : rows) {
		RetrySeries series = series_in(row.phase);
		Fingerprint key = price();
		if (!row.same_key) { ++key.world; }
		const uint32_t cause = row.same_cause ? CAUSE_A : CAUSE_B;
		series.refused(key, cause, RouteAttempt(200), BRAKE);
		CHECK_MESSAGE(series.streak() == row.streak, "phase ", int(row.phase), " cause ", row.same_cause, " key ", row.same_key, ": streak ", series.streak());
		CHECK(series.waiting());
		CHECK(series.cause() == cause);
		CHECK(series.fingerprint() == key);
		CHECK(series.due() == RouteAttempt(200).after(BRAKE.wait(row.streak)));
	}
}

TEST_CASE("[GaussianSplatting][HLOD][RoutePolicy] admitted: every phase returns to OPEN and the next refusal starts over") {
	for (const Phase phase : { Phase::OPEN, Phase::WAITING, Phase::TRYING }) {
		RetrySeries series = series_in(phase);
		series.admitted();
		CHECK(series.phase() == Phase::OPEN);
		CHECK(series.streak() == 0);
		CHECK_FALSE(series.due().is_set());
		CHECK(series.decide(price(), RouteAttempt(101)) == Decision::TRY);
		series.refused(price(), CAUSE_A, RouteAttempt(101), BRAKE);
		CHECK(series.streak() == 1);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][RoutePolicy] fingerprint: every field alone ends the wait") {
	for (int field = 0; field < 4; ++field) {
		RetrySeries series = series_in(Phase::WAITING, Backoff{ 64, 64 });
		Fingerprint key = price();
		uint64_t *fields[] = { &key.world, &key.limit, &key.view, &key.objects };
		CHECK(series.decide(key, RouteAttempt(101)) == Decision::WAIT);
		++*fields[field];
		CHECK_MESSAGE(series.decide(key, RouteAttempt(102)) == Decision::TRY, "field ", field);
	}
}

TEST_CASE("[GaussianSplatting][HLOD][RoutePolicy] backoff: the wait doubles from the first wait and stops at its limit") {
	const uint32_t brake[] = { 1, 2, 4, 8, 16, 32, 64, 64, 64 };
	for (uint32_t i = 0; i < 9; ++i) { CHECK_MESSAGE(BRAKE.wait(i + 1) == brake[i], "brake streak ", i + 1, ": ", BRAKE.wait(i + 1)); }
	const Backoff admission{ 3, ADMISSION_MAX_WAIT }; // The device's frame delay + 1 for two frames in flight.
	const uint32_t objects[] = { 3, 6, 12, 24, 48, 96, 192, 240, 240 };
	for (uint32_t i = 0; i < 9; ++i) { CHECK_MESSAGE(admission.wait(i + 1) == objects[i], "admission streak ", i + 1, ": ", admission.wait(i + 1)); }
	CHECK(BRAKE.wait(UINT32_MAX) == 64);
	CHECK(Backoff{ 0, 64 }.wait(1) == 1); // Never a wait of nothing.
	CHECK(Backoff{ UINT32_MAX, UINT32_MAX }.wait(5) == UINT32_MAX);
}

// Owner decision 17. Every refusal stands; N consecutive attempts of one series.
TEST_CASE("[GaussianSplatting][HLOD][RoutePolicy] a standing refusal is tried at most log2(N) + 1 times in N attempts, and once per limit after it") {
	for (const Backoff backoff : { BRAKE, Backoff{ 3, ADMISSION_MAX_WAIT }, Backoff{ 1, UINT32_MAX } }) {
		RetrySeries series;
		uint32_t tries = 0;
		uint32_t log2_n = 0;
		uint64_t capped_since = 0;
		uint32_t tries_at_cap = 0;
		for (uint64_t n = 1; n <= 4096; ++n) {
			if (series.decide(price(), RouteAttempt(n)) != Decision::WAIT) {
				++tries;
				series.refused(price(), CAUSE_A, RouteAttempt(n), backoff);
				if (capped_since == 0 && series.wait_length() == backoff.max_wait) {
					capped_since = n;
					tries_at_cap = tries;
				}
			}
			while ((uint64_t(2) << log2_n) <= n) { ++log2_n; }
			if (capped_since == 0) {
				CHECK_MESSAGE(tries <= log2_n + 1u, tries, " tries in ", n, " attempts (limit ", backoff.max_wait, ")");
			} else {
				CHECK_MESSAGE(tries <= tries_at_cap + (n - capped_since) / backoff.max_wait, tries, " tries in ", n, " attempts (limit ", backoff.max_wait, ")");
			}
		}
		CHECK_MESSAGE(tries >= 5u, "only ", tries, " tries: the series never recovered by itself");
	}
}

} // namespace TestHlodRoutePolicy
