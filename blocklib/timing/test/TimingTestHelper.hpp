#ifndef FAIR_TIMING_TEST_TIMING_TEST_HELPER_HPP
#define FAIR_TIMING_TEST_TIMING_TEST_HELPER_HPP

#include <boost/ut.hpp>

#include <filesystem>
#include <print>
#include <string_view>
#include <system_error>
#include <type_traits>

namespace fair::timing::test {

/// `true` when a White Rabbit timing receiver is attached (`/dev/wbm*`, the device saftlib drives)
[[nodiscard]] inline bool hasTimingReceiver(const std::filesystem::path& devices = "/dev") {
    std::error_code ec;
    for (std::filesystem::directory_iterator it(devices, ec); !ec && it != std::filesystem::directory_iterator{}; it.increment(ec)) {
        if (it->path().filename().string().starts_with("wbm")) {
            return true;
        }
    }
    return false;
}

/// prefixes a test that needs a timing receiver: no tag (it runs) with one attached, `skip` (reported skipped) without
[[nodiscard]] inline auto timingHardware() {
    static const bool present = [] {
        if (!hasTimingReceiver()) {
            std::println("no White Rabbit timing receiver (/dev/wbm*): its tests are skipped");
            return false;
        }
        return true;
    }();
    return present ? std::remove_cvref_t<decltype(boost::ut::skip)>{} : boost::ut::skip;
}

} // namespace fair::timing::test

#endif // FAIR_TIMING_TEST_TIMING_TEST_HELPER_HPP
