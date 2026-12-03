#include <boost/ut.hpp>

#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/basic/ClockSource.hpp>
#include <gnuradio-4.0/testing/TagMonitors.hpp>

#include "PicoscopeTestHelper.hpp"

#include <fair/picoscope/Picoscope.hpp>
#include <fair/picoscope/Picoscope3000a.hpp>
#include <fair/picoscope/Picoscope4000a.hpp>
#include <fair/picoscope/Picoscope5000a.hpp>
#include <fair/picoscope/Picoscope6000.hpp>
#include <fair/picoscope/PicoscopeSignalGenerator.hpp>

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>

using namespace std::string_literals;

// Workaround for compile-time bottleneck in vir-simd, as evaluating struct_size for uncertain datasets is very expensive to compile and
// not used in the picoscope block with its processBulk function anyway.
// The block logic still checks if the block provides a simdized processOne and has to evaluate the simd size for all ports for that.
namespace vir::detail {
template<>
constexpr size_t struct_size<gr::DataSet<gr::UncertainValue<float>>, 0, sizeof(gr::DataSet<gr::UncertainValue<float>>) * CHAR_BIT, 8>() {
    // static_assert(false); // uncomment here to see in the compiler errors where the simd computations are triggered
    return 0UZ;
}
} // namespace vir::detail

namespace fair::picoscope::test {

template<typename T>
using BulkTagSink = gr::testing::TagSink<T, gr::testing::ProcessFunction::USE_PROCESS_BULK>;

constexpr std::size_t kMinPicoBufferSize = 65536UZ; // this is needed because otherwise even streaming buffers for UncertainValue will only get 4k buffer entries

/// asks whether to run `testcase`, one answer per line; once stdin is closed (unattended run), this and all later tests run,
/// and so do all under ctest (`QA_PICOSCOPE_RUN_ALL`): it passes its own stdin through, a terminal or an open pipe
bool promptForTestCase(std::string_view testcase) {
    std::println("{}", testcase);
    static bool runAll  = std::getenv("QA_PICOSCOPE_RUN_ALL") != nullptr;
    static bool runNone = false;
    if (runAll || runNone) {
        return runAll;
    }
    std::print("Do you want to run this test? [Y]es, [s]kip, [a]ll, [n]one: ");
    std::fflush(stdout);
    std::string answer;
    while (std::getline(std::cin, answer)) {
        if (answer.empty() || answer == "y" || answer == "Y") {
            return true;
        }
        if (answer == "s") {
            return false;
        }
        if (answer == "a") {
            runAll = true;
            return true;
        }
        if (answer == "n") {
            runNone = true;
            return false;
        }
        std::print("invalid choice '{}', valid choices: [Y]es, [s]kip, [a]ll, [n]one: ", answer);
        std::fflush(stdout);
    }
    std::println("stdin closed: running this and all following tests");
    runAll = true;
    return true;
}

template<gr::DataSetLike T, PicoscopeImplementationLike PicoscopeT>
void testRapidBlockBasic(std::size_t nCaptures, float sampleRate = 1234567.f, std::string triggerSource = "", bool testDigitalOutput = false) {
    using namespace boost::ut;
    using namespace gr;
    using namespace fair::picoscope;

    if (!promptForTestCase(std::format("testRapidBlockBasic(n={}) - {} - {}", nCaptures, gr::meta::type_name<T>(), gr::meta::type_name<PicoscopeT>()))) {
        return;
    }

    constexpr gr::Size_t kPreSamples   = 33;
    constexpr gr::Size_t kPostSamples  = 1000;
    constexpr gr::Size_t kTotalSamples = kPreSamples + kPostSamples;

    bool           digitalPortInvertOutput  = false;
    const bool     digitalPortUseExactValue = true;
    const uint16_t digitalPortExactValue    = 8; // 2^n, n = connected port index (assuming that only one port is connected)

    Graph        flowGraph;
    property_map params = {
        {"sample_rate", sampleRate},
        {"pre_samples", kPreSamples},
        {"post_samples", kPostSamples},
        {"n_captures", nCaptures},
        {"auto_arm", true},
        {"trigger_once", true},
        {"channel_ids", std::vector<std::string>{"A"}},
        {"channel_ranges", std::vector<float>{5.f}},
        {"trigger_threshold", 0.0f},
        {"channel_couplings", std::vector<std::string>{"AC"}},
        {"digital_port_enable", testDigitalOutput},
        {"digital_port_invert_output", digitalPortInvertOutput},
    };
    if (!triggerSource.empty()) {
        params.insert_or_assign("trigger_source", triggerSource);
    }
    auto& ps    = flowGraph.emplaceBlock<Picoscope<T, PicoscopeT>>(params);
    auto& sinkA = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", true}, {"log_tags", false}});
    auto& sinkB = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", true}, {"log_tags", false}});
    auto& sinkC = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
    auto& sinkD = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});

    expect(flowGraph.connect<"out#0", "in">(ps, sinkA).has_value());
    expect(flowGraph.connect<"out#1", "in">(ps, sinkB).has_value());
    expect(flowGraph.connect<"out#2", "in">(ps, sinkC).has_value());
    expect(flowGraph.connect<"out#3", "in">(ps, sinkD).has_value());

    auto& sinkDigital = flowGraph.emplaceBlock<BulkTagSink<gr::DataSet<uint16_t>>>({{"log_samples", true}, {"log_tags", false}});
    expect(flowGraph.connect<"digitalOut", "in">(ps, sinkDigital).has_value());

    if constexpr (std::is_same_v<Picoscope4000a, PicoscopeT>) {
        auto& sinkE = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
        auto& sinkF = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
        auto& sinkG = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
        auto& sinkH = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});

        expect(flowGraph.connect<"out#4", "in">(ps, sinkE).has_value());
        expect(flowGraph.connect<"out#5", "in">(ps, sinkF).has_value());
        expect(flowGraph.connect<"out#6", "in">(ps, sinkG).has_value());
        expect(flowGraph.connect<"out#7", "in">(ps, sinkH).has_value());
    }

    scheduler::Simple sched{};
    std::ignore = sched.exchange(std::move(flowGraph));
    expect(sched.runAndWait().has_value());

    expect(eq(sinkA._nSamplesProduced, nCaptures)); // number of DataSets
    expect(eq(sinkA._samples.size(), nCaptures));   // number of DataSets
    if (sinkA._samples.size() >= nCaptures) {
        for (std::size_t iC = 0; iC < sinkA._samples.size(); iC++) {
            const T& ds = sinkA._samples[iC];
            expect(eq(ds.signal_values.size(), kTotalSamples));

            // check axis_values (time axis)
            expect(eq(ds.axis_values.size(), 1UZ));
            if (ds.axis_values.size() >= 1) {
                expect(eq(ds.axis_values[0].size(), kTotalSamples));
                if (ds.axis_values[0].size() == kTotalSamples) {
                    expect(std::ranges::is_sorted(ds.axis_values[0]));
                    const float tolerance = 0.0005f;
                    if constexpr (std::is_same_v<typename T::value_type, float> || std::is_same_v<typename T::value_type, gr::UncertainValue<float>>) {
                        expect(approx(ds.axis_values[0][0], -static_cast<float>(kPreSamples) / sampleRate, tolerance));
                        expect(approx(ds.axis_values[0][kPreSamples], 0.f, tolerance));
                        expect(approx(ds.axis_values[0].back(), static_cast<float>(kPostSamples) / sampleRate, tolerance));
                    } else if constexpr (std::is_same_v<typename T::value_type, std::int16_t>) {
                        expect(eq(ds.axis_values[0][0], static_cast<std::int16_t>(-kPreSamples)));
                        expect(eq(ds.axis_values[0].back(), static_cast<std::int16_t>(kPostSamples - 1)));
                    }
                }
            }
        }
    }

    expect(eq(sinkB._nSamplesProduced, 0UZ)) << "out#1 is beyond channel_ids: it publishes nothing";

    const bool digitalAcquired = TPSImpl::kNDigitalChannels > 0 && (testDigitalOutput || fair::picoscope::detail::isDigitalTrigger(triggerSource));
    if (!digitalAcquired) {
        expect(eq(sinkDigital._nSamplesProduced, 0UZ)) << "digital inputs not acquired: digitalOut publishes nothing";
    } else {
        expect(eq(sinkDigital._nSamplesProduced, nCaptures)); // number of DataSets
        expect(eq(sinkDigital._samples.size(), nCaptures));   // number of DataSets
        if (sinkDigital._samples.size() >= nCaptures) {
            for (auto& sample : sinkDigital._samples) {
                expect(eq(sample.signal_values.size(), kTotalSamples));

                // Digital output testing relies on the actual test setup.
                // We assume that we have only one input and the input signal is a `square wave` (Ampl = 1 V, offset = 1 V) at 1 kHz, generated using picoscope's function generator.
                // With a sample rate near 10 kHz, the occurrence of zeros and non-zeros should be roughly equal.
                if (testDigitalOutput) {
                    const auto countZeros    = std::ranges::count(sample.signal_values, 0);
                    const auto countNonZeros = (digitalPortUseExactValue) ? std::ranges::count(sample.signal_values, digitalPortExactValue) : std::ranges::count_if(sample.signal_values, [](int x) { return x != 0; });
                    const bool isEqual       = static_cast<double>(std::abs(countZeros - countNonZeros)) / static_cast<double>(countNonZeros) < 0.05;
                    std::println("Digital output rapid block testing countZeros:{}, countNonZeros:{}, isEqual:{}", countZeros, countNonZeros, isEqual);
                    expect(isEqual);
                }
            }
        }
    }
}

template<typename T, PicoscopeImplementationLike PicoscopeT>
void testStreamingBasics(float sampleRate = 83000.f, bool testDigitalOutput = false) {
    using namespace std::chrono;
    using namespace std::chrono_literals;
    using namespace boost::ut;
    using namespace gr;
    using namespace fair::picoscope;
    Graph flowGraph;

    if (!promptForTestCase(std::format("testStreamingBasics - {} - {}", gr::meta::type_name<T>(), gr::meta::type_name<PicoscopeT>()))) {
        return;
    }

    constexpr auto kTestDuration = 15s;

    bool           digitalPortInvertOutput  = false;
    const bool     digitalPortUseExactValue = true;
    const uint16_t digitalPortExactValue    = 8; // 2^n, n = connected port index (assuming that only one port is connected)

    auto& ps = flowGraph.emplaceBlock<Picoscope<T, PicoscopeT>>({
        {"sample_rate", sampleRate},
        {"auto_arm", true},
        {"channel_ids", std::vector<std::string>{"A"}},
        {"signal_names", std::vector<std::string>{"Test signal"}},
        {"signal_units", std::vector<std::string>{"Test unit"}},
        {"channel_ranges", std::vector<float>{5.f}},
        {"channel_couplings", std::vector<std::string>{"AC"}},
        {"digital_port_enable", testDigitalOutput},
        {"digital_port_invert_output", digitalPortInvertOutput},
    });

    auto& tagMonitor = flowGraph.emplaceBlock<testing::TagMonitor<T, testing::ProcessFunction::USE_PROCESS_BULK>>({{"log_samples", false}, {"log_tags", true}});
    auto& sinkA      = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
    auto& sinkB      = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
    auto& sinkC      = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
    auto& sinkD      = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});

    expect(flowGraph.connect<"out#0", "in">(ps, tagMonitor, gr::EdgeParameters{.minBufferSize = kMinPicoBufferSize}).has_value());
    expect(flowGraph.connect<"out", "in">(tagMonitor, sinkA, gr::EdgeParameters{.minBufferSize = kMinPicoBufferSize}).has_value());
    expect(flowGraph.connect<"out#1", "in">(ps, sinkB, gr::EdgeParameters{.minBufferSize = kMinPicoBufferSize}).has_value());
    expect(flowGraph.connect<"out#2", "in">(ps, sinkC, gr::EdgeParameters{.minBufferSize = kMinPicoBufferSize}).has_value());
    expect(flowGraph.connect<"out#3", "in">(ps, sinkD, gr::EdgeParameters{.minBufferSize = kMinPicoBufferSize}).has_value());

    auto& sinkDigital = flowGraph.emplaceBlock<BulkTagSink<uint16_t>>({{"log_samples", testDigitalOutput}, {"log_tags", false}});
    expect(flowGraph.connect<"digitalOut", "in">(ps, sinkDigital, gr::EdgeParameters{.minBufferSize = kMinPicoBufferSize}).has_value());

    if constexpr (std::is_same_v<Picoscope4000a, PicoscopeT>) {
        auto& sinkE = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
        auto& sinkF = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
        auto& sinkG = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
        auto& sinkH = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});

        expect(flowGraph.connect<"out#4", "in">(ps, sinkE, gr::EdgeParameters{.minBufferSize = kMinPicoBufferSize}).has_value());
        expect(flowGraph.connect<"out#5", "in">(ps, sinkF, gr::EdgeParameters{.minBufferSize = kMinPicoBufferSize}).has_value());
        expect(flowGraph.connect<"out#6", "in">(ps, sinkG, gr::EdgeParameters{.minBufferSize = kMinPicoBufferSize}).has_value());
        expect(flowGraph.connect<"out#7", "in">(ps, sinkH, gr::EdgeParameters{.minBufferSize = kMinPicoBufferSize}).has_value());
    }

    // Explicitly start the picoscope because it takes quite some time
    // expect(nothrow([&ps] { ps.start(); }));

    scheduler::Simple<scheduler::ExecutionPolicy::multiThreaded> sched{};
    std::ignore = sched.exchange(std::move(flowGraph));
    expect(sched.changeStateTo(lifecycle::State::INITIALISED).has_value());
    expect(sched.changeStateTo(lifecycle::State::RUNNING).has_value());
    std::this_thread::sleep_for(kTestDuration);
    const auto lifestateChangeResult = sched.changeStateTo(lifecycle::State::REQUESTED_STOP);
    expect(lifestateChangeResult.has_value()) << [&lifestateChangeResult]() { return std::format("failed to set REQUESTED_STOP: {} at {}", lifestateChangeResult.error().message, lifestateChangeResult.error().sourceLocation); };

    const auto measuredRate = static_cast<double>(sinkA._nSamplesProduced) / duration<double>(kTestDuration).count();
    std::println("Produced in worker: {}", ps._nSamplesPublished);
    std::println("Configured rate: {}, Measured rate: {} ({:.2f}%), Duration: {} ms", sampleRate, static_cast<std::size_t>(measuredRate), measuredRate / static_cast<double>(sampleRate) * 100., duration_cast<milliseconds>(kTestDuration).count());
    std::println("Total samples: {}", sinkA._nSamplesProduced);
    std::println("Total tags: {}", tagMonitor._tags.size());
    for (auto& [i, map] : tagMonitor._tags) {
        std::println("  - {:4}: {}", i, map);
    }

    expect(ge(sinkA._nSamplesProduced, static_cast<std::size_t>(sampleRate)));
    expect(le(sinkA._nSamplesProduced, static_cast<std::size_t>(15.0f * sampleRate))); // at most the test's 15 s
    if (TPSImpl::kNDigitalChannels > 0 && testDigitalOutput) {
        expect(le(sinkA._nSamplesProduced, sinkDigital._nSamplesProduced));
    } else {
        expect(eq(sinkDigital._nSamplesProduced, 0UZ)) << "digital inputs not acquired: digitalOut publishes nothing";
    }
    expect(ge(tagMonitor._tags.size(), 1UZ));
    if (tagMonitor._tags.size() == 1UZ) {
        const auto& tag = tagMonitor._tags[0];
        expect(eq(tag.index, 0UZ));
        expect(approx(tag.map.template value_or<float>(tag::kSampleRate, INFINITY), sampleRate, sampleRate * 1e-3f)) << "the device's actual rate, within a timebase step of the requested one";
        expect(eq(tag.map.template value_or<std::string>(tag::kSignalName, std::string{}), "Test signal"s));
        if constexpr (std::is_same_v<T, std::int16_t>) { // raw counts: the device's full scale, in counts
            const float maxCount = tag.map.template value_or<float>(tag::kSignalMax, INFINITY);
            expect(eq(tag.map.template value_or<std::string>(tag::kSignalUnit, std::string{}), "counts"s));
            expect(maxCount == 32767.f || maxCount == 32512.f) << std::format("full scale {}", maxCount);
            expect(eq(tag.map.template value_or<float>(tag::kSignalMin, INFINITY), -maxCount));
        } else { // ±5 V range, no offsets: the input range
            expect(eq(tag.map.template value_or<std::string>(tag::kSignalUnit, std::string{}), "Test unit"s));
            expect(eq(tag.map.template value_or<float>(tag::kSignalMin, INFINITY), -5.f));
            expect(eq(tag.map.template value_or<float>(tag::kSignalMax, INFINITY), 5.f));
        }
    }

    // Digital output testing relies on the actual test setup.
    // We assume that we have only one input. The input signal is a `square wave` (Ampl = 1 V, offset = 1 V) at 1 kHz, generated using picoscope's function generator.
    // With a sample rate near 10 kHz, the occurrence of zeros and non-zeros should be roughly equal.
    if (testDigitalOutput) {
        const auto countZeros    = std::ranges::count(sinkDigital._samples, 0);
        const auto countNonZeros = (digitalPortUseExactValue) ? std::ranges::count(sinkDigital._samples, digitalPortExactValue) : std::ranges::count_if(sinkDigital._samples, [](int x) { return x != 0; });
        const bool isEqual       = static_cast<double>(std::abs(countZeros - countNonZeros)) / static_cast<double>(countNonZeros) < 0.05;
        std::println("Digital output streaming testing countZeros:{}, countNonZeros:{}, isEqual:{}", countZeros, countNonZeros, isEqual);
        expect(isEqual);
    }
}

const boost::ut::suite PicoscopeTests = [] {
    using namespace boost::ut;
    using namespace gr;
    using namespace fair::picoscope;

    //"open and close"_test = []<PicoscopeImplementationLike PicoscopeT> {
    //    //if (!promptForTestCase(std::format("open and close: {}", gr::meta::type_name<PicoscopeT>()))) { return; }
    //    Graph flowGraph;
    //    auto& ps = flowGraph.emplaceBlock<Picoscope<DataSet<float>, PicoscopeT>>();

    //    // this takes time, so we do it a few times only
    //    for (auto i = 0; i < 3; i++) {
    //        expect(nothrow([&ps] { ps.initialize(); }));
    //        // expect(neq(ps.driverVersion(), std::string()));
    //        // expect(neq(ps.hardwareVersion(), std::string()));
    //        expect(nothrow([&ps] { ps.stop(); })) << "doesn't throw";
    //    }
    //} | PicoscopeTypes{};

    forEachPicoscope("streaming basics", []<PicoscopeImplementationLike TPSImpl> {
        testStreamingBasics<int16_t, TPSImpl>();
        testStreamingBasics<float, TPSImpl>();
        testStreamingBasics<gr::UncertainValue<float>, TPSImpl>();
    });

    forEachPicoscope("rapid block basics", []<PicoscopeImplementationLike TPSImpl> {
        testRapidBlockBasic<gr::DataSet<int16_t>, TPSImpl>(1);
        testRapidBlockBasic<gr::DataSet<float>, TPSImpl>(1);
        testRapidBlockBasic<gr::DataSet<gr::UncertainValue<float>>, TPSImpl>(1);

        // static_assert(vir::detail::struct_size<gr::DataSet<gr::UncertainValue<float>>> == 0);
    });

    forEachPicoscope("rapid block digital port trigger", []<PicoscopeImplementationLike TPSImpl> {
        if constexpr (TPSImpl::kNDigitalChannels == 0UZ) {
            return;
        }
        // TODO: Skipped because it requires proper configuration and Timing card. Skipping does not work for parameterized tests: https://github.com/boost-ext/ut/issues/555
        // This requires proper setup, for example, using `test-timing` to generate external timing events,
        // configuring the timing receiver to output pulses on IO1(2,3) for each event,
        // and connecting it to a digital input defined in `trigger_source`.
        // Implementing timing event generation directly in the test, similar to `qa_PicoscopeTiming`.
        testRapidBlockBasic<gr::DataSet<int16_t>, TPSImpl>(1, 1234567.f, "DI4", false);
    });

    // todo: needs testing with hardware setup
    //    "streaming digital output"_test = []<PicoscopeImplementationLike PicoscopeT> { testStreamingBasics<float, PicoscopeT>(4000, true); } | picoscopeTypes{};

    // todo: needs testing with hardware setup
    //    "rapid block digital output"_test = []<PicoscopeImplementationLike PicoscopeT> { testRapidBlockBasic<gr::DataSet<float>, PicoscopeT>(1, 4000, "", true); } | picoscopeTypes{};

    forEachPicoscope("rapid block multiple captures", []<PicoscopeImplementationLike TPSImpl> { testRapidBlockBasic<DataSet<float>, TPSImpl>(3); });

    forEachPicoscope("rapid block 3 channels", []<PicoscopeImplementationLike TPSImpl> {
        if (!promptForTestCase(std::format("rapid block 3 channels: {}", gr::meta::type_name<TPSImpl>()))) {
            return;
        }
        constexpr gr::Size_t kPreSamples   = 33;
        constexpr gr::Size_t kPostSamples  = 1000;
        constexpr gr::Size_t kNCaptures    = 5;
        constexpr gr::Size_t kTotalSamples = kPreSamples + kPostSamples;
        using T                            = DataSet<float>;

        Graph flowGraph;
        auto& ps = flowGraph.emplaceBlock<Picoscope<T, PicoscopeT>>({
            {"sample_rate", 10000.f},
            {"pre_samples", kPreSamples},
            {"post_samples", kPostSamples},
            {"n_captures", kNCaptures},
            {"auto_arm", true},
            {"trigger_once", true},
            {"channel_ids", std::vector<std::string>{"A", "B", "C"}},
            {"channel_ranges", std::vector<float>{{5.f, 5.f, 5.f}}},
            {"channel_couplings", std::vector<std::string>{"AC", "AC", "AC"}},
        });

        auto& sinkA = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", true}, {"log_tags", false}});
        auto& sinkB = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", true}, {"log_tags", false}});
        auto& sinkC = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", true}, {"log_tags", false}});
        auto& sinkD = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", true}, {"log_tags", false}});

        expect(flowGraph.connect<"out#0", "in">(ps, sinkA).has_value());
        expect(flowGraph.connect<"out#1", "in">(ps, sinkB).has_value());
        expect(flowGraph.connect<"out#2", "in">(ps, sinkC).has_value());
        expect(flowGraph.connect<"out#3", "in">(ps, sinkD).has_value());

        auto& sinkDigital = flowGraph.emplaceBlock<BulkTagSink<gr::DataSet<uint16_t>>>({{"log_samples", false}, {"log_tags", false}});
        expect(flowGraph.connect<"digitalOut", "in">(ps, sinkDigital).has_value());

        if constexpr (std::is_same_v<Picoscope4000a, PicoscopeT>) {
            auto& sinkE = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
            auto& sinkF = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
            auto& sinkG = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
            auto& sinkH = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});

            expect(flowGraph.connect<"out#4", "in">(ps, sinkE).has_value());
            expect(flowGraph.connect<"out#5", "in">(ps, sinkF).has_value());
            expect(flowGraph.connect<"out#6", "in">(ps, sinkG).has_value());
            expect(flowGraph.connect<"out#7", "in">(ps, sinkH).has_value());
        }

        scheduler::Simple sched{};
        std::ignore = sched.exchange(std::move(flowGraph));
        expect(sched.runAndWait().has_value());

        expect(eq(sinkA._nSamplesProduced, kNCaptures));
        expect(eq(sinkB._nSamplesProduced, kNCaptures));
        expect(eq(sinkC._nSamplesProduced, kNCaptures));
        expect(eq(sinkD._nSamplesProduced, 0UZ)) << "out#3 is beyond channel_ids: it publishes nothing";

        const bool allSameSize = sinkA._samples.size() == sinkB._samples.size() && sinkB._samples.size() == sinkC._samples.size();
        expect(allSameSize);

        if (allSameSize && sinkA._samples.size() >= kNCaptures) {
            for (std::size_t iC = 0; iC < sinkA._samples.size(); iC++) {
                expect(eq(sinkA._samples[iC].signal_values.size(), kTotalSamples));
                expect(eq(sinkB._samples[iC].signal_values.size(), kTotalSamples));
                expect(eq(sinkC._samples[iC].signal_values.size(), kTotalSamples));
            }
        }
    });

    // the bench wires the signal generator's output to channel A: the acquisition block reads back what the generator block sets
    const auto awgLoopback = []<PicoscopeImplementationLike TPSImpl>(std::string_view name, gr::property_map generatorSettings, std::vector<float> arbitrary, auto check) {
        if (!promptForTestCase(std::format("{} (signal generator wired to A): {}", name, gr::meta::type_name<TPSImpl>()))) {
            return;
        }
        Graph flowGraph;
        auto& ps        = flowGraph.emplaceBlock<Picoscope<float, TPSImpl>>({{"sample_rate", 100'000.f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        auto& sinkA     = flowGraph.emplaceBlock<BulkTagSink<float>>({{"log_samples", true}, {"log_tags", false}});
        auto& generator = flowGraph.emplaceBlock<PicoscopeSignalGenerator<TPSImpl>>(std::move(generatorSettings));
        expect(flowGraph.connect<"out#0", "in">(ps, sinkA, gr::EdgeParameters{.minBufferSize = 1UZ << 18}).has_value()) << fatal;
        if (!arbitrary.empty()) {
            auto& source = flowGraph.emplaceBlock<WaveformSource>({{"waveform", std::move(arbitrary)}});
            expect(flowGraph.connect<"out", "in">(source, generator).has_value()) << fatal;
        }
        ReleasedEvent* event = nullptr; // fired once the unit is open, so the generator is ready for it
        if (generator.trigger_filter.value.size() > 0UZ) {
            event = std::addressof(flowGraph.emplaceBlock<ReleasedEvent>({{"event_name", generator.trigger_filter.value}}));
            expect(flowGraph.connect<"out", "timingIn">(*event, generator).has_value()) << fatal;
        }
        scheduler::Simple<scheduler::ExecutionPolicy::multiThreaded> sched{};
        std::ignore                = sched.exchange(std::move(flowGraph));
        sched.house_keeping_policy = gr::HouseKeepPolicy::Light;
        expect(sched.changeStateTo(lifecycle::State::INITIALISED).has_value()) << fatal;
        expect(sched.changeStateTo(lifecycle::State::RUNNING).has_value()) << fatal;
        expect(awaitCondition(std::chrono::seconds(20), [&] { return sinkA._nSamplesProduced >= 10'000UZ; })) << "no samples" << fatal; // the open takes seconds
        if (event != nullptr) {
            event->_released = true;
        }
        expect(awaitCondition(std::chrono::seconds(5), [&] { return sinkA._nSamplesProduced >= 200'000UZ; })) << "the stream stalled" << fatal;
        expect(sched.changeStateTo(lifecycle::State::REQUESTED_STOP).has_value()) << fatal;
        expect(awaitCondition(std::chrono::seconds(5), [&] { return sched.state() == lifecycle::State::STOPPED; })) << fatal;
        check(std::span<const float>(sinkA._samples));
    };

    forEachPicoscope("signal generator: built-in sine", [&]<PicoscopeImplementationLike TPSImpl> {
        awgLoopback.template operator()<TPSImpl>("signal generator: built-in sine", {{"signal_type", std::string{"Sine"}}, {"frequency", 1000.0}, {"amplitude", 1.f}}, {}, [](std::span<const float> samples) {
            const auto  last  = samples.last(50'000UZ); // 0.5 s at 100 kS/s, long after the generator was set
            std::size_t rises = 0UZ;
            for (std::size_t i = 1UZ; i < last.size(); ++i) {
                rises += last[i - 1UZ] < 0.f && last[i] >= 0.f ? 1UZ : 0UZ;
            }
            expect(approx(rises, 500UZ, 5UZ)) << "1 kHz: 500 periods in 0.5 s";
            expect(approx(std::ranges::max(last), 1.f, 0.05f) && approx(std::ranges::min(last), -1.f, 0.05f)) << std::format("1 V peak: {} … {} V", std::ranges::min(last), std::ranges::max(last));
        });
    });

    forEachPicoscope("signal generator: arbitrary waveform", [&]<PicoscopeImplementationLike TPSImpl> {
        const auto           ramp = std::views::iota(0, 1000) | std::views::transform([](int i) { return static_cast<float>(i) / 999.f; }) | std::ranges::to<std::vector>(); // 0 … 1
        awgLoopback.template operator()<TPSImpl>("signal generator: arbitrary waveform", {{"signal_type", std::string{"Arbitrary"}}, {"frequency", 100.0}, {"amplitude", 2.f}, {"offset", -1.f}}, ramp, [](std::span<const float> samples) {
            const auto  last   = samples.last(50'000UZ);
            std::size_t resets = 0UZ;
            for (std::size_t i = 1UZ; i < last.size(); ++i) {
                resets += last[i] < last[i - 1UZ] - 1.f ? 1UZ : 0UZ;
            }
            expect(approx(resets, 50UZ, 2UZ)) << "the ramp restarts 100 times per second";
            expect(approx(std::ranges::max(last), 1.f, 0.05f) && approx(std::ranges::min(last), -1.f, 0.05f)) << std::format("2 · ramp − 1: {} … {} V", std::ranges::min(last), std::ranges::max(last));
        });
    });

    forEachPicoscope("signal generator: burst per timing tag", [&]<PicoscopeImplementationLike TPSImpl> {
        awgLoopback.template operator()<TPSImpl>("signal generator: burst per timing tag", {{"signal_type", std::string{"Square"}}, {"frequency", 1000.0}, {"amplitude", 1.f}, {"trigger_filter", std::string{"EVT"}}, {"burst_periods", gr::Size_t{5}}}, {}, [](std::span<const float> samples) {
            std::vector<std::size_t> rises; // between bursts the generator holds the waveform's end value (4824A: the square's low level)
            for (std::size_t i = 1UZ; i < samples.size(); ++i) {
                if (samples[i - 1UZ] < 0.f && samples[i] >= 0.f) {
                    rises.push_back(i);
                }
            }
            expect(eq(rises.size(), 5UZ) >> fatal) << std::format("5 periods from the one tag; rising zero crossings at {}", rises | std::views::take(8));
            expect(approx(rises.back() - rises.front(), 400UZ, 4UZ)) << "1 kHz: 100 samples apart at 100 kS/s";
        });
    });

    forEachPicoscope("rapid block continuous", []<PicoscopeImplementationLike TPSImpl> {
        if (!promptForTestCase(std::format("rapid block continuous: {}", gr::meta::type_name<TPSImpl>()))) {
            return;
        }
        using namespace std::chrono_literals;

        using T = DataSet<float>;

        constexpr float      kSampleRate   = 1000.f;
        constexpr gr::Size_t kPostSamples  = 100;
        constexpr gr::Size_t kPreSamples   = 15;
        constexpr gr::Size_t kTotalSamples = kPostSamples + kPreSamples;
        constexpr auto       kTestDuration = 13s;

        constexpr float kTimePerDataset   = static_cast<float>(kTotalSamples) / kSampleRate;
        constexpr float kTestDurationSecs = std::chrono::duration<float>(kTestDuration).count();
        const auto      expectedDatasets  = static_cast<size_t>(std::floor(kTestDurationSecs / kTimePerDataset));

        Graph flowGraph;
        auto& ps = flowGraph.emplaceBlock<Picoscope<T, PicoscopeT>>({
            {"sample_rate", kSampleRate},
            {"pre_samples", kPreSamples},
            {"post_samples", kPostSamples},
            {"n_captures", gr::Size_t{1}},
            {"auto_arm", true},
            {"channel_ids", std::vector<std::string>{"A"}},
            {"channel_ranges", std::vector<float>{5.f}},
            {"channel_couplings", std::vector<std::string>{"AC"}},
        });

        auto& sinkA = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", true}, {"log_tags", false}});
        auto& sinkB = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
        auto& sinkC = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
        auto& sinkD = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});

        expect(flowGraph.connect<"out#0", "in">(ps, sinkA).has_value());
        expect(flowGraph.connect<"out#1", "in">(ps, sinkB).has_value());
        expect(flowGraph.connect<"out#2", "in">(ps, sinkC).has_value());
        expect(flowGraph.connect<"out#3", "in">(ps, sinkD).has_value());

        auto& sinkDigital = flowGraph.emplaceBlock<BulkTagSink<gr::DataSet<uint16_t>>>({{"log_samples", false}, {"log_tags", false}});
        expect(flowGraph.connect<"digitalOut", "in">(ps, sinkDigital).has_value());

        if constexpr (std::is_same_v<Picoscope4000a, PicoscopeT>) {
            auto& sinkE = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
            auto& sinkF = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
            auto& sinkG = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
            auto& sinkH = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});

            expect(flowGraph.connect<"out#4", "in">(ps, sinkE).has_value());
            expect(flowGraph.connect<"out#5", "in">(ps, sinkF).has_value());
            expect(flowGraph.connect<"out#6", "in">(ps, sinkG).has_value());
            expect(flowGraph.connect<"out#7", "in">(ps, sinkH).has_value());
        }

        // Explicitly start the picoscope block because it takes quite some time
        expect(nothrow([&ps] { ps.start(); }));
        scheduler::Simple<scheduler::ExecutionPolicy::multiThreaded> sched{};
        std::ignore = sched.exchange(std::move(flowGraph));
        expect(sched.changeStateTo(lifecycle::State::INITIALISED).has_value());
        expect(sched.changeStateTo(lifecycle::State::RUNNING).has_value());
        std::this_thread::sleep_for(kTestDuration);
        expect(sched.changeStateTo(lifecycle::State::REQUESTED_STOP).has_value());

        std::println("rapid block continuous: producedDatasets:{}, expectedDatasets: {}", sinkA._nSamplesProduced, expectedDatasets);
        expect(le(sinkA._nSamplesProduced, expectedDatasets)); // we can never get more datasets than if re-arming was instantaneous
        expect(ge(sinkA._nSamplesProduced, 2UZ));              // the time for rearming differs wildly between different models, make sure we get at least 2 captures

        for (auto& sample : sinkA._samples) {
            expect(eq(sample.signal_values.size(), kTotalSamples));
        }
    });

    "tagContainsTrigger"_test = [] {
        std::println("tagContainsTrigger");
        using namespace std::chrono_literals;
        using namespace gr::tag;

        const auto testCase = [](bool expectedResult, const std::string& triggerNameAndCtx, const std::string& tagTriggerName, const std::string& tagCtx, bool includeCtx) { //
            const auto tag = Tag(0, includeCtx ? property_map{{kTriggerName, tagTriggerName}, {kContext, tagCtx}}                                                            //
                                               : property_map{{kTriggerName, tagTriggerName}});
            const bool res = detail::tagContainsTrigger(tag.map, detail::createTriggerNameAndCtx(triggerNameAndCtx));
            expect(eq(expectedResult, res)) << std::format("triggerNameAndCtx:{}, tag.map:{}", triggerNameAndCtx, tag.map);
        };

        // both trigger_name and ctx are set
        testCase(true, "trigger1/ctx1", "trigger1", "ctx1", true);
        testCase(false, "trigger1/ctx1", "trigger2", "ctx1", true); // incorrect trigger_name
        testCase(false, "trigger1/ctx1", "trigger1", "ctx2", true); // incorrect ctx
        testCase(false, "trigger1/ctx1", "trigger1", "", true);     // empty ctx
        testCase(false, "trigger1/ctx1", "trigger1", "", false);    // no ctx key in tag.map

        // both trigger_name and empty ctx are set
        testCase(true, "trigger1/", "trigger1", "", true);
        testCase(false, "trigger1/", "trigger2", "", true);     // incorrect trigger_name
        testCase(false, "trigger1/", "trigger1", "ctx2", true); // incorrect ctx
        testCase(false, "trigger1/", "trigger1", "", false);    // no ctx key in tag.map

        // only trigger_name is set
        testCase(false, "trigger1", "trigger2", "ctx1", true); // incorrect trigger_name
        testCase(true, "trigger1", "trigger1", "ctx2", true);  // incorrect ctx
        testCase(true, "trigger1", "trigger1", "", true);      // empty ctx
        testCase(true, "trigger1", "trigger1", "", false);     // no ctx key in tag.map
    };

    forEachPicoscope("rapid block arm/disarm trigger", []<PicoscopeImplementationLike PicoscopeT> {
        if (!promptForTestCase(std::format("rapid block arm/disarm trigger: {}", gr::meta::type_name<PicoscopeT>()))) {
            return;
        }
        using namespace std::chrono_literals;
        using namespace gr::tag;

        using T = DataSet<float>;

        constexpr float      kSampleRate   = 1000.f;
        constexpr gr::Size_t kPostSamples  = 1000;
        constexpr gr::Size_t kPreSamples   = 5;
        constexpr gr::Size_t kTotalSamples = kPostSamples + kPreSamples;
        constexpr auto       kTestDuration = 12s;

        const auto createTriggerPropertyMap = [](const std::string& triggerName, const std::string& context, std::uint64_t time, float offset = 0.f) { //
            return property_map{{kTriggerName, triggerName}, {kTriggerTime, std::uint64_t{time}}, {kTriggerOffset, offset}, {kContext, context}};
        };

        Graph flowGraph;
        auto& clockSrc = flowGraph.emplaceBlock<gr::basic::ClockSource<std::uint8_t>>({{"sample_rate", kSampleRate}, {"chunk_size", gr::Size_t{1}}, {"n_samples_max", gr::Size_t{0}}, {"name", "ClockSource"}, {"verbose_console", true}});

        clockSrc.tags = {
            gr::basic::ClockSource<std::uint8_t>::ClockTag{.index = 1000, .map = createTriggerPropertyMap("CMD_BP_START", "FAIR.SELECTOR.C=1:S=1:P=1", static_cast<std::uint64_t>(1000))}, // OK
            gr::basic::ClockSource<std::uint8_t>::ClockTag{.index = 3000, .map = createTriggerPropertyMap("CMD_BP_START", "FAIR.SELECTOR.C=1:S=1:P=1", static_cast<std::uint64_t>(3000))}, // OK
            gr::basic::ClockSource<std::uint8_t>::ClockTag{.index = 3500, .map = createTriggerPropertyMap("CMD_BP_START", "FAIR.SELECTOR.C=1:S=1:P=1", static_cast<std::uint64_t>(3500))}, // This trigger will be ignored
            gr::basic::ClockSource<std::uint8_t>::ClockTag{.index = 3700, .map = createTriggerPropertyMap("CMD_BP_START", "FAIR.SELECTOR.C=1:S=1:P=1", static_cast<std::uint64_t>(3700))}, // This trigger will be ignored
            gr::basic::ClockSource<std::uint8_t>::ClockTag{.index = 5000, .map = createTriggerPropertyMap("CMD_BP_START", "FAIR.SELECTOR.C=1:S=1:P=1", static_cast<std::uint64_t>(5000))}, // This trigger will be disarmed
            gr::basic::ClockSource<std::uint8_t>::ClockTag{.index = 5500, .map = createTriggerPropertyMap("CMD_BP_STOP", "FAIR.SELECTOR.C=1:S=1:P=1", static_cast<std::uint64_t>(5500))},  // disarm trigger
            gr::basic::ClockSource<std::uint8_t>::ClockTag{.index = 6000, .map = createTriggerPropertyMap("CMD_BP_START", "FAIR.SELECTOR.C=1:S=1:P=1", static_cast<std::uint64_t>(6000))}, // OK
            gr::basic::ClockSource<std::uint8_t>::ClockTag{.index = 8000, .map = createTriggerPropertyMap("CMD_BP_START", "FAIR.SELECTOR.C=1:S=1:P=1", static_cast<std::uint64_t>(8000))}, // This trigger will be disarmed
            gr::basic::ClockSource<std::uint8_t>::ClockTag{.index = 8500, .map = createTriggerPropertyMap("CMD_BP_START", "FAIR.SELECTOR.C=1:S=1:P=1", static_cast<std::uint64_t>(8500))}, // This trigger will be ignored
            gr::basic::ClockSource<std::uint8_t>::ClockTag{.index = 8700, .map = createTriggerPropertyMap("CMD_BP_STOP", "FAIR.SELECTOR.C=1:S=1:P=1", static_cast<std::uint64_t>(8700))},  // disarm trigger
            gr::basic::ClockSource<std::uint8_t>::ClockTag{.index = 8800, .map = createTriggerPropertyMap("CMD_BP_START", "FAIR.SELECTOR.C=1:S=1:P=1", static_cast<std::uint64_t>(8800))}, // OK
        }; // disarm trigger

        auto& ps = flowGraph.emplaceBlock<Picoscope<T, PicoscopeT>>({
            {"sample_rate", kSampleRate},
            {"pre_samples", kPreSamples},
            {"post_samples", kPostSamples},
            {"trigger_arm", "CMD_BP_START/FAIR.SELECTOR.C=1:S=1:P=1"},
            {"trigger_disarm", "CMD_BP_STOP/FAIR.SELECTOR.C=1:S=1:P=1"},
            {"n_captures", gr::Size_t{1}},
            {"auto_arm", false},
            {"channel_ids", std::vector<std::string>{"A"}},
            {"channel_ranges", std::vector<float>{5.f}},
            {"channel_couplings", std::vector<std::string>{"AC"}},
        });

        auto& sinkA = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", true}, {"log_tags", false}});
        auto& sinkB = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
        auto& sinkC = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
        auto& sinkD = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});

        expect(flowGraph.connect<"out", "timingIn">(clockSrc, ps).has_value());
        expect(flowGraph.connect<"out#0", "in">(ps, sinkA).has_value());
        expect(flowGraph.connect<"out#1", "in">(ps, sinkB).has_value());
        expect(flowGraph.connect<"out#2", "in">(ps, sinkC).has_value());
        expect(flowGraph.connect<"out#3", "in">(ps, sinkD).has_value());

        auto& sinkDigital = flowGraph.emplaceBlock<BulkTagSink<gr::DataSet<uint16_t>>>({{"log_samples", false}, {"log_tags", false}});
        expect(flowGraph.connect<"digitalOut", "in">(ps, sinkDigital).has_value());

        if constexpr (std::is_same_v<Picoscope4000a, PicoscopeT>) {
            auto& sinkE = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
            auto& sinkF = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
            auto& sinkG = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
            auto& sinkH = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});

            expect(flowGraph.connect<"out#4", "in">(ps, sinkE).has_value());
            expect(flowGraph.connect<"out#5", "in">(ps, sinkF).has_value());
            expect(flowGraph.connect<"out#6", "in">(ps, sinkG).has_value());
            expect(flowGraph.connect<"out#7", "in">(ps, sinkH).has_value());
        }

        // Explicitly start the picoscope block because it takes quite some time
        expect(nothrow([&ps] { ps.start(); }));
        scheduler::Simple<scheduler::ExecutionPolicy::multiThreaded> sched{};
        std::ignore = sched.exchange(std::move(flowGraph));
        expect(sched.changeStateTo(lifecycle::State::INITIALISED).has_value());
        expect(sched.changeStateTo(lifecycle::State::RUNNING).has_value());
        std::this_thread::sleep_for(kTestDuration);
        expect(sched.changeStateTo(lifecycle::State::REQUESTED_STOP).has_value());

        expect(ge(sinkA._nSamplesProduced, 1UZ));
        for (auto& sample : sinkA._samples) {
            expect(eq(sample.signal_values.size(), kTotalSamples));
        }
    });

    forEachPicoscope("rapid partial captures", []<PicoscopeImplementationLike TPSImpl> {
        // This test verifies that if a capture is disarmed before the nCaptures triggers have been processed, we will get an update with all the
        // captures that have been captured before the dis-arm
        // For this the test arms the scope for 4500 samples at 1 kS/s, so for 4 seconds and requests 10 captures of 1005 samples => around 1 second each
        // The expected outcome is, that only the 4 updates occurring in the armed window will be published.
        if (!promptForTestCase(std::format("rapid partial captures: {}", std::string(gr::meta::type_name<PicoscopeT>())))) {
            return;
        }
        using namespace std::chrono_literals;
        using namespace gr::tag;

        using T = DataSet<float>;

        constexpr float      kSampleRate   = 1000.f;
        constexpr gr::Size_t kPostSamples  = 1000;
        constexpr gr::Size_t kPreSamples   = 5;
        constexpr gr::Size_t kTotalSamples = kPostSamples + kPreSamples;
        constexpr auto       kOpenTime     = 10s; // a 4824A takes about 5 s to open (asynchronously, after RUNNING): arm only after that
        constexpr auto       kTestDuration = kOpenTime + 12s;
        constexpr auto       kOpenSamples  = static_cast<std::uint64_t>(kSampleRate) * static_cast<std::uint64_t>(kOpenTime.count());
        constexpr gr::Size_t kNCaptures    = 10;

        const auto createTriggerPropertyMap = [](const std::string& triggerName, const std::string& context, std::uint64_t time, float offset = 0.f) { //
            return property_map{
                {kTriggerName, triggerName},
                {kTriggerTime, std::uint64_t{time}},
                {kTriggerOffset, offset},
                {kContext, context},
            };
        };

        Graph flowGraph;
        auto& clockSrc = flowGraph.emplaceBlock<gr::basic::ClockSource<std::uint8_t>>({
            {"sample_rate", kSampleRate},
            {"chunk_size", gr::Size_t{1}},
            {"n_samples_max", gr::Size_t{0}},
            {"name", "ClockSource"},
            {"verbose_console", true},
        });

        clockSrc.tags = {
            gr::basic::ClockSource<std::uint8_t>::ClockTag{.index = kOpenSamples + 1000, .map = createTriggerPropertyMap("CMD_BP_START", "FAIR.SELECTOR.C=1:S=1:P=1", kOpenSamples + 1000)}, //
            gr::basic::ClockSource<std::uint8_t>::ClockTag{.index = kOpenSamples + 6000, .map = createTriggerPropertyMap("CMD_BP_STOP", "FAIR.SELECTOR.C=1:S=1:P=1", kOpenSamples + 6000)},  // disarm trigger
        };

        auto& ps = flowGraph.emplaceBlock<Picoscope<T, PicoscopeT>>({
            {"sample_rate", kSampleRate},
            {"pre_samples", kPreSamples},
            {"post_samples", kPostSamples},
            {"trigger_arm", "CMD_BP_START/FAIR.SELECTOR.C=1:S=1:P=1"},
            {"trigger_disarm", "CMD_BP_STOP/FAIR.SELECTOR.C=1:S=1:P=1"},
            {"n_captures", kNCaptures},
            {"auto_arm", false},
            {"channel_ids", std::vector<std::string>{"A"}},
            {"channel_ranges", std::vector<float>{5.f}},
            {"channel_couplings", std::vector<std::string>{"AC"}},
        });

        auto& sinkA = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", true}, {"log_tags", false}});
        auto& sinkB = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
        auto& sinkC = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
        auto& sinkD = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});

        expect(flowGraph.connect<"out", "timingIn">(clockSrc, ps).has_value());
        expect(flowGraph.connect<"out#0", "in">(ps, sinkA).has_value());
        expect(flowGraph.connect<"out#1", "in">(ps, sinkB).has_value());
        expect(flowGraph.connect<"out#2", "in">(ps, sinkC).has_value());
        expect(flowGraph.connect<"out#3", "in">(ps, sinkD).has_value());

        auto& sinkDigital = flowGraph.emplaceBlock<BulkTagSink<gr::DataSet<uint16_t>>>({{"log_samples", false}, {"log_tags", false}});
        expect(flowGraph.connect<"digitalOut", "in">(ps, sinkDigital).has_value());

        if constexpr (std::is_same_v<Picoscope4000a, PicoscopeT>) {
            auto& sinkE = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
            auto& sinkF = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
            auto& sinkG = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});
            auto& sinkH = flowGraph.emplaceBlock<BulkTagSink<T>>({{"log_samples", false}, {"log_tags", false}});

            expect(flowGraph.connect<"out#4", "in">(ps, sinkE).has_value());
            expect(flowGraph.connect<"out#5", "in">(ps, sinkF).has_value());
            expect(flowGraph.connect<"out#6", "in">(ps, sinkG).has_value());
            expect(flowGraph.connect<"out#7", "in">(ps, sinkH).has_value());
        }

        // Explicitly start the picoscope block because it takes quite some time
        expect(nothrow([&ps] { ps.start(); }));
        scheduler::Simple<scheduler::ExecutionPolicy::multiThreaded> sched{};
        std::ignore = sched.exchange(std::move(flowGraph));
        gr::MsgPortOut toScheduler;
        expect(toScheduler.connect(sched.msgIn).has_value()) << fatal;
        expect(sched.changeStateTo(lifecycle::State::INITIALISED).has_value());
        expect(sched.changeStateTo(lifecycle::State::RUNNING).has_value());
        // gr::sendMessage<gr::message::Command::Set>(_toScheduler, sched.unique_name, gr::block::property::kLifeCycleState, {{"state", std::string(magic_enum::enum_name(gr::lifecycle::State::INITIALISED))}}, "test");
        // gr::sendMessage<gr::message::Command::Set>(_toScheduler, sched.unique_name, gr::block::property::kLifeCycleState, {{"state", std::string(magic_enum::enum_name(gr::lifecycle::State::RUNNING))}}, "test");
        std::this_thread::sleep_for(kTestDuration);
        std::println("stopping scheduler");
        gr::emit<gr::message::Command::Set>(toScheduler, {{"state", std::string(magic_enum::enum_name(gr::lifecycle::State::REQUESTED_STOP))}}, {.endpoint = gr::block::property::kLifeCycleState, .serviceName = sched.unique_name, .clientRequestID = "test"});
        std::println("stopped scheduler");

        expect(ge(sinkA._nSamplesProduced, 1UZ));
        for (auto& sample : sinkA._samples) {
            expect(eq(sample.signal_values.size(), kTotalSamples));
        }
    });
};

} // namespace fair::picoscope::test

int main() { return boost::ut::cfg<>.run({.report_errors = true}) ? 1 : 0; }
