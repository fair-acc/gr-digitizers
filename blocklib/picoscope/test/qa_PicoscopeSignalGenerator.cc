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

using Sink = gr::testing::TagSink<float, gr::testing::ProcessFunction::USE_PROCESS_BULK>;

/// runs `graph` until channel A's sink holds `nSamples`; the sinks are read while the scheduler that owns them exists
template<typename TCheck>
void runUntil(gr::Graph graph, const Sink& sinkA, std::size_t nSamples, TCheck check) {
    using namespace boost::ut;
    gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::multiThreaded> scheduler;
    std::ignore                    = scheduler.exchange(std::move(graph));
    scheduler.house_keeping_policy = gr::HouseKeepPolicy::Light;
    expect(scheduler.changeStateTo(gr::lifecycle::State::INITIALISED).has_value()) << fatal;
    expect(scheduler.changeStateTo(gr::lifecycle::State::RUNNING).has_value()) << fatal;
    expect(awaitCondition(std::chrono::seconds(5), [&] { return sinkA._nSamplesProduced >= nSamples; })) << std::format("{} samples received", static_cast<std::size_t>(sinkA._nSamplesProduced));
    expect(scheduler.changeStateTo(gr::lifecycle::State::REQUESTED_STOP).has_value()) << fatal;
    expect(awaitCondition(std::chrono::seconds(5), [&] { return scheduler.state() == gr::lifecycle::State::STOPPED; })) << fatal;
    check();
}

/// runs `graph` until `done` holds (5 s at most), then stops it; the sinks are read while the scheduler that owns them exists
template<typename TDone>
void runWhile(gr::Graph graph, TDone done) {
    using namespace boost::ut;
    gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::multiThreaded> scheduler;
    std::ignore                    = scheduler.exchange(std::move(graph));
    scheduler.house_keeping_policy = gr::HouseKeepPolicy::Light;
    expect(scheduler.changeStateTo(gr::lifecycle::State::INITIALISED).has_value()) << fatal;
    expect(scheduler.changeStateTo(gr::lifecycle::State::RUNNING).has_value()) << fatal;
    done();
    expect(scheduler.changeStateTo(gr::lifecycle::State::REQUESTED_STOP).has_value()) << fatal;
    expect(awaitCondition(std::chrono::seconds(5), [&] { return scheduler.state() == gr::lifecycle::State::STOPPED; })) << fatal;
}

/// an acquisition of A and H at `sampleRate`, ±5 V, on `serial`, with a sink per channel
struct Loopback {
    gr::Graph                         graph;
    Picoscope<float, Simulated4000a>& scope;
    Sink&                             sinkA;
    Sink&                             sinkH;

    Loopback(std::string serial, float sampleRate)
        : scope(graph.emplaceBlock<Picoscope<float, Simulated4000a>>({{"serial_number", serial}, {"sample_rate", sampleRate}, {"channel_ids", std::vector<std::string>{"A", "H"}}, {"channel_ranges", std::vector<float>{5.f}}})), //
          sinkA(graph.emplaceBlock<Sink>({{"log_samples", true}, {"log_tags", true}})), sinkH(graph.emplaceBlock<Sink>({{"log_samples", true}, {"log_tags", true}})) {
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
        gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::multiThreaded> scheduler;
        std::ignore = scheduler.exchange(std::move(graph));
        expect(scheduler.changeStateTo(gr::lifecycle::State::INITIALISED).has_value()) << fatal;
        expect(scheduler.changeStateTo(gr::lifecycle::State::RUNNING).has_value()) << fatal;
        SimulatedDevice& device    = simulatedDevice("SIM/AWG-ALONE");
        const auto       generator = [&device] {
            std::scoped_lock lock(device.mutex);
            return device.state.generator;
        };
        expect(awaitCondition(std::chrono::seconds(5), [&] { return generator().type == SignalType::Sine; })) << "the sine was not set" << fatal;
        expect(scheduler.changeStateTo(gr::lifecycle::State::REQUESTED_STOP).has_value()) << fatal;
        expect(awaitCondition(std::chrono::seconds(5), [&] { return scheduler.state() == gr::lifecycle::State::STOPPED; })) << fatal;
        expect(generator().type == SignalType::DcVoltage && generator().offsetVolts == 0.0) << "the output does not rest at 0 V";
        expect(eq(device.callCount("closeUnit"), 1UZ)) << "the PicoScope was not closed by its last holder";
    };

    "a built-in sine at 50 Hz, 1 V peak, reaches A and H with its period and amplitude"_test = [] {
        Loopback loopback("SIM/AWG-SINE", 10'000.f);
        std::ignore = loopback.graph.emplaceBlock<PicoscopeSignalGenerator<Simulated4000a>>({{"serial_number", std::string{"SIM/AWG-SINE"}}, {"signal_type", std::string{"Sine"}}, {"frequency", 50.0}, {"amplitude", 1.f}});
        runUntil(std::move(loopback.graph), loopback.sinkA, 6000UZ, [&] {
            for (const Sink* sink : {&loopback.sinkA, &loopback.sinkH}) {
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
        gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::multiThreaded> scheduler;
        std::ignore                    = scheduler.exchange(std::move(loopback.graph));
        scheduler.house_keeping_policy = gr::HouseKeepPolicy::Light;
        expect(scheduler.changeStateTo(gr::lifecycle::State::INITIALISED).has_value()) << fatal;
        expect(scheduler.changeStateTo(gr::lifecycle::State::RUNNING).has_value()) << fatal;
        expect(awaitCondition(std::chrono::seconds(5), [&] { return loopback.sinkA._nSamplesProduced >= 2000UZ; })) << "not streaming" << fatal;
        source._released = true;
        expect(awaitCondition(std::chrono::seconds(5), [&] { return loopback.sinkA._nSamplesProduced >= 8000UZ; })) << "the stream did not resume";
        expect(scheduler.changeStateTo(gr::lifecycle::State::REQUESTED_STOP).has_value()) << fatal;
        expect(awaitCondition(std::chrono::seconds(5), [&] { return scheduler.state() == gr::lifecycle::State::STOPPED; })) << fatal;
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
        gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::multiThreaded> scheduler;
        std::ignore                    = scheduler.exchange(std::move(graph));
        scheduler.house_keeping_policy = gr::HouseKeepPolicy::Light;
        expect(scheduler.changeStateTo(gr::lifecycle::State::INITIALISED).has_value()) << fatal;
        expect(scheduler.changeStateTo(gr::lifecycle::State::RUNNING).has_value()) << fatal;
        expect(awaitCondition(std::chrono::seconds(5), [&] { return sink._nSamplesProduced >= 9UZ; })) << "fewer than 3 acquisitions" << fatal;
        expect(scheduler.changeStateTo(gr::lifecycle::State::REQUESTED_STOP).has_value()) << fatal;
        expect(awaitCondition(std::chrono::seconds(5), [&] { return scheduler.state() == gr::lifecycle::State::STOPPED; })) << fatal;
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

    "the generator and the acquisition on one PicoScope never call the driver at the same time"_test = [] {
        // the scripted device holds each streaming poll inside the driver for 2 ms, while the generator fires a burst per millisecond
        simulatedDevice().reset({.streamingChunks = {100UZ}, .pollDelay = std::chrono::milliseconds(2)});
        gr::Graph graph;
        auto&     scope     = graph.emplaceBlock<Picoscope<float, Simulated4000a>>({{"sample_rate", 1e5f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        auto&     sinkA     = graph.emplaceBlock<Sink>({{"log_samples", false}, {"log_tags", false}});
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
