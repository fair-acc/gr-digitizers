#include "PicoscopeTestHelper.hpp"
#include "qa_PicoscopeTimingHelpers.hpp"

#include <fair/picoscope/Picoscope3000a.hpp>
#include <fair/picoscope/Picoscope4000a.hpp>
#include <fair/picoscope/Picoscope5000a.hpp>
#include <fair/picoscope/Picoscope6000.hpp>

#include <chrono>
#include <format>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

/**
 * Hardware tests of the timing loopback. A timing receiver has its IO1..3 connected to the PicoScope's inputs A, B and D (H on a
 * 4000A); on an MSO, IO3 also goes to D4, or to the external trigger input where the model has one. The receiver plays a known
 * pattern of timing events, pulses IO3 for each and outputs a known pattern on IO1/2. The flow graph stores the output samples
 * and tags, and the test checks that the tags and the output levels match. One row per family: each skips itself without its
 * PicoScope or the receiver.
 */
namespace fair::picoscope::test {

struct TimingScenarios {
    std::string        triggerChannel;     // the analog input IO3 is wired to
    std::vector<float> streamingRates;     // [S/s]
    std::vector<float> triggeredRates;     // [S/s], rapid block
    std::string        digitalTrigger{};   // the MSO input IO3 is wired to; empty: none
    bool               auxTrigger = false; // the external trigger input is wired to IO3
    float              fastRate   = 0.f;   // [S/s] rapid block of 100 µs captures, near the family's maximum for three channels
};

template<PicoscopeImplementationLike TPSImpl>
void timingTests(std::string_view family, const TimingScenarios& scenarios) {
    using namespace boost::ut;
    using namespace std::chrono_literals;
    if (skipWithoutTimingHardware<TPSImpl>(std::format("{} timing loopback", family))) {
        return;
    }
    const auto streaming = [](const std::string& trigger) {
        return [trigger](float sampleRate) {
            testStreamingWithTiming<TPSImpl>(sampleRate, 7s, trigger);
            std::this_thread::sleep_for(100ms);
        };
    };
    const auto triggered = [](const std::string& trigger) {
        return [trigger](float sampleRate) {
            testTriggeredAcquisitionWithTiming<TPSImpl>(sampleRate, 7s, trigger);
            std::this_thread::sleep_for(100ms);
        };
    };
    boost::ut::test(std::format("{} streamingWithTimingSampleRate", family)) = streaming(scenarios.triggerChannel) | scenarios.streamingRates;
    if (!scenarios.digitalTrigger.empty() && picoscopePresence<TPSImpl>().digitalPorts) { // a mixed-signal model
        boost::ut::test(std::format("{} streamingWithTimingDigitalTriggerSampleRate", family)) = streaming(scenarios.digitalTrigger) | scenarios.streamingRates;
    }
    boost::ut::test(std::format("{} triggeredTimingAcquisition", family)) = triggered(scenarios.triggerChannel) | scenarios.triggeredRates;
    if (scenarios.auxTrigger) {
        boost::ut::test(std::format("{} triggeredTimingAcquisitionAux", family)) = triggered("AUX") | scenarios.triggeredRates;
    }
    boost::ut::test(std::format("{} triggeredTimingAcquisitionFast", family)) = [&scenarios] { testTriggeredAcquisitionWithTiming<TPSImpl>(scenarios.fastRate, 7s, scenarios.triggerChannel, 100us); };
}

const boost::ut::suite<"PicoscopeTimingTests"> picoscopeTimingTests = [] {
    timingTests<Picoscope3000a>("3000A", {.triggerChannel = "D", .streamingRates = {1e4f, 1e5f}, .triggeredRates = {1e4f, 1e5f}, .digitalTrigger = "DI4", .fastRate = 125e6f});
    timingTests<Picoscope4000a>("4000A", {.triggerChannel = "H", .streamingRates = {1e3f, 1e4f, 1e5f}, .triggeredRates = {1e4f, 1e5f}, .fastRate = 20e6f}); // 80 MS/s maximum, 20 MS/s with three channels
    timingTests<Picoscope5000a>("5000A", {.triggerChannel = "D", .streamingRates = {1e4f, 1e5f}, .triggeredRates = {1e4f, 1e5f}, .digitalTrigger = "DI4", .fastRate = 250e6f});
    timingTests<Picoscope6000>("6000", {.triggerChannel = "D", .streamingRates = {1e5f}, .triggeredRates = {1e5f}, .auxTrigger = true, .fastRate = 200e6f});
};

} // namespace fair::picoscope::test

int main() { return boost::ut::cfg<>.run({.report_errors = true}) ? 1 : 0; }
