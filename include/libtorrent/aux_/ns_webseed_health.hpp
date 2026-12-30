/*

Copyright (c) 2026, NodeStone contributors
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD
license, see LICENSE file.
*/

#ifndef TORRENT_NS_WEBSEED_HEALTH_HPP_INCLUDED
#define TORRENT_NS_WEBSEED_HEALTH_HPP_INCLUDED

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>

namespace libtorrent::aux {

// Nodestone (NCP): shared health state for web-seed endpoints. All lanes of a
// group (and all groups that resolve to the same host) consult the same table,
// so one bad IP or a broken DNS name cools down every lane at once instead of
// each lane discovering it on its own.
class ns_webseed_health
{
public:
	static constexpr std::int64_t initial_endpoint_backoff_ms = 5000;
	static constexpr std::int64_t max_endpoint_backoff_ms = 60000;
	static constexpr std::int64_t dns_cooldown_ms = 60000;

	static std::string normalize_host(std::string host)
	{
		for (char& c : host)
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		return host;
	}

	static std::int64_t backoff_for_failures(int const failures)
	{
		if (failures <= 0) return 0;
		std::int64_t backoff = initial_endpoint_backoff_ms;
		for (int i = 1; i < failures && backoff < max_endpoint_backoff_ms; ++i)
			backoff = (std::min)(backoff * 2, max_endpoint_backoff_ms);
		return backoff;
	}

	// Record a failed connection attempt to endpoint and return the cooldown
	// that applies to it.
	std::int64_t on_endpoint_failure(std::string const& host
		, std::string const& endpoint, std::int64_t const now_ms)
	{
		auto& state = m_endpoints[normalize_host(host)][endpoint];
		if (state.fail_count < 32) ++state.fail_count;
		std::int64_t const backoff = backoff_for_failures(state.fail_count);
		state.cooldown_until = now_ms + backoff;
		return backoff;
	}

	// Record a failed DNS lookup for host and return the cooldown (60 s).
	std::int64_t on_dns_failure(std::string const& host, std::int64_t const now_ms)
	{
		auto& state = m_hosts[normalize_host(host)];
		if (state.dns_fail_count < 32) ++state.dns_fail_count;
		state.dns_cooldown_until = now_ms + dns_cooldown_ms;
		return dns_cooldown_ms;
	}

	// A valid payload arrived from endpoint: clear both the endpoint failure
	// record and the host-level DNS failure record.
	void on_success(std::string const& host, std::string const& endpoint)
	{
		std::string const h = normalize_host(host);
		auto host_it = m_endpoints.find(h);
		if (host_it != m_endpoints.end())
		{
			host_it->second.erase(endpoint);
			if (host_it->second.empty()) m_endpoints.erase(host_it);
		}
		m_hosts.erase(h);
	}

	std::int64_t endpoint_cooldown_ms(std::string const& host
		, std::string const& endpoint, std::int64_t const now_ms) const
	{
		std::string const h = normalize_host(host);
		auto const host_it = m_endpoints.find(h);
		if (host_it == m_endpoints.end()) return 0;
		auto const it = host_it->second.find(endpoint);
		if (it == host_it->second.end()) return 0;
		return it->second.cooldown_until > now_ms
			? it->second.cooldown_until - now_ms : 0;
	}

	std::int64_t host_cooldown_ms(std::string const& host
		, std::int64_t const now_ms) const
	{
		auto const it = m_hosts.find(normalize_host(host));
		if (it == m_hosts.end()) return 0;
		return it->second.dns_cooldown_until > now_ms
			? it->second.dns_cooldown_until - now_ms : 0;
	}

	int endpoint_fail_count(std::string const& host, std::string const& endpoint) const
	{
		auto const host_it = m_endpoints.find(normalize_host(host));
		if (host_it == m_endpoints.end()) return 0;
		auto const it = host_it->second.find(endpoint);
		return it == host_it->second.end() ? 0 : it->second.fail_count;
	}

	int host_dns_fail_count(std::string const& host) const
	{
		auto const it = m_hosts.find(normalize_host(host));
		return it == m_hosts.end() ? 0 : it->second.dns_fail_count;
	}

private:
	struct endpoint_state
	{
		int fail_count = 0;
		std::int64_t cooldown_until = 0;
	};

	struct host_state
	{
		int dns_fail_count = 0;
		std::int64_t dns_cooldown_until = 0;
	};

	std::map<std::string, std::map<std::string, endpoint_state>> m_endpoints;
	std::map<std::string, host_state> m_hosts;
};

// Pick the endpoint for a lane from the list of currently healthy endpoints.
// Rotating by lane index spreads sibling lanes across the host's addresses.
inline std::size_t ns_webseed_endpoint_index(std::size_t const lane, std::size_t const healthy_count)
{
	return healthy_count == 0 ? 0 : lane % healthy_count;
}

// Response-header timeout predicate: a timeout <= 0 disables the check, and
// the deadline is exclusive so an exact boundary tick is not a failure.
inline bool ns_webseed_timeout_expired(std::int64_t const elapsed_ms, int const timeout_seconds)
{
	if (timeout_seconds <= 0) return false;
	return elapsed_ms > std::int64_t(timeout_seconds) * 1000;
}

} // namespace libtorrent::aux

#endif // TORRENT_NS_WEBSEED_HEALTH_HPP_INCLUDED
