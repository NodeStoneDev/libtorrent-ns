/*
	Nodestone (NCP) download scheduler -- pure core shared by libtorrent and the
	standalone simulator (tools/ns_scheduler_sim.cpp).

	This file is intentionally self-contained (standard library only) so it can
	be compiled both as part of libtorrent and by a plain C++ compiler.

	The scheduler is byte-rate based, not piece-count based. For every active
	source it maintains a short EWMA (about a 5 second window) and a long EWMA
	(about 20 seconds, used for slow-source detection). The amount of data a
	source may have in flight is bounded by its recent rate times a horizon:

		inflight_cap_i = clamp(rate_short_i * H, min_inflight, max_inflight)

	A block can only be requested from a source while its in-flight bytes stay
	under this cap. This gives fast sources proportionally more blocks without
	any per-piece random sampling, and prevents a slow source from hoarding
	pipelined work.

	Multiple HTTP connections ("lanes") are allocated per source group from the
	same rate model. The target lane count for a group is proportional to its
	rate, capped per group, and the global lane budget is spent on the groups
	with the largest marginal gain (rate / lanes).
*/

#ifndef TORRENT_AUX_NS_SCHEDULER_HPP
#define TORRENT_AUX_NS_SCHEDULER_HPP

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace libtorrent {
namespace aux {
namespace ns_sched {

struct config
{
	// How far ahead the in-flight budget is planned, in milliseconds.
	std::int64_t horizon_ms = 1500;

	// Minimum in-flight budget for a live source. It keeps one block (or one
	// small HTTP request) moving even when a source is very slow.
	std::int64_t min_inflight_bytes = 512 * 1024;

	// Upper bound for a single source's in-flight budget.
	std::int64_t max_inflight_bytes = 4 * 1024 * 1024;

	// A source detected as slow keeps only this much in flight so a stalled
	// or very slow mirror cannot hold pieces that faster sources could serve.
	std::int64_t slow_inflight_bytes = 128 * 1024;

	// EWMA time constants. The effective window of an EWMA with time constant
	// tau is about 5 * tau for the old history to fade.
	double short_tau_ms = 1000.0;
	double long_tau_ms = 6000.0;

	// A group is granted another lane for each lane_target_bytes of its
	// in-flight budget. The per-group cap must not be smaller than the global
	// lane budget: a torrent such as Minecraft has one host (resources.
	// download.minecraft.net) that carries nearly all of its bytes, and
	// capping that host at eight connections while the plain engine uses 64
	// leaves most of the available bandwidth unused.
	std::int64_t lane_target_bytes = 512 * 1024;
	// ns_lane is stored in uint8_t (lane 0 is the primary), so keep headroom
	// below 256. target_lanes() also clamps this to the global lane budget.
	std::uint32_t max_lanes_per_group = 240;

	// Idle entries are dropped after this long without an observation.
	std::int64_t idle_forget_ms = 5000;

	// Slow-source detection: a source whose long rate is below this fraction
	// of the fastest source (and below an absolute floor) is considered slow.
	// It keeps one lane and a minimum in-flight budget; it is not banned.
	double slow_ratio = 0.05;
	double slow_min_bps = 32 * 1024;
	std::int64_t slow_grace_ms = 4000;

	// The first positive sample is instantaneous, not an average. Damp its
	// long-term contribution so a single burst cannot immediately make a new
	// lane look established; rate_short still uses the instantaneous sample so
	// request caps respond promptly.
	double first_long_damping = 0.3;

	// After a connection failure, do not request from it until this time has
	// elapsed. The caller may extend the backoff with on_failure().
	std::int64_t cooldown_ms = 15000;

	// Hedge settings (used by the simulator; exposed for callers that want to
	// duplicate a stalled block on another connection).
	std::int64_t hedge_ms = 2500;
	double hedge_waste_ratio = 0.08;
};

struct observation
{
	std::uint64_t id = 0;
	std::string group;
	std::uint64_t total_bytes = 0;
	bool laneable = false;
	bool webseed = false;
};

struct entry
{
	std::string group;
	bool laneable = false;
	bool webseed = false;
	bool active = false;

	std::uint64_t last_bytes = 0;
	std::int64_t last_ms = 0;
	std::int64_t first_seen_ms = 0;
	std::int64_t last_active_ms = 0;
	std::int64_t cooldown_until = 0;

	double rate_short = 0.0;
	double rate_long = 0.0;
	bool has_rate = false;
};

struct group_info
{
	double rate_short_sum = 0.0;
	double rate_long_sum = 0.0;
	double max_long = 0.0;
	std::int64_t first_seen_ms = 0;
	std::uint32_t active = 0;
};

class scheduler
{
public:
	explicit scheduler(config cfg = config()) : m_cfg(cfg) {}

	config const& cfg() const { return m_cfg; }

	// Feed the latest cumulative counters of all currently connected
	// sources/lanes. Entries that are not present in the list are treated as
	// disconnected and are eventually forgotten.
	void observe(std::int64_t now_ms, std::vector<observation> const& obs)
	{
		std::unordered_set<std::uint64_t> seen;
		seen.reserve(obs.size());
		for (auto const& o : obs)
		{
			seen.insert(o.id);
			auto it = m_entries.find(o.id);
			if (it == m_entries.end())
			{
				entry e;
				e.group = o.group;
				e.laneable = o.laneable;
				e.webseed = o.webseed;
				e.active = true;
				e.last_bytes = o.total_bytes;
				e.last_ms = now_ms;
				e.first_seen_ms = now_ms;
				e.last_active_ms = now_ms;
				m_entries.emplace(o.id, std::move(e));
				continue;
			}

			entry& e = it->second;
			bool const fresh = !e.active;
			e.group = o.group;
			e.laneable = o.laneable;
			e.webseed = o.webseed;
			e.active = true;
			e.last_active_ms = now_ms;

			if (fresh)
			{
				// A new connection on an old id: restart the measurement
				// instead of treating the old rate as current.
				e.rate_short = 0.0;
				e.rate_long = 0.0;
				e.has_rate = false;
				e.last_bytes = o.total_bytes;
				e.last_ms = now_ms;
				e.first_seen_ms = now_ms;
				e.cooldown_until = 0;
				continue;
			}

			if (o.total_bytes < e.last_bytes)
			{
				// Counter reset (new connection or restarted lane).
				e.last_bytes = o.total_bytes;
				e.last_ms = now_ms;
				e.rate_short = 0.0;
				e.rate_long = 0.0;
				e.has_rate = false;
				continue;
			}

			std::int64_t const dt = now_ms - e.last_ms;
			if (dt > 0)
			{
				double const delta = double(o.total_bytes - e.last_bytes);
				double const inst = delta * 1000.0 / double(dt);
				if (!e.has_rate)
				{
					// Seed the EWMA with the first measured interval so a new
					// connection reaches its true share immediately instead of
					// ramping up from zero over several seconds.
					if (inst > 0.0)
					{
						e.rate_short = inst;
						e.rate_long = inst * m_cfg.first_long_damping;
						e.has_rate = true;
					}
				}
				else
				{
					double const a_short = 1.0 - std::exp(-double(dt) / m_cfg.short_tau_ms);
					double const a_long = 1.0 - std::exp(-double(dt) / m_cfg.long_tau_ms);
					e.rate_short += a_short * (inst - e.rate_short);
					e.rate_long += a_long * (inst - e.rate_long);
				}
			}
			e.last_bytes = o.total_bytes;
			e.last_ms = now_ms;
		}

		for (auto it = m_entries.begin(); it != m_entries.end();)
		{
			entry& e = it->second;
			if (seen.find(it->first) == seen.end())
			{
				e.active = false;
				if (now_ms - e.last_active_ms > m_cfg.idle_forget_ms)
				{
					it = m_entries.erase(it);
					continue;
				}
			}
			++it;
		}

		rebuild_groups();
	}

	// In-flight budget in bytes for one source/lane.
	std::int64_t inflight_cap_bytes(std::uint64_t id, std::int64_t now_ms) const
	{
		auto it = m_entries.find(id);
		if (it == m_entries.end() || !it->second.active)
			return m_cfg.min_inflight_bytes;
		entry const& e = it->second;
		if (now_ms < e.cooldown_until)
			return 0;
		if (is_slow(e, now_ms))
			return m_cfg.slow_inflight_bytes;

		double const bytes = e.rate_short * double(m_cfg.horizon_ms) / 1000.0;
		if (bytes <= double(m_cfg.min_inflight_bytes)) return m_cfg.min_inflight_bytes;
		if (bytes >= double(m_cfg.max_inflight_bytes)) return m_cfg.max_inflight_bytes;
		return std::int64_t(bytes);
	}

	// Target number of connections (lanes) for each source group. The total
	// never exceeds max_total_lanes.
	std::map<std::string, std::uint32_t> target_lanes(std::uint32_t max_total_lanes) const
	{
		std::map<std::string, std::uint32_t> result;
		if (max_total_lanes == 0 || m_groups.empty()) return result;

		struct candidate
		{
			std::string group;
			double rate_short = 0.0;
			double rate_long = 0.0;
			std::uint32_t demand = 1;
			std::uint32_t lanes = 0;
		};
		std::vector<candidate> candidates;
		candidates.reserve(m_groups.size());

		for (auto const& kv : m_groups)
		{
			group_info const& g = kv.second;
			if (g.active == 0) continue;
			candidate c;
			c.group = kv.first;
			c.rate_short = g.rate_short_sum;
			c.rate_long = g.rate_long_sum;
			// The global lane budget is scarce, not the per-group one. Do not
			// stop handing out lanes merely because a group's current rate is
			// below the old target-throughput heuristic: when only one fast
			// origin group is left it should be able to use the whole budget.
			// The greedy loop below still gives slower groups proportionally
			// fewer lanes, so a slow mirror never receives the whole budget
			// while a faster origin group is active.
			c.demand = (std::min)(m_cfg.max_lanes_per_group, max_total_lanes);
			candidates.push_back(std::move(c));
		}

			std::sort(candidates.begin(), candidates.end(),
				[](candidate const& a, candidate const& b)
				{
					if (a.rate_short > b.rate_short) return true;
					if (a.rate_short < b.rate_short) return false;
					return a.group < b.group;
				});

		// Every group with a live connection gets at least one lane if the
		// global budget allows it. Slower groups lose out only when the total
		// connection budget is smaller than the number of live groups.
		std::uint32_t used = 0;
		for (auto& c : candidates)
		{
			if (used >= max_total_lanes) break;
			c.lanes = 1;
			++used;
		}

		while (used < max_total_lanes)
		{
			candidate* best = nullptr;
			double best_score = 0.0;
			for (auto& c : candidates)
			{
				if (c.lanes == 0 || c.lanes >= c.demand) continue;
				double const score = c.rate_short / double(c.lanes);
				if (score > best_score
					|| (best != nullptr && !(score < best_score)
						&& c.group < best->group))
				{
					best_score = score;
					best = &c;
				}
			}
			if (best == nullptr) break;
			++best->lanes;
			++used;
		}

		for (auto const& c : candidates)
		{
			if (c.lanes > 0) result[c.group] = c.lanes;
		}
		return result;
	}

	double rate_short(std::uint64_t id) const
	{
		auto it = m_entries.find(id);
		return it == m_entries.end() ? 0.0 : it->second.rate_short;
	}

	double rate_long(std::uint64_t id) const
	{
		auto it = m_entries.find(id);
		return it == m_entries.end() ? 0.0 : it->second.rate_long;
	}

	bool has_rate(std::uint64_t id) const
	{
		auto it = m_entries.find(id);
		return it != m_entries.end() && it->second.has_rate;
	}

	bool is_slow(std::uint64_t id, std::int64_t now_ms) const
	{
		auto it = m_entries.find(id);
		if (it == m_entries.end() || !it->second.active) return false;
		return is_slow(it->second, now_ms);
	}

	bool is_slow(entry const& e, std::int64_t now_ms) const
	{
		if (!e.laneable || !e.active) return false;
		auto it = m_groups.find(e.group);
		if (it == m_groups.end() || it->second.active == 0) return false;
		if (now_ms - it->second.first_seen_ms < m_cfg.slow_grace_ms) return false;
		double const floor = std::max(m_cfg.slow_min_bps,
			m_cfg.slow_ratio * it->second.max_long);
		return e.rate_long < floor;
	}

	double group_rate_short(std::string const& group) const
	{
		auto it = m_groups.find(group);
		return it == m_groups.end() ? 0.0 : it->second.rate_short_sum;
	}

	bool should_hedge(std::int64_t wait_ms) const
	{
		return wait_ms >= m_cfg.hedge_ms;
	}

	bool hedge_allowed(std::uint64_t waste_bytes, std::uint64_t downloaded_bytes) const
	{
		if (downloaded_bytes == 0) return true;
		return double(waste_bytes) < m_cfg.hedge_waste_ratio * double(downloaded_bytes);
	}

	// NodeStone diagnostics: snapshots for external observers. The copies are
	// safe to inspect without holding the network thread.
	std::vector<std::pair<std::uint64_t, entry>> entries_snapshot() const
	{
		std::vector<std::pair<std::uint64_t, entry>> result;
		result.reserve(m_entries.size());
		for (auto const& kv : m_entries) result.push_back(kv);
		return result;
	}

	std::map<std::string, group_info> groups_snapshot() const
	{
		return m_groups;
	}

	// Put a source into a cooldown after a failure. No data is requested from
	// it until now_ms + backoff_ms.
	void on_failure(std::uint64_t id, std::int64_t now_ms, std::int64_t backoff_ms)
	{
		auto it = m_entries.find(id);
		if (it == m_entries.end()) return;
		it->second.cooldown_until = now_ms + backoff_ms;
		it->second.rate_short = 0.0;
		it->second.rate_long = 0.0;
		it->second.has_rate = false;
	}

private:
	void rebuild_groups()
	{
		m_groups.clear();
		for (auto const& kv : m_entries)
		{
			entry const& e = kv.second;
			if (!e.active || !e.laneable) continue;
			group_info& g = m_groups[e.group];
			g.rate_short_sum += e.rate_short;
			g.rate_long_sum += e.rate_long;
			g.max_long = std::max(g.max_long, e.rate_long);
			if (g.active == 0) g.first_seen_ms = e.first_seen_ms;
			else g.first_seen_ms = std::min(g.first_seen_ms, e.first_seen_ms);
			++g.active;
		}
	}

	config m_cfg;
	std::unordered_map<std::uint64_t, entry> m_entries;
	std::map<std::string, group_info> m_groups;
};

// Per-torrent lane target smoothing. target_lanes() above is a pure snapshot
// of the current rate estimate; applying its result every tick directly makes
// startup create the whole connection budget at once and makes the 4 s
// byte-weight -> rate transition oscillate. This controller keeps the applied
// target per group and smooths both directions:
//
//   * startup: the first tick allocates at most startup_first_tick_lanes lanes
//     in total; later ticks grow by at most max(2, current_total / 2) and by at
//     most max(2, current_group / 2) per group;
//   * during the startup boost window targets never shrink from raw target
//     recomputation (health/stall overrides live in the torrent layer);
//   * after the boost, a raw target must persist for hysteresis_ticks ticks and
//     differ from the current target by at least max(1, current * ratio)
//     before it is applied;
//   * shrinking is limited to removable_extra_lanes (idle or measured extra
//     lanes supplied by the caller) and always keeps at least one lane;
//   * after a growth step, if the group rate grows by less than the
//     saturation threshold over the observation window, growth for that group
//     is frozen for saturation_freeze_ticks ticks.
struct lane_control_config
{
	std::uint32_t startup_first_tick_lanes = 8;
	std::int64_t startup_boost_ms = 4000;
	int hysteresis_ticks = 3;
	double hysteresis_ratio = 0.15;
	int saturation_window_ticks = 2;
	double saturation_growth_ratio = 0.10;
	int saturation_freeze_ticks = 2;
};

struct lane_group_stats
{
	double rate = 0.0;
	std::uint32_t removable_extra_lanes = 0;
};

class lane_controller
{
public:
	explicit lane_controller(lane_control_config cfg = lane_control_config())
		: m_cfg(cfg) {}

	lane_control_config const& cfg() const { return m_cfg; }

	std::map<std::string, std::uint32_t> update(
		std::int64_t const now_ms
		, std::map<std::string, std::uint32_t> const& raw_targets
		, std::map<std::string, lane_group_stats> const& stats
		, std::uint32_t const max_total_lanes
		, std::uint32_t const max_lanes_per_group)
	{
		if (!m_started)
		{
			m_started = true;
			m_start_ms = now_ms;
		}

		auto const raw_for = [&](std::string const& group) -> std::uint32_t
		{
			auto const it = raw_targets.find(group);
			if (it == raw_targets.end()) return 0;
			return std::min(it->second, max_lanes_per_group);
		};

		if (m_ticks == 0)
		{
			for (auto const& kv : raw_targets)
			{
				group_state& st = m_groups[kv.first];
				st = group_state();
				st.current = 0;
				st.pending = 0;
			}

			std::uint32_t const cap = std::min(max_total_lanes
				, m_cfg.startup_first_tick_lanes);
			std::vector<std::pair<std::string, std::uint32_t>> active;
			for (auto const& kv : raw_targets)
			{
				std::uint32_t const raw = raw_for(kv.first);
				if (raw > 0) active.emplace_back(kv.first, raw);
			}
			std::sort(active.begin(), active.end(),
				[](std::pair<std::string, std::uint32_t> const& a
					, std::pair<std::string, std::uint32_t> const& b)
				{
					if (a.second != b.second) return a.second > b.second;
					return a.first < b.first;
				});

			std::uint32_t used = 0;
			for (auto const& a : active)
			{
				if (used >= cap) break;
				m_groups[a.first].current = 1;
				++used;
			}
			while (used < cap)
			{
				group_state* best = nullptr;
				double best_score = -1.0;
				std::string best_name;
				for (auto const& a : active)
				{
					group_state& st = m_groups[a.first];
					if (st.current >= a.second) continue;
					double const score = double(a.second) / double(st.current + 1);
					if (best == nullptr || score > best_score
						|| (score == best_score && a.first < best_name))
					{
						best = &st;
						best_score = score;
						best_name = a.first;
					}
				}
				if (best == nullptr) break;
				++best->current;
				++used;
			}
			++m_ticks;
			return snapshot();
		}

		bool const in_boost = now_ms - m_start_ms < m_cfg.startup_boost_ms;
		++m_ticks;

		for (auto const& kv : raw_targets)
			m_groups.emplace(kv.first, group_state());

		auto const stats_for = [&](std::string const& group) -> lane_group_stats
		{
			auto const it = stats.find(group);
			return it == stats.end() ? lane_group_stats() : it->second;
		};

		// Evaluate saturation observations started by earlier growth steps.
		for (auto& kv : m_groups)
		{
			group_state& st = kv.second;
			if (!st.sat_active) continue;
			--st.sat_ticks_left;
			if (st.sat_ticks_left > 0) continue;
			double const rate = stats_for(kv.first).rate;
			double growth = 0.0;
			if (st.sat_baseline_rate > 0.0)
				growth = rate / st.sat_baseline_rate - 1.0;
			else if (rate > 0.0)
				growth = 1.0;
			if (growth < m_cfg.saturation_growth_ratio)
				st.freeze_ticks = m_cfg.saturation_freeze_ticks;
			st.sat_active = false;
		}

		std::uint64_t current_total = 0;
		for (auto const& kv : m_groups) current_total += kv.second.current;
		std::uint32_t total_headroom = 0;
		if (max_total_lanes > current_total)
			total_headroom = std::uint32_t(max_total_lanes
				- std::min<std::uint64_t>(current_total, max_total_lanes));
		std::uint32_t growth_budget = std::max<std::uint32_t>(2
			, std::uint32_t(current_total / 2));
		growth_budget = std::min(growth_budget, total_headroom);

		std::map<std::string, std::uint32_t> grow_desired;
		for (auto& kv : m_groups)
		{
			std::string const& name = kv.first;
			group_state& st = kv.second;
			std::uint32_t const raw = raw_for(name);

			if (raw < st.current)
			{
				std::uint32_t const diff = st.current - raw;
				double const threshold = std::max(1.0
					, double(st.current) * m_cfg.hysteresis_ratio);
				if (in_boost || double(diff) < threshold)
				{
					st.pending = raw;
					st.pending_ticks = 0;
					continue;
				}
				if (st.pending == raw && st.pending_ticks > 0)
					++st.pending_ticks;
				else
				{
					st.pending = raw;
					st.pending_ticks = 1;
				}
				if (st.pending_ticks < m_cfg.hysteresis_ticks) continue;

				std::uint32_t const removable = stats_for(name).removable_extra_lanes;
				std::uint32_t const max_dec = std::min(diff
					, std::min(removable, st.current - 1));
				if (max_dec > 0)
				{
					st.current -= max_dec;
					st.pending_ticks = 0;
					st.sat_active = false;
				}
			}
			else if (raw > st.current)
			{
				std::uint32_t const diff = raw - st.current;
				double const threshold = std::max(1.0
					, double(st.current) * m_cfg.hysteresis_ratio);
				if (double(diff) < threshold || st.freeze_ticks > 0)
				{
					st.pending = raw;
					st.pending_ticks = 0;
					continue;
				}
				if (in_boost)
				{
					// During the startup boost growth skips the multi-tick
					// hysteresis wait, but the per-tick per-group cap below
					// and the global growth_budget distribution still apply.
					std::uint32_t const cap = std::max<std::uint32_t>(2
						, st.current / 2);
					grow_desired[name] = std::min(diff, cap);
					continue;
				}
				if (st.pending == raw && st.pending_ticks > 0)
					++st.pending_ticks;
				else
				{
					st.pending = raw;
					st.pending_ticks = 1;
				}
				if (st.pending_ticks < m_cfg.hysteresis_ticks) continue;
				std::uint32_t const cap = std::max<std::uint32_t>(2
					, st.current / 2);
				grow_desired[name] = std::min(diff, cap);
			}
			else
			{
				st.pending = raw;
				st.pending_ticks = 0;
			}
		}

		if (!grow_desired.empty() && growth_budget > 0)
		{
			std::uint64_t desired_sum = 0;
			for (auto const& kv : grow_desired) desired_sum += kv.second;
			std::map<std::string, std::uint32_t> granted;
			if (desired_sum <= growth_budget)
			{
				for (auto const& kv : grow_desired) granted[kv.first] = kv.second;
			}
			else
			{
				struct share
				{
					std::string name;
					std::uint32_t base;
					double rem;
				};
				std::vector<share> shares;
				std::uint32_t base_sum = 0;
				for (auto const& kv : grow_desired)
				{
					double const exact = double(growth_budget)
						* double(kv.second) / double(desired_sum);
					std::uint32_t const base = std::uint32_t(exact);
					shares.push_back({kv.first, base, exact - double(base)});
					base_sum += base;
					if (base > 0) granted[kv.first] = base;
				}
				std::sort(shares.begin(), shares.end(),
					[](share const& a, share const& b)
					{
						if (a.rem != b.rem) return a.rem > b.rem;
						return a.name < b.name;
					});
				std::uint32_t extra = growth_budget - base_sum;
				for (std::size_t i = 0; i < shares.size() && extra > 0; ++i)
				{
					if (granted[shares[i].name] >= grow_desired[shares[i].name])
						continue;
					++granted[shares[i].name];
					--extra;
				}
			}

			for (auto const& kv : granted)
			{
				if (kv.second == 0) continue;
				group_state& st = m_groups[kv.first];
				st.current += kv.second;
				st.pending_ticks = 0;
				if (!in_boost)
				{
					st.sat_active = true;
					st.sat_baseline_rate = stats_for(kv.first).rate;
					st.sat_ticks_left = std::max(1
						, m_cfg.saturation_window_ticks);
				}
			}
		}

		for (auto& kv : m_groups)
		{
			if (kv.second.freeze_ticks > 0) --kv.second.freeze_ticks;
		}
		return snapshot();
	}

	void reset_group(std::string const& group, std::uint32_t const current)
	{
		group_state& st = m_groups[group];
		st.current = current;
		st.pending = current;
		st.pending_ticks = 0;
		st.freeze_ticks = 0;
		st.sat_active = false;
		st.sat_ticks_left = 0;
		st.sat_baseline_rate = 0.0;
	}

	std::uint32_t current_target(std::string const& group) const
	{
		auto const it = m_groups.find(group);
		return it == m_groups.end() ? 0 : it->second.current;
	}

	int freeze_ticks_remaining(std::string const& group) const
	{
		auto const it = m_groups.find(group);
		return it == m_groups.end() ? 0 : it->second.freeze_ticks;
	}

private:
	struct group_state
	{
		std::uint32_t current = 0;
		std::uint32_t pending = 0;
		int pending_ticks = 0;
		int freeze_ticks = 0;
		bool sat_active = false;
		int sat_ticks_left = 0;
		double sat_baseline_rate = 0.0;
	};

	std::map<std::string, std::uint32_t> snapshot() const
	{
		std::map<std::string, std::uint32_t> result;
		for (auto const& kv : m_groups) result[kv.first] = kv.second.current;
		return result;
	}

	lane_control_config m_cfg;
	bool m_started = false;
	std::int64_t m_start_ms = 0;
	std::uint64_t m_ticks = 0;
	std::map<std::string, group_state> m_groups;
};

} // namespace ns_sched
} // namespace aux
} // namespace libtorrent

#endif // TORRENT_AUX_NS_SCHEDULER_HPP
