#ifndef FAIR_PICOSCOPE_PICOSCOPE_HPP
#define FAIR_PICOSCOPE_PICOSCOPE_HPP

#include <fair/picoscope/PicoscopeAPI.hpp>
#include <fair/picoscope/TimingMatcher.hpp>

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/Logger.hpp>
#include <gnuradio-4.0/TriggerMatcher.hpp>
#include <gnuradio-4.0/algorithm/dataset/DataSetUtils.hpp>
#include <gnuradio-4.0/meta/typelist.hpp>
#include <gnuradio-4.0/thread/thread_pool.hpp>

#include <format>

#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <string_view>

namespace fair::picoscope {
using namespace std::literals;

namespace detail {

[[nodiscard]] inline bool isDigitalTrigger(const std::string_view source) { return source.starts_with("DI"); }

/// samples held back before publishing (late timing tags may still land on them); kept by the block, because a GR4 output ring
/// keeps only what is published: written but unpublished slots do not survive its wrap. Consumed from the front without moving
/// the rest each time: the hold-back is 40 ms, 800 k samples per channel at 20 MS/s
template<typename T>
struct HeldSamples {
    std::vector<T> data{};
    std::size_t    begin = 0UZ;

    [[nodiscard]] std::size_t  size() const noexcept { return data.size() - begin; }
    [[nodiscard]] std::span<T> view() noexcept { return std::span(data).subspan(begin); }
    template<std::ranges::input_range TRange>
    void append(TRange&& values) {
        data.append_range(std::forward<TRange>(values));
    }
    void consume(std::size_t n) {
        begin += n;
        if (begin > data.size() / 2UZ) { // compact once half is consumed: amortised O(1) per sample
            data.erase(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(begin));
            begin = 0UZ;
        }
    }
};

/// the offsets in `values` where the trigger turns active: when `rising` at `value ≥ threshold`, re-armed at `threshold − band`;
/// else at `value ≤ threshold`, re-armed at `threshold + band`. `level`: whether the values were at or above `threshold` before
/// them (empty: as the first value, which is then no edge), and after them on return
template<std::ranges::forward_range TValues>
[[nodiscard]] std::vector<std::size_t> findEdges(TValues&& values, float threshold, float band, bool rising, std::optional<bool>& level) {
    if (std::ranges::empty(values)) {
        return {};
    }
    const float              upper = rising ? threshold : threshold + band; // at or above: the state turns high
    const float              lower = rising ? threshold - band : threshold; // at or below: it turns low
    bool                     high  = level.value_or(static_cast<float>(*std::ranges::begin(values)) >= threshold);
    std::vector<std::size_t> edges;
    std::size_t              i = 0UZ;
    for (const auto raw : values) {
        const auto value = static_cast<float>(raw);
        if (!high && value >= upper) {
            high = true;
            if (rising) {
                edges.push_back(i);
            }
        } else if (high && value <= lower) {
            high = false;
            if (!rising) {
                edges.push_back(i);
            }
        }
        ++i;
    }
    level = high;
    return edges;
}

/// a capture's axis, with the trigger `pre` samples in: seconds from it for floating-point samples; for integral ones (the axis has
/// the sample's type) samples from it if signed, from the capture's start if unsigned, held at the type's limits
template<typename TSample>
void fillCaptureAxis(std::span<TSample> axis, std::size_t pre, float sampleRate) {
    const float samplePeriod = 1.0f / sampleRate;
    for (std::size_t i = 0UZ; i < axis.size(); ++i) {
        const std::int64_t fromTrigger = static_cast<std::int64_t>(i) - static_cast<std::int64_t>(pre);
        if constexpr (std::is_integral_v<TSample>) {
            const std::int64_t index = std::is_signed_v<TSample> ? fromTrigger : static_cast<std::int64_t>(i);
            axis[i]                  = static_cast<TSample>(std::clamp<std::int64_t>(index, std::numeric_limits<TSample>::min(), std::numeric_limits<TSample>::max()));
        } else {
            axis[i] = TSample{static_cast<float>(fromTrigger) * samplePeriod};
        }
    }
}

/// what streaming does about the device's FIFO backlog (`backlogFifos`, a fraction of it): past half of it, whole chunks are
/// dropped unconverted until under a quarter, so the read-out catches up instead of the stream stopping; the stream restarts past
/// three quarters (past all of it the device overruns, and what it delivers from then on is corrupt without a sign; the margin
/// covers the estimate, which starts no earlier than the device did), or when dropping lasted longer than one FIFO duration
/// (`droppingForFifos` > 1: a link without headroom, as a 4824A's at 20 MS/s on 8 channels)
enum class BacklogAction { Read, Drop, Restart };

[[nodiscard]] constexpr BacklogAction backlogAction(double backlogFifos, std::optional<double> droppingForFifos) noexcept {
    constexpr double kRestartFrom = 0.75;
    constexpr double kDropFrom    = 0.5;
    constexpr double kReadFrom    = 0.25; // again, once dropping
    if (backlogFifos > kRestartFrom || droppingForFifos.value_or(0.0) > 1.0) {
        return BacklogAction::Restart;
    }
    if (backlogFifos > kDropFrom || (droppingForFifos && backlogFifos >= kReadFrom)) {
        return BacklogAction::Drop;
    }
    return BacklogAction::Read;
}

/// the driver's digital word as published: the port bits, inverted if `invert`
[[nodiscard]] constexpr std::uint16_t digitalWord(std::int16_t raw, bool invert) noexcept { return static_cast<std::uint16_t>(invert ? ~raw : raw); }

/// the pin of a digital trigger source `DI<pin>` (`isDigitalTrigger`); the model's pin count is checked by the caller
[[nodiscard]] inline std::expected<uint, gr::Error> parseDigitalTriggerSource(std::string_view triggerSrc) {
    const std::string_view numberPart = triggerSrc.substr(2);
    if (numberPart.empty()) {
        return std::unexpected(gr::Error(std::format("Cannot parse digital trigger source (`{}`): No digital channel number.", triggerSrc)));
    }
    int value = -1;
    if (const auto [_, ec] = std::from_chars(numberPart.data(), numberPart.data() + numberPart.size(), value); ec != std::errc()) {
        return std::unexpected(gr::Error(std::format("Cannot parse digital trigger source (`{}`): Error parsing digital channel number.", triggerSrc)));
    }
    if (value < 0) {
        return std::unexpected(gr::Error(std::format("Cannot parse digital trigger source (`{}`): negative channel number.", triggerSrc)));
    }
    return static_cast<uint>(value);
}

} // namespace detail

// optional shortening
template<typename T, gr::meta::fixed_string description = "", typename... Arguments>
using A = gr::Annotated<T, description, Arguments...>;

/**
 * We allow only a small set of sample types (SampleType) to be used as the output type for the Picoscope block:
 * - `std::int16_t`: Outputs raw values as-is, without any scaling. Also used for 8-bit native ADC.
 * - `float`: Outputs the physically gain-scaled values of the measurements.
 * - `gr::UncertainValue<float>`: Similar to `float`, but also includes an estimated measurement error as an additional component.
 *
 * The output type also determines the acquisition mode:
 * - For `DataSet<SampleType>`, the acquisition mode is **RapidBlock**.
 * - For `SampleType`, the acquisition mode is **Streaming**.
 */
using PicoscopeOutputTypes = gr::meta::typelist<std::int16_t, float, gr::UncertainValue<float>, gr::DataSet<std::int16_t>, gr::DataSet<float>, gr::DataSet<gr::UncertainValue<float>>>;

template<typename T>
concept PicoscopeOutput = PicoscopeOutputTypes::contains<T>;

template<PicoscopeOutput T, PicoscopeImplementationLike TPSImpl>
struct Picoscope : gr::Block<Picoscope<T, TPSImpl>, PicoscopeOutputTypes::apply<gr::SupportedTypes>> {
    using Description = gr::Doc<"acquires a PicoScope: streaming into sample outputs or rapid block into DataSets, with the timing events of `timingIn` on their trigger edges">;
    using SuperT      = gr::Block<Picoscope, PicoscopeOutputTypes::apply<gr::SupportedTypes>>;

    static constexpr AcquisitionMode acquisitionMode = gr::DataSetLike<T> ? AcquisitionMode::RapidBlock : AcquisitionMode::Streaming;
    static constexpr bool            rawCounts       = [] {
        if constexpr (gr::DataSetLike<T>) {
            return std::is_same_v<typename T::value_type, std::int16_t>;
        } else {
            return std::is_same_v<T, std::int16_t>;
        }
    }();
    using TDigitalOutput                            = std::conditional_t<gr::DataSetLike<T>, gr::DataSet<uint16_t>, uint16_t>;
    static constexpr std::size_t kMaxHeldTimingTags = 1UZ << 14; // timing tags held while nothing can take them: beyond, the oldest go

    struct ChannelIndices {
        std::size_t hardware; // in `TPSImpl::kOutputs`, and the bit in the driver's over-range field
        std::size_t data;     // in the driver's per-poll spans, which hold the enabled channels in hardware order
    };

    struct ChannelConversion {
        float gain;        // s · R / M
        float offset;      // o − s · a
        float uncertainty; // |s| · σ(input), σ at least the quantisation step R / (M √3)

        template<typename TOut>
        [[nodiscard]] TOut to(std::int16_t count) const {
            if constexpr (std::is_same_v<TOut, std::int16_t>) {
                return count;
            } else if constexpr (std::is_same_v<TOut, float>) {
                return offset + gain * static_cast<float>(count);
            } else {
                return gr::UncertainValue(offset + gain * static_cast<float>(count), uncertainty);
            }
        }
    };

    struct ArmTransitions {
        bool        armed         = false; // after the batch
        bool        disarmed      = false; // the acquisition armed when the batch began was disarmed in it
        std::size_t missedWindows = 0UZ;   // arm windows that opened and closed within the batch, before the device could be armed
    };

    struct HeldFetch {                                       // one acquisition's captures, held back until their timing tags can have arrived
        std::vector<std::vector<T>>           dataSets{};    // [output][capture], empty for an output not written
        std::vector<TDigitalOutput>           digital{};     // [capture], if written
        std::vector<std::vector<std::size_t>> edges{};       // [capture]: trigger edges, samples into the capture
        std::vector<std::uint64_t>            timestamps{};  // [capture]: device samples from the first capture's trigger; empty without
        std::vector<std::string>              channelIds{};  // `channel_ids` when fetched
        std::int64_t                          fetchedNs = 0; // host time the driver reported the captures complete
        float                                 sampleRate{};
        std::size_t                           preSamples  = 0UZ;
        std::size_t                           captureSize = 0UZ;
    };

    /// streaming: the samples held back for late timing tags, and the layout they were acquired with
    struct HeldBack {
        std::array<detail::HeldSamples<T>, TPSImpl::kNAnalogChannels> samples{}; // `count` each, per acquired channel
        detail::HeldSamples<std::uint16_t>                            digital{}; // and of the digital word, if acquired
        std::size_t                                                   count = 0UZ;
        std::vector<std::pair<std::size_t, std::int16_t>>             overRange{};             // over-range bits of a chunk, at its first held sample
        std::optional<bool>                                           triggerLevel{};          // after the newest held sample; empty: taken from the next one
        std::vector<std::string>                                      channelIds{};            // the `channel_ids` they were acquired with
        bool                                                          digitalAcquired = false; // and whether the digital word was
    };

    /// streaming: the host time base of the running device stream, restarted with it
    struct StreamClock {
        std::uint64_t                      samplesSinceStart = 0U; // the device's: delivered, also those dropped, and estimated pause losses
        timingmatcher::StreamStartEstimate start{};
        std::optional<std::int64_t>        drainingSinceNs{}; // the device's FIFO passed half full: chunks are dropped unconverted
    };

    struct StreamingState {
        HeldBack                      held{};
        StreamClock                   clock{};
        std::size_t                   nPublished = 0UZ;         // since `start()`: the matcher's stream indices
        std::size_t                   nDropped   = 0UZ;         // since the last sample written (outputs full): tagged on the next one
        std::optional<std::int64_t>   restartGapFromNs{};       // host time of the first sample a FIFO overrun lost, until the restarted stream delivers
        std::optional<std::int64_t>   lastPollNs{};             // `verbose_console`: the previous poll with samples
        std::vector<gr::property_map> timingTags{};             // read while nothing could be published: the matcher's next call takes them first
        std::size_t                   nTimingTagsDropped = 0UZ; // beyond `kMaxHeldTimingTags` meanwhile: reported then
    };

    struct RapidBlockState {
        bool                          armed        = false;
        bool                          fetchPending = false; // a disarmed acquisition the next poll (paused) ends and fetches
        std::deque<HeldFetch>         heldFetches{};
        std::vector<gr::property_map> captureTags{};             // timing tags not yet paired with a capture
        bool                          stopWhenPublished = false; // `trigger_once`: the stream ends once its capture is out
    };

    struct NoState {};

    gr::PortIn<std::uint8_t, gr::Async, gr::Optional>     timingIn;
    std::array<gr::PortOut<T>, TPSImpl::kNAnalogChannels> out;
    gr::PortOut<TDigitalOutput>                           digitalOut; // models with digital ports (3000A, 5000A MSO)

    A<std::string, "serial number, empty selects first available device">                                                                                             serial_number;
    A<float, "sample rate", gr::Visible, gr::Limits<1.f, TPSImpl::kMaxSampleRate>>                                                                                    sample_rate  = 10000.f;
    A<gr::Size_t, "pre-samples">                                                                                                                                      pre_samples  = 1000;  // RapidBlock mode only
    A<gr::Size_t, "post-samples">                                                                                                                                     post_samples = 1000;  // RapidBlock mode only
    A<gr::Size_t, "no. captures (rapid block mode)">                                                                                                                  n_captures   = 1;     // RapidBlock mode only
    A<bool, "trigger once (rapid block mode)">                                                                                                                        trigger_once = false; // RapidBlock mode only
    A<bool, "do arm at start?">                                                                                                                                       auto_arm     = true;
    A<std::vector<std::string>, "IDs of enabled channels: `A`, `B`, `C` etc.">                                                                                        channel_ids;
    A<std::vector<float>, "Voltage range of enabled channels", gr::Unit<"V">>                                                                                         channel_ranges;
    A<std::vector<float>, "analog offset the device adds before the ADC", gr::Unit<"V">>                                                                              channel_analog_offsets;
    A<std::vector<std::string>, "Coupling modes of enabled channels">                                                                                                 channel_couplings;
    A<std::vector<std::string>, "Signal names of enabled channels">                                                                                                   signal_names;
    A<std::vector<std::string>, "Signal units of enabled channels">                                                                                                   signal_units;
    A<std::vector<std::string>, "Signal quantity of enabled channels">                                                                                                signal_quantities;
    A<std::vector<float>, "Signal scales of the enabled channels">                                                                                                    signal_scales;  // only for floats and UncertainValues
    A<std::vector<float>, "offset of the physical-unit conversion, after signal_scales">                                                                              signal_offsets; // only for floats and UncertainValues
    A<std::string, "trigger channel (A, B, C, ... or DI1, DI2, DI3, ... EXTERNAL)">                                                                                   trigger_source;
    A<float, "trigger threshold, analog only">                                                                                                                        trigger_threshold          = 0.f;
    A<TriggerDirection, "trigger direction">                                                                                                                          trigger_direction          = TriggerDirection::Rising;
    A<std::string, "arm trigger: `<trigger_name>[/<ctx>]`, if empty not used">                                                                                        trigger_arm                = "";    // RapidBlock mode only
    A<std::string, "disarm trigger: `<trigger_name>[/<ctx>]`, if empty not used">                                                                                     trigger_disarm             = "";    // RapidBlock mode only
    A<bool, "Enable digital inputs">                                                                                                                                  digital_port_enable        = false; // only used if digital ports are available: 3000a, 5000a series
    A<bool, "invert digital port output">                                                                                                                             digital_port_invert_output = false; // only used if digital ports are available: 3000a, 5000a series
    A<gr::Size_t, "matcher timeout", gr::Unit<"ns">, gr::Doc<"host-time error bound of pairing a timing event with an edge before the fitted WR time base is valid">> matcher_timeout            = 10'000'000U;
    // 40 ms: timing tags arrive up to 15 ms after their event (saftlib, TimingSource) and host stalls reach 36 ms (measured)
    A<gr::Size_t, "matcher hold-back", gr::Unit<"ns">, gr::Doc<"how long acquired samples are held back for the timing tags of their events">> matcher_hold_back = 40'000'000U;
    A<bool, "verbose console">                                                                                                                 verbose_console   = false;

    GR_MAKE_REFLECTABLE(Picoscope, timingIn, out, digitalOut, serial_number, sample_rate, pre_samples, post_samples, n_captures, auto_arm, trigger_once, channel_ids, signal_names, signal_units, signal_quantities, //
        channel_ranges, channel_analog_offsets, signal_scales, signal_offsets, channel_couplings, trigger_source, trigger_threshold, trigger_direction, digital_port_enable, digital_port_invert_output, trigger_arm, trigger_disarm, matcher_timeout, matcher_hold_back, verbose_console);

private:
    std::optional<PicoscopeWrapper<TPSImpl>> _picoscope;

    std::vector<ChannelIndices>                         _channelIndices{};             // per `channel_ids` entry, kept by `configureDevice`: parsing the ids per poll cost 22 % of the acquisition thread
    bool                                                _configurationError   = false; // reported by `configureDevice`: no acquisition until the settings are valid
    std::size_t                                         _nTimingTagsDiscarded = 0UZ;   // meanwhile: reported once the settings are valid
    bool                                                _digitalAcquired      = false; // the digital word is acquired: ports enabled, or a digital trigger
    std::optional<std::size_t>                          _triggerChannelIdx{};          // the output of the analog trigger channel, if `configureDevice` accepted it
    std::optional<uint>                                 _triggerPin{};                 // the digital input of the trigger, if it accepted it
    gr::trigger::BasicTriggerNameCtxMatcher::MatchState _armFilter{};                  // compiled `trigger_arm` and `trigger_disarm`
    gr::trigger::BasicTriggerNameCtxMatcher::MatchState _disarmFilter{};

    std::array<bool, TPSImpl::kNAnalogChannels> _signalInfoTagPublished{false};
    bool                                        _acquisitionRestartPending = false; // an acquisition setting changed: restart before the next poll
    float                                       _reportedSampleRate        = 0.f;   // the driver's actual rate last put back and logged
    timingmatcher::TimingMatcher                _tagMatcher{.timeout = std::chrono::nanoseconds(matcher_timeout.value)};

    [[no_unique_address]] std::conditional_t<acquisitionMode == AcquisitionMode::Streaming, StreamingState, NoState>   _streaming{};
    [[no_unique_address]] std::conditional_t<acquisitionMode == AcquisitionMode::RapidBlock, RapidBlockState, NoState> _rapidBlock{};

    gr::thread_pool::PooledIoTask _ioTask;                 // the acquisition loop; declared after `_picoscope`, so destruction joins it before the unit goes
    std::atomic<std::size_t>      _nAcquisitionPolls{0UZ}; // iterations of the acquisition loop done

public:
    using SuperT::SuperT; // inherit Block constructor

    /// iterations of the acquisition loop done so far: a test waits on it for the loop to have passed a point
    [[nodiscard]] std::size_t nAcquisitionPolls() const { return _nAcquisitionPolls.load(std::memory_order_acquire); }

    void start() {
        if (_picoscope) { // again: the initial settings are applied in `Block::init()`, before the scheduler connects the message ports, so what they reported reached no one
            configureDevice();
        }
        // an output that carries data needs room: streaming for the held-back samples and a driver chunk (else samples are dropped), rapid block for an acquisition's captures
        const std::size_t needed    = acquisitionMode == AcquisitionMode::Streaming ? static_cast<std::size_t>(std::ceil(static_cast<double>(matcher_hold_back.value) * 1e-9 * static_cast<double>(sample_rate.value))) + detail::streamingChunkSamples(sample_rate) : static_cast<std::size_t>(n_captures.value);
        const auto        checkRoom = [&](std::string_view port, const auto& output) {
            if (!output.isConnected() || output.bufferSize() >= needed) {
                return;
            }
            const std::string consequence = acquisitionMode == AcquisitionMode::Streaming ? std::format("holds {} samples: the hold-back and a driver chunk need {}, samples will be dropped", output.bufferSize(), needed) //
                                                                                                 : std::format("holds {} DataSets, fewer than n_captures = {}: no acquisition can be published", output.bufferSize(), needed);
            this->emitErrorMessage("start()", gr::Error(std::format("port {} {}", port, consequence)));
        };
        for (const auto& [i, port] : std::views::zip(std::views::iota(0UZ), out) | std::views::take(channel_ids.value.size())) {
            checkRoom(std::format("out[{}]", i), port);
        }
        if (_digitalAcquired) {
            checkRoom("digitalOut", digitalOut);
        }
        _streaming  = {}; // a previous run's samples and tags are stale
        _rapidBlock = {};
        startAcquisition();                           // the loop polls: a poll without a data handler here would drop the data it fetches
        if (gr::lifecycle::isActive(this->state())) { // the loop's own condition: a `start()` outside the lifecycle (opening the unit early) only opens it
            _ioTask.start([this] { acquisitionLoop(); });
        }
    }

    void stop() {
        if (!_ioTask.stopAndJoin()) { // called from the acquisition loop itself (`requestStop()`): it closes the unit when it exits
            return;
        }
        _picoscope.reset(); // the wrapper ends the acquisition and releases the unit, so that another process can open it
    }

    gr::work::Result work(std::size_t requestedWork = std::numeric_limits<std::size_t>::max(), [[maybe_unused]] gr::device::DeviceContext& computeBackend = gr::device::hostBackend()) noexcept {
        if (auto done = this->ioTaskDone(requestedWork, _ioTask)) { // also when the acquisition ended (driver failure, `trigger_once`)
            return *done;
        }
        return {requestedWork, 1UZ, gr::work::Status::OK};
    }

    void settingsChanged(const gr::property_map& oldSettings, const gr::property_map& newSettings) {
        _tagMatcher.timeout = std::chrono::nanoseconds(matcher_timeout);

        const auto changed = [&](std::string_view key) { // a context activation stages every stored setting, changed or not
            const auto newValue = newSettings.find(key);
            const auto oldValue = oldSettings.find(key);
            return newValue != newSettings.end() && (oldValue == oldSettings.end() || !((*oldValue).second == (*newValue).second));
        };

        if (newSettings.contains("channel_ranges")) { // put back what the device uses: GR4 keeps it, so the setting, the scaling and the signal info agree
            std::vector<float> used = channel_ranges.value | std::views::transform(supportedRange<TPSImpl>) | std::ranges::to<std::vector>();
            for (const auto& [i, requested, range] : std::views::zip(std::views::iota(0UZ), channel_ranges.value, used)) {
                if (requested != range) {
                    gr::log::warning("{}: channel_ranges[{}] = {} V is not a range of this model: ±{} V is used", this->name.value, i, requested, range);
                }
            }
            channel_ranges.value = std::move(used);
        }
        if (!_picoscope || changed("serial_number")) {
            _picoscope.emplace(serial_number, verbose_console);
        }
        configureDevice();

        if (newSettings.contains("trigger_arm") || newSettings.contains("trigger_disarm")) { // GR4's filter syntax: `<name>[/<context>]`, `*`, `!`
            const auto compile = [this](std::string_view key, std::string_view filter) {
                auto compiled = gr::trigger::BasicTriggerNameCtxMatcher::compile(filter, gr::trigger::BasicTriggerNameCtxMatcher::MatchMode::pulse);
                if (!compiled) {
                    this->emitErrorMessage("settingsChanged()", gr::Error(std::format("{} '{}': {}", key, filter, compiled.error().message)));
                    return gr::trigger::BasicTriggerNameCtxMatcher::MatchState{}; // matches nothing
                }
                return *compiled;
            };
            _armFilter    = compile("trigger_arm", trigger_arm.value);
            _disarmFilter = compile("trigger_disarm", trigger_disarm.value);

            if (!trigger_arm.value.empty() && !trigger_disarm.value.empty() && trigger_arm == trigger_disarm) {
                this->emitErrorMessage("settingsChanged()", gr::Error("Ill-formed settings: `trigger_arm` == `trigger_disarm`"));
            }
        }

        constexpr std::array kAcquisitionSettings{"serial_number", "sample_rate", "channel_ids", "channel_ranges", "channel_analog_offsets", "channel_couplings", "trigger_source", "trigger_threshold", "trigger_direction", "digital_port_enable", "signal_scales", "signal_offsets"};
        constexpr std::array kRapidBlockSettings{"pre_samples", "post_samples", "n_captures"};
        const bool           rateInUse = _picoscope && (sample_rate == _picoscope->actualSampleRate() || sample_rate == _reportedSampleRate);                                                         // put back by `applyActualSampleRate`, also once the acquisition stopped (`trigger_once`)
        if (const auto minHoldBack = static_cast<gr::Size_t>(std::min<std::uint64_t>(2ULL * matcher_timeout.value, std::numeric_limits<gr::Size_t>::max())); matcher_hold_back.value < minHoldBack) { // an edge is held while its event's window may still pair it
            gr::log::warning("{}: matcher_hold_back {} ns is below twice matcher_timeout ({} ns): {} ns is used", this->name.value, matcher_hold_back.value, matcher_timeout.value, minHoldBack);
            matcher_hold_back = minHoldBack;
        }
        if (std::ranges::any_of(std::array{"signal_names", "signal_units", "signal_quantities"}, changed)) {
            _signalInfoTagPublished.fill(false); // streaming: the next samples carry the signal info again (a DataSet reads them per capture)
        }
        const auto restarts = [&](std::string_view key) { return changed(key) && !(rateInUse && key == "sample_rate"); };
        if (std::ranges::any_of(kAcquisitionSettings, restarts) || (acquisitionMode == AcquisitionMode::RapidBlock && std::ranges::any_of(kRapidBlockSettings, restarts))) {
            _acquisitionRestartPending = true; // also when stopping: `configureDevice` changed the layout the held samples have; `start()` clears it
        }
    }

    /// owns the unit while running (as GR4's SDR sources do): polls the driver at its own pace, independent of the scheduler, and writes the outputs
    void acquisitionLoop() {
        constexpr auto kPollPeriod = std::chrono::milliseconds(1); // a streaming poll fetches up to one overview buffer (≥ 16 ms of data): a backlog is caught up at ≥ 16× real time
        while (gr::lifecycle::isActive(this->state()) && !_ioTask.stopRequested()) {
            const auto pollStart = std::chrono::steady_clock::now();
            this->applyChangedSettings(); // on the thread that owns the unit, before any output span is reserved
            const gr::work::Status status = acquireOnce();
            if (status == gr::work::Status::DONE) {
                break;
            }
            if (status == gr::work::Status::OK) {
                this->notifyProgress(); // stream publishes do not wake the scheduler
            }
            _nAcquisitionPolls.fetch_add(1UZ, std::memory_order_release);
            std::this_thread::sleep_until(pollStart + kPollPeriod);
        }
        this->publishEoS();
        _picoscope.reset(); // also after a stop requested from this thread, which `stop()` cannot join
    }

    /// the outputs that carry data in this poll: the connected ones of `channel_ids`, and the digital word if acquired and
    /// connected; the others publish nothing
    struct WrittenOutputs {
        std::array<bool, TPSImpl::kNAnalogChannels> analog{};
        bool                                        digital = false;
        std::size_t                                 space   = std::numeric_limits<std::size_t>::max(); // the fewest items one of them takes

        [[nodiscard]] bool operator()(std::size_t k) const { return k < analog.size() && analog[k]; }
    };

    /// `n` items on the written outputs, none on the others
    template<gr::OutputSpanLike TOutSpan>
    static void publishWritten(std::span<TOutSpan> outputs, gr::OutputSpanLike auto& digitalOutSpan, const WrittenOutputs& written, std::size_t n) {
        for (std::size_t k = 0UZ; k < outputs.size(); ++k) {
            outputs[k].publish(written(k) ? n : 0UZ);
        }
        digitalOutSpan.publish(written.digital ? n : 0UZ);
    }

    gr::work::Status acquireOnce() {
        auto timingSpan = timingIn.template get<gr::SpanReleasePolicy::ProcessNone>(timingIn.isConnected() ? timingIn.streamReader().available() : 0UZ);
        if (_configurationError && !_acquisitionRestartPending) { // reported once by `configureDevice`; nothing is acquired to place the timing tags on
            return consumeTiming(timingSpan, [this](gr::property_map&&) { ++_nTimingTagsDiscarded; }) ? gr::work::Status::OK : gr::work::Status::INSUFFICIENT_INPUT_ITEMS;
        }
        const auto                                                  reserveAll  = [](auto& port) { return port.template tryReserve<gr::SpanReleasePolicy::ProcessNone>(port.isConnected() ? port.streamWriter().available() : 0UZ); };
        auto                                                        outputSpans = [&]<std::size_t... k>(std::index_sequence<k...>) { return std::array{reserveAll(out[k])...}; }(std::make_index_sequence<TPSImpl::kNAnalogChannels>{});
        auto                                                        digitalSpan = reserveAll(digitalOut);
        const std::span<typename decltype(outputSpans)::value_type> outputs(outputSpans);
        WrittenOutputs                                              written{.digital = _digitalAcquired && digitalSpan.isConnected};
        for (std::size_t k = 0UZ; k < std::min(channel_ids.value.size(), outputs.size()); ++k) {
            written.analog[k] = outputs[k].isConnected;
            if (written.analog[k]) {
                written.space = std::min(written.space, outputs[k].size());
            }
        }
        if (written.digital) {
            written.space = std::min(written.space, digitalSpan.size());
        }
        if constexpr (acquisitionMode == AcquisitionMode::Streaming) {
            return acquireStreaming(timingSpan, outputs, digitalSpan, written);
        } else {
            return acquireRapidBlock(timingSpan, outputs, digitalSpan, written);
        }
    }

    template<gr::OutputSpanLike TOutSpan>
    requires(acquisitionMode == AcquisitionMode::Streaming)
    gr::work::Status acquireStreaming(gr::InputSpanLike auto& timingInSpan, std::span<TOutSpan> outputs, gr::OutputSpanLike auto& digitalOutSpan, const WrittenOutputs& written) {
        // the spans are `ProcessNone`: an early return publishes and consumes nothing
        HeldBack&         held           = _streaming.held;
        StreamClock&      clock          = _streaming.clock;
        std::size_t       nSamples       = 0UZ;
        std::size_t       samplesDropped = 0UZ;
        const std::size_t nAcquired      = std::min(channel_ids.value.size(), outputs.size());
        const auto        copyHeld       = [&](std::size_t n) { // the oldest `n` held samples into the outputs (connected ones only)
            for (std::size_t k = 0UZ; k < nAcquired; ++k) {
                if (written(k)) {
                    std::ranges::copy(held.samples[k].view().first(n), outputs[k].begin());
                }
                held.samples[k].consume(n);
            }
            if (_digitalAcquired) {
                if (written.digital) {
                    std::ranges::copy(held.digital.view().first(n), digitalOutSpan.begin());
                }
                held.digital.consume(n);
            }
        };
        const auto overRangeTag = [] {
            gr::property_map map;
            detail::setAcquisitionFlag(map, kOverRangeFlag);
            return map;
        };
        const auto overRangeTags = [&](std::size_t channelIdx, std::size_t n) { // the held over-range flags of the first `n` samples
            const auto hardwareBit = static_cast<std::int16_t>(1 << _channelIndices[channelIdx].hardware);
            return held.overRange | std::views::filter([n, hardwareBit](const auto& flag) { return flag.first < n && (flag.second & hardwareBit) != 0; }) | std::views::keys;
        };
        if (_acquisitionRestartPending) { // publish what the previous acquisition delivered, then restart with the new settings
            const bool        sameLayout = channel_ids.value == held.channelIds && _digitalAcquired == held.digitalAcquired;
            const std::size_t nFlush     = sameLayout ? std::min(held.count, written.space) : 0UZ; // held per the old channels: never on new ones
            if (!sameLayout && held.count > 0UZ) {
                gr::log::warning("{}: the channels changed: {} held samples of the previous acquisition are discarded", this->name.value, held.count);
            }
            copyHeld(nFlush);
            for (std::size_t k = 0UZ; k < outputs.size(); ++k) {
                if (written(k) && nFlush > 0UZ) { // flushed only with the same, valid channels: `_channelIndices` may be of other ones
                    for (const std::size_t index : overRangeTags(k, nFlush)) {
                        outputs[k].publishTag(overRangeTag(), index);
                    }
                }
            }
            publishWritten(outputs, digitalOutSpan, written, nFlush);
            _streaming.nPublished += nFlush;
            _streaming.nDropped += sameLayout ? held.count - nFlush : 0UZ; // what did not fit
            held = {};
            startAcquisition();
            return gr::work::Status::OK;
        }
        checkDeviceBacklog(detail::nowNs());
        const std::int64_t pollNs  = detail::nowNs();
        const auto         convert = [&](std::span<std::span<const std::int16_t>> data, std::int16_t overflow) {
            nSamples = data[0].size();
            if (verbose_console) {
                const std::int64_t thisPollNs = detail::nowNs(); // per block: a function-local static was shared by every block's thread
                std::println("Streaming Update: {}; {}; {}; {}; {}", thisPollNs, nSamples, static_cast<float>(nSamples) * 1e9f / sample_rate.value, thisPollNs - _streaming.lastPollNs.value_or(thisPollNs), std::this_thread::get_id());
                _streaming.lastPollNs = thisPollNs;
            }
            if (nSamples + held.count > written.space) { // keep what fits after the held-back samples, count the rest
                const std::size_t fits = written.space > held.count ? written.space - held.count : 0UZ;
                samplesDropped         = nSamples - fits;
                nSamples               = fits;
            }
            for (std::size_t channelIdx = 0UZ; channelIdx < nAcquired; ++channelIdx) {
                const ChannelConversion conversion = channelConversion(channelIdx);
                held.samples[channelIdx].append(data[_channelIndices[channelIdx].data].first(nSamples) | std::views::transform([&conversion](std::int16_t count) { return conversion.template to<T>(count); }));
            }
            if (overflow != 0 && nSamples > 0UZ) {
                held.overRange.emplace_back(held.count, overflow);
            }
            if constexpr (TPSImpl::kNDigitalChannels > 0) {
                if (_digitalAcquired) {
                    held.digital.append(data.back().first(nSamples) | std::views::transform([invert = digital_port_invert_output.value](std::int16_t raw) { return detail::digitalWord(raw, invert); }));
                }
            }
        };
        std::expected<void, Error> pollResult;
        if (clock.drainingSinceNs) {                     // short-circuit: whole chunks counted, never converted, as fast as the driver hands them over
            constexpr std::size_t kMaxDrainPolls = 16UZ; // ≤ 16 overview buffers per pass: settings and stops are still served within milliseconds
            const auto            drop           = [&samplesDropped](std::span<std::span<const std::int16_t>> data, std::int16_t /*overflow*/) { samplesDropped += data[0].size(); };
            for (std::size_t i = 0UZ; i < kMaxDrainPolls; ++i) {
                const std::size_t droppedBefore = samplesDropped;
                pollResult                      = _picoscope->poll(drop);
                if (!pollResult || samplesDropped == droppedBefore) {
                    break;
                }
            }
        } else {
            pollResult = _picoscope->poll(convert);
        }
        const std::uint64_t pauseLosses = _picoscope->takeSamplesLostToPauses(); // the acquisition paused for a generator setting
        _streaming.nDropped += static_cast<std::size_t>(pauseLosses);
        clock.samplesSinceStart += pauseLosses + nSamples + samplesDropped;
        const float sampleRate = applyActualSampleRate();
        if (nSamples + samplesDropped > 0UZ) { // a poll without samples bounds nothing
            clock.start.update(detail::nowNs(), clock.samplesSinceStart, static_cast<double>(sampleRate));
            if (_streaming.restartGapFromNs) { // estimated: from the first lost sample to the restarted stream's first one
                _streaming.nDropped += static_cast<std::size_t>(std::max(0.0, std::round(timingmatcher::HostTimeBase{.startNs = *_streaming.restartGapFromNs, .sampleRate = static_cast<double>(sampleRate)}.indexOf(*clock.start.startNs))));
                _streaming.restartGapFromNs.reset();
            }
        }
        const timingmatcher::HostTimeBase sampleTimes{.startNs = clock.start.startNs.value_or(pollNs), .sampleRate = static_cast<double>(sampleRate)}; // of the stream's samples since its start
        const auto                        firstNewIndex     = static_cast<std::int64_t>(clock.samplesSinceStart - samplesDropped - nSamples);          // signed: held samples may precede a restarted stream
        const std::int64_t                firstNewSampleNs  = sampleTimes.timeOf(static_cast<double>(firstNewIndex));
        const std::int64_t                firstHeldSampleNs = sampleTimes.timeOf(static_cast<double>(firstNewIndex - static_cast<std::int64_t>(held.count)));
        if (!pollResult && reportDriverError(pollResult.error())) {
            return gr::work::Status::DONE;
        }
        // a gap (samples dropped because the outputs were full) is tagged once, on the first sample written after it, with all dropped since
        const std::optional<std::size_t> droppedBefore = _streaming.nDropped > 0UZ && nSamples > 0UZ ? std::optional{_streaming.nDropped} : std::nullopt;
        _streaming.nDropped                            = (droppedBefore ? 0UZ : _streaming.nDropped) + samplesDropped;
        const bool gap                                 = droppedBefore.has_value() || samplesDropped > 0UZ; // publish all that is written, so no earlier tag is left pending
        if (nSamples + held.count == 0UZ || nSamples + held.count > written.space) {                        // nothing new, or no room for the held samples yet: the timing tags wait for the matcher's next call
            const bool timingRead = consumeTiming(timingInSpan, [this](gr::property_map&& tag) { _streaming.timingTags.push_back(std::move(tag)); });
            if (const std::size_t excess = _streaming.timingTags.size() > kMaxHeldTimingTags ? _streaming.timingTags.size() - kMaxHeldTimingTags : 0UZ; excess > 0UZ) {
                _streaming.timingTags.erase(_streaming.timingTags.begin(), _streaming.timingTags.begin() + static_cast<std::ptrdiff_t>(excess)); // the oldest: of samples dropped meanwhile, most likely
                _streaming.nTimingTagsDropped += excess;
            }
            if (timingRead) {
                return gr::work::Status::OK;
            }
            return nSamples + held.count == 0UZ ? gr::work::Status::INSUFFICIENT_INPUT_ITEMS : gr::work::Status::INSUFFICIENT_OUTPUT_ITEMS;
        }
        if (_streaming.nTimingTagsDropped > 0UZ) {
            gr::log::warning("{}: {} timing tags dropped while the outputs had no room (at most {} are held)", this->name.value, std::exchange(_streaming.nTimingTagsDropped, 0UZ), kMaxHeldTimingTags);
        }
        if (droppedBefore) {
            held.triggerLevel.reset(); // the trigger state does not continue across dropped samples
        }
        const auto newEdges = [&]() -> std::vector<std::size_t> {
            if (_triggerChannelIdx) {
                return findAnalogTriggers(*_triggerChannelIdx, held.samples[*_triggerChannelIdx].view().subspan(held.count), held.triggerLevel);
            }
            if constexpr (TPSImpl::kNDigitalChannels > 0) {
                if (_triggerPin && _digitalAcquired) {
                    return findDigitalTriggers(*_triggerPin, held.digital.view().subspan(held.count), held.triggerLevel);
                }
            }
            return {}; // none configured, or rejected by `configureDevice`
        }();
        // the matcher works on output-stream indices: samples published since the acquisition started, then the held and new ones
        const std::size_t                 firstUnpublished = _streaming.nPublished;
        const std::size_t                 acquiredEnd      = firstUnpublished + held.count + nSamples;
        const std::vector<std::size_t>    edges            = newEdges | std::views::transform([first = firstUnpublished + held.count](std::size_t offset) { return first + offset; }) | std::ranges::to<std::vector>();
        std::vector<gr::property_map>     timingTags       = std::exchange(_streaming.timingTags, {});
        const bool                        timingRead       = consumeTiming(timingInSpan, [&timingTags](gr::property_map&& tag) { timingTags.push_back(std::move(tag)); }); // every timing tag goes to the matcher, which keeps what it cannot place yet
        const timingmatcher::HostTimeBase host             = timingmatcher::HostTimeBase::withSampleAt(firstHeldSampleNs, static_cast<double>(firstUnpublished), static_cast<double>(sampleRate));
        const std::size_t                 publishEnd       = gap ? acquiredEnd : timingmatcher::heldBackEnd(detail::nowNs(), static_cast<std::int64_t>(matcher_hold_back.value), host, firstUnpublished, acquiredEnd); // a timing tag arriving later still finds its sample held
        if (droppedBefore) {
            _tagMatcher.resetFit(); // the new samples follow a gap: no prediction from before it
        }
        auto matchedTags = _tagMatcher.match(timingTags, edges, {.firstUnpublished = firstUnpublished, .publishEnd = publishEnd, .acquiredEnd = acquiredEnd}, host);
        if (gap) {
            if (const std::size_t discarded = _tagMatcher.reset(); discarded > 0UZ) { // the time base does not continue across dropped samples
                gr::log::warning("{}: {} timing events not placed before a gap of dropped samples are discarded", this->name.value, discarded);
            }
        }
        const std::size_t nPublish           = publishEnd - firstUnpublished;
        const auto        publishTagsInOrder = [&](auto& output, std::optional<std::size_t> channelIdx) { // the block's tags first at a shared index
            std::vector<std::pair<std::size_t, gr::property_map>> blockTags;
            if (channelIdx) {
                for (const std::size_t index : overRangeTags(*channelIdx, nPublish)) {
                    blockTags.emplace_back(index, overRangeTag());
                }
            }
            if (droppedBefore) { // the gap, on the chunk's first new sample (its over-range flag shares the index and follows)
                blockTags.emplace(std::ranges::lower_bound(blockTags, held.count, {}, &std::pair<std::size_t, gr::property_map>::first), held.count, gr::property_map{{gr::tag::kNDroppedSamples, static_cast<gr::Size_t>(*droppedBefore)}});
            }
            if (verbose_console && nSamples > 0UZ && nPublish > held.count) {
                blockTags.emplace_back(held.count, gr::property_map{{gr::tag::kUserData, gr::property_map{{"chunk_start_time", static_cast<std::uint64_t>(firstNewSampleNs)}}}});
            }
            auto blockTag = blockTags.begin();
            for (const auto& [streamIndex, map] : matchedTags.tags) {
                const std::size_t index = streamIndex - firstUnpublished;
                for (; blockTag != blockTags.end() && blockTag->first <= index; ++blockTag) {
                    output.publishTag(blockTag->second, blockTag->first);
                }
                output.publishTag(map, index);
            }
            for (; blockTag != blockTags.end(); ++blockTag) {
                output.publishTag(blockTag->second, blockTag->first);
            }
        };

        copyHeld(nPublish);
        for (const auto& [channelIdx, output] : std::views::zip(std::views::iota(0UZ), outputs)) {
            if (!written(channelIdx)) {
                continue; // publishes nothing
            }
            if (!_signalInfoTagPublished[channelIdx] && nPublish > 0) {
                output.publishTag(channelToTagMap(channelIdx, sampleRate), 0);
                _signalInfoTagPublished[channelIdx] = true;
            }
            publishTagsInOrder(output, channelIdx);
        }
        if (written.digital) {
            publishTagsInOrder(digitalOutSpan, std::nullopt);
        }
        publishWritten(outputs, digitalOutSpan, written, nPublish);
        _streaming.nPublished += nPublish;
        assert(held.count + nSamples >= nPublish);
        held.count = held.count + nSamples - nPublish;
        std::erase_if(held.overRange, [nPublish](const auto& flag) { return flag.first < nPublish; });
        for (auto& flag : held.overRange) {
            flag.first -= nPublish;
        }
        for (const auto& msg : matchedTags.messages) { // dropped or doubtful timing events: for the operator, without stopping the acquisition
            gr::log::warning("{}: timing matcher: {}", this->name.value, msg);
        }
        return nPublish > 0UZ || timingRead ? gr::work::Status::OK : gr::work::Status::INSUFFICIENT_INPUT_ITEMS;
    }

    /// the device's FIFO backlog, from the time base (samples it acquired by `nowNs` that were not fetched), before each poll; see
    /// `detail::backlogAction`
    void checkDeviceBacklog(std::int64_t nowNs) {
        StreamClock&        clock = _streaming.clock;
        const float         rate  = _picoscope->actualSampleRate();
        const std::uint64_t fifo  = _picoscope->streamingFifoSamples();
        if (!clock.start.startNs || rate <= 0.f || fifo == 0U) {
            return;
        }
        const double                      fifoSamples = static_cast<double>(fifo);
        const timingmatcher::HostTimeBase sampleTimes{.startNs = *clock.start.startNs, .sampleRate = static_cast<double>(rate)};
        const double                      backlog     = sampleTimes.indexOf(nowNs) - static_cast<double>(clock.samplesSinceStart);
        const std::optional<double>       droppingFor = clock.drainingSinceNs.transform([&](std::int64_t sinceNs) { return timingmatcher::HostTimeBase{.startNs = sinceNs, .sampleRate = sampleTimes.sampleRate}.indexOf(nowNs) / fifoSamples; }); // [FIFO durations]
        switch (detail::backlogAction(backlog / fifoSamples, droppingFor)) {
        case detail::BacklogAction::Restart:
            gr::log::warning("{}: restarting the stream, {} ({:.0f} samples behind, the FIFO holds {})", this->name.value, droppingFor.value_or(0.0) > 1.0 ? "dropping did not catch up within one FIFO duration" : "the FIFO is three quarters full", backlog, fifo);
            _streaming.restartGapFromNs = sampleTimes.timeOf(static_cast<double>(clock.samplesSinceStart));
            _picoscope->restartAcquisition();
            clock = {}; // the restarted stream has a time base of its own
            break;
        case detail::BacklogAction::Drop:
            if (!clock.drainingSinceNs) {
                gr::log::warning("{}: the read-out falls behind the device ({:.0f} of {} FIFO samples): dropping until under a quarter", this->name.value, backlog, fifo);
                clock.drainingSinceNs = nowNs;
            }
            break;
        case detail::BacklogAction::Read: clock.drainingSinceNs.reset(); break;
        }
    }

    template<gr::OutputSpanLike TOutSpan>
    requires(acquisitionMode == AcquisitionMode::RapidBlock)
    gr::work::Status acquireRapidBlock(gr::InputSpanLike auto& timingInSpan, std::span<TOutSpan> outputs, gr::OutputSpanLike auto& digitalOutSpan, const WrittenOutputs& written) {
        using TSample = typename T::value_type;
        if (_acquisitionRestartPending) { // an early return publishes and consumes nothing: the spans are `ProcessNone`
            startAcquisition();
            return gr::work::Status::OK;
        }
        const ArmTransitions transitions = applyArmTags(timingInSpan);
        if (transitions.missedWindows > 0UZ) {
            gr::log::warning("{}: {} arm window(s) opened and closed before the device could be armed: not captured", this->name.value, transitions.missedWindows);
        }
        _rapidBlock.armed = transitions.armed;
        _rapidBlock.fetchPending |= transitions.disarmed;
        _picoscope->setPaused(_rapidBlock.fetchPending || !_rapidBlock.armed); // re-armed only once the disarmed acquisition was ended and fetched
        if (!_rapidBlock.armed && !_rapidBlock.fetchPending && _rapidBlock.heldFetches.empty()) {
            return gr::work::Status::INSUFFICIENT_INPUT_ITEMS; // disarmed: idle until an arm tag
        }
        std::size_t nPublished  = 0UZ;
        const auto  publishHeld = [&](bool waitForHoldBack) { // the held acquisitions whose hold-back passed (or all), as far as the outputs take them
            while (!_rapidBlock.heldFetches.empty()) {
                HeldFetch& fetch = _rapidBlock.heldFetches.front();
                const bool due   = !waitForHoldBack || detail::nowNs() >= fetch.fetchedNs + static_cast<std::int64_t>(matcher_hold_back.value);
                if (!due || written.space - nPublished < fetch.edges.size()) {
                    break;
                }
                const bool sameOutputs = std::ranges::all_of(std::views::iota(0UZ, outputs.size()), [&](std::size_t k) { return written(k) == !fetch.dataSets[k].empty(); }); // an output connected since holds no captures
                if (fetch.channelIds != channel_ids.value || fetch.digital.empty() == written.digital || !sameOutputs) {                                                      // fetched for other outputs
                    gr::log::warning("{}: the channels or their connections changed: {} held captures of the previous acquisition are discarded", this->name.value, fetch.edges.size());
                } else {
                    placeTimingEvents(fetch, written);
                    for (std::size_t capture = 0UZ; capture < fetch.edges.size(); ++capture, ++nPublished) {
                        for (std::size_t k = 0UZ; k < outputs.size(); ++k) {
                            if (written(k)) {
                                outputs[k][nPublished] = std::move(fetch.dataSets[k][capture]);
                            }
                        }
                        if (written.digital) {
                            digitalOutSpan[nPublished] = std::move(fetch.digital[capture]);
                        }
                    }
                }
                _rapidBlock.heldFetches.pop_front();
            }
        };
        publishHeld(true);

        constexpr std::size_t kMaxHeldFetches = 2UZ; // beyond, the outputs are full: the device waits with its next acquisition
        HeldFetch             fetch{.dataSets = std::vector<std::vector<T>>(outputs.size())};
        const auto            collectCapture = [&](const std::span<std::span<const std::int16_t>> data, const std::int16_t overflow) { // one capture per call
            const float sampleRate = applyActualSampleRate();                                                               // the acquisition may have started within this poll
            fetch.sampleRate       = sampleRate;
            if (fetch.edges.empty()) { // when the driver reported these captures complete; else now, before the wrapper arms the device again
                fetch.fetchedNs   = _picoscope->captureReadyNs().value_or(detail::nowNs());
                fetch.preSamples  = pre_samples;
                fetch.captureSize = pre_samples + post_samples;
            }
            for (std::size_t channelIdx = 0; channelIdx < channel_ids.value.size(); channelIdx++) {
                if (!written(channelIdx)) {
                    continue;
                }
                const auto [hardwareIdx, dataIdx]  = _channelIndices[channelIdx];
                const ChannelConversion conversion = channelConversion(channelIdx);
                const auto              driverData = data[dataIdx];
                T&                      dataSet    = fetch.dataSets[channelIdx].emplace_back(createDataset(channelIdx, driverData.size(), sampleRate));
                std::ranges::transform(driverData, dataSet.signal_values.begin(), [&conversion](std::int16_t count) { return conversion.template to<TSample>(count); });
                if (overflow & (1 << hardwareIdx)) {
                    detail::setAcquisitionFlag(dataSet.metaInformation(0UZ), kOverRangeFlag);
                }
                if constexpr (std::is_same_v<TSample, float> || std::is_same_v<TSample, std::int16_t>) {
                    gr::dataset::updateMinMax(dataSet);
                } else {
                    // TODO: fix UncertainValue, it requires changes in GR4
                }
            }
            if constexpr (TPSImpl::kNDigitalChannels > 0) {
                if (written.digital) { // `data.back()` is the digital word only when it was acquired
                    TDigitalOutput& dataSet = fetch.digital.emplace_back(createDatasetDigital(data.back().size()));
                    std::ranges::transform(data.back(), dataSet.signal_values.begin(), [invert = digital_port_invert_output.value](std::int16_t raw) { return detail::digitalWord(raw, invert); });
                }
            }
            std::vector<std::size_t> edges = {pre_samples}; // the edge that triggered the capture, and others of the trigger channel if it is digitised
            std::optional<bool>      level;                 // each capture starts from its first sample
            if (_triggerChannelIdx && written(*_triggerChannelIdx)) {
                edges = findAnalogTriggers(*_triggerChannelIdx, fetch.dataSets[*_triggerChannelIdx].back().signalValues(0UZ), level);
            }
            if constexpr (TPSImpl::kNDigitalChannels > 0) {
                if (_triggerPin && written.digital) {
                    edges = findDigitalTriggers(*_triggerPin, fetch.digital.back().signalValues(0UZ), level);
                }
            }
            fetch.edges.push_back(std::move(edges));
        };
        const bool polls      = _rapidBlock.heldFetches.size() < kMaxHeldFetches;
        const auto pollResult = polls ? _picoscope->poll(collectCapture) : std::expected<void, Error>{};
        if (!fetch.edges.empty()) {
            fetch.timestamps = _picoscope->captureTimestamps() | std::ranges::to<std::vector>();
            fetch.channelIds = channel_ids.value;
            _rapidBlock.heldFetches.push_back(std::move(fetch));
            if (trigger_once) {
                _picoscope->stopAcquisition();
                _rapidBlock.stopWhenPublished = true;
            }
        }
        if (!pollResult && reportDriverError(pollResult.error())) {
            publishHeld(false); // the acquisition ends with the driver: what it fetched goes out at once, without waiting for late tags
            publishWritten(outputs, digitalOutSpan, written, nPublished);
            return gr::work::Status::DONE;
        }
        if (polls && pollResult && _rapidBlock.fetchPending) { // a poll while paused ends the running acquisition and fetches its captures
            _rapidBlock.fetchPending = false;
            _picoscope->setPaused(!_rapidBlock.armed);
        }
        publishWritten(outputs, digitalOutSpan, written, nPublished); // a fetch is published by a later call, after it read the timing tags that came in meanwhile
        if (_rapidBlock.stopWhenPublished && _rapidBlock.heldFetches.empty()) {
            return gr::work::Status::DONE;
        }
        return nPublished > 0UZ || !fetch.edges.empty() ? gr::work::Status::OK : gr::work::Status::INSUFFICIENT_INPUT_ITEMS;
    }

    /// applies the arm and disarm tags of one batch in stream order; every tag waits in `_rapidBlock.captureTags` to be paired with a capture by time
    ArmTransitions applyArmTags(gr::InputSpanLike auto& timingInSpan) {
        ArmTransitions result{.armed = _rapidBlock.armed};
        const bool     usesArmTags = !trigger_arm.value.empty() || !trigger_disarm.value.empty();
        bool           openedHere  = false; // the armed window opened within this batch
        const auto     matches     = [](gr::trigger::BasicTriggerNameCtxMatcher::MatchState& filter, const auto& tag) { return gr::trigger::BasicTriggerNameCtxMatcher::match(filter, tag) == gr::trigger::MatchResult::Matching; };
        for (const auto& [i, tagMap] : timingInSpan.tags()) {
            if (usesArmTags) {
                if (!result.armed && matches(_armFilter, tagMap.get())) {
                    result.armed = true;
                    openedHere   = true;
                } else if (result.armed && matches(_disarmFilter, tagMap.get())) {
                    result.armed = false;
                    result.disarmed |= !openedHere;
                    result.missedWindows += openedHere ? 1UZ : 0UZ;
                    openedHere = false;
                }
            }
            if (result.armed || _rapidBlock.fetchPending || !_rapidBlock.heldFetches.empty()) { // else no capture can take it
                _rapidBlock.captureTags.push_back(tagMap.get().owned());
            }
        }
        if (_rapidBlock.captureTags.size() > kMaxHeldTimingTags) { // armed without a trigger: tags pile up, the oldest cannot belong to a later capture
            _rapidBlock.captureTags.erase(_rapidBlock.captureTags.begin(), _rapidBlock.captureTags.end() - static_cast<std::ptrdiff_t>(kMaxHeldTimingTags));
        }
        std::ignore = timingInSpan.consume(timingInSpan.size());
        timingInSpan.consumeRawTags(timingInSpan.rawTags().size());
        return result;
    }

    /// consumes `timingInSpan` (`ProcessNone`) whole, so the timing source never stalls, handing each tag to `take`; `true` if it held anything
    static bool consumeTiming(gr::InputSpanLike auto& timingInSpan, auto&& take) {
        const std::size_t nSamples = timingInSpan.size();
        std::size_t       nTags    = 0UZ;
        for (const auto& tag : timingInSpan.rawTags()) {
            take(gr::property_map(tag.map));
            ++nTags;
        }
        timingInSpan.consumeRawTags(nTags);
        std::ignore = timingInSpan.consume(nSamples);
        return nSamples + nTags > 0UZ;
    }

    /// pairs the timing tags with one acquisition's captures by time and adds them as timing events: the captures on one sample axis,
    /// from the device's trigger timestamps (3000A, 5000A, 6000); else one capture after the host time it was fetched at; else (4000A,
    /// several captures) capture k on the k-th last event announcing an edge, when there are as many; tags in no capture are dropped
    void placeTimingEvents(HeldFetch& fetch, const WrittenOutputs& written) {
        const std::size_t             nCaptures   = fetch.edges.size();
        const std::size_t             captureSize = fetch.captureSize;
        const double                  fs          = static_cast<double>(fetch.sampleRate);
        const auto                    wrTimeOf    = [](const gr::property_map& tag) { return tag.value_or<std::uint64_t>(gr::tag::kTriggerTime, 0U); };
        auto                          candidates  = std::ranges::partition(_rapidBlock.captureTags, [&](const gr::property_map& tag) { return static_cast<std::int64_t>(wrTimeOf(tag)) <= fetch.fetchedNs; }); // later ones wait for the next acquisition
        std::vector<gr::property_map> tags(std::make_move_iterator(_rapidBlock.captureTags.begin()), std::make_move_iterator(candidates.begin()));
        _rapidBlock.captureTags.erase(_rapidBlock.captureTags.begin(), candidates.begin());

        std::vector<std::size_t>    captureStarts(nCaptures);
        timingmatcher::HostTimeBase host{.startNs = 0, .sampleRate = fs};
        if (!fetch.timestamps.empty()) {
            std::ranges::copy(fetch.timestamps, captureStarts.begin());
            host = timingmatcher::HostTimeBase::withSampleAt(fetch.fetchedNs, static_cast<double>(captureStarts.back() + captureSize), fs);
        } else if (nCaptures == 1UZ) {
            host = timingmatcher::HostTimeBase::withSampleAt(fetch.fetchedNs, static_cast<double>(captureSize), fs);
        } else {
            std::vector<std::uint64_t> announced = tags | std::views::filter([](const gr::property_map& tag) { return tag.value_or<gr::property_map>(gr::tag::kTriggerMetaInfo, gr::property_map{}).value_or<bool>(std::string{kHwTriggerKey}, false); }) | std::views::transform(wrTimeOf) | std::ranges::to<std::vector>();
            std::ranges::sort(announced);
            if (announced.size() < nCaptures) {
                gr::log::warning("{}: {} captures without trigger timestamps, {} timing events announcing an edge: they cannot be paired, no timing events", this->name.value, nCaptures, announced.size());
                return;
            }
            const std::span<const std::uint64_t> triggers = std::span(announced).last(nCaptures); // the device was armed for the last ones
            for (std::size_t capture = 0UZ; capture < nCaptures; ++capture) {
                captureStarts[capture] = static_cast<std::size_t>(std::llround(timingmatcher::HostTimeBase{.startNs = static_cast<std::int64_t>(triggers.front()), .sampleRate = fs}.indexOf(static_cast<std::int64_t>(triggers[capture]))));
            }
            host = timingmatcher::HostTimeBase::withSampleAt(static_cast<std::int64_t>(triggers.front()), static_cast<double>(fetch.preSamples), fs);
        }
        const std::int64_t earliestNs = host.timeOf(static_cast<double>(captureStarts.front())) - _tagMatcher.timeout.count(); // older tags precede every capture
        std::erase_if(tags, [&](const gr::property_map& tag) { return static_cast<std::int64_t>(wrTimeOf(tag)) < earliestNs; });
        std::vector<std::size_t> edges;
        for (std::size_t capture = 0UZ; capture < nCaptures; ++capture) {
            std::ranges::transform(fetch.edges[capture], std::back_inserter(edges), [base = captureStarts[capture]](std::size_t offset) { return base + offset; });
        }
        _tagMatcher.reset();
        const auto placed = _tagMatcher.match(tags, edges, {.publishEnd = captureStarts.back() + captureSize}, host);
        for (const auto& msg : placed.messages) { // dropped or doubtful timing events: for the operator, without stopping the acquisition
            gr::log::warning("{}: timing matcher: {}", this->name.value, msg);
        }
        for (const auto& [index, map] : placed.tags) {
            const auto capture = std::ranges::find_if(std::views::iota(0UZ, nCaptures), [&](std::size_t c) { return index >= captureStarts[c] && index < captureStarts[c] + captureSize; });
            if (capture == std::ranges::end(std::views::iota(0UZ, nCaptures))) {
                continue; // between captures: not acquired
            }
            const auto offset = static_cast<std::ptrdiff_t>(index - captureStarts[*capture]);
            for (std::size_t k = 0UZ; k < fetch.dataSets.size(); ++k) {
                if (written(k)) {
                    fetch.dataSets[k][*capture].timing_events[0].push_back({offset, map});
                }
            }
            if (written.digital) {
                fetch.digital[*capture].timing_events[0].push_back({offset, map});
            }
        }
    }

    void startAcquisition() {
        if (!_picoscope) {
            _picoscope.emplace(serial_number, verbose_console);
            configureDevice();
        }
        _acquisitionRestartPending = false;
        if constexpr (acquisitionMode == AcquisitionMode::RapidBlock) {
            _rapidBlock.fetchPending = false; // a restart ends the running acquisition
        }
        if (_configurationError) {
            _picoscope->stopAcquisition(); // what runs was configured otherwise; it resumes once the settings are valid again
            return;
        }
        if constexpr (acquisitionMode == AcquisitionMode::Streaming) {
            _streaming.held.channelIds      = channel_ids.value;
            _streaming.held.digitalAcquired = _digitalAcquired;
            _streaming.clock                = {};
            _streaming.restartGapFromNs.reset();
        }
        _reportedSampleRate = 0.f;
        _signalInfoTagPublished.fill(false);
        _tagMatcher.reset();
        if constexpr (acquisitionMode == AcquisitionMode::Streaming) {
            _picoscope->startStreamingAcquisition(sample_rate, _digitalAcquired);
        } else {
            _picoscope->startTriggeredAcquisition(
                sample_rate, pre_samples, post_samples, n_captures, [this] { this->notifyProgress(); }, // the driver calls this from its own thread when the captures ended: wake a parked scheduler
                _digitalAcquired);
        }
        if (auto_arm) {
            _picoscope->setPaused(false);
            if constexpr (acquisitionMode == AcquisitionMode::RapidBlock) {
                _rapidBlock.armed = true;
            }
        }
    }

    /// channel and trigger configuration from the current settings; the wrapper applies what changed on its next poll
    void configureDevice() {
        _configurationError = true; // until the channels passed their checks (a rejected trigger leaves the acquisition running, untriggered)
        _digitalAcquired    = TPSImpl::kNDigitalChannels > 0 && (digital_port_enable || detail::isDigitalTrigger(trigger_source));
        _triggerChannelIdx.reset();
        _triggerPin.reset();
        std::set<std::size_t> configuredSuccessfully{};
        for (const auto& [i, channelName] : std::views::zip(std::views::iota(0UZ), _picoscope->getChannelIds())) {
            ChannelConfig channelConfig = _picoscope->getChannelConfig(i);
            if (auto channelIdx = findChannelIdx(channelName)) {
                configuredSuccessfully.insert(*channelIdx);
                channelConfig.enable                       = true;
                channelConfig.range                        = toAnalogChannelRange(getChannelSetting(channel_ranges.value, *channelIdx, kDefaultRangeVolts)).value_or(AnalogChannelRange::ps5V);
                channelConfig.offset                       = getChannelSetting(channel_analog_offsets.value, *channelIdx, 0.0f);
                const std::string             couplingName = getChannelSetting(channel_couplings.value, *channelIdx, std::string{"DC"});
                const std::optional<Coupling> coupling     = magic_enum::enum_cast<Coupling>(couplingName, magic_enum::case_insensitive);
                if (!coupling) {
                    this->emitErrorMessage("configureDevice()", gr::Error(std::format("invalid channel_couplings entry: {}", couplingName)));
                    return;
                }
                channelConfig.coupling = *coupling;
            } else {
                channelConfig.enable = false;
            }
            _picoscope->configureChannel(i, channelConfig);
        }
        for (std::size_t i = 0; i < channel_ids.value.size(); i++) {
            if (!configuredSuccessfully.contains(i)) {
                this->emitErrorMessage("configureDevice()", gr::Error(std::format("Invalid channel name: {}", channel_ids.value[i])));
                return;
            }
        }

        _channelIndices     = computeChannelIndices(); // every id names a channel of the model here
        _configurationError = false;
        if (_nTimingTagsDiscarded > 0UZ) {
            gr::log::warning("{}: {} timing tags were discarded while the configuration was invalid", this->name.value, std::exchange(_nTimingTagsDiscarded, 0UZ));
        }

        TriggerConfig trigger{.direction = trigger_direction, .threshold = trigger_threshold, .delay = 0U, .auto_trigger_ms = 0U};
        if (detail::isDigitalTrigger(trigger_source)) {
            const auto pin = detail::parseDigitalTriggerSource(trigger_source);
            if (!pin) {
                this->emitErrorMessage("configureDevice()", pin.error());
                return;
            }
            if (*pin >= TPSImpl::kNDigitalChannels) {
                this->emitErrorMessage("configureDevice()", gr::Error(std::format("trigger_source {}: this model has {} digital inputs", trigger_source.value, TPSImpl::kNDigitalChannels)));
                return;
            }
            if (std::abs(trigger_threshold) > detail::kLogicLevelRangeVolts) {
                this->emitErrorMessage("configureDevice()", gr::Error(std::format("digital trigger_threshold {} V is outside the ±{} V logic-level range", trigger_threshold.value, detail::kLogicLevelRangeVolts)));
                return;
            }
            trigger.source = pin.value();
            _triggerPin    = *pin;
        } else if (!trigger_source.value.empty()) { // an analog channel
            const auto channel = magic_enum::enum_cast<ChannelName>(trigger_source.value);
            if (!channel) {
                this->emitErrorMessage("configureDevice()", gr::Error(std::format("Invalid trigger source: {}", trigger_source.value)));
                return;
            }
            // trigger_threshold is in the trigger channel's output units: volts at the ADC = (thr − o) / s + a
            const std::optional<std::size_t> channelIdx   = findChannelIdx(*channel);
            const float                      scale        = channelIdx ? getChannelSetting(signal_scales.value, *channelIdx, 1.0f) : 1.0f;
            const float                      offset       = channelIdx ? getChannelSetting(signal_offsets.value, *channelIdx, 0.0f) : 0.0f;
            const float                      analogOffset = channelIdx ? getChannelSetting(channel_analog_offsets.value, *channelIdx, 0.0f) : 0.0f;
            const auto                       hardwareIdx  = static_cast<std::size_t>(*channel);
            const float                      range        = hardwareIdx < TPSImpl::kNAnalogChannels ? toAnalogChannelRangeValue(_picoscope->getChannelConfig(hardwareIdx).range) : kDefaultRangeVolts;
            trigger.threshold                             = (trigger_threshold - offset) / scale + analogOffset;
            if (std::abs(trigger.threshold) > range) {
                this->emitErrorMessage("configureDevice()", gr::Error(std::format("trigger_threshold {} is {} V at the ADC, outside the ±{} V range of channel {}", trigger_threshold.value, trigger.threshold, range, trigger_source.value)));
                return;
            }
            if (scale < 0.f) { // the output falls where the ADC value rises
                switch (trigger_direction.value) {
                case TriggerDirection::Rising: trigger.direction = TriggerDirection::Falling; break;
                case TriggerDirection::Falling: trigger.direction = TriggerDirection::Rising; break;
                case TriggerDirection::High: trigger.direction = TriggerDirection::Low; break;
                case TriggerDirection::Low: trigger.direction = TriggerDirection::High; break;
                }
            }
            trigger.source     = channel.value();
            _triggerChannelIdx = channelIdx;
        }
        if (verbose_console) {
            gr::log::info("{}: trigger source '{}', threshold {} V at the ADC ({} set)", this->name.value, trigger_source.value, trigger.threshold, trigger_threshold.value);
        }
        _picoscope->configureTrigger(trigger);
    }

    /// the driver's actual sampling rate once acquiring, else the requested `sample_rate`; hands it to the matcher and, when it differs,
    /// puts it back into `sample_rate` (as `settingsChanged` does for `channel_ranges`), applied at the next settings check without a restart
    float applyActualSampleRate() {
        const float actual = _picoscope->actualSampleRate();
        if (actual <= 0.f) {
            return sample_rate;
        }
        if (actual != _reportedSampleRate) {
            _reportedSampleRate = actual;
            if (actual != sample_rate) {
                gr::log::warning("{}: sample_rate {} Hz is not a rate of this device: {} Hz is used", this->name.value, sample_rate.value, actual);
                std::ignore = this->settings().set({{"sample_rate", actual}});       // stored, and staged for the loop's next settings check:
                std::ignore = this->settings().setStaged({{"sample_rate", actual}}); // both lock the settings, which the scheduler thread changes too (`activateContext()` does not)
            }
        }
        return actual;
    }

    /// one failure channel for driver errors: each is logged; once the wrapper's retries are exhausted, it goes to the flow graph and the result is `true`
    [[nodiscard]] bool reportDriverError(const Error& error) {
        if (!_picoscope->retriesExhausted()) {
            gr::log::warning("{}: driver error, retrying: {} ({})", this->name.value, error.getDescription(), error.getError());
            return false;
        }
        this->emitErrorMessage("acquisitionLoop()", gr::Error(std::format("driver error, retries exhausted: {} ({})", error.getDescription(), error.getError())));
        return true;
    }

    [[nodiscard]] std::optional<std::size_t> findChannelIdx(const ChannelName channelName) const {
        if (const auto it = std::ranges::find(channel_ids.value, magic_enum::enum_name(channelName)); it != channel_ids.value.end()) {
            return static_cast<std::size_t>(std::ranges::distance(channel_ids.value.begin(), it));
        }
        return std::nullopt;
    }

    [[nodiscard]] std::vector<ChannelIndices> computeChannelIndices() const {
        const auto hardwareIndex = [](std::string_view id) {
            const std::optional<ChannelName> channel = toChannel(id);
            return static_cast<std::size_t>(std::ranges::distance(TPSImpl::kOutputs.begin(), std::ranges::find_if(TPSImpl::kOutputs, [&channel](const auto& output) { return channel == output.first; })));
        };
        const std::vector<std::size_t> hardware = channel_ids.value | std::views::transform(hardwareIndex) | std::ranges::to<std::vector>();
        return hardware | std::views::transform([&hardware](std::size_t index) { return ChannelIndices{.hardware = index, .data = static_cast<std::size_t>(std::ranges::count_if(hardware, [index](std::size_t other) { return other < index; }))}; }) | std::ranges::to<std::vector>();
    }

    /// counts → input-referred physical value `y = s · (c · R / M − a) + o`: R the range the device uses, M its maximum count,
    /// a the analog offset it adds before the ADC, s and o `signal_scales` and `signal_offsets`
    [[nodiscard]] ChannelConversion channelConversion(std::size_t channelIdx) const {
        const float range        = toAnalogChannelRangeValue(_picoscope->getChannelConfig(_channelIndices[channelIdx].hardware).range);
        const float maxCount     = static_cast<float>(_picoscope->maxValue());
        const float analogOffset = getChannelSetting(channel_analog_offsets.value, channelIdx, 0.0f);
        const float scale        = getChannelSetting(signal_scales.value, channelIdx, 1.0f);
        const float offset       = getChannelSetting(signal_offsets.value, channelIdx, 0.0f);
        const float quantisation = range / (maxCount * std::sqrt(3.f));
        return {.gain = scale * range / maxCount, .offset = offset - scale * analogOffset, .uncertainty = std::abs(scale) * std::hypot(TPSImpl::uncertainty(), quantisation)};
    }

    /// `values[i]`; the one value of a single-entry setting for every channel; else `defaultValue`
    template<typename P>
    [[nodiscard]] static P getChannelSetting(const std::vector<P>& values, std::size_t i, const std::type_identity_t<P>& defaultValue) {
        if (i < values.size()) {
            return values[i];
        }
        return values.size() == 1UZ ? values.front() : defaultValue;
    }

    [[nodiscard]] gr::property_map channelToTagMap(std::size_t channelIdx, float sampleRate) {
        gr::property_map info{
            {gr::tag::kSignalName, getChannelSetting(signal_names.value, channelIdx, {})},
            {gr::tag::kSampleRate, sampleRate},
            {gr::tag::kSignalQuantity, getChannelSetting(signal_quantities.value, channelIdx, {})},
        };
        const ChannelConversion conversion = channelConversion(channelIdx);
        const float             maxCount   = static_cast<float>(_picoscope->maxValue());
        if constexpr (rawCounts) { // the limits of the counts, and what converts them: y = gain · c + offset
            info.insert_or_assign(gr::tag::kSignalUnit, std::string{"counts"});
            info.insert_or_assign(gr::tag::kSignalMin, -maxCount);
            info.insert_or_assign(gr::tag::kSignalMax, maxCount);
            info.insert_or_assign(gr::tag::kUserData, gr::property_map{{"conversion_gain", conversion.gain}, {"conversion_offset", conversion.offset}, {"physical_unit", getChannelSetting(signal_units.value, channelIdx, {})}});
        } else { // the input range, converted
            const float lower = conversion.offset - conversion.gain * maxCount;
            const float upper = conversion.offset + conversion.gain * maxCount;
            info.insert_or_assign(gr::tag::kSignalUnit, getChannelSetting(signal_units.value, channelIdx, {}));
            info.insert_or_assign(gr::tag::kSignalMin, std::min(lower, upper));
            info.insert_or_assign(gr::tag::kSignalMax, std::max(lower, upper));
        }
        return info;
    }

    constexpr T createDataset(const std::size_t channelIdx, std::size_t nSamples, float sampleRate)
    requires(acquisitionMode == AcquisitionMode::RapidBlock)
    {
        T ds{};
        ds.timestamp = 0;

        ds.axis_names.emplace_back(getChannelSetting(signal_names.value, channelIdx, {}));
        ds.axis_units.emplace_back(getChannelSetting(signal_units.value, channelIdx, {}));

        ds.extents = {static_cast<int32_t>(nSamples)};
        ds.layout  = gr::LayoutRight{};
        ds.signal_names.emplace_back(getChannelSetting(signal_names.value, channelIdx, {}));
        ds.signal_units.emplace_back(getChannelSetting(signal_units.value, channelIdx, {}));
        ds.signal_quantities.emplace_back(getChannelSetting(signal_quantities.value, channelIdx, {}));

        ds.signal_values.resize(nSamples);
        ds.signal_ranges.resize(1);
        ds.timing_events.resize(1);
        ds.axis_values.resize(1);
        ds.axis_values[0].resize(nSamples);

        detail::fillCaptureAxis(std::span(ds.axis_values[0]), pre_samples, sampleRate);

        ds.meta_information.resize(1);
        ds.meta_information[0] = channelToTagMap(channelIdx, sampleRate);
        return ds;
    }

    constexpr TDigitalOutput createDatasetDigital(std::size_t nSamples)
    requires(TPSImpl::kNDigitalChannels > 0 && acquisitionMode == AcquisitionMode::RapidBlock)
    {
        TDigitalOutput ds{};
        ds.extents      = {static_cast<int32_t>(nSamples)};
        ds.signal_names = {"DigitalOut"};
        ds.layout       = gr::LayoutRight{};
        ds.signal_values.resize(nSamples);
        ds.signal_ranges.resize(1);
        ds.timing_events.resize(1);
        ds.axis_values.resize(1);
        ds.axis_values[0].resize(nSamples);
        detail::fillCaptureAxis(std::span(ds.axis_values[0]), pre_samples, 1.f); // unsigned: from the capture's start
        return ds;
    }

    /// edges of output `channelIdx`, the trigger channel, in `samples`: compared in their unit (counts for raw output), see `detail::findEdges`
    template<typename TSample>
    std::vector<std::size_t> findAnalogTriggers(std::size_t channelIdx, std::span<TSample> samples, std::optional<bool>& level) {
        constexpr float         kHysteresis = 0.01f; // of full scale
        const ChannelConversion conversion  = channelConversion(channelIdx);
        const float             maxCount    = static_cast<float>(_picoscope->maxValue());
        const float             threshold   = rawCounts ? (trigger_threshold - conversion.offset) / conversion.gain : trigger_threshold.value;
        const float             band        = (rawCounts ? 1.f : std::abs(conversion.gain)) * maxCount * kHysteresis;
        const bool              rising      = (trigger_direction == TriggerDirection::Rising || trigger_direction == TriggerDirection::High) != (rawCounts && conversion.gain < 0.f); // counts fall where the output rises
        return detail::findEdges(samples | std::views::transform([](const TSample& sample) { return static_cast<float>(gr::value(sample)); }), threshold, band, rising, level);
    }

    /// edges of digital input `pin` in `samples`, see `detail::findEdges`
    std::vector<std::size_t> findDigitalTriggers(uint pin, std::span<std::uint16_t> samples, std::optional<bool>& level)
    requires(TPSImpl::kNDigitalChannels > 0)
    {
        const bool rising = trigger_direction == TriggerDirection::Rising || trigger_direction == TriggerDirection::High;
        return detail::findEdges(samples | std::views::transform([mask = 1U << pin](std::uint16_t word) { return (word & mask) != 0U ? 1.f : 0.f; }), 0.5f, 0.5f, rising, level);
    }
};

} // namespace fair::picoscope

#endif
