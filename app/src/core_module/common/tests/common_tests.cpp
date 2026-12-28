// Standalone runner for orion_common unit tests, registered with CTest.
// Each test returns success/failure synchronously; the process exits
// non-zero if any test fails.

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include <src/error.h>
#include <src/ip_address.h>
#include <src/crypto_test.h>
#include <src/enum_reflect_test.h>
#include <src/punycode_test.h>

namespace {

struct TestCase {
    const char* name;
    std::function<std::string()> run; // returns empty string on success, failure message otherwise
};

std::string
from_error(const orion::Error& err)
{
    return err ? err.to_string() : std::string();
}

} // namespace

int
main()
{
    const std::vector<TestCase> tests = {
        {"punycode", [] { return from_error(orion::punycode::run_punycode_tests()); }},
        {"ip_address", [] { return from_error(orion::ip::run_ip_address_tests()); }},
        {"crypto", [] { return from_error(orion::crypto::run_crypto_tests()); }},
        {"enum_reflect", [] {
            return orion::enum_reflect::enum_reflect_test() == 0 ? std::string() : std::string("returned non-zero");
        }},
    };

    int failed = 0;
    for (const auto& test : tests) {
        const std::string failure = test.run();
        if (failure.empty()) {
            std::printf("[PASS] %s\n", test.name);
        } else {
            std::printf("[FAIL] %s: %s\n", test.name, failure.c_str());
            ++failed;
        }
    }

    std::printf("%zu passed, %d failed\n", tests.size() - failed, failed);
    return failed == 0 ? 0 : 1;
}
