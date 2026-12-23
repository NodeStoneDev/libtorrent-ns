/*
	Nodestone (NCP) download scheduler simulator.

	Standalone, deterministic, time-stepped model of a multi-source download.
	It links only the pure scheduler core in
	include/libtorrent/aux_/ns_scheduler.hpp.

	Build (from the libtorrent checkout):
	  g++ -std=c++17 -O2 -I include tools/ns_scheduler_sim.cpp -o ns_scheduler_sim
	Run:
	  ./ns_scheduler_sim --scenario all
	  ./ns_scheduler_sim --scenario ratio321
*/

#include "libtorrent/aux_/ns_scheduler.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <string>
#include <vector>

using namespace libtorrent::aux::ns_sched;

namespace {

constexpr std::uint64_t MiB = 1024ULL * 1024ULL;
constexpr std::int64_t tick_ms = 50;
constexpr std::uint64_t baseline_queue_blocks = 1024;

struct segment
{
	std::int64_t start_ms;
	double mib_per_s;
};

struct source_spec
{
	std::string name;
	std::vector<segment> schedule;
	std::int64_t latency_ms = 80;
	// Per-connection cap in MiB/s. 0 means only the source total capacity
	// limits a connection (the source capacity is split across its lanes).
	double lane_cap_mib_per_s = 0.0;
	// Optional hard stop: after this time the source stays down.
	std::int64_t down_from_ms = -1;
};

struct scenario
{
	std::string name;
	std::string description;
	std::uint64_t total_bytes = 200 * MiB;
	// libtorrent's block size is 16 KiB; 64 KiB keeps the simulation fast
	// while still leaving 4 blocks in the scheduler's minimum budget.
	std::uint64_t block_bytes = 64 * 1024;
	std::vector<source_spec> sources;
	std::int64_t max_lanes_per_group = 8;
	std::int64_t max_total_lanes = 64;
	std::int64_t hedge_ms = 2500;
	double hedge_waste_ratio = 0.08;
	std::int64_t slow_grace_ms = 4000;
	double expected_share_tolerance = 0.0;
	std::vector<double> expected_shares;
};

double capacity_mib(std::vector<segment> const& s, std::int64_t now)
{
	double v = 0.0;
	for (auto const& seg : s)
	{
		if (seg.start_ms <= now) v = seg.mib_per_s;
		else break;
	}
	return v;
}

struct job
{
	std::uint64_t block = 0;
	std::uint64_t remaining = 0;
	std::uint64_t sent = 0;
	std::int64_t last_progress_ms = 0;
	bool hedge_copy = false;
};

struct lane
{
	std::uint64_t id = 0;
	std::size_t source = 0;
	std::deque<job> jobs;
	std::int64_t ready_at = 0;
	std::uint64_t total_sent = 0;
};

struct block_state
{
	bool done = false;
	bool hedged = false;
	std::uint32_t copies = 0;
};

struct source_result
{
	std::uint64_t useful_bytes = 0;
	std::uint64_t wasted_bytes = 0;
	double share = 0.0;
	double ideal_share = 0.0;
	std::uint32_t peak_lanes = 0;
	double peak_rate_short = 0.0;
};

struct result
{
	bool completed = false;
	std::int64_t finish_ms = 0;
	std::uint64_t useful_bytes = 0;
	std::uint64_t wasted_bytes = 0;
	std::vector<source_result> sources;
};

struct simulator
{
	scenario const& sc;
	bool use_scheduler;
	config cfg;

	std::vector<block_state> blocks;
	std::uint64_t blocks_done = 0;
	std::vector<std::vector<lane>> lanes;
	std::vector<source_result> result_sources;
	std::uint64_t next_lane_id = 1;
	std::uint64_t total_wasted = 0;
	scheduler sched;

	simulator(scenario const& s, bool scheduler_mode)
		: sc(s)
		, use_scheduler(scheduler_mode)
		, blocks((s.total_bytes + s.block_bytes - 1) / s.block_bytes)
		, lanes(s.sources.size())
		, result_sources(s.sources.size())
		, sched(make_config(s))
	{
		cfg = sched.cfg();
	}

	static config make_config(scenario const& s)
	{
		config c;
		c.max_lanes_per_group = std::uint32_t(s.max_lanes_per_group);
		c.hedge_ms = s.hedge_ms;
		c.hedge_waste_ratio = s.hedge_waste_ratio;
		c.slow_grace_ms = s.slow_grace_ms;
		return c;
	}

	lane& add_lane(std::size_t si, std::int64_t now)
	{
		lane l;
		l.id = next_lane_id++;
		l.source = si;
		l.ready_at = now + sc.sources[si].latency_ms;
		lanes[si].push_back(std::move(l));
		return lanes[si].back();
	}

	void remove_extra_lanes(std::size_t si, std::size_t target, std::int64_t /*now*/)
	{
		while (lanes[si].size() > target)
		{
			lane& l = lanes[si].back();
			for (auto const& j : l.jobs)
			{
				if (blocks[j.block].done) continue;
				result_sources[si].wasted_bytes += j.sent;
				total_wasted += j.sent;
				if (blocks[j.block].copies > 0) --blocks[j.block].copies;
			}
			lanes[si].pop_back();
		}
	}

	std::uint64_t lane_rate_bytes(std::size_t si, std::int64_t now) const
	{
		// A source's capacity is shared by the connections that actually have
		// work queued. Idle lanes do not consume capacity.
		std::uint64_t active = 0;
		for (lane const& l : lanes[si])
			if (!l.jobs.empty()) ++active;
		if (active == 0) return 0;
		double const cap = capacity_mib(sc.sources[si].schedule, now) * double(MiB);
		double rate = cap / double(active);
		double const lane_cap = sc.sources[si].lane_cap_mib_per_s * double(MiB);
		if (lane_cap > 0.0) rate = std::min(rate, lane_cap);
		if (rate < 0.0) rate = 0.0;
		return std::uint64_t(rate);
	}

	std::uint64_t cap_blocks_for(lane const& l, std::int64_t now) const
	{
		if (!use_scheduler) return baseline_queue_blocks;
		std::int64_t const cap = sched.inflight_cap_bytes(l.id, now);
		std::uint64_t const b = (std::uint64_t(cap) + sc.block_bytes - 1) / sc.block_bytes;
		return std::max<std::uint64_t>(1, b);
	}

	std::uint64_t find_unassigned() const
	{
		for (std::uint64_t i = 0; i < blocks.size(); ++i)
		{
			if (!blocks[i].done && blocks[i].copies == 0) return i;
		}
		return std::numeric_limits<std::uint64_t>::max();
	}

	void assign_one(lane& l, std::uint64_t block, std::int64_t now, bool hedge)
	{
		job j;
		j.block = block;
		j.remaining = std::min<std::uint64_t>(sc.block_bytes, sc.total_bytes - block * sc.block_bytes);
		j.last_progress_ms = now;
		j.hedge_copy = hedge;
		if (l.jobs.empty()) l.ready_at = now + sc.sources[l.source].latency_ms;
		l.jobs.push_back(j);
		++blocks[block].copies;
	}

	void fill_queues(std::int64_t now)
	{
		// Spread work round-robin across lanes instead of filling the first
		// lane to its cap. This mirrors independent HTTP requests: when only a
		// few blocks are left they should still be served by all live lanes,
		// not serialized behind one connection.
		std::vector<lane*> order;
		for (std::size_t si = 0; si < lanes.size(); ++si)
			for (lane& l : lanes[si]) order.push_back(&l);
		if (use_scheduler)
		{
			std::stable_sort(order.begin(), order.end(),
				[this](lane const* a, lane const* b)
				{
					double const ra = sched.rate_short(a->id);
					double const rb = sched.rate_short(b->id);
					if (ra != rb) return ra > rb;
					return a->id < b->id;
				});
		}
		bool progress = true;
		while (progress)
		{
			progress = false;
			for (lane* lp : order)
			{
				lane& l = *lp;
				std::uint64_t const limit = cap_blocks_for(l, now);
				if (l.jobs.size() >= limit) continue;
				std::uint64_t const b = find_unassigned();
				if (b == std::numeric_limits<std::uint64_t>::max()) break;
				assign_one(l, b, now, false);
				progress = true;
			}
		}
	}

	// The in-flight budget shrinks when a source gets slower. In libtorrent
	// this is the "cancel queued block requests" path; here we drop the tail
	// of the lane's queue and let the block be picked up by another lane.
	void trim_queues(std::int64_t now)
	{
		if (!use_scheduler) return;
		for (std::size_t si = 0; si < lanes.size(); ++si)
		{
			for (lane& l : lanes[si])
			{
				std::uint64_t const limit = cap_blocks_for(l, now);
				while (l.jobs.size() > limit)
				{
					job j = l.jobs.back();
					l.jobs.pop_back();
					if (blocks[j.block].done) continue;
					result_sources[si].wasted_bytes += j.sent;
					total_wasted += j.sent;
					if (blocks[j.block].copies > 0) --blocks[j.block].copies;
				}
			}
		}
	}

	void complete_block(lane& l, std::int64_t now)
	{
		// The front job of this lane has just transferred all its bytes.
		job const done = l.jobs.front();
		l.jobs.pop_front();
		if (blocks[done.block].done) return;

		blocks[done.block].done = true;
		++blocks_done;
		result_sources[l.source].useful_bytes += done.sent;

		// Remove duplicate copies of this block from every lane. Bytes they
		// already transferred are wasted work.
		for (std::size_t si = 0; si < lanes.size(); ++si)
		{
			for (auto it = lanes[si].begin(); it != lanes[si].end();)
			{
				for (auto jt = it->jobs.begin(); jt != it->jobs.end();)
				{
					if (jt->block == done.block)
					{
						result_sources[si].wasted_bytes += jt->sent;
						total_wasted += jt->sent;
						jt = it->jobs.erase(jt);
					}
					else ++jt;
				}
				++it;
			}
		}
	}

	void transfer(std::int64_t now)
	{
		for (std::size_t si = 0; si < lanes.size(); ++si)
		{
			std::uint64_t const rate = lane_rate_bytes(si, now);
			if (rate == 0) continue;
			for (lane& l : lanes[si])
			{
				if (l.jobs.empty() || now < l.ready_at) continue;
				std::uint64_t budget = std::uint64_t(double(rate) * double(tick_ms) / 1000.0);
				while (budget > 0 && !l.jobs.empty() && now >= l.ready_at)
				{
					job& j = l.jobs.front();
					if (blocks[j.block].done)
					{
						l.jobs.pop_front();
						continue;
					}
					std::uint64_t const x = std::min(budget, j.remaining);
					j.remaining -= x;
					j.sent += x;
					l.total_sent += x;
					budget -= x;
					if (x > 0) j.last_progress_ms = now;
					if (j.remaining == 0)
					{
						complete_block(l, now);
					}
					else break;
				}
			}
		}
	}

	void maybe_hedge(std::int64_t now)
	{
		if (!use_scheduler) return;
		for (std::size_t si = 0; si < lanes.size(); ++si)
		{
			for (lane& l : lanes[si])
			{
				if (l.jobs.empty() || now < l.ready_at) continue;
				job& j = l.jobs.front();
				if (j.hedge_copy || blocks[j.block].hedged || blocks[j.block].done) continue;
				if (now - j.last_progress_ms < sc.hedge_ms) continue;
				if (!sched.hedge_allowed(total_wasted, blocks_done * sc.block_bytes)) continue;

				lane* target = nullptr;
				double best_rate = -1.0;
				for (std::size_t ti = 0; ti < lanes.size(); ++ti)
				{
					if (ti == si) continue;
					for (lane& tl : lanes[ti])
					{
						bool has = false;
						for (auto const& tj : tl.jobs)
							if (tj.block == j.block) has = true;
						if (has) continue;
						std::uint64_t const limit = cap_blocks_for(tl, now);
						if (tl.jobs.size() >= limit + 1) continue;
						double const rate = sched.rate_short(tl.id);
						if (rate > best_rate)
						{
							best_rate = rate;
							target = &tl;
						}
					}
				}
				if (target == nullptr) continue;
				blocks[j.block].hedged = true;
				assign_one(*target, j.block, now, true);
			}
		}
	}

	void observe(std::int64_t now)
	{
		if (!use_scheduler) return;
		std::vector<observation> obs;
		for (std::size_t si = 0; si < lanes.size(); ++si)
		{
			for (lane const& l : lanes[si])
			{
				observation o;
				o.id = l.id;
				o.group = sc.sources[si].name;
				o.total_bytes = l.total_sent;
				o.laneable = true;
				o.webseed = true;
				obs.push_back(std::move(o));
			}
		}
		sched.observe(now, obs);
	}

	void apply_lane_targets(std::int64_t now)
	{
		if (!use_scheduler)
		{
			for (std::size_t si = 0; si < lanes.size(); ++si)
				if (lanes[si].empty()) add_lane(si, now);
			return;
		}

		std::map<std::string, std::uint32_t> targets
			= sched.target_lanes(std::uint32_t(sc.max_total_lanes));
		for (std::size_t si = 0; si < lanes.size(); ++si)
		{
			std::uint32_t target = 0;
			auto it = targets.find(sc.sources[si].name);
			if (it != targets.end()) target = it->second;
			if (target == 0) target = 1;
			while (lanes[si].size() < target) add_lane(si, now);
			remove_extra_lanes(si, target, now);
			result_sources[si].peak_lanes = std::max<std::uint32_t>(
				result_sources[si].peak_lanes, std::uint32_t(lanes[si].size()));
		}
	}

	result run()
	{
		std::int64_t now = 0;
		std::int64_t const max_ms = 3600 * 1000;
		while (blocks_done < blocks.size() && now < max_ms)
		{
			observe(now);
			apply_lane_targets(now);
			// Lanes added this tick have no scheduler history yet; they get
			// the minimum budget in cap_blocks_for(), which is enough to start.
			trim_queues(now);
			fill_queues(now);
			transfer(now);
			maybe_hedge(now);
			if (use_scheduler && std::getenv("NS_SIM_DEBUG") && (now % 50) == 0)
			{
				std::cerr << "t=" << now << " done=" << blocks_done;
				for (std::size_t si = 0; si < lanes.size(); ++si)
				{
					double rs = 0.0;
					for (lane const& l : lanes[si]) rs += sched.rate_short(l.id);
					std::cerr << " " << sc.sources[si].name << ":" << lanes[si].size()
						<< "L/" << std::fixed << std::setprecision(1)
						<< (rs / double(MiB)) << "MiB";
				}
				std::cerr << "\n";
			}
			if (use_scheduler && std::getenv("NS_SIM_DEBUG_TAIL") && now == 5750)
			{
				for (std::size_t si = 0; si < lanes.size(); ++si)
				{
					for (lane const& l : lanes[si])
					{
						std::cerr << "tail " << sc.sources[si].name << " lane " << l.id
							<< " jobs=" << l.jobs.size()
							<< " cap=" << cap_blocks_for(l, now)
							<< " rate=" << (sched.rate_short(l.id) / double(MiB))
							<< " ready=" << l.ready_at << "\n";
					}
				}
			}
			now += tick_ms;
		}

		result r;
		r.completed = blocks_done == blocks.size();
		r.finish_ms = now;
		r.wasted_bytes = total_wasted;
		r.sources = result_sources;

		std::uint64_t useful = 0;
		for (auto const& s : r.sources) useful += s.useful_bytes;
		r.useful_bytes = useful;

		double const duration_s = double(std::max<std::int64_t>(1, r.finish_ms)) / 1000.0;
		double capacity_time_total = 0.0;
		std::vector<double> capacity_time(sc.sources.size(), 0.0);
		for (std::size_t si = 0; si < sc.sources.size(); ++si)
		{
			// Integral of the source capacity over the run, sampled per tick.
			double const cap = capacity_mib(sc.sources[si].schedule, 0);
			(void)cap;
			for (std::int64_t t = 0; t < r.finish_ms; t += tick_ms)
			{
				capacity_time[si] += capacity_mib(sc.sources[si].schedule, t)
					* double(tick_ms) / 1000.0;
			}
			capacity_time_total += capacity_time[si];
		}
		for (std::size_t si = 0; si < r.sources.size(); ++si)
		{
			if (useful > 0)
				r.sources[si].share = double(r.sources[si].useful_bytes) / double(useful);
			if (capacity_time_total > 0.0)
				r.sources[si].ideal_share = capacity_time[si] / capacity_time_total;
		}
		(void)duration_s;
		return r;
	}
};

void print_result(scenario const& sc, result const& r, bool scheduler_mode)
{
	std::cout << "  " << (scheduler_mode ? "scheduler" : "baseline ")
		<< ": " << std::fixed << std::setprecision(2)
		<< (r.completed ? "complete " : "INCOMPLETE ") << std::setw(7)
		<< (double(r.finish_ms) / 1000.0) << "s"
		<< "  waste " << std::setprecision(1)
		<< (double(r.wasted_bytes) / double(MiB)) << " MiB\n";
	for (std::size_t i = 0; i < sc.sources.size(); ++i)
	{
		auto const& s = r.sources[i];
		std::cout << "    " << std::left << std::setw(8) << sc.sources[i].name
			<< std::right << std::setprecision(1)
			<< double(s.useful_bytes) / double(MiB) << " MiB"
			<< "  share " << std::setprecision(1) << (s.share * 100.0) << "%"
			<< " (ideal " << (s.ideal_share * 100.0) << "%)"
			<< "  lanes " << s.peak_lanes
			<< "  waste " << double(s.wasted_bytes) / double(MiB) << " MiB\n";
	}
}

bool check_expected(scenario const& sc, result const& r)
{
	if (!r.completed) return false;
	if (sc.expected_shares.empty()) return true;
	for (std::size_t i = 0; i < sc.sources.size(); ++i)
	{
		double const diff = std::fabs(r.sources[i].share - sc.expected_shares[i]);
		if (diff > sc.expected_share_tolerance)
		{
			std::cout << "    FAIL: " << sc.sources[i].name << " share "
				<< (r.sources[i].share * 100.0) << "% expected "
				<< (sc.expected_shares[i] * 100.0) << "% +/- "
				<< (sc.expected_share_tolerance * 100.0) << "%\n";
			return false;
		}
	}
	return true;
}

std::vector<scenario> make_scenarios()
{
	std::vector<scenario> out;

	{
		scenario s;
		s.name = "equal";
		s.description = "3 equal sources (20 MiB/s each)";
		s.sources = {
			{"A", {{0, 20.0}}, 80},
			{"B", {{0, 20.0}}, 80},
			{"C", {{0, 20.0}}, 80},
		};
		s.expected_shares = {1.0 / 3.0, 1.0 / 3.0, 1.0 / 3.0};
		s.expected_share_tolerance = 0.05;
		out.push_back(std::move(s));
	}

	{
		scenario s;
		s.name = "ratio321";
		s.description = "3 sources at 30/20/10 MiB/s (expect 50/33/17%)";
		s.sources = {
			{"A", {{0, 30.0}}, 80},
			{"B", {{0, 20.0}}, 80},
			{"C", {{0, 10.0}}, 80},
		};
		s.expected_shares = {0.5, 1.0 / 3.0, 1.0 / 6.0};
		s.expected_share_tolerance = 0.06;
		out.push_back(std::move(s));
	}

	{
		scenario s;
		s.name = "shift";
		s.description = "speeds swap at 2s: A 30->5, B 20->25, C 10->25 MiB/s";
		s.sources = {
			{"A", {{0, 30.0}, {2000, 5.0}}, 80},
			{"B", {{0, 20.0}, {2000, 25.0}}, 80},
			{"C", {{0, 10.0}, {2000, 25.0}}, 80},
		};
		s.expected_share_tolerance = 0.0;
		out.push_back(std::move(s));
	}

	{
		scenario s;
		s.name = "stall";
		s.description = "B stops at 1.5s and resumes at 5.5s (hedge/recovery)";
		s.sources = {
			{"A", {{0, 30.0}}, 80},
			{"B", {{0, 20.0}, {1500, 0.0}, {5500, 20.0}}, 80},
			{"C", {{0, 10.0}}, 80},
		};
		s.hedge_ms = 2500;
		s.expected_share_tolerance = 0.0;
		out.push_back(std::move(s));
	}

	{
		scenario s;
		s.name = "lanes";
		s.description = "4 sources at 16 MiB/s each, one connection capped at 4 MiB/s";
		for (char const* name : {"A", "B", "C", "D"})
		{
			source_spec src;
			src.name = name;
			src.schedule = {{0, 16.0}};
			src.latency_ms = 150;
			src.lane_cap_mib_per_s = 4.0;
			s.sources.push_back(std::move(src));
		}
		s.expected_shares = {0.25, 0.25, 0.25, 0.25};
		s.expected_share_tolerance = 0.06;
		out.push_back(std::move(s));
	}

	{
		scenario s;
		s.name = "slow_dead";
		s.description = "3 sources at 30/20/0.2 MiB/s (slow source stays alive)";
		s.sources = {
			{"A", {{0, 30.0}}, 80},
			{"B", {{0, 20.0}}, 80},
			{"C", {{0, 0.2}}, 80},
		};
		s.expected_share_tolerance = 0.0;
		out.push_back(std::move(s));
	}

	return out;
}

} // namespace

int main(int argc, char** argv)
{
	std::string wanted = "all";
	for (int i = 1; i < argc; ++i)
	{
		std::string arg = argv[i];
		if (arg == "--scenario" && i + 1 < argc) wanted = argv[++i];
		else if (arg == "--help" || arg == "-h")
		{
			std::cout << "usage: ns_scheduler_sim [--scenario all|equal|ratio321|shift|stall|lanes|slow_dead]\n";
			return 0;
		}
	}

	std::vector<scenario> all = make_scenarios();
	bool any_failed = false;
	bool found = false;
	for (auto const& sc : all)
	{
		if (wanted != "all" && wanted != sc.name) continue;
		found = true;
		std::cout << "=== " << sc.name << ": " << sc.description << " ===\n";
		simulator base(sc, false);
		result const rb = base.run();
		print_result(sc, rb, false);
		simulator sched_sim(sc, true);
		result const rs = sched_sim.run();
		print_result(sc, rs, true);
		bool const ok = check_expected(sc, rs);
		std::cout << "  result: " << (ok ? "PASS" : "FAIL") << "\n\n";
		if (!ok) any_failed = true;
	}
	if (!found)
	{
		std::cerr << "unknown scenario: " << wanted << "\n";
		return 2;
	}
	return any_failed ? 1 : 0;
}
