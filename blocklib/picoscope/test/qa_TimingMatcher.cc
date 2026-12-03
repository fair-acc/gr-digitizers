#include <boost/ut.hpp>
#include <fair/picoscope/TimingMatcher.hpp>
#include <format>

using namespace std::string_literals;
using namespace std::chrono_literals;

template<>
struct std::formatter<gr::Tag> {
    template<typename ParseContext>
    constexpr auto parse(ParseContext& ctx) {
        return ctx.begin();
    }

    template<typename FormatContext>
    constexpr auto format(const gr::Tag& tag, FormatContext& ctx) const {
        return std::format_to(ctx.out(), "  {}->{{ {} }}\n", tag.index, tag.map);
    }
};

namespace fair::picoscope::test {

// Helper to create expected Tags with owned property maps that stay in scope
struct TagBuilder {
    std::vector<gr::property_map> maps;
    std::vector<gr::Tag>          tags;

    TagBuilder& add(std::size_t index, std::string_view name, std::uint64_t time, float offset, bool hwTrigger = true, std::optional<std::uint64_t> localTime = std::nullopt) {
        maps.push_back({{gr::tag::kTriggerName.shortKey(), std::string(name)}, //
            {gr::tag::kTriggerTime.shortKey(), time},                          //
            {gr::tag::kTriggerOffset.shortKey(), offset},                      //
            {gr::tag::kTriggerMetaInfo.shortKey(),                             //
                gr::property_map{{"LOCAL-TIME", localTime.value_or(time)}, {"HW-TRIGGER", hwTrigger}}}});
        tags.push_back({index, maps.back()});
        return *this;
    }

    std::vector<gr::Tag> build() { return tags; }
};

const boost::ut::suite<"TimingMatchers"> TimingMatcherTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace gr::test;
    using namespace fair::picoscope;
    using fair::picoscope::timingmatcher::TimingMatcher;

    auto generateTimingTag = [](std::string&& event, std::uint64_t time, float offset, bool hwTrigger = true, std::optional<std::uint64_t> localTime = std::nullopt) {
        return gr::property_map{
            {gr::tag::kTriggerName, std::move(event)},                                                                                 //
            {gr::tag::kTriggerTime, time},                                                                                             //
            {gr::tag::kTriggerOffset, offset},                                                                                         //
            {gr::tag::kTriggerMetaInfo, gr::property_map{{gr::tag::kLocalTime, localTime.value_or(time)}, {"HW-TRIGGER", hwTrigger}}}, //
        };
    };
    auto generateUnknownTag = [](std::string&& event, std::uint64_t time, float offset, bool hwTrigger = true, std::optional<std::uint64_t> localTime = std::nullopt) {
        return gr::property_map{
            {gr::tag::kTriggerName, std::move(event)},                                                                                 //
            {gr::tag::kTriggerOffset, offset},                                                                                         //
            {gr::tag::kTriggerMetaInfo, gr::property_map{{gr::tag::kLocalTime, localTime.value_or(time)}, {"HW-TRIGGER", hwTrigger}}}, //
        };
    };

    // small helper to print the content of the ranges if there is a mismatch
    auto expectRangesEquals = [](const auto& r1, const auto& r2, std::source_location location = std::source_location::current()) { expect(std::ranges::equal(r1, r2), location) << [&r1, &r2]() { return std::format("exp: {}\n got: {}", gr::join(r1), gr::join(r2)); }; };

    "simpleMatching"_test = [&] {
        unsigned long                 acqTimestamp = 123456789;
        std::vector<gr::property_map> tags{
            generateTimingTag("EVT_CMD1"s, acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2"s, acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD3"s, acqTimestamp + 200'000, 0.0f, true),
        };
        std::vector<std::size_t> triggerSampleIndices{100, 150, 200};

        TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
        auto          result = matcher.match(tags, triggerSampleIndices, 250UZ, std::chrono::nanoseconds(acqTimestamp));

        expect(eq(triggerSampleIndices.size(), result.processedTags));
        expect(eq(240UZ, result.processedSamples));
        expect(eq(triggerSampleIndices.size(), result.processedEdges));

        // Keep property_maps alive for the lifetime of the expected Tags
        std::vector<gr::property_map> expectedMaps{
            generateTimingTag("EVT_CMD1"s, acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2"s, acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD3"s, acqTimestamp + 200'000, 0.0f, true),
        };
        std::vector<gr::Tag> expectedTags{
            {100, expectedMaps[0]},
            {150, expectedMaps[1]},
            {200, expectedMaps[2]},
        };

        expectRangesEquals(expectedTags, result.tags);
    };

    "identical_timestamps"_test = [&] { // checks correct handling of the case of multiple events on the exact same whiterabbit timestamp
        unsigned long                 acqTimestamp = 123456789;
        std::vector<gr::property_map> tags{
            generateTimingTag("EVT_CMD1"s, acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2A"s, acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD2B"s, acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD2C"s, acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD3"s, acqTimestamp + 200'000, 0.0f, true),
        };
        std::vector<std::size_t> triggerSampleIndices{100, 150, 200};

        TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
        auto          result = matcher.match(tags, triggerSampleIndices, 250UZ, std::chrono::nanoseconds(acqTimestamp));

        expect(eq(5UZ, result.processedTags));
        expect(eq(240UZ, result.processedSamples));

        // Compare only indices, not maps (maps point to input tags which must stay alive)
        std::vector<std::size_t> expectedIndices{100, 150, 150, 150, 200};
        expect(eq(expectedIndices.size(), result.tags.size()));
        for (std::size_t i = 0; i < result.tags.size(); ++i) {
            expect(eq(result.tags[i].index, expectedIndices[i]));
        }
    };

    "identical_timestamps_no_hw"_test = [&] { // checks correct handling of the case of multiple events on the exact same whiterabbit timestamp where some of the events do not provide hardware pulses and some do
        unsigned long                 acqTimestamp = 123456789;
        std::vector<gr::property_map> tags{
            generateTimingTag("EVT_CMD1"s, acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2A"s, acqTimestamp + 150'000, 0.0f, false),
            generateTimingTag("EVT_CMD2B"s, acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD2C"s, acqTimestamp + 150'000, 0.0f, false),
            generateTimingTag("EVT_CMD3"s, acqTimestamp + 200'000, 0.0f, true),
        };
        std::vector<std::size_t> triggerSampleIndices{100, 150, 200};

        TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
        auto          result = matcher.match(tags, triggerSampleIndices, 250UZ, std::chrono::nanoseconds(acqTimestamp));

        expect(eq(5UZ, result.processedTags));
        expect(eq(240UZ, result.processedSamples));

        std::vector<gr::property_map> expectedMaps{
            generateTimingTag("EVT_CMD1"s, acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2A"s, acqTimestamp + 150'000, 0.0f, false),
            generateTimingTag("EVT_CMD2B"s, acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD2C"s, acqTimestamp + 150'000, 0.0f, false),
            generateTimingTag("EVT_CMD3"s, acqTimestamp + 200'000, 0.0f, true),
        };
        std::vector<gr::Tag> expectedTags{
            {100UZ, expectedMaps[0]},
            {150UZ, expectedMaps[1]},
            {150UZ, expectedMaps[2]},
            {150UZ, expectedMaps[3]},
            {200UZ, expectedMaps[4]},
        };
        expectRangesEquals(expectedTags, result.tags);
    };

    "differentStartTimes-TimingFirst"_test = [&] {
        unsigned long                 acqTimestamp = 123456789;
        std::vector<gr::property_map> tags{
            generateTimingTag("EVT_CMDA", acqTimestamp - 10'200'000, 0.0f, true),
            generateTimingTag("EVT_CMDB", acqTimestamp - 10'150'000, 0.0f, true),
            generateTimingTag("EVT_CMD1", acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2", acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD3", acqTimestamp + 200'000, 0.0f, true),
        };
        std::vector<std::size_t> triggerSampleIndices{100, 150, 200};

        TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
        auto          result = matcher.match(tags, triggerSampleIndices, 250UZ, std::chrono::nanoseconds(acqTimestamp));

        expect(eq(5UZ, result.processedTags));
        expect(eq(240UZ, result.processedSamples));

        std::vector<gr::property_map> expectedMaps{
            generateTimingTag("EVT_CMD1", acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2", acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD3", acqTimestamp + 200'000, 0.0f, true),
        };
        std::vector<gr::Tag> expectedTags{
            {100UZ, expectedMaps[0]},
            {150UZ, expectedMaps[1]},
            {200UZ, expectedMaps[2]},
        };
        expectRangesEquals(expectedTags, result.tags);
    };

    "differentStartTimes-PulsesFirst"_test = [&] {
        unsigned long                 acqTimestamp = 1000000;
        std::vector<gr::property_map> tags{
            generateTimingTag("EVT_CMD1", acqTimestamp + 1'100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2", acqTimestamp + 1'150'000, 0.0f, true),
            generateTimingTag("EVT_CMD3", acqTimestamp + 1'200'000, 0.0f, true),
        };
        std::vector<std::size_t> triggerSampleIndices{100, 150, 200, 1'100, 1'150, 1'200};

        TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
        const auto    result = matcher.match(tags, triggerSampleIndices, 1'250UZ, std::chrono::nanoseconds(acqTimestamp));

        expect(eq(3UZ, result.processedTags));
        expect(eq(1'240UZ, result.processedSamples));

        std::vector<gr::property_map> expectedMaps{
            generateUnknownTag("UNKNOWN_EVENT", acqTimestamp + 100'000, 0.0f, false),
            generateUnknownTag("UNKNOWN_EVENT", acqTimestamp + 150'000, 0.0f, false),
            generateUnknownTag("UNKNOWN_EVENT", acqTimestamp + 200'000, 0.0f, false),
            generateTimingTag("EVT_CMD1", acqTimestamp + 1'100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2", acqTimestamp + 1'150'000, 0.0f, true),
            generateTimingTag("EVT_CMD3", acqTimestamp + 1'200'000, 0.0f, true),
        };
        std::vector<gr::Tag> expectedTags{
            {100, expectedMaps[0]},
            {150, expectedMaps[1]},
            {200, expectedMaps[2]},
            {1'100, expectedMaps[3]},
            {1'150, expectedMaps[4]},
            {1'200, expectedMaps[5]},
        };
        expectRangesEquals(expectedTags, result.tags);
    };

    "overlappingEvents"_test = [&] {
        unsigned long                 acqTimestamp = 123456789;
        std::vector<gr::property_map> tags{
            generateTimingTag("EVT_CMD1", acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2", acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD2b", acqTimestamp + 151'000, 0.0f, true),
            generateTimingTag("EVT_CMD3", acqTimestamp + 200'000, 0.0f, true),
        };
        std::vector<std::size_t> triggerSampleIndices{100, 150, 200};

        TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
        auto          result = matcher.match(tags, triggerSampleIndices, 250UZ, std::chrono::nanoseconds(acqTimestamp));

        expect(eq(4UZ, result.processedTags));
        expect(eq(240UZ, result.processedSamples));
        expect(approx(result.tags[2].map.value_or<float>(gr::tag::kTriggerOffset, INFINITY), 0.0f, 1e-10f));
        expect(result.tags[2].map.insert_or_assign(gr::tag::kTriggerOffset, 0.0f));

        std::vector<gr::property_map> expectedMaps{
            generateTimingTag("EVT_CMD1", acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2", acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD2b", acqTimestamp + 151'000, 0.0f, true),
            generateTimingTag("EVT_CMD3", acqTimestamp + 200'000, 0.0f, true),
        };
        std::vector<gr::Tag> expectedTags{
            {100, expectedMaps[0]},
            {150, expectedMaps[1]},
            {151, expectedMaps[2]},
            {200, expectedMaps[3]},
        };
        expectRangesEquals(expectedTags, result.tags);
    };

    "multiEvents"_test = [&] {
        unsigned long                 acqTimestamp = 123456789;
        std::vector<gr::property_map> tags{
            generateTimingTag("EVT_CMD1", acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2", acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD2b", acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD3", acqTimestamp + 200'000, 0.0f, true),
        };
        std::vector<std::size_t> triggerSampleIndices{100, 150, 200};

        TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
        auto          result = matcher.match(tags, triggerSampleIndices, 250UZ, std::chrono::nanoseconds(acqTimestamp));

        expect(eq(4UZ, result.processedTags));
        expect(eq(240UZ, result.processedSamples));

        std::vector<gr::property_map> expectedMaps{
            generateTimingTag("EVT_CMD1", acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2", acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD2b", acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD3", acqTimestamp + 200'000, 0.0f, true),
        };
        std::vector<gr::Tag> expectedTags{
            {100, expectedMaps[0]},
            {150, expectedMaps[1]},
            {150, expectedMaps[2]},
            {200, expectedMaps[3]},
        };
        expectRangesEquals(expectedTags, result.tags);
    };

    "tagWithoutTrigger"_test = [&] {
        unsigned long                 acqTimestamp = 123456789;
        std::vector<gr::property_map> tags{
            generateTimingTag("EVT_CMD1", acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2", acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMDA", acqTimestamp + 180'000, 0.0f, false),
            generateTimingTag("EVT_CMD3", acqTimestamp + 200'000, 0.0f, true),
        };
        std::vector<std::size_t> triggerSampleIndices{100, 150, 200};

        TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
        auto          result = matcher.match(tags, triggerSampleIndices, 250UZ, std::chrono::nanoseconds(acqTimestamp));

        expect(eq(4UZ, result.processedTags));
        expect(eq(240UZ, result.processedSamples));

        std::vector<gr::property_map> expectedMaps{
            generateTimingTag("EVT_CMD1", acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2", acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMDA", acqTimestamp + 180'000, 0.0f, false),
            generateTimingTag("EVT_CMD3", acqTimestamp + 200'000, 0.0f, true),
        };
        std::vector<gr::Tag> expectedTags{
            {100, expectedMaps[0]},
            {150, expectedMaps[1]},
            {180, expectedMaps[2]},
            {200, expectedMaps[3]},
        };
        expectRangesEquals(expectedTags, result.tags);
    };

    "tagWithMissingTrigger"_test = [&] {
        unsigned long                 acqTimestamp = 123456789;
        std::vector<gr::property_map> tags{
            generateTimingTag("EVT_CMD1", acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2", acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMDA", acqTimestamp + 180'000, 0.0f, true),
            generateTimingTag("EVT_CMD3", acqTimestamp + 200'000, 0.0f, true),
        };
        std::vector<std::size_t> triggerSampleIndices{100, 150, 200};

        TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
        auto          result = matcher.match(tags, triggerSampleIndices, 250UZ, std::chrono::nanoseconds(acqTimestamp));

        expect(eq(4UZ, result.processedTags));
        expect(eq(240UZ, result.processedSamples));

        std::vector<gr::property_map> expectedMaps{
            generateTimingTag("EVT_CMD1", acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2", acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMDA", acqTimestamp + 180'000, 0.0f, true),
            generateTimingTag("EVT_CMD3", acqTimestamp + 200'000, 0.0f, true),
        };
        std::vector<gr::Tag> expectedTags{
            {100, expectedMaps[0]},
            {150, expectedMaps[1]},
            {180, expectedMaps[2]},
            {200, expectedMaps[3]},
        };
        expectRangesEquals(expectedTags, result.tags);
    };

    "an edge on the publish boundary is reported consumed only if matched"_test = [&] {
        const std::uint64_t           acqTimestamp = 123'456'789;
        TimingMatcher                 matched{.timeout = 10us, .sampleRate = 1e6f}; // 10 samples: the deadline is at 95 of 105
        std::vector<gr::property_map> tags{generateTimingTag("EVT_CMD1", acqTimestamp + 100'000, 0.0f, true)};
        auto                          result = matched.match(tags, std::vector<std::size_t>{100UZ}, 105UZ, std::chrono::nanoseconds(acqTimestamp));
        expect(eq(100UZ, result.processedSamples)) << "published up to the matched edge";
        expect(eq(1UZ, result.processedEdges)) << "the matched edge is consumed although it stays unpublished";

        TimingMatcher unmatched{.timeout = 10us, .sampleRate = 1e6f};
        auto          pending = unmatched.match({}, std::vector<std::size_t>{95UZ}, 105UZ, std::chrono::nanoseconds(acqTimestamp));
        expect(eq(95UZ, pending.processedSamples)) << "published up to the deadline, which the edge is on";
        expect(eq(0UZ, pending.processedEdges)) << "the edge is not consumed: presented again, at index 0";
        expect(pending.tags.empty());
    };

    "futurePulses"_test = [&] {
        unsigned long                 acqTimestamp = 123456789;
        std::vector<gr::property_map> tags{
            generateTimingTag("EVT_CMD1", acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2", acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD3", acqTimestamp + 200'000, 0.0f, true),
        };
        std::vector<std::size_t> triggerSampleIndices{100, 150, 200, 300, 2'000};

        TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
        auto          result = matcher.match(tags, triggerSampleIndices, 2'001UZ, std::chrono::nanoseconds(acqTimestamp));

        expect(eq(3UZ, result.processedTags));
        expect(eq(1991UZ, result.processedSamples));
        expect(eq(4UZ, result.processedEdges)) << "three matched, one UNKNOWN_EVENT; the edge at 2000 is too recent";

        std::vector<gr::property_map> expectedMaps{
            generateTimingTag("EVT_CMD1", acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2", acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD3", acqTimestamp + 200'000, 0.0f, true),
            generateUnknownTag("UNKNOWN_EVENT", acqTimestamp + 300'000, 0.0f, false),
        };
        std::vector<gr::Tag> expectedTags{
            {100, expectedMaps[0]},
            {150, expectedMaps[1]},
            {200, expectedMaps[2]},
            {300, expectedMaps[3]},
        };
        expectRangesEquals(expectedTags, result.tags);
    };

    "differentClocks"_test = [&] {
        unsigned long                 wrTimestamp  = 23456789;
        unsigned long                 acqTimestamp = 123456789;
        std::vector<gr::property_map> tags{
            generateTimingTag("EVT_CMD1", wrTimestamp + 100'000, 0.0f, true, acqTimestamp + 100'000),
            generateTimingTag("EVT_CMD2", wrTimestamp + 150'000, 0.0f, true, acqTimestamp + 150'000),
            generateTimingTag("EVT_CMD3", wrTimestamp + 200'000, 0.0f, true, acqTimestamp + 200'000),
        };
        std::vector<std::size_t> triggerSampleIndices{100, 150, 200};

        TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
        auto          result = matcher.match(tags, triggerSampleIndices, 250UZ, std::chrono::nanoseconds(acqTimestamp));

        expect(eq(3UZ, result.processedTags));
        expect(eq(240UZ, result.processedSamples));

        std::vector<gr::property_map> expectedMaps{
            generateTimingTag("EVT_CMD1", wrTimestamp + 100'000, 0.0f, true, acqTimestamp + 100'000),
            generateTimingTag("EVT_CMD2", wrTimestamp + 150'000, 0.0f, true, acqTimestamp + 150'000),
            generateTimingTag("EVT_CMD3", wrTimestamp + 200'000, 0.0f, true, acqTimestamp + 200'000),
        };
        std::vector<gr::Tag> expectedTags{
            {100, expectedMaps[0]},
            {150, expectedMaps[1]},
            {200, expectedMaps[2]},
        };
        expectRangesEquals(expectedTags, result.tags);
    };

    "futureEvents"_test = [&] {
        unsigned long                 acqTimestamp = 123456789;
        std::vector<gr::property_map> tags{
            generateTimingTag("EVT_CMD1", acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2", acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD3", acqTimestamp + 200'000, 0.0f, true),
            generateTimingTag("EVT_CMD4", acqTimestamp + 234'000, 0.0f, true),
            generateTimingTag("EVT_CMD5", acqTimestamp + 253'000, 0.0f, true),
        };
        std::vector<std::size_t> triggerSampleIndices{100, 150, 200};

        TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
        auto          result = matcher.match(tags, triggerSampleIndices, 250UZ, std::chrono::nanoseconds(acqTimestamp));

        expect(eq(4UZ, result.processedTags));
        expect(eq(240UZ, result.processedSamples));

        std::vector<gr::property_map> expectedMaps{
            generateTimingTag("EVT_CMD1", acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2", acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD3", acqTimestamp + 200'000, 0.0f, true),
            generateTimingTag("EVT_CMD4", acqTimestamp + 234'000, 0.0f, true),
        };
        std::vector<gr::Tag> expectedTags{
            {100, expectedMaps[0]},
            {150, expectedMaps[1]},
            {200, expectedMaps[2]},
            {234, expectedMaps[3]},
        };
        expectRangesEquals(expectedTags, result.tags);
    };

    "compensateOffset"_test = [&] {
        constexpr float               kSampleRate            = 1e6f;
        constexpr float               kSamplePeriod          = 1.0f / kSampleRate;
        constexpr float               kFractionalSampleShift = 0.3f;
        unsigned long                 acqTimestamp           = 123456789;
        std::vector<gr::property_map> tags{
            generateTimingTag("EVT_CMD1", acqTimestamp + 100'000, -1.0f * kSamplePeriod, true, acqTimestamp + 101'000),
            generateTimingTag("EVT_CMD2", acqTimestamp + 150'000, -20.0f * kSamplePeriod, true, acqTimestamp + 170'000),
            generateTimingTag("EVT_CMD3", acqTimestamp + 200'000, -kFractionalSampleShift * kSamplePeriod, true, acqTimestamp + 200'000),
        };
        std::vector<std::size_t> triggerSampleIndices{101, 170, 200};

        TimingMatcher matcher{.timeout = 10us, .sampleRate = kSampleRate};
        auto          result = matcher.match(tags, triggerSampleIndices, 250UZ, std::chrono::nanoseconds(acqTimestamp));

        expect(eq(triggerSampleIndices.size(), result.processedTags));
        expect(eq(240UZ, result.processedSamples));

        expect(approx(result.tags[0].map.value_or<float>(gr::tag::kTriggerOffset, INFINITY), 0.0f, 1e-9f) || //
               approx(result.tags[0].map.value_or<float>(gr::tag::kTriggerOffset, INFINITY), kSamplePeriod, 1e-9f));

        expect(result.tags[0].map.insert_or_assign(gr::tag::kTriggerOffset, 0.0f));
        expect(approx(result.tags[1].map.value_or<float>(gr::tag::kTriggerOffset, INFINITY), 0.0f, 1e-10f));
        expect(result.tags[1].map.insert_or_assign(gr::tag::kTriggerOffset, 0.0f));
        constexpr float kExpectedOffsetSeconds = (1.0f - kFractionalSampleShift) * kSamplePeriod;
        expect(approx(result.tags[2].map.value_or<float>(gr::tag::kTriggerOffset, INFINITY), kExpectedOffsetSeconds, 1e-10f));
        expect(result.tags[2].map.insert_or_assign(gr::tag::kTriggerOffset, 0.0f));

        std::vector<gr::property_map> expectedMaps{
            generateTimingTag("EVT_CMD1", acqTimestamp + 100'000, 0.f, true, acqTimestamp + 101'000),
            generateTimingTag("EVT_CMD2", acqTimestamp + 150'000, 0.f, true, acqTimestamp + 170'000),
            generateTimingTag("EVT_CMD3", acqTimestamp + 200'000, 0.f, true, acqTimestamp + 200'000),
        };
        std::vector<gr::Tag> expectedTags{
            {100, expectedMaps[0]},
            {150, expectedMaps[1]},
            {199, expectedMaps[2]},
        };
        expectRangesEquals(expectedTags, result.tags);
    };

    "emptyInputs"_test = [&] {
        // Empty inputs: (tags.empty(), triggerSamples.empty()) must not crash and should return {0,0,{}}. This also catches the trigger_index‑1 noted in the header review.
        unsigned long                 acqTimestamp = 123456789;
        std::vector<gr::property_map> tags{
            generateTimingTag("EVT_CMD1"s, acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2"s, acqTimestamp + 150'000, 0.0f, true),
            generateTimingTag("EVT_CMD3"s, acqTimestamp + 200'000, 0.0f, true),
        };
        std::vector<std::size_t> triggerSampleIndices{100, 150, 200};
        { // empty timing tag list
            TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
            auto          result = matcher.match(std::vector<gr::property_map>{}, triggerSampleIndices, 250UZ, std::chrono::nanoseconds(acqTimestamp));
            expect(eq(result.processedTags, 0UZ));
            expect(eq(result.processedSamples, 240UZ));
            std::vector<gr::property_map> expectedMaps{
                generateUnknownTag("UNKNOWN_EVENT", acqTimestamp + 100'000, 0.0f, false),
                generateUnknownTag("UNKNOWN_EVENT", acqTimestamp + 150'000, 0.0f, false),
                generateUnknownTag("UNKNOWN_EVENT", acqTimestamp + 200'000, 0.0f, false),
            };
            std::vector<gr::Tag> expectedTags{
                {100, expectedMaps[0]},
                {150, expectedMaps[1]},
                {200, expectedMaps[2]},
            };
            expectRangesEquals(expectedTags, result.tags);
        }
        { // empty hw edge list
            TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
            auto          result = matcher.match(tags, std::vector<std::size_t>{}, 250UZ, std::chrono::nanoseconds(acqTimestamp));
            expect(eq(result.processedTags, 3UZ));
            expect(eq(result.processedSamples, 240UZ));
            expectRangesEquals(std::vector<gr::Tag>{}, result.tags);
        }
        { // empty hw edge list
            TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
            auto          result = matcher.match(std::vector<gr::property_map>{}, std::vector<std::size_t>{}, 250UZ, std::chrono::nanoseconds(acqTimestamp));
            expect(eq(result.processedTags, 0UZ));
            expect(eq(result.processedSamples, 240UZ));
            expectRangesEquals(std::vector<gr::Tag>{}, result.tags);
        }
    };

    "maxDelayGreaterChunkLength"_test = [&] { // a chunk length of 8 is less than the timout of 10us which corresponds to 10 samples -> if there is nothing matched, nothing will be consumed/published
        unsigned long acqTimestamp = 123456789;
        {
            std::vector<gr::property_map> tags{
                generateTimingTag("EVT_CMD1"s, acqTimestamp + 1'000, 0.0f, true),
                generateTimingTag("EVT_CMD3"s, acqTimestamp + 4'000, 0.0f, true),
            };
            std::vector<std::size_t> triggerSampleIndices{1, 4};

            TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
            auto          result = matcher.match(tags, triggerSampleIndices, 8UZ, std::chrono::nanoseconds(acqTimestamp));

            expect(eq(2UZ, result.processedTags));
            expect(eq(4UZ, result.processedSamples)); // processed up to the last matching tag

            std::vector<gr::property_map> expectedMaps{
                generateTimingTag("EVT_CMD1"s, acqTimestamp + 1'000, 0.0f, true),
                generateTimingTag("EVT_CMD3"s, acqTimestamp + 4'000, 0.0f, true),
            };
            std::vector<gr::Tag> expectedTags{
                {1, expectedMaps[0]},
                {4, expectedMaps[1]},
            };
            expectRangesEquals(expectedTags, result.tags);
        }
        {
            TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
            auto          result = matcher.match(std::vector<property_map>{}, std::vector<std::size_t>{}, 8UZ, std::chrono::nanoseconds(acqTimestamp));

            expect(eq(0UZ, result.processedTags));
            expect(eq(0UZ, result.processedSamples));
            expectRangesEquals(std::vector<gr::Tag>{}, result.tags);
        }
    };

    "neighbour_tags"_test = [&] { // triggerSampleIndices = {100,101,102} with 3 tags
        unsigned long                 acqTimestamp = 123456789;
        std::vector<gr::property_map> tags{
            generateTimingTag("EVT_CMD1"s, acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2"s, acqTimestamp + 101'000, 0.0f, true),
            generateTimingTag("EVT_CMD3"s, acqTimestamp + 102'000, 0.0f, true),
        };
        std::vector<std::size_t> triggerSampleIndices{100, 101, 102};

        TimingMatcher matcher{.timeout = 10us, .sampleRate = 1e6f};
        auto          result = matcher.match(tags, triggerSampleIndices, 150UZ, std::chrono::nanoseconds(acqTimestamp));

        expect(eq(triggerSampleIndices.size(), result.processedTags));
        expect(eq(140UZ, result.processedSamples));

        std::vector<gr::property_map> expectedMaps{
            generateTimingTag("EVT_CMD1"s, acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2"s, acqTimestamp + 101'000, 0.0f, true),
            generateTimingTag("EVT_CMD3"s, acqTimestamp + 102'000, 0.0f, true),
        };
        std::vector<gr::Tag> expectedTags{
            {100, expectedMaps[0]},
            {101, expectedMaps[1]},
            {102, expectedMaps[2]},
        };
        expectRangesEquals(expectedTags, result.tags);
    };

    "statePropagation"_test = [&] { // Multiple consecutive calls to the same instance to verify lastMatchedTag state propagates correctly between chunks.
        float                         sampleRate   = 1e6f;
        float                         Ts           = 1e9f / sampleRate;
        unsigned long                 acqTimestamp = 123456789;
        std::vector<gr::property_map> tags{
            generateTimingTag("EVT_CMD1"s, acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2"s, acqTimestamp + 150'000, 0.0f, true),
            // split (but the next hw edge is already in the data)
            generateTimingTag("EVT_CMD3"s, acqTimestamp + 200'000, 0.0f, true),
            generateTimingTag("EVT_CMD4"s, acqTimestamp + 250'000, 0.0f, true),
            generateTimingTag("EVT_CMD5"s, acqTimestamp + 300'000, 0.0f, true),
            // split (but the edge for the last event has not yet arrived)
            generateTimingTag("EVT_CMD6"s, acqTimestamp + 350'000, 0.0f, true),
        };
        std::vector<std::size_t> triggerSampleIndices{100, 150, 200, /*split*/ 250, /*split*/ 300, 350};

        TimingMatcher matcher{.timeout = 10us, .sampleRate = sampleRate};

        // chunk 1
        std::vector<gr::property_map> chunk1Maps{
            generateTimingTag("EVT_CMD1"s, acqTimestamp + 100'000, 0.0f, true),
            generateTimingTag("EVT_CMD2"s, acqTimestamp + 150'000, 0.0f, true),
        };
        std::vector<gr::Tag> chunk1Expected{
            {100, chunk1Maps[0]},
            {150, chunk1Maps[1]},
        };

        auto result = matcher.match(std::span(tags).subspan(0, 2), std::span(triggerSampleIndices).subspan(0, 3), 201UZ, std::chrono::nanoseconds(acqTimestamp));
        expect(eq(2UZ, result.processedTags));
        expect(eq(191UZ, result.processedSamples));
        expectRangesEquals(chunk1Expected, result.tags);

        // chunk 2
        std::vector<gr::property_map> chunk2Maps{
            generateTimingTag("EVT_CMD3"s, acqTimestamp + 200'000, 0.0f, true),
            generateTimingTag("EVT_CMD4"s, acqTimestamp + 250'000, 0.0f, true),
        };
        std::vector<gr::Tag> chunk2Expected{
            {9, chunk2Maps[0]},
            {59, chunk2Maps[1]},
        };

        auto triggerSampleIndices2 = std::span(triggerSampleIndices).subspan(2, 2) | std::views::transform([&](std::size_t idx) { return idx - result.processedSamples; }) | std::ranges::to<std::vector>();
        auto result2               = matcher.match(std::span(tags).subspan(2, 3), triggerSampleIndices2, 115UZ, std::chrono::nanoseconds(acqTimestamp + static_cast<std::size_t>(191.f * Ts)));
        expect(eq(2UZ, result2.processedTags));
        expect(eq(105UZ, result2.processedSamples));
        expectRangesEquals(chunk2Expected, result2.tags);

        // chunk 3
        std::vector<gr::property_map> chunk3Maps{
            generateTimingTag("EVT_CMD5"s, acqTimestamp + 300'000, 0.0f, true),
            generateTimingTag("EVT_CMD6"s, acqTimestamp + 350'000, 0.0f, true),
        };
        std::vector<gr::Tag> chunk3Expected{
            {4, chunk3Maps[0]},
            {54, chunk3Maps[1]},
        };

        matcher                    = TimingMatcher{.timeout = 10us, .sampleRate = sampleRate};
        auto triggerSampleIndices3 = std::span(triggerSampleIndices).subspan(4, 2) | std::views::transform([&](std::size_t idx) { return idx - result.processedSamples - result2.processedSamples; }) | std::ranges::to<std::vector>();
        auto result3               = matcher.match(std::span(tags).subspan(4, 2), triggerSampleIndices3, 104UZ, std::chrono::nanoseconds(acqTimestamp + static_cast<std::size_t>((191.f + 105.f) * Ts)));
        expect(eq(2UZ, result3.processedTags));
        expect(eq(94UZ, result3.processedSamples));
        expectRangesEquals(chunk3Expected, result3.tags);
    };

    "unorderedIndices1"_test = [&] {
        using namespace std::chrono_literals;

        const unsigned long acq0 = 1'000'000'000UL;
        TimingMatcher       matcher{.timeout = 10ms, .sampleRate = 1000.}; // 1 sample = 1 ms

        {
            std::vector<gr::property_map> primeTags{
                generateTimingTag("EVT_PRIME"s, acq0 + 10'000'000, 0.0f, true, acq0 + 10'000'000),
            };
            std::vector<std::size_t> primeFlanks{10};
            auto                     prime = matcher.match(primeTags, primeFlanks, 20UZ, std::chrono::nanoseconds(acq0));
            expect(eq(1UZ, prime.processedTags));
        }

        const unsigned long acq1         = acq0 + 10'000'000;
        const unsigned long localAcqTime = acq1 + 40'000'000;

        std::vector<gr::property_map> tags{
            generateTimingTag("CMD_BP_START"s, acq1 + 20'000'000, 0.0f, true, acq1 + 20'000'000), // becomes outdated vs localAcqTime (20+10 < 40)
            generateTimingTag("EVT_MB_TRIGGER"s, acq1 + 30'000'000, 0.0f, false, acq1 + 40'000'000),
            generateTimingTag("CMD_BP_START"s, acq1 + 50'000'000, 0.0f, true, acq1 + 60'000'000),
        };
        std::vector<std::size_t> triggerSampleIndices{20, 40, 50};

        auto result = matcher.match(tags, triggerSampleIndices, 100UZ, std::chrono::nanoseconds(localAcqTime));

        // out-of-order index 20 is dropped.
        expect(eq(3UZ, result.processedTags));
        expect(eq(90UZ, result.processedSamples));

        expect(eq(3UZ, result.tags.size()));
        expect(eq(30UZ, result.tags[0].index));
        expect(eq(40UZ, result.tags[1].index));
        expect(eq(50UZ, result.tags[2].index));
        expect(std::ranges::any_of(result.messages, [](const auto& m) { return m.contains("Dropping unordered tag"); }));
    };

    "unorderedIndices2"_test = [&] {
        using namespace std::chrono_literals;

        TimingMatcher       matcher{.timeout = 10ms, .sampleRate = 1e3f}; // 1 sample = 1 ms
        const unsigned long acq = 1'000'000'000UL;

        // WR times differ by 70 ms so first tag realigns to index 40 when second matches at 110.
        std::vector<gr::property_map> tags{
            generateTimingTag("EVT_MB_TRIGGER"s, acq + 130'000'000ULL, 0.0f, false, acq + 80'000'000ULL), // non-HW
            generateTimingTag("CMD_BP_START"s, acq + 200'000'000ULL, 0.0f, true, acq + 100'000'000ULL),   // HW
        };

        std::vector<std::size_t> triggerSampleIndices{40, 60, 70, 110};
        auto                     result = matcher.match(tags, triggerSampleIndices, 150UZ, std::chrono::nanoseconds(acq));

        // realigned out-of-order index 40 is dropped.
        expect(eq(2UZ, result.processedTags));
        expect(eq(140UZ, result.processedSamples));
        expect(eq(4UZ, result.tags.size()));
        expect(eq(40UZ, result.tags[0].index));
        expect(eq(60UZ, result.tags[1].index));
        expect(eq(70UZ, result.tags[2].index));
        expect(eq(110UZ, result.tags[3].index));
        expect(std::ranges::any_of(result.messages, [](const auto& m) { return m.contains("Dropping unordered tag"); }));
    };
};
gr::property_map timingTag(std::string name, std::uint64_t wrTime, bool hwTrigger, std::uint64_t localTime) {
    return gr::property_map{
        {gr::tag::kTriggerName, std::move(name)},
        {gr::tag::kTriggerTime, wrTime},
        {gr::tag::kTriggerOffset, 0.0f},
        {gr::tag::kTriggerMetaInfo, gr::property_map{{gr::tag::kLocalTime, localTime}, {"HW-TRIGGER", hwTrigger}}},
    };
}

std::string namesAndIndices(const timingmatcher::MatcherResult& result) {
    std::string out;
    for (const auto& tag : result.tags) {
        out += std::format("{}@{} ", tag.map.value_or<std::string>(gr::tag::kTriggerName, std::string{"?"}), tag.index);
    }
    return out;
}

const boost::ut::suite<"TimingMatcher defects"> TimingMatcherDefectTests = [] {
    using namespace boost::ut;
    using timingmatcher::TimingMatcher;
    constexpr std::uint64_t kAcq = 1'000'000'000; // local acquisition time of sample 0 (ns)

    "an event announced without hardware edge is placed at once after a matched edge, not after the timeout"_test = [&] {
        // SOFT arrived 1 µs before the end of the chunk, well within the 10 ms timeout, and says it has no edge
        const std::vector              tags{timingTag("EDGE", kAcq + 10'000, true, kAcq + 10'000), timingTag("SOFT", kAcq + 20'000, false, kAcq + 199'000)};
        const std::vector<std::size_t> edges{10};
        TimingMatcher                  matcher{.timeout = 10ms, .sampleRate = 1e6f};
        const auto                     result = matcher.match(tags, edges, 200UZ, std::chrono::nanoseconds(kAcq));
        expect(eq(namesAndIndices(result), "EDGE@10 SOFT@20 "s));
        expect(eq(result.processedTags, 2UZ));
    };

    "an event without edge, 2 s after a matched edge at 80 MS/s, lands within one sample"_test = [&] {
        constexpr std::uint64_t        kDelta = 2'000'000'037; // 2 s + 37 ns → 160 000 002.96 samples of 12.5 ns
        const std::vector              tags{timingTag("EDGE", kAcq, true, kAcq), timingTag("LATER", kAcq + kDelta, false, kAcq + kDelta)};
        const std::vector<std::size_t> edges{0};
        TimingMatcher                  matcher{.timeout = 10ms, .sampleRate = 80e6f};
        const auto                     result = matcher.match(tags, edges, 200'000'000UZ, std::chrono::nanoseconds(kAcq));
        expect(eq(result.tags.size(), 2UZ) >> fatal) << namesAndIndices(result);
        expect(eq(result.tags[1].index, 160'000'002UZ)) << "floor(2.000000037 s · 80 MHz)";
    };

    "a pending event without edge survives an outdated tag dropped before the next edge"_test = [&] {
        // A: no edge, nothing matched yet → pending; B: outdated → dropped; C: matched to edge 100 → A is placed relative to C
        const std::vector              tags{timingTag("A", kAcq + 50'000, false, kAcq + 50'000), timingTag("B", kAcq - 1'000'000, true, kAcq - 1'000'000), timingTag("C", kAcq + 100'000, true, kAcq + 100'000)};
        const std::vector<std::size_t> edges{100};
        TimingMatcher                  matcher{.timeout = 10us, .sampleRate = 1e6f};
        const auto                     result = matcher.match(tags, edges, 200UZ, std::chrono::nanoseconds(kAcq));
        expect(eq(namesAndIndices(result), "A@50 C@100 "s)) << std::format("{}", result.messages);
        expect(eq(result.processedTags, 3UZ));
    };
};
} // namespace fair::picoscope::test

int main() { return boost::ut::cfg<>.run({.report_errors = true}) ? 1 : 0; }
