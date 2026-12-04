#include <algorithm>
#include <boost/ut.hpp>
#include <cmath>
#include <fair/timing/TimingSource.hpp>
#include <format>
#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/basic/ConverterBlocks.hpp>
#include <gnuradio-4.0/testing/TagMonitors.hpp>
#include <latch>
#include <ranges>

#include "TimingTestHelper.hpp"

using namespace std::string_literals;
using namespace std::chrono_literals;
using namespace boost::ut;

namespace fair::timing::test {

const suite TimingBlockHelpers = [] {
    "filter-parsing"_test = []() {
        auto expectTiming = [](auto a, auto b) {
            auto aa = gr::timing::TimingSource::parseFilter(a);
            expect(aa == b) << std::format("checking: {}\ngot: {:#x}, {:#x}\nexp: {:#x}, {:#x}\n", a, aa.first, aa.second, b.first, b.second);
        };

        expectTiming("", std::pair{0x1000000000000000ul, 0xf000000000000000ul});
        expectTiming("SIS100_RING:CMD_BP_START", std::pair{0x1136100000000000ul, 0xfffffff000000000ul});
        expectTiming("SIS100_RING:CMD_BP_START:BEAM-IN=1", std::pair{0x1136100800000000ul, 0xfffffff800000000ul});
        expectTiming("SIS100_RING:CMD_BP_START:BEAM-IN=1:BPC-START=0", std::pair{0x1136100800000000ul, 0xfffffffc00000000ul});
        expectTiming("SIS100_RING:CMD_BP_START:BEAM-IN=1:BPC-START=0:0", std::pair{0x1136100800000000ul, 0xfffffffffff00000ul});
        expectTiming("SIS100_RING:CMD_BP_START:BEAM-IN=1:BPC-START=0:0:2", std::pair{0x1136100800000080ul, 0xffffffffffffffc0ul});
        expectTiming("301:256", std::pair{0x112d100000000000ul, 0xfffffff000000000ul});
        expect(throws([]() { gr::timing::TimingSource::parseFilter("INVALID_TIMING_GROUP"); })) << "Unknown TimingGroup should throw";
        expect(throws([]() { gr::timing::TimingSource::parseFilter("SIS100_RING:UNKNOWN_EVENT"); })) << "Unknown Event should throw";
        expect(throws([]() { gr::timing::TimingSource::parseFilter("SIS100_RING:CMD_CUSTOM_DIAG1:5"); })) << "Illegal Flags should throw";
        expect(throws([]() { gr::timing::TimingSource::parseFilter("SIS100_RING:CMD_CUSTOM_DIAG1:5"); })) << "Illegal Flags should throw";
        expect(throws([]() { gr::timing::TimingSource::parseFilter("SIS100_RING:CMD_CUSTOM_DIAG1:BEAM-IN=1:BPC-START=4"); })) << "Illegal Flags should throw";
        expect(throws([]() { gr::timing::TimingSource::parseFilter("SIS100_RING:CMD_CUSTOM_DIAG1:BEAM-IN=0:BPC-START=1:x"); })) << "Illegal sequence id should throw";
        expect(throws([]() { gr::timing::TimingSource::parseFilter("SIS100_RING:CMD_CUSTOM_DIAG1:BEAM-IN=0:BPC-START=1:5:test"); })) << "Illegal peam process id should throw";
        expect(throws([]() { gr::timing::TimingSource::parseFilter("SIS100_RING::BEAM-IN=0:BPC-START=1:5:7"); })) << "Zero length filter token should throw";
    };

    "trigger-action-parsing"_test = []() {
        auto expectTrigger = [](const auto a, const auto& b) {
            const auto [trigger, actions] = gr::timing::TimingSource::splitTriggerActions(a);
            const auto aa                 = gr::timing::TimingSource::parseTriggerAction(actions);
            expect(std::ranges::equal(aa, b)) << std::format("checking: {}\ngot: {}\nexp: {}\n", a, aa, b);
        };

        expectTrigger("SIS100_RING->DIO1(20,on,5,off),DIO5(5,off)",                                      //
            std::vector{std::pair("DIO1"s, std::vector{std::pair(20ul, "on"s), std::pair(5ul, "off"s)}), //
                std::pair("DIO5"s, std::vector{std::pair(5ul, "off"s)})});
        expectTrigger("SIS100_RING:CMD_BP_START:BEAM-IN=1:BPC-START=0:0:2->IO1(20000,on,30000,off),IO2(5000,on,6000,off)", //
            std::vector{std::pair("IO1"s, std::vector{std::pair(20000ul, "on"s), std::pair(30000ul, "off"s)}),             //
                std::pair("IO2"s, std::vector{std::pair(5000ul, "on"s), std::pair{6000ul, "off"s}})});
        expectTrigger("301:256->IO3(10,on,11,off)", std::vector{std::pair("IO3"s, std::vector{std::pair(10ul, "on"s), std::pair(11ul, "off"s)})});
        expectTrigger("301:256->PUBLISH()", std::vector{std::pair("PUBLISH"s, std::vector<std::pair<std::uint64_t, std::string>>())});
        expect(throws([]() { gr::timing::TimingSource::splitTriggerActions("RING:EVENT--<PUBLISH()"); })) << "should throw if there is no arrow separator";
        expect(throws([]() { gr::timing::TimingSource::parseTriggerAction("PUBLISH"); })) << "missing parentheses should throw";
        expect(throws([]() { gr::timing::TimingSource::parseTriggerAction("IO(notADelay,on)"); })) << "if delay is not a parsable number parsing should throw";
        expect(throws([]() { gr::timing::TimingSource::parseTriggerAction("IO(50,on,40,off),"); })) << "Additional comma without additional action should throw";
        expect(throws([]() { gr::timing::TimingSource::parseTriggerAction("IO(50,on,40,off"); })) << "Missing closing bracket should throw";
    };

    "add metadata to tag"_test = []() {
        std::vector<std::tuple<std::uint64_t, std::uint64_t>> actionTrigger{
            {0x1136100000000000ul, 0xfffffff000000000ul},
            {0x112d100000000000ul, 0xfffffff000000000ul},
        };
        { // id does not match any filters -> HW-TRIGGER: false
            gr::property_map tagMap{{"existingKey", "test"}};
            gr::timing::TimingSource::addHwTriggerInfo(0x1136200000000000ul, tagMap, actionTrigger);
            gr::property_map expected{{"existingKey", "test"}, {gr::tag::kTriggerMetaInfo, gr::property_map{{"HW-TRIGGER", false}}}};
            expect(std::ranges::equal(expected, tagMap)) << [&tagMap, &expected]() { return std::format("got: {} exp: {}", tagMap, expected); };
        }
        { // id matches first filter in the filter list -> HW-TRIGGER: true
            gr::property_map tagMap{{"existingKey", "test"}};
            gr::timing::TimingSource::addHwTriggerInfo(0x1136100000000000ul, tagMap, actionTrigger);
            gr::property_map expected{{"existingKey", "test"}, {gr::tag::kTriggerMetaInfo, gr::property_map{{"HW-TRIGGER", true}}}};
            expect(std::ranges::equal(expected, tagMap)) << [&tagMap, &expected]() { return std::format("got: {} exp: {}", tagMap, expected); };
        }
    };
};

/// a TimingSource without a timing receiver: events are delivered straight into its event buffer, its output is read back directly
struct OfflineTimingSource {
    gr::timing::TimingSource                                source;
    decltype(source.out.buffer().streamBuffer.new_reader()) reader;
    decltype(source.out.buffer().tagBuffer.new_reader())    tagReader;
    std::vector<std::pair<std::size_t, gr::property_map>>   tags; // read so far: (sample index, map)

    explicit OfflineTimingSource(float sampleRate)
        : reader([this] {
              expect(source.out.resizeBuffer(65536UZ).has_value()) << fatal;
              return source.out.buffer().streamBuffer.new_reader();
          }()),
          tagReader(source.out.buffer().tagBuffer.new_reader()) {
        source.sample_rate      = sampleRate;
        source._timing.simulate = true; // the timing clock reads the host clock
    }

    void deliver(std::uint64_t timeTai, std::uint64_t localTime = 0U) {
        auto data         = source._timing.snoop_writer.reserve<gr::SpanReleasePolicy::ProcessAll>(1UZ);
        data[0]           = Timing::Event{timeTai, 0x112d100000000000UL}; // 301:256
        data[0].localTime = localTime;
    }

    /// one `processBulk` into an output with room for `room` samples; the samples it published
    std::size_t publishInto(std::size_t room) {
        const std::size_t before = reader.available();
        {
            auto outSpan = source.out.tryReserve<gr::SpanReleasePolicy::ProcessNone>(room);
            expect(eq(outSpan.size(), room)) << fatal;
            expect(source.processBulk(outSpan) == gr::work::Status::OK);
        }
        auto newTags = tagReader.get(tagReader.available());
        for (const gr::Tag& tag : newTags) {
            tags.emplace_back(tag.index, gr::property_map(tag.map));
        }
        expect(newTags.consume(newTags.size()));
        return reader.available() - before;
    }
};

const suite<"TimingSource without a timing receiver"> TimingSourceOffline = [] {
    constexpr std::uint64_t kMs = 1'000'000UL;

    "a burst of more events than the output has room for is published over several calls, none lost"_test = [] {
        OfflineTimingSource timing(0.f); // one sample per event
        for (std::uint64_t k = 0U; k < 20U; ++k) {
            timing.deliver((100U + k) * kMs);
        }
        std::vector<std::size_t> published;
        for (std::size_t call = 0UZ; call < 3UZ; ++call) {
            published.push_back(timing.publishInto(8UZ));
        }
        expect(published == std::vector<std::size_t>{8UZ, 8UZ, 4UZ}) << std::format("published per call: {}", published);
        const auto triggerTimes = timing.tags | std::views::transform([](const auto& tag) { return tag.second.template value_or<std::uint64_t>(gr::tag::kTriggerTime, 0UL); }) | std::ranges::to<std::vector>();
        const auto expected     = std::views::iota(0UL, 20UL) | std::views::transform([](std::uint64_t k) { return gr::timing::taiNsToUtcNs((100U + k) * kMs); }) | std::ranges::to<std::vector>();
        expect(triggerTimes == expected) << "each event once, in order";
    };

    "catching up after a stall writes no more samples than the output has room for, and places a later event as with room for all"_test = [] {
        const auto eventAfterStall = [](std::size_t room, std::size_t nCalls) { // an event 150.5 ms after a start 10 s (about 10 000 samples) ago
            OfflineTimingSource timing(1000.f);
            timing.source._startTime = gr::timing::TimingSource::TimePoint(std::chrono::nanoseconds(timing.source._timing.currentTimeTAI())) - std::chrono::seconds(10);
            timing.deliver(static_cast<std::uint64_t>(timing.source._startTime.time_since_epoch().count()) + 150'500'000UL);
            std::vector<std::size_t> published;
            for (std::size_t call = 0UZ; call < nCalls; ++call) {
                published.push_back(timing.publishInto(room));
            }
            expect(eq(timing.tags.size(), 1UZ) >> fatal);
            return std::tuple{published, timing.tags[0].first, timing.tags[0].second.template value_or<float>(gr::tag::kTriggerOffset, -1.f)};
        };
        const auto [publishedSmall, indexSmall, offsetSmall] = eventAfterStall(100UZ, 2UZ);
        const auto [publishedLarge, indexLarge, offsetLarge] = eventAfterStall(1000UZ, 1UZ);
        expect(publishedSmall == std::vector<std::size_t>{100UZ, 100UZ}) << std::format("published per call: {}", publishedSmall);
        expect(publishedLarge == std::vector<std::size_t>{1000UZ}) << std::format("published per call: {}", publishedLarge);
        expect(eq(indexSmall, indexLarge) && eq(offsetSmall, offsetLarge)) << std::format("event at {} (+{} s), with room for all at {} (+{} s)", indexSmall, offsetSmall, indexLarge, offsetLarge);
    };

    "an event is tagged on its own sample, the last one not after it, with the time from that sample to the event as trigger_offset"_test = [] {
        OfflineTimingSource timing(1000.f); // sample k: k ms after the start
        timing.source._startTime = gr::timing::TimingSource::TimePoint(std::chrono::nanoseconds(timing.source._timing.currentTimeTAI())) - std::chrono::seconds(10);
        const auto start         = static_cast<std::uint64_t>(timing.source._startTime.time_since_epoch().count());
        for (const std::uint64_t atUs : {150'000U, 150'500U, 152'300U, 160'999U}) {
            timing.deliver(start + atUs * 1'000U);
        }
        expect(ge(timing.publishInto(1000UZ), 161UZ)) << fatal;
        const std::vector<std::pair<std::size_t, float>> expected{{150UZ, 0.f}, {150UZ, 0.5e-3f}, {152UZ, 0.3e-3f}, {160UZ, 0.999e-3f}};
        const auto                                       tagged = timing.tags | std::views::transform([](const auto& tag) { return std::pair{tag.first, tag.second.template value_or<float>(gr::tag::kTriggerOffset, -1.f)}; }) | std::ranges::to<std::vector>();
        expect(tagged.size() == expected.size() && std::ranges::equal(tagged, expected, [](const auto& got, const auto& want) { return got.first == want.first && std::abs(got.second - want.second) < 1e-6f; })) << std::format("(sample, trigger_offset [s]) {}, expected {}", tagged, expected);
    };

    "each event carries the host time it reached the process at, not the time of the call publishing it"_test = [] {
        OfflineTimingSource     timing(0.f);
        constexpr std::uint64_t kFirstArrival = 1'000'000'000'000UL;
        timing.deliver(100U * kMs, kFirstArrival);
        timing.deliver(120U * kMs, kFirstArrival + 20U * kMs);
        expect(eq(timing.publishInto(8UZ), 2UZ));
        const auto localTimes = timing.tags | std::views::transform([](const auto& tag) {
            const auto meta = tag.second.template get_if<gr::property_map>(gr::tag::kTriggerMetaInfo);
            return meta ? (*meta).template value_or<std::uint64_t>(gr::tag::kLocalTime, 0UL) : 0UL;
        }) | std::ranges::to<std::vector>();
        expect(localTimes == std::vector<std::uint64_t>{kFirstArrival, kFirstArrival + 20U * kMs}) << std::format("local times {}", localTimes);
    };
};

std::thread dispatchSimulatedTiming(std::size_t n = 30, std::size_t schedule_dt = 200'000'000UL, std::size_t schedule_offset = 500'000'000UL) {
    return std::thread([=]() {
        static std::size_t uniqueId;
        std::print("start replay of test timing data\n");
        Timing timing;
        timing.saftAppName = std::format("qa_timingSource_dispatcher_{}_{}", getpid(), uniqueId++);
        timing.initialize();
        auto          outputs     = timing.receiver->getOutputs() | std::views::transform([&timing](auto kvp) {
            auto [name, path] = kvp;
            auto result       = saftlib::Output_Proxy::create(path, timing.saftSigGroup);
            result->setOutputEnable(true);
            result->WriteOutput(false);
            return result;
        }) | std::ranges::to<std::vector>();
        std::uint64_t outputState = 0x0ull;
        std::uint8_t  i           = 0;
        auto          start       = timing.currentTimeTAI() + schedule_offset;
        std::this_thread::sleep_for(50ms);
        while (i < n) {
            while (start + i * schedule_dt < timing.currentTimeTAI() + schedule_offset) {
                // publish event
                Timing::Event ev;
                ev.gid        = (i % 2 == 0) ? 310 : 301;
                ev.eventNo    = (i % 3 == 0) ? 256 : 16;
                ev.bpid       = i;
                ev.flagBeamin = true;
                ev.time       = i * schedule_dt;
                timing.injectEvent(ev, start);
                // change output level for all IOs except IO1 which will be triggered by events
                for (std::size_t j = 0; j < outputs.size() - 1; j++) {
                    if ((outputState & (0x1ull << (j + 1))) != ((outputState + 1) & (0x1ull << (j + 1)))) {
                        const bool state = ((outputState + 1) & (0x1ull << (j + 1))) > 0;
                        outputs[j + 1]->WriteOutput(state);
                        // std::print("iteration {}, setting output {}({}) to {}\n", i, j + 1, outputs[j + 1]->getInput(), state);
                    }
                }
                outputState = (outputState + 1) & ((0x1ull << (outputs.size() - 1)) - 1);

                i++;
                if (i >= n) {
                    break;
                }
            }
            timing.saftSigGroup.wait_for_signal(1);
        }
        std::print("finished replay of timing data\n");
    });
}

const suite TimingBlock = [] {
    constexpr static auto verboseUpdateMessages = [](auto& sink) {
        std::print("received{} timing tags and {} samples!\noutput: {}\n", sink._tags.size(), sink._samples.size(), sink._samples);
        if (!sink._tags.empty()) {
            const auto firstTimestampValue = sink._tags[0].map[gr::tag::kTriggerTime];
            if (!firstTimestampValue.template holds<uint64_t>()) {
                std::println("WARNING: bad type ({}, {}) for timestamp at index 0, expected {}", firstTimestampValue.value_type(), firstTimestampValue.container_type(), gr::meta::type_name<std::uint64_t>());
            }
            const auto firstTimestamp = firstTimestampValue.value_or(std::uint64_t{});
            for (auto& tag : sink._tags) {
                const auto triggerTimeValue = tag.map[gr::tag::kTriggerTime];
                if (!triggerTimeValue.template holds<std::uint64_t>()) {
                    std::println("WARNING: bad type ({}, {}) for timestamp, expected {}", firstTimestampValue.value_type(), firstTimestampValue.container_type(), gr::meta::type_name<std::uint64_t>());
                }
                std::print("  {} - {}s: {}\n", tag.index, (static_cast<double>(triggerTimeValue.value_or(std::uint64_t{}) - firstTimestamp)) * 1e-9, tag.map);
            }
        }
    };

    constexpr static auto extractBPIDsFromTags = [](const auto& tags) {
        std::vector<std::optional<uint16_t>> bpids;
        for (const auto& tag : tags) {
            if (tag.map.contains(gr::tag::kTriggerMetaInfo)) {
                auto metaMap = tag.map.template get_if<gr::property_map>(gr::tag::kTriggerMetaInfo);
                if (metaMap && metaMap->contains("BPID")) {
                    auto BPIDValue = metaMap->find_value("BPID").value_or(gr::pmt::Value{});
                    if (BPIDValue.template holds<uint16_t>()) {
                        bpids.push_back(BPIDValue.value_or(uint16_t{}));
                    }
                }
            }
        }
        return bpids;
    };

    constexpr static auto extractSamplePattern = [](const auto& samples) {
        std::vector<int> result;
        int              lastValue = 0;
        std::size_t      count     = 0;
        for (auto sample : samples) {
            const int value = sample >> 2;
            if (value != lastValue) {
                if (count > 3900UL && count < 4100UL) {
                    result.push_back(lastValue);
                }
                lastValue = value;
                count     = 1;
            } else {
                count++;
            }
        }
        if (count > 3900UL && count < 4100UL) {
            result.push_back(lastValue);
        }
        return result;
    };

    timingHardware() / "test_events_and_samples"_test = [] {
        using namespace gr;
        using namespace gr::testing;

        // publish timing events from a separate forked process because saftlib does not like us to spawn multiple threads
        const bool      verbose     = false;
        constexpr float sample_rate = 10000.f;
        Graph           testGraph;
        auto&           timingSrc = testGraph.emplaceBlock<gr::timing::TimingSource>({
            {"event_actions", std::vector<std::string>({"SIS100_RING:CMD_BP_START:BEAM-IN=1:BPC-START=0:0->IO1(400,on,8000,off)", //
                                            "301:256->IO1(100,on,110,off,140,on,150,off)",                                                  //
                                            "SIS100_RING:CMD_BP_START->PUBLISH()"})},                                                       //
            {"io_events", true},                                                                                                  //
            {"sample_rate", sample_rate},                                                                                         //
            {"verbose_console", verbose}                                                                                          //
        });
        auto&           sink      = testGraph.emplaceBlock<TagSink<uint8_t, ProcessFunction::USE_PROCESS_ONE>>({{"name", "TagSink"}, {"verbose_console", verbose}});

        expect(testGraph.connect<"out", "in">(timingSrc, sink).has_value());

        scheduler::Simple<gr::scheduler::ExecutionPolicy::multiThreaded> sched{};
        std::ignore = sched.exchange(std::move(testGraph));
        std::print("starting flowgraph\n");
        expect(sched.changeStateTo(gr::lifecycle::State::INITIALISED).has_value());
        auto res = sched.changeStateTo(gr::lifecycle::State::RUNNING);
        if (!res) {
            std::print("failed to start: {}\n", res.error());
        }
        expect(res.has_value());

        std::thread testEventDispatcherThread = dispatchSimulatedTiming();
        std::this_thread::sleep_for(6s);
        expect(sched.changeStateTo(gr::lifecycle::State::REQUESTED_STOP).has_value());
        std::this_thread::sleep_for(500ms);
        std::print("stopped flowgraph\n");

        testEventDispatcherThread.join();

        expect(approx(sink._samples.size(), 60000UZ, 1000UZ)) << "samples do not approximately correspond to the configured sample rate";
        expect(approx(sink._tags.size(), 50UZ, 10UZ)) << "expected approximately 50 tags";
        expect(std::ranges::equal(extractBPIDsFromTags(sink._tags), std::array{0, 6, 12, 18, 24})) << "Did not receive the correct timing tags with the correct BP indices";

        expect(std::ranges::equal(extractSamplePattern(sink._samples), std::vector<int>{1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2})) << "expected almost 4 iterations of the pattern. the first sample is dropped, because it has less than 4000 samples";

        if (verbose) {
            verboseUpdateMessages(sink);
        }
    };

    timingHardware() / "test_events_only"_test = [] {
        using namespace gr;
        using namespace gr::testing;

        // publish timing events from a separate forked process because saftlib does not like us to spawn multiple threads
        const bool verbose = false;
        Graph      testGraph;
        auto&      timingSrc = testGraph.emplaceBlock<gr::timing::TimingSource>({
            {"sample_rate", 0.0f},                                                                                                //
            {"event_actions", std::vector<std::string>({"SIS100_RING:CMD_BP_START:BEAM-IN=1:BPC-START=0:0->IO1(400,on,8000,off)", //
                                       "301:256->IO1(100,on,110,off,140,on,150,off)",                                                  //
                                       "SIS100_RING:CMD_BP_START->PUBLISH()"})},                                                       //
            {"io_events", true},                                                                                                  //
            {"verbose_console", verbose}                                                                                          //
        });
        auto&      sink      = testGraph.emplaceBlock<TagSink<uint8_t, ProcessFunction::USE_PROCESS_ONE>>({{"name", "TagSink"}, {"verbose_console", verbose}});

        expect(testGraph.connect<"out", "in">(timingSrc, sink).has_value());

        scheduler::Simple<gr::scheduler::ExecutionPolicy::multiThreaded> sched{};
        std::ignore = sched.exchange(std::move(testGraph));
        std::print("starting flowgraph\n");
        expect(sched.changeStateTo(gr::lifecycle::State::INITIALISED).has_value());
        auto res = sched.changeStateTo(gr::lifecycle::State::RUNNING);
        if (!res && verbose) {
            std::print("failed to start: {}\n", res.error());
        }
        expect(res.has_value());

        std::thread testEventDispatcherThread = dispatchSimulatedTiming();
        std::this_thread::sleep_for(10s);
        expect(sched.changeStateTo(gr::lifecycle::State::REQUESTED_STOP).has_value());
        std::this_thread::sleep_for(500ms);
        std::print("stopped flowgraph\n");

        testEventDispatcherThread.join();

        expect(eq(sink._samples.size(), sink._tags.size())) << "For sample_rate=0.0f the number of samples and tags should be identical";
        expect(approx(sink._tags.size(), 60UZ, 10UZ)) << "Expected approximately 60 tags";
        expect(std::ranges::equal(extractBPIDsFromTags(sink._tags), std::array{0, 6, 12, 18, 24})) << "Did not receive the correct timing tags with the correct BP indices";
        std::size_t nIO = 0;
        for (const auto& [sample, tag] : std::views::zip(sink._samples, sink._tags)) {
            if (tag.map.contains(tag::kTriggerMetaInfo)) {
                auto metaMap = tag.map.get_if<gr::property_map>(tag::kTriggerMetaInfo);
                if (metaMap && metaMap->contains("IO-NAME") && (metaMap->find_value("IO-NAME") == "IO2" || metaMap->find_value("IO-NAME") == "IO3")) {
                    ++nIO;
                }
            }
        }
        expect(approx(nIO, 24UZ, 2UZ)) << "Wrong number of IO tags";

        std::size_t nEventIO = 0;
        for (const auto& [sample, tag] : std::views::zip(sink._samples, sink._tags)) {
            if (tag.map.contains(tag::kTriggerMetaInfo)) {
                auto metaMap = tag.map.get_if<property_map>(tag::kTriggerMetaInfo);
                if (metaMap && metaMap->contains("IO-NAME") && metaMap->find_value("IO-NAME") == "IO1") {
                    ++nEventIO;
                }
            }
        }
        expect(approx(nEventIO, 30UZ, 2UZ)) << "Wrong number of event triggered IO tags";

        if (verbose) {
            verboseUpdateMessages(sink);
        }
    };
};

} // namespace fair::timing::test

int main() { return boost::ut::cfg<>.run({.report_errors = true}) ? 1 : 0; }
