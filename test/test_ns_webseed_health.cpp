/*

Copyright (c) 2026, NodeStone contributors
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/aux_/ns_webseed_health.hpp"
#include "libtorrent/settings_pack.hpp"

#include "test.hpp"

#include <cstdint>
#include <string>

using namespace lt;
using lt::aux::ns_webseed_endpoint_index;
using lt::aux::ns_webseed_health;
using lt::aux::ns_webseed_timeout_expired;

namespace {

	std::string const host_a = "Example.COM";
	std::string const host_a_lower = "example.com";
	std::string const host_b = "mirror.example.org";
	std::string const ep1 = "10.0.0.1:8080";
	std::string const ep2 = "10.0.0.2:8080";

} // anonymous namespace

TORRENT_TEST(ns_webseed_health_endpoint_backoff_and_isolation)
{
	ns_webseed_health h;
	std::int64_t const t0 = 100000;

	// A single endpoint failure backs off for 5 seconds, independent of the
	// host name's case, and is visible to every lane of that host.
	TEST_EQUAL(h.on_endpoint_failure(host_a, ep1, t0), 5000);
	TEST_EQUAL(h.endpoint_fail_count(host_a_lower, ep1), 1);
	TEST_EQUAL(h.endpoint_cooldown_ms(host_a_lower, ep1, t0), 5000);
	TEST_EQUAL(h.endpoint_cooldown_ms(host_a_lower, ep1, t0 + 5000), 0);
	TEST_EQUAL(h.endpoint_cooldown_ms(host_a_lower, ep2, t0), 0);
	TEST_EQUAL(h.endpoint_cooldown_ms(host_b, ep1, t0), 0);

	// Repeated failures double the backoff and cap it at 60 seconds.
	TEST_EQUAL(h.on_endpoint_failure(host_a_lower, ep1, t0 + 5000), 10000);
	TEST_EQUAL(h.on_endpoint_failure(host_a_lower, ep1, t0 + 15000), 20000);
	TEST_EQUAL(h.on_endpoint_failure(host_a_lower, ep1, t0 + 35000), 40000);
	TEST_EQUAL(h.endpoint_fail_count(host_a_lower, ep1), 4);
	TEST_EQUAL(h.on_endpoint_failure(host_a_lower, ep1, t0 + 75000), 60000);
	TEST_EQUAL(h.on_endpoint_failure(host_a_lower, ep1, t0 + 135000), 60000);
	TEST_EQUAL(h.endpoint_fail_count(host_a_lower, ep1), 6);

	// A valid payload from the endpoint clears only that endpoint's state.
	TEST_EQUAL(h.endpoint_cooldown_ms(host_a_lower, ep2, t0 + 135000), 0);
	h.on_endpoint_failure(host_a_lower, ep2, t0 + 135000);
	h.on_success(host_a, ep1);
	TEST_EQUAL(h.endpoint_fail_count(host_a_lower, ep1), 0);
	TEST_EQUAL(h.endpoint_cooldown_ms(host_a_lower, ep1, t0 + 135000), 0);
	TEST_EQUAL(h.endpoint_fail_count(host_a_lower, ep2), 1);
}

TORRENT_TEST(ns_webseed_health_dns_failure_is_per_host_and_clears)
{
	ns_webseed_health h;
	std::int64_t const t0 = 5000;

	TEST_EQUAL(h.on_dns_failure(host_a, t0), ns_webseed_health::dns_cooldown_ms);
	TEST_EQUAL(h.host_cooldown_ms(host_a_lower, t0), 60000);
	TEST_EQUAL(h.host_cooldown_ms(host_a_lower, t0 + 60000), 0);
	TEST_EQUAL(h.host_dns_fail_count(host_a_lower), 1);
	TEST_EQUAL(h.host_cooldown_ms(host_b, t0), 0);

	// Endpoint health and DNS health are tracked independently.
	TEST_EQUAL(h.endpoint_fail_count(host_a_lower, ep1), 0);
	h.on_endpoint_failure(host_a_lower, ep1, t0);
	h.on_success(host_a_lower, ep1);
	TEST_EQUAL(h.host_cooldown_ms(host_a_lower, t0), 0);
	TEST_EQUAL(h.host_dns_fail_count(host_a_lower), 0);

	// A failure count is retained (though its cooldown expired) until a
	// payload succeeds, so subsequent failures resume the backoff.
	h.on_dns_failure(host_b, t0);
	h.on_dns_failure(host_b, t0 + 60000);
	TEST_EQUAL(h.host_dns_fail_count(host_b), 2);
	h.on_success(host_b, ep1);
	TEST_EQUAL(h.host_dns_fail_count(host_b), 0);
	TEST_EQUAL(h.host_cooldown_ms(host_b, t0 + 60000), 0);
}

TORRENT_TEST(ns_webseed_endpoint_routing_rotates_by_lane)
{
	TEST_EQUAL(ns_webseed_endpoint_index(0, 2), std::size_t(0));
	TEST_EQUAL(ns_webseed_endpoint_index(1, 2), std::size_t(1));
	TEST_EQUAL(ns_webseed_endpoint_index(2, 2), std::size_t(0));
	TEST_EQUAL(ns_webseed_endpoint_index(3, 2), std::size_t(1));
	TEST_EQUAL(ns_webseed_endpoint_index(0, 3), std::size_t(0));
	TEST_EQUAL(ns_webseed_endpoint_index(1, 3), std::size_t(1));
	TEST_EQUAL(ns_webseed_endpoint_index(2, 3), std::size_t(2));
	TEST_EQUAL(ns_webseed_endpoint_index(4, 3), std::size_t(1));
	TEST_EQUAL(ns_webseed_endpoint_index(0, 1), std::size_t(0));
	TEST_EQUAL(ns_webseed_endpoint_index(7, 1), std::size_t(0));
	TEST_EQUAL(ns_webseed_endpoint_index(7, 0), std::size_t(0));
}

TORRENT_TEST(ns_webseed_settings_defaults)
{
	settings_pack pack;
	TEST_EQUAL(pack.get_int(settings_pack::ns_web_seed_connect_timeout), 8);
	TEST_EQUAL(pack.get_int(settings_pack::ns_web_seed_response_timeout), 8);
	TEST_EQUAL(pack.get_int(settings_pack::ns_web_seed_connections_per_host), 8);
	TEST_EQUAL(pack.get_int(settings_pack::ns_web_seed_connections_total), 16);
	TEST_EQUAL(pack.get_bool(settings_pack::ns_web_seed_connection_budget), true);
}

TORRENT_TEST(ns_webseed_response_header_timeout_boundary)
{
	TEST_CHECK(!ns_webseed_timeout_expired(0, 8));
	TEST_CHECK(!ns_webseed_timeout_expired(8000, 8));
	TEST_CHECK(ns_webseed_timeout_expired(8001, 8));
	TEST_CHECK(!ns_webseed_timeout_expired(100000, 0));
	TEST_CHECK(!ns_webseed_timeout_expired(100000, -1));
	TEST_CHECK(ns_webseed_timeout_expired(1001, 1));
}
