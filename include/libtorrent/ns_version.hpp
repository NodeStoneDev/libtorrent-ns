/*

Copyright (c) 2026, NodeStone contributors
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_NS_VERSION_HPP_INCLUDED
#define TORRENT_NS_VERSION_HPP_INCLUDED

#include "libtorrent/aux_/export.hpp"

// The upstream libtorrent version is not sufficient to identify this fork:
// NS releases can change independently while keeping the same upstream base.
#define LIBTORRENT_NS_VERSION "2.1.3-ns.2"
#define LIBTORRENT_NS_ABI 1

namespace libtorrent {

	// The exact NodeStone fork release string, for example "2.1.3-ns.2".
	constexpr char const* ns_version_str = LIBTORRENT_NS_VERSION;

	// Bump this when the NS-specific C++ surface or ABI changes.
	constexpr int ns_abi = LIBTORRENT_NS_ABI;

	// Runtime copies of the identity compiled into the shared library. Consumers
	// built against different headers can compare these with their own constants.
	TORRENT_EXPORT char const* ns_version();
	TORRENT_EXPORT int ns_abi_version() noexcept;

}

#endif
