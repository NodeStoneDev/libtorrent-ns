/*

Copyright (c) 2026, NodeStone contributors
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/aux_/ns_scheduler.hpp"

#include "test.hpp"

#include <cstdint>
#include <map>
#include <string>

using lt::aux::ns_sched::lane_control_config;
using lt::aux::ns_sched::lane_controller;
using lt::aux::ns_sched::lane_group_stats;

namespace {

	using targets_t = std::map<std::string, std::uint32_t>;
	using stats_t = std::map<std::string, lane_group_stats>;

	std::uint64_t total_lanes(targets_t const& t)
	{
		std::uint64_t total = 0;
		for (auto const& kv : t) total += kv.second;
		return total;
	}

	lane_control_config fast_start_config()
	{
		lane_control_config cfg;
		cfg.startup_first_tick_lanes = 4;
		return cfg;
	}

} // anonymous namespace

TORRENT_TEST(ns_lane_controller_startup_first_tick_and_ramp)
{
	lane_controller c;
	targets_t const raw{{"origin", 64}, {"mirror", 0}};

	// The first tick is capped at startup_first_tick_lanes in total, even
	// though the raw target already asks for the whole budget.
	targets_t out = c.update(1000, raw, stats_t{}, 48, 32);
	TEST_EQUAL(total_lanes(out), 8);
	TEST_EQUAL(out["origin"], 8);
	TEST_EQUAL(out["mirror"], 0);

	// Later ticks grow by at most max(2, total/2) and at most
	// max(2, group/2) per group.
	std::uint64_t previous = total_lanes(out);
	for (std::int64_t now = 2000; now <= 5000; now += 1000)
	{
		out = c.update(now, raw, stats_t{}, 48, 32);
		std::uint64_t const total = total_lanes(out);
		std::uint64_t const delta = total - previous;
		TEST_CHECK(delta <= (previous / 2 > 2 ? previous / 2 : 2));
		TEST_CHECK(total <= 48);
		previous = total;
	}
	TEST_CHECK(previous > 8);

	// Startup splits the first tick across multiple groups instead of giving
	// the whole cap to the largest group.
	lane_controller split;
	targets_t const two{{"a", 32}, {"b", 32}};
	out = split.update(1000, two, stats_t{}, 48, 32);
	TEST_EQUAL(total_lanes(out), 8);
	TEST_CHECK(out["a"] >= 1);
	TEST_CHECK(out["b"] >= 1);
}

TORRENT_TEST(ns_lane_controller_boost_no_shrink_and_hysteresis)
{
	lane_controller c(fast_start_config());
	targets_t raw{{"origin", 32}};
	stats_t stats;
	stats["origin"].removable_extra_lanes = 10;

	targets_t out = c.update(1000, raw, stats, 48, 32);
	TEST_EQUAL(out["origin"], 4);

	// During the 4 s boost, recomputed raw targets never shrink the applied
	// target (the raw target temporarily drops to the primary lane).
	targets_t const dropped{{"origin", 1}};
	out = c.update(2000, dropped, stats, 48, 32);
	TEST_EQUAL(out["origin"], 4);
	out = c.update(4999, dropped, stats, 48, 32);
	TEST_EQUAL(out["origin"], 4);

	// After the boost a shrink needs 3 consecutive agreeing ticks and a
	// difference of at least 15% of the current target.
	out = c.update(5001, dropped, stats, 48, 32);
	TEST_EQUAL(out["origin"], 4);
	out = c.update(6001, dropped, stats, 48, 32);
	TEST_EQUAL(out["origin"], 4);
	out = c.update(7001, dropped, stats, 48, 32);
	TEST_EQUAL(out["origin"], 1);

	// Growth: at least max(2, current/2) difference required, 3 ticks of
	// persistence, and the per-tick growth cap.
	lane_controller g(fast_start_config());
	g.update(1000, targets_t{{"a", 1}}, stats_t{}, 48, 32);
	targets_t const huge{{"a", 100}};
	out = g.update(6000, huge, stats_t{}, 48, 32);
	TEST_EQUAL(out["a"], 1);
	out = g.update(7000, huge, stats_t{}, 48, 32);
	TEST_EQUAL(out["a"], 1);
	out = g.update(8000, huge, stats_t{}, 48, 32);
	TEST_EQUAL(out["a"], 3);
}

TORRENT_TEST(ns_lane_controller_boost_growth_still_bounded)
{
	// During the startup boost growth does not wait 3 agreeing ticks, but
	// the per-group per-tick cap (max(2, current/2)) still applies.
	lane_controller one(fast_start_config());
	targets_t out = one.update(1000, targets_t{{"a", 1}}, stats_t{}, 48, 32);
	TEST_EQUAL(out["a"], 1);
	out = one.update(2000, targets_t{{"a", 100}}, stats_t{}, 48, 32);
	TEST_EQUAL(out["a"], 3);
	out = one.update(3000, targets_t{{"a", 100}}, stats_t{}, 48, 32);
	TEST_EQUAL(out["a"], 5);

	// The global growth budget (max(2, total/2) per tick) is also enforced
	// during the boost even when every group wants a large increase.
	lane_controller multi(fast_start_config());
	targets_t const two{{"a", 1}, {"b", 1}};
	out = multi.update(1000, two, stats_t{}, 48, 32);
	std::uint64_t const start = total_lanes(out);
	TEST_EQUAL(start, 2);
	targets_t const huge{{"a", 100}, {"b", 100}};
	out = multi.update(2000, huge, stats_t{}, 48, 32);
	std::uint64_t const first = total_lanes(out);
	TEST_CHECK(first <= start + (start / 2 > 2 ? start / 2 : 2));
	out = multi.update(3000, huge, stats_t{}, 48, 32);
	std::uint64_t const second = total_lanes(out);
	TEST_CHECK(second <= first + (first / 2 > 2 ? first / 2 : 2));
	TEST_CHECK(second <= 48);
}

TORRENT_TEST(ns_lane_controller_shrink_limits)
{
	lane_control_config cfg = fast_start_config();
	cfg.startup_boost_ms = 0;
	lane_controller c(cfg);
	targets_t raw{{"origin", 8}};
	targets_t out = c.update(1000, raw, stats_t{}, 48, 32);
	TEST_EQUAL(out["origin"], 4);

	lane_controller r(cfg);
	targets_t start{{"origin", 8}};
	out = r.update(1000, start, stats_t{}, 48, 32);
	TEST_EQUAL(out["origin"], 4);

	// Shrink is bounded by removable_extra_lanes, not only by the target
	// difference. Only one extra lane is removable here.
	stats_t one;
	one["origin"].removable_extra_lanes = 1;
	targets_t const zero{{"origin", 0}};
	r.update(2000, zero, one, 48, 32);
	r.update(3000, zero, one, 48, 32);
	out = r.update(4000, zero, one, 48, 32);
	TEST_EQUAL(out["origin"], 3);

	// With enough removable extras it shrinks, but never below one lane.
	stats_t many;
	many["origin"].removable_extra_lanes = 10;
	lane_controller z(cfg);
	z.update(1000, start, many, 48, 32);
	z.update(2000, zero, many, 48, 32);
	z.update(3000, zero, many, 48, 32);
	out = z.update(4000, zero, many, 48, 32);
	TEST_EQUAL(out["origin"], 1);
}

TORRENT_TEST(ns_lane_controller_saturation_freeze)
{
	lane_control_config cfg;
	cfg.startup_first_tick_lanes = 1;
	cfg.startup_boost_ms = 0;
	lane_controller c(cfg);
	targets_t const raw{{"a", 100}};
	stats_t stats;
	stats["a"].rate = 1000.0;

	targets_t out = c.update(1000, raw, stats, 100, 32);
	TEST_EQUAL(out["a"], 1);
	// Two ticks of target persistence, then +2 (capped by max(2, 1/2)).
	out = c.update(2000, raw, stats, 100, 32);
	TEST_EQUAL(out["a"], 1);
	out = c.update(3000, raw, stats, 100, 32);
	TEST_EQUAL(out["a"], 1);
	out = c.update(4000, raw, stats, 100, 32);
	TEST_EQUAL(out["a"], 3);

	// 5% rate growth over the 2-tick observation window (<10%) freezes
	// further growth for 2 ticks.
	stats["a"].rate = 1050.0;
	out = c.update(5000, raw, stats, 100, 32);
	TEST_EQUAL(out["a"], 3);
	out = c.update(6000, raw, stats, 100, 32);
	TEST_EQUAL(out["a"], 3);
	TEST_EQUAL(c.freeze_ticks_remaining("a"), 1);
	out = c.update(7000, raw, stats, 100, 32);
	TEST_EQUAL(out["a"], 3);
	TEST_EQUAL(c.freeze_ticks_remaining("a"), 0);
	// After the freeze, growth needs its normal 3-tick persistence again.
	out = c.update(8000, raw, stats, 100, 32);
	TEST_EQUAL(out["a"], 3);
	out = c.update(9000, raw, stats, 100, 32);
	TEST_EQUAL(out["a"], 3);
	out = c.update(10000, raw, stats, 100, 32);
	TEST_EQUAL(out["a"], 5);

	// Healthy rate growth (>=10%) does not freeze growth.
	lane_controller h(cfg);
	h.update(1000, raw, stats, 100, 32);
	h.update(2000, raw, stats, 100, 32);
	h.update(3000, raw, stats, 100, 32);
	out = h.update(4000, raw, stats, 100, 32);
	TEST_EQUAL(out["a"], 3);
	stats["a"].rate = 1000.0;
	h.update(5000, raw, stats, 100, 32);
	stats["a"].rate = 1200.0;
	h.update(6000, raw, stats, 100, 32);
	TEST_EQUAL(h.freeze_ticks_remaining("a"), 0);
}

TORRENT_TEST(ns_lane_controller_probe_resets_state)
{
	lane_control_config cfg = fast_start_config();
	cfg.startup_boost_ms = 0;
	lane_controller c(cfg);
	targets_t const raw{{"a", 16}};
	stats_t stats;
	stats["a"].removable_extra_lanes = 10;
	targets_t out = c.update(1000, raw, stats, 48, 32);
	TEST_EQUAL(out["a"], 4);

	// Probe mode: the torrent layer resets the group to a single lane while
	// cooling/probing; a valid payload resets it to the probe lane and the
	// scheduler ramps normally from there.
	c.reset_group("a", 1);
	out = c.update(2000, raw, stats, 48, 32);
	TEST_EQUAL(out["a"], 1);
	size_t const steps = 3;
	for (std::int64_t now = 3000; now < 3000 + std::int64_t(steps) * 1000;
		now += 1000)
		out = c.update(now, raw, stats, 48, 32);
	TEST_CHECK(out["a"] > 1);
	TEST_CHECK(out["a"] <= 16);
}
