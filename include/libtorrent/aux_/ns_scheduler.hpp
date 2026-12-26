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
						e.rate_long = inst;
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

} // namespace ns_sched
} // namespace aux
} // namespace libtorrent

#endif // TORRENT_AUX_NS_SCHEDULER_HPP
