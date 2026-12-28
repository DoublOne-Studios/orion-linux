#pragma once

#include <cstddef>
#include <cstdint>

#include <src/error.h>

namespace orion::ip {

// True when the address is not a public unicast address: loopback, unspecified, private, link-local,
// carrier-grade NAT, multicast, reserved, or an IPv4-mapped IPv6 address of one of those.
// `bytes` is the address in network byte order, 4 bytes for IPv4 or 16 for IPv6. Any other length
// counts as non-public.
bool is_non_public_address(const uint8_t* bytes, size_t length);

// Runs the classifier checks synchronously; returns an error on first failure.
Error run_ip_address_tests();

} // namespace orion::ip
