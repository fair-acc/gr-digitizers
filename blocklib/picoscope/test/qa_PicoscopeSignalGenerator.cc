#include <boost/ut.hpp>

#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/Tensor.hpp>
#include <gnuradio-4.0/testing/TagMonitors.hpp>

#include <fair/picoscope/Picoscope.hpp>
#include <fair/picoscope/PicoscopeSignalGenerator.hpp>
#include <fair/picoscope/SimulatedPicoscope.hpp>

#include "PicoscopeTestHelper.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <functional>
#include <memory>
#include <ranges>
#include <span>
#include <string>
#include <vector>

/**
 * The signal generator block on the simulated PicoScope, whose bench wires the generator to A and H: an acquisition block on
 * the same serial reads the generated signal back. The ground truth is the generator's setting (waveform, frequency,
 * amplitude, burst length), not the code under test.
 */
namespace fair::picoscope::test {

/// one sample tagged `trigger_name` "EVT" per millisecond: spreads the generator's driver calls over the run
struct PacedEvents : gr::Block<PacedEvents> {
    gr::PortOut<std::uint8_t> out;
    GR_MAKE_REFLECTABLE(PacedEvents, out);

    std::chrono::steady_clock::time_point _next = std::chrono::steady_clock::now();

    gr::work::Status processBulk(gr::OutputSpanLike auto& output) {
        if (std::chrono::steady_clock::now() < _next || output.size() == 0UZ) {
            output.publish(0UZ);
            return gr::work::Status::OK;
        }
        output[0] = 0U;
        output.publishTag(gr::property_map{{gr::tag::kTriggerName, std::string{"EVT"}}}, 0UZ);
        output.publish(1UZ);
        _next += std::chrono::milliseconds(1);
        return gr::work::Status::OK;
    }
};

/// runs `graph` until channel A's sink holds `nSamples`; the sinks are read while the scheduler that owns them exists
template<typename TCheck>
void runUntil(gr::Graph graph, const BulkTagSink<float>& sinkA, std::size_t nSamples, TCheck check) {
    using namespace boost::ut;
    RunningGraph running;
    running.run(std::move(graph));
    const bool received = awaitCondition(std::chrono::seconds(5), [&] { return sinkA._nSamplesProduced >= nSamples; });
    running.stop();
    expect(received) << std::format("{} samples received", static_cast<std::size_t>(sinkA._nSamplesProduced)) << fatal;
    check();
}

/// an acquisition of A and H at `sampleRate`, ±5 V, on `serial`, with a sink per channel
struct Loopback {
    gr::Graph                         graph;
    Picoscope<float, Simulated4000a>& scope;
    BulkTagSink<float>&               sinkA;
    BulkTagSink<float>&               sinkH;

    Loopback(std::string serial, float sampleRate)
        : scope(graph.emplaceBlock<Picoscope<float, Simulated4000a>>({{"serial_number", serial}, {"sample_rate", sampleRate}, {"channel_ids", std::vector<std::string>{"A", "H"}}, {"channel_ranges", std::vector<float>{5.f}}})), //
          sinkA(graph.emplaceBlock<BulkTagSink<float>>({{"log_samples", true}, {"log_tags", true}})), sinkH(graph.emplaceBlock<BulkTagSink<float>>({{"log_samples", true}, {"log_tags", true}})) {
        using namespace boost::ut;
        expect(graph.connect<"out#0", "in">(scope, sinkA, gr::EdgeParameters{.minBufferSize = 65536UZ}).has_value()) << fatal;
        expect(graph.connect<"out#1", "in">(scope, sinkH, gr::EdgeParameters{.minBufferSize = 65536UZ}).has_value()) << fatal;
    }
};

/// indices where `samples` crosses 0 upwards
[[nodiscard]] std::vector<std::size_t> risingZeroCrossings(std::span<const float> samples) {
    std::vector<std::size_t> crossings;
    for (std::size_t i = 1UZ; i < samples.size(); ++i) {
        if (samples[i - 1UZ] < 0.f && samples[i] >= 0.f) {
            crossings.push_back(i);
        }
    }
    return crossings;
}

/// `nEvents` samples tagged `trigger_name` "EVT" in one chunk, each time the test sets `_toSend`
struct EventBurst : gr::Block<EventBurst> {
    gr::PortOut<std::uint8_t> out;
    GR_MAKE_REFLECTABLE(EventBurst, out);

    std::atomic<std::size_t> _toSend{0UZ};

    gr::work::Status processBulk(gr::OutputSpanLike auto& output) {
        const std::size_t n = _toSend.load();
        if (n == 0UZ || output.size() < n) {
            output.publish(0UZ);
            return gr::work::Status::OK;
        }
        _toSend = 0UZ;
        for (std::size_t i = 0UZ; i < n; ++i) {
            output[i] = 0U;
            output.publishTag(gr::property_map{{gr::tag::kTriggerName, std::string{"EVT"}}}, i);
        }
        output.publish(n);
        return gr::work::Status::OK;
    }
};

/// a driver fault: `call` returns `status` (while `active`, if given); a device outlives its test, so the flag is shared
[[nodiscard]] std::function<PICO_STATUS(std::string_view, std::size_t)> failing(std::string_view call, PICO_STATUS status, std::shared_ptr<std::atomic<bool>> active = nullptr) {
    return [name = std::string(call), status, active = std::move(active)](std::string_view driverCall, std::size_t) { return driverCall == name && (!active || active->load()) ? status : PICO_OK; };
}

/// the generator has set a built-in waveform on `device`
[[nodiscard]] bool generatorOutputSet(SimulatedDevice& device) {
    std::scoped_lock lock(device.mutex);
    return device.state.generator.on && device.state.generator.type != SignalType::DcVoltage;
}

/// a generator without its I/O thread, holding the unit's generator role: the test calls `drive()` where the loop would
struct HandDriven {
    PicoscopeSignalGenerator<Simulated4000a>       generator;
    std::shared_ptr<PicoscopeUnit<Simulated4000a>> unit;

    explicit HandDriven(std::string_view serial) {
        generator.serial_number = std::string(serial);
        generator.claimUnit();
        unit = generator._hold.unit;
    }

    /// drives until the PicoScope is open and the generator has tried its setting
    void driveOpen() {
        using namespace boost::ut;
        for (std::size_t i = 0UZ; i < 20UZ && !unit->opened(); ++i) {
            expect(generator.drive().has_value());
        }
        expect(unit->opened()) << fatal;
    }
};

/// runs `graph` until `done` holds (5 s at most), then stops it
template<typename TDone>
void runWhile(gr::Graph graph, TDone done) {
    using namespace boost::ut;
    RunningGraph running;
    running.run(std::move(graph));
    done();
    running.stop();
}

const boost::ut::suite<"PicoscopeSignalGenerator"> generatorTests = [] {
    using namespace boost::ut;

    "an arbitrary waveform maps its extremes onto the driver's sample range, as offset ± pkToPk / 2"_test = [] {
        const std::array<float, 4> w{0.f, 0.25f, 1.f, 0.75f};
        const ArbitraryWaveform    up = toArbitraryWaveform(w, 2.f, -1.f, -32768, 32767); // 2 · w − 1: −1 … +1 V
        expect(eq(up.pkToPkMicroVolts, 2'000'000U) && eq(up.offsetMicroVolts, 0));
        expect(up.samples == std::vector<std::int16_t>{-32768, -16384, 32767, 16383}) << std::format("{}", up.samples); // −32768 + w · 65535, rounded
        const ArbitraryWaveform down = toArbitraryWaveform(w, -1.f, 0.5f, -32768, 32767);                               // −w + 0.5: +0.5 … −0.5 V
        expect(eq(down.pkToPkMicroVolts, 1'000'000U) && eq(down.offsetMicroVolts, 0));
        expect(eq(down.samples[0], std::int16_t{32767}) && eq(down.samples[2], std::int16_t{-32768})) << "a negative amplitude inverts the waveform";
        expect(toArbitraryWaveform({}, 1.f, 0.f, -32768, 32767).samples.empty());
    };

    "a generator alone opens the PicoScope, drives it, and leaves it at 0 V and closed when it stops"_test = [] {
        gr::Graph graph;
        std::ignore = graph.emplaceBlock<PicoscopeSignalGenerator<Simulated4000a>>({{"serial_number", std::string{"SIM/AWG-ALONE"}}, {"signal_type", std::string{"Sine"}}, {"frequency", 100.0}, {"amplitude", 0.5f}});
        RunningGraph running;
        running.run(std::move(graph));
        SimulatedDevice& device    = simulatedDevice("SIM/AWG-ALONE");
        const auto       generator = [&device] {
            std::scoped_lock lock(device.mutex);
            return device.state.generator;
        };
        expect(awaitCondition(std::chrono::seconds(5), [&] { return generator().type == SignalType::Sine; })) << "the sine was not set" << fatal;
        running.stop();
        expect(generator().type == SignalType::DcVoltage && generator().offsetVolts == 0.0) << "the output does not rest at 0 V";
        expect(eq(device.callCount("closeUnit"), 1UZ)) << "the PicoScope was not closed by its last holder";
    };

    "a built-in sine at 50 Hz, 1 V peak, reaches A and H with its period and amplitude"_test = [] {
        Loopback loopback("SIM/AWG-SINE", 10'000.f);
        std::ignore = loopback.graph.emplaceBlock<PicoscopeSignalGenerator<Simulated4000a>>({{"serial_number", std::string{"SIM/AWG-SINE"}}, {"signal_type", std::string{"Sine"}}, {"frequency", 50.0}, {"amplitude", 1.f}});
        runUntil(std::move(loopback.graph), loopback.sinkA, 6000UZ, [&] {
            for (const BulkTagSink<float>* sink : {&loopback.sinkA, &loopback.sinkH}) {
                const auto samples   = std::span<const float>(sink->_samples).last(4000UZ); // the generator runs by then
                const auto crossings = risingZeroCrossings(samples);
                expect(ge(crossings.size(), 18UZ) >> fatal) << "not a 50 Hz sine";
                expect(approx(static_cast<double>(crossings.back() - crossings.front()) / static_cast<double>(crossings.size() - 1UZ), 200.0, 1.0)) << "period: 200 samples at 10 kS/s";
                expect(approx(std::ranges::max(samples), 1.f, 0.01f) && approx(std::ranges::min(samples), -1.f, 0.01f)) << "1 V peak";
            }
        });
    };

    "an arbitrary waveform from `in` is played at the given frequency, amplitude and offset"_test = [] {
        Loopback   loopback("SIM/AWG-ARB", 10'000.f);
        auto&      generator = loopback.graph.emplaceBlock<PicoscopeSignalGenerator<Simulated4000a>>({{"serial_number", std::string{"SIM/AWG-ARB"}}, {"signal_type", std::string{"Arbitrary"}}, {"frequency", 10.0}, {"amplitude", 2.f}, {"offset", -1.f}});
        const auto ramp      = std::views::iota(0, 100) | std::views::transform([](int i) { return static_cast<float>(i) / 99.f; }) | std::ranges::to<std::vector>(); // 0 … 1
        auto&      source    = loopback.graph.emplaceBlock<WaveformSource>({{"waveform", ramp}});
        expect(loopback.graph.connect<"out", "in">(source, generator).has_value()) << fatal;
        runUntil(std::move(loopback.graph), loopback.sinkA, 8000UZ, [&] {
            const auto samples = std::span<const float>(loopback.sinkA._samples).last(4000UZ);
            expect(approx(std::ranges::max(samples), 1.f, 0.03f) && approx(std::ranges::min(samples), -1.f, 0.03f)) << "2 · ramp − 1: −1 … +1 V";
            const auto resets = std::ranges::count_if(std::views::iota(1UZ, samples.size()), [&](std::size_t i) { return samples[i] < samples[i - 1UZ] - 1.f; });
            expect(approx(static_cast<long>(resets), 4L, 1L)) << "the ramp restarts 10 times per second: 4 times in 0.4 s";
        });
    };

    "an arbitrary waveform arriving while the acquisition streams pauses it for the upload; the gap is tagged"_test = [] {
        // the driver refuses an arbitrary waveform while acquiring (4824A: PICO_BUSY)
        Loopback   loopback("SIM/AWG-PAUSE", 10'000.f);
        auto&      generator = loopback.graph.emplaceBlock<PicoscopeSignalGenerator<Simulated4000a>>({{"serial_number", std::string{"SIM/AWG-PAUSE"}}, {"signal_type", std::string{"Arbitrary"}}, {"frequency", 10.0}, {"amplitude", 2.f}, {"offset", -1.f}});
        const auto ramp      = std::views::iota(0, 100) | std::views::transform([](int i) { return static_cast<float>(i) / 99.f; }) | std::ranges::to<std::vector>();
        auto&      source    = loopback.graph.emplaceBlock<WaveformSource>({{"waveform", ramp}});
        source._released     = false;
        expect(loopback.graph.connect<"out", "in">(source, generator).has_value()) << fatal;
        RunningGraph running;
        running.run(std::move(loopback.graph));
        expect(awaitCondition(std::chrono::seconds(5), [&] { return loopback.sinkA._nSamplesProduced >= 2000UZ; })) << "not streaming" << fatal;
        source._released = true;
        expect(awaitCondition(std::chrono::seconds(5), [&] { return loopback.sinkA._nSamplesProduced >= 8000UZ; })) << "the stream did not resume";
        running.stop();
        const auto samples = std::span<const float>(loopback.sinkA._samples).last(3000UZ);
        expect(approx(std::ranges::max(samples), 1.f, 0.03f) && approx(std::ranges::min(samples), -1.f, 0.03f)) << "the ramp plays after the upload";
        const auto gaps = loopback.sinkA._tags | std::views::filter([](const auto& tag) { return tag.map.contains(gr::tag::kNDroppedSamples); }) | std::ranges::to<std::vector>();
        expect(eq(gaps.size(), 1UZ) >> fatal) << "the pause is one gap, tagged n_dropped_samples";
        const auto dropped = gaps[0].map.template value_or<gr::Size_t>(gr::tag::kNDroppedSamples, 0U);
        expect(ge(dropped, 20U) && le(dropped, 1000U)) << std::format("{} samples dropped: at least the 2 ms upload at 10 kS/s, at most 0.1 s", dropped);
    };

    "rapid block fetches every completed capture when the generator changes its waveform: the setting waits for the fetch"_test = [] {
        // the driver refuses a waveform change while armed (4824A); stopping the armed acquisition for it would discard its captures
        gr::Graph graph;
        using TDataSet = gr::DataSet<float>;
        auto& scope    = graph.emplaceBlock<Picoscope<TDataSet, Simulated4000a>>({{"serial_number", std::string{"SIM/AWG-RAPID"}}, {"sample_rate", 10'000.f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}, //
               {"pre_samples", gr::Size_t{100}}, {"post_samples", gr::Size_t{400}}, {"n_captures", gr::Size_t{3}}});
        auto& sink     = graph.emplaceBlock<gr::testing::TagSink<TDataSet, gr::testing::ProcessFunction::USE_PROCESS_BULK>>({{"log_samples", true}, {"log_tags", false}});
        std::ignore    = graph.emplaceBlock<PicoscopeSignalGenerator<Simulated4000a>>({{"serial_number", std::string{"SIM/AWG-RAPID"}}, {"signal_type", std::string{"Sine"}}, {"frequency", 50.0}});
        expect(graph.connect<"out#0", "in">(scope, sink, gr::EdgeParameters{.minBufferSize = 64UZ}).has_value()) << fatal;
        RunningGraph running;
        running.run(std::move(graph));
        expect(awaitCondition(std::chrono::seconds(5), [&] { return sink._nSamplesProduced >= 9UZ; })) << "fewer than 3 acquisitions" << fatal;
        running.stop();
        SimulatedDevice&  device  = simulatedDevice("SIM/AWG-RAPID");
        const std::size_t arms    = device.callCount("runBlock");
        const std::size_t fetches = device.callCount("getValuesBulk");
        expect(le(arms, fetches + 1UZ)) << std::format("{} arms, {} fetched: armed acquisitions discarded", arms, fetches);
        std::scoped_lock lock(device.mutex);
        expect(device.state.generator.type == SignalType::DcVoltage) << "the generator's stop leaves 0 V"; // the sine was applied between acquisitions, then the stop
    };

    "a matching tag fires a burst of burst_periods periods, and only a matching one"_test = [] {
        Loopback loopback("SIM/AWG-BURST", 10'000.f);
        auto&    generator = loopback.graph.emplaceBlock<PicoscopeSignalGenerator<Simulated4000a>>({{"serial_number", std::string{"SIM/AWG-BURST"}}, {"signal_type", std::string{"Square"}}, {"frequency", 100.0}, {"amplitude", 1.f}, {"trigger_filter", std::string{"EVT"}}, {"burst_periods", gr::Size_t{3}}});
        auto&    timing    = loopback.graph.emplaceBlock<gr::testing::TagSource<std::uint8_t, gr::testing::ProcessFunction::USE_PROCESS_BULK>>({{"n_samples_max", gr::Size_t{10}}, {"mark_tag", false}});
        timing._tags       = {{5UZ, {{gr::tag::kTriggerName, std::string{"EVT"}}}}, {6UZ, {{gr::tag::kTriggerName, std::string{"OTHER"}}}}};
        expect(loopback.graph.connect<"out", "timingIn">(timing, generator).has_value()) << fatal;
        runUntil(std::move(loopback.graph), loopback.sinkA, 10'000UZ, [&] {
            const auto crossings = risingZeroCrossings(loopback.sinkA._samples);
            expect(eq(crossings.size(), 3UZ) >> fatal) << std::format("3 periods from the one matching tag; rising zero crossings at {}", crossings);
            expect(approx(crossings.back() - crossings.front(), 200UZ, 2UZ)) << "100 Hz: 100 samples apart at 10 kS/s";
        });
    };

    "a newer generator setting replaces the one waiting for the acquisition to pause"_test = [] {
        auto busy = std::make_shared<std::atomic<bool>>(true); // the driver refuses a waveform change while acquiring (4824A)
        simulatedDevice("SIM/AWG-NEWER").reset({.fault = failing("setSigGenBuiltIn", PICO_BUSY, busy)});
        HandDriven hand("SIM/AWG-NEWER");
        hand.unit->acquiring           = true; // an acquisition holds the unit
        hand.generator.frequency.value = 100.0;
        hand.driveOpen();
        expect(hand.unit->pendingGenerator.has_value()) << "the first setting does not wait";
        hand.generator.frequency.value = 200.0;
        hand.generator._changed        = true;
        expect(hand.generator.drive().has_value());
        expect(hand.unit->pendingGenerator.has_value() && hand.unit->pendingGenerator->frequency == 200.0) << "the newer setting does not wait in place of the first";
        *busy                = false;
        hand.unit->acquiring = false; // the acquisition has paused
        expect(hand.generator.drive().has_value());
        SimulatedDevice& device = simulatedDevice("SIM/AWG-NEWER");
        expect(eq(device.callCount("setSigGenBuiltIn"), 3UZ)) << "two refused, one applied: the first waiting setting was not applied as well";
        std::scoped_lock lock(device.mutex);
        expect(device.state.generator.type == SignalType::Sine && eq(device.state.generator.frequency, 200.0)) << "the newer setting is not in effect";
    };

    "a generator stopped while an acquisition streams leaves the output at 0 V: the acquisition pauses for it"_test = [] {
        simulatedDevice("SIM/AWG-STOPPED").reset();
        SimulatedDevice& device = simulatedDevice("SIM/AWG-STOPPED");
        const auto       output = [&device] {
            std::scoped_lock lock(device.mutex);
            return std::pair{device.state.streaming, device.state.generator};
        };
        PicoscopeWrapper<Simulated4000a> scope("SIM/AWG-STOPPED", false);
        scope.configureChannel(0UZ, ChannelConfig{.enable = true});
        scope.startStreamingAcquisition(1e4f);
        expect(awaitCondition(std::chrono::seconds(2), [&] { return scope.poll().has_value() && output().first; })) << "not streaming" << fatal;
        HandDriven hand("SIM/AWG-STOPPED");
        expect(awaitCondition(std::chrono::seconds(2),
            [&] {
                std::ignore = hand.generator.drive();
                std::ignore = scope.poll();
                return output().second.type == SignalType::Sine;
            }))
            << "the sine is not in effect" << fatal;
        hand.generator.stop(); // the device refuses 0 V while streaming (4824A)
        expect(awaitCondition(std::chrono::seconds(2), [&] {
            std::ignore = scope.poll();
            return output().second.type == SignalType::DcVoltage && output().second.offsetVolts == 0.0;
        })) << "the output does not rest at 0 V";
        expect(output().first) << "the acquisition did not resume after its pause";
    };

    "stopping the generator drops a setting still waiting for the acquisition to pause"_test = [] {
        auto busy = std::make_shared<std::atomic<bool>>(true);
        simulatedDevice("SIM/AWG-DROP").reset({.fault = failing("setSigGenBuiltIn", PICO_BUSY, busy)});
        HandDriven hand("SIM/AWG-DROP");
        hand.unit->acquiring           = true;
        hand.generator.frequency.value = 100.0;
        hand.driveOpen();
        expect(hand.unit->pendingGenerator.has_value()) << fatal;
        *busy = false;
        hand.generator.stop();
        expect(!hand.unit->pendingGenerator.has_value() && !hand.unit->generating) << "the waiting setting or the role outlived the generator";
        SimulatedDevice& device = simulatedDevice("SIM/AWG-DROP");
        std::scoped_lock lock(device.mutex);
        expect(device.state.generator.type == SignalType::DcVoltage && device.state.generator.offsetVolts == 0.0) << "the waiting setting was applied, not dropped";
    };

    "a setting beyond every family's generator is refused, the previous one kept: no value wraps on its way to the driver"_test = [](const gr::property_map& beyond) {
        gr::Graph                                                            graph;
        auto&                                                                generator = graph.emplaceBlock<PicoscopeSignalGenerator<Simulated4000a>>(beyond);
        gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::multiThreaded> scheduler;
        std::ignore = scheduler.exchange(std::move(graph));
        expect(scheduler.changeStateTo(gr::lifecycle::State::INITIALISED).has_value()) << fatal; // applies the initial settings
        expect(generator.amplitude.value == 1.f && generator.offset.value == 0.f && generator.frequency.value == 1000.0) << std::format("{} taken: amplitude {}, offset {}, frequency {}", beyond, generator.amplitude.value, generator.offset.value, generator.frequency.value);
    } | std::vector<gr::property_map>{{{"amplitude", 3000.f}}, {{"offset", -3000.f}}, {{"frequency", 1e9}}}; // 6 kV pk-pk wraps the driver's µV

    "a generator whose driver fails retries three times 0.5 s apart, as the acquisition does, then reports and stops the block"_test = [] {
        simulatedDevice("SIM/AWG-FAIL").reset({.fault = failing("setSigGenBuiltIn", PICO_INVALID_PARAMETER)});
        gr::Graph  graph;
        auto&      generator = graph.emplaceBlock<PicoscopeSignalGenerator<Simulated4000a>>({{"serial_number", std::string{"SIM/AWG-FAIL"}}, {"signal_type", std::string{"Sine"}}, {"frequency", 100.0}});
        const auto start     = std::chrono::steady_clock::now();
        runWhile(std::move(graph), [&] {
            const auto ended = [&] { return generator.state() == gr::lifecycle::State::REQUESTED_STOP || generator.state() == gr::lifecycle::State::STOPPED || generator.state() == gr::lifecycle::State::ERROR; };
            expect(awaitCondition(std::chrono::seconds(5), ended)) << "the block did not stop itself";
            const auto        gaveUpAfter = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
            const std::size_t calls       = simulatedDevice("SIM/AWG-FAIL").callCount("setSigGenBuiltIn");
            expect(ge(calls, 4UZ) && le(calls, 5UZ)) << std::format("{} attempts: the first and three retries, then the 0 V at the stop", calls);
            expect(ge(gaveUpAfter.count(), 1400)) << std::format("gave up after {}: three retries 0.5 s apart take 1.5 s", gaveUpAfter);
        });
    };

    "timing tags arriving before the PicoScope is open are dropped, not fired late"_test = [] {
        simulatedDevice("SIM/AWG-EARLY").reset({.openProgressPolls = 100UZ}); // opens after ~100 ms
        gr::Graph graph;
        auto&     generator = graph.emplaceBlock<PicoscopeSignalGenerator<Simulated4000a>>({{"serial_number", std::string{"SIM/AWG-EARLY"}}, {"signal_type", std::string{"Square"}}, {"frequency", 100.0}, {"trigger_filter", std::string{"EVT"}}});
        auto&     events    = graph.emplaceBlock<EventBurst>();
        expect(graph.connect<"out", "timingIn">(events, generator).has_value()) << fatal;
        events._toSend          = 2UZ;
        SimulatedDevice& device = simulatedDevice("SIM/AWG-EARLY");
        runWhile(std::move(graph), [&] { expect(awaitCondition(std::chrono::seconds(5), [&] { return generatorOutputSet(device); })) << "the generator did not configure the opened unit" << fatal; });
        expect(eq(device.callCount("sigGenSoftwareControl"), 0UZ)) << "a tag from before the open fired a burst"; // the stop joined the generator loop: the count is final
    };

    "timing tags closer together than a burst's duration fire one burst, not one each"_test = [] {
        simulatedDevice("SIM/AWG-ONE").reset({});
        gr::Graph graph;
        auto&     generator = graph.emplaceBlock<PicoscopeSignalGenerator<Simulated4000a>>({{"serial_number", std::string{"SIM/AWG-ONE"}}, {"signal_type", std::string{"Square"}}, {"frequency", 100.0}, {"trigger_filter", std::string{"EVT"}}, {"burst_periods", gr::Size_t{3}}});
        auto&     events    = graph.emplaceBlock<EventBurst>();
        expect(graph.connect<"out", "timingIn">(events, generator).has_value()) << fatal;
        SimulatedDevice& device = simulatedDevice("SIM/AWG-ONE");
        runWhile(std::move(graph), [&] {
            expect(awaitCondition(std::chrono::seconds(5), [&] { return generatorOutputSet(device); })) << "the generator did not configure the opened unit" << fatal;
            events._toSend = 3UZ; // three tags in one chunk
            expect(awaitCondition(std::chrono::seconds(5), [&] { return device.callCount("sigGenSoftwareControl") >= 1UZ; })) << "no burst fired" << fatal;
        });
        expect(eq(device.callCount("sigGenSoftwareControl"), 1UZ)) << "each tag fired its own trigger"; // the stop joined the generator loop: the count is final
    };

    "a second generator on a PicoScope another generator holds is refused"_test = [] {
        simulatedDevice("SIM/AWG-TWO").reset();
        HandDriven first("SIM/AWG-TWO");
        HandDriven second("SIM/AWG-TWO");
        expect(first.generator._hold.claimed && !second.generator._hold.claimed) << "the second generator took the role";
        expect(first.unit == second.unit);
        const auto refused = second.generator.drive();
        expect(!refused.has_value() >> fatal);
        expect(refused.error().getDescription().contains("already generating for another block")) << refused.error().getDescription();
        first.driveOpen();
        expect(first.generator.drive().has_value()) << "the first generator is hindered by the refused one";
    };

    "the generator and the acquisition on one PicoScope never call the driver at the same time"_test = [] {
        // the scripted device holds each streaming poll inside the driver for 2 ms, while the generator fires a burst per millisecond
        simulatedDevice().reset({.streamingChunks = {100UZ}, .pollDelay = std::chrono::milliseconds(2)});
        gr::Graph graph;
        auto&     scope     = graph.emplaceBlock<Picoscope<float, Simulated4000a>>({{"sample_rate", 1e5f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        auto&     sinkA     = graph.emplaceBlock<BulkTagSink<float>>({{"log_samples", false}, {"log_tags", false}});
        auto&     generator = graph.emplaceBlock<PicoscopeSignalGenerator<Simulated4000a>>({{"signal_type", std::string{"Sine"}}, {"frequency", 1000.0}, {"trigger_filter", std::string{"EVT"}}});
        auto&     timing    = graph.emplaceBlock<PacedEvents>();
        expect(graph.connect<"out#0", "in">(scope, sinkA, gr::EdgeParameters{.minBufferSize = 65536UZ}).has_value()) << fatal;
        expect(graph.connect<"out", "timingIn">(timing, generator).has_value()) << fatal;
        runWhile(std::move(graph), [&] { // until both have called the driver often enough to overlap, however slow the runner (CI: 62 bursts by 20 000 samples)
            const auto bursts = [] { return simulatedDevice().callCount("sigGenSoftwareControl"); };
            expect(awaitCondition(std::chrono::seconds(10), [&] { return sinkA._nSamplesProduced >= 20'000UZ && bursts() >= 100UZ; })) << std::format("{} samples and {} bursts: too few to overlap", static_cast<std::size_t>(sinkA._nSamplesProduced), bursts());
        });
        std::scoped_lock lock(simulatedDevice().mutex);
        expect(eq(simulatedDevice().state.overlappingCalls, 0UZ)) << "driver calls overlapped (PICO_DRIVER_FUNCTION)";
    };
};

} // namespace fair::picoscope::test

int main() { return boost::ut::cfg<>.run({.report_errors = true}) ? 1 : 0; }
