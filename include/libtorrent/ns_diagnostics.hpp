#ifndef TORRENT_NS_DIAGNOSTICS_HPP_INCLUDED
#define TORRENT_NS_DIAGNOSTICS_HPP_INCLUDED

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace libtorrent {

// NodeStone diagnostics snapshot for one torrent. These structs are outside
// the stable libtorrent public API and are only consumed by the NodeStone
// engine shim.
struct ns_web_seed_diagnostic
{
	std::string url;
	std::string lane_group;
	std::string endpoint;
	std::uint8_t lane = 0;
	bool is_origin = false;
	bool connected = false;
	bool resolving = false;
	bool disabled = false;
	bool interesting = false;
	bool ephemeral = false;
	bool supports_keepalive = false;
	int stall_samples = 0;
	int lane_slow_samples = 0;
	int fail_count = 0;
	int redirect_depth = 0;
	std::int64_t total_download = 0;
	std::int64_t total_upload = 0;
};

struct ns_scheduler_group_diagnostic
{
	std::string group;
	std::uint32_t active = 0;
	double rate_short = 0.0;
	double rate_long = 0.0;
	double max_long = 0.0;
	std::int64_t first_seen_ms = 0;
};

struct ns_scheduler_entry_diagnostic
{
	std::uint64_t id = 0;
	std::string group;
	bool active = false;
	bool laneable = false;
	bool webseed = false;
	double rate_short = 0.0;
	double rate_long = 0.0;
	std::int64_t cooldown_until = 0;
};

struct ns_torrent_diagnostic
{
	std::vector<ns_web_seed_diagnostic> web_seeds;
	std::vector<ns_scheduler_group_diagnostic> scheduler_groups;
	std::vector<ns_scheduler_entry_diagnostic> scheduler_entries;
	std::map<std::string, std::uint32_t> lane_targets;
	std::uint32_t max_web_seed_connections = 0;
	bool peer_priority = false;
	int stall_retries = 0;
};

}

#endif
