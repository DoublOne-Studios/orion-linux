#include <src/ip_address.h>

#include <cstring>

namespace orion::ip {

namespace {

bool
is_non_public_ipv4(const uint8_t* b)
{
    const uint8_t a = b[0];
    const uint8_t c = b[1];
    if (a == 0) return true;                              // 0.0.0.0/8 "this network"
    if (a == 10) return true;                             // 10.0.0.0/8 private
    if (a == 100 && (c & 0xC0) == 64) return true;        // 100.64.0.0/10 carrier-grade NAT
    if (a == 127) return true;                            // 127.0.0.0/8 loopback
    if (a == 169 && c == 254) return true;                // 169.254.0.0/16 link-local
    if (a == 172 && (c & 0xF0) == 16) return true;        // 172.16.0.0/12 private
    if (a == 192 && c == 168) return true;                // 192.168.0.0/16 private
    if (a == 192 && c == 0 && b[2] == 0) {                // 192.0.0.0/24 protocol assignments
        // except 192.0.0.9 (PCP anycast) and 192.0.0.10 (TURN anycast), which IANA marks globally reachable
        return !(b[3] == 9 || b[3] == 10);
    }
    if (a == 198 && (c & 0xFE) == 18) return true;        // 198.18.0.0/15 benchmarking
    if (a >= 224) return true;                            // 224.0.0.0/4 multicast, 240.0.0.0/4 reserved, broadcast
    return false;
}

bool
is_non_public_ipv6(const uint8_t* b)
{
    static const uint8_t zeros10[10] = {};
    const bool first10_zero = std::memcmp(b, zeros10, 10) == 0;

    if (first10_zero && b[10] == 0 && b[11] == 0 && b[12] == 0 && b[13] == 0 && b[14] == 0 && b[15] <= 1) {
        return true; // :: and ::1
    }
    if (first10_zero && b[10] == 0xFF && b[11] == 0xFF) {
        return is_non_public_ipv4(b + 12); // ::ffff:a.b.c.d
    }
    if (first10_zero && b[10] == 0 && b[11] == 0) {
        return true; // ::a.b.c.d, deprecated IPv4-compatible form
    }
    if ((b[0] & 0xFE) == 0xFC) return true;               // fc00::/7 unique local
    if (b[0] == 0xFE && (b[1] & 0xC0) == 0x80) return true; // fe80::/10 link-local
    if (b[0] == 0xFE && (b[1] & 0xC0) == 0xC0) return true; // fec0::/10 site-local, deprecated
    if (b[0] == 0xFF) return true;                        // ff00::/8 multicast
    // 64:ff9b::/96 NAT64 carries an IPv4 address in the last 32 bits
    static const uint8_t nat64[12] = {0x00, 0x64, 0xFF, 0x9B};
    if (std::memcmp(b, nat64, 12) == 0) return is_non_public_ipv4(b + 12);
    return false;
}

} // namespace

bool
is_non_public_address(const uint8_t* bytes, size_t length)
{
    if (!bytes) return true;
    if (length == 4) return is_non_public_ipv4(bytes);
    if (length == 16) return is_non_public_ipv6(bytes);
    return true;
}

//------------------------------------------------------------------------------
// Tests
//------------------------------------------------------------------------------

namespace {

struct V4Case { uint8_t b[4]; bool expected; };
struct V6Case { uint8_t b[16]; bool expected; };

} // namespace

Error
run_ip_address_tests()
{
    const V4Case v4[] = {
        {{0, 0, 0, 0}, true},     {{0, 1, 2, 3}, true},
        {{10, 0, 0, 1}, true},    {{10, 255, 255, 255}, true},
        {{100, 64, 0, 1}, true},  {{100, 127, 255, 255}, true},
        {{100, 63, 255, 255}, false}, {{100, 128, 0, 0}, false},
        {{127, 0, 0, 1}, true},   {{127, 255, 0, 1}, true},
        {{169, 254, 169, 254}, true}, {{169, 253, 0, 1}, false},
        {{172, 16, 0, 1}, true},  {{172, 31, 255, 255}, true},
        {{172, 15, 0, 1}, false}, {{172, 32, 0, 1}, false},
        {{192, 168, 1, 1}, true}, {{192, 167, 1, 1}, false},
        {{192, 0, 0, 8}, true},   {{192, 0, 2, 1}, false},
        {{192, 0, 0, 9}, false},  {{192, 0, 0, 10}, false}, {{192, 0, 0, 11}, true},
        {{198, 18, 0, 1}, true},  {{198, 19, 255, 1}, true}, {{198, 20, 0, 1}, false},
        {{224, 0, 0, 1}, true},   {{239, 255, 255, 250}, true},
        {{240, 0, 0, 1}, true},   {{255, 255, 255, 255}, true},
        {{1, 1, 1, 1}, false},    {{8, 8, 8, 8}, false},
        {{93, 184, 216, 34}, false}, {{223, 255, 255, 255}, false},
    };
    for (const auto& c : v4) {
        if (is_non_public_address(c.b, 4) != c.expected) {
            RAISE(ErrorCode::assert, "ip_address_test: IPv4 %u.%u.%u.%u expected %s",
                c.b[0], c.b[1], c.b[2], c.b[3], c.expected ? "non-public" : "public");
        }
    }

    const V6Case v6[] = {
        {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, true},   // ::
        {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, true},   // ::1
        {{0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0x02, 0, 0, 0, 0, 0, 0, 1}, true},   // fe80::
        {{0xFE, 0xBF, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, true}, // top of fe80::/10
        {{0xFE, 0xC0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, true},      // fec0::/10
        {{0xFC, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, true},
        {{0xFD, 0x12, 0x34, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, true},
        {{0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, true},      // multicast
        {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 127, 0, 0, 1}, true},    // ::ffff:127.0.0.1
        {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 10, 1, 2, 3}, true},     // ::ffff:10.1.2.3
        {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 192, 168, 0, 1}, true},
        {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 8, 8, 8, 8}, false},     // mapped public
        {{0, 0x64, 0xFF, 0x9B, 0, 0, 0, 0, 0, 0, 0, 0, 10, 0, 0, 1}, true},  // 64:ff9b::10.0.0.1
        {{0, 0x64, 0xFF, 0x9B, 0, 0, 0, 0, 0, 0, 0, 0, 8, 8, 8, 8}, false},
        {{0x20, 0x01, 0x0D, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, false}, // 2001:db8::1
        {{0x26, 0x06, 0x47, 0, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0x11, 0x11, 0x11}, false},
        {{0xFB, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, false},     // just below fc00::/7
    };
    for (const auto& c : v6) {
        if (is_non_public_address(c.b, 16) != c.expected) {
            RAISE(ErrorCode::assert, "ip_address_test: IPv6 starting %02x%02x:%02x%02x ... %02x%02x expected %s",
                c.b[0], c.b[1], c.b[2], c.b[3], c.b[14], c.b[15], c.expected ? "non-public" : "public");
        }
    }

    const uint8_t any[3] = {1, 2, 3};
    if (!is_non_public_address(any, 3) || !is_non_public_address(nullptr, 4)) {
        RAISE(ErrorCode::assert, "ip_address_test: bad length or null must count as non-public");
    }
    SUCCEED();
}

} // namespace orion::ip
