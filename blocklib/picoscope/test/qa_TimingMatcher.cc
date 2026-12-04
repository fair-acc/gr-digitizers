#include <boost/ut.hpp>

#include <fair/picoscope/TimingMatcher.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <functional>
#include <numeric>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fair::picoscope::test {
using fair::picoscope::timingmatcher::heldBackEnd;
using fair::picoscope::timingmatcher::HostTimeBase;
using fair::picoscope::timingmatcher::MatcherResult;
using fair::picoscope::timingmatcher::StreamStartEstimate;
using fair::picoscope::timingmatcher::TimingMatcher;
using namespace std::chrono_literals;
using namespace std::string_literals;

// the wire names the timing receivers and the downstream consumers use: pinned here, the constants elsewhere
static_assert(kHwTriggerKey == "HW-TRIGGER" && kNLateEventsKey == "n_late_events" && kLocalClockDriftKey == "local_timing_clock_drift" && kUnknownEventName == "UNKNOWN_EVENT" && kNSkippedEdgesKey == "n_skipped_edges" && kUnconfirmedPairingFlag == "unconfirmed_pairing");

constexpr std::int64_t  kMs      = 1'000'000;
constexpr std::uint64_t kWrStart = 1'700'000'000'000'000'000ULL; // WR (= host) time of output sample 0, ns

[[nodiscard]] gr::property_map timingTag(std::string name, std::uint64_t wrTime, bool announcesEdge) { return gr::property_map{{gr::tag::kTriggerName, std::move(name)}, {gr::tag::kTriggerTime, wrTime}, {gr::tag::kTriggerOffset, 0.f}, {gr::tag::kTriggerMetaInfo, gr::property_map{{std::string{kHwTriggerKey}, announcesEdge}}}}; }

/// "NAME@index " of each tag, in order
[[nodiscard]] std::string namesAndIndices(const MatcherResult& result) {
    std::string out;
    for (const auto& tag : result.tags) {
        out += std::format("{}@{} ", tag.map.value_or<std::string>(gr::tag::kTriggerName, std::string{"?"}), tag.index);
    }
    return out;
}

[[nodiscard]] gr::property_map metaOf(const gr::property_map& map) { return map.value_or<gr::property_map>(gr::tag::kTriggerMetaInfo, gr::property_map{}); }

[[nodiscard]] bool unconfirmed(const gr::property_map& map) { return metaOf(map).value_or<gr::property_map>(gr::tag::kAcquisitionFlags, gr::property_map{}).value_or<bool>(kUnconfirmedPairingFlag, false); }

const boost::ut::suite<"TimingMatcher"> matcherTests = [] {
    using namespace boost::ut;
    const HostTimeBase host{.startNs = static_cast<std::int64_t>(kWrStart), .sampleRate = 1e6}; // 1 MS/s, host time exact

    "events land on their edges: paired by host time first and flagged, then confirmed by the fitted time base"_test = [&] {
        TimingMatcher            matcher{.timeout = 10ms};
        std::vector              tags{timingTag("E0", kWrStart + 20 * kMs, true), timingTag("E1", kWrStart + 40 * kMs, true), timingTag("E2", kWrStart + 60 * kMs, true), timingTag("E3", kWrStart + 80 * kMs, true), timingTag("E4", kWrStart + 100 * kMs, true)};
        std::vector<std::size_t> edges{20'000, 40'000, 60'000, 80'000, 100'000};
        const auto               result = matcher.match(tags, edges, {.publishEnd = 150'000UZ}, host);
        expect(eq(namesAndIndices(result), "E0@20000 E1@40000 E2@60000 E3@80000 E4@100000 "s));
        expect(result.tags.size() == 5UZ && unconfirmed(result.tags[0].map) && unconfirmed(result.tags[2].map) && !unconfirmed(result.tags[3].map) && !unconfirmed(result.tags[4].map)) << "the first three by host time, the rest by the fit";
        expect(result.tags.size() == 5UZ && metaOf(result.tags[4].map).contains(kLocalClockDriftKey)) << "the fit's drift on a confirmed event";
    };

    "an event follows the device's clock: at −10 ppm the fit finds its edge 30 samples off the nominal rate, 3 s on at 1 MS/s"_test = [&] {
        TimingMatcher            matcher{.timeout = 10ms};
        const auto               index = [](std::int64_t ns) { return static_cast<std::size_t>(std::llround(static_cast<double>(ns) * 1e-3 * (1.0 - 10e-6))); };
        std::vector              tags{timingTag("E0", kWrStart + 20 * kMs, true), timingTag("E1", kWrStart + 520 * kMs, true), timingTag("E2", kWrStart + 1020 * kMs, true), timingTag("LATER", kWrStart + 3020 * kMs, true)};
        std::vector<std::size_t> edges{index(20 * kMs), index(520 * kMs), index(1020 * kMs), index(3020 * kMs)};
        const auto               result = matcher.match(tags, edges, {.publishEnd = 4'000'000UZ}, host);
        expect(eq(namesAndIndices(result), std::format("E0@{} E1@{} E2@{} LATER@{} ", edges[0], edges[1], edges[2], edges[3]))) << std::format("{}", result.messages);
        expect(result.tags.size() == 4UZ && approx(metaOf(result.tags[3].map).value_or<double>(kLocalClockDriftKey, 0.0), -10e-6, 1e-6)) << "drift −10 ppm";
    };

    "an event without edge sits on the sample of its WR time; trigger_offset dates that sample (negative: the event follows it)"_test = [&] {
        TimingMatcher            matcher{.timeout = 10ms};
        std::vector              tags{timingTag("E0", kWrStart + 20 * kMs, true), timingTag("E1", kWrStart + 40 * kMs, true), timingTag("E2", kWrStart + 60 * kMs, true), timingTag("SOFT", kWrStart + 70 * kMs + 400, false)};
        std::vector<std::size_t> edges{20'000, 40'000, 60'000};
        const auto               result = matcher.match(tags, edges, {.publishEnd = 100'000UZ}, host);
        expect(eq(namesAndIndices(result), "E0@20000 E1@40000 E2@60000 SOFT@70000 "s));
        expect(result.tags.size() == 4UZ && approx(result.tags[3].map.value_or<float>(gr::tag::kTriggerOffset, 0.f), -0.4e-6f, 1e-9f)) << "sample 70000 is 0.4 µs before the event";
    };

    "an edge no event claims becomes UNKNOWN_EVENT once its sample is published, not before"_test = [&] {
        TimingMatcher            matcher{.timeout = 10ms};
        std::vector<std::size_t> edges{30'000};
        const auto               held = matcher.match({}, edges, {.publishEnd = 29'000UZ, .acquiredEnd = 50'000UZ}, host);
        expect(held.tags.empty()) << "its sample is held";
        const auto published = matcher.match({}, {}, {.firstUnpublished = 29'000UZ, .publishEnd = 31'000UZ, .acquiredEnd = 52'000UZ}, host);
        expect(eq(namesAndIndices(published), "UNKNOWN_EVENT@30000 "s));
    };

    "an event whose sample is published already is late: dropped, logged, and counted in n_late_events of the next"_test = [&] {
        TimingMatcher matcher{.timeout = 10ms};
        const auto    late = matcher.match(std::vector{timingTag("SOFT", kWrStart + 10 * kMs, false)}, {}, {.firstUnpublished = 50'000UZ, .publishEnd = 60'000UZ, .acquiredEnd = 100'000UZ}, host);
        expect(late.tags.empty() && eq(late.messages.size(), 1UZ)) << std::format("{}", late.messages);
        const auto next = matcher.match(std::vector{timingTag("NEXT", kWrStart + 70 * kMs, false)}, {}, {.firstUnpublished = 60'000UZ, .publishEnd = 80'000UZ, .acquiredEnd = 100'000UZ}, host);
        expect(next.tags.size() == 1UZ && eq(metaOf(next.tags[0].map).value_or<std::uint64_t>(kNLateEventsKey, 0U), 1UZ));
    };

    "an event waits while its host-time window is not acquired, then takes its edge"_test = [&] {
        TimingMatcher matcher{.timeout = 10ms};
        const auto    early = matcher.match(std::vector{timingTag("E0", kWrStart + 20 * kMs, true)}, {}, {.publishEnd = 0UZ, .acquiredEnd = 25'000UZ}, host); // the tag before its data
        expect(early.tags.empty());
        const auto later = matcher.match({}, std::vector<std::size_t>{20'001}, {.publishEnd = 40'000UZ, .acquiredEnd = 40'000UZ}, host);
        expect(eq(namesAndIndices(later), "E0@20001 "s));
    };

    "two edges in an event's host-time window: reported, the event placed by host time and flagged"_test = [&] {
        TimingMatcher            matcher{.timeout = 10ms};
        std::vector<std::size_t> edges{15'000, 21'000};
        const auto               result = matcher.match(std::vector{timingTag("E0", kWrStart + 20 * kMs, true)}, edges, {.publishEnd = 50'000UZ}, host);
        expect(eq(namesAndIndices(result), "UNKNOWN_EVENT@15000 E0@20000 UNKNOWN_EVENT@21000 "s));
        expect(eq(result.messages.size(), 1UZ) && result.tags.size() == 3UZ && unconfirmed(result.tags[1].map)) << std::format("{}", result.messages);
    };

    "events with the same WR time share their edge, in arrival order"_test = [&] {
        TimingMatcher            matcher{.timeout = 10ms};
        std::vector              tags{timingTag("A", kWrStart + 20 * kMs, true), timingTag("B", kWrStart + 20 * kMs, true)};
        std::vector<std::size_t> edges{20'000};
        const auto               result = matcher.match(tags, edges, {.publishEnd = 50'000UZ}, host);
        expect(eq(namesAndIndices(result), "A@20000 B@20000 "s)) << std::format("{}", result.messages);
    };

    "an event without edge before a matched one, its tag arriving after the matched one's, is published before it"_test = [&] {
        TimingMatcher matcher{.timeout = 10ms};
        const auto    first = matcher.match(std::vector{timingTag("EDGE", kWrStart + 20 * kMs, true)}, std::vector<std::size_t>{20'000}, {.publishEnd = 0UZ, .acquiredEnd = 40'000UZ}, host);
        expect(first.tags.empty()) << "held back";
        const auto second = matcher.match(std::vector{timingTag("SOFT", kWrStart + 19'500'000, false)}, {}, {.publishEnd = 30'000UZ, .acquiredEnd = 40'000UZ}, host);
        expect(eq(namesAndIndices(second), "SOFT@19500 EDGE@20000 "s)) << std::format("{}", second.messages);
    };

    "a late tag pairs an older event after a newer one: the fit's slope stays the device rate, an event without edge lands right"_test = [&] {
        TimingMatcher            matcher{.timeout = 10ms};
        std::vector<std::size_t> edges{20'000, 40'000};
        const auto               first = matcher.match(std::vector{timingTag("E1", kWrStart + 40 * kMs, true)}, edges, {.publishEnd = 0UZ, .acquiredEnd = 100'000UZ}, host); // E0's tag is late
        expect(first.tags.empty());
        const auto second = matcher.match(std::vector{timingTag("E0", kWrStart + 20 * kMs, true), timingTag("SOFT", kWrStart + 30 * kMs, false)}, {}, {.publishEnd = 60'000UZ, .acquiredEnd = 100'000UZ}, host);
        expect(eq(namesAndIndices(second), "E0@20000 SOFT@30000 E1@40000 "s)) << std::format("{}", second.messages);
    };

    "the host time base follows the earliest poll estimate: a later delivery moves it by no more than 50 ppm of the time since"_test = [] {
        StreamStartEstimate start;
        start.update(1'010'000'000, 1'000'000, 1e6); // 1 s of samples, delivered 10 ms late
        start.update(1'100'000'000, 1'099'000, 1e6); // 1 ms late: earlier
        expect(eq(start.startNs.value_or(-1), 1'000'000));
        start.update(1'200'000'000, 1'150'000, 1e6); // 50 ms late: 50 ppm of 100 ms
        expect(eq(start.startNs.value_or(-1), 1'005'000));
    };

    "the host time base rises by at most 50 ppm per second: a slower device clock is followed, a stall is not"_test = [] {
        StreamStartEstimate start;
        start.update(1'000'000'000, 1'000'000, 1e6);
        start.update(2'000'000'000, 1'999'990, 1e6); // −10 ppm: the estimate rises 10 µs within 1 s
        expect(eq(start.startNs.value_or(-1), 10'000));
        start.update(3'000'000'000, 2'989'990, 1e6); // a 10 ms stall would rise it 10 ms: held to 50 µs
        expect(eq(start.startNs.value_or(-1), 60'000));
    };

    "a tag without trigger_time or HW-TRIGGER is reported and skipped"_test = [&] {
        TimingMatcher matcher{.timeout = 10ms};
        const auto    result = matcher.match(std::vector{gr::property_map{{gr::tag::kTriggerName, std::string{"BROKEN"}}}}, {}, {.publishEnd = 10'000UZ}, host);
        expect(result.tags.empty() && eq(result.messages.size(), 1UZ));
    };

    "edges no event claims, on every sample (a noisy trigger): one UNKNOWN_EVENT per 100 µs, each counting the edges skipped since the previous"_test = [&] {
        TimingMatcher            matcher{.timeout = 10ms};
        std::vector<std::size_t> edges(10'000UZ);
        std::iota(edges.begin(), edges.end(), 1'000UZ); // samples 1000 … 10999: 10 ms at 1 MS/s
        const auto        result  = matcher.match({}, edges, {.publishEnd = 20'000UZ}, host);
        const std::string indices = namesAndIndices(result);
        expect(eq(result.tags.size(), 100UZ)) << indices.substr(0UZ, 200UZ);
        expect(result.tags.size() == 100UZ && result.tags[0].index == 1'000UZ && result.tags[1].index == 1'100UZ && result.tags[99].index == 10'900UZ) << indices.substr(0UZ, 200UZ);
        expect(result.tags.size() == 100UZ && !metaOf(result.tags[0].map).contains(kNSkippedEdgesKey) && eq(metaOf(result.tags[1].map).value_or<std::uint64_t>(kNSkippedEdgesKey, 0U), 99U)) << "the first stands for itself, the next for 99 skipped";
        const auto next = matcher.match({}, std::vector<std::size_t>{30'000UZ}, {.firstUnpublished = 20'000UZ, .publishEnd = 40'000UZ}, host);
        expect(next.tags.size() == 1UZ && eq(metaOf(next.tags[0].map).value_or<std::uint64_t>(kNSkippedEdgesKey, 0U), 99U)) << "the 99 after the last tag go to the next one";
    };

    "more events waiting for their samples than TimingMatcher::kMaxPending: the oldest are dropped and reported with their number"_test = [&] {
        TimingMatcher                 matcher{.timeout = 10ms};
        std::vector<gr::property_map> tags;
        for (std::size_t i = 0UZ; i < TimingMatcher::kMaxPending + 100UZ; ++i) {
            tags.push_back(timingTag(std::format("E{}", i), kWrStart + 100 * kMs + i * 1000U, true)); // beyond the acquired samples: they wait
        }
        const auto result = matcher.match(tags, {}, {.publishEnd = 1'000UZ, .acquiredEnd = 1'000UZ}, host);
        expect(eq(matcher._pending.size(), TimingMatcher::kMaxPending));
        expect(eq(matcher._pending.front().map.value_or<std::string>(gr::tag::kTriggerName, std::string{}), "E100"s)) << "the oldest went";
        expect(std::ranges::any_of(result.messages, [](const std::string& message) { return message.contains("100 timing events"); })) << std::format("{}", result.messages);
    };
};

/// scenarios driven as `Picoscope::acquireStreaming` drives the matcher: a device sampling at
/// fs·(1 + ppm) from WR time 0, polled every ms; the block's host time base (`StreamStartEstimate`) and hold-back (`heldBackEnd`,
/// `kHoldBack`); every tag and edge handed over once. Truth: an event announcing an edge on it (the first sample at or after
/// its WR time), one without on the sample of its WR time; ±1 sample. A glitch edge has no event: expected as UNKNOWN_EVENT.
struct Event {
    std::string  name;
    std::int64_t wrTimeNs; // since device sample 0
    bool         announcesEdge = true;
    std::int64_t latencyNs     = 2 * kMs; // the tag reaches the block this much after the event
};

struct Scenario {
    std::string                                      title;
    double                                           fs            = 1e6;
    double                                           clockPpm      = 0.0;
    std::chrono::nanoseconds                         timeout       = 10ms;
    std::int64_t                                     durationNs    = 1000 * kMs;
    std::function<std::int64_t(std::int64_t hostNs)> dataLatencyNs = [](std::int64_t) { return 1 * kMs; }; // age of the newest sample a poll delivers
    std::vector<Event>                               events;
    std::vector<std::int64_t>                        glitchesNs{};   // WR times of edges without event
    std::int64_t                                     judgedFromNs{}; // events before are not judged (see the scenario)
};

constexpr std::int64_t kHoldBack = 40 * kMs; // `matcher_hold_back` default

[[nodiscard]] double      deviceRate(const Scenario& s) { return s.fs * (1.0 + s.clockPpm * 1e-6); }
[[nodiscard]] std::size_t truthIndexAt(const Scenario& s, std::int64_t wrNs) { return static_cast<std::size_t>(std::ceil(static_cast<double>(wrNs) * deviceRate(s) * 1e-9 - 1e-9)); }

struct Outcome {
    std::vector<std::pair<std::size_t, std::string>> tags; // index, name
    std::vector<std::string>                         messages;
    std::size_t                                      published = 0UZ;
};

[[nodiscard]] Outcome runAsTheBlock(const Scenario& s) {
    std::vector<const Event*> byArrival = s.events | std::views::transform([](const Event& e) { return &e; }) | std::ranges::to<std::vector>();
    std::ranges::stable_sort(byArrival, {}, [](const Event* e) { return e->wrTimeNs + e->latencyNs; });
    std::vector<std::size_t> edges;
    for (const auto& e : s.events) {
        if (e.announcesEdge) {
            edges.push_back(truthIndexAt(s, e.wrTimeNs));
        }
    }
    std::ranges::transform(s.glitchesNs, std::back_inserter(edges), [&s](std::int64_t g) { return truthIndexAt(s, g); });
    std::ranges::sort(edges);

    TimingMatcher       matcher{.timeout = s.timeout};
    StreamStartEstimate start;
    Outcome             out;
    std::size_t         delivered = 0UZ, edgesHandedOver = 0UZ, acquired = 0UZ;
    for (std::int64_t t = 1 * kMs; t <= s.durationNs; t += 1 * kMs) {
        std::vector<gr::property_map> tags;
        for (; delivered < byArrival.size() && byArrival[delivered]->wrTimeNs + byArrival[delivered]->latencyNs <= t; ++delivered) {
            tags.push_back(timingTag(byArrival[delivered]->name, kWrStart + static_cast<std::uint64_t>(byArrival[delivered]->wrTimeNs), byArrival[delivered]->announcesEdge));
        }
        const std::size_t acquiredBefore = acquired;
        acquired                         = std::max(acquired, static_cast<std::size_t>(std::max(0.0, std::floor(static_cast<double>(t - s.dataLatencyNs(t)) * deviceRate(s) * 1e-9))));
        if (acquired > acquiredBefore) {
            start.update(static_cast<std::int64_t>(kWrStart) + t, acquired, s.fs);
        }
        std::vector<std::size_t> newEdges;
        for (; edgesHandedOver < edges.size() && edges[edgesHandedOver] < acquired; ++edgesHandedOver) {
            newEdges.push_back(edges[edgesHandedOver]);
        }
        const HostTimeBase host{.startNs = start.startNs.value_or(static_cast<std::int64_t>(kWrStart) + t), .sampleRate = s.fs};
        const std::size_t  publishEnd = heldBackEnd(static_cast<std::int64_t>(kWrStart) + t, kHoldBack, host, out.published, acquired);
        const auto         result     = matcher.match(tags, newEdges, {.firstUnpublished = out.published, .publishEnd = publishEnd, .acquiredEnd = acquired}, host);
        for (const auto& tag : result.tags) {
            out.tags.emplace_back(tag.index, tag.map.value_or<std::string>(gr::tag::kTriggerName, std::string{}));
        }
        out.messages.insert(out.messages.end(), result.messages.begin(), result.messages.end());
        out.published = publishEnd;
    }
    return out;
}

/// "" when every published event is once at its true index (±1) and UNKNOWN_EVENT only on glitches, else what is wrong
[[nodiscard]] std::string judge(const Scenario& s, const Outcome& o) {
    std::vector<std::string> wrong;
    const auto               near = [](std::size_t a, std::size_t b) { return std::max(a, b) - std::min(a, b) <= 1UZ; };
    for (const auto& e : s.events) {
        const std::size_t truth = truthIndexAt(s, e.wrTimeNs);
        if (truth + 1UZ >= o.published || e.wrTimeNs < s.judgedFromNs) {
            continue; // held back at the end of the run, or before the judged span
        }
        const auto at = o.tags | std::views::filter([&](const auto& tag) { return tag.second == e.name; }) | std::views::keys | std::ranges::to<std::vector>();
        if (at.size() != 1UZ || !near(at[0], truth)) {
            wrong.push_back(std::format("{} (true {}) at {}", e.name, truth, at));
        }
    }
    for (const auto& [index, name] : o.tags) {
        if (name == kUnknownEventName && index >= truthIndexAt(s, s.judgedFromNs) && std::ranges::none_of(s.glitchesNs, [&](std::int64_t g) { return near(truthIndexAt(s, g), index); })) {
            wrong.push_back(std::format("UNKNOWN_EVENT at {} (an event's edge)", index));
        }
    }
    for (const std::int64_t g : s.glitchesNs) {
        if (truthIndexAt(s, g) + 1UZ < o.published && std::ranges::none_of(o.tags, [&](const auto& tag) { return tag.second == kUnknownEventName && near(truthIndexAt(s, g), tag.first); })) {
            wrong.push_back(std::format("glitch at {} not reported as UNKNOWN_EVENT", truthIndexAt(s, g)));
        }
    }
    return wrong.empty() ? std::string{} : std::format("{}", wrong);
}

[[nodiscard]] std::vector<Event> periodicEvents(std::size_t n, std::int64_t firstNs, std::int64_t periodNs, const std::function<std::int64_t(std::size_t)>& latency) {
    return std::views::iota(0UZ, n) | std::views::transform([&](std::size_t k) { return Event{.name = std::format("EVT_{}", k), .wrTimeNs = firstNs + static_cast<std::int64_t>(k) * periodNs, .latencyNs = latency(k)}; }) | std::ranges::to<std::vector>();
}

[[nodiscard]] std::vector<Scenario> scenarios() {
    const auto             regular = [](std::int64_t latency) { return periodicEvents(45, 50 * kMs, 20 * kMs, [latency](std::size_t) { return latency; }); };
    constexpr std::int64_t kEvt10  = 50 * kMs + 10 * 20 * kMs;
    std::vector<Scenario>  all;
    all.push_back({.title = "control: tags 2 ms late, data 1 ms old, triggered events every 20 ms", .events = regular(2 * kMs)});
    all.push_back({.title = "tag latency jitters between 1 and 9 ms", .events = periodicEvents(45, 50 * kMs, 20 * kMs, [](std::size_t k) { return (1 + static_cast<std::int64_t>(k * 7 % 9)) * kMs; })});
    {
        auto events = regular(2 * kMs);
        events.push_back({.name = "CLOSE_A", .wrTimeNs = kEvt10 + 7 * kMs, .latencyNs = 6 * kMs});
        events.push_back({.name = "CLOSE_B", .wrTimeNs = kEvt10 + 10 * kMs, .latencyNs = 3 * kMs});
        all.push_back({.title = "two triggered events 3 ms apart, delivered together after a 6 ms hiccup", .events = std::move(events)});
    }
    {
        auto events = regular(2 * kMs);
        for (std::size_t k = 1UZ; k < events.size(); k += 3UZ) {
            events[k].announcesEdge = false;
        }
        all.push_back({.title = "device clock −10 ppm (4824A, measured), every third event without edge", .clockPpm = -10.0, .events = std::move(events)});
    }
    all.push_back({.title = "one tag 15 ms late (saftlib hiccup)", .events = periodicEvents(45, 50 * kMs, 20 * kMs, [](std::size_t k) { return k == 10UZ ? 15 * kMs : 2 * kMs; })});
    all.push_back({.title = "every tag 13 ms late (loaded host or timing source)", .events = regular(13 * kMs)});
    {
        auto events = regular(0);
        for (auto& e : events) { // saftlib delivers 1 ms after the event, the timing source stamps when it next runs (every 25 ms)
            e.latencyNs = ((e.wrTimeNs + 1 * kMs) / (25 * kMs) + 1) * (25 * kMs) - e.wrTimeNs;
        }
        all.push_back({.title = "the timing source runs every 25 ms", .events = std::move(events)});
    }
    all.push_back({.title = "the reader falls 60 ms behind for 200 ms, then catches up", .dataLatencyNs = [](std::int64_t t) { return t >= 300 * kMs && t < 500 * kMs ? 60 * kMs : 1 * kMs; }, .events = regular(2 * kMs)});
    {
        auto events = regular(2 * kMs);
        events.push_back({.name = "NO_EDGE", .wrTimeNs = kEvt10 - kMs / 2, .announcesEdge = false, .latencyNs = 4 * kMs});
        all.push_back({.title = "an event without edge 0.5 ms before a triggered one, delivered 1.5 ms after it", .events = std::move(events)});
    }
    {
        auto events = regular(2 * kMs);
        events.push_back({.name = "NO_EDGE_LATE", .wrTimeNs = kEvt10 + 5 * kMs, .announcesEdge = false, .latencyNs = 15 * kMs});
        all.push_back({.title = "an event without edge delivered 15 ms late", .events = std::move(events)});
    }
    all.push_back({.title = "a glitch edge 5 ms before a triggered event's edge", .events = regular(2 * kMs), .glitchesNs = {kEvt10 - 5 * kMs}});
    {
        auto events = periodicEvents(25, 50 * kMs, 20 * kMs, [](std::size_t) { return 2 * kMs; });
        events.push_back({.name = "LATER", .wrTimeNs = 2500 * kMs, .announcesEdge = false});
        all.push_back({.title = "device clock −10 ppm: an event without edge 2 s after the last triggered one", .clockPpm = -10.0, .durationNs = 2600 * kMs, .events = std::move(events)});
    }
    // until 400 ms the host time base is 30 ms off, beyond `matcher_timeout`: periodic events pair one period off then, consistently,
    // so no scheme without an absolute reference can tell; judged once it has converged, when the fit that disagrees with it is dropped
    all.push_back({.title = "the reader is 30 ms behind from the start, 1 ms from 400 ms on: correct once the host time base converged", .dataLatencyNs = [](std::int64_t t) { return t < 400 * kMs ? 30 * kMs : 1 * kMs; }, .events = regular(2 * kMs), .judgedFromNs = 450 * kMs});
    // the host time base must follow a device clock slower than the host's: 10 ppm for 20 min is 12 ms, beyond `matcher_timeout`
    all.push_back({.title = "device clock −10 ppm for 20 minutes, one event per second", .clockPpm = -10.0, .durationNs = 1200'000 * kMs, .events = periodicEvents(1199, 500 * kMs, 1000 * kMs, [](std::size_t) { return 2 * kMs; })});
    return all;
}

const boost::ut::suite<"TimingMatcher: time base and hold-back arithmetic"> arithmeticTests = [] {
    using namespace boost::ut;

    "the host time base converts both ways, before sample 0 too"_test = [] {
        const HostTimeBase host{.startNs = 5'000, .sampleRate = 1e6};
        for (const auto& [index, ns] : std::array{std::pair{0.0, std::int64_t{5'000}}, std::pair{1000.0, std::int64_t{1'005'000}}, std::pair{-1.0, std::int64_t{4'000}}, std::pair{0.5, std::int64_t{5'500}}}) {
            expect(eq(host.timeOf(index), ns) && approx(host.indexOf(ns), index, 1e-9)) << std::format("sample {} at {} ns", index, ns);
        }
    };

    "the held-back end: the samples older than the hold-back, within the unpublished and acquired ones"_test = [] {
        const HostTimeBase host{.startNs = 1'000'000'000, .sampleRate = 1e6}; // 1 MS/s: 1000 samples per ms
        struct Row {
            std::string_view what;
            std::int64_t     nowNs;
            std::size_t      firstUnpublished;
            std::size_t      acquiredEnd;
            std::size_t      expected;
        };
        for (const Row& row : {Row{"100 ms in, 40 ms held back", 1'100'000'000, 0UZ, 100'000UZ, 60'000UZ}, Row{"not before the first unpublished sample", 1'100'000'000, 70'000UZ, 100'000UZ, 70'000UZ}, //
                 Row{"not beyond the acquired samples", 1'100'000'000, 0UZ, 50'000UZ, 50'000UZ}, Row{"a hold-back reaching before sample 0", 1'010'000'000, 0UZ, 10'000UZ, 0UZ}}) {
            expect(eq(heldBackEnd(row.nowNs, 40'000'000, host, row.firstUnpublished, row.acquiredEnd), row.expected)) << row.what;
        }
    };

    "a new time base discards what is pending and placed but unpublished, and reports their number"_test = [] {
        const HostTimeBase host{.startNs = static_cast<std::int64_t>(kWrStart), .sampleRate = 1e6};
        TimingMatcher      matcher{.timeout = 10ms};
        const auto         first = matcher.match(std::vector{timingTag("E0", kWrStart + 20 * kMs, true), timingTag("SOFT", kWrStart + 40 * kMs, false)}, std::vector<std::size_t>{20'001}, {.publishEnd = 0UZ, .acquiredEnd = 40'000UZ}, host); // nothing published yet
        expect(first.tags.empty());
        expect(eq(matcher.reset(), 2UZ)) << "E0 placed on its edge, SOFT pending: both unpublished";
        expect(matcher.match({}, {}, {.publishEnd = 100'000UZ, .acquiredEnd = 100'000UZ}, host).tags.empty()) << "nothing of the old time base is published";
    };
};

const boost::ut::suite<"TimingMatcher: scenarios driven as the streaming block does"> scenarioTests = [] {
    using namespace boost::ut;
    for (const Scenario& s : scenarios()) {
        boost::ut::test(s.title) = [s] {
            const Outcome     outcome = runAsTheBlock(s);
            const std::string wrong   = judge(s, outcome);
            expect(wrong.empty()) << std::format("{}\n   messages: {}", wrong, outcome.messages | std::views::take(4));
        };
    }
};
} // namespace fair::picoscope::test

int main() { return boost::ut::cfg<>.run({.report_errors = true}) ? 1 : 0; }
