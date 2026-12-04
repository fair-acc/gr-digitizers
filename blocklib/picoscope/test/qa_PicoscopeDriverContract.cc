#include <boost/ut.hpp>

#include <fair/picoscope/SimulatedPicoscope.hpp>

#include "PicoscopeTestHelper.hpp"

#include <format>
#include <print>
#include <ranges>
#include <tuple>

/**
 * The driver behaviour the block and the simulator rely on, as contracts: each runs on the simulated family and on the family's
 * PicoScope when one is present, where it confirms what the simulator assumes.
 */
namespace fair::picoscope::test {

/// `test` on each simulated family, then on each family whose device is present
template<typename TTest>
void forEachDriver(std::string_view name, const TTest& test) {
    [&]<typename... TReal>(std::type_identity<std::tuple<TReal...>>) {
        ((boost::ut::test(std::format("{} ({})", name, boost::ut::reflection::type_name<SimulatedPicoscope<TReal>>())) =
                 [&test] {
                     simulatedDevice().reset();
                     test.template operator()<SimulatedPicoscope<TReal>>();
                 }),
            ...);
    }(std::type_identity<PicoscopeTypes>{});
    forEachPicoscope(name, test);
}

/// A and B enabled at ±5 V DC, the model's other channels disabled (a channel a smaller model lacks refuses either)
template<PicoscopeImplementationLike TPSImpl>
[[nodiscard]] bool enableFirstTwo(TPSImpl& picoscope) {
    const auto range    = PicoscopeWrapper<TPSImpl>::toRangeEnum(toAnalogChannelRange(kDefaultRangeVolts).value()).value();
    const auto coupling = TPSImpl::convertToCoupling(Coupling::DC).value();
    bool       enabled  = true;
    for (const auto& [i, output] : std::views::zip(std::views::iota(0UZ), TPSImpl::kOutputs | std::views::take(TPSImpl::kNAnalogChannels))) {
        const PICO_STATUS status = picoscope.setChannel(output.second, i < 2 ? 1 : 0, coupling, range, 0.f);
        enabled                  = enabled && (i >= 2 || status == PICO_OK);
    }
    return enabled;
}

const boost::ut::suite<"PicoScope driver contracts"> contractTests = [] {
    using namespace boost::ut;

    forEachDriver("a second open of a unit in use is refused", []<PicoscopeImplementationLike TPSImpl>() {
        TPSImpl first{};
        expect(eq(openUnitConfirmed(first), PICO_OK)) << fatal;
        TPSImpl           second{};
        const PICO_STATUS secondOpen = openUnitConfirmed(second);
        std::println("a second open returns {:#x}", secondOpen);
        expect(neq(secondOpen, PICO_OK));
        if (secondOpen == PICO_OK) {
            std::ignore = second.closeUnit();
        }
        std::ignore = first.closeUnit();
    });

    forEachDriver("the enabled channels share a segment's memory: a capture takes its share, not one sample more", []<PicoscopeImplementationLike TPSImpl>() {
        TPSImpl picoscope{};
        expect(eq(openUnitConfirmed(picoscope), PICO_OK)) << fatal;
        expect(enableFirstTwo(picoscope)) << fatal;
        std::int32_t maxSamples = 0;
        expect(eq(picoscope.memorySegments(1U, &maxSamples), PICO_OK)) << fatal;
        const std::int32_t share    = maxSamples / 2;
        const auto         timebase = picoscope.convertSampleRateToTimebase(1e6f);
        expect(timebase.has_value()) << fatal;
        const auto   ready      = static_cast<typename TPSImpl::BlockReadyType>([](std::int16_t, PICO_STATUS, void*) {});
        std::int32_t indisposed = 0;
        expect(neq(picoscope.runBlock(0, share + 1, timebase->timebase, &indisposed, 0U, ready, nullptr), PICO_OK)) << std::format("{} samples per channel, one over the share of {}", share + 1, maxSamples);
        expect(eq(picoscope.runBlock(0, share, timebase->timebase, &indisposed, 0U, ready, nullptr), PICO_OK)) << std::format("the share, {} samples per channel", share);
        std::ignore = picoscope.driverStop();
        std::ignore = picoscope.closeUnit();
    });

    forEachDriver("while streaming only the generator's setting in effect is taken: a waveform change and a DC level are refused busy", []<PicoscopeImplementationLike TPSImpl>() {
        TPSImpl picoscope{};
        expect(eq(openUnitConfirmed(picoscope), PICO_OK)) << fatal;
        expect(enableFirstTwo(picoscope)) << fatal;
        std::array<std::int16_t, 4096> bufferA{};
        std::array<std::int16_t, 4096> bufferB{};
        expect(eq(picoscope.setDataBuffer(TPSImpl::kOutputs[0].second, bufferA.data(), static_cast<std::int32_t>(bufferA.size()), TPSImpl::kRatioNone), PICO_OK)) << fatal;
        expect(eq(picoscope.setDataBuffer(TPSImpl::kOutputs[1].second, bufferB.data(), static_cast<std::int32_t>(bufferB.size()), TPSImpl::kRatioNone), PICO_OK)) << fatal;
        constexpr std::uint32_t kPkToPkMicroVolts = 1'000'000U;
        expect(eq(picoscope.setSigGenBuiltIn(0, kPkToPkMicroVolts, SignalType::Sine, 1000.0, 0U, SigGenTrigger::None), PICO_OK)) << fatal;
        const auto direction = TPSImpl::convertToThresholdDirection(TriggerDirection::Rising).value();
        expect(eq(picoscope.setSimpleTrigger(0, TPSImpl::kOutputs[0].second, 0, direction, 0U, 0), PICO_OK)) << fatal; // as the block streams: the trigger disabled (else the 4824A's driver thread spins)
        std::uint32_t interval = 1U;                                                                                   // ms
        expect(eq(picoscope.runStreaming(&interval, picoscope.convertTimeUnits(TimeUnits::ms), 0U, static_cast<std::uint32_t>(bufferA.size()), 0, 1U, picoscope.kRatioNone, static_cast<std::uint32_t>(bufferA.size())), PICO_OK)) << fatal;
        expect(eq(picoscope.setSigGenBuiltIn(0, kPkToPkMicroVolts, SignalType::Square, 1000.0, 0U, SigGenTrigger::None), PICO_BUSY)) << "a waveform change";
        expect(eq(picoscope.setSigGenBuiltIn(0, kPkToPkMicroVolts, SignalType::Sine, 1000.0, 0U, SigGenTrigger::None), PICO_OK)) << "the waveform already set";
        expect(eq(picoscope.setSigGenBuiltIn(0, 0U, SignalType::DcVoltage, 0.0, 0U, SigGenTrigger::None), PICO_BUSY)) << "a DC level";
        std::ignore = picoscope.driverStop();
        std::ignore = picoscope.setSigGenBuiltIn(0, 0U, SignalType::DcVoltage, 0.0, 0U, SigGenTrigger::None);
        std::ignore = picoscope.closeUnit();
    });

    // on hardware only: the simulator takes its intervals from the same table
    forEachPicoscope("the driver's sampling interval for a timebase is the family's table's", []<PicoscopeImplementationLike TPSImpl>() {
        TPSImpl picoscope{};
        expect(eq(openUnitConfirmed(picoscope), PICO_OK)) << fatal;
        expect(enableFirstTwo(picoscope)) << fatal;
        for (const float rate : {83e3f, 1e6f, 20e6f}) {
            const auto timebase = picoscope.convertSampleRateToTimebase(rate);
            expect(timebase.has_value()) << fatal;
            float        intervalNs = 0.f;
            std::int32_t maxSamples = 0;
            expect(eq(picoscope.getTimebase2(timebase->timebase, 1000, &intervalNs, &maxSamples, 0U), PICO_OK)) << fatal;
            const double expected = 1.0 / static_cast<double>(timebase->actualFreq);
            expect(approx(static_cast<double>(intervalNs) * 1e-9, expected, expected * 1e-6)) << std::format("{} Hz: timebase {}, the driver's {} ns, the table's {} ns", rate, timebase->timebase, intervalNs, expected * 1e9);
        }
        std::ignore = picoscope.closeUnit();
    });
};

} // namespace fair::picoscope::test

int main() { return boost::ut::cfg<>.run({.report_errors = true}) ? 1 : 0; }
