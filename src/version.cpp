/*

Copyright (c) 2015, 2020, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#include "libtorrent/version.hpp"
#include "libtorrent/ns_version.hpp"

namespace libtorrent {

char const* version()
{
	return version_str;
}

char const* ns_version()
{
	return ns_version_str;
}

int ns_abi_version() noexcept
{
	return ns_abi;
}

}
