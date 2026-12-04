#ifndef FAIR_PICOSCOPE_TEST_PICOSCOPE_TEST_HELPER_HPP
#define FAIR_PICOSCOPE_TEST_PICOSCOPE_TEST_HELPER_HPP

#include <boost/ut.hpp>

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/Tensor.hpp>
#include <gnuradio-4.0/testing/TagMonitors.hpp>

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

/// the sink the tests read samples and tags from
template<typename T>
using BulkTagSink = gr::testing::TagSink<T, gr::testing::ProcessFunction::USE_PROCESS_BULK>;

/// a test's scheduler: `run()` takes its graph to RUNNING; `stop()` stops it, unless it stopped itself, and waits until it has.
/// The sinks belong to the scheduler: they are read while it exists
template<gr::scheduler::ExecutionPolicy policy = gr::scheduler::ExecutionPolicy::multiThreaded>
struct RunningGraph {
    gr::scheduler::Simple<policy> scheduler;

    void exchange(gr::Graph graph) {
        std::ignore                    = scheduler.exchange(std::move(graph));
        scheduler.house_keeping_policy = gr::HouseKeepPolicy::Light; // scheduler-driven housekeeping clears DataSet slots a downstream sink is still copying (GR4 race, intermittent SIGSEGV)
    }

    void run() {
        using namespace boost::ut;
        expect(scheduler.changeStateTo(gr::lifecycle::State::INITIALISED).has_value()) << fatal;
        expect(scheduler.changeStateTo(gr::lifecycle::State::RUNNING).has_value()) << fatal;
    }

    void run(gr::Graph graph) {
        exchange(std::move(graph));
        run();
    }

    void stop() {
        using namespace boost::ut;
        if (scheduler.state() != gr::lifecycle::State::STOPPED) {
            expect(scheduler.changeStateTo(gr::lifecycle::State::REQUESTED_STOP).has_value()) << fatal;
        }
        expect(awaitCondition(std::chrono::seconds(5), [this] { return scheduler.state() == gr::lifecycle::State::STOPPED; })) << "the scheduler did not stop" << fatal;
    }
};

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
    std::string serials{};            // as reported by the family's `enumerateUnits`
    std::string reason{};             // why the hardware counts as absent; empty when present
    std::string model{};              // the variant of the unit opened first
    bool        digitalPorts = false; // the family's digital inputs: only its mixed-signal (MSO) models have them, as `PicoscopeUnit` reads it
    bool        usbPowered   = false; // a 4-channel unit without its DC supply: channels C and D are off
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

/// `openUnit` as `PicoscopeUnit` takes it: a 4-channel unit without its DC supply, or a USB 3.0 unit on a USB 2.0 port,
/// opens with that status and runs once the power source is confirmed. A 5444B on USB power answers that confirmation
/// `PICO_NOT_RESPONDING`, yet takes it: a second one is refused as already in effect (measured; `PicoscopeUnit` retries)
template<PicoscopeImplementationLike TPSImpl>
[[nodiscard]] PICO_STATUS openUnitConfirmed(TPSImpl& picoscope, bool* onUsbPower = nullptr) {
    const PICO_STATUS status = picoscope.openUnit("");
    if (onUsbPower != nullptr) {
        *onUsbPower = status == PICO_POWER_SUPPLY_NOT_CONNECTED;
    }
    if (status != PICO_POWER_SUPPLY_NOT_CONNECTED && status != PICO_USB3_0_DEVICE_NON_USB3_0_PORT) {
        return status;
    }
    if (const PICO_STATUS confirmed = picoscope.changePowerSource(status); confirmed != PICO_NOT_RESPONDING) {
        return confirmed;
    }
    const PICO_STATUS again = picoscope.changePowerSource(status);
    return again == PICO_POWER_SUPPLY_REQUEST_INVALID ? PICO_OK : again;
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

    TPSImpl scope{};
    bool    usbPowered = false;
    if (const PICO_STATUS openStatus = openUnitConfirmed(scope, &usbPowered); openStatus != PICO_OK) {
        return {.serials = std::move(serials), .reason = std::format("openUnit failed: {}", detail::getErrorMessage(openStatus))};
    }
    std::array<std::int8_t, 50> variant{};
    std::int16_t                length = 0;
    std::string                 model;
    if (scope.getUnitInfo(variant.data(), static_cast<std::int16_t>(variant.size()), &length, PICO_VARIANT_INFO) == PICO_OK && length > 1) {
        model.assign(reinterpret_cast<const char*>(variant.data()), static_cast<std::size_t>(std::min<std::int16_t>(length, static_cast<std::int16_t>(variant.size()))) - 1UZ);
    }
    if (const PICO_STATUS closeStatus = scope.closeUnit(); closeStatus != PICO_OK) {
        return {.serials = std::move(serials), .reason = std::format("closeUnit failed: {}", detail::getErrorMessage(closeStatus))};
    }
    const bool digitalPorts = TPSImpl::kNDigitalChannels > 0UZ && model.contains("MSO");
    return {.present = true, .serials = std::move(serials), .model = std::move(model), .digitalPorts = digitalPorts, .usbPowered = usbPowered};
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
