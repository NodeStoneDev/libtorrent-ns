/*

Copyright (c) 2026, NodeStone contributors
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.

*/

// Loopback integration test for the Nodestone web-seed path. A local HTTP
// server accepts the first request and never sends response headers; the
// session must give up on that connection (response-header timeout / slow
// source cooldown), then recover once the server starts answering normally.

#include "libtorrent/add_torrent_params.hpp"
#include "libtorrent/bencode.hpp"
#include "libtorrent/create_torrent.hpp"
#include "libtorrent/entry.hpp"
#include "libtorrent/hasher.hpp"
#include "libtorrent/load_torrent.hpp"
#include "libtorrent/session.hpp"
#include "libtorrent/sha1_hash.hpp"
#include "libtorrent/span.hpp"
#include "libtorrent/torrent_flags.hpp"
#include "libtorrent/torrent_handle.hpp"
#include "libtorrent/torrent_info.hpp"

#include "settings.hpp"
#include "test.hpp"

#include <boost/asio.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace lt;

namespace {

	constexpr int ns_piece_size = 16 * 1024;
	using boost::asio::ip::tcp;

	class local_http_server
	{
	public:
		enum class mode { healthy, hang_headers, hang_first };

		explicit local_http_server(std::string body, std::size_t const throttle_bps = 0)
			: m_body(std::move(body))
			, m_throttle_bps(throttle_bps)
			, m_acceptor(m_io, tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0))
		{
			m_port = m_acceptor.local_endpoint().port();
			accept_one();
			m_thread = std::thread([this] { m_io.run(); });
		}

		~local_http_server() { stop(); }

		local_http_server(local_http_server const&) = delete;
		local_http_server& operator=(local_http_server const&) = delete;

		std::uint16_t port() const { return m_port; }

		void set_mode(mode const m) { m_mode.store(m, std::memory_order_release); }
		void set_fast(bool const fast) { m_fast.store(fast, std::memory_order_release); }

		bool wait_for_hang_request(std::chrono::milliseconds const timeout)
		{
			std::unique_lock<std::mutex> lock(m_mutex);
			return m_cv.wait_for(lock, timeout, [this] { return m_hang_requests > 0; });
		}

		bool wait_for_hang_closed(std::chrono::milliseconds const timeout)
		{
			std::unique_lock<std::mutex> lock(m_mutex);
			return m_cv.wait_for(lock, timeout, [this] { return m_hang_closed > 0; });
		}

		bool wait_for_healthy_closed(std::chrono::milliseconds const timeout)
		{
			std::unique_lock<std::mutex> lock(m_mutex);
			return m_cv.wait_for(lock, timeout, [this] { return m_healthy_closed > 0; });
		}

		std::int64_t hang_close_ms() const
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			return m_hang_close_ms;
		}

		int total_requests() const { return m_requests.load(); }
		int hang_requests() const
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			return m_hang_requests;
		}

	private:
		struct connection : std::enable_shared_from_this<connection>
		{
			connection(tcp::socket s, local_http_server& srv)
				: socket(std::move(s)), timer(socket.get_executor()), server(srv) {}

			void start() { read_next_request(); }

			void read_next_request()
			{
				auto self = shared_from_this();
				boost::asio::async_read_until(socket, buffer, "\r\n\r\n"
					, [this, self](boost::system::error_code const& ec, std::size_t n)
					{
						if (ec)
						{
							finish();
							return;
						}
						on_request(n);
					});
			}

			void on_request(std::size_t const n)
			{
				++server.m_requests;

				std::string request;
				auto begin = boost::asio::buffers_begin(buffer.data());
				request.assign(begin, begin + static_cast<std::ptrdiff_t>(n));
				buffer.consume(n);

				bool hang = false;
				auto const m = server.m_mode.load(std::memory_order_acquire);
				if (m == local_http_server::mode::hang_headers) hang = true;
				else if (m == local_http_server::mode::hang_first)
					hang = server.claim_first_request();

				if (hang)
				{
					server.on_hang_request();
					auto self = shared_from_this();
					// Keep the connection open until the client closes it.
					boost::asio::async_read(socket, boost::asio::buffer(discard)
						, [this, self](boost::system::error_code const&, std::size_t)
						{
							server.on_hang_closed();
						});
					return;
				}

				server.on_http_request(request);
				respond(request);
			}

			void respond(std::string const& request)
			{
				std::size_t start = 0;
				std::size_t end = server.m_body.size();
				auto const range_pos = request.find("Range: bytes=");
				if (range_pos != std::string::npos)
				{
					auto const first = range_pos + 13;
					auto const dash = request.find('-', first);
					if (dash != std::string::npos)
					{
						start = static_cast<std::size_t>(std::strtoull(
							request.substr(first, dash - first).c_str(), nullptr, 10));
						auto const line_end = request.find("\r\n", dash);
						end = static_cast<std::size_t>(std::strtoull(
							request.substr(dash + 1, line_end - dash - 1).c_str(), nullptr, 10)) + 1;
					}
				}
				if (start > server.m_body.size()) start = server.m_body.size();
				if (end > server.m_body.size()) end = server.m_body.size();
				if (end < start) end = start;

				m_response = std::make_shared<std::string>();
				*m_response = "HTTP/1.1 206 Partial Content\r\n"
					"Content-Type: application/octet-stream\r\n"
					"Accept-Ranges: bytes\r\n"
					"Content-Range: bytes " + std::to_string(start) + "-"
					+ std::to_string(end == start ? start : end - 1) + "/"
					+ std::to_string(server.m_body.size()) + "\r\n"
					"Content-Length: " + std::to_string(end - start) + "\r\n\r\n";
				m_response->append(server.m_body, start, end - start);
				m_offset = 0;
				write_next();
			}

			void write_next()
			{
				if (!m_response || m_offset >= m_response->size())
				{
					finish();
					return;
				}
				std::size_t chunk = m_response->size() - m_offset;
				if (!server.m_fast.load(std::memory_order_acquire)
					&& server.m_throttle_bps > 0)
				{
					std::size_t const per_tick = (std::max<std::size_t>)(
						size_t(1024), server.m_throttle_bps / 10);
					chunk = (std::min)(chunk, per_tick);
				}
				auto self = shared_from_this();
				boost::asio::async_write(socket
					, boost::asio::buffer(m_response->data() + m_offset, chunk)
					, [this, self, chunk](boost::system::error_code const& ec, std::size_t)
					{
						if (ec)
						{
							finish();
							return;
						}
						m_offset += chunk;
						if (m_offset >= m_response->size())
						{
							server.m_served.fetch_add(1);
							m_response.reset();
							m_offset = 0;
							read_next_request();
							return;
						}
						if (server.m_fast.load(std::memory_order_acquire))
						{
							write_next();
							return;
						}
						timer.expires_after(std::chrono::milliseconds(100));
						timer.async_wait([this, self](boost::system::error_code const& tec)
						{
							if (!tec) write_next();
						});
					});
			}

			void finish()
			{
				if (!m_healthy_done && m_response)
				{
					m_healthy_done = true;
					server.on_healthy_closed();
				}
				boost::system::error_code ignored;
				socket.shutdown(tcp::socket::shutdown_both, ignored);
				socket.close(ignored);
			}

			tcp::socket socket;
			boost::asio::streambuf buffer;
			std::array<char, 128> discard{};
			boost::asio::steady_timer timer;
			local_http_server& server;
			std::shared_ptr<std::string> m_response;
			std::size_t m_offset = 0;
			bool m_healthy_done = false;
		};

		void accept_one()
		{
			m_acceptor.async_accept(
				[this](boost::system::error_code const& ec, tcp::socket socket)
				{
					if (!ec)
					{
						auto c = std::make_shared<connection>(std::move(socket), *this);
						{
							std::lock_guard<std::mutex> lock(m_mutex);
							m_connections.push_back(c);
						}
						c->start();
						accept_one();
					}
				});
		}

		bool claim_first_request()
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			if (m_first_request_claimed) return false;
			m_first_request_claimed = true;
			return true;
		}

		void on_hang_request()
		{
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				++m_hang_requests;
				if (m_hang_requests == 1)
					m_hang_request_time = std::chrono::steady_clock::now();
			}
			m_cv.notify_all();
		}

		void on_hang_closed()
		{
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				++m_hang_closed;
				if (m_hang_closed == 1)
				{
					m_hang_close_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::steady_clock::now() - m_hang_request_time).count();
				}
			}
			m_cv.notify_all();
		}

		void on_healthy_closed()
		{
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				++m_healthy_closed;
			}
			m_cv.notify_all();
		}

		void on_http_request(std::string const&) {}

		void stop()
		{
			bool expected = false;
			if (!m_stopped.compare_exchange_strong(expected, true)) return;
			boost::asio::post(m_io, [this]
			{
				boost::system::error_code ec;
				m_acceptor.close(ec);
				std::lock_guard<std::mutex> lock(m_mutex);
				for (auto& weak : m_connections)
				{
					if (auto c = weak.lock())
					{
						boost::system::error_code ignored;
						c->socket.close(ignored);
					}
				}
				m_connections.clear();
			});
			if (m_thread.joinable()) m_thread.join();
		}

		std::string m_body;
		std::size_t m_throttle_bps;
		boost::asio::io_context m_io;
		tcp::acceptor m_acceptor;
		std::uint16_t m_port = 0;
		std::thread m_thread;
		std::atomic<bool> m_stopped{false};
		std::atomic<mode> m_mode{mode::hang_first};
		std::atomic<bool> m_fast{false};

		mutable std::mutex m_mutex;
		std::condition_variable m_cv;
		std::vector<std::weak_ptr<connection>> m_connections;
		std::atomic<int> m_requests{0};
		std::atomic<int> m_served{0};
		int m_hang_requests = 0;
		int m_hang_closed = 0;
		int m_healthy_closed = 0;
		bool m_first_request_claimed = false;
		std::chrono::steady_clock::time_point m_hang_request_time;
		std::int64_t m_hang_close_ms = -1;
	};

	sha256_hash hash_pair(sha256_hash const& left, sha256_hash const& right)
	{
		hasher256 h;
		h.update(left.data(), sha256_hash::size());
		h.update(right.data(), sha256_hash::size());
		return h.final();
	}

	int num_leafs(int blocks)
	{
		int n = 1;
		while (n < blocks) n <<= 1;
		return n;
	}

	sha256_hash merkle_root(std::vector<sha256_hash> leaves)
	{
		for (auto& l : leaves)
			if (l.is_all_zeros()) l = sha256_hash::max();
		while (leaves.size() > 1)
		{
			std::vector<sha256_hash> next;
			next.reserve(leaves.size() / 2);
			for (std::size_t i = 0; i + 1 < leaves.size(); i += 2)
				next.push_back(hash_pair(leaves[i], leaves[i + 1]));
			leaves.swap(next);
		}
		return leaves.front();
	}

	std::vector<char> make_torrent(std::string const& name
		, std::string const& host, std::string const& file
		, std::string const& content, std::string const& mirror)
	{
		std::string const path = name + "/" + host + "/" + file;
		std::vector<create_file_entry> entries;
		entries.emplace_back(path, std::int64_t(content.size()));
		create_torrent t(std::move(entries), ns_piece_size, create_torrent::v2_only);

		int const blocks_per_piece = ns_piece_size / default_block_size;
		bool const short_file = content.size() < std::size_t(ns_piece_size);
		int const num_pieces = int((content.size() + ns_piece_size - 1) / ns_piece_size);
		for (int piece = 0; piece < num_pieces; ++piece)
		{
			std::size_t const num_leaves = short_file
				? std::size_t(num_leafs(int((content.size() + default_block_size - 1) / default_block_size)))
				: std::size_t(blocks_per_piece);
			std::vector<sha256_hash> leaves(num_leaves);
			for (int block = 0; block < blocks_per_piece; ++block)
			{
				std::size_t const offset = std::size_t(piece) * ns_piece_size
					+ std::size_t(block) * default_block_size;
				if (offset >= content.size()) break;
				std::size_t const len = std::min<std::size_t>(
					std::size_t(default_block_size), content.size() - offset);
				leaves[std::size_t(block)] = hasher256(
					span<char const>(content.data() + offset, int(len))).final();
			}
			t.set_hash2(file_index_t(0), piece_index_t::diff_type(piece)
				, merkle_root(std::move(leaves)));
		}

		entry torrent = t.generate();
		entry& info = torrent["info"];
		entry schemes(entry::list_type{});
		schemes.list().emplace_back("http");
		info["ns-schemes"] = std::move(schemes);
		entry mirrors(entry::dictionary_type{});
		entry prefixes(entry::list_type{});
		prefixes.list().emplace_back(mirror);
		mirrors[host] = std::move(prefixes);
		info["ns-mirrors"] = std::move(mirrors);
		return bencode(torrent);
	}

	struct cleanup_dir
	{
		std::filesystem::path path;
		~cleanup_dir()
		{
			std::error_code ec;
			std::filesystem::remove_all(path, ec);
		}
	};

} // anonymous namespace

TORRENT_TEST(ns_webseed_header_hang_recovers_after_server_returns)
{
	auto const started = std::chrono::steady_clock::now();
	std::string content;
	constexpr int content_size = 16 * 1024 * 1024;
	content.reserve(content_size);
	for (int i = 0; i < content_size; ++i)
		content.push_back(char('a' + (i % 26)));

	// Healthy lanes are throttled to 256 KiB/s each so the download cannot
	// finish before the hanging lane reaches its 8 s header timeout. The
	// first request is served; later requests hang until the test flips the
	// server back to healthy.
	local_http_server server(content, 256 * 1024);
	auto const port = server.port();

	auto const base = std::filesystem::current_path()
		/ ("tmp_ns_webseed_integration_" + std::to_string(port));
	{
		std::error_code ec;
		std::filesystem::remove_all(base, ec);
	}
	std::filesystem::create_directories(base / "download");
	cleanup_dir cleanup{base};

	std::string const mirror = "http://127.0.0.1:" + std::to_string(port) + "/";
	std::vector<char> const torrent_bytes =
		make_torrent("nsint", "127.0.0.1", "payload.bin", content, mirror);

	settings_pack pack = settings();
	pack.set_int(settings_pack::ns_source_filter, 1);
	pack.set_int(settings_pack::ns_web_seed_response_timeout, 8);
	session ses(pack);

	add_torrent_params p;
	error_code ec;
	add_torrent_params loaded = load_torrent_buffer(
		span<char const>(torrent_bytes.data(), int(torrent_bytes.size())), ec
		, load_torrent_limits{});
	TEST_CHECK(!ec);
	if (ec) return;
	p = loaded;
	p.save_path = (base / "download").string();
	p.flags &= ~torrent_flags::auto_managed;
	p.flags &= ~torrent_flags::paused;
	torrent_handle const h = ses.add_torrent(p, ec);
	TEST_CHECK(!ec);
	if (ec) return;

	bool const saw_hang = server.wait_for_hang_request(std::chrono::milliseconds(20000));
	TEST_CHECK(saw_hang);

	bool const hang_closed = server.wait_for_hang_closed(std::chrono::milliseconds(15000));
	TEST_CHECK(hang_closed);
	if (hang_closed)
	{
		// With a fast sibling lane in the same group, the slow-group detector
		// does not fire; the hanging lane must be closed by the 8 s
		// response-header timeout, which also cools the shared endpoint.
		TEST_CHECK(server.hang_close_ms() >= 6500);
		TEST_CHECK(server.hang_close_ms() <= 11000);
	}
	// After the endpoint failure, the single probe lane is served at full
	// speed and completes the remaining pieces.
	server.set_fast(true);

	auto const deadline = started + std::chrono::seconds(45);
	bool done = false;
	while (std::chrono::steady_clock::now() < deadline)
	{
		torrent_status const st = h.status();
		if (st.is_seeding || st.is_finished)
		{
			done = true;
			break;
		}
		std::vector<alert*> alerts;
		ses.pop_alerts(&alerts);
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	TEST_CHECK(done);

	if (done)
	{
		std::ifstream in(base / "download" / "nsint" / "127.0.0.1" / "payload.bin"
			, std::ios::binary);
		std::string got((std::istreambuf_iterator<char>(in))
			, std::istreambuf_iterator<char>());
		TEST_CHECK(got == content);
	}

	// One hung request followed by a bounded number of healthy retries.
	TEST_CHECK(server.total_requests() >= 2);
	TEST_CHECK(server.total_requests() <= 64);
	TEST_CHECK(server.hang_requests() >= 1);
}
