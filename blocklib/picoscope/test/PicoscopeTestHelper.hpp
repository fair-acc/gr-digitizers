#ifndef FAIR_PICOSCOPE_TEST_PICOSCOPE_TEST_HELPER_HPP
#define FAIR_PICOSCOPE_TEST_PICOSCOPE_TEST_HELPER_HPP

#include <boost/ut.hpp>

#include <fair/picoscope/Picoscope3000a.hpp>
#include <fair/picoscope/Picoscope4000a.hpp>
#include <fair/picoscope/Picoscope5000a.hpp>
#include <fair/picoscope/Picoscope6000.hpp>
#include <fair/picoscope/StatusMessages.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <print>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>

/**
 * Device detection for the hardware tests: a test that needs a PicoScope family (or also a WR timing receiver) is registered
 * as skipped when that hardware is absent. A probe runs once per family: a Pico USB device in sysfs, a unit from
 * `enumerateUnits`, then `openUnit` and `closeUnit` succeed (permissions; another process holding the unit).
 */
namespace fair::picoscope::test {

/// the PicoScope driver families the hardware tests run against
using PicoscopeTypes = std::tuple<Picoscope3000a, Picoscope4000a, Picoscope5000a, Picoscope6000>;

inline constexpr std::string_view kPicoUsbVendorId = "0ce9"; // Pico Technology Ltd.

struct DevicePresence {
    bool        present = false;
    std::string serials{}; // as reported by the family's `enumerateUnits`
    std::string reason{};  // why the hardware counts as absent; empty when present
};

/// stage 1: `true` when sysfs lists a Pico Technology USB device, or when sysfs cannot be read (the driver decides then)
[[nodiscard]] inline bool hasPicoUsbDevice(const std::filesystem::path& usbDevices = "/sys/bus/usb/devices") {
    std::error_code                     ec;
    std::filesystem::directory_iterator it(usbDevices, ec);
    if (ec) {
        return true;
    }
    for (; !ec && it != std::filesystem::directory_iterator{}; it.increment(ec)) {
        std::ifstream vendorFile(it->path() / "idVendor");
        if (std::string vendor; vendorFile >> vendor && vendor == kPicoUsbVendorId) {
            return true;
        }
    }
    return false;
}

template<PicoscopeImplementationLike TPSImpl>
[[nodiscard]] DevicePresence probePicoscope() {
    if (!hasPicoUsbDevice()) {
        return {.reason = std::format("no USB device of vendor {} in /sys/bus/usb/devices", kPicoUsbVendorId)};
    }

    std::int16_t                 count = 0;
    std::array<std::int8_t, 256> serialBuffer{};
    auto                         serialLength = static_cast<std::int16_t>(serialBuffer.size());
    if (const PICO_STATUS status = TPSImpl::enumerateUnits(&count, serialBuffer.data(), &serialLength); status != PICO_OK || count <= 0) {
        return {.reason = std::format("enumerateUnits found {} unit(s): {}", count, detail::getErrorMessage(status))};
    }
    const auto  serialChars = static_cast<std::size_t>(std::clamp<std::int16_t>(serialLength, 0, static_cast<std::int16_t>(serialBuffer.size())));
    std::string serials(reinterpret_cast<const char*>(serialBuffer.data()), serialChars);
    serials.erase(serials.find_last_not_of('\0') + 1UZ); // the length may include the terminating NUL

    TPSImpl           scope{};
    const PICO_STATUS openStatus = scope.openUnit("");
    // the wrapper treats these two as opened, with the power source still to be changed
    if (openStatus != PICO_OK && openStatus != PICO_POWER_SUPPLY_NOT_CONNECTED && openStatus != PICO_USB3_0_DEVICE_NON_USB3_0_PORT) {
        return {.serials = std::move(serials), .reason = std::format("openUnit failed: {}", detail::getErrorMessage(openStatus))};
    }
    if (const PICO_STATUS closeStatus = scope.closeUnit(); closeStatus != PICO_OK) {
        return {.serials = std::move(serials), .reason = std::format("closeUnit failed: {}", detail::getErrorMessage(closeStatus))};
    }
    return {.present = true, .serials = std::move(serials)};
}

/// cached result of `probePicoscope<TPSImpl>()`, reported once on first use
template<PicoscopeImplementationLike TPSImpl>
[[nodiscard]] const DevicePresence& picoscopePresence() {
    static const DevicePresence cached = [] {
        DevicePresence presence = probePicoscope<TPSImpl>();
        if (presence.present) {
            std::println("{}: unit(s) {} present", boost::ut::reflection::type_name<TPSImpl>(), presence.serials);
        } else {
            std::println("{}: absent, its tests are skipped ({})", boost::ut::reflection::type_name<TPSImpl>(), presence.reason);
        }
        return presence;
    }();
    return cached;
}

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

/// registers `name (<family>)`, run when that family's device is present and tagged `skip` otherwise
template<PicoscopeImplementationLike TPSImpl, typename TTest>
void testIfPicoscopePresent(std::string_view name, const TTest& test) {
    using namespace boost::ut;
    const std::string testName = std::format("{} ({})", name, boost::ut::reflection::type_name<TPSImpl>());
    if (picoscopePresence<TPSImpl>().present) {
        boost::ut::test(testName) = [&test] { test.template operator()<TPSImpl>(); };
    } else {
        skip / boost::ut::test(testName) = [] {};
    }
}

/// like `"name"_test = test | TTypes{}`, with each family's test skipped when that family's device is absent
template<typename TTypes = PicoscopeTypes, typename TTest>
void forEachPicoscope(std::string_view name, const TTest& test) {
    [&]<typename... TPSImpl>(std::type_identity<std::tuple<TPSImpl...>>) { (testIfPicoscopePresent<TPSImpl>(name, test), ...); }(std::type_identity<TTypes>{});
}

/// for the timing-loopback suites: `true` (and one skipped placeholder test) when the scope family or the WR receiver is absent
template<PicoscopeImplementationLike TPSImpl>
[[nodiscard]] bool skipWithoutTimingHardware(std::string_view suiteName) {
    using namespace boost::ut;
    std::string reason;
    if (const DevicePresence& presence = picoscopePresence<TPSImpl>(); !presence.present) {
        reason = presence.reason;
    } else if (!hasTimingReceiver()) {
        reason = "no White Rabbit timing receiver (/dev/wbm*)";
    } else {
        return false;
    }
    std::println("{}: skipped, {}", suiteName, reason);
    skip / boost::ut::test(suiteName) = [] {};
    return true;
}

} // namespace fair::picoscope::test

#endif // FAIR_PICOSCOPE_TEST_PICOSCOPE_TEST_HELPER_HPP
