#include <boost/ut.hpp>

#include <fair/picoscope/Picoscope.hpp>

#include <array>
#include <format>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace fair::picoscope::test {

const boost::ut::suite<"Picoscope: trigger edges"> edgeTests = [] {
    using namespace boost::ut;

    struct Row {
        std::string              what;
        std::vector<float>       values;
        float                    threshold;
        float                    band;
        bool                     rising;
        std::optional<bool>      levelBefore;
        std::vector<std::size_t> edges;
        std::optional<bool>      levelAfter;
    };
    const std::vector<Row> rows{
        {"rising: on at the threshold, re-armed at threshold − band", {0.f, 0.f, 1.f, 1.f, 0.f, 0.f, 1.f}, 0.5f, 0.5f, true, std::nullopt, {2UZ, 6UZ}, true},
        {"rising: a dip within the band does not re-arm", {0.f, 1.f, 0.7f, 1.f, 0.4f, 1.2f}, 1.f, 0.5f, true, std::nullopt, {1UZ, 5UZ}, true},
        {"falling: on at the threshold, re-armed at threshold + band", {2.f, 1.f, 1.3f, 0.9f, 1.6f, 0.f}, 1.f, 0.5f, false, std::nullopt, {1UZ, 5UZ}, false},
        {"the first value on the active side is no edge", {1.f, 1.f, 0.f, 1.f}, 0.5f, 0.5f, true, std::nullopt, {3UZ}, true},
        {"the level carried over from the previous chunk makes the first value an edge", {1.f, 1.f}, 0.5f, 0.5f, true, false, {0UZ}, true},
        {"a digital input (0/1) falling", {1.f, 0.f, 1.f, 0.f}, 0.5f, 0.5f, false, std::nullopt, {1UZ, 3UZ}, false},
        {"no values: no edges, the level is kept", {}, 0.5f, 0.5f, true, true, {}, true},
    };
    for (const Row& row : rows) {
        boost::ut::test(row.what) = [&row] {
            std::optional<bool> level = row.levelBefore;
            const auto          edges = detail::findEdges(row.values, row.threshold, row.band, row.rising, level);
            expect(edges == row.edges) << std::format("edges {} expected {}", edges, row.edges);
            expect(level == row.levelAfter);
        };
    }
};

const boost::ut::suite<"Picoscope: streaming backlog"> backlogTests = [] {
    using namespace boost::ut;
    using enum detail::BacklogAction;

    struct Row {
        double                backlogFifos;
        std::optional<double> droppingForFifos;
        detail::BacklogAction expected;
    };
    const std::vector<Row> rows{
        {0.10, std::nullopt, Read}, {0.50, std::nullopt, Read},                   // not past half
        {0.51, std::nullopt, Drop}, {0.30, 0.2, Drop},                            // dropping until under a quarter
        {0.25, 0.2, Drop}, {0.24, 0.2, Read}, {0.75, std::nullopt, Drop},         // not past three quarters
        {0.76, std::nullopt, Restart}, {0.40, 1.00, Drop}, {0.40, 1.01, Restart}, // dropping longer than one FIFO duration
    };
    "each threshold, on and off its boundary"_test = [&rows] {
        for (const Row& row : rows) {
            const detail::BacklogAction action = detail::backlogAction(row.backlogFifos, row.droppingForFifos);
            expect(action == row.expected) << std::format("backlog {} FIFO, dropping for {}: {} expected {}", row.backlogFifos, row.droppingForFifos.value_or(-1.0), action, row.expected);
        }
    };
};

const boost::ut::suite<"Picoscope: capture axes"> axisTests = [] {
    using namespace boost::ut;

    "floating-point samples: seconds from the trigger"_test = [] {
        std::vector<float> axis(5UZ);
        detail::fillCaptureAxis(std::span(axis), 2UZ, 1e3f);
        expect(approx(axis.front(), -0.002f, 1e-9f) && approx(axis[2], 0.f, 1e-9f) && approx(axis.back(), 0.002f, 1e-9f)) << std::format("{}", axis);
    };

    "signed integral samples: samples from the trigger, held at the type's limit beyond 32767"_test = [] {
        std::vector<std::int16_t> axis(40'000UZ);
        detail::fillCaptureAxis(std::span(axis), 10UZ, 1e6f);
        expect(eq(axis.front(), std::int16_t{-10}) && eq(axis[10], std::int16_t{0}) && eq(axis.back(), std::int16_t{32767}));
        expect(std::ranges::is_sorted(axis)) << "no wrap to negative values";
    };

    "unsigned integral samples: samples from the capture's start, so pre-trigger samples do not wrap"_test = [] {
        std::vector<std::uint16_t> axis(70'000UZ);
        detail::fillCaptureAxis(std::span(axis), 1000UZ, 1e6f);
        expect(eq(axis.front(), std::uint16_t{0}) && eq(axis[1000], std::uint16_t{1000}) && eq(axis.back(), std::uint16_t{65535}));
        expect(std::ranges::is_sorted(axis));
    };
};

const boost::ut::suite<"Picoscope: driver units"> driverUnitTests = [] {
    using namespace boost::ut;

    "the digital word, inverted on request"_test = [] {
        expect(eq(detail::digitalWord(std::int16_t{0x00FF}, false), std::uint16_t{0x00FF}));
        expect(eq(detail::digitalWord(std::int16_t{0x00FF}, true), std::uint16_t{0xFF00}));
        expect(eq(detail::digitalWord(std::int16_t{-1}, false), std::uint16_t{0xFFFF}));
    };

    "a logic level: ±5 V is ±32767, beyond it is held at the limit"_test = [] {
        for (const auto& [volts, level] : std::array{std::pair{5.f, 32767}, std::pair{-5.f, -32767}, std::pair{6.f, 32767}, std::pair{-6.f, -32767}, std::pair{0.f, 0}, std::pair{1.2f, 7864}}) {
            expect(eq(detail::toLogicLevel(volts), static_cast<std::int16_t>(level))) << std::format("{} V", volts);
        }
    };

    "a streaming interval: the finest unit whose count fits 32 bits, the slowest one for no rate"_test = [] {
        struct Row {
            float         sampleRate;
            TimeUnits     unit;
            std::uint32_t interval;
        };
        for (const Row& row : {Row{1e6f, TimeUnits::ps, 1'000'000U}, Row{83000.f, TimeUnits::ps, 12'048'192U}, Row{200.f, TimeUnits::ns, 5'000'000U}, Row{0.125f, TimeUnits::us, 8'000'000U}, Row{0.f, TimeUnits::ms, std::numeric_limits<std::uint32_t>::max()}, Row{-1.f, TimeUnits::ms, std::numeric_limits<std::uint32_t>::max()}}) {
            const TimeInterval interval = detail::convertSampleRateToTimeInterval(row.sampleRate);
            expect(interval.unit == row.unit && eq(interval.interval, row.interval)) << std::format("{} Hz: {} {} expected {} {}", row.sampleRate, interval.interval, interval.unit, row.interval, row.unit);
        }
    };

    "a streaming chunk: 16384 samples per started MS/s, at least 16384"_test = [] {
        for (const auto& [rate, samples] : std::array{std::pair{1.f, 16'384UZ}, std::pair{1e6f, 16'384UZ}, std::pair{1'000'001.f, 32'768UZ}, std::pair{20e6f, 327'680UZ}}) {
            expect(eq(detail::streamingChunkSamples(rate), samples)) << std::format("{} Hz", rate);
        }
    };
};

} // namespace fair::picoscope::test

int main() { return boost::ut::cfg<>.run({.report_errors = true}) ? 1 : 0; }
