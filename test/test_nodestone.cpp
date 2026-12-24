/*

Copyright (c) 2026, NodeStone contributors
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

// Regression tests for the Nodestone (NCP) extension to libtorrent:
//
//   * the "ns-schemes" / "ns-mirrors" keys of the info-dictionary
//     (torrent_info::ns_schemes(), ns_mirrors(), has_ns_metadata())
//   * the raw file-tree paths collected while parsing
//     (torrent_info::ns_file_paths())
//   * the translation of that metadata into web seeds, observable through
//     torrent_handle::url_seeds()
//
// These are the only automated checks covering the fork's own patch, so they
// deliberately pin the exact URL shapes the NodeStone SDK and clients rely on.
// Keep them in sync with NodeStoneSDK/docs/libtorrent-patch.md.

#include "libtorrent/add_torrent_params.hpp"
#include "libtorrent/aux_/parse_url.hpp"
#include "libtorrent/aux_/proxy_settings.hpp"
#include "libtorrent/bencode.hpp"
#include "libtorrent/bdecode.hpp"
#include "libtorrent/create_torrent.hpp"
#include "libtorrent/entry.hpp"
#include "libtorrent/error_code.hpp"
#include "libtorrent/hasher.hpp"
#include "libtorrent/load_torrent.hpp"
#include "libtorrent/session.hpp"
#include "libtorrent/sha1_hash.hpp"
#include "libtorrent/span.hpp"
#include "libtorrent/torrent_flags.hpp"
#include "libtorrent/torrent_handle.hpp"
#include "libtorrent/torrent_info.hpp"
#include "libtorrent/aux_/torrent.hpp"
#include "libtorrent/aux_/session_impl.hpp"

#include "settings.hpp"
#include "test.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <cstdio>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

using namespace lt;
using lt::aux::ns_apply_no_proxy;
using lt::aux::ns_no_proxy_matches;
using lt::aux::ns_no_proxy_matches_url;

namespace {

	// The smallest piece size BitTorrent v2 allows.
	constexpr int ns_piece_size = 16 * 1024;

	// One fixture file: the path below the torrent's name (its first element
	// being the origin host, as Nodestone specifies) and the bytes stored in
	// it. The content only matters through the v2 hashes, but keeping it
	// distinct per file makes a failure easier to attribute.
	struct ns_file
	{
		std::string path;
		std::string content;
	};

	std::string ns_blob(char const seed, int const size)
	{
		std::string out;
		out.reserve(std::size_t(size));
		for (int i = 0; i < size; ++i)
			out.push_back(char(seed + char(i % 7)));
		return out;
	}

	sha256_hash ns_hash_pair(sha256_hash const& left, sha256_hash const& right)
	{
		hasher256 h;
		h.update(left.data(), sha256_hash::size());
		h.update(right.data(), sha256_hash::size());
		return h.final();
	}

	// Number of Merkle leaves for a piece: the next power of two at or above
	// the number of 16 KiB blocks in it (BEP 52 pads the last piece's tree).
	int ns_num_leafs(int const blocks)
	{
		int n = 1;
		while (n < blocks) n <<= 1;
		return n;
	}

	sha256_hash ns_merkle_root(std::vector<sha256_hash> leaves)
	{
		// every call to set_hash2() needs a non-zero hash, and an all-zero
		// leaf would make the whole root look "unset" to libtorrent
		for (auto& l : leaves)
			if (l.is_all_zeros()) l = sha256_hash::max();

		while (leaves.size() > 1)
		{
			std::vector<sha256_hash> next;
			next.reserve(leaves.size() / 2);
			for (std::size_t i = 0; i + 1 < leaves.size(); i += 2)
				next.push_back(ns_hash_pair(leaves[i], leaves[i + 1]));
			leaves.swap(next);
		}
		return leaves.front();
	}

	// Fills in the v2 piece hashes of `t` from the in-memory contents.
	//
	// libtorrent's own set_piece_hashes() reads the files from disk through a
	// background disk-io thread pool. Keeping these tests hermetic is worth
	// the few lines here, and it mirrors what NodeStoneSDK's end-to-end suite
	// does for the same reason.
	void ns_fill_v2_hashes(create_torrent& t, std::map<std::string, std::string> const& contents)
	{
		int const blocks_per_piece = ns_piece_size / default_block_size;

		auto const& files = t.file_list();
		for (file_index_t const f : t.file_range())
		{
			if (files[f].flags & file_storage::flag_pad_file) continue;

			auto const found = contents.find(files[f].filename);
			TEST_CHECK(found != contents.end());
			if (found == contents.end()) continue;
			std::string const& data = found->second;

			int const num_pieces = int((data.size() + ns_piece_size - 1) / ns_piece_size);
			bool const short_file = data.size() < std::size_t(ns_piece_size);

			for (int piece = 0; piece < num_pieces; ++piece)
			{
				// a file smaller than one piece pads its merkle tree to the
				// next power of two of its block count; larger files always
				// use a full piece worth of leaves
				std::size_t const num_leaves = short_file
					? std::size_t(ns_num_leafs(int((data.size() + default_block_size - 1) / default_block_size)))
					: std::size_t(blocks_per_piece);
				std::vector<sha256_hash> leaves(num_leaves);

				for (int block = 0; block < blocks_per_piece; ++block)
				{
					std::size_t const offset = std::size_t(piece) * ns_piece_size
						+ std::size_t(block) * default_block_size;
					if (offset >= data.size()) break;
					std::size_t const len = std::min<std::size_t>(
						std::size_t(default_block_size), data.size() - offset);
					leaves[std::size_t(block)] = hasher256(
						span<char const>(data.data() + offset, int(len))).final();
				}

				t.set_hash2(f, piece_index_t::diff_type(piece), ns_merkle_root(std::move(leaves)));
			}
		}
	}

	// Builds a Nodestone torrent: a BitTorrent v2-only metainfo file whose
	// info-dictionary carries "ns-schemes" and "ns-mirrors" alongside the file
	// tree that encodes each file's origin URL.
	std::vector<char> ns_make_torrent(std::string const& name
		, std::vector<ns_file> const& files
		, std::vector<std::string> const& schemes
		, std::map<std::string, std::vector<std::string>> const& mirrors)
	{
		std::map<std::string, std::string> contents;
		std::vector<create_file_entry> entries;
		entries.reserve(files.size());
		for (auto const& f : files)
		{
			std::string const path = name + "/" + f.path;
			entries.emplace_back(path, std::int64_t(f.content.size()));
			contents.emplace(path, f.content);
		}

		create_torrent t(std::move(entries), ns_piece_size, create_torrent::v2_only);
		ns_fill_v2_hashes(t, contents);

		// The extension keys live inside "info", so they are covered by the
		// v2 info-hash just like any other info-dictionary field.
		entry torrent = t.generate();
		entry& info = torrent["info"];

		entry scheme_list(entry::list_type{});
		for (auto const& s : schemes)
			scheme_list.list().emplace_back(s);
		info["ns-schemes"] = std::move(scheme_list);

		entry mirror_dict(entry::dictionary_type{});
		for (auto const& mirror : mirrors)
		{
			entry prefix_list(entry::list_type{});
			for (auto const& p : mirror.second)
				prefix_list.list().emplace_back(p);
			mirror_dict[mirror.first] = std::move(prefix_list);
		}
		info["ns-mirrors"] = std::move(mirror_dict);

		return bencode(torrent);
	}

	// the same file tree as ns_make_torrent() but without any Nodestone keys:
	// the control case, where the extension must stay completely inert
	std::vector<char> ns_make_plain_torrent(std::string const& name, std::vector<ns_file> const& files)
	{
		std::map<std::string, std::string> contents;
		std::vector<create_file_entry> entries;
		entries.reserve(files.size());
		for (auto const& f : files)
		{
			std::string const path = name + "/" + f.path;
			entries.emplace_back(path, std::int64_t(f.content.size()));
			contents.emplace(path, f.content);
		}

		create_torrent t(std::move(entries), ns_piece_size, create_torrent::v2_only);
		ns_fill_v2_hashes(t, contents);
		return bencode(t.generate());
	}

	// a BitTorrent v1-only torrent carrying Nodestone keys: there is no file
	// tree to read origin URLs from, so the extension must stay inert
	std::vector<char> ns_make_v1_torrent(std::string const& name, std::string const& content)
	{
		std::vector<create_file_entry> entries;
		entries.emplace_back(name, std::int64_t(content.size()));

		create_torrent t(std::move(entries), ns_piece_size, create_torrent::v1_only);
		for (piece_index_t const i : t.piece_range())
			t.set_hash(i, sha1_hash::max());

		entry torrent = t.generate();
		entry& info = torrent["info"];
		entry scheme_list(entry::list_type{});
		scheme_list.list().emplace_back("https");
		info["ns-schemes"] = std::move(scheme_list);
		return bencode(torrent);
	}

	std::shared_ptr<torrent_info const> ns_parse(std::vector<char> const& bytes)
	{
		error_code ec;
		add_torrent_params atp = load_torrent_buffer(
			span<char const>(bytes.data(), int(bytes.size())), ec, load_torrent_limits{});
		TEST_CHECK(!ec);
		if (ec) std::printf("  parse error: %s\n", ec.message().c_str());
		TEST_CHECK(atp.ti != nullptr);
		if (atp.ti) TEST_CHECK(atp.ti->is_valid());
		return atp.ti;
	}

	// Adds an already-parsed torrent to a fresh session and returns the handle.
	//
	// torrent::init() — and with it add_ns_web_seeds() — runs synchronously
	// inside session::add_torrent(), so the web seeds are in place by the time
	// this returns. The torrent is left paused and is not hash-checked, so a
	// test never opens a socket or touches the disk for content that is not
	// there.
	torrent_handle ns_add(session& ses, std::shared_ptr<torrent_info const> const& ti
		, std::vector<std::string> const& url_seeds = {})
	{
		add_torrent_params p;
#if TORRENT_ABI_VERSION < 4
		// Before ABI 4 add_torrent_params::ti is a non-const shared_ptr. The
		// torrent_info handed over here is only ever read: add_torrent() takes
		// it by shared ownership and never mutates it, and the tests that call
		// this only inspect the resulting handle. Dropping const is therefore
		// safe, and it is the only way to keep one signature for both ABIs.
		p.ti = std::const_pointer_cast<torrent_info>(ti);
#else
		p.ti = ti;
#endif
		p.save_path = ".";
		p.flags &= ~torrent_flags::auto_managed;
		p.flags |= torrent_flags::paused;
		p.flags |= torrent_flags::no_verify_files;
		for (auto const& u : url_seeds) p.url_seeds.push_back(u);
		return ses.add_torrent(p);
	}

	// Same as ns_add(), but also supplies a prepared external
	// "web_seed_mirrors" table (the add_torrent_params field the SDK core
	// fills from the signed manifest).
	torrent_handle ns_add_mirrors(session& ses
		, std::shared_ptr<torrent_info const> const& ti
		, std::map<std::string, std::vector<web_seed_mirror_mount>> const& mirrors
		, std::vector<std::string> const& url_seeds = {})
	{
		add_torrent_params p;
#if TORRENT_ABI_VERSION < 4
		p.ti = std::const_pointer_cast<torrent_info>(ti);
#else
		p.ti = ti;
#endif
		p.save_path = ".";
		p.flags &= ~torrent_flags::auto_managed;
		p.flags |= torrent_flags::paused;
		p.flags |= torrent_flags::no_verify_files;
		for (auto const& u : url_seeds) p.url_seeds.push_back(u);
		p.web_seed_mirrors = mirrors;
		return ses.add_torrent(p);
	}

	// Returns the have_files mask of every web seed the torrent holds, keyed by
	// URL: "" for the empty mask (which *means* "has every file"), otherwise one
	// character per file (1 = marked, 0 = not).
	//
	// url_seeds() only reports the URLs, so it cannot see the failure this
	// helper exists for: a seed that is present but marked for a single file.
	//
	// aux::torrent is not thread safe: it must only be touched from the session
	// thread. Reading it straight from the test thread corrupts state and makes
	// *other* test cases crash at random, so hop onto the session's io_context
	// and wait for the result.
	std::map<std::string, std::string> ns_have_files(session& ses, torrent_handle const& h)
	{
		auto const t = h.native_handle();
		if (!t) return {};
		auto const out = std::make_shared<std::map<std::string, std::string>>();
		auto const done = std::make_shared<std::atomic<bool>>(false);
		post(ses.native_handle()->get_context(), [t, out, done] {
			*out = t->ns_web_seed_masks();
			*done = true;
		});
		for (int i = 0; i < 200 && !*done; ++i)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		TEST_CHECK(done->load());
		return *out;
	}

	// Returns the ns_paths mapping of every web seed, keyed by URL and then
	// by file index. An empty string is a real mapping (the file is served at
	// the base URL itself).
	std::map<std::string, std::map<int, std::string>> ns_seed_paths(
		session& ses, torrent_handle const& h)
	{
		auto const t = h.native_handle();
		if (!t) return {};
		auto const out = std::make_shared<std::map<std::string, std::map<int, std::string>>>();
		auto const done = std::make_shared<std::atomic<bool>>(false);
		post(ses.native_handle()->get_context(), [t, out, done] {
			*out = t->ns_web_seed_paths();
			*done = true;
		});
		for (int i = 0; i < 200 && !*done; ++i)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		TEST_CHECK(done->load());
		return *out;
	}

	void ns_print_paths(std::map<std::string, std::map<int, std::string>> const& paths)
	{
		for (auto const& [url, files] : paths)
		{
			std::printf("  seed: %s\n", url.c_str());
			for (auto const& [file, path] : files)
				std::printf("    [%d] '%s'\n", file, path.c_str());
		}
	}

	// File indices of the real (non-pad) files in order, matching the dense
	// ns_file_paths() array. Tiny v2 files are separated by pad files, so the
	// ordinal in the fixture is usually not the file_index_t.
	std::vector<int> ns_real_indices(torrent_info const& ti)
	{
		std::vector<int> out;
		for (file_index_t const i : ti.layout().file_range())
			if (!ti.layout().pad_file_at(i)) out.push_back(int(i));
		return out;
	}

	// Expected have_files mask: '1' at every given real-file ordinal (and '0'
	// at pad files).
	std::string ns_make_mask(torrent_info const& ti, std::vector<int> const& real,
		std::initializer_list<int> ordinals)
	{
		std::string mask(static_cast<std::size_t>(ti.layout().num_files()), '0');
		for (int const ordinal : ordinals)
		{
			TEST_CHECK(ordinal >= 0 && std::size_t(ordinal) < real.size());
			if (ordinal >= 0 && std::size_t(ordinal) < real.size())
				mask[static_cast<std::size_t>(real[std::size_t(ordinal)])] = '1';
		}
		return mask;
	}

	void ns_print_seeds(std::set<std::string> const& seeds)
	{
		for (auto const& u : seeds) std::printf("  seed: %s\n", u.c_str());
	}

	// settings_pack::ns_source_filter restricts which of the two delivery paths
	// a torrent may use; 0 (both) is the default the other tests rely on.
	settings_pack ns_settings(int const source_filter)
	{
		settings_pack pack = settings();
		pack.set_int(settings_pack::ns_source_filter, source_filter);
		return pack;
	}

} // anonymous namespace

// ---------------------------------------------------------------------------
// Parsing of the two info-dictionary keys
// ---------------------------------------------------------------------------

TORRENT_TEST(ns_metadata_absent)
{
	// an ordinary v2 torrent must look exactly like it did before the patch
	auto const bytes = ns_make_plain_torrent("plain"
		, {{"origin.example/a/file.bin", ns_blob('a', 4096)}});
	auto const ti = ns_parse(bytes);
	if (!ti)
	{
		return;
	}

	TEST_CHECK(!ti->has_ns_metadata());
	TEST_CHECK(ti->ns_schemes().empty());
	TEST_CHECK(ti->ns_mirrors().empty());
	// the raw paths come from the file tree, not from the extension keys, so
	// they are collected even for torrents that carry no Nodestone metadata
	TEST_EQUAL(int(ti->ns_file_paths().size()), 1);
}

TORRENT_TEST(ns_metadata_schemes_and_mirrors)
{
	auto const bytes = ns_make_torrent("meta"
		, {{"piston-meta.mojang.com/v1/packages/client.json", ns_blob('b', 300)}
			, {"launcher.mojang.com/mc/game/1.21/client.jar", ns_blob('c', 200)}}
		, {"https", "http"}
		, {{"piston-meta.mojang.com", {"http://mirror-a.example/", "http://mirror-b.example/mc"}}
			, {"launcher.mojang.com", {"http://mirror-c.example"}}});

	auto const ti = ns_parse(bytes);
	if (!ti)
	{
		return;
	}

	TEST_CHECK(ti->has_ns_metadata());

	// the list is returned verbatim, in metainfo order
	TEST_EQUAL(int(ti->ns_schemes().size()), 2);
	if (ti->ns_schemes().size() == 2)
	{
		TEST_EQUAL(ti->ns_schemes()[0], "https");
		TEST_EQUAL(ti->ns_schemes()[1], "http");
	}

	TEST_EQUAL(int(ti->ns_mirrors().size()), 2);
	auto const a = ti->ns_mirrors().find("piston-meta.mojang.com");
	TEST_CHECK(a != ti->ns_mirrors().end());
	if (a != ti->ns_mirrors().end())
	{
		TEST_EQUAL(int(a->second.size()), 2);
		if (a->second.size() == 2)
		{
			TEST_EQUAL(a->second[0], "http://mirror-a.example/");
			TEST_EQUAL(a->second[1], "http://mirror-b.example/mc");
		}
	}

	auto const c = ti->ns_mirrors().find("launcher.mojang.com");
	TEST_CHECK(c != ti->ns_mirrors().end());
	if (c != ti->ns_mirrors().end())
	{
		TEST_EQUAL(int(c->second.size()), 1);
		if (c->second.size() == 1)
			TEST_EQUAL(c->second[0], "http://mirror-c.example");
	}
}

TORRENT_TEST(ns_metadata_raw_file_paths)
{
	// ns_file_paths() must hand back the *unsanitized* path elements, with the
	// origin host first, in the same order as the non-pad files in
	// file_storage. The ':' below is the reason the raw path is kept at all:
	// sanitize_append_path_element() rewrites it on Windows, which would
	// corrupt the reconstructed URL.
	auto const bytes = ns_make_torrent("raw"
		, {{"127.0.0.1/v1/packages/client.json", ns_blob('d', 100)}
			, {"127.0.0.2:8443/mc/game/version_manifest_v2.json", ns_blob('e', 150)}}
		, {"https"}, {});

	auto const ti = ns_parse(bytes);
	if (!ti)
	{
		return;
	}

	TEST_CHECK(ti->has_ns_metadata());

	auto const& paths = ti->ns_file_paths();
	TEST_EQUAL(int(paths.size()), 2);
	if (paths.size() != 2)
	{
		return;
	}

	TEST_EQUAL(int(paths[0].size()), 4);
	if (paths[0].size() == 4)
	{
		TEST_EQUAL(paths[0][0], "127.0.0.1");
		TEST_EQUAL(paths[0][1], "v1");
		TEST_EQUAL(paths[0][2], "packages");
		TEST_EQUAL(paths[0][3], "client.json");
	}

	// the port survives in the raw path even though ':' is not a legal
	// filename character on Windows
	TEST_EQUAL(int(paths[1].size()), 4);
	if (paths[1].size() == 4)
	{
		TEST_EQUAL(paths[1][0], "127.0.0.2:8443");
		TEST_EQUAL(paths[1][1], "mc");
		TEST_EQUAL(paths[1][2], "game");
		TEST_EQUAL(paths[1][3], "version_manifest_v2.json");
	}
}

TORRENT_TEST(ns_metadata_malformed_values_are_ignored)
{
	// the parser is documented to ignore malformed hints rather than reject
	// the torrent: they are an optimisation, and the torrent stays usable
	// without them
	auto bytes = ns_make_torrent("malformed"
		, {{"origin.example/a/file.bin", ns_blob('f', 120)}}, {"https"}, {});
	{
		error_code ec;
		entry copy = bdecode(bytes, ec);
		TEST_CHECK(!ec);
		if (ec)
		{
			return;
		}

		entry& info = copy["info"];
		// wrong types for both keys
		info["ns-schemes"] = 42;
		info["ns-mirrors"] = "not-a-dictionary";
		bytes = bencode(copy);
	}

	auto const ti = ns_parse(bytes);
	if (!ti)
	{
		return;
	}

	// the keys were present but unreadable, so the flag is not set and
	// nothing is registered
	TEST_CHECK(!ti->has_ns_metadata());
	TEST_CHECK(ti->ns_schemes().empty());
	TEST_CHECK(ti->ns_mirrors().empty());
	// the file tree itself is untouched, so the raw paths still exist
	TEST_EQUAL(int(ti->ns_file_paths().size()), 1);
}

TORRENT_TEST(ns_metadata_skips_empty_entries)
{
	auto bytes = ns_make_torrent("empties"
		, {{"origin.example/a/file.bin", ns_blob('g', 120)}}, {"https"}, {});
	{
		error_code ec;
		entry copy = bdecode(bytes, ec);
		TEST_CHECK(!ec);
		if (ec)
		{
			return;
		}

		entry& info = copy["info"];

		entry scheme_list(entry::list_type{});
		scheme_list.list().emplace_back("");
		scheme_list.list().emplace_back("https");
		info["ns-schemes"] = std::move(scheme_list);

		entry prefixes(entry::list_type{});
		prefixes.list().emplace_back("");
		prefixes.list().emplace_back("http://mirror.example/");
		entry mirror_dict(entry::dictionary_type{});
		mirror_dict[""] = prefixes;
		info["ns-mirrors"] = std::move(mirror_dict);

		bytes = bencode(copy);
	}

	auto const ti = ns_parse(bytes);
	if (!ti)
	{
		return;
	}

	TEST_CHECK(ti->has_ns_metadata());
	TEST_EQUAL(int(ti->ns_schemes().size()), 1);
	if (ti->ns_schemes().size() == 1) TEST_EQUAL(ti->ns_schemes()[0], "https");
	// the empty host is dropped entirely, together with its prefixes
	TEST_CHECK(ti->ns_mirrors().empty());
}

// ---------------------------------------------------------------------------
// Web seed injection
// ---------------------------------------------------------------------------

TORRENT_TEST(ns_web_seeds_per_scheme_and_host)
{
	// one seed per (host, scheme) pair: two hosts and two schemes give four,
	// and each URL is the bare origin root — the per-file path is carried
	// separately in web_seed_t::ns_paths
	auto const bytes = ns_make_torrent("seeds"
		, {{"piston-meta.mojang.com/v1/packages/client.json", ns_blob('h', 100)}
			, {"launcher.mojang.com/mc/game/1.21/client.jar", ns_blob('i', 250)}}
		, {"https", "http"}, {});

	session ses(settings());
	torrent_handle const h = ns_add(ses, ns_parse(bytes));

	std::set<std::string> const expected{
		"https://piston-meta.mojang.com/",
		"http://piston-meta.mojang.com/",
		"https://launcher.mojang.com/",
		"http://launcher.mojang.com/",
	};
	std::set<std::string> const got = h.url_seeds();
	TEST_CHECK(got == expected);
	if (got != expected) ns_print_seeds(got);
}

TORRENT_TEST(ns_web_seeds_mirrors_added_alongside_origin)
{
	// mirrors are purely for acceleration: the origin stays, and each mirror
	// prefix becomes its own seed. Host keys are matched case-insensitively
	// and prefixes are normalized by stripping trailing slashes.
	auto const bytes = ns_make_torrent("mirrors"
		, {{"piston-meta.mojang.com/v1/packages/client.json", ns_blob('j', 100)}}
		, {"https"}
		, {{"PISTON-META.MOJANG.COM", {"http://mirror-a.example//"}}});

	session ses(settings());
	torrent_handle const h = ns_add(ses, ns_parse(bytes));

	std::set<std::string> const expected{
		"https://piston-meta.mojang.com/",
		"http://mirror-a.example/",
	};
	std::set<std::string> const got = h.url_seeds();
	TEST_CHECK(got == expected);
	if (got != expected) ns_print_seeds(got);
}

TORRENT_TEST(ns_web_seeds_default_scheme_is_https)
{
	// with an empty "ns-schemes" list the implementation falls back to https,
	// which is what the protocol reference specifies
	auto const bytes = ns_make_torrent("noschemes"
		, {{"origin.example/a/file.bin", ns_blob('k', 100)}}, {}, {});

	session ses(settings());
	torrent_handle const h = ns_add(ses, ns_parse(bytes));

	std::set<std::string> const expected{"https://origin.example/"};
	std::set<std::string> const got = h.url_seeds();
	TEST_CHECK(got == expected);
	if (got != expected) ns_print_seeds(got);
}

TORRENT_TEST(ns_web_seeds_unknown_scheme_falls_back_to_https)
{
	// an unrecognized scheme is coerced to https rather than producing an
	// unusable URL
	auto const bytes = ns_make_torrent("weirdscheme"
		, {{"origin.example/a/file.bin", ns_blob('l', 100)}}, {"ipfs"}, {});

	session ses(settings());
	torrent_handle const h = ns_add(ses, ns_parse(bytes));

	std::set<std::string> const expected{"https://origin.example/"};
	std::set<std::string> const got = h.url_seeds();
	TEST_CHECK(got == expected);
	if (got != expected) ns_print_seeds(got);
}

TORRENT_TEST(ns_web_seeds_duplicate_schemes_collapse)
{
	// "https", "HTTPS", "https://" and "https:" all normalize to the same
	// scheme, so they must not multiply the seeds
	auto const bytes = ns_make_torrent("dup"
		, {{"origin.example/a/file.bin", ns_blob('m', 100)}}
		, {"https", "HTTPS", "https://", "https:"}, {});

	session ses(settings());
	torrent_handle const h = ns_add(ses, ns_parse(bytes));

	std::set<std::string> const expected{"https://origin.example/"};
	std::set<std::string> const got = h.url_seeds();
	TEST_CHECK(got == expected);
	if (got != expected) ns_print_seeds(got);
}

TORRENT_TEST(ns_web_seeds_absent_for_plain_torrents)
{
	// the extension must be a complete no-op for ordinary torrents
	auto const bytes = ns_make_plain_torrent("plain2"
		, {{"origin.example/a/file.bin", ns_blob('p', 5000)}});

	session ses(settings());
	torrent_handle const h = ns_add(ses, ns_parse(bytes));

	TEST_CHECK(h.url_seeds().empty());
}

TORRENT_TEST(ns_web_seeds_absent_for_v1_torrents)
{
	// a v1-only torrent has no file tree, hence no origin URLs: the keys must
	// be ignored rather than turned into seeds from sanitized paths
	auto const bytes = ns_make_v1_torrent("v1only", ns_blob('n', 400));

	session ses(settings());
	torrent_handle const h = ns_add(ses, ns_parse(bytes));

	TEST_CHECK(h.url_seeds().empty());
}

TORRENT_TEST(ns_web_seeds_respect_existing_ones)
{
	// seeds the user added stay, and they are not treated as duplicates of
	// the injected ones
	auto const bytes = ns_make_torrent("existing"
		, {{"origin.example/a/file.bin", ns_blob('q', 100)}}, {"https"}, {});

	session ses(settings());
	torrent_handle const h = ns_add(ses, ns_parse(bytes));
	h.add_url_seed("http://user.example/files/");

	std::set<std::string> const expected{
		"https://origin.example/",
		"http://user.example/files/",
	};
	std::set<std::string> const got = h.url_seeds();
	TEST_CHECK(got == expected);
	if (got != expected) ns_print_seeds(got);
}

TORRENT_TEST(ns_web_seeds_are_deterministic)
{
	// the injection is derived purely from the torrent's own metadata, so
	// adding the same metainfo twice must produce exactly the same set
	auto const bytes = ns_make_torrent("repeat"
		, {{"origin.example/a/file.bin", ns_blob('r', 100)}}, {"https"}, {});

	session ses(settings());
	torrent_handle const h1 = ns_add(ses, ns_parse(bytes));
	torrent_handle const h2 = ns_add(ses, ns_parse(bytes));

	TEST_CHECK(h1.url_seeds() == h2.url_seeds());
	TEST_EQUAL(int(h1.url_seeds().size()), 1);
}

TORRENT_TEST(ns_web_seeds_skip_paths_without_host)
{
	// a path with a single component has no host to seed from; it is skipped
	// while the sibling that does have one still produces its seed
	auto const bytes = ns_make_torrent("mix"
		, {{"data.bin", ns_blob('s', 100)}
			, {"origin.example/a/file.bin", ns_blob('t', 120)}}
		, {"https"}, {});

	session ses(settings());
	torrent_handle const h = ns_add(ses, ns_parse(bytes));

	std::set<std::string> const expected{"https://origin.example/"};
	std::set<std::string> const got = h.url_seeds();
	TEST_CHECK(got == expected);
	if (got != expected) ns_print_seeds(got);
}

// ---------------------------------------------------------------------------
// settings_pack::ns_source_filter
// ---------------------------------------------------------------------------

TORRENT_TEST(ns_source_filter_default_keeps_both)
{
	// 0 is the default: origin and mirrors both end up in the seed list
	auto const bytes = ns_make_torrent("filter0"
		, {{"origin.example/a/file.bin", ns_blob('x', 100)}}
		, {"https"}, {{"origin.example", {"http://mirror.example/"}}});

	session ses(ns_settings(0));
	torrent_handle const h = ns_add(ses, ns_parse(bytes));

	std::set<std::string> const expected{
		"https://origin.example/",
		"http://mirror.example/",
	};
	std::set<std::string> const got = h.url_seeds();
	TEST_CHECK(got == expected);
	if (got != expected) ns_print_seeds(got);
}

TORRENT_TEST(ns_source_filter_mirrors_only)
{
	// 1 drops the origin host and keeps only the mirror prefixes: this is the
	// "always go through the CDN" mode a launcher uses when it wants to
	// measure or enforce one delivery path
	auto const bytes = ns_make_torrent("filter1"
		, {{"origin.example/a/file.bin", ns_blob('y', 100)}}
		, {"https"}, {{"origin.example", {"http://mirror.example/"}}});

	session ses(ns_settings(1));
	torrent_handle const h = ns_add(ses, ns_parse(bytes));

	std::set<std::string> const expected{"http://mirror.example/"};
	std::set<std::string> const got = h.url_seeds();
	TEST_CHECK(got == expected);
	if (got != expected) ns_print_seeds(got);
}

TORRENT_TEST(ns_source_filter_origin_only)
{
	// 2 drops the mirrors and keeps only the origin hosts
	auto const bytes = ns_make_torrent("filter2"
		, {{"origin.example/a/file.bin", ns_blob('z', 100)}}
		, {"https"}, {{"origin.example", {"http://mirror.example/"}}});

	session ses(ns_settings(2));
	torrent_handle const h = ns_add(ses, ns_parse(bytes));

	std::set<std::string> const expected{"https://origin.example/"};
	std::set<std::string> const got = h.url_seeds();
	TEST_CHECK(got == expected);
	if (got != expected) ns_print_seeds(got);
}

TORRENT_TEST(ns_source_filter_mirrors_only_without_mirrors)
{
	// a torrent with no ns-mirrors entry has no fallback when mirrors are the
	// only allowed source: it must end up with no seeds at all rather than
	// silently falling back to the origin it was told to avoid
	auto const bytes = ns_make_torrent("filter1none"
		, {{"origin.example/a/file.bin", ns_blob('A', 100)}}, {"https"}, {});

	session ses(ns_settings(1));
	torrent_handle const h = ns_add(ses, ns_parse(bytes));

	TEST_CHECK(h.url_seeds().empty());
}

// ---------------------------------------------------------------------------
// ns_paths / have_files: the per-file invariant the injection relies on
// ---------------------------------------------------------------------------

TORRENT_TEST(ns_web_seeds_cover_every_file)
{
	// Regression: the *first* file creates a web seed and every later file hits
	// add_web_seed()'s dedupe path, so a "was this seed created by this call?"
	// test leaves have_files marking file #1 only. The seed then looks like a
	// subset seed, web_peer_connection clears the piece of every unmarked file
	// (see its on_connected) and the whole download stalls with
	// "no progress and no connected peers" while the mirror is perfectly fine.
	//
	// A two-file torrent is enough: the old code produced "10", the fixed code
	// produces "11".
	auto const bytes = ns_make_torrent("coverage"
		, {{"origin.example/a/one.bin", ns_blob('p', 100)}
			, {"origin.example/b/two.bin", ns_blob('q', 120)}}
		, {"https"}, {});

	session ses(settings());
	torrent_handle const h = ns_add(ses, ns_parse(bytes));

	auto const masks = ns_have_files(ses, h);
	for (auto const& [url, mask] : masks)
		std::printf("  %s -> %s\n", url.c_str(), mask.c_str());
	TEST_EQUAL(int(masks.size()), 1);
	auto const it = masks.find("https://origin.example/");
	TEST_CHECK(it != masks.end());
	if (it != masks.end())
	{
		// One character per file_storage entry, pad files included: a pad file
		// is never a real file, so it is legitimately unmarked. What matters is
		// that every *real* file is marked -- the old code marked only the
		// first one.
		auto const ti = ns_parse(bytes);
		std::string expected;
		for (file_index_t const i : ti->layout().file_range())
			expected.push_back(ti->layout().pad_file_at(i) ? '0' : '1');
		std::printf("  expected mask: %s\n", expected.c_str());
		TEST_EQUAL(it->second, expected);
	}
}

TORRENT_TEST(ns_web_seeds_preexisting_keeps_all_files)
{
	// The complement of ns_web_seeds_cover_every_file: when the caller already
	// supplied this exact URL, the seed is *theirs* and its empty have_files
	// must stay empty ("has every file"), not become "11" and not become "10".
	auto const bytes = ns_make_torrent("preexisting"
		, {{"origin.example/a/one.bin", ns_blob('r', 100)}
			, {"origin.example/b/two.bin", ns_blob('s', 120)}}
		, {"https"}, {});

	session ses(settings());
	// exactly what a url-list of "https://origin.example/" becomes
	torrent_handle const h = ns_add(ses, ns_parse(bytes), {"https://origin.example/"});
	auto const masks = ns_have_files(ses, h);
	for (auto const& [url, mask] : masks)
		std::printf("  %s -> %s\n", url.c_str(), mask.c_str());
	TEST_EQUAL(int(masks.size()), 1);
	auto const it = masks.find("https://origin.example/");
	TEST_CHECK(it != masks.end());
	if (it != masks.end()) TEST_EQUAL(it->second, "");
}

TORRENT_TEST(ns_file_paths_align_with_file_storage)
{
	// ns_file_paths() is dense (one entry per real file) while file_storage
	// interleaves synthesised pad files. This is the invariant that pairs a
	// raw path with a file index.
	auto const bytes = ns_make_torrent("align"
		, {{"origin.example/a/one.bin", ns_blob('u', 100)}
			, {"origin.example/a/two.bin", ns_blob('v', 70 * 1024)}
			, {"origin.example/a/three.bin", ns_blob('w', 100)}}
		, {"https"}, {});

	auto const ti = ns_parse(bytes);
	if (!ti)
	{
		return;
	}

	file_storage const& fs = ti->layout();

	int real = 0;
	for (file_index_t const i : fs.file_range())
		if (!fs.pad_file_at(i)) ++real;

	// the middle file is larger than one piece and not piece aligned, so
	// canonicalisation must have inserted at least one pad file
	TEST_CHECK(fs.num_files() > real);
	TEST_EQUAL(int(ti->ns_file_paths().size()), real);

	session ses(settings());
	torrent_handle const h = ns_add(ses, ti);
	// all three files live on the same host, so there is exactly one seed
	TEST_EQUAL(int(h.url_seeds().size()), 1);
}

// ---------------------------------------------------------------------------
// ns_no_proxy: the per-web-seed exemption from the session-wide proxy
// ---------------------------------------------------------------------------

TORRENT_TEST(ns_no_proxy_empty_list_exempts_nothing)
{
	// An empty setting is the default: every host goes through the proxy,
	// exactly as it did before the setting existed.
	TEST_CHECK(!ns_no_proxy_matches("", "example.com", 80));
	TEST_CHECK(!ns_no_proxy_matches_url("", "http://example.com/x"));
}

TORRENT_TEST(ns_no_proxy_wildcard_exempts_everything)
{
	// "*" is curl's spelling of "never use a proxy", and it is what a user
	// writes to defeat a proxy inherited from the environment.
	TEST_CHECK(ns_no_proxy_matches("*", "example.com", 443));
	TEST_CHECK(ns_no_proxy_matches(" * ", "127.0.0.1", 8080));
	TEST_CHECK(ns_no_proxy_matches_url("*", "https://anything.invalid/path"));
}

TORRENT_TEST(ns_no_proxy_bare_host_covers_subdomains_but_not_lookalikes)
{
	// This is the case that matters for a CDN: one entry has to cover the
	// whole zone, while a domain that merely ends with the same letters must
	// not be exempted.
	TEST_CHECK(ns_no_proxy_matches("example.com", "example.com", 80));
	TEST_CHECK(ns_no_proxy_matches("example.com", "a.example.com", 80));
	TEST_CHECK(ns_no_proxy_matches("example.com", "a.b.example.com", 80));

	TEST_CHECK(!ns_no_proxy_matches("example.com", "notexample.com", 80));
	TEST_CHECK(!ns_no_proxy_matches("example.com", "example.com.evil.net", 80));
	TEST_CHECK(!ns_no_proxy_matches("example.com", "example.org", 80));
}

TORRENT_TEST(ns_no_proxy_leading_dot_and_star_dot_are_the_same)
{
	// curl accepts ".example.com" and "*.example.com" for the same thing; a
	// user who copies a no_proxy value between tools should get the same
	// answer here.
	for (char const* entry : {".example.com", "*.example.com"})
	{
		TEST_CHECK(ns_no_proxy_matches(entry, "example.com", 80));
		TEST_CHECK(ns_no_proxy_matches(entry, "a.example.com", 80));
		TEST_CHECK(!ns_no_proxy_matches(entry, "notexample.com", 80));
	}
}

TORRENT_TEST(ns_no_proxy_is_case_insensitive)
{
	TEST_CHECK(ns_no_proxy_matches("Example.COM", "a.example.com", 80));
	TEST_CHECK(ns_no_proxy_matches("example.com", "A.EXAMPLE.COM", 80));
	TEST_CHECK(ns_no_proxy_matches_url("EXAMPLE.com", "http://a.Example.com/x"));
}

TORRENT_TEST(ns_no_proxy_entries_may_carry_a_port)
{
	// A port in the entry narrows the exemption to that port, which is how a
	// user says "the tool on 8080 is local, the CDN on 443 is not".
	TEST_CHECK(ns_no_proxy_matches("example.com:8080", "example.com", 8080));
	TEST_CHECK(!ns_no_proxy_matches("example.com:8080", "example.com", 80));
	TEST_CHECK(!ns_no_proxy_matches("example.com:8080", "example.com", 443));

	// The same narrowing applies through the URL form.
	TEST_CHECK(ns_no_proxy_matches_url("example.com:8080", "http://example.com:8080/x"));
	TEST_CHECK(!ns_no_proxy_matches_url("example.com:8080", "http://example.com/x"));
}

TORRENT_TEST(ns_no_proxy_multiple_entries_are_comma_separated)
{
	char const* list = "a.example.com, b.example.com:81 ,*.c.example.com";
	TEST_CHECK(ns_no_proxy_matches(list, "a.example.com", 80));
	TEST_CHECK(ns_no_proxy_matches(list, "host.b.example.com", 81));
	TEST_CHECK(ns_no_proxy_matches(list, "c.example.com", 443));
	TEST_CHECK(!ns_no_proxy_matches(list, "b.example.com", 80));
	TEST_CHECK(!ns_no_proxy_matches(list, "d.example.com", 80));
}

TORRENT_TEST(ns_no_proxy_url_without_a_port_uses_the_scheme_default)
{
	// A web seed URL usually omits the port, so the exemption has to be
	// checked against the port the connection will actually use.
	TEST_CHECK(ns_no_proxy_matches_url("example.com:443", "https://example.com/x"));
	TEST_CHECK(ns_no_proxy_matches_url("example.com:80", "http://example.com/x"));
	TEST_CHECK(!ns_no_proxy_matches_url("example.com:443", "http://example.com/x"));
	TEST_CHECK(!ns_no_proxy_matches_url("example.com:80", "https://example.com/x"));
}

TORRENT_TEST(ns_no_proxy_unparseable_url_keeps_the_proxy)
{
	// Failing closed here means a malformed URL is treated like any other URL
	// rather than silently bypassing the proxy the operator configured.
	TEST_CHECK(!ns_no_proxy_matches_url("*", "not a url"));
	TEST_CHECK(!ns_no_proxy_matches_url("example.com", "not a url"));
}

TORRENT_TEST(ns_apply_no_proxy_clears_the_proxy_when_exempt)
{
	aux::proxy_settings ps;
	ps.type = settings_pack::http_pw;
	ps.hostname = "proxy.internal";
	ps.port = 3128;
	ps.username = "alice";
	ps.password = "s3cr3t";

	// Exempt: the credentials in particular must not survive, or they would be
	// offered to the origin on the direct connection.
	aux::ns_apply_no_proxy(ps, "cdn.example", "https://cdn.example/file.bin");
	TEST_CHECK(ps.type == settings_pack::none);
	TEST_CHECK(ps.hostname.empty());
	TEST_CHECK(ps.port == 0);
	TEST_CHECK(ps.username.empty());
	TEST_CHECK(ps.password.empty());
}

TORRENT_TEST(ns_apply_no_proxy_leaves_a_covered_host_alone)
{
	aux::proxy_settings ps;
	ps.type = settings_pack::http;
	ps.hostname = "proxy.internal";
	ps.port = 3128;

	aux::ns_apply_no_proxy(ps, "cdn.example", "https://other.example/file.bin");
	TEST_CHECK(ps.type == settings_pack::http);
	TEST_CHECK(ps.hostname == "proxy.internal");
	TEST_CHECK(ps.port == 3128);
}

TORRENT_TEST(ns_no_proxy_is_a_string_setting_that_round_trips)
{
	// The SDK sets this through settings_pack like any other setting, so it has
	// to survive being packed and queried; a name collision or a missing
	// registration would show up here.
	settings_pack pack;
	pack.set_str(settings_pack::ns_no_proxy, "a.example, b.example:81");
	TEST_CHECK(pack.get_str(settings_pack::ns_no_proxy) == "a.example, b.example:81");

	settings_pack const defaults;
	TEST_CHECK(defaults.get_str(settings_pack::ns_no_proxy).empty());
}

// ---------------------------------------------------------------------------
// Prepared external web_seed_mirrors table (add_torrent_params::
// web_seed_mirrors): the SDK core expands ${VAR}, validates URLs and hands
// the result to libtorrent. These tests pin the engine-side matching and
// precedence semantics.
// ---------------------------------------------------------------------------

TORRENT_TEST(ns_external_mirrors_mount_matching)
{
	auto const bytes = ns_make_torrent("extmatch"
		, {{"ORIGIN.Example/libs/com/a.jar", ns_blob('a', 100)}
			, {"origin.example/libs/other/b.jar", ns_blob('b', 110)}
			, {"origin.example/top-level.txt", ns_blob('c', 120)}
			, {"origin.example/prefix/x.bin", ns_blob('d', 130)}
			, {"origin.example/libsx/file.bin", ns_blob('e', 140)}
			, {"origin.example/libs/z/keep.bin", ns_blob('f', 150)}
			, {"origin.example/exact.bin", ns_blob('g', 160)}}
		, {"https"}
		// the external table is authoritative for origin.example, so this
		// legacy mirror must be ignored for that host
		, {{"origin.example", {"http://legacy.example/"}}});

	std::map<std::string, std::vector<web_seed_mirror_mount>> const table{
		{"ORIGIN.Example", {
			// "libs" has no exact subpath match and is not a segment
			// prefix, so it matches no file
			{"libs", {"https://m-short.example"}},
			// "libs/" is a prefix only at a segment boundary
			{"libs/", {"https://m-libs.example/a"
				, "https://bad.example/trailing/"
				, "https://user:pw@bad.example/u"
				, "https://bad.example/q?x=1"
				, "https://bad.example/#frag"
				, "https://bad.example/${HOST}"
				, "ftp://bad.example/f"
				, "not-a-url"}},
			{"libs/com/", {"https://m-com.example"}},
			{"libs/other/b.jar", {"https://m-exact.example/base"}},
			// full-path (exact) mount
			{"exact.bin", {"https://m-eq.example"}},
			// invalid patterns never match, but do not invalidate the host
			{"/abs/", {"https://m-invalidfrom.example"}},
			{"", {"https://m-all.example/root", "https://m-all2.example"}}
		}}
	};

	auto const ti = ns_parse(bytes);
	if (!ti) return;
	std::vector<int> const idx = ns_real_indices(*ti);
	TEST_EQUAL(int(idx.size()), 7);
	if (idx.size() != 7) return;

	session ses(settings());
	torrent_handle const h = ns_add_mirrors(ses, ti, table);

	std::set<std::string> const expected{
		"https://origin.example/",
		"https://m-all.example/root/",
		"https://m-all2.example/",
		"https://m-libs.example/a/",
		"https://m-com.example/",
		"https://m-exact.example/base/",
		"https://m-eq.example/",
	};
	auto const got = h.url_seeds();
	TEST_CHECK(got == expected);
	if (got != expected) ns_print_seeds(got);

	std::map<std::string, std::map<int, std::string>> expected_paths;
	std::map<int, std::string> const all{
		{idx[0], "libs/com/a.jar"},
		{idx[1], "exact.bin"},
		{idx[2], "libs/other/b.jar"},
		{idx[3], "libs/z/keep.bin"},
		{idx[4], "libsx/file.bin"},
		{idx[5], "prefix/x.bin"},
		{idx[6], "top-level.txt"},
	};
	expected_paths["https://origin.example/"] = all;
	// only files with no more specific mount use the empty-prefix mounts
	std::map<int, std::string> const fallback{
		{idx[4], "libsx/file.bin"},
		{idx[5], "prefix/x.bin"},
		{idx[6], "top-level.txt"},
	};
	expected_paths["https://m-all.example/root/"] = fallback;
	expected_paths["https://m-all2.example/"] = fallback;
	expected_paths["https://m-libs.example/a/"] = {{idx[3], "z/keep.bin"}};
	expected_paths["https://m-com.example/"] = {{idx[0], "a.jar"}};
	// exact-prefix / full-mount-tail hits leave an empty relative path
	expected_paths["https://m-exact.example/base/"] = {{idx[2], ""}};
	expected_paths["https://m-eq.example/"] = {{idx[1], ""}};

	auto const paths = ns_seed_paths(ses, h);
	TEST_CHECK(paths == expected_paths);
	if (paths != expected_paths) ns_print_paths(paths);

	std::map<std::string, std::string> expected_masks{
		{"https://origin.example/", ns_make_mask(*ti, idx, {0, 1, 2, 3, 4, 5, 6})},
		{"https://m-all.example/root/", ns_make_mask(*ti, idx, {4, 5, 6})},
		{"https://m-all2.example/", ns_make_mask(*ti, idx, {4, 5, 6})},
		{"https://m-libs.example/a/", ns_make_mask(*ti, idx, {3})},
		{"https://m-com.example/", ns_make_mask(*ti, idx, {0})},
		{"https://m-exact.example/base/", ns_make_mask(*ti, idx, {2})},
		{"https://m-eq.example/", ns_make_mask(*ti, idx, {1})},
	};
	auto const masks = ns_have_files(ses, h);
	TEST_CHECK(masks == expected_masks);
}

TORRENT_TEST(ns_external_mirrors_presence_suppresses_legacy_fallback)
{
	auto const bytes = ns_make_torrent("extfallback"
		, {{"legacy.example/a.bin", ns_blob('h', 100)}
			, {"override.example/b.bin", ns_blob('i', 110)}
			, {"dup.example/c.bin", ns_blob('j', 120)}
			, {"invalid.example/d.bin", ns_blob('k', 130)}}
		, {"https"}
		, {{"legacy.example", {"http://legacy-mirror.example/"
				, "http://legacy-bad.example/?x=1"
				, "ftp://legacy-bad.example"
				, "http://user@legacy-bad.example/"}}
			, {"override.example", {"http://legacy-override.example/"}}
			, {"dup.example", {"http://legacy-dup.example/"}}
			, {"invalid.example", {"http://legacy-invalid.example/"}}});

	std::map<std::string, std::vector<web_seed_mirror_mount>> const table{
		// present with an empty mount list: no mirrors, no legacy fallback
		{"override.example", {}},
		// duplicate `from` invalidates the whole host list
		{"dup.example", {{"a", {"https://dup-a.example"}}
			, {"a", {"https://dup-b.example"}}}},
		// present with only invalid bases: no mirrors, no legacy fallback
		{"invalid.example", {{"", {"https://trailing.example/"
			, "ftp://bad.example"
			, "https://query.example/?x=1"
			, "https://frag.example/#f"
			, "https://user:pw@bad.example/u"}}}},
	};

	session ses(settings());
	torrent_handle const h = ns_add_mirrors(ses, ns_parse(bytes), table);
	std::set<std::string> const expected{
		"https://legacy.example/",
		"http://legacy-mirror.example/",
		"https://override.example/",
		"https://dup.example/",
		"https://invalid.example/",
	};
	auto const got = h.url_seeds();
	TEST_CHECK(got == expected);
	if (got != expected) ns_print_seeds(got);
}

TORRENT_TEST(ns_external_mirrors_activate_plain_file_tree_torrent)
{
	// The manifest table alone (without ns-schemes/ns-mirrors) activates
	// Nodestone delivery; the default scheme is https.
	auto const bytes = ns_make_plain_torrent("extplain"
		, {{"origin.example/a/file.bin", ns_blob('l', 100)}});
	auto const ti = ns_parse(bytes);
	if (!ti) return;
	TEST_CHECK(!ti->has_ns_metadata());

	std::map<std::string, std::vector<web_seed_mirror_mount>> const table{
		{"origin.example", {{"", {"https://mirror.example/root"}}}}
	};
	session ses(settings());
	torrent_handle const h = ns_add_mirrors(ses, ti, table);

	std::set<std::string> const expected{
		"https://origin.example/",
		"https://mirror.example/root/",
	};
	auto const got = h.url_seeds();
	TEST_CHECK(got == expected);
	if (got != expected) ns_print_seeds(got);
}

TORRENT_TEST(ns_external_mirrors_collision_with_origin_base)
{
	// The mount's mirror base equals the origin base, but the prefix strips
	// "releases/" from the request path. One seed cannot carry two ns_paths
	// entries for the same file, so the alternate URL gets its own exact seed.
	auto const bytes = ns_make_torrent("extcollision"
		, {{"origin.example/releases/app.bin", ns_blob('m', 100)}}
		, {"https"}, {});
	auto const ti = ns_parse(bytes);
	if (!ti) return;
	std::vector<int> const idx = ns_real_indices(*ti);
	TEST_EQUAL(int(idx.size()), 1);
	if (idx.size() != 1) return;

	std::map<std::string, std::vector<web_seed_mirror_mount>> const table{
		{"origin.example", {{"releases/", {"https://origin.example"}}}}
	};
	session ses(settings());
	torrent_handle const h = ns_add_mirrors(ses, ti, table);

	std::set<std::string> const expected{
		"https://origin.example/",
		"https://origin.example/app.bin",
	};
	auto const got = h.url_seeds();
	TEST_CHECK(got == expected);
	if (got != expected) ns_print_seeds(got);

	std::map<std::string, std::map<int, std::string>> expected_paths{
		{"https://origin.example/", {{idx[0], "releases/app.bin"}}},
		{"https://origin.example/app.bin", {{idx[0], ""}}},
	};
	auto const paths = ns_seed_paths(ses, h);
	TEST_CHECK(paths == expected_paths);
	if (paths != expected_paths) ns_print_paths(paths);

	std::map<std::string, std::string> expected_masks{
		{"https://origin.example/", ns_make_mask(*ti, idx, {0})},
		{"https://origin.example/app.bin", ns_make_mask(*ti, idx, {0})},
	};
	TEST_CHECK(ns_have_files(ses, h) == expected_masks);
}

TORRENT_TEST(ns_external_mirrors_dedupe_identical_url)
{
	// Same base as origin and same tail: the full URL is identical, so no
	// second seed is created.
	auto const bytes = ns_make_torrent("extdedupe"
		, {{"origin.example/x.bin", ns_blob('n', 100)}}, {"https"}, {});
	auto const ti = ns_parse(bytes);
	if (!ti) return;
	std::vector<int> const idx = ns_real_indices(*ti);
	TEST_EQUAL(int(idx.size()), 1);
	if (idx.size() != 1) return;

	std::map<std::string, std::vector<web_seed_mirror_mount>> const table{
		{"origin.example", {{"", {"https://origin.example"}}}}
	};
	session ses(settings());
	torrent_handle const h = ns_add_mirrors(ses, ti, table);

	std::set<std::string> const expected{"https://origin.example/"};
	auto const got = h.url_seeds();
	TEST_CHECK(got == expected);
	if (got != expected) ns_print_seeds(got);
	std::map<std::string, std::map<int, std::string>> const expected_paths{
		{"https://origin.example/", {{idx[0], "x.bin"}}}};
	TEST_CHECK(ns_seed_paths(ses, h) == expected_paths);
}

TORRENT_TEST(ns_external_mirrors_ncp_url_encoding)
{
	// NCP encodes each path element keeping "-._~!*()" and alnum literal and
	// percent-encodes everything else with uppercase hex. Mount prefixes are
	// matched against the encoded subpath.
	auto const bytes = ns_make_torrent("encoding"
		, {{"origin.example/dir with space/!weird(1)~%\xC3\xA9.bin", ns_blob('o', 100)}}
		, {"https"}, {});
	auto const ti = ns_parse(bytes);
	if (!ti) return;
	std::vector<int> const idx = ns_real_indices(*ti);
	TEST_EQUAL(int(idx.size()), 1);
	if (idx.size() != 1) return;

	std::string const encoded = "dir%20with%20space/!weird(1)~%25%C3%A9.bin";
	std::map<std::string, std::vector<web_seed_mirror_mount>> const table{
		{"origin.example", {{"dir%20with%20space/", {"https://mirror.example/base"}}}}
	};
	session ses(settings());
	torrent_handle const h = ns_add_mirrors(ses, ti, table);

	std::set<std::string> const expected{
		"https://origin.example/",
		"https://mirror.example/base/",
	};
	auto const got = h.url_seeds();
	TEST_CHECK(got == expected);
	if (got != expected) ns_print_seeds(got);

	std::map<std::string, std::map<int, std::string>> const expected_paths{
		{"https://origin.example/", {{idx[0], encoded}}},
		{"https://mirror.example/base/", {{idx[0], "!weird(1)~%25%C3%A9.bin"}}},
	};
	auto const paths = ns_seed_paths(ses, h);
	TEST_CHECK(paths == expected_paths);
	if (paths != expected_paths) ns_print_paths(paths);
}

TORRENT_TEST(ns_external_mirrors_respect_source_filter)
{
	auto const bytes = ns_make_torrent("extfilter"
		, {{"origin.example/a/file.bin", ns_blob('p', 100)}}, {"https"}, {});
	std::map<std::string, std::vector<web_seed_mirror_mount>> const table{
		{"origin.example", {{"", {"https://mirror.example/root"}}}}
	};

	{
		session ses(ns_settings(1));
		torrent_handle const h = ns_add_mirrors(ses, ns_parse(bytes), table);
		std::set<std::string> const expected{"https://mirror.example/root/"};
		TEST_CHECK(h.url_seeds() == expected);
	}
	{
		session ses(ns_settings(2));
		torrent_handle const h = ns_add_mirrors(ses, ns_parse(bytes), table);
		std::set<std::string> const expected{"https://origin.example/"};
		TEST_CHECK(h.url_seeds() == expected);
	}
}

TORRENT_TEST(ns_url_list_ignored_for_nodestone)
{
	auto bytes = ns_make_torrent("urllist"
		, {{"origin.example/a/file.bin", ns_blob('q', 100)}}, {"https"}, {});
	error_code ec;
	entry torrent = bdecode(span<char const>(bytes.data(), int(bytes.size())), ec);
	TEST_CHECK(!ec);
	torrent["url-list"] = "http://bootstrap.example/";
	bytes = bencode(torrent);

	auto const ti = ns_parse(bytes);
	if (!ti) return;
	session ses(settings());
	torrent_handle const h = ns_add(ses, ti);
	std::set<std::string> const expected{"https://origin.example/"};
	TEST_CHECK(h.url_seeds() == expected);
	if (h.url_seeds() != expected) ns_print_seeds(h.url_seeds());

	// a plain (non-Nodestone) torrent still honours url-list
	auto plain = ns_make_plain_torrent("urllistplain"
		, {{"origin.example/a/file.bin", ns_blob('r', 100)}});
	entry plain_torrent = bdecode(span<char const>(plain.data(), int(plain.size())), ec);
	TEST_CHECK(!ec);
	plain_torrent["url-list"] = "http://bootstrap.example/";
	plain = bencode(plain_torrent);
	add_torrent_params const atp = load_torrent_buffer(
		span<char const>(plain.data(), int(plain.size())), ec, load_torrent_limits{});
	TEST_CHECK(!ec);
	TEST_EQUAL(int(atp.url_seeds.size()), 1);
	if (atp.url_seeds.size() == 1)
		TEST_EQUAL(atp.url_seeds[0], "http://bootstrap.example/");
}
