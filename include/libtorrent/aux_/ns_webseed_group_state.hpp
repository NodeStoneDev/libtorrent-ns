/*

Copyright (c) 2026, NodeStone contributors
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD
license, see LICENSE file.
*/

#ifndef TORRENT_NS_WEBSEED_GROUP_STATE_HPP_INCLUDED
#define TORRENT_NS_WEBSEED_GROUP_STATE_HPP_INCLUDED

#include <cstddef>
#include <cstdint>
#include <vector>

namespace libtorrent::aux {

// Pure state machine for one Nodestone source group.
//
// healthy: use normal scheduler lane targets.
// cooling: no lanes and no requests allowed until cool_until_ms.
// probing: exactly one lane is allowed; a measured lane >= min_rate_bps
//          restores healthy, while sustained slow/zero measurement returns
//          to cooling. A probe that does not recover within probe_timeout_ms
//          (for example because it cannot connect or never delivers a
//          measured fast lane) also returns to cooling. Endpoint/DNS health
//          failures can force cooling from any phase.
enum class ns_group_phase
{
	healthy,
	cooling,
	probing
};

struct ns_group_state_config
{
	int slow_samples = 2;
	std::int64_t slow_cooldown_ms = 30000;
	std::int64_t probe_timeout_ms = 20000;
	double min_rate_bps = 1024.0;
};

class ns_group_state
{
public:
	struct tick_result
	{
		bool entered_cooling = false;
		bool transitioned_to_probe = false;
		bool recovered = false;
	};

	explicit ns_group_state(ns_group_state_config cfg = ns_group_state_config())
		: m_cfg(cfg) {}

	ns_group_phase phase() const { return m_phase; }
	bool cooling() const { return m_phase == ns_group_phase::cooling; }
	bool probing() const { return m_phase == ns_group_phase::probing; }
	bool healthy() const { return m_phase == ns_group_phase::healthy; }

	std::int64_t cool_until_ms() const { return m_cool_until_ms; }

	// -1 means no override (healthy scheduler target), 0 cooling, 1 probe.
	int target_override() const
	{
		if (m_phase == ns_group_phase::cooling) return 0;
		if (m_phase == ns_group_phase::probing) return 1;
		return -1;
	}

	// Endpoint or DNS health cooldown forces the group into cooling until at
	// least until_ms.
	void force_cooling(std::int64_t const now_ms, std::int64_t const until_ms)
	{
		if (until_ms <= now_ms) return;
		m_phase = ns_group_phase::cooling;
		if (m_cool_until_ms < until_ms) m_cool_until_ms = until_ms;
		m_slow_samples = 0;
		m_probe_started_ms = 0;
	}

	// Advance one tick. measured_lanes counts connected lanes that have been
	// connected for the measurement grace period, including zero-byte lanes
	// without rate samples. any_fast is true when at least one measured lane
	// has a rate sample >= min_rate_bps.
	tick_result on_tick(std::int64_t const now_ms, int const measured_lanes
		, bool const any_fast)
	{
		tick_result r;
		if (m_phase == ns_group_phase::cooling)
		{
			if (now_ms < m_cool_until_ms) return r;
			m_phase = ns_group_phase::probing;
			m_slow_samples = 0;
			m_probe_started_ms = now_ms;
			r.transitioned_to_probe = true;
		}

		if (measured_lanes <= 0)
		{
			m_slow_samples = 0;
			if (m_phase == ns_group_phase::probing
				&& now_ms - m_probe_started_ms >= m_cfg.probe_timeout_ms)
				enter_cooling(now_ms, r);
			return r;
		}

		if (any_fast)
		{
			m_slow_samples = 0;
			if (m_phase == ns_group_phase::probing)
			{
				m_phase = ns_group_phase::healthy;
				m_probe_started_ms = 0;
				r.recovered = true;
			}
			return r;
		}

		++m_slow_samples;
		if (m_slow_samples >= m_cfg.slow_samples)
		{
			enter_cooling(now_ms, r);
			return r;
		}
		if (m_phase == ns_group_phase::probing
			&& now_ms - m_probe_started_ms >= m_cfg.probe_timeout_ms)
			enter_cooling(now_ms, r);
		return r;
	}

	void reset_measurement() { m_slow_samples = 0; }

private:
	void enter_cooling(std::int64_t const now_ms, tick_result& r)
	{
		m_phase = ns_group_phase::cooling;
		m_cool_until_ms = now_ms + m_cfg.slow_cooldown_ms;
		m_slow_samples = 0;
		m_probe_started_ms = 0;
		r.entered_cooling = true;
	}

	ns_group_state_config m_cfg;
	ns_group_phase m_phase = ns_group_phase::healthy;
	std::int64_t m_cool_until_ms = 0;
	std::int64_t m_probe_started_ms = 0;
	int m_slow_samples = 0;
};

// Update per-lane stall baselines with each lane's own cumulative payload
// total (never a group-aggregated total). Returns false and resets every
// baseline to the current totals when any lane is new or its counter went
// backwards; the caller must not count that tick as a stall sample.
inline bool ns_update_group_stall_baselines(
	std::vector<std::int64_t> const& totals
	, std::vector<std::int64_t>& baselines
	, std::int64_t& delta_out)
{
	delta_out = 0;
	if (totals.size() != baselines.size())
	{
		baselines = totals;
		return false;
	}
	bool ready = true;
	std::int64_t total_sum = 0;
	std::int64_t base_sum = 0;
	for (std::size_t i = 0; i < totals.size(); ++i)
	{
		if (baselines[i] < 0 || totals[i] < baselines[i])
		{
			ready = false;
			break;
		}
		total_sum += totals[i];
		base_sum += baselines[i];
	}
	for (std::size_t i = 0; i < totals.size(); ++i)
		baselines[i] = totals[i];
	if (!ready) return false;
	delta_out = total_sum - base_sum;
	return true;
}

} // namespace libtorrent::aux

#endif // TORRENT_NS_WEBSEED_GROUP_STATE_HPP_INCLUDED
