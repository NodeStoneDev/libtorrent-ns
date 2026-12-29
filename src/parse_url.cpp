/*

Copyright (c) 2008-2009, 2013-2016, 2020-2021, Arvid Norberg
Copyright (c) 2016, 2018, 2020-2021, Alden Torres
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include <algorithm>

#include "libtorrent/aux_/parse_url.hpp"
#include "libtorrent/aux_/proxy_settings.hpp"
#include "libtorrent/aux_/escape_string.hpp"
#include "libtorrent/aux_/string_util.hpp"
#include "libtorrent/string_view.hpp"

namespace libtorrent::aux {

	// returns protocol, auth, hostname, port, path
	std::tuple<std::string, std::string, std::string, int, std::string>
		parse_url_components(string_view url, error_code& ec)
	{
		std::string hostname; // hostname only
		std::string auth; // user:pass
		std::string protocol; // http or https for instance
		int port = -1;

		string_view::iterator at;
		string_view::iterator colon;
		string_view::iterator port_pos;
		bool ipv6_literal = false;

		// PARSE URL
		auto start = url.begin();
		// remove white spaces in front of the url
		while (start != url.end() && aux::is_space(*start))
			++start;
		auto end = std::find(url.begin(), url.end(), ':');
		protocol.assign(start, end);

		if (end == url.end())
		{
			ec = errors::unsupported_url_protocol;
			goto exit;
		}
		++end;
		if (end == url.end() || *end != '/')
		{
			ec = errors::unsupported_url_protocol;
			goto exit;
		}
		++end;
		if (end == url.end() || *end != '/')
		{
			ec = errors::unsupported_url_protocol;
			goto exit;
		}
		++end;
		start = end;

		at = std::find(start, url.end(), '@');
		colon = std::find(start, url.end(), ':');
		end = std::min({
			std::find(start, url.end(), '/')
			, std::find(start, url.end(), '?')
			, std::find(start, url.end(), '#')
			});

		if (at != url.end()
			&& colon != url.end()
			&& colon < at
			&& at < end)
		{
			auth.assign(start, at);
			start = at;
			++start;
		}

		// this is for IPv6 addresses
		if (start != url.end() && *start == '[')
		{
			port_pos = std::find(start, url.end(), ']');
			if (port_pos == url.end())
			{
				ec = errors::expected_close_bracket_in_address;
				goto exit;
			}
			// strip the brackets
			hostname.assign(start + 1, port_pos);
			port_pos = std::find(port_pos, url.end(), ':');
			ipv6_literal = true;
		}
		else
		{
			port_pos = std::find(start, url.end(), ':');
			if (port_pos < end) hostname.assign(start, port_pos);
			else hostname.assign(start, end);
		}

		if (hostname.empty())
		{
			ec = errors::invalid_hostname;
			goto exit;
		}
		// LDH from RFC 952/1123 for DNS hostnames; IPv6 literals additionally
		// allow ':', '%' (RFC 6874 zone separator '%25' parses as '%' + hex)
		// and '_' / '~' for zone-ID characters
		for (char const c : hostname)
		{
			if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
				|| c == '-' || c == '.')
				continue;
			if (ipv6_literal && (c == ':' || c == '%' || c == '_' || c == '~')) continue;
			ec = errors::invalid_hostname;
			goto exit;
		}

		if (port_pos < end)
		{
			++port_pos;
			for (auto i = port_pos; i < end; ++i)
			{
				if (aux::is_digit(*i)) continue;
				ec = errors::invalid_port;
				goto exit;
			}
			auto const port_num = parse_decimal(
				url.substr(std::size_t(port_pos - url.begin()), std::size_t(end - port_pos)));
			if (!port_num)
			{
				ec = errors::invalid_port;
				goto exit;
			}
			port = *port_num;
		}

		start = end;
exit:
		std::string path_component(start, url.end());
		if (path_component.empty()
			|| path_component.front() == '?'
			|| path_component.front() == '#')
		{
			path_component.insert(path_component.begin(), '/');
		}

		return std::make_tuple(std::move(protocol)
			, std::move(auth)
			, std::move(hostname)
			, port
			, path_component);
	}

	// splits a url into the base url and the path
	std::tuple<std::string, std::string>
		split_url(std::string url, error_code& ec)
	{
		std::string base;
		std::string path;

		// PARSE URL
		auto pos = std::find(url.begin(), url.end(), ':');

		if (pos == url.end() || url.end() - pos < 3
			|| *(pos + 1) != '/' || *(pos + 2) != '/')
		{
			ec = errors::unsupported_url_protocol;
			return std::make_tuple(std::move(url), std::move(path));
		}
		pos += 3; // skip "://"

		pos = std::find(pos, url.end(), '/');
		if (pos == url.end())
		{
			return std::make_tuple(std::move(url), std::move(path));
		}

		base.assign(url.begin(), pos);
		path.assign(pos, url.end());
		return std::make_tuple(std::move(base), std::move(path));
	}

	TORRENT_EXTRA_EXPORT bool is_idna(string_view hostname)
	{
		for (;;)
		{
			auto dot = hostname.find('.');
			string_view const label = (dot == string_view::npos) ? hostname : hostname.substr(0, dot);
			if (label.size() >= 4
				&& (label[0] == 'x' || label[0] == 'X')
				&& (label[1] == 'n' || label[1] == 'N')
				&& label.substr(2, 2) == "--"_sv)
				return true;
			if (dot == string_view::npos) return false;
			hostname = hostname.substr(dot + 1);
		}
	}

	bool has_tracker_query_string(string_view query_string)
	{
		static string_view const tracker_args[] = {
			"info_hash"_sv, "event"_sv, "port"_sv, "left"_sv, "key"_sv,
			"uploaded"_sv, "downloaded"_sv, "corrupt"_sv, "peer_id"_sv
		};
		while (!query_string.empty())
		{
			string_view arg;
			std::tie(arg, query_string) = aux::split_string(query_string, '&');

			auto const name = aux::split_string(arg, '=').first;
			for (auto const& tracker_arg : tracker_args)
			{
				if (aux::string_equal_no_case(name, tracker_arg))
					return true;
			}
		}
		return false;
	}

	bool same_origin(std::string const& a, std::string const& b)
	{
		// the origin is the (scheme, host, port) triple. Scheme and host are
		// compared case-insensitively. This is meant for http/https URLs: a
		// missing port is replaced by 443 for "https" and 80 otherwise.
		// userinfo, path and query are not part of the origin.
		auto const origin = [](std::string const& u) {
			error_code ec;
			std::string protocol, host, ignore;
			int port;
			std::tie(protocol, ignore, host, port, ignore) = parse_url_components(u, ec);
			if (ec) host.clear();
			if (port == -1) port = string_equal_no_case(protocol, "https") ? 443 : 80;
			return std::make_tuple(std::move(protocol), std::move(host), port);
		};
		auto const oa = origin(a);
		auto const ob = origin(b);
		return !std::get<1>(oa).empty() // parsed successfully (host non-empty)
			&& string_equal_no_case(std::get<0>(oa), std::get<0>(ob))
			&& string_equal_no_case(std::get<1>(oa), std::get<1>(ob))
			&& std::get<2>(oa) == std::get<2>(ob);
	}

	// Nodestone (NCP) extension. See aux::ns_no_proxy_matches() in
	// parse_url.hpp for the contract.
	namespace {

		// lowercases into a fresh string; the list and the host both arrive in
		// whatever case the operator typed.
		std::string ns_lower(string_view const s)
		{
			std::string out;
			out.reserve(s.size());
			for (char const c : s)
				out.push_back(aux::to_lower(c));
			return out;
		}

		// splits "host[:port]" on the *last* colon, so that a bracketed IPv6
		// literal keeps its address intact. Returns false for a port that is
		// not a number in range, which makes the caller treat the entry as
		// unusable rather than as a match.
		bool ns_split_host_port(std::string const& entry, std::string& host, int& port)
		{
			host = entry;
			port = 0;
			auto const colon = entry.rfind(':');
			if (colon == std::string::npos) return true;
			if (colon == 0) return false;

			int value = 0;
			for (std::size_t i = colon + 1; i < entry.size(); ++i)
			{
				char const c = entry[i];
				if (c < '0' || c > '9') return false;
				value = value * 10 + (c - '0');
				if (value > 65535) return false;
			}
			if (colon + 1 == entry.size()) return false;

			host = entry.substr(0, colon);
			port = value;
			return true;
		}

	} // anonymous namespace

	bool ns_no_proxy_matches(string_view const list, string_view const host, int const port)
	{
		if (list.empty()) return false;

		std::string const target = ns_lower(host);
		string_view rest = list;
		while (!rest.empty())
		{
			string_view token;
			std::tie(token, rest) = split_string(rest, ',');

			std::string entry = ns_lower(trim(token));
			if (entry.empty()) continue;
			if (entry == "*") return true;

			// "*.example.com" and ".example.com" are the same statement as
			// "example.com": this entry and everything below it.
			if (entry.size() > 1 && entry[0] == '*' && entry[1] == '.') entry.erase(0, 1);
			if (!entry.empty() && entry[0] == '.') entry.erase(0, 1);
			if (entry.empty()) continue;

			std::string entry_host;
			int entry_port = 0;
			if (!ns_split_host_port(entry, entry_host, entry_port)) continue;

			// An entry with a port only covers that port. One without covers
			// every port, which is the only reading that makes a bare
			// "no_proxy=host" useful.
			if (entry_port != 0 && entry_port != port) continue;

			if (target == entry_host) return true;
			// a subdomain is matched on a dot boundary, so "ample.com" cannot
			// cover "example.com"
			if (target.size() > entry_host.size()
				&& target[target.size() - entry_host.size() - 1] == '.'
				&& target.compare(target.size() - entry_host.size(), entry_host.size(), entry_host) == 0)
				return true;
		}
		return false;
	}

	bool ns_no_proxy_matches_url(string_view const list, string_view const url)
	{
		if (list.empty()) return false;

		error_code ec;
		std::string protocol;
		std::string host;
		int port = -1;
		std::tie(protocol, std::ignore, host, port, std::ignore) = parse_url_components(url, ec);
		if (ec || host.empty()) return false;

		if (port == -1) port = string_equal_no_case(protocol, "https") ? 443 : 80;
		return ns_no_proxy_matches(list, host, port);
	}

	void ns_apply_no_proxy(proxy_settings& ps, string_view const no_proxy, string_view const url)
	{
		// An exempt web seed gets a plain socket, so the proxy type has to go
		// to none; leaving it would make instantiate_connection() build a
		// proxy stream this seed must not use. The credentials and port are
		// cleared with it because they are meaningless without a type, and
		// nothing downstream may read them out of an exempt setting.
		if (ps.type == settings_pack::none) return;
		if (!ns_no_proxy_matches_url(no_proxy, url)) return;

		ps.type = settings_pack::none;
		ps.hostname.clear();
		ps.username.clear();
		ps.password.clear();
		ps.port = 0;
	}

	bool url_has_unencoded_chars(string_view const url)
	{
		// RFC 3986 requires control characters and space to be percent-encoded;
		// control chars also enable header/CRLF injection
		return std::any_of(url.begin(), url.end(), [](char const c) {
			auto const uc = static_cast<unsigned char>(c);
			return uc <= 0x20 || uc == 0x7f;
		});
	}

	bool is_valid_tracker_url(string_view const url)
	{
		if (url.empty())
		{
			return false;
		}

		if (url_has_unencoded_chars(url))
			return false;

		if (!string_begins_no_case("http://", url) && !string_begins_no_case("https://", url)
#if TORRENT_USE_RTC
			&& !string_begins_no_case("wss://", url) && !string_begins_no_case("ws://", url)
#endif
			&& !string_begins_no_case("udp://", url))
		{
			return false;
		}

		error_code ec;
		parse_url_components(url, ec);
		return !ec;
	}

}
