#include <boost/ut.hpp>

#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Scheduler.hpp>
#include <gnuradio-4.0/testing/TagMonitors.hpp>

#include <fair/picoscope/Picoscope.hpp>
#include <fair/picoscope/Picoscope3000a.hpp>
#include <fair/picoscope/Picoscope4000a.hpp>
#include <fair/picoscope/Picoscope6000.hpp>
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
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <vector>

/**
 * Wrapper and block scenarios against the scripted driver of `SimulatedPicoscope.hpp`: no hardware needed, run by ctest.
 * The ground truth is the simulated driver's sample encoding (channel, capture and index of every value), not the code under test.
 */
namespace fair::picoscope::test {

static_assert(PicoscopeImplementationLike<Simulated4000a>);
static_assert(PicoscopeImplementationLike<Simulated3000a>);

constexpr std::size_t kChannelB = 1UZ;
constexpr std::size_t kChannelD = 3UZ;

/// polls the wrapper until `nPolls` polls are done or `done()`; every chunk is appended per delivered channel
template<typename TWrapper, typename TDone>
std::vector<std::vector<std::int16_t>> pollWrapper(TWrapper& scope, std::size_t nPolls, TDone done) {
    using namespace boost::ut;
    std::vector<std::vector<std::int16_t>> received;
    for (std::size_t poll = 0UZ; poll < nPolls && !done(received); ++poll) {
        const auto result = scope.poll([&received](std::span<std::span<const std::int16_t>> data, std::int16_t /*overRange*/) {
            received.resize(std::max(received.size(), data.size()));
            for (std::size_t channel = 0UZ; channel < data.size(); ++channel) {
                received[channel].insert(received[channel].end(), data[channel].begin(), data[channel].end());
            }
        });
        expect(result.has_value()) << [&] { return std::format("poll {} failed: {}", poll, result.error().getDescription()); } << fatal;
    }
    return received;
}

struct Capture {
    std::vector<std::vector<std::int16_t>> channels; // in delivery order
    std::int16_t                           overRange = 0;
};

/// polls a rapid-block wrapper until `nCaptures` captures were handed over (or `nPolls` polls)
template<typename TWrapper>
std::vector<Capture> pollCaptures(TWrapper& scope, std::size_t nCaptures, std::size_t nPolls = 1000UZ) {
    using namespace boost::ut;
    std::vector<Capture> captures;
    for (std::size_t poll = 0UZ; poll < nPolls && captures.size() < nCaptures; ++poll) {
        const auto result = scope.poll([&captures](std::span<std::span<const std::int16_t>> data, std::int16_t overRange) {
            Capture& capture  = captures.emplace_back();
            capture.overRange = overRange;
            for (const auto& channel : data) {
                capture.channels.emplace_back(channel.begin(), channel.end());
            }
        });
        expect(result.has_value()) << [&] { return std::format("poll {} failed: {}", poll, result.error().getDescription()); } << fatal;
    }
    return captures;
}

/// `trigger_meta_info.acquisition_flags.over_range` set
[[nodiscard]] bool isOverRange(const gr::property_map& meta) {
    const auto details = meta.get_if<gr::property_map>(gr::tag::kTriggerMetaInfo);
    if (!details) {
        return false;
    }
    const auto flags = (*details).get_if<gr::property_map>(gr::tag::kAcquisitionFlags);
    return flags && (*flags).value_or<bool>(std::string{kOverRangeFlag}, false);
}

/// `n_dropped_samples` by the index of the sample that carries it
template<typename TTags>
[[nodiscard]] std::map<std::size_t, std::uint64_t> droppedSamplesAt(const TTags& tags) {
    std::map<std::size_t, std::uint64_t> dropped;
    for (const auto& tag : tags) {
        if (const auto n = tag.map.template get_if<gr::Size_t>(gr::tag::kNDroppedSamples)) {
            dropped[tag.index] += *n;
        }
    }
    return dropped;
}

/// the device's sample counter of each received sample: the first one's, then counting on across each `n_dropped_samples` tag
template<typename TTags>
[[nodiscard]] std::vector<std::uint64_t> deviceSampleCounters(std::span<const std::int16_t> samples, const TTags& tags) {
    const std::map<std::size_t, std::uint64_t> dropped = droppedSamplesAt(tags);
    std::vector<std::uint64_t>                 counters;
    counters.reserve(samples.size());
    for (std::size_t i = 0UZ; i < samples.size(); ++i) {
        const auto drop = dropped.find(i);
        counters.push_back(i == 0UZ ? decodeSample(samples[0]).rest : counters.back() + 1U + (drop == dropped.end() ? 0U : drop->second));
    }
    return counters;
}

/// the streaming signal for exact gap checks: the device's sample counter on two channels, its low 15 bits on `low`, the rest on `high`
[[nodiscard]] inline std::function<std::int16_t(std::size_t, std::uint64_t, std::uint64_t)> counterSignal(std::size_t low, std::size_t high) {
    return [low, high](std::size_t channel, std::uint64_t, std::uint64_t index) {
        if (channel == low) {
            return static_cast<std::int16_t>(index & 0x7FFFU);
        }
        return channel == high ? static_cast<std::int16_t>((index >> 15U) & 0x7FFFU) : std::int16_t{0};
    };
}

/// the device's sample counter of each sample received on both channels of `counterSignal`; without `high` (a single channel): its low 15 bits
[[nodiscard]] inline std::vector<std::uint64_t> sampleCounters(std::span<const std::int16_t> low, std::span<const std::int16_t> high) {
    std::vector<std::uint64_t> counters(high.empty() ? low.size() : std::min(low.size(), high.size()));
    for (std::size_t i = 0UZ; i < counters.size(); ++i) {
        counters[i] = (high.empty() ? 0U : static_cast<std::uint64_t>(high[i]) << 15U) | static_cast<std::uint64_t>(low[i]);
    }
    return counters;
}

/// a discontinuity of the device's sample counter (`counterSignal`) at the sample `index`: the samples lost before it, and those the
/// `n_dropped_samples` tag on it counts
struct CounterGap {
    std::size_t   index;
    std::uint64_t lost;
    std::uint64_t tagged;
};

/// the discontinuities of the device's sample counter (`counterSignal`) that no `n_dropped_samples` tag at the same index explains with
/// exactly its count (without `high`: modulo 2^15, exact for gaps below 32768 samples)
template<typename TTags>
[[nodiscard]] std::vector<CounterGap> mismatchedGaps(std::span<const std::int16_t> low, std::span<const std::int16_t> high, const TTags& tags) {
    const std::map<std::size_t, std::uint64_t> dropped  = droppedSamplesAt(tags);
    const std::vector<std::uint64_t>           counters = sampleCounters(low, high);
    const std::uint64_t                        mask     = high.empty() ? (1U << 15U) - 1U : std::numeric_limits<std::uint64_t>::max();
    std::vector<CounterGap>                    gaps;
    for (std::size_t i = 1UZ; i < counters.size(); ++i) {
        const auto          drop   = dropped.find(i);
        const std::uint64_t tagged = drop == dropped.end() ? 0U : drop->second;
        const std::uint64_t lost   = (counters[i] - counters[i - 1UZ] - 1U) & mask;
        if ((tagged & mask) != lost) {
            gaps.push_back({.index = i, .lost = lost, .tagged = tagged});
        }
    }
    return gaps;
}

/// the number of `mismatchedGaps`
template<typename TTags>
[[nodiscard]] std::size_t unexplainedGaps(std::span<const std::int16_t> low, std::span<const std::int16_t> high, const TTags& tags) {
    return mismatchedGaps(low, high, tags).size();
}

/// the signal of a pulse on A, 50 samples long, every `period` samples from `first` on
[[nodiscard]] inline std::function<std::int16_t(std::size_t, std::uint64_t, std::uint64_t)> pulseSignal(std::size_t first, std::size_t period) {
    return [first, period](std::size_t channel, std::uint64_t, std::uint64_t index) { return channel == 0UZ && index >= first && (index - first) % period < 50U ? std::int16_t{20'000} : std::int16_t{0}; };
}

/// logs like `TagSink`, but stops once after `stall_after` samples, until the test opens `_gateOpen`: a consumer that falls behind
template<typename T>
struct StallingSink : gr::Block<StallingSink<T>> {
    gr::PortIn<T> in;
    gr::Size_t    stall_after = 100'000U;

    GR_MAKE_REFLECTABLE(StallingSink, in, stall_after);

    std::vector<T>                      _samples;
    std::vector<gr::testing::OwningTag> _tags;
    std::atomic<std::size_t>            _nReceived{0UZ};
    std::atomic<bool>                   _stalled{false};
    std::atomic<bool>                   _gateOpen{false};

    gr::work::Status processBulk(gr::InputSpanLike auto& input) {
        for (const auto& [relIndex, tagMapRef] : input.tags()) {
            _tags.push_back({_samples.size() + static_cast<std::size_t>(std::max<std::ptrdiff_t>(relIndex, 0)), gr::property_map(tagMapRef.get())});
        }
        _samples.insert(_samples.end(), input.begin(), input.end());
        _nReceived = _samples.size();
        if (!_stalled && _samples.size() >= stall_after) {
            _stalled                = true;
            const auto lastResortBy = std::chrono::steady_clock::now() + std::chrono::seconds(10); // a test that failed before opening the gate must still end
            while (!_gateOpen && std::chrono::steady_clock::now() < lastResortBy) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1)); // the consumer is busy elsewhere
            }
        }
        return gr::work::Status::OK;
    }
};

/// publishes each burst of timing tags, once the test released it, in one span with one tag per sample: the block reads a burst as one batch
struct TimingBursts : gr::Block<TimingBursts> {
    struct Control {
        std::vector<std::vector<gr::property_map>> bursts; // set before the graph runs
        std::atomic<std::size_t>                   released{0UZ};
        std::atomic<std::size_t>                   sent{0UZ};

        void release() { ++released; }
    };

    gr::PortOut<std::uint8_t> out;

    GR_MAKE_REFLECTABLE(TimingBursts, out);

    std::shared_ptr<Control> _control = std::make_shared<Control>();

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        const std::size_t next = _control->sent.load();
        if (next >= _control->released.load() || next >= _control->bursts.size() || outSpan.size() < _control->bursts[next].size()) {
            outSpan.publish(0UZ);
            return gr::work::Status::OK;
        }
        const auto& burst = _control->bursts[next];
        for (std::size_t i = 0UZ; i < burst.size(); ++i) {
            outSpan[i] = std::uint8_t{0};
            outSpan.publishTag(burst[i], i);
        }
        outSpan.publish(burst.size());
        _control->sent.store(next + 1UZ);
        return gr::work::Status::OK;
    }
};

/// timing events every `_periodNs`, the first `_firstNs` after the real-time simulated device started streaming; each event's tag reaches `timingIn` `_latencyNs` after it
struct LatentTimingSource : gr::Block<LatentTimingSource> {
    gr::PortOut<std::uint8_t> out;
    GR_MAKE_REFLECTABLE(LatentTimingSource, out);

    std::int64_t                _firstNs   = 50'000'000;
    std::int64_t                _periodNs  = 20'000'000;
    std::int64_t                _latencyNs = 2'000'000;
    std::size_t                 _nEvents   = 20UZ;
    std::size_t                 _lateEvent = std::numeric_limits<std::size_t>::max(); // this one's tag comes `_lateNs` after it instead
    std::int64_t                _lateNs    = 0;
    std::size_t                 _next      = 0UZ;
    std::optional<std::int64_t> _streamStartNs; // system time of device sample 0

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        const auto now = detail::nowNs();
        if (!_streamStartNs) {
            SimulatedDevice& device = simulatedDevice();
            std::scoped_lock lock(device.mutex);
            if (!device.state.streaming) {
                outSpan.publish(0UZ);
                return gr::work::Status::OK;
            }
            _streamStartNs = now - std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - device.state.streamStart).count();
        }
        std::size_t n       = 0UZ;
        const auto  latency = [this](std::size_t k) { return k == _lateEvent ? _lateNs : _latencyNs; };
        for (; _next < _nEvents && n < outSpan.size() && now >= eventNs(_next) + latency(_next); ++_next, ++n) {
            const auto event = static_cast<std::uint64_t>(eventNs(_next));
            outSpan[n]       = std::uint8_t{1};
            outSpan.publishTag(gr::property_map{{gr::tag::kTriggerName, std::format("EVT_{}", _next)}, {gr::tag::kTriggerTime, event}, {gr::tag::kTriggerOffset, 0.0f}, //
                                   {gr::tag::kTriggerMetaInfo, gr::property_map{{gr::tag::kLocalTime, event + static_cast<std::uint64_t>(latency(_next))}, {std::string{kHwTriggerKey}, true}}}},
                n);
        }
        outSpan.publish(n);
        return gr::work::Status::OK;
    }

    [[nodiscard]] std::int64_t eventNs(std::size_t k) const { return *_streamStartNs + _firstNs + static_cast<std::int64_t>(k) * _periodNs; }
};

constexpr std::size_t kBlockBufferSize = 131072UZ; // at 1 MS/s: the 40 ms hold-back, a driver chunk and room for a consumer under load

/// a Picoscope block on the simulated driver, every analog output and `digitalOut` connected to a logging sink;
/// with `timingTags`, a tag source drives `timingIn` with `nTimingSamples` samples carrying them
template<typename T, typename TPSImpl = Simulated4000a>
struct BlockHarness : RunningGraph<> {
    using TBlock = Picoscope<T, TPSImpl>;

    TBlock*                                                                               picoscope = nullptr;
    std::array<BulkTagSink<T>*, TPSImpl::kNAnalogChannels>                                sinks{};
    BulkTagSink<typename TBlock::TDigitalOutput>*                                         digitalSink  = nullptr;
    gr::testing::TagSource<std::uint8_t, gr::testing::ProcessFunction::USE_PROCESS_BULK>* timingSource = nullptr;

    explicit BlockHarness(gr::property_map settings, std::vector<gr::testing::OwningTag> timingTags = {}, gr::Size_t nTimingSamples = 0U, const std::function<void(gr::Graph&, TBlock&)>& addBlocks = {}, std::pmr::memory_resource* ringResource = nullptr) {
        using namespace boost::ut;
        constexpr std::size_t kBufferSize = gr::DataSetLike<T> ? 64UZ : kBlockBufferSize;
        gr::Graph             graph;
        picoscope = std::addressof(graph.emplaceBlock<TBlock>(std::move(settings)));
        for (std::size_t i = 0UZ; i < sinks.size(); ++i) {
            sinks[i] = std::addressof(graph.emplaceBlock<BulkTagSink<T>>({{"log_samples", true}, {"log_tags", true}}));
            expect(graph.connect(*picoscope, gr::PortDefinition(std::format("out#{}", i)), *sinks[i], gr::PortDefinition("in"), gr::EdgeParameters{.minBufferSize = kBufferSize, .dataResource = ringResource}).has_value()) << fatal;
        }
        digitalSink = std::addressof(graph.emplaceBlock<BulkTagSink<typename TBlock::TDigitalOutput>>({{"log_samples", true}, {"log_tags", false}}));
        expect(graph.connect<"digitalOut", "in">(*picoscope, *digitalSink, gr::EdgeParameters{.minBufferSize = kBufferSize}).has_value()) << fatal;
        if (!timingTags.empty() || nTimingSamples > 0U) {
            timingSource        = std::addressof(graph.emplaceBlock<gr::testing::TagSource<std::uint8_t, gr::testing::ProcessFunction::USE_PROCESS_BULK>>({{"n_samples_max", nTimingSamples}, {"mark_tag", false}}));
            timingSource->_tags = std::move(timingTags);
            expect(graph.connect<"out", "timingIn">(*timingSource, *picoscope).has_value()) << fatal;
        }
        if (addBlocks) {
            addBlocks(graph, *picoscope);
        }
        exchange(std::move(graph));
    }

    [[nodiscard]] bool awaitSamples(std::size_t output, std::size_t nSamples) const {
        return awaitCondition(std::chrono::seconds(5), [this, output, nSamples] { return static_cast<std::size_t>(sinks[output]->_nSamplesProduced) >= nSamples; });
    }
};

/// consumes the messages `port` holds: `true` if one is an error from `endpoint` (a bare function name, as GR4's blocks give it) whose text contains `text`
[[nodiscard]] bool receivedError(gr::MsgPortIn& port, std::string_view endpoint, std::string_view text) {
    auto       messages = port.streamReader().get(port.streamReader().available());
    const bool found    = std::ranges::any_of(messages, [&](const gr::Message& message) {
        const auto payload = gr::message::data(message);
        return !payload.has_value() && gr::message::endpoint(message) == endpoint && payload.error().message.contains(text);
    });
    std::ignore         = messages.consume(messages.size());
    return found;
}

[[nodiscard]] bool hasSampleRateTag(const BulkTagSink<std::int16_t>& sink, std::size_t index, float sampleRate) {
    return std::ranges::any_of(sink._tags, [&](const auto& tag) { return tag.index == index && tag.map.contains(gr::tag::kSampleRate) && tag.map.template value_or<float>(gr::tag::kSampleRate, 0.f) == sampleRate; });
}

const boost::ut::suite<"input range: the model's next larger one"> rangeTests = [] {
    using namespace boost::ut;

    "a range the model lacks becomes its next larger one, the largest above it, ±5 V for a value that is no range"_test = [] {
        for (const auto& [requested, expected] : std::vector<std::pair<float, float>>{{1.5f, 2.f}, {1.f, 1.f}, {0.1f, 0.1f}, {0.0099f, 0.01f}, {0.011f, 0.02f}, {150.f, 200.f}, {300.f, 200.f}, {0.f, 5.f}, {-1.f, 5.f}, {std::numeric_limits<float>::quiet_NaN(), 5.f}}) {
            expect(eq(supportedRange<Picoscope4000a>(requested), expected)) << std::format("requested ±{} V", requested); // 4000A: ±10 mV … ±200 V, 1-2-5 steps
        }
    };

    "an unsupported channel range is replaced by the next larger one: the setting, the device and the signal info read it"_test = [] {
        // dal024: channel_ranges {5, 1.5} set ±5 V on the hardware, but the scaling used 1.5 V: a 0.6 V input read as 0.18 V
        simulatedDevice().reset({.streamingChunks = {1000UZ}});
        BlockHarness<float> harness({{"sample_rate", 1e5f}, {"channel_ids", std::vector<std::string>{"A", "B"}}, {"channel_ranges", std::vector<float>{5.f, 1.5f}}});
        expect(harness.picoscope->channel_ranges.value == std::vector<float>{5.f, 2.f}) << "the setting";
        const std::optional<gr::pmt::Value> active       = harness.picoscope->settings().get("channel_ranges");
        const auto                          activeRanges = active ? gr::pmt::convert_safely<gr::Tensor<float>>(*active) : std::unexpected(std::string{"not set"});
        expect(activeRanges.has_value() && std::ranges::equal(*activeRanges, std::vector<float>{5.f, 2.f})) << "the active setting (what settings().get() reports)";
        harness.run();
        expect(harness.awaitSamples(1UZ, 1000UZ)) << "no samples" << fatal;
        harness.stop();
        expect(simulatedDevice().state.channels.at(1).range == static_cast<int>(PICO_X1_PROBE_2V)) << "the device's range of B";
        const auto signalMax = std::ranges::find_if(harness.sinks[1]->_tags, [](const auto& tag) { return tag.map.contains(gr::tag::kSignalMax); });
        expect(signalMax != harness.sinks[1]->_tags.end()) << "no signal info on B" << fatal;
        expect(eq(signalMax->map.template value_or<float>(gr::tag::kSignalMax, 0.f), 2.f)) << "signal_max of B";
    };
};

const boost::ut::suite<"timebase: nearest sampling interval"> timebaseTests = [] {
    using namespace boost::ut;
    struct Case {
        std::string_view family;
        float            requested;
        std::uint32_t    timebase; // expected, from the programmer's guide tables
        double           actual;   // Hz
    };
    const auto check = [](const Case& c, const std::expected<TimebaseResult, Error>& result) {
        expect(result.has_value() >> fatal) << c.family;
        expect(eq(result->timebase, c.timebase)) << std::format("{} at {} Hz", c.family, c.requested);
        expect(le(std::abs(static_cast<double>(result->actualFreq) - c.actual), c.actual * 1e-6)) << std::format("{} at {} Hz: actual {} Hz", c.family, c.requested, result->actualFreq);
    };

    "4000A: tS = (n + 1) / 80 MHz, nearest interval, clamped to the 32-bit timebase"_test = [&] {
        for (const Case& c : {Case{"4000A", 80e6f, 0U, 80e6}, Case{"4000A", 20e6f, 3U, 20e6}, Case{"4000A", 1234567.f, 64U, 1230769.230769}, Case{"4000A", 83000.f, 963U, 82987.551867}, Case{"4000A", 1000.f, 79999U, 1000.}, Case{"4000A", 0.01f, 4294967295U, 0.018626451}}) {
            check(c, Picoscope4000a::convertSampleRateToTimebase(c.requested));
        }
    };

    "3000A: 2^n / 1 GHz below n = 3, (n - 2) / 125 MHz from n = 3"_test = [&] {
        for (const Case& c : {Case{"3000A", 1e9f, 0U, 1e9}, Case{"3000A", 600e6f, 1U, 500e6}, Case{"3000A", 200e6f, 2U, 250e6}, Case{"3000A", 1e6f, 127U, 1e6}, Case{"3000A", 0.01f, 4294967295U, 0.029103830}}) {
            check(c, Picoscope3000a::convertSampleRateToTimebase(c.requested));
        }
    };

    "6000: 2^n / 5 GHz below n = 5, (n - 4) / 156.25 MHz from n = 5"_test = [&] {
        for (const Case& c : {Case{"6000", 5e9f, 0U, 5e9}, Case{"6000", 200e6f, 5U, 156.25e6}, Case{"6000", 1e6f, 160U, 1001602.564103}}) {
            check(c, Picoscope6000::convertSampleRateToTimebase(c.requested));
        }
    };

    "5000A: the timebases of each resolution, as the programmer's guide gives them"_test = [&] {
        struct ResolutionCase {
            Picoscope5000a::DeviceResolutionType resolution;
            Case                                 c;
        };
        for (const auto& [resolution, c] : {ResolutionCase{PS5000A_DR_8BIT, {"5000A 8-bit: 2^n / 1 GHz for n = 0..2", 1e9f, 0U, 1e9}},                                                                                              //
                 ResolutionCase{PS5000A_DR_8BIT, {"5000A 8-bit: (n - 2) / 125 MHz from n = 3", 100e6f, 3U, 125e6}},                                                                                                                 //
                 ResolutionCase{PS5000A_DR_8BIT, {"5000A 8-bit", 1e6f, 127U, 1e6}},                                                                                                                                                 //
                 ResolutionCase{PS5000A_DR_12BIT, {"5000A 12-bit: 2^n / 1 GHz for n = 1..3", 1e9f, 1U, 500e6}},                                                                                                                     //
                 ResolutionCase{PS5000A_DR_12BIT, {"5000A 12-bit", 200e6f, 2U, 250e6}},                                                                                                                                             //
                 ResolutionCase{PS5000A_DR_12BIT, {"5000A 12-bit: (n - 3) / 62.5 MHz from n = 4", 400e3f, 159U, 400641.025641}}, ResolutionCase{PS5000A_DR_15BIT, {"5000A 15-bit: (n - 2) / 125 MHz from n = 3", 1e9f, 3U, 125e6}}, //
                 ResolutionCase{PS5000A_DR_15BIT, {"5000A 15-bit", 1e6f, 127U, 1e6}},                                                                                                                                               //
                 ResolutionCase{PS5000A_DR_16BIT, {"5000A 16-bit: (n - 3) / 62.5 MHz from n = 4", 1e9f, 4U, 62.5e6}},                                                                                                               //
                 ResolutionCase{PS5000A_DR_16BIT, {"5000A 16-bit", 500e3f, 128U, 500e3}}}) {
            const auto layout = Picoscope5000a::timebaseLayout(resolution);
            expect(layout.has_value() >> fatal) << c.family;
            check(c, detail::nearestTimebase(*layout, c.requested));
        }
    };
};

const boost::ut::suite<"simulated driver: PicoscopeWrapper"> wrapperTests = [] {
    using namespace boost::ut;

    "streaming delivers every sample of each enabled channel once, in acquisition order"_test = [] {
        constexpr std::size_t kTotal = 50'000UZ;
        simulatedDevice().reset({.streamingChunks = {700UZ, 0UZ, 1300UZ, 2048UZ}, .streamingTotal = kTotal}); // crosses the 16384-sample overview buffer end
        PicoscopeWrapper<Simulated4000a> scope("", false);
        scope.configureChannel(kChannelB, ChannelConfig{.enable = true});
        scope.configureChannel(kChannelD, ChannelConfig{.enable = true});
        scope.startStreamingAcquisition(1e6f);

        const auto received = pollWrapper(scope, 1000UZ, [](const auto& data) { return data.size() == 2UZ && data[0].size() >= kTotal; });

        expect(eq(received.size(), 2UZ) >> fatal);
        for (const auto& [position, channel] : std::array{std::pair{0UZ, kChannelB}, std::pair{1UZ, kChannelD}}) {
            expect(eq(received[position].size(), kTotal));
            std::size_t mismatches = 0UZ;
            for (std::size_t i = 0UZ; i < received[position].size(); ++i) {
                const DecodedSample sample = decodeSample(received[position][i]);
                mismatches += (sample.channel != channel || sample.rest != i % 4096UZ) ? 1UZ : 0UZ;
            }
            expect(eq(mismatches, 0UZ)) << std::format("channel {} at data position {}", channel, position);
        }
    };

    "rapid block with one capture delivers pre- and post-trigger samples of each enabled channel"_test = [] {
        constexpr std::size_t kPre  = 10UZ;
        constexpr std::size_t kPost = 90UZ;
        simulatedDevice().reset();
        PicoscopeWrapper<Simulated4000a> scope("", false);
        scope.configureChannel(kChannelB, ChannelConfig{.enable = true});
        scope.configureChannel(kChannelD, ChannelConfig{.enable = true});
        scope.startTriggeredAcquisition(1e6f, kPre, kPost, 1UZ, [] {});

        const auto received = pollWrapper(scope, 100UZ, [](const auto& data) { return !data.empty() && !data[0].empty(); });

        expect(eq(received.size(), 2UZ) >> fatal);
        for (const auto& [position, channel] : std::array{std::pair{0UZ, kChannelB}, std::pair{1UZ, kChannelD}}) {
            expect(eq(received[position].size(), kPre + kPost));
            for (std::size_t i = 0UZ; i < received[position].size(); ++i) {
                const DecodedSample sample = decodeSample(received[position][i]);
                expect(eq(sample.channel, channel) && eq(sample.capture(), 0U) && eq(sample.indexInCapture(), i)) << std::format("channel {} sample {}", channel, i);
            }
        }
    };

    "rapid block with one channel acquired disables the others and has a segment's whole memory for its capture"_test = [] {
        // a segment's memory is shared by the enabled channels; at power-on all eight are enabled
        constexpr std::size_t kPre = 1000UZ, kPost = 4000UZ;
        simulatedDevice().reset({.memorySamples = 8000U});
        PicoscopeWrapper<Simulated4000a> scope("", false);
        scope.configureChannel(kChannelB, ChannelConfig{.enable = true});
        scope.startTriggeredAcquisition(1e6f, kPre, kPost, 1UZ, [] {});

        const auto received = pollWrapper(scope, 100UZ, [](const auto& data) { return !data.empty() && !data[0].empty(); });

        expect(eq(received.size(), 1UZ) >> fatal);
        expect(eq(received[0].size(), kPre + kPost));
        const auto& channels = simulatedDevice().state.channels;
        for (int channel = 0; channel < static_cast<int>(Simulated4000a::kNAnalogChannels); ++channel) {
            expect(channels.contains(channel) && channels.at(channel).enabled == (channel == static_cast<int>(kChannelB))) << std::format("channel {}", channel);
        }
    };

    "rapid block rejects a capture larger than each enabled channel's share of a segment, naming the share"_test = [] {
        simulatedDevice().reset({.memorySamples = 8000U});
        PicoscopeWrapper<Simulated4000a> scope("", false);
        scope.configureChannel(kChannelB, ChannelConfig{.enable = true});
        scope.configureChannel(kChannelD, ChannelConfig{.enable = true});
        scope.startTriggeredAcquisition(1e6f, 1000UZ, 4000UZ, 1UZ, [] {}); // 5000 samples per channel, 4000 each for two

        std::optional<Error> error;
        for (std::size_t poll = 0UZ; poll < 100UZ && !error; ++poll) {
            if (const auto result = scope.poll([](std::span<std::span<const std::int16_t>>, std::int16_t) {}); !result.has_value()) {
                error = result.error();
            }
        }
        expect(error.has_value() >> fatal) << "accepted";
        expect(error->getDescription().contains("4000 = 8000 / 2 enabled channels")) << std::format("error: {}", error->getDescription());
        expect(eq(simulatedDevice().callCount("runBlock"), 0UZ)) << "the device was armed with it";
    };

    "rapid block with three captures delivers each capture's own samples on each channel"_test = [] {
        constexpr std::size_t kCaptures = 3UZ;
        simulatedDevice().reset();
        PicoscopeWrapper<Simulated4000a> scope("", false);
        scope.configureChannel(kChannelB, ChannelConfig{.enable = true});
        scope.configureChannel(kChannelD, ChannelConfig{.enable = true});
        scope.startTriggeredAcquisition(1e6f, 10UZ, 90UZ, kCaptures, [] {});

        const std::vector<Capture> captures = pollCaptures(scope, kCaptures);

        expect(eq(captures.size(), kCaptures) >> fatal);
        for (std::size_t capture = 0UZ; capture < kCaptures; ++capture) {
            expect(eq(captures[capture].channels.size(), 2UZ) >> fatal);
            for (const auto& [position, channel] : std::array{std::pair{0UZ, kChannelB}, std::pair{1UZ, kChannelD}}) {
                expect(eq(captures[capture].channels[position].size(), 100UZ) >> fatal); // 10 pre + 90 post
                std::size_t mismatches = 0UZ;
                for (std::size_t i = 0UZ; i < captures[capture].channels[position].size(); ++i) {
                    const DecodedSample sample = decodeSample(captures[capture].channels[position][i]);
                    mismatches += (sample.channel != channel || sample.capture() != capture || sample.indexInCapture() != i) ? 1UZ : 0UZ;
                }
                expect(eq(mismatches, 0UZ)) << std::format("capture {} channel {}", capture, channel);
            }
        }
    };

    "rapid block hands each capture its own over-range bits"_test = [] {
        constexpr std::size_t kCaptures = 3UZ;
        simulatedDevice().reset({.captureOverRange = [](std::uint64_t capture) { return capture == 1U ? static_cast<std::int16_t>(1 << kChannelD) : std::int16_t{0}; }});
        PicoscopeWrapper<Simulated4000a> scope("", false);
        scope.configureChannel(kChannelB, ChannelConfig{.enable = true});
        scope.configureChannel(kChannelD, ChannelConfig{.enable = true});
        scope.startTriggeredAcquisition(1e6f, 10UZ, 90UZ, kCaptures, [] {});

        const std::vector<Capture> captures = pollCaptures(scope, kCaptures);

        expect(eq(captures.size(), kCaptures) >> fatal);
        expect(eq(captures[0].overRange, std::int16_t{0}) && eq(captures[1].overRange, static_cast<std::int16_t>(1 << kChannelD)) && eq(captures[2].overRange, std::int16_t{0}));
    };

    "rapid block stopped before its first capture completes arms again once resumed"_test = [] {
        simulatedDevice().reset({.capturesPerArm = 0U}); // the first arm never completes
        PicoscopeWrapper<Simulated4000a> scope("", false);
        scope.configureChannel(kChannelB, ChannelConfig{.enable = true});
        scope.startTriggeredAcquisition(1e6f, 10UZ, 90UZ, 1UZ, [] {});
        expect(pollCaptures(scope, 1UZ, 5UZ).empty()) << "armed, nothing captured";
        scope.setPaused(true);
        expect(pollCaptures(scope, 1UZ, 5UZ).empty()) << "stopped with no capture";
        {
            std::scoped_lock lock(simulatedDevice().mutex);
            simulatedDevice().config.capturesPerArm = std::numeric_limits<std::uint32_t>::max();
        }
        scope.setPaused(false);

        expect(eq(pollCaptures(scope, 1UZ).size(), 1UZ)) << "armed again after the stop";
        expect(ge(simulatedDevice().callCount("runBlock"), 2UZ));
    };

    "rapid block with digital ports delivers each capture's own digital word"_test = [] {
        constexpr std::size_t kCaptures = 2UZ;
        constexpr std::size_t kSamples  = 100UZ;
        simulatedDevice().reset();
        PicoscopeWrapper<Simulated3000a> scope("", false);
        scope.configureChannel(0UZ, ChannelConfig{.enable = true});
        scope.startTriggeredAcquisition(1e6f, 10UZ, kSamples - 10UZ, kCaptures, [] {}, true);

        const std::vector<Capture> captures = pollCaptures(scope, kCaptures);

        expect(eq(captures.size(), kCaptures) >> fatal);
        for (std::size_t capture = 0UZ; capture < kCaptures; ++capture) {
            expect(eq(captures[capture].channels.size(), 2UZ) >> fatal) << "channel A and the digital word";
            const auto& digital    = captures[capture].channels[1];
            std::size_t mismatches = 0UZ;
            for (std::size_t i = 0UZ; i < digital.size(); ++i) {
                mismatches += static_cast<std::uint16_t>(digital[i]) != static_cast<std::uint16_t>(capture * 256U + i) ? 1UZ : 0UZ;
            }
            expect(eq(digital.size(), kSamples) && eq(mismatches, 0UZ)) << std::format("capture {}", capture);
        }
    };

    "a unit on USB power that completes opening with the power-supply status is read as any other: its maximum value and model"_test = [] {
        simulatedDevice().reset({.powerSupplyMissing = true});
        PicoscopeWrapper<Simulated5000a> scope("", false);
        expect(awaitCondition(std::chrono::seconds(5), [&scope] { return scope.poll().has_value() && scope.ready(); })) << "not opened" << fatal;
        expect(eq(simulatedDevice().callCount("changePowerSource"), 1UZ));
        expect(eq(simulatedDevice().callCount("maximumValue"), 1UZ)) << "the trigger threshold and the scaling use the default";
        expect(eq(scope.getDeviceInfo().model, std::string{"Simulated MSO"}));
    };

    "a driver that completes opening at once does not reach wrapper members that are not constructed yet"_test = [] {
        simulatedDevice().reset({.openProgressPolls = 0UZ});
        PicoscopeWrapper<Simulated4000a> scope("", false);
        expect(scope.poll().has_value());
        expect(eq(scope.getDeviceInfo().model, std::string{"Simulated MSO"}));
    };
};

const boost::ut::suite<"simulated driver: Picoscope block lifecycle"> lifecycleTests = [] {
    using namespace boost::ut;
    const gr::property_map kStreamingSettings{{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"B", "D"}}, {"channel_ranges", std::vector<float>{5.f, 5.f}}};

    "two wrappers on one PicoScope share its open, and the second acquisition is refused with a clear error"_test = [] {
        simulatedDevice().reset();
        PicoscopeWrapper<Simulated4000a> first("", false);
        PicoscopeWrapper<Simulated4000a> second("", false);
        expect(eq(simulatedDevice().callCount("openUnitAsync"), 1UZ)) << "opened twice: the driver refuses a second open of a unit in use";
        const auto firstPoll  = first.poll();
        const auto secondPoll = second.poll();
        expect(firstPoll.has_value()) << "the first acquisition holds the unit";
        expect(!secondPoll.has_value() && secondPoll.error().getDescription().contains("already acquiring")) << "the second acquisition was not refused";
    };

    "two PicoScopes of one family streaming at once never call into the driver library together"_test = [] {
        const std::array serials{unusedSimulatedSerial(), unusedSimulatedSerial()};
        for (const std::string& serial : serials) {
            simulatedDevice(serial).reset({.streamingChunks = {1000UZ}, .pollDelay = std::chrono::milliseconds(1)}); // each poll stays in the driver: overlaps are certain unless serialised
        }
        Simulated4000a::libraryOverlaps() = 0UZ;
        gr::Graph                                 graph;
        std::array<BulkTagSink<std::int16_t>*, 2> sinks{};
        for (std::size_t i = 0UZ; i < serials.size(); ++i) {
            auto& block = graph.emplaceBlock<Picoscope<std::int16_t, Simulated4000a>>({{"serial_number", serials[i]}, {"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
            sinks[i]    = std::addressof(graph.emplaceBlock<BulkTagSink<std::int16_t>>({{"log_samples", false}, {"log_tags", false}}));
            expect(graph.connect<"out#0", "in">(block, *sinks[i], gr::EdgeParameters{.minBufferSize = kBlockBufferSize}).has_value()) << fatal;
        }
        RunningGraph running;
        running.run(std::move(graph));
        expect(awaitCondition(std::chrono::seconds(5), [&] { return sinks[0]->_nSamplesProduced >= 20'000U && sinks[1]->_nSamplesProduced >= 20'000U; })) << "both stream";
        running.stop();
        expect(eq(Simulated4000a::libraryOverlaps().load(), 0UZ)) << "calls of the two units overlapped";
    };

    "a PicoScope closes when the last block holding it goes, not before"_test = [] {
        simulatedDevice().reset();
        std::optional<PicoscopeWrapper<Simulated4000a>> first(std::in_place, "", false);
        std::optional<PicoscopeWrapper<Simulated4000a>> second(std::in_place, "", false);
        expect(first->poll().has_value() && first->ready()) << fatal;
        first.reset();
        expect(eq(simulatedDevice().callCount("closeUnit"), 0UZ)) << "closed while another block holds it";
        second.reset();
        expect(eq(simulatedDevice().callCount("closeUnit"), 1UZ)) << "not closed by its last holder";
    };

    "a wrapper destroyed before its open completed closes nothing"_test = [] {
        simulatedDevice().reset({.openProgressPolls = 1000UZ}); // the open never completes within the test
        {
            PicoscopeWrapper<Simulated4000a> scope("", false);
            std::ignore = scope.poll();
        }
        expect(eq(simulatedDevice().callCount("closeUnit"), 0UZ)) << "closed a handle the driver never returned (with two units, possibly another unit's)";
    };

    "stopping while a poll is inside the driver closes the unit only after that poll returned"_test = [&] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}, .pollDelay = std::chrono::milliseconds(30)}); // the worker spends most of its time inside the driver
        {
            BlockHarness<std::int16_t> harness(kStreamingSettings);
            harness.run();
            expect(harness.awaitSamples(0UZ, 3000UZ)) << "no samples" << fatal;
            harness.stop();
            expect(eq(simulatedDevice().state.callsAfterClose, 0UZ)) << "driver calls after closeUnit";
            expect(eq(simulatedDevice().callCount("closeUnit"), 1UZ));
        }
        expect(eq(simulatedDevice().state.callsAfterClose, 0UZ) && eq(simulatedDevice().callCount("closeUnit"), 1UZ)) << "the destroyed block called into the closed driver, or closed the unit again";
    };

    "a driver that keeps failing makes the block report it and stop"_test = [&] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}, .fault = [](std::string_view call, std::size_t nthCall) { return call == "getStreamingLatestValues" && nthCall >= 3UZ ? PICO_DRIVER_FUNCTION : PICO_OK; }});
        BlockHarness<std::int16_t> harness(kStreamingSettings);
        harness.run();
        expect(awaitCondition(std::chrono::seconds(10), [&] { return gr::lifecycle::isShuttingDown(harness.picoscope->state()); })) << "the block did not stop";
        expect(awaitCondition(std::chrono::seconds(5), [] { return simulatedDevice().callCount("closeUnit") >= 1UZ; })) << "the unit is closed"; // `stop()` follows the state change
        expect(awaitCondition(std::chrono::seconds(5), [&] { return harness.sinks[0]->state() == gr::lifecycle::State::STOPPED; })) << "downstream did not receive end-of-stream";
        harness.stop();
    };

    "a transient driver error is retried and the acquisition continues"_test = [&] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}, .fault = [](std::string_view call, std::size_t nthCall) { return call == "getStreamingLatestValues" && (nthCall == 3UZ || nthCall == 4UZ) ? PICO_DRIVER_FUNCTION : PICO_OK; }});
        BlockHarness<std::int16_t> harness(kStreamingSettings);
        harness.run();
        expect(harness.awaitSamples(0UZ, 10'000UZ)) << "no samples after the retry" << fatal;
        expect(gr::lifecycle::isActive(harness.picoscope->state())) << "still acquiring";
        harness.stop();
    };

    sensitive() / "a driver busy for several polls in a row is polled again at once: the stream continues without a gap"_test = [] {
        // a real-time device at 1 MS/s with a 0.1 s FIFO; the driver answers four polls in a row with PICO_BUSY, as a 4824A does under load
        // (sensitive: a host stalling for 0.1 s overruns the FIFO)
        simulatedDevice().reset({.signal = counterSignal(0UZ, 1UZ), .fault = [](std::string_view call, std::size_t nthCall) { return call == "getStreamingLatestValues" && nthCall >= 50UZ && nthCall < 54UZ ? PICO_BUSY : PICO_OK; }, .deviceFifoSamples = 100'000U});
        BlockHarness<std::int16_t> harness({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A", "B"}}, {"channel_ranges", std::vector<float>{5.f}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 500'000UZ)) << "the acquisition stopped" << fatal;
        harness.stop();
        expect(ge(simulatedDevice().callCount("getStreamingLatestValues"), 54UZ)) << "the driver was busy";
        const auto& samples = harness.sinks[0]->_samples;
        expect(eq(std::ranges::count(samples, kCorruptSample), 0)) << "corrupted samples: the FIFO overran while the driver was not polled";
        expect(eq(unexplainedGaps(samples, harness.sinks[1]->_samples, harness.sinks[0]->_tags), 0UZ)) << "gaps without an n_dropped_samples tag of their size";
        expect(eq(droppedSamplesAt(harness.sinks[0]->_tags).size(), 0UZ)) << "samples dropped";
    };

    "a block acquiring one channel disables the others, so the device streams at a rate it sustains for one channel only"_test = [] {
        // the device sustains 2 MS/s summed over its enabled channels; at power-on all eight are enabled
        simulatedDevice().reset({.streamingChunks = {1000UZ}, .maxStreamingRate = 2e6});
        BlockHarness<std::int16_t> harness({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 20'000UZ)) << "no samples: the device refused the rate" << fatal;
        harness.stop();
        const auto& channels = simulatedDevice().state.channels;
        for (int channel = 1; channel < static_cast<int>(Simulated4000a::kNAnalogChannels); ++channel) {
            expect(channels.contains(channel) && !channels.at(channel).enabled) << std::format("channel {} left enabled", channel);
        }
    };

    "a model with fewer channels than its family acquires: a channel it lacks needs no disabling"_test = [] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}, .modelChannels = 4UZ});
        BlockHarness<std::int16_t> harness({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 20'000UZ)) << "no samples" << fatal;
        harness.stop();
    };

    "a 4-channel PicoScope on USB power acquires: the channels it cannot power refuse even their disabling"_test = [] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}, .usbPoweredChannels = 2UZ});
        BlockHarness<std::int16_t> harness({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 20'000UZ)) << "no samples" << fatal;
        harness.stop();
    };

    "a model of a mixed-signal family without digital inputs acquires: its digital ports are never touched"_test = [] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}, .digitalPorts = false}); // a 5444B: its driver throws on a digital-port call
        BlockHarness<std::int16_t, Simulated5000a> harness({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 20'000UZ)) << "no samples" << fatal;
        harness.stop();
        expect(eq(simulatedDevice().callCount("setDigitalPorts"), 0UZ));
    };

    "a streaming block reports a small output buffer only on outputs that carry data"_test = [] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}});
        gr::Graph graph;
        auto&     picoscope = graph.emplaceBlock<Picoscope<std::int16_t, Simulated4000a>>({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A", "B"}}, {"channel_ranges", std::vector<float>{5.f}}});
        auto&     sinkA     = graph.emplaceBlock<BulkTagSink<std::int16_t>>({{"log_samples", false}, {"log_tags", false}});
        auto&     sinkB     = graph.emplaceBlock<BulkTagSink<std::int16_t>>({{"log_samples", false}, {"log_tags", false}});
        expect(graph.connect<"out#0", "in">(picoscope, sinkA, gr::EdgeParameters{.minBufferSize = kBlockBufferSize}).has_value()) << fatal;
        expect(graph.connect<"out#1", "in">(picoscope, sinkB, gr::EdgeParameters{.minBufferSize = 4096UZ}).has_value()) << fatal; // carries data: too small
        // out#2..7 and digitalOut stay unconnected: they carry nothing

        RunningGraph  running;
        gr::MsgPortIn fromScheduler;
        expect(running.scheduler.msgOut.connect(fromScheduler).has_value()) << fatal;
        running.run(std::move(graph));
        expect(awaitCondition(std::chrono::seconds(5), [&] { return sinkA._nSamplesProduced >= 5000UZ; })) << "no samples";
        running.stop();

        std::vector<std::string> bufferWarnings;
        auto                     messages = fromScheduler.streamReader().get(fromScheduler.streamReader().available());
        for (const auto& message : messages) {
            if (const auto payload = gr::message::data(message); !payload.has_value() && payload.error().message.contains("the hold-back and a driver chunk need")) {
                bufferWarnings.push_back(payload.error().message);
            }
        }
        std::ignore         = messages.consume(messages.size());
        const bool onlyOut1 = bufferWarnings.size() == 1UZ && bufferWarnings.front().contains("out[1]");
        expect(onlyOut1) << std::format("{}", bufferWarnings);
    };

    "timing samples are consumed, so the timing source never stalls"_test = [](const gr::property_map& settings) {
        constexpr gr::Size_t kTimingSamples = 1'000'000U; // far more than the timing edge's buffer holds
        simulatedDevice().reset({.streamingChunks = {1000UZ}});
        BlockHarness<std::int16_t> harness(settings, {}, kTimingSamples);
        harness.run();
        expect(awaitCondition(std::chrono::seconds(10), [&] { return harness.timingSource->_nSamplesProduced >= kTimingSamples; })) << std::format("timing source stalled at {} samples with {}", harness.timingSource->_nSamplesProduced, settings);
        harness.stop();
    } | std::vector<gr::property_map>{kStreamingSettings, {{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A", "b"}}, {"channel_ranges", std::vector<float>{5.f, 5.f}}}}; // valid, and an id the model lacks: nothing is acquired

    "timing samples are consumed while an output is full, so the timing source never stalls"_test = [] {
        constexpr std::size_t kTimingEdgeSamples = 65536UZ; // the timing edge's default buffer
        simulatedDevice().reset({.streamingChunks = {1000UZ}});
        gr::Graph graph;
        auto&     picoscope = graph.emplaceBlock<Picoscope<std::int16_t, Simulated4000a>>({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        auto&     stalled   = graph.emplaceBlock<StallingSink<std::int16_t>>({{"stall_after", gr::Size_t{1000U}}});
        auto&     timing    = graph.emplaceBlock<gr::testing::TagSource<std::uint8_t, gr::testing::ProcessFunction::USE_PROCESS_BULK>>({{"n_samples_max", gr::Size_t{0U}}, {"mark_tag", false}}); // endless
        expect(graph.connect<"out#0", "in">(picoscope, stalled, gr::EdgeParameters{.minBufferSize = kBlockBufferSize}).has_value()) << fatal;
        expect(graph.connect<"out", "timingIn">(timing, picoscope).has_value()) << fatal;

        RunningGraph running;
        running.run(std::move(graph));
        expect(awaitCondition(std::chrono::seconds(5), [&] { return stalled._stalled.load() && picoscope.out[0].streamWriter().available() == 0UZ; })) << "out#0 did not fill" << fatal;
        std::this_thread::sleep_for(std::chrono::milliseconds(500)); // the polls in flight when it filled have ended
        const std::size_t atFull = timing._nSamplesProduced;
        expect(awaitCondition(std::chrono::seconds(5), [&] { return timing._nSamplesProduced >= atFull + 4UZ * kTimingEdgeSamples; })) << std::format("timing source stalled at {} samples, {} after out#0 had been full for 0.5 s", timing._nSamplesProduced, timing._nSamplesProduced - atFull);
        stalled._gateOpen = true;
        running.stop();
    };

    "a streaming block keeps acquiring after a finite timing source ended"_test = [&] {
        constexpr gr::Size_t kTimingSamples = 1000U;
        simulatedDevice().reset({.streamingChunks = {1000UZ}});
        BlockHarness<std::int16_t> harness(kStreamingSettings, {}, kTimingSamples);
        harness.run();
        expect(awaitCondition(std::chrono::seconds(5), [&] { return harness.timingSource->state() == gr::lifecycle::State::STOPPED; })) << "the timing source did not end" << fatal;
        const std::size_t atTimingEnd = harness.sinks[0]->_nSamplesProduced;
        expect(harness.awaitSamples(0UZ, atTimingEnd + 50'000UZ)) << std::format("acquisition stopped with the timing source at {} samples", atTimingEnd);
        harness.stop();
    };

    "streaming output stays continuous across many wraps of the output buffer, on either ring GR4 builds"_test = [&] {
        // a graph edge's ring is on the heap by default (`Graph::applyEdgeConnection`, `std::pmr::get_default_resource()`): it mirrors only
        // published samples across its wrap, so samples written past the published ones are lost there; the double-mapped ring keeps them
        constexpr std::size_t kSamples = 10UZ * kBlockBufferSize; // ten wraps; the block holds back matcher_hold_back · fs = 40 000 samples
        for (const auto& [ring, resource] : {std::pair<std::string_view, std::pmr::memory_resource*>{"heap (the default)", std::pmr::get_default_resource()}, {"double-mapped", gr::double_mapped_memory_resource::defaultAllocator()}}) {
            simulatedDevice().reset({.streamingChunks = {1000UZ}, .signal = counterSignal(kChannelB, kChannelD)});
            BlockHarness<std::int16_t> harness(kStreamingSettings, {}, 0U, {}, resource);
            harness.run();
            expect(harness.awaitSamples(0UZ, kSamples)) << ring << ": not enough samples" << fatal;
            harness.stop();
            expect(eq(unexplainedGaps(harness.sinks[0]->_samples, harness.sinks[1]->_samples, harness.sinks[0]->_tags), 0UZ)) << ring << ": gaps without an n_dropped_samples tag of their size";
        }
    };

    "a streaming block given a digital trigger its model lacks keeps acquiring, without triggers"_test = [&] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}});
        gr::property_map settings = kStreamingSettings;
        settings.insert_or_assign("trigger_source", std::string{"DI1"}); // the 4000A has no digital inputs
        BlockHarness<std::int16_t> harness(settings);
        harness.run();
        expect(harness.awaitSamples(0UZ, 20'000UZ)) << "the acquisition stopped";
        harness.stop();
    };

    "a streaming block stopped and started again acquires its configured channels and opens the new run with signal info"_test = [&] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}});
        BlockHarness<std::int16_t> harness(kStreamingSettings);
        harness.run();
        expect(harness.awaitSamples(0UZ, 5000UZ)) << "no samples in the first run" << fatal;
        harness.stop();
        const std::size_t firstRun = harness.sinks[0]->_nSamplesProduced;

        harness.run();
        expect(harness.awaitSamples(0UZ, firstRun + 5000UZ)) << "no samples in the second run";
        harness.stop();

        const auto& sinkB = *harness.sinks[0];
        expect(!sinkB._samples.empty()) << "no samples in the second run" << fatal;
        expect(eq(decodeSample(sinkB._samples[0]).channel, kChannelB)) << "out#0 carries channel B";
        expect(hasSampleRateTag(sinkB, firstRun, 1e6f)) << "signal info on the first sample of the second run";
    };

    "changing sample_rate during a run publishes the samples acquired so far, restarts at the new rate and tags the first new sample"_test = [&] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}, .signal = counterSignal(kChannelB, kChannelD)});
        BlockHarness<std::int16_t> harness(kStreamingSettings);
        harness.run();
        expect(harness.awaitSamples(0UZ, 5000UZ)) << "no samples at the first rate" << fatal;
        gr::MsgPortOut toBlock; // as in production: the block stages the change on its own thread
        expect(toBlock.connect(harness.picoscope->msgIn).has_value()) << fatal;
        gr::emit<gr::message::Command::Set>(toBlock, {{"sample_rate", 2e6f}}, {.endpoint = gr::block::property::kStagedSetting, .serviceName = harness.picoscope->unique_name, .clientRequestID = "test"});
        expect(awaitCondition(std::chrono::seconds(5), [] { return simulatedDevice().callCount("runStreaming") >= 2UZ; })) << "the new rate never reached the driver";
        const std::size_t atRestart = harness.sinks[0]->_nSamplesProduced;
        expect(harness.awaitSamples(0UZ, atRestart + 5000UZ)) << "no samples at the new rate";
        harness.stop();

        const auto& sinkB = *harness.sinks[0];
        expect(eq(simulatedDevice().state.requestedInterval, 500'000U)) << "2 MS/s requested as 500000 ps";
        const auto restartTag = std::ranges::find_if(sinkB._tags, [](const auto& tag) { return tag.map.template value_or<float>(gr::tag::kSampleRate, 0.f) == 2e6f; });
        expect(restartTag != sinkB._tags.end()) << "signal info with the new rate" << fatal;
        const std::vector<std::uint64_t> counters        = sampleCounters(sinkB._samples, harness.sinks[1]->_samples);
        std::size_t                      discontinuities = 0UZ;
        for (std::size_t i = 1UZ; i < counters.size(); ++i) {
            discontinuities += counters[i] != counters[i - 1UZ] + 1U ? 1UZ : 0UZ;
        }
        expect(eq(discontinuities, 0UZ)) << "the driver's sample sequence continues across the restart";
    };
};

const boost::ut::suite<"simulated driver: Picoscope block rapid block"> rapidBlockTests = [] {
    using namespace boost::ut;
    using TDataSet = gr::DataSet<std::int16_t>;

    "rapid block flags over-range only on the capture and channel the driver reports"_test = [] {
        constexpr std::size_t kChannelA = 0UZ;
        constexpr std::size_t kCaptures = 3UZ;                                                                                                                                        // per arm; the block may arm more than once before it publishes
        simulatedDevice().reset({.captureOverRange = [](std::uint64_t capture) { return capture % kCaptures == 1U ? static_cast<std::int16_t>(1 << kChannelB) : std::int16_t{0}; }}); // the second capture of every arm
        BlockHarness<TDataSet> harness({{"sample_rate", 1e6f}, {"pre_samples", gr::Size_t{10}}, {"post_samples", gr::Size_t{90}}, {"n_captures", gr::Size_t{3}},                      //
            {"channel_ids", std::vector<std::string>{"A", "B"}}, {"channel_ranges", std::vector<float>{5.f, 5.f}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 3UZ) && harness.awaitSamples(1UZ, 3UZ)) << "no captures" << fatal;
        harness.stop();

        for (const auto& [position, channel] : std::array{std::pair{0UZ, kChannelA}, std::pair{1UZ, kChannelB}}) {
            const auto& dataSets = harness.sinks[position]->_samples;
            for (std::size_t capture = 0UZ; capture < kCaptures; ++capture) {
                const bool flagged  = !dataSets[capture].meta_information.empty() && isOverRange(dataSets[capture].meta_information[0]);
                const bool expected = capture % kCaptures == 1UZ && channel == kChannelB;
                expect(eq(flagged, expected)) << std::format("capture {} channel {}", capture, channel);
            }
        }
    };

    "rapid block digital DataSets carry a time axis of pre- plus post-trigger samples"_test = [] {
        simulatedDevice().reset();
        BlockHarness<TDataSet, Simulated3000a> harness({{"sample_rate", 1e6f}, {"pre_samples", gr::Size_t{10}}, {"post_samples", gr::Size_t{90}}, {"n_captures", gr::Size_t{1}}, //
            {"digital_port_enable", true}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        harness.run();
        expect(awaitCondition(std::chrono::seconds(5), [&] { return harness.digitalSink->_nSamplesProduced >= 1U; })) << "no digital DataSet" << fatal;
        harness.stop();

        const auto& dataSet = harness.digitalSink->_samples[0];
        expect(eq(dataSet.axis_values.size(), 1UZ) >> fatal);
        expect(eq(dataSet.axis_values[0].size(), 100UZ) >> fatal);
        expect(eq(dataSet.axis_values[0].front(), std::uint16_t{0}) && eq(dataSet.axis_values[0][10], std::uint16_t{10})) << "sample index from the capture's start (unsigned axis)";
    };

    struct ArmTagCase {
        std::string_view name;
        gr::Size_t       nTimingSamples; // 0: the timing source never ends
        bool             withTriggerTime;
    };
    "rapid block armed by a timing tag publishes captures"_test = [](const ArmTagCase& c) {
        simulatedDevice().reset();
        gr::property_map armTag{{gr::tag::kTriggerName, std::string{"CMD_BP_START"}}, {gr::tag::kContext, std::string{"FAIR.SELECTOR.C=1:S=1:P=1"}}};
        if (c.withTriggerTime) { // a valid timing tag: the capture is paired with it by host time
            armTag.insert_or_assign(gr::tag::kTriggerTime, static_cast<std::uint64_t>(detail::nowNs()));
        }
        BlockHarness<TDataSet> harness({{"sample_rate", 1e6f}, {"pre_samples", gr::Size_t{10}}, {"post_samples", gr::Size_t{90}}, {"n_captures", gr::Size_t{1}}, {"auto_arm", false}, //
                                           {"trigger_arm", "CMD_BP_START/FAIR.SELECTOR.C=1:S=1:P=1"}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}},
            {gr::testing::OwningTag{.index = 10UZ, .map = std::move(armTag)}}, c.nTimingSamples);
        harness.run();
        expect(harness.awaitSamples(0UZ, 1UZ)) << std::format("{}: no capture after the arm tag", c.name);
        harness.stop();
    } | std::vector<ArmTagCase>{{"in a running timing stream, without a trigger time", 0U, false}, {"the last tag of a finite timing source", 20U, false}, {"with a valid trigger time", 0U, true}};

    const auto timingTag           = [](std::string_view name) { return gr::property_map{{gr::tag::kTriggerName, std::string{name}}, {gr::tag::kContext, std::string{"FAIR.SELECTOR.C=1:S=1:P=1"}}}; };
    const auto armedByTimingBursts = [](std::vector<std::vector<gr::property_map>> bursts, std::shared_ptr<TimingBursts::Control>& control) {
        return BlockHarness<TDataSet>({{"sample_rate", 1e6f}, {"pre_samples", gr::Size_t{10}}, {"post_samples", gr::Size_t{90}}, {"n_captures", gr::Size_t{1}}, {"auto_arm", false}, //
                                          {"trigger_arm", "CMD_BP_START"}, {"trigger_disarm", "CMD_BP_STOP"}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}},
            {}, 0U, [&](gr::Graph& graph, BlockHarness<TDataSet>::TBlock& block) {
                auto& source            = graph.emplaceBlock<TimingBursts>();
                source._control->bursts = std::move(bursts);
                control                 = source._control;
                expect(graph.connect<"out", "timingIn">(source, block).has_value()) << fatal;
            });
    };

    "rapid block disarmed and armed again within one batch of timing tags keeps capturing"_test = [&] {
        simulatedDevice().reset();
        std::shared_ptr<TimingBursts::Control> bursts;
        BlockHarness<TDataSet>                 harness = armedByTimingBursts({{timingTag("CMD_BP_START")}, {timingTag("CMD_BP_STOP"), timingTag("CMD_BP_START")}}, bursts);
        harness.run();
        bursts->release();
        expect(harness.awaitSamples(0UZ, 1UZ)) << "no capture after the arm tag" << fatal;
        bursts->release(); // disarm, then arm again: one batch
        expect(awaitCondition(std::chrono::seconds(5), [] { return simulatedDevice().callCount("driverStop") >= 1UZ; })) << "the disarm did not end the acquisition" << fatal;
        const std::size_t afterDisarm = harness.sinks[0]->_nSamplesProduced;
        expect(harness.awaitSamples(0UZ, afterDisarm + 3UZ)) << std::format("armed again: captures continue (got {} after the disarm)", harness.sinks[0]->_nSamplesProduced - afterDisarm);
        harness.stop();
    };

    "rapid block given an arm window that closed within one batch of timing tags never arms the device for it"_test = [&] {
        simulatedDevice().reset();
        std::shared_ptr<TimingBursts::Control> bursts;
        BlockHarness<TDataSet>                 harness = armedByTimingBursts({{timingTag("CMD_BP_START"), timingTag("CMD_BP_STOP")}, {timingTag("CMD_BP_START")}}, bursts);
        harness.run();
        bursts->release(); // arm, then disarm: one batch, the window passed before the block read it
        expect(awaitCondition(std::chrono::seconds(5), [&] { return bursts->sent.load() == 1UZ && harness.picoscope->timingIn.streamReader().available() == 0UZ; })) << "the block did not read the batch" << fatal;
        const std::size_t polled = harness.picoscope->nAcquisitionPolls(); // an arm for the batch happens within the loop iteration after the one that read it
        expect(awaitCondition(std::chrono::seconds(5), [&] { return harness.picoscope->nAcquisitionPolls() >= polled + 2UZ; })) << "the acquisition loop stopped" << fatal;
        expect(eq(simulatedDevice().callCount("runBlock"), 0UZ)) << "the device was armed for a window that had closed";
        bursts->release(); // the next arm window
        expect(harness.awaitSamples(0UZ, 1UZ)) << "no capture after the next arm tag";
        harness.stop();
    };

    "a rapid block started before the graph runs (opening the unit early) opens it once and captures"_test = [] {
        simulatedDevice().reset();
        BlockHarness<TDataSet> harness({{"sample_rate", 1e6f}, {"pre_samples", gr::Size_t{10}}, {"post_samples", gr::Size_t{90}}, {"n_captures", gr::Size_t{1}}, {"auto_arm", true}, //
            {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        harness.picoscope->start(); // as `qa_Picoscope` does, so that the device's open time passes before the measurement
        harness.run();
        expect(harness.awaitSamples(0UZ, 2UZ)) << "no captures";
        harness.stop();
        expect(eq(simulatedDevice().callCount("openUnitAsync") + simulatedDevice().callCount("openUnit"), 1UZ)) << "the unit is opened once";
    };

    "rapid block with trigger_once ends the stream after its capture: runAndWait returns with the capture delivered"_test = [](float sampleRate) {
        simulatedDevice().reset();
        gr::Graph graph;
        auto&     picoscope = graph.emplaceBlock<Picoscope<TDataSet, Simulated4000a>>({{"sample_rate", sampleRate}, {"pre_samples", gr::Size_t{10}}, {"post_samples", gr::Size_t{90}}, {"n_captures", gr::Size_t{1}}, {"auto_arm", true}, {"trigger_once", true}, //
                {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        auto&     sink      = graph.emplaceBlock<BulkTagSink<TDataSet>>({{"log_samples", true}, {"log_tags", false}});
        expect(graph.connect<"out#0", "in">(picoscope, sink).has_value()) << fatal;
        gr::scheduler::Simple<gr::scheduler::ExecutionPolicy::singleThreaded> scheduler; // as `qa_Picoscope`: the graph runs on the calling thread until every block is done
        std::ignore                    = scheduler.exchange(std::move(graph));
        scheduler.house_keeping_policy = gr::HouseKeepPolicy::Light;
        std::atomic<bool> returned     = false;
        {
            std::jthread runner([&] {
                std::ignore = scheduler.runAndWait();
                returned    = true;
            });
            const bool   ended = awaitCondition(std::chrono::seconds(10), [&] { return returned.load(); });
            if (!ended) {
                std::ignore = scheduler.changeStateTo(gr::lifecycle::State::REQUESTED_STOP); // let the runner return
            }
            expect(ended) << "runAndWait did not return: downstream never received end-of-stream";
        }
        expect(eq(sink._nSamplesProduced, 1UZ)) << std::format("{} Hz: the capture reaches the sink before the graph ends, and no other: the rate put back as the one in use does not arm the device again", sampleRate);
    } | std::vector{1e6f, 1234567.f}; // a rate of the device, and one it rounds to 1230769.2 Hz (as the PicoScopes do)
};

/// the block's `sample_rate` as `settings().get()` reports it, once it is within `tolerance` of `expected` (2 s at most): the
/// acquisition loop applies what the block puts back at its next settings check
template<typename TBlock>
[[nodiscard]] float activeSampleRate(TBlock& block, float expected, float tolerance) {
    float rate  = 0.f;
    std::ignore = awaitCondition(std::chrono::seconds(2), [&] {
        const std::optional<gr::pmt::Value> active = block.settings().get("sample_rate");
        rate                                       = active ? active->template value_or<float>(0.f) : 0.f;
        return std::abs(rate - expected) <= tolerance;
    });
    return rate;
}

const boost::ut::suite<"simulated driver: Picoscope block sample rate"> sampleRateTests = [] {
    using namespace boost::ut;

    "a sample_rate above the family's fastest timebase is refused: the previous one is kept"_test = [] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}});
        BlockHarness<std::int16_t> harness({{"sample_rate", 1e10f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}}); // 4000A: 80 MS/s at most
        harness.run();
        expect(harness.awaitSamples(0UZ, 1000UZ)) << "no samples" << fatal;
        harness.stop();
        expect(eq(harness.picoscope->sample_rate.value, 10000.f)) << "the default kept";
    };

    "streaming tags the rate the driver samples at, not the requested one"_test = [] {
        // as measured on a 4824A against its own AWG: it streams at the longest interval of its 12.5 ns grid not above the requested one
        // (83 kHz: 963 · 12.5 ns = 12037.5 ns, 83073.7 Hz) and returns that interval truncated to the requested unit (in ns: 12037, 83077.2 Hz)
        simulatedDevice().reset({.streamingChunks = {1000UZ}, .streamingInterval = [](std::uint32_t requested, double secondsPerUnit) {
                                     const double gridIntervals = std::floor(static_cast<double>(requested) * secondsPerUnit / 12.5e-9);
                                     return static_cast<std::uint32_t>(std::floor(gridIntervals * 12.5e-9 / secondsPerUnit + 1e-6));
                                 }});
        BlockHarness<std::int16_t> harness({{"sample_rate", 83000.f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 1000UZ)) << "no samples" << fatal;
        expect(approx(activeSampleRate(*harness.picoscope, 80e6f / 963.f, 0.01f), 80e6f / 963.f, 0.01f)) << "sample_rate reads the rate used"; // put back by the running loop
        harness.stop();

        // GR4 itself forwards the `sample_rate` setting (the requested rate) as a tag at index 0; the block's signal info follows it there, so merged in order the actual rate wins
        const auto& tags = harness.sinks[0]->_tags;
        const auto  info = std::ranges::find_last_if(tags, [](const auto& tag) { return tag.index == 0UZ && tag.map.contains(gr::tag::kSampleRate); });
        expect(info.begin() != tags.end()) << "signal info" << fatal;
        expect(approx(info.begin()->map.template value_or<float>(gr::tag::kSampleRate, 0.f), 80e6f / 963.f, 0.01f)) << "83073.73 Hz";
        expect(eq(simulatedDevice().callCount("runStreaming"), 1UZ)) << "restarted for the rate it already uses";
    };

    "a setting that changes neither channels nor trigger, set while streaming, does not restart the stream"_test = [] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}});
        BlockHarness<std::int16_t> harness({{"sample_rate", 1e5f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}, {"trigger_source", std::string{"A"}}, {"trigger_threshold", 1.f}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 5000UZ)) << "no samples" << fatal;
        std::ignore = harness.picoscope->settings().set({{"signal_names", std::vector<std::string>{"beam current"}}});
        std::ignore = harness.picoscope->settings().activateContext();
        expect(awaitCondition(std::chrono::seconds(2), [&] { return harness.picoscope->settings().get("signal_names").has_value() && !harness.picoscope->settings().changed(); })) << "not applied" << fatal;
        expect(harness.awaitSamples(0UZ, static_cast<std::size_t>(harness.sinks[0]->_nSamplesProduced) + 5000UZ)) << "the acquisition stopped" << fatal;
        harness.stop();
        expect(eq(simulatedDevice().callCount("runStreaming"), 1UZ)) << "restarted for a setting the device does not use";
        const auto renamed = std::ranges::any_of(harness.sinks[0]->_tags, [](const auto& tag) { return tag.map.template value_or<std::string>(gr::tag::kSignalName, std::string{}) == "beam current"; });
        expect(renamed) << "the signal info carries the new name (was: kept the old one until a restart)";
    };

    "streaming inverts the digital word when digital_port_invert_output is set, as rapid block does"_test = [] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}, .digitalSignal = [](std::uint64_t, std::uint64_t index) { return static_cast<std::uint16_t>(index); }});
        BlockHarness<std::int16_t, Simulated3000a> harness({{"sample_rate", 1e5f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}, {"digital_port_enable", true}, {"digital_port_invert_output", true}});
        harness.run();
        expect(awaitCondition(std::chrono::seconds(5), [&] { return harness.digitalSink->_nSamplesProduced >= 1000U; })) << "no digital samples" << fatal;
        harness.stop();
        const auto& words = harness.digitalSink->_samples;
        expect(eq(words[0], std::uint16_t{0xFFFF})) << "word 0, inverted";
        expect(std::ranges::all_of(std::views::iota(1UZ, 1000UZ), [&](std::size_t k) { return static_cast<std::uint16_t>(words[k] + 1U) == words[k - 1]; })) << std::format("inverted counter descends: {} {} {}", words[0], words[1], words[2]);
    };

    "channels added while streaming: the held samples of the old channels are discarded, both channels stream on"_test = [] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}});
        BlockHarness<std::int16_t> harness({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 50'000UZ)) << "no samples" << fatal;
        std::ignore = harness.picoscope->settings().set({{"channel_ids", std::vector<std::string>{"A", "B"}}, {"channel_ranges", std::vector<float>{5.f, 5.f}}});
        std::ignore = harness.picoscope->settings().activateContext();
        expect(harness.awaitSamples(1UZ, 10'000UZ)) << "B does not stream" << fatal; // before: the flush copied B's held samples, which do not exist
        harness.stop();
        expect(ge(simulatedDevice().callCount("runStreaming"), 2UZ)) << "restarted for the new channel";
    };

    "a channel_ids entry the model lacks is reported and nothing is acquired, until the channels are valid"_test = [] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}});
        BlockHarness<std::int16_t> harness({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A", "b"}}, {"channel_ranges", std::vector<float>{5.f, 5.f}}}); // ids are upper case
        gr::MsgPortIn              fromScheduler;
        expect(harness.scheduler.msgOut.connect(fromScheduler).has_value()) << fatal;
        harness.run();
        expect(awaitCondition(std::chrono::seconds(5), [&] { return receivedError(fromScheduler, "configureDevice()", "Invalid channel name: b"); })) << "the invalid id is not reported" << fatal;
        expect(eq(simulatedDevice().callCount("runStreaming"), 0UZ)) << "acquired with an invalid channel";
        std::ignore = harness.picoscope->settings().set({{"channel_ids", std::vector<std::string>{"A", "B"}}});
        std::ignore = harness.picoscope->settings().activateContext();
        expect(harness.awaitSamples(1UZ, 10'000UZ)) << "valid channels do not stream" << fatal;
        harness.stop();
    };

    "rapid block given more channels while a capture is held back drops that capture, then captures on all channels"_test = [] {
        simulatedDevice().reset();
        BlockHarness<gr::DataSet<float>> harness({{"sample_rate", 1e6f}, {"pre_samples", gr::Size_t{10}}, {"post_samples", gr::Size_t{90}}, {"n_captures", gr::Size_t{1}}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 1UZ)) << "no capture" << fatal;
        std::ignore = harness.picoscope->settings().set({{"channel_ids", std::vector<std::string>{"A", "B"}}, {"channel_ranges", std::vector<float>{5.f, 5.f}}});
        std::ignore = harness.picoscope->settings().activateContext();
        expect(harness.awaitSamples(1UZ, 3UZ)) << "B does not capture" << fatal; // before: a capture held for A only was published on B too
        harness.stop();
    };

    "rapid block DataSets carry the nearest achievable rate and its time axis"_test = [] {
        constexpr double kActual = 80e6 / 65.0; // 4000A: 1234567 Hz requested, nearest timebase n = 64 → 80 MHz / 65
        simulatedDevice().reset();
        BlockHarness<gr::DataSet<float>> harness({{"sample_rate", 1234567.f}, {"pre_samples", gr::Size_t{10}}, {"post_samples", gr::Size_t{90}}, {"n_captures", gr::Size_t{1}}, //
            {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 1UZ)) << "no capture" << fatal;
        expect(approx(activeSampleRate(*harness.picoscope, static_cast<float>(kActual), 0.5f), static_cast<float>(kActual), 0.5f)) << "sample_rate reads the rate used"; // put back by the running loop
        harness.stop();

        const auto& dataSet = harness.sinks[0]->_samples[0];
        expect(eq(simulatedDevice().state.timebase, 64U)) << "timebase handed to the driver";
        expect(!dataSet.meta_information.empty() && approx(dataSet.meta_information[0].template value_or<float>(gr::tag::kSampleRate, 0.f), static_cast<float>(kActual), 0.5f)) << "meta sample_rate";
        expect(eq(dataSet.axis_values.size(), 1UZ) && eq(dataSet.axis_values[0].size(), 100UZ)) << fatal;
        expect(approx(dataSet.axis_values[0][11] - dataSet.axis_values[0][10], static_cast<float>(1.0 / kActual), 1e-12f)) << "time step 812.5 ns";
        expect(approx(dataSet.axis_values[0][0], static_cast<float>(-10.0 / kActual), 1e-10f)) << "pre-trigger start";
    };
};

/// the sample the conversion `y = s · (c · R / M − a) + o` gives for count `c` (decision: input-referred physical value)
[[nodiscard]] constexpr float expectedPhysical(std::int16_t c, float range, float maxCount, float analogOffset, float scale, float offset) { return scale * (static_cast<float>(c) * range / maxCount - analogOffset) + offset; }

const boost::ut::suite<"simulated driver: Picoscope block channel mapping and conversion"> conversionTests = [] {
    using namespace boost::ut;
    constexpr std::int16_t kMaxCount = 32512; // a device whose maximum count is not 32767 (6000, 5000A at 8 bit)
    // out#0 = D: ±2 V, analog offset 0.5 V, scale 2, offset 1; out#1 = B: ±5 V, no offsets
    const gr::property_map kSettings{{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"D", "B"}}, {"channel_ranges", std::vector<float>{2.f, 5.f}}, //
        {"channel_analog_offsets", std::vector<float>{0.5f, 0.f}}, {"signal_scales", std::vector<float>{2.f, 1.f}}, {"signal_offsets", std::vector<float>{1.f, 0.f}}};
    struct Channel {
        std::size_t output;
        std::size_t hardware;
        float       range;
        float       analogOffset;
        float       scale;
        float       offset;
    };
    const std::array kChannels{Channel{0UZ, kChannelD, 2.f, 0.5f, 2.f, 1.f}, Channel{1UZ, kChannelB, 5.f, 0.f, 1.f, 0.f}};

    "streaming out#k carries channel_ids[k] in physical units for unsorted channel ids"_test = [&] {
        simulatedDevice().reset({.maxValue = kMaxCount, .streamingChunks = {1000UZ}});
        BlockHarness<float> harness(kSettings);
        harness.run();
        expect(harness.awaitSamples(0UZ, 3000UZ) && harness.awaitSamples(1UZ, 3000UZ)) << "no samples" << fatal;
        harness.stop();

        for (const Channel& c : kChannels) {
            const auto& samples    = harness.sinks[c.output]->_samples;
            std::size_t mismatches = 0UZ;
            for (std::size_t i = 0UZ; i < samples.size(); ++i) {
                const std::int16_t count = encodeSample(c.hardware, 0U, i);
                mismatches += std::abs(samples[i] - expectedPhysical(count, c.range, kMaxCount, c.analogOffset, c.scale, c.offset)) > 1e-4f * c.scale * c.range ? 1UZ : 0UZ;
            }
            expect(eq(mismatches, 0UZ)) << std::format("out#{} (hardware channel {})", c.output, c.hardware);
        }
    };

    "streaming flags over-range on the output of the hardware channel the driver reports, on the first sample of its callback"_test = [&] {
        std::vector<std::uint64_t> callbackStarts; // device counter of each callback's first sample: written in the driver call, read after the stop
        simulatedDevice().reset({.streamingChunks = {1000UZ}, .streamingOverRange = [&callbackStarts](std::uint64_t firstSample, std::size_t) {
                                     callbackStarts.push_back(firstSample);
                                     return static_cast<std::int16_t>(1 << kChannelD);
                                 }});
        BlockHarness<std::int16_t> harness(kSettings);
        harness.run();
        expect(harness.awaitSamples(0UZ, 2000UZ) && harness.awaitSamples(1UZ, 2000UZ)) << "no samples" << fatal;
        harness.stop();

        const auto overRangeTags = [&](std::size_t output) { return std::ranges::count_if(harness.sinks[output]->_tags, [](const auto& tag) { return isOverRange(tag.map); }); };
        expect(gt(overRangeTags(0UZ), 0)) << "out#0 = D";
        expect(eq(overRangeTags(1UZ), 0)) << "out#1 = B";
        const std::vector<std::uint64_t> counters           = deviceSampleCounters(harness.sinks[0]->_samples, harness.sinks[0]->_tags);
        const auto                       offCallbackStart   = std::ranges::count_if(harness.sinks[0]->_tags, [&](const auto& tag) { return isOverRange(tag.map) && (tag.index >= counters.size() || !std::ranges::contains(callbackStarts, counters[tag.index])); });
        const auto                       publishedCallbacks = std::ranges::count_if(callbackStarts, [&](std::uint64_t start) { return std::ranges::contains(counters, start); });
        expect(eq(offCallbackStart, 0)) << "each flag on the first sample of a callback";
        expect(eq(overRangeTags(0UZ), publishedCallbacks)) << "one flag per callback whose samples were published";
    };

    "one channel_ranges entry applies to every channel"_test = [] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}});
        BlockHarness<float> harness({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A", "B"}}, {"channel_ranges", std::vector<float>{2.f}}});
        harness.run();
        expect(harness.awaitSamples(1UZ, 1000UZ)) << "no samples" << fatal;
        harness.stop();

        const auto& samples = harness.sinks[1]->_samples;
        expect(!samples.empty() >> fatal);
        expect(approx(samples[0], expectedPhysical(encodeSample(kChannelB, 0U, 0U), 2.f, 32767.f, 0.f, 1.f, 0.f), 1e-5f)) << "channel B on the ±2 V range";
    };

    "rapid block out#k carries channel_ids[k] in physical units for unsorted channel ids"_test = [&] {
        simulatedDevice().reset({.maxValue = kMaxCount});
        gr::property_map settings = kSettings;
        settings.insert_or_assign("pre_samples", gr::Size_t{10});
        settings.insert_or_assign("post_samples", gr::Size_t{90});
        BlockHarness<gr::DataSet<float>> harness(settings);
        harness.run();
        expect(harness.awaitSamples(0UZ, 1UZ) && harness.awaitSamples(1UZ, 1UZ)) << "no capture" << fatal;
        harness.stop();

        for (const Channel& c : kChannels) {
            const auto& values = harness.sinks[c.output]->_samples[0].signal_values;
            expect(eq(values.size(), 100UZ) >> fatal);
            std::size_t mismatches = 0UZ;
            for (std::size_t i = 0UZ; i < values.size(); ++i) {
                const DecodedSample first = decodeSample(static_cast<std::int16_t>(std::lround(((values[0] - c.offset) / c.scale + c.analogOffset) * kMaxCount / c.range))); // the capture this DataSet holds
                const std::int16_t  count = encodeSample(c.hardware, first.capture(), i);
                mismatches += std::abs(values[i] - expectedPhysical(count, c.range, kMaxCount, c.analogOffset, c.scale, c.offset)) > 1e-4f * c.scale * c.range ? 1UZ : 0UZ;
            }
            expect(eq(mismatches, 0UZ)) << std::format("out#{} (hardware channel {})", c.output, c.hardware);
        }
    };

    "int16 output carries raw counts and says so in its signal info"_test = [&] {
        simulatedDevice().reset({.maxValue = kMaxCount, .streamingChunks = {1000UZ}});
        BlockHarness<std::int16_t> harness(kSettings);
        harness.run();
        expect(harness.awaitSamples(0UZ, 1000UZ)) << "no samples" << fatal;
        harness.stop();

        const auto& sink = *harness.sinks[0];
        expect(eq(decodeSample(sink._samples[0]).channel, kChannelD)) << "raw count of channel D";
        const auto info = std::ranges::find_last_if(sink._tags, [](const auto& tag) { return tag.map.contains(gr::tag::kSignalMin); });
        expect(info.begin() != sink._tags.end()) << fatal;
        expect(eq(info.begin()->map.template value_or<float>(gr::tag::kSignalMin, 0.f), -static_cast<float>(kMaxCount)) && eq(info.begin()->map.template value_or<float>(gr::tag::kSignalMax, 0.f), static_cast<float>(kMaxCount)));
        expect(eq(info.begin()->map.template value_or<std::string>(gr::tag::kSignalUnit, std::string{}), std::string{"counts"}));
    };
};

const boost::ut::suite<"simulated driver: Picoscope block trigger threshold"> thresholdTests = [] {
    using namespace boost::ut;
    constexpr std::int16_t kMaxCount = 32512;
    // channel B: ±2 V, analog offset 0.5 V, output = scale · (V_in) + 1; the threshold is given in output units
    const auto settings = [](float scale, float threshold) {
        return gr::property_map{{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"B"}}, {"channel_ranges", std::vector<float>{2.f}}, {"channel_analog_offsets", std::vector<float>{0.5f}}, //
            {"signal_scales", std::vector<float>{scale}}, {"signal_offsets", std::vector<float>{1.f}}, {"trigger_source", std::string{"B"}}, {"trigger_threshold", threshold}, {"trigger_direction", std::string{"Rising"}}};
    };
    const auto rapidBlock = [&](float scale, float threshold) { // the mode that hands the trigger to the device
        gr::property_map map = settings(scale, threshold);
        map.insert_or_assign("pre_samples", gr::Size_t{10});
        map.insert_or_assign("post_samples", gr::Size_t{90});
        map.insert_or_assign("n_captures", gr::Size_t{1});
        return map;
    };
    const auto runFor = [](auto& harness) {
        harness.run();
        expect(harness.awaitSamples(0UZ, 1UZ)) << "no capture" << fatal;
        harness.stop();
    };

    "the hardware threshold is the trigger channel's output value converted to counts at the ADC"_test = [&] {
        simulatedDevice().reset({.maxValue = kMaxCount, .streamingChunks = {1000UZ}});
        BlockHarness<gr::DataSet<float>> harness(rapidBlock(2.f, 2.f)); // (2 − 1) / 2 + 0.5 = 1 V at the ADC = M / 2
        runFor(harness);
        const auto& trigger = simulatedDevice().state.trigger;
        expect(trigger.has_value() && trigger->enabled) << fatal;
        expect(eq(trigger->threshold, std::int16_t{16256}) && trigger->direction == static_cast<int>(PS4000A_RISING));
    };

    "a negative signal scale inverts the hardware trigger direction"_test = [&] {
        simulatedDevice().reset({.maxValue = kMaxCount, .streamingChunks = {1000UZ}});
        BlockHarness<gr::DataSet<float>> harness(rapidBlock(-2.f, 2.f)); // (2 − 1) / −2 + 0.5 = 0 V at the ADC
        runFor(harness);
        const auto& trigger = simulatedDevice().state.trigger;
        expect(trigger.has_value() && trigger->enabled) << fatal;
        expect(eq(trigger->threshold, std::int16_t{0}) && trigger->direction == static_cast<int>(PS4000A_FALLING));
    };

    "a threshold outside the trigger channel's range is not handed to the device"_test = [&] {
        simulatedDevice().reset({.maxValue = kMaxCount, .streamingChunks = {1000UZ}});
        BlockHarness<gr::DataSet<float>> harness(rapidBlock(2.f, 10.f)); // (10 − 1) / 2 + 0.5 = 5 V at the ADC, beyond ±2 V
        runFor(harness);
        const auto& trigger = simulatedDevice().state.trigger;
        expect(!trigger.has_value() || !trigger->enabled) << "no analog trigger configured";
    };

    "streaming finds each edge once, with the trigger's hysteresis carried across polls"_test = [] {
        // channel A, ±5 V, rising at 1 V with a 0.05 V hysteresis band; every 20 000 samples: 0 V, 2 V from 2500, 0.97 V (inside the band) from 10 000,
        // 2 V from 18 500. The trigger state stays high through the band: one edge per period, at 2500 (none at 18 500)
        constexpr std::size_t kPeriod = 20'000UZ;
        const auto            volts   = [](double v) { return static_cast<std::int16_t>(std::lround(v / 5.0 * 32767.0)); };
        simulatedDevice().reset({.streamingChunks = {1000UZ}, .signal = [volts](std::size_t channel, std::uint64_t, std::uint64_t index) {
                                     const std::uint64_t phase = index % kPeriod;
                                     return channel != 0UZ || phase < 2500U ? std::int16_t{0} : phase < 10'000U ? volts(2.0) : phase < 18'500U ? volts(0.97) : volts(2.0);
                                 }});
        BlockHarness<float> harness({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}, //
            {"trigger_source", std::string{"A"}}, {"trigger_threshold", 1.f}, {"trigger_direction", std::string{"Rising"}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 10UZ * kPeriod)) << "no samples" << fatal;
        harness.stop();
        std::vector<std::size_t> edges;
        for (const auto& tag : harness.sinks[0]->_tags) {
            if (tag.map.value_or<std::string>(gr::tag::kTriggerName, std::string{}) == kUnknownEventName) {
                edges.push_back(tag.index);
            }
        }
        const std::vector<std::size_t> expected = std::views::iota(0UZ, harness.sinks[0]->_nSamplesProduced / kPeriod + 1UZ) | std::views::transform([](std::size_t k) { return k * kPeriod + 2500UZ; }) //
                                                  | std::views::filter([&](std::size_t index) { return index < harness.sinks[0]->_nSamplesProduced; }) | std::ranges::to<std::vector>();
        expect(edges == expected) << std::format("edges at {}, expected at {}", edges, expected);
    };

    "an edge the matcher timeout boundary lands on is still tagged"_test = [] {
        // 1 kS/s, one sample per poll (a 1 kS/s device polled every ms), `matcher_timeout` 10 ms: the boundary of the published samples passes every
        // sample, so each edge without a timing event lands on it once; A: 0 V, 2 V from 10 in every 20 samples: one rising edge per period, at 10
        constexpr std::size_t kPeriod = 20UZ;
        simulatedDevice().reset({.streamingChunks = {1UZ}, .signal = [](std::size_t channel, std::uint64_t, std::uint64_t index) { return channel == 0UZ && index % kPeriod >= 10U ? std::int16_t{13'107} : std::int16_t{0}; }});
        BlockHarness<float> harness({{"sample_rate", 1e3f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}, //
            {"trigger_source", std::string{"A"}}, {"trigger_threshold", 1.f}, {"trigger_direction", std::string{"Rising"}}, {"matcher_timeout", gr::Size_t{10'000'000}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 10UZ * kPeriod)) << "no samples" << fatal;
        harness.stop();
        const auto&              sink = *harness.sinks[0];
        std::vector<std::size_t> edges;
        for (const auto& tag : sink._tags) {
            if (tag.map.value_or<std::string>(gr::tag::kTriggerName, std::string{}) == kUnknownEventName) {
                edges.push_back(tag.index);
            }
        }
        const std::vector<std::size_t> expected = std::views::iota(0UZ, sink._nSamplesProduced / kPeriod + 1UZ) | std::views::transform([](std::size_t k) { return k * kPeriod + 10UZ; }) //
                                                  | std::views::filter([&](std::size_t index) { return index < sink._nSamplesProduced; }) | std::ranges::to<std::vector>();
        expect(edges == expected) << std::format("edges at {}, expected at {}", edges, expected);
    };

    // real-time device at 100 kS/s, a pulse on A every 2000 samples (20 ms) from 5000 on, an event per pulse with its tag 2 ms late (unless a row
    // says otherwise): the matcher must place each event on its own edge
    struct TimingPlacementCase {
        std::string_view              name;
        std::size_t                   nEvents;
        std::size_t                   openProgressPolls = 1UZ;                                     // `openUnitProgress` calls reporting "in progress": the open takes about this many ms
        std::function<double(double)> deliveryLag{};                                               // the device's delivery delay by the time since the stream started [s]
        gr::Size_t                    matcherTimeoutNs  = 0U;                                      // 0: the default
        std::size_t                   lateEvent         = std::numeric_limits<std::size_t>::max(); // this event's tag comes `lateNs` after it
        std::int64_t                  lateNs            = 0;
        bool                          checkUnknownEdges = false; // an edge without an event before the last event counts as misplaced
        bool                          sensitive         = false; // passes only while the host keeps real time within a few tens of ms
    };
    constexpr std::string_view kPlacementTest = "events stay on their edges: slow open, a tag after the hold-back, a 60 ms stall";
    boost::ut::test(kPlacementTest) =
        [](const TimingPlacementCase& c) {
            constexpr std::size_t kFirst = 5000UZ, kPeriod = 2000UZ;
            simulatedDevice().reset({.openProgressPolls = c.openProgressPolls, .signal = pulseSignal(kFirst, kPeriod), .deviceFifoSamples = 1'000'000U, .deliveryLag = c.deliveryLag});
            gr::property_map blockSettings{{"sample_rate", 1e5f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}, {"trigger_source", std::string{"A"}}, {"trigger_threshold", 1.5f}, {"trigger_direction", std::string{"Rising"}}};
            if (c.matcherTimeoutNs > 0U) {
                blockSettings.insert_or_assign("matcher_timeout", c.matcherTimeoutNs);
            }
            BlockHarness<float> harness(blockSettings, {}, 0U, [&c](gr::Graph& graph, BlockHarness<float>::TBlock& block) {
                auto& source      = graph.emplaceBlock<LatentTimingSource>();
                source._nEvents   = c.nEvents;
                source._lateEvent = c.lateEvent;
                source._lateNs    = c.lateNs;
                expect(graph.connect<"out", "timingIn">(source, block).has_value()) << fatal;
            });
            harness.run();
            expect(harness.awaitSamples(0UZ, kFirst + c.nEvents * kPeriod + 5000UZ)) << c.name << ": no samples" << fatal;
            harness.stop();
            const auto& tags = harness.sinks[0]->_tags;
            if (c.lateEvent != std::numeric_limits<std::size_t>::max()) {
                const auto named   = [&](std::string_view name) { return std::ranges::find_if(tags, [&](const auto& tag) { return tag.map.template value_or<std::string>(gr::tag::kTriggerName, std::string{}) == name; }); };
                const auto nLateAt = [](const auto& tag) { return tag.map.template value_or<gr::property_map>(gr::tag::kTriggerMetaInfo, gr::property_map{}).template value_or<std::uint64_t>(kNLateEventsKey, 0U); };
                const auto late    = std::format("EVT_{}", c.lateEvent);
                const auto next    = std::format("EVT_{}", c.lateEvent + 1UZ);
                const auto before  = std::format("EVT_{}", c.lateEvent - 1UZ);
                expect(named(late) == tags.end()) << c.name << ": the late event is dropped";
                expect(named(next) != tags.end() && eq(nLateAt(*named(next)), 1UZ)) << c.name << ": counted on the next event";
                expect(named(before) != tags.end() && eq(nLateAt(*named(before)), 0UZ)) << c.name << ": not before";
                return;
            }
            std::vector<std::string> misplaced;
            std::size_t              onTheirEdge = 0UZ;
            for (const auto& tag : tags) {
                const auto name = tag.map.template value_or<std::string>(gr::tag::kTriggerName, std::string{});
                if (name.starts_with("EVT_") && tag.index == kFirst + kPeriod * std::stoul(name.substr(4))) {
                    ++onTheirEdge;
                } else if (name.starts_with("EVT_") || (c.checkUnknownEdges && name == kUnknownEventName && tag.index < kFirst + kPeriod * c.nEvents)) {
                    misplaced.push_back(std::format("{} at {}", name, tag.index));
                }
            }
            expect(eq(onTheirEdge, c.nEvents) && misplaced.empty()) << std::format("{}: {} of {} events on their edge; misplaced: {}", c.name, onTheirEdge, c.nEvents, misplaced);
        } |
        withoutSensitiveCases(kPlacementTest, std::vector<TimingPlacementCase>{
                                                  // the open takes about 0.3 s of polls (a 4824A's takes seconds); a time base started by those polls dates the stream that much early, so the matcher places each event that far after its edge
                                                  {.name = "the PicoScope takes long to open", .nEvents = 30UZ, .openProgressPolls = 300UZ, .matcherTimeoutNs = 10'000'000U},
                                                  // beyond the 40 ms hold-back: dropped and counted; EVT_11's tag follows its event by 2 ms, within (sensitive: 15 ms to the hold-back)
                                                  {.name = "a timing tag comes after the hold-back", .nEvents = 20UZ, .lateEvent = 10UZ, .lateNs = 55'000'000, .sensitive = true},
                                                  // from 0.3 s the device delivers nothing for 60 ms, then the backlog at once: the edges of that stretch reach the host 60 ms late, so a time base taking the newest sample as "now" places them 60 ms after their events
                                                  {.name = "the device delivers late for a while (a 60 ms host stall)", .nEvents = 30UZ, .deliveryLag = [](double t) { return t >= 0.3 && t < 0.36 ? t - 0.3 : 0.0; }, .matcherTimeoutNs = 10'000'000U, .checkUnknownEdges = true},
                                              });

    "streaming finds analog trigger edges itself and leaves the driver trigger disarmed"_test = [] {
        // an armed driver trigger costs a PicoSDK thread spinning at 100 % (4824A, SDK 2.2.265), and streaming ignores its result
        simulatedDevice().reset({.streamingChunks = {1000UZ}, .signal = [](std::size_t channel, std::uint64_t, std::uint64_t index) { return channel == 0UZ && index % 10'000U >= 5000U ? std::int16_t{20'000} : std::int16_t{0}; }});
        BlockHarness<float> analog({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}, //
            {"trigger_source", std::string{"A"}}, {"trigger_threshold", 1.f}, {"trigger_direction", std::string{"Rising"}}});
        analog.run();
        expect(analog.awaitSamples(0UZ, 100'000UZ)) << "no samples" << fatal;
        analog.stop();
        expect(ge(simulatedDevice().callCount("runStreaming"), 1UZ)) << fatal;
        expect(eq(simulatedDevice().state.streamsWithTrigger, 0UZ)) << "analog trigger armed while streaming";
        expect(std::ranges::any_of(analog.sinks[0]->_tags, [](const auto& tag) { return tag.map.template value_or<std::string>(gr::tag::kTriggerName, std::string{}) == kUnknownEventName; })) << "the edges are still found";
    };

    "a digital trigger is not armed while streaming, and its threshold is a logic level of ±32767 for ±5 V"_test = [] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}});
        BlockHarness<std::int16_t, Simulated3000a> harness({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}, //
            {"trigger_source", std::string{"DI3"}}, {"trigger_threshold", 1.2f}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 1000UZ)) << "no samples" << fatal;
        harness.stop();
        expect(ge(simulatedDevice().callCount("runStreaming"), 1UZ)) << fatal;
        expect(eq(simulatedDevice().state.streamsWithTrigger, 0UZ)) << "digital trigger armed while streaming";
        expect(simulatedDevice().state.digitalPortsEnabled) << fatal;
        expect(eq(simulatedDevice().state.digitalThreshold, std::int16_t{7864})) << "round(1.2 / 5 · 32767)";
    };
};

const boost::ut::suite<"simulated driver: Picoscope block overload"> overloadTests = [] {
    using namespace boost::ut;

    "streaming tags reach the sink intact, on their samples, under GR4's default buffer housekeeping"_test = []<typename TPolicy> {
        // the other scenarios run with `HouseKeepPolicy::Light`; the default reclaims tag storage behind the reader while the block writes from its reader thread
        constexpr std::size_t kPeriod = 64UZ; // one tag per poll: the 200 edges come within a fraction of a second
        simulatedDevice().reset({.streamingChunks = {64UZ}, .signal = [](std::size_t channel, std::uint64_t, std::uint64_t index) { return channel == 0UZ && index % kPeriod >= kPeriod / 2U ? std::int16_t{20'000} : std::int16_t{0}; }});
        gr::Graph graph;
        auto&     picoscope = graph.emplaceBlock<Picoscope<float, Simulated4000a>>({{"sample_rate", 1e5f}, {"channel_ids", std::vector<std::string>{"A", "B"}}, {"channel_ranges", std::vector<float>{5.f}}, //
                {"trigger_source", std::string{"A"}}, {"trigger_threshold", 1.f}, {"trigger_direction", std::string{"Rising"}}});
        auto&     sinkA     = graph.emplaceBlock<BulkTagSink<float>>({{"log_samples", false}, {"log_tags", true}});
        auto&     sinkB     = graph.emplaceBlock<BulkTagSink<float>>({{"log_samples", false}, {"log_tags", true}});
        expect(graph.connect<"out#0", "in">(picoscope, sinkA, gr::EdgeParameters{.minBufferSize = kBlockBufferSize}).has_value()) << fatal;
        expect(graph.connect<"out#1", "in">(picoscope, sinkB, gr::EdgeParameters{.minBufferSize = kBlockBufferSize}).has_value()) << fatal;

        gr::scheduler::Simple<TPolicy::value> scheduler; // default housekeeping
        std::ignore = scheduler.exchange(std::move(graph));
        expect(scheduler.changeStateTo(gr::lifecycle::State::INITIALISED).has_value()) << fatal;
        {
            std::jthread runner([&scheduler] { std::ignore = scheduler.changeStateTo(gr::lifecycle::State::RUNNING); }); // a single-threaded scheduler runs the graph on this thread until stopped
            expect(awaitCondition(std::chrono::seconds(5), [&] { return sinkB._nSamplesProduced >= 200UZ * kPeriod; })) << "no samples" << fatal;
            expect(scheduler.changeStateTo(gr::lifecycle::State::REQUESTED_STOP).has_value()) << fatal;
        }
        expect(awaitCondition(std::chrono::seconds(5), [&] { return scheduler.state() == gr::lifecycle::State::STOPPED; })) << fatal; // the sinks are read while the scheduler that owns them exists
        for (const auto* sink : {&sinkA, &sinkB}) {
            std::vector<std::size_t> edges;
            std::size_t              empty = 0UZ;
            for (const auto& tag : sink->_tags) {
                empty += tag.map.empty() ? 1UZ : 0UZ;
                if (tag.map.template value_or<std::string>(gr::tag::kTriggerName, std::string{}) == kUnknownEventName) {
                    edges.push_back(tag.index);
                }
            }
            const auto expected = std::views::iota(0UZ, sink->_nSamplesProduced / kPeriod + 1UZ) | std::views::transform([](std::size_t k) { return k * kPeriod + kPeriod / 2UZ; }) //
                                  | std::views::filter([&](std::size_t index) { return index < sink->_nSamplesProduced; }) | std::ranges::to<std::vector>();
            expect(eq(empty, 0UZ)) << "tags without their map";
            expect(ge(edges.size() + 1UZ, expected.size()) && std::ranges::equal(edges, expected | std::views::take(edges.size()))) << std::format("{} edges of {} expected, first ones {}", edges.size(), expected.size(), edges | std::views::take(4));
        }
    } | std::tuple<std::integral_constant<gr::scheduler::ExecutionPolicy, gr::scheduler::ExecutionPolicy::singleThreaded>, std::integral_constant<gr::scheduler::ExecutionPolicy, gr::scheduler::ExecutionPolicy::multiThreaded>>{};

    "a streaming block wakes a scheduler parked for lack of progress for each chunk it publishes"_test = []<typename TPolicy> {
        // the reader thread publishes off the scheduler's threads: only its progress notification wakes a blocking scheduler that parked
        simulatedDevice().reset({.streamingChunks = {1000UZ}});
        gr::Graph graph;
        auto&     picoscope = graph.emplaceBlock<Picoscope<std::int16_t, Simulated4000a>>({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        auto&     sink      = graph.emplaceBlock<BulkTagSink<std::int16_t>>({{"log_samples", false}, {"log_tags", false}});
        expect(graph.connect<"out#0", "in">(picoscope, sink, gr::EdgeParameters{.minBufferSize = kBlockBufferSize}).has_value()) << fatal;

        gr::scheduler::Simple<TPolicy::value> scheduler;
        std::ignore                    = scheduler.exchange(std::move(graph));
        scheduler.house_keeping_policy = gr::HouseKeepPolicy::Light;
        scheduler.watchdog_timeout     = 60'000U; // within the test, only the block's notification wakes the parked scheduler
        expect(scheduler.changeStateTo(gr::lifecycle::State::INITIALISED).has_value()) << fatal;
        {
            std::jthread runner([&scheduler] { std::ignore = scheduler.changeStateTo(gr::lifecycle::State::RUNNING); }); // a single-threaded scheduler runs the graph on this thread until stopped
            expect(awaitCondition(std::chrono::seconds(5), [&] { return sink._nSamplesProduced >= 200'000UZ; })) << std::format("{} samples received", static_cast<std::size_t>(sink._nSamplesProduced));
            expect(scheduler.changeStateTo(gr::lifecycle::State::REQUESTED_STOP).has_value()) << fatal;
        }
        expect(awaitCondition(std::chrono::seconds(5), [&] { return scheduler.state() == gr::lifecycle::State::STOPPED; })) << fatal;
    } | std::tuple<std::integral_constant<gr::scheduler::ExecutionPolicy, gr::scheduler::ExecutionPolicy::singleThreadedBlocking>, std::integral_constant<gr::scheduler::ExecutionPolicy, gr::scheduler::ExecutionPolicy::multiThreadedBlocking>>{};

    struct StallCase {
        std::string_view              name;
        std::function<double(double)> deliveryLag; // the device's (`SimulatedDevice::Config`); none: it delivers in real time
    };
    "a consumer that falls behind never receives corrupted samples: device overruns become counted, tagged drops"_test = [](const StallCase& c) {
        // a real-time device at 1 MS/s with a 0.2 s FIFO; the consumer stops until the device acquired more than the output buffer and the FIFO hold
        constexpr std::uint64_t kFifo = 200'000U;
        // its memory is the FIFO, shared by A and B: the block knows the FIFO it guards (a read-out starved past it drops and restarts, tagged)
        simulatedDevice().reset({.memorySamples = static_cast<std::uint32_t>(2U * kFifo), .signal = counterSignal(0UZ, 1UZ), .deviceFifoSamples = kFifo, .deliveryLag = c.deliveryLag});
        gr::Graph graph;
        auto&     picoscope = graph.emplaceBlock<Picoscope<std::int16_t, Simulated4000a>>({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A", "B"}}, {"channel_ranges", std::vector<float>{5.f}}});
        auto&     consumer  = graph.emplaceBlock<StallingSink<std::int16_t>>({{"stall_after", gr::Size_t{100'000}}});
        expect(graph.connect(picoscope, gr::PortDefinition("out#0"), consumer, gr::PortDefinition("in"), gr::EdgeParameters{.minBufferSize = kBlockBufferSize}).has_value()) << fatal;
        auto& counterSink = graph.emplaceBlock<BulkTagSink<std::int16_t>>({{"log_samples", true}, {"log_tags", false}}); // the high bits of the device's counter
        expect(graph.connect(picoscope, gr::PortDefinition("out#1"), counterSink, gr::PortDefinition("in"), gr::EdgeParameters{.minBufferSize = kBlockBufferSize}).has_value()) << fatal;
        for (std::size_t i = 2UZ; i < Simulated4000a::kNAnalogChannels; ++i) {
            auto& sink = graph.emplaceBlock<BulkTagSink<std::int16_t>>({{"log_samples", false}, {"log_tags", false}});
            expect(graph.connect(picoscope, gr::PortDefinition(std::format("out#{}", i)), sink, gr::PortDefinition("in"), gr::EdgeParameters{.minBufferSize = kBlockBufferSize}).has_value()) << fatal;
        }
        auto& digitalSink = graph.emplaceBlock<BulkTagSink<std::uint16_t>>({{"log_samples", false}, {"log_tags", false}});
        expect(graph.connect<"digitalOut", "in">(picoscope, digitalSink, gr::EdgeParameters{.minBufferSize = kBlockBufferSize}).has_value()) << fatal;

        // the block polls on its own I/O task: the stalled consumer does not stop the polling; blocking, as the busy policy's workers (one
        // per hardware thread) starve that task on a small host: its read-out falls behind and restarts (2 cores: 6 % of the CPU)
        RunningGraph<gr::scheduler::ExecutionPolicy::multiThreadedBlocking> running;
        running.run(std::move(graph));
        const auto acquired = [] { // what the device took in so far, fetched or not
            SimulatedDevice& device = simulatedDevice();
            std::scoped_lock lock(device.mutex);
            return device.state.streamedAtStreamStart + static_cast<std::uint64_t>(std::chrono::duration<double>(std::chrono::steady_clock::now() - device.state.streamStart).count() * device.state.streamRate);
        };
        expect(awaitCondition(std::chrono::seconds(5), [&] { return consumer._stalled.load(); })) << "the consumer never stalled" << fatal;
        const std::uint64_t acquiredAtStall = acquired();
        expect(awaitCondition(std::chrono::seconds(5), [&] { return acquired() > acquiredAtStall + kBlockBufferSize + kFifo + kFifo / 4U; })) << "the device did not outrun the buffer and its FIFO" << fatal;
        consumer._gateOpen = true;
        expect(awaitCondition(std::chrono::seconds(10), [&] { return consumer._nReceived.load() >= 600'000UZ; })) << std::format("{}: the consumer never caught up", c.name);
        running.stop();

        const auto&       samples  = consumer._samples;
        const std::size_t restarts = simulatedDevice().callCount("runStreaming") - 1UZ;
        expect(eq(std::ranges::count(samples, kCorruptSample), 0)) << std::format("{}: corrupted samples among {}", c.name, samples.size());
        expect(std::ranges::any_of(consumer._tags, [](const auto& tag) { return tag.map.contains(gr::tag::kNDroppedSamples); })) << std::format("{}: the stall dropped nothing: no overload", c.name);
        expect(!c.deliveryLag || restarts >= 1UZ) << std::format("{}: never restarted", c.name);
        // the samples of full outputs are counted exactly; a restart's loss is estimated from host time (`restartGapFromNs`): one gap per restart may differ, by 2 ms at most (measured: 25 µs)
        constexpr std::int64_t        kRestartGapError = 2'000;
        const std::vector<CounterGap> mismatched       = mismatchedGaps(samples, counterSink._samples, consumer._tags);
        expect(le(mismatched.size(), restarts)) << std::format("{}: {} gaps without an n_dropped_samples tag of their size, {} restarts", c.name, mismatched.size(), restarts);
        for (const CounterGap& gap : mismatched | std::views::take(restarts)) { // more: reported above
            expect(gap.tagged > 0U && std::abs(static_cast<std::int64_t>(gap.tagged) - static_cast<std::int64_t>(gap.lost)) <= kRestartGapError) << std::format("{}: gap at {}: {} lost, {} tagged", c.name, gap.index, gap.lost, gap.tagged);
        }
    } | std::vector<StallCase>{{"the device delivers in real time", {}}, {"the device's delivery falls behind (half real time after 0.2 s of each stream) and restarts", [](double t) { return t < 0.2 ? 0.0 : 0.5 * (t - 0.2); }}};

    sensitive() / "a device delivering behind real time: past half its FIFO, whole chunks are dropped and counted until the backlog is under a quarter"_test = [] {
        // a real-time device at 100 kS/s with a 0.2 s FIFO; its delivery falls behind to 0.13 s (past half the FIFO, short of three
        // quarters), then catches up at twice real time, within one FIFO duration of dropping (sensitive: a host 20 ms late passes three quarters)
        const auto lag = [](double t) { return t < 0.2 ? 0.0 : t < 0.46 ? 0.5 * (t - 0.2) : std::max(0.0, 0.13 - (t - 0.46)); };
        simulatedDevice().reset({.memorySamples = 20'000U, .signal = counterSignal(0UZ, kChannelD), .deviceFifoSamples = 20'000U, .deliveryLag = lag}); // one channel: the block takes the FIFO as the memory split among the enabled channels, and a second would halve it to 0.1 s, which the 0.13 s lag passes three quarters of; the counter is exact modulo 2^15
        BlockHarness<std::int16_t> harness({{"sample_rate", 1e5f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 60'000UZ)) << "the acquisition stopped" << fatal; // 1 s, less what was dropped
        harness.stop();
        const auto& samples = harness.sinks[0]->_samples;
        const auto  dropped = droppedSamplesAt(harness.sinks[0]->_tags);
        const auto  total   = std::ranges::fold_left(dropped | std::views::values, std::uint64_t{0}, std::plus{});
        expect(eq(std::ranges::count(samples, kCorruptSample), 0)) << "corrupted samples";
        expect(eq(unexplainedGaps(samples, {}, harness.sinks[0]->_tags), 0UZ)) << "gaps without an n_dropped_samples tag of their size";
        expect(ge(total, 5'000U)) << std::format("{} samples dropped in {} gaps: the backlog passed half the FIFO", total, dropped.size());
        expect(eq(simulatedDevice().callCount("runStreaming"), 1UZ)) << "restarted, although dropping caught up";
    };

    "a device whose delivery keeps pace but never catches up is restarted after one FIFO duration of dropping: the stream goes on"_test = [] {
        // the delivery falls 0.11 s behind (past half the 0.2 s FIFO), then keeps pace with real time (a USB link without headroom, as
        // a 4824A at 20 MS/s on 8 channels): dropping never gets the backlog under a quarter, nothing would be published again
        simulatedDevice().reset({.memorySamples = 20'000U, .deviceFifoSamples = 20'000U, .deliveryLag = [](double t) { return t < 0.2 ? 0.0 : std::min(0.11, 0.5 * (t - 0.2)); }});
        BlockHarness<std::int16_t> harness({{"sample_rate", 1e5f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 90'000UZ)) << std::format("the stream went silent while dropping: {} samples", static_cast<std::size_t>(harness.sinks[0]->_nSamplesProduced)) << fatal; // ≈ 0.31 s per 0.6 s cycle
        harness.stop();
        const auto& samples = harness.sinks[0]->_samples;
        expect(eq(std::ranges::count(samples, kCorruptSample), 0)) << "corrupted samples";
        expect(ge(simulatedDevice().callCount("runStreaming"), 2UZ)) << "never restarted";
        expect(ge(droppedSamplesAt(harness.sinks[0]->_tags).size(), 1UZ)) << "no gap tagged";
    };

    "a device whose backlog passes its FIFO is restarted: its corrupted stream never reaches the outputs, the gap is counted"_test = [] {
        // the delivery falls behind without end (half real time) after 0.2 s of each stream: draining cannot help, the 0.2 s FIFO overruns
        simulatedDevice().reset({.memorySamples = 20'000U, .deviceFifoSamples = 20'000U, .deliveryLag = [](double t) { return t < 0.2 ? 0.0 : 0.5 * (t - 0.2); }});
        BlockHarness<std::int16_t> harness({{"sample_rate", 1e5f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 60'000UZ)) << "the acquisition stopped" << fatal; // 0.3 s published per 0.6 s cycle
        harness.stop();
        const auto& samples = harness.sinks[0]->_samples;
        const auto  dropped = droppedSamplesAt(harness.sinks[0]->_tags);
        expect(eq(std::ranges::count(samples, kCorruptSample), 0)) << "corrupted samples: the FIFO overran and the stream went on";
        expect(ge(simulatedDevice().callCount("runStreaming"), 2UZ)) << "never restarted";
        for (const auto& [index, count] : dropped) { // the device's counter jumps by the samples lost (modulo 4096); a restart's loss is estimated
            const auto         jump  = static_cast<std::int64_t>((decodeSample(samples[index]).rest + 4096U - decodeSample(samples[index - 1UZ]).rest - 1U) % 4096U);
            const std::int64_t error = (jump - static_cast<std::int64_t>(count % 4096U) + 4096 + 2048) % 4096 - 2048;
            expect(le(std::abs(error), 200)) << std::format("gap at {}: {} tagged, the counter jumps {} (mod 4096)", index, count, jump);
        }
        expect(ge(dropped.size(), 1UZ)) << "no gap tagged";
    };
};

const boost::ut::suite<"simulated driver: Picoscope block settings changed at runtime"> runtimeSettingsTests = [] {
    using namespace boost::ut;
    using TDataSet = gr::DataSet<std::int16_t>;
    const gr::property_map kChannelA{{"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}};

    const auto setAtRuntime = [](auto& harness, gr::property_map settings) {
        std::ignore = harness.picoscope->settings().set(std::move(settings));
        std::ignore = harness.picoscope->settings().activateContext();
        expect(awaitCondition(std::chrono::seconds(2), [&] { return !harness.picoscope->settings().changed(); })) << "not applied" << fatal;
    };

    "serial_number changed at runtime reopens the unit on the new serial, then restarts the acquisition"_test = [&] {
        const std::string other = unusedSimulatedSerial();
        simulatedDevice().reset({.streamingChunks = {1000UZ}});
        simulatedDevice(other).reset({.streamingChunks = {1000UZ}});
        gr::property_map settings = kChannelA;
        settings.insert_or_assign("sample_rate", 1e5f);
        BlockHarness<std::int16_t> harness(settings);
        harness.run();
        expect(harness.awaitSamples(0UZ, 5000UZ)) << "no samples from the first unit" << fatal;
        expect(eq(simulatedDevice(other).callCount("runStreaming"), 0UZ)) << "the other unit was used before the change";
        setAtRuntime(harness, {{"serial_number", other}});
        expect(awaitCondition(std::chrono::seconds(5), [&] { return simulatedDevice(other).callCount("runStreaming") >= 1UZ; })) << "the acquisition did not restart on the new unit" << fatal;
        expect(ge(simulatedDevice().callCount("closeUnit"), 1UZ)) << "the old unit stays open";
        const std::size_t atSwitch = harness.sinks[0]->_nSamplesProduced;
        expect(harness.awaitSamples(0UZ, atSwitch + 5000UZ)) << "no samples from the new unit";
        harness.stop();
        expect(ge(simulatedDevice(other).callCount("openUnitAsync") + simulatedDevice(other).callCount("openUnit"), 1UZ)) << "the new unit was never opened";
    };

    "auto_arm changed at runtime applies at the next start, not to the acquisition that runs"_test = [&] {
        simulatedDevice().reset();
        gr::property_map settings = kChannelA;
        settings.insert_or_assign("sample_rate", 1e6f);
        settings.insert_or_assign("pre_samples", gr::Size_t{10});
        settings.insert_or_assign("post_samples", gr::Size_t{90});
        settings.insert_or_assign("n_captures", gr::Size_t{1});
        settings.insert_or_assign("auto_arm", false);
        BlockHarness<TDataSet> harness(settings);
        harness.run();
        std::this_thread::sleep_for(std::chrono::milliseconds(200)); // nothing to wait for: a block that is not armed does not even open the unit
        expect(eq(simulatedDevice().callCount("runBlock"), 0UZ)) << "armed without auto_arm";
        setAtRuntime(harness, {{"auto_arm", true}});
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        expect(eq(simulatedDevice().callCount("runBlock"), 0UZ)) << "the running acquisition was armed by the change";
        harness.stop();
        harness.run();
        expect(harness.awaitSamples(0UZ, 1UZ)) << "not armed at the next start";
        expect(ge(simulatedDevice().callCount("runBlock"), 1UZ));
        harness.stop();
    };

    // real-time device at 100 kS/s, a pulse on A every 2000 samples from 5000 on, an event per pulse; event 10's tag comes 55 ms after it, beyond the
    // default 40 ms hold-back, which drops it; the setting is changed within the first 50 ms, before any event
    const auto runWithLateTag = [&](gr::property_map change, bool onItsEdge, std::function<void(BlockHarness<float>&)> afterApplied = {}) {
        constexpr std::size_t kFirst = 5000UZ, kPeriod = 2000UZ, kEvents = 20UZ;
        simulatedDevice().reset({.signal = pulseSignal(kFirst, kPeriod), .deviceFifoSamples = 1'000'000U});
        gr::property_map settings = kChannelA;
        settings.insert_or_assign("sample_rate", 1e5f);
        settings.insert_or_assign("trigger_source", std::string{"A"});
        settings.insert_or_assign("trigger_threshold", 1.5f);
        settings.insert_or_assign("trigger_direction", std::string{"Rising"});
        BlockHarness<float> harness(settings, {}, 0U, [](gr::Graph& graph, BlockHarness<float>::TBlock& block) {
            auto& source      = graph.emplaceBlock<LatentTimingSource>();
            source._nEvents   = kEvents;
            source._lateEvent = 10UZ;
            source._lateNs    = 55'000'000;
            expect(graph.connect<"out", "timingIn">(source, block).has_value()) << fatal;
        });
        harness.run();
        expect(harness.awaitSamples(0UZ, 100UZ)) << "no samples" << fatal;
        setAtRuntime(harness, std::move(change));
        if (afterApplied) {
            afterApplied(harness);
        }
        expect(harness.awaitSamples(0UZ, kFirst + kEvents * kPeriod + 5000UZ)) << "no samples" << fatal;
        harness.stop();
        const auto& tags  = harness.sinks[0]->_tags;
        const auto  named = [&](std::string_view name) { return std::ranges::find_if(tags, [&](const auto& tag) { return tag.map.template value_or<std::string>(gr::tag::kTriggerName, std::string{}) == name; }); };
        expect(named("EVT_10") != tags.end() && (!onItsEdge || named("EVT_10")->index == kFirst + 10UZ * kPeriod)) << "the late tag is kept (and on its edge): the hold-back took effect";
        const auto nLate = named("EVT_11") == tags.end() ? 1U : named("EVT_11")->map.template value_or<gr::property_map>(gr::tag::kTriggerMetaInfo, gr::property_map{}).template value_or<std::uint64_t>(kNLateEventsKey, 0U);
        expect(eq(nLate, 0U)) << "no event counted as late";
    };

    "matcher_hold_back raised at runtime holds the samples back for a later timing tag"_test = [&] { runWithLateTag({{"matcher_hold_back", gr::Size_t{100'000'000}}}, true); };

    "matcher_timeout raised at runtime reaches the matcher and the hold-back it bounds"_test = [&] {
        // 45 ms timeout: the hold-back is at least twice that, 90 ms, and takes the 55 ms late tag with 35 ms to spare (the wider window may pair it with a neighbouring edge)
        runWithLateTag({{"matcher_timeout", gr::Size_t{45'000'000}}}, false, [](BlockHarness<float>& harness) { expect(eq(harness.picoscope->matcher_hold_back.value, gr::Size_t{90'000'000})) << "the hold-back follows the timeout"; });
    };

    "signal_units and signal_quantities changed at runtime are published again with the signal info"_test = [&] {
        simulatedDevice().reset({.streamingChunks = {1000UZ}});
        gr::property_map settings = kChannelA;
        settings.insert_or_assign("sample_rate", 1e5f);
        BlockHarness<float> harness(settings);
        harness.run();
        expect(harness.awaitSamples(0UZ, 5000UZ)) << "no samples" << fatal;
        const std::size_t before = harness.sinks[0]->_nSamplesProduced;
        setAtRuntime(harness, {{"signal_units", std::vector<std::string>{"mA"}}, {"signal_quantities", std::vector<std::string>{"beam current"}}});
        expect(harness.awaitSamples(0UZ, before + 5000UZ)) << "the acquisition stopped" << fatal;
        harness.stop();
        const auto renamed = std::ranges::any_of(harness.sinks[0]->_tags, [before](const auto& tag) { return tag.index >= before && tag.map.template value_or<std::string>(gr::tag::kSignalUnit, std::string{}) == "mA" && tag.map.template value_or<std::string>(gr::tag::kSignalQuantity, std::string{}) == "beam current"; });
        expect(renamed) << "no signal info with the new unit and quantity after the change";
    };
};

const boost::ut::suite<"simulated driver: Picoscope block error reports"> errorReportTests = [] {
    using namespace boost::ut;
    struct ErrorCase {
        std::string_view                                          name;
        gr::property_map                                          settings{}; // set once the acquisition streams; empty: none
        std::function<PICO_STATUS(std::string_view, std::size_t)> fault{};    // of the driver, from the start
        std::string_view                                          endpoint;   // the function GR4 names as the error's endpoint
        std::string_view                                          text;
    };

    "an invalid setting or a failing driver is reported to the flow graph, from where it is found"_test =
        [](const ErrorCase& error) {
            simulatedDevice().reset({.streamingChunks = {1000UZ}, .fault = error.fault});
            BlockHarness<std::int16_t> harness({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
            gr::MsgPortIn              fromScheduler;
            expect(harness.scheduler.msgOut.connect(fromScheduler).has_value()) << fatal;
            harness.run();
            if (!error.settings.empty()) {
                expect(harness.awaitSamples(0UZ, 10'000UZ)) << error.name << ": no samples" << fatal;
                std::ignore = harness.picoscope->settings().set(error.settings);
                std::ignore = harness.picoscope->settings().activateContext();
            }
            expect(awaitCondition(std::chrono::seconds(10), [&] { return receivedError(fromScheduler, error.endpoint, error.text); })) << std::format("{}: no '{}' from {}", error.name, error.text, error.endpoint);
            harness.stop();
        } |
        std::vector<ErrorCase>{
            {.name = "coupling", .settings = {{"channel_couplings", std::vector<std::string>{"XX"}}}, .endpoint = "configureDevice()", .text = "invalid channel_couplings entry: XX"},
            {.name = "trigger source", .settings = {{"trigger_source", std::string{"Q"}}}, .endpoint = "configureDevice()", .text = "Invalid trigger source: Q"},
            {.name = "trigger threshold", .settings = {{"trigger_source", std::string{"A"}}, {"trigger_threshold", 50.f}}, .endpoint = "configureDevice()", .text = "V at the ADC, outside the ±5 V range of channel A"},
            {.name = "digital trigger", .settings = {{"trigger_source", std::string{"DI4"}}}, .endpoint = "configureDevice()", .text = "this model has 0 digital inputs"},
            {.name = "arm and disarm", .settings = {{"trigger_arm", std::string{"CMD_X"}}, {"trigger_disarm", std::string{"CMD_X"}}}, .endpoint = "settingsChanged()", .text = "`trigger_arm` == `trigger_disarm`"},
            {.name = "retries exhausted", .fault = [](std::string_view call, std::size_t nthCall) { return call == "getStreamingLatestValues" && nthCall >= 3UZ ? PICO_DRIVER_FUNCTION : PICO_OK; }, .endpoint = "acquisitionLoop()", .text = "driver error, retries exhausted"},
        };
};

const boost::ut::suite<"simulated driver: other families"> familyTests = [] {
    using namespace boost::ut;

    "a streaming block runs on the simulated family"_test = []<typename TPSImpl> {
        simulatedDevice().reset({.streamingChunks = {1000UZ}});
        BlockHarness<std::int16_t, TPSImpl> harness({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 5000UZ)) << "no streamed samples" << fatal;
        harness.stop();
        expect(eq(decodeSample(harness.sinks[0]->_samples[0]).channel, 0UZ) && eq(decodeSample(harness.sinks[0]->_samples[0]).rest, 0U)) << "channel A from the first sample";
    } | std::tuple<Simulated5000a, Simulated6000>{};

    "a rapid block delivers its captures on the simulated family"_test = []<typename TPSImpl> {
        simulatedDevice().reset();
        BlockHarness<gr::DataSet<float>, TPSImpl> harness({{"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}, //
            {"pre_samples", gr::Size_t{10}}, {"post_samples", gr::Size_t{90}}, {"n_captures", gr::Size_t{2}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 2UZ)) << "no captures" << fatal;
        harness.stop();
        expect(eq(harness.sinks[0]->_samples[0].signal_values.size(), 100UZ)) << "pre- plus post-trigger samples";
    } | std::tuple<Simulated5000a, Simulated6000>{};
};

/// timing events at a bench device's capture triggers, each tag 2 ms after its event: one announcing its edge per capture of the first
/// arm, and with `_extraEvents` one without edge 30 µs after the second trigger and one between the first two captures
struct CaptureTimingSource : gr::Block<CaptureTimingSource> {
    gr::PortOut<std::uint8_t> out;
    GR_MAKE_REFLECTABLE(CaptureTimingSource, out);

    std::string                                            _serial;
    std::size_t                                            _nCaptures   = 3UZ;                                     // triggers of the first arm to wait for
    std::size_t                                            _nAnnounced  = std::numeric_limits<std::size_t>::max(); // the first captures' events announcing their edge
    bool                                                   _extraEvents = true;                                    // the event without an edge and the one between captures
    std::vector<std::pair<std::int64_t, gr::property_map>> _pending;                                               // released at, tag
    bool                                                   _scheduled = false;

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        const auto now = detail::nowNs();
        if (!_scheduled) {
            SimulatedDevice& device = simulatedDevice(_serial);
            std::scoped_lock lock(device.mutex);
            if (device.state.captureTriggers.size() < _nCaptures) {
                outSpan.publish(0UZ);
                return gr::work::Status::OK;
            }
            const auto systemNow = detail::nowNs(); // with the lock held: both clocks at once
            const auto epochNs   = systemNow - std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - device.state.epoch).count();
            const auto toHostNs  = [epochNs](double secondsSinceEpoch) { return epochNs + std::llround(secondsSinceEpoch * 1e9); };
            const auto event     = [&](std::string eventName, std::int64_t wrNs, bool announcesEdge) { _pending.emplace_back(wrNs + 2'000'000, gr::property_map{{gr::tag::kTriggerName, std::move(eventName)}, {gr::tag::kTriggerTime, static_cast<std::uint64_t>(wrNs)}, {gr::tag::kTriggerOffset, 0.f}, {gr::tag::kTriggerMetaInfo, gr::property_map{{std::string{kHwTriggerKey}, announcesEdge}}}}); };
            for (std::size_t k = 0UZ; k < std::min(_nCaptures, _nAnnounced); ++k) {
                event(std::format("EVT_{}", k), toHostNs(device.state.captureTriggers[k]), true);
            }
            if (_extraEvents) {
                event("SOFT", toHostNs(device.state.captureTriggers[1]) + 30'000, false);
                event("GAP", toHostNs(device.state.captureTriggers[0]) + 50'000'000, false);
            }
            std::ranges::sort(_pending, {}, &std::pair<std::int64_t, gr::property_map>::first);
            _scheduled = true;
        }
        std::size_t n = 0UZ;
        for (; !_pending.empty() && n < outSpan.size() && _pending.front().first <= now; ++n, _pending.erase(_pending.begin())) {
            outSpan[n] = std::uint8_t{1};
            outSpan.publishTag(_pending.front().second, n);
        }
        outSpan.publish(n);
        return gr::work::Status::OK;
    }
};

/// one timing event per arm of the simulated device `_serial`, on its first capture's trigger, reaching `out` 2 ms after it
struct ArmTimingSource : gr::Block<ArmTimingSource> {
    gr::PortOut<std::uint8_t> out;
    GR_MAKE_REFLECTABLE(ArmTimingSource, out);

    std::string                                            _serial;
    std::size_t                                            _armsSeen = 0UZ;
    std::vector<std::pair<std::int64_t, gr::property_map>> _pending; // released at, tag

    gr::work::Status processBulk(gr::OutputSpanLike auto& outSpan) {
        const auto now = detail::nowNs();
        {
            SimulatedDevice& device = simulatedDevice(_serial);
            std::scoped_lock lock(device.mutex);
            if (device.state.arms > _armsSeen && !device.state.captureTriggers.empty()) {
                const auto systemNow = detail::nowNs(); // with the lock held: both clocks at once
                const auto epochNs   = systemNow - std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - device.state.epoch).count();
                const auto wrNs      = epochNs + std::llround(device.state.captureTriggers.front() * 1e9);
                _pending.emplace_back(wrNs + 2'000'000, gr::property_map{{gr::tag::kTriggerName, std::format("EVT_{}", device.state.arms - 1UZ)}, {gr::tag::kTriggerTime, static_cast<std::uint64_t>(wrNs)}, {gr::tag::kTriggerOffset, 0.f}, {gr::tag::kTriggerMetaInfo, gr::property_map{{std::string{kHwTriggerKey}, true}}}});
                _armsSeen = device.state.arms;
            }
        }
        std::size_t n = 0UZ;
        for (; !_pending.empty() && n < outSpan.size() && _pending.front().first <= now; ++n, _pending.erase(_pending.begin())) {
            outSpan[n] = std::uint8_t{1};
            outSpan.publishTag(_pending.front().second, n);
        }
        outSpan.publish(n);
        return gr::work::Status::OK;
    }
};

const boost::ut::suite<"simulated bench"> benchTests = [] {
    using namespace boost::ut;

    "the bench: generator pulse on the first and last channel, 1 Hz sine and cosine, 10 Hz quadrature squares, 1 kHz sine and cosine"_test = [] {
        constexpr std::size_t kN = 8UZ;
        expect(eq(benchVolts(0UZ, kN, 2.0005), 1.0) && eq(benchVolts(7UZ, kN, 2.0005), 1.0)) << "pulse within 1 ms after a whole second";
        expect(eq(benchVolts(0UZ, kN, 2.0015), 0.0) && eq(benchVolts(7UZ, kN, 0.5), 0.0)) << "no pulse after 1 ms";
        expect(approx(benchVolts(1UZ, kN, 0.25), 1.0, 1e-12) && approx(benchVolts(1UZ, kN, 0.5), 0.0, 1e-12)) << "B: sine 1 V @ 1 Hz, rising through 0 at whole seconds";
        expect(approx(benchVolts(2UZ, kN, 0.0), 1.0, 1e-12) && approx(benchVolts(2UZ, kN, 0.5), -1.0, 1e-12)) << "C: cosine";
        expect(eq(benchVolts(3UZ, kN, 0.01), 1.0) && eq(benchVolts(3UZ, kN, 0.06), -1.0)) << "D: square ±1 V @ 10 Hz";
        expect(eq(benchVolts(4UZ, kN, 0.01), -1.0) && eq(benchVolts(4UZ, kN, 0.03), 1.0)) << "E: D's square 90° (25 ms) behind";
        expect(approx(benchVolts(5UZ, kN, 0.00025), 1.0, 1e-9) && approx(benchVolts(6UZ, kN, 0.0005), -1.0, 1e-9)) << "F/G: sine and cosine @ 1 kHz";
        expect(eq(benchVolts(3UZ, 4UZ, 0.0005), 1.0)) << "4 channels: the pulse moves to the last channel";
    };

    "a simulated PicoScope opened by its own serial streams the bench in real time"_test = [] {
        // B is a 1 V sine at 1 Hz that rises through 0 V on each pulse of A; ±5 V range: 1 V = 32767 / 5 counts
        BlockHarness<std::int16_t, Simulated4000a> harness({{"serial_number", std::string{"SIM/BENCH-STREAM"}}, {"sample_rate", 10'000.f}, {"channel_ids", std::vector<std::string>{"A", "B"}}, {"channel_ranges", std::vector<float>{5.f}}});
        harness.run();
        expect(harness.awaitSamples(0UZ, 15'000UZ)) << "no samples" << fatal;
        harness.stop();
        const auto& a     = harness.sinks[0]->_samples;
        const auto& b     = harness.sinks[1]->_samples;
        const auto  pulse = std::ranges::find_if(a, [](std::int16_t v) { return v > 3000; });
        expect(pulse != a.end()) << "no pulse on A within 1.5 s" << fatal;
        const auto at = static_cast<std::size_t>(std::distance(a.begin(), pulse));
        expect(b.size() > at + 2500UZ) << fatal;
        expect(le(std::abs(b[at]), 50) && approx(b[at + 2500UZ], 6553, 50)) << std::format("B at the pulse {} (0 V), a quarter period later {} (1 V)", b[at], b[at + 2500UZ]);
    };

    "rapid block pairs each capture with its own timing event, by time: by the device's trigger timestamps, or by order (4000A)"_test = []<typename TPSImpl> {
        // bench B: 1 V sine at 1 Hz on every model (the generator takes the first and last channel), a capture on each rising zero crossing,
        // 100 + 200 samples at 1 MS/s, three per arm
        const std::string                         serial = std::is_same_v<TPSImpl, Simulated3000a> ? "SIM/BENCH-3000A" : "SIM/BENCH-4000A";                                                               // within the driver's string length
        BlockHarness<gr::DataSet<float>, TPSImpl> harness({{"serial_number", serial}, {"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"B"}}, {"channel_ranges", std::vector<float>{5.f}}, //
                                                              {"trigger_source", std::string{"B"}}, {"trigger_threshold", 0.f}, {"trigger_direction", std::string{"Rising"}}, {"pre_samples", gr::Size_t{100}}, {"post_samples", gr::Size_t{200}}, {"n_captures", gr::Size_t{3}}},
            {}, 0U, [&serial](gr::Graph& graph, auto& block) {
                auto& source   = graph.emplaceBlock<CaptureTimingSource>();
                source._serial = serial;
                expect(graph.connect<"out", "timingIn">(source, block).has_value()) << fatal;
            });
        harness.run();
        expect(awaitCondition(std::chrono::seconds(6), [&] { return harness.sinks[0]->_nSamplesProduced >= 3U; })) << "fewer than three captures" << fatal;
        harness.stop();
        std::vector<std::string> events; // "capture:name@index"
        for (const auto& [capture, dataSet] : std::views::zip(std::views::iota(0UZ), harness.sinks[0]->_samples | std::views::take(3))) {
            for (const auto& [index, map] : dataSet.timing_events[0]) {
                events.push_back(std::format("{}:{}@{}", capture, map.template value_or<std::string>(gr::tag::kTriggerName, std::string{}), index));
            }
        }
        const auto near = [&](std::string_view prefix, std::ptrdiff_t index) { return std::ranges::any_of(events, [&](const std::string& e) { return e.starts_with(prefix) && std::abs(std::stol(e.substr(e.find('@') + 1)) - index) <= 1; }); };
        expect(near("0:EVT_0@", 100) && near("1:EVT_1@", 100) && near("2:EVT_2@", 100)) << std::format("{}", events);
        expect(near("1:SOFT@", 130)) << std::format("the event without edge 30 µs after the second trigger: {}", events);
        expect(eq(events.size(), 4UZ)) << std::format("each once, nothing between captures: {}", events);
    } | std::tuple<Simulated4000a, Simulated3000a>{};

    "rapid block with one capture pairs its timing event with the capture by the host time it was fetched at (4000A)"_test = [] {
        BlockHarness<gr::DataSet<float>, Simulated4000a> harness({{"serial_number", std::string{"SIM/BENCH-1CAP"}}, {"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"B"}}, {"channel_ranges", std::vector<float>{5.f}},                                                  //
                                                                     {"trigger_source", std::string{"B"}}, {"trigger_threshold", 0.f}, {"trigger_direction", std::string{"Rising"}}, {"pre_samples", gr::Size_t{100}}, {"post_samples", gr::Size_t{200}}, {"n_captures", gr::Size_t{1}}, //
                                                                     {"matcher_hold_back", gr::Size_t{500'000'000}}},                                                                                                                                                                    // the timing source is a block the scheduler calls at its own pace, ≤ 0.2 s apart when idle
            {}, 0U, [](gr::Graph& graph, auto& block) {
                auto& source        = graph.emplaceBlock<CaptureTimingSource>();
                source._serial      = "SIM/BENCH-1CAP";
                source._nCaptures   = 1UZ;
                source._extraEvents = false;
                expect(graph.connect<"out", "timingIn">(source, block).has_value()) << fatal;
            });
        harness.run();
        expect(awaitCondition(std::chrono::seconds(6), [&] { return harness.sinks[0]->_nSamplesProduced >= 1U; })) << "no capture" << fatal;
        harness.stop();
        const auto& events = harness.sinks[0]->_samples[0].timing_events[0];
        expect(eq(events.size(), 1UZ) >> fatal) << "the capture's own event, once";
        expect(eq(events[0].second.template value_or<std::string>(gr::tag::kTriggerName, std::string{}), std::string{"EVT_0"}) && le(std::abs(events[0].first - 100), 1)) << std::format("EVT_0 at {}", events[0].first);
    };

    "rapid block whose block-ready callback comes after its captures were fetched pairs each arm's capture with its own event (4000A)"_test = [] {
        const std::string serial{"SIM/BENCH-LATE"};
        {
            SimulatedDevice& device = simulatedDevice(serial);
            std::scoped_lock lock(device.mutex);
            device.config.lateReadyCallback = true; // arm k's callback comes with arm k + 1
        }
        BlockHarness<gr::DataSet<float>, Simulated4000a> harness({{"serial_number", serial}, {"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"B"}}, {"channel_ranges", std::vector<float>{5.f}},                                                                         //
                                                                     {"trigger_source", std::string{"B"}}, {"trigger_threshold", 0.f}, {"trigger_direction", std::string{"Rising"}}, {"pre_samples", gr::Size_t{100}}, {"post_samples", gr::Size_t{200}}, {"n_captures", gr::Size_t{1}}, //
                                                                     {"matcher_hold_back", gr::Size_t{500'000'000}}},                                                                                                                                                                    // the timing source is a block the scheduler calls at its own pace, ≤ 0.2 s apart when idle
            {}, 0U, [&serial](gr::Graph& graph, auto& block) {
                auto& source   = graph.emplaceBlock<ArmTimingSource>();
                source._serial = serial;
                expect(graph.connect<"out", "timingIn">(source, block).has_value()) << fatal;
            });
        harness.run();
        expect(awaitCondition(std::chrono::seconds(8), [&] { return harness.sinks[0]->_nSamplesProduced >= 3U; })) << "fewer than three captures" << fatal;
        harness.stop();
        std::vector<std::string> events; // "capture:name@index"
        for (const auto& [capture, dataSet] : std::views::zip(std::views::iota(0UZ), harness.sinks[0]->_samples | std::views::take(3))) {
            for (const auto& [index, map] : dataSet.timing_events[0]) {
                events.push_back(std::format("{}:{}@{}", capture, map.template value_or<std::string>(gr::tag::kTriggerName, std::string{}), index));
            }
        }
        const auto near = [&](std::string_view prefix, std::ptrdiff_t index) { return std::ranges::any_of(events, [&](const std::string& e) { return e.starts_with(prefix) && std::abs(std::stol(e.substr(e.find('@') + 1)) - index) <= 1; }); };
        expect(near("0:EVT_0@", 100) && near("1:EVT_1@", 100) && near("2:EVT_2@", 100)) << std::format("{}", events);
        expect(eq(events.size(), 3UZ)) << std::format("each once: {}", events);
    };

    "rapid block with fewer timing events announcing an edge than captures places none, and still publishes every capture (4000A)"_test = [] {
        BlockHarness<gr::DataSet<float>, Simulated4000a> harness({{"serial_number", std::string{"SIM/BENCH-FEW"}}, {"sample_rate", 1e6f}, {"channel_ids", std::vector<std::string>{"B"}}, {"channel_ranges", std::vector<float>{5.f}}, //
                                                                     {"trigger_source", std::string{"B"}}, {"trigger_threshold", 0.f}, {"trigger_direction", std::string{"Rising"}}, {"pre_samples", gr::Size_t{100}}, {"post_samples", gr::Size_t{200}}, {"n_captures", gr::Size_t{3}}},
            {}, 0U, [](gr::Graph& graph, auto& block) {
                auto& source        = graph.emplaceBlock<CaptureTimingSource>();
                source._serial      = "SIM/BENCH-FEW";
                source._nAnnounced  = 2UZ; // of three captures
                source._extraEvents = false;
                expect(graph.connect<"out", "timingIn">(source, block).has_value()) << fatal;
            });
        harness.run();
        expect(awaitCondition(std::chrono::seconds(6), [&] { return harness.sinks[0]->_nSamplesProduced >= 3U; })) << "fewer than three captures" << fatal;
        harness.stop();
        std::size_t nEvents = 0UZ;
        for (const auto& dataSet : harness.sinks[0]->_samples | std::views::take(3)) {
            nEvents += dataSet.timing_events[0].size();
        }
        expect(eq(nEvents, 0UZ)) << "the captures cannot be paired: no timing events";
    };

    "simulated rapid block triggers on the bench: one capture per pulse, the trigger sample on the threshold crossing"_test = [] {
        BlockHarness<gr::DataSet<float>, Simulated4000a> harness({{"serial_number", std::string{"SIM/BENCH-RAPID"}}, {"sample_rate", 100'000.f}, {"channel_ids", std::vector<std::string>{"A"}}, {"channel_ranges", std::vector<float>{5.f}}, //
            {"trigger_source", std::string{"A"}}, {"trigger_threshold", 0.5f}, {"trigger_direction", std::string{"Rising"}}, {"pre_samples", gr::Size_t{100}}, {"post_samples", gr::Size_t{200}}, {"n_captures", gr::Size_t{1}}});
        harness.run();
        expect(awaitCondition(std::chrono::seconds(4), [&] { return harness.sinks[0]->_nSamplesProduced >= 2U; })) << "fewer than two captures in 4 s" << fatal;
        harness.stop();
        for (const auto& capture : harness.sinks[0]->_samples | std::views::take(2)) {
            const auto values = capture.signalValues(0UZ);
            expect(eq(values.size(), 300UZ) >> fatal);
            expect(lt(values[99], 0.5f) && ge(values[100], 0.5f)) << std::format("around the trigger: {} {}", values[99], values[100]);
        }
    };
};

} // namespace fair::picoscope::test

int main() { return boost::ut::cfg<>.run({.report_errors = true}) ? 1 : 0; }
