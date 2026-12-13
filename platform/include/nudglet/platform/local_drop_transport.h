// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/local_network_drop.h"

#include <memory>

namespace nudglet::platform {

// Creates the native TCP implementation selected by the current platform. The returned
// factory only accepts numeric RFC 1918, IPv6 ULA, or scoped IPv6 link-local endpoints;
// listeners bind the exact selected address, and outbound sockets set SO_DONTROUTE to
// restrict delivery to directly connected networks. No name service, proxy, browser, or
// relay is consulted.
[[nodiscard]] std::unique_ptr<diagnostics::NativeLocalDropTransportFactory>
make_native_local_drop_transport_factory();

} // namespace nudglet::platform
