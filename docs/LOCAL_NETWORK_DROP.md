# Local Network Drop

Local Network Drop pairs two Nudglet desktops directly over a private local network. The receiver hosts a short-lived QR invitation; the sender scans or enters it, both people compare the six-digit safety code, and the receiver accepts the exact encrypted file offer before receipt begins.

## Choose the receiving interface

The Host / Receive page enumerates this device's up, non-loopback network interfaces and suggests numeric addresses that the local transport supports. It ranks private IPv4 addresses first, IPv6 unique-local addresses second, and scoped IPv6 link-local addresses third. The suggestion includes the address family and local interface name. Selecting a suggestion fills the editable address field; typing a different address or selecting a different interface address keeps that choice during later refreshes.

Use **Refresh IPs** after connecting to a network or changing adapters. Discovery reads local interface configuration only: it does not query DNS, contact a remote host, probe the network, or send the address anywhere. It excludes loopback interfaces and addresses, unspecified addresses, multicast addresses, public IPv4/IPv6 routes, carrier-grade NAT, IPv4 link-local, IPv4-mapped IPv6, and IPv6 link-local values without a numeric interface scope.

If interface enumeration is unavailable or no supported address is assigned, the suggestion menu explains why no candidate is available and the address field remains editable. Manually entered values still have to pass the transport's numeric-address and private-network checks when the listener is opened. A firewall or peer isolation setting may still prevent another device from connecting.

## Address scope and privacy

- Supported receiving endpoints are RFC 1918 private IPv4, IPv6 ULA (`fc00::/7`), and scoped IPv6 link-local (`fe80::/10`).
- Numeric interface scopes are used for IPv6 link-local endpoints because the same link-local address can exist on more than one interface. Prefer IPv4 or ULA when both devices support them.
- The list is based on adapter state and address assignment; it does not verify that another device can route to a candidate.
- The address field accepts a deliberate manual override. Refreshing candidates does not replace a non-discovery value typed or selected by the user.
- On Windows the desktop enumerates adapters with the IP Helper API. POSIX builds enumerate local interfaces with `getifaddrs`. Enumeration failure is handled without disabling manual entry.

The invitation remains a short-lived bearer secret and should be shared only with the intended peer. Received files are integrity checked, staged privately, published without overwriting existing names, and never opened or executed automatically.
