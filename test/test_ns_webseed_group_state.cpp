/*

Copyright (c) 2026, NodeStone contributors
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/aux_/ns_webseed_group_state.hpp"

#include "test.hpp"

#include <cstdint>
#include <vector>

using lt::aux::ns_group_phase;
using lt::aux::ns_group_state;
using lt::aux::ns_update_group_stall_baselines;

TORRENT_TEST(ns_group_state_slow_cool_probe_recover_and_fail)
{
	ns_group_state s;
	TEST_EQUAL(int(s.phase()), int(ns_group_phase::healthy));
	TEST_EQUAL(s.target_override(), -1);

	// All connected measured lanes slow/zero for 2 samples -> cooling.
	auto r = s.on_tick(1000, 2, false);
	TEST_CHECK(!r.entered_cooling);
	TEST_EQUAL(s.target_override(), -1);
	r = s.on_tick(2000, 2, false);
	TEST_CHECK(r.entered_cooling);
	TEST_CHECK(s.cooling());
	TEST_EQUAL(s.target_override(), 0);
	TEST_EQUAL(s.cool_until_ms(), 32000);

	// Cooling ignores measurements and target stays 0 until the deadline.
	r = s.on_tick(10000, 2, true);
	TEST_CHECK(s.cooling());
	TEST_CHECK(!r.recovered);
	TEST_EQUAL(s.target_override(), 0);

	// At the deadline the group becomes a single-lane probe.
	r = s.on_tick(32000, 0, false);
	TEST_CHECK(r.transitioned_to_probe);
	TEST_CHECK(s.probing());
	TEST_EQUAL(s.target_override(), 1);

	// A zero-measurement tick does not promote or fail the probe.
	r = s.on_tick(33000, 0, false);
	TEST_CHECK(s.probing());
	TEST_CHECK(!r.recovered);

	// A slow/zero probe for 2 samples fails back into cooling.
	r = s.on_tick(34000, 1, false);
	TEST_CHECK(!r.entered_cooling);
	r = s.on_tick(35000, 1, false);
	TEST_CHECK(r.entered_cooling);
	TEST_CHECK(s.cooling());
	TEST_EQUAL(s.cool_until_ms(), 65000);

	// Probe timeout -> probe -> measured fast rate recovers to healthy.
	r = s.on_tick(65000, 0, false);
	TEST_CHECK(r.transitioned_to_probe);
	TEST_CHECK(s.probing());
	TEST_CHECK(!s.on_tick(66000, 1, false).entered_cooling);
	r = s.on_tick(67000, 1, true);
	TEST_CHECK(r.recovered);
	TEST_CHECK(s.healthy());
	TEST_EQUAL(s.target_override(), -1);

	// Payload/reset looks do not unlock probe mode; only a fast tick does.
	s.on_tick(67000, 1, false);
	s.on_tick(68000, 1, false);
	s.on_tick(98000, 0, false);
	TEST_CHECK(s.probing());
	s.reset_measurement();
	TEST_CHECK(s.probing());
	r = s.on_tick(99000, 1, true);
	TEST_CHECK(r.recovered);
	TEST_CHECK(s.healthy());
}

TORRENT_TEST(ns_group_state_zero_byte_measured_and_health_cooling)
{
	ns_group_state s;
	// Connected lanes with zero bytes count as measured slow lanes (rate
	// sample absent is treated as 0), so they must not be considered healthy.
	s.on_tick(1000, 3, false);
	auto r = s.on_tick(2000, 3, false);
	TEST_CHECK(r.entered_cooling);
	TEST_CHECK(s.cooling());

	// Endpoint/DNS health cooling forces cooling from any phase and extends
	// to at least the health deadline.
	r = s.on_tick(32000, 0, false);
	TEST_CHECK(s.probing());
	s.force_cooling(33000, 40000);
	TEST_CHECK(s.cooling());
	TEST_EQUAL(s.cool_until_ms(), 40000);
	TEST_EQUAL(s.target_override(), 0);
	TEST_CHECK(s.on_tick(39000, 1, true).recovered == false);
	TEST_CHECK(s.cooling());
	TEST_CHECK(s.on_tick(40000, 0, false).transitioned_to_probe);
	TEST_CHECK(s.probing());
}

TORRENT_TEST(ns_group_state_missing_samples_reset_streak)
{
	ns_group_state s;
	TEST_CHECK(!s.on_tick(1000, 2, false).entered_cooling);
	// No measured lane resets the consecutive slow streak.
	s.on_tick(2000, 0, false);
	TEST_CHECK(!s.on_tick(3000, 2, false).entered_cooling);
	TEST_CHECK(s.healthy());
	TEST_CHECK(s.on_tick(4000, 2, false).entered_cooling);
}

TORRENT_TEST(ns_group_state_probe_timeout_and_deadline_recovery)
{
	lt::aux::ns_group_state_config cfg;
	cfg.probe_timeout_ms = 5000;
	ns_group_state s(cfg);

	// Enter cooling, then start a probe at the cooldown deadline.
	s.on_tick(1000, 1, false);
	TEST_CHECK(s.on_tick(2000, 1, false).entered_cooling);
	TEST_CHECK(s.on_tick(32000, 0, false).transitioned_to_probe);
	TEST_CHECK(s.probing());

	// No measured lane (e.g. connect/DNS never becomes a measured
	// connection) is bounded by probe_timeout_ms and returns to cooling.
	TEST_CHECK(!s.on_tick(36999, 0, false).entered_cooling);
	TEST_CHECK(s.probing());
	auto r = s.on_tick(37000, 0, false);
	TEST_CHECK(r.entered_cooling);
	TEST_CHECK(s.cooling());
	TEST_EQUAL(s.target_override(), 0);
	TEST_EQUAL(s.cool_until_ms(), 67000);

	// A measured fast lane at the exact probe deadline recovers instead of
	// timing out.
	TEST_CHECK(s.on_tick(67000, 0, false).transitioned_to_probe);
	TEST_CHECK(s.on_tick(69000, 0, false).transitioned_to_probe == false);
	TEST_CHECK(s.probing());
	r = s.on_tick(72000, 1, true);
	TEST_CHECK(r.recovered);
	TEST_CHECK(s.healthy());
}

TORRENT_TEST(ns_group_stall_baseline_is_per_lane_not_group_total)
{
	std::vector<std::int64_t> baselines(4, -1);
	std::vector<std::int64_t> totals{100, 200, 300, 400};
	std::int64_t delta = -1;

	// First sample initializes every lane baseline and is not a sample.
	TEST_CHECK(!ns_update_group_stall_baselines(totals, baselines, delta));
	TEST_EQUAL(delta, 0);
	for (std::size_t i = 0; i < totals.size(); ++i)
		TEST_EQUAL(baselines[i], totals[i]);

	// Next tick each lane grows by 1/2/3/4 bytes: delta is 10, not a
	// group-total difference such as 10x the lane count.
	totals = {101, 202, 303, 404};
	TEST_CHECK(ns_update_group_stall_baselines(totals, baselines, delta));
	TEST_EQUAL(delta, 10);
	for (std::size_t i = 0; i < totals.size(); ++i)
		TEST_EQUAL(baselines[i], totals[i]);

	// A newly joined lane has no baseline: invalidate this tick and reset all
	// resizes baselines to the current totals to avoid a false stall or fake delta.
	totals.push_back(500);
	TEST_CHECK(!ns_update_group_stall_baselines(totals, baselines, delta));
	TEST_EQUAL(delta, 0);
	TEST_EQUAL(baselines.size(), totals.size());
	TEST_EQUAL(baselines[4], 500);

	// Counter reset on one lane also invalidates and resets the sample.
	totals = {0, 203, 304, 405, 501};
	TEST_CHECK(!ns_update_group_stall_baselines(totals, baselines, delta));
	TEST_EQUAL(delta, 0);
	TEST_EQUAL(baselines[0], 0);

	totals = {1, 204, 305, 406, 502};
	TEST_CHECK(ns_update_group_stall_baselines(totals, baselines, delta));
	TEST_EQUAL(delta, 5);
}
