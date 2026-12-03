#ifndef FAIR_PICOSCOPE_TEST_PICOSCOPE_TEST_HELPER_HPP
#define FAIR_PICOSCOPE_TEST_PICOSCOPE_TEST_HELPER_HPP

#include <boost/ut.hpp>

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/Tensor.hpp>

#include <fair/picoscope/Picoscope3000a.hpp>
#include <fair/picoscope/Picoscope4000a.hpp>
#include <fair/picoscope/Picoscope5000a.hpp>
#include <fair/picoscope/Picoscope6000.hpp>
#include <fair/picoscope/StatusMessages.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <print>
#include <ranges>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <vector>

/**
 * Device detection for the hardware tests: a test that needs a PicoScope family (or also a WR timing receiver) is registered
 * as skipped when that hardware is absent. A probe runs once per family: a Pico USB device in sysfs, a unit from
 * `enumerateUnits`, then `openUnit` and `closeUnit` succeed (permissions; another process holding the unit).
 */
namespace fair::picoscope::test {

/// the PicoScope driver families the hardware tests run against
using PicoscopeTypes = std::tuple<Picoscope3000a, Picoscope4000a, Picoscope5000a, Picoscope6000>;

/// polls `condition` every millisecond until it holds or `timeout` expires (state owned by the scheduler's threads)
template<typename TCondition>
[[nodiscard]] bool awaitCondition(std::chrono::milliseconds timeout, TCondition condition) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return condition();
}

/// emits `waveform` once, as one tensor item
struct WaveformSource : gr::Block<WaveformSource> {
    gr::TensorPortOut<float> out;
    std::vector<float>       waveform;
    GR_MAKE_REFLECTABLE(WaveformSource, out, waveform);

    bool              _sent = false;
    std::atomic<bool> _released{true}; // the test may hold the waveform back

    gr::work::Status processBulk(gr::OutputSpanLike auto& output) {
        if (_sent || !_released || output.size() == 0UZ) {
            output.publish(0UZ);
            return _sent ? gr::work::Status::DONE : gr::work::Status::OK;
        }
        const std::array<std::size_t, 1> extents{waveform.size()};
        auto                             view = gr::emit(output, 0UZ, extents);
        if (!view) {
            return gr::work::Status::ERROR; // on a scheduler worker: the test sees the block's error, not an assertion thrown here
        }
        std::ranges::copy(waveform, view->begin());
        output.publish(1UZ);
        _sent = true;
        return gr::work::Status::OK;
    }
};

/// one sample tagged `trigger_name` = `event_name`, published once the test sets `_released`
struct ReleasedEvent : gr::Block<ReleasedEvent> {
    gr::PortOut<std::uint8_t> out;
    std::string               event_name = "EVT";
    GR_MAKE_REFLECTABLE(ReleasedEvent, out, event_name);

    std::atomic<bool> _released{false};
    bool              _sent = false;

    gr::work::Status processBulk(gr::OutputSpanLike auto& output) {
        if (_sent || !_released || output.size() == 0UZ) {
            output.publish(0UZ);
            return gr::work::Status::OK;
        }
        output[0] = 0U;
        output.publishTag(gr::property_map{{gr::tag::kTriggerName, event_name}}, 0UZ);
        output.publish(1UZ);
        _sent = true;
        return gr::work::Status::OK;
    }
};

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

/// `DISABLE_SENSITIVE_TESTS` set, and not to "0" (CI's coverage job: instrumented, slow): the tests that pass only while the host keeps
/// real time within a few tens of ms are reported skipped
[[nodiscard]] inline bool sensitiveTestsDisabled() {
    const char* value = std::getenv("DISABLE_SENSITIVE_TESTS");
    return value != nullptr && *value != '\0' && std::string_view{value} != "0";
}

/// prefixes a test that passes only while the host keeps real time within a few tens of ms: `skip` when `sensitiveTestsDisabled()`, else no tag
[[nodiscard]] inline auto sensitive() { return sensitiveTestsDisabled() ? boost::ut::skip : std::remove_cvref_t<decltype(boost::ut::skip)>{}; }

/// a table test's cases, less those marked `sensitive` when `sensitiveTestsDisabled()`: each of those registers a skipped placeholder
template<typename TCase>
[[nodiscard]] std::vector<TCase> withoutSensitiveCases(std::string_view testName, std::vector<TCase> cases) {
    using namespace boost::ut;
    if (sensitiveTestsDisabled()) {
        for (const TCase& c : cases | std::views::filter(&TCase::sensitive)) {
            skip / boost::ut::test(std::format("{}: {}", testName, c.name)) = [] {};
        }
        std::erase_if(cases, [](const TCase& c) { return c.sensitive; });
    }
    return cases;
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
