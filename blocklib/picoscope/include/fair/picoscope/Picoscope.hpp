#ifndef FAIR_PICOSCOPE_PICOSCOPE_HPP
#define FAIR_PICOSCOPE_PICOSCOPE_HPP

#include <fair/picoscope/PicoscopeAPI.hpp>

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/Logger.hpp>
#include <gnuradio-4.0/TriggerMatcher.hpp>
#include <gnuradio-4.0/algorithm/dataset/DataSetUtils.hpp>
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

[[nodiscard]] static bool isAnalogTrigger(const std::string_view source) { return !source.empty() && !source.starts_with("DI"); }

[[nodiscard]] static std::expected<uint, gr::Error> parseDigitalTriggerSource(std::string_view triggerSrc) {
    if (!triggerSrc.starts_with("DI")) {
        return std::unexpected(gr::Error(std::format("Cannot parse digital trigger source (`{}`): it must start with `DI`.", triggerSrc)));
    }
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

struct TriggerNameAndCtx {
    std::string                triggerName{};
    std::optional<std::string> ctx{};
};

[[nodiscard]] static TriggerNameAndCtx createTriggerNameAndCtx(const std::string& triggerNameAndCtx) {
    if (triggerNameAndCtx.empty()) {
        return {};
    }
    if (const std::size_t pos = triggerNameAndCtx.find('/'); pos != std::string::npos) { // trigger_name and ctx
        return {triggerNameAndCtx.substr(0, pos), (pos < triggerNameAndCtx.size() - 1) ? triggerNameAndCtx.substr(pos + 1) : ""};
    }
    return {triggerNameAndCtx, std::nullopt}; // only trigger_name
}

[[nodiscard, maybe_unused]] static bool tagContainsTrigger(const gr::property_map& map, const TriggerNameAndCtx& triggerNameAndCtx) { // unused if only streaming acq is used
    if (triggerNameAndCtx.ctx) {                                                                                                      // trigger_name and ctx
        if (map.contains(gr::tag::kTriggerName) && map.contains(gr::tag::kContext)) {
            auto triggerNameValue = map.find_value(gr::tag::kTriggerName);
            auto contextValue     = map.find_value(gr::tag::kContext);
            if (triggerNameValue && contextValue && triggerNameValue->is_string() && contextValue->is_string()) {
                std::string_view tagTriggerName = triggerNameValue->value_or(std::string_view{});
                return !tagTriggerName.empty() && tagTriggerName == triggerNameAndCtx.triggerName && contextValue.value_or(std::string_view{}) == *triggerNameAndCtx.ctx;
            } else {
                return false; // an upstream tag with other types matches nothing
            }
        }
    } else { // only trigger_name
        if (map.contains(gr::tag::kTriggerName)) {
            auto triggerNameValue = map.find_value(gr::tag::kTriggerName);
            if (triggerNameValue && triggerNameValue->is_string()) {
                std::string_view tagTriggerName = triggerNameValue->value_or(std::string_view{});
                return !tagTriggerName.empty() && tagTriggerName == triggerNameAndCtx.triggerName;
            }
        }
    }
    return false;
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
template<typename T>
concept PicoscopeOutput = std::disjunction_v<std::is_same<T, std::int16_t>, std::is_same<T, float>, std::is_same<T, gr::UncertainValue<float>>, //
    std::is_same<T, gr::DataSet<std::int16_t>>, std::is_same<T, gr::DataSet<float>>, std::is_same<T, gr::DataSet<gr::UncertainValue<float>>>>;

/// Streaming falls behind the device when the read-out is starved; the device's FIFO then fills and overruns silently. Past half
/// of it the block drops whole chunks, until it is under a quarter; when that does not happen within one FIFO duration, or the
/// FIFO is three quarters full, it restarts the stream. Each gap is tagged `n_dropped_samples`.
/// GR4 sizes its default CPU pool by the machine's CPUs, ignoring the process's affinity mask: in a process limited to fewer CPUs
/// (taskset, cgroups), set `gr::thread_pool::Manager::defaultCpuPool()->setThreadBounds(n, n)` to fit them (a 4824A at 20 MS/s on
/// 8 channels, limited to 6 CPUs, multi-threaded blocking: 90 % of real time with 16 workers, 99.97 % with 4).
template<PicoscopeOutput T, PicoscopeImplementationLike TPSImpl, typename TTagMatcher = timingmatcher::TimingMatcher>
struct Picoscope : gr::Block<Picoscope<T, TPSImpl, TTagMatcher>, gr::SupportedTypes<int16_t, float, gr::UncertainValue<float>, gr::DataSet<int16_t>, gr::DataSet<float>, gr::DataSet<gr::UncertainValue<float>>>> {
    using SuperT                                     = gr::Block<Picoscope, gr::SupportedTypes<int16_t, float, gr::UncertainValue<float>, gr::DataSet<int16_t>, gr::DataSet<float>, gr::DataSet<gr::UncertainValue<float>>>>;
    static constexpr AcquisitionMode acquisitionMode = gr::DataSetLike<T> ? AcquisitionMode::RapidBlock : AcquisitionMode::Streaming;
    static constexpr bool            kRawCounts      = [] {
        if constexpr (gr::DataSetLike<T>) {
            return std::is_same_v<typename T::value_type, std::int16_t>;
        } else {
            return std::is_same_v<T, std::int16_t>;
        }
    }();
    using TDigitalOutput = std::conditional_t<gr::DataSetLike<T>, gr::DataSet<uint16_t>, uint16_t>;
    gr::PortOut<TDigitalOutput> digitalOut;

    float       _actualSampleRate  = 0; // todo: find a way to properly update this property and make it reflectable
    std::size_t _nSamplesPublished = 0; // for debugging purposes

    detail::TriggerNameAndCtx _armTriggerNameAndCtx; // store parsed information to optimise performance
    detail::TriggerNameAndCtx _disarmTriggerNameAndCtx;

    GR_MAKE_REFLECTABLE(Picoscope, timingIn, out, digitalOut, serial_number, sample_rate, pre_samples, post_samples, n_captures, auto_arm, trigger_once, channel_ids, signal_names, signal_units, signal_quantities, //
        channel_ranges, channel_analog_offsets, signal_scales, signal_offsets, channel_couplings, trigger_source, trigger_threshold, trigger_direction, digital_port_enable, digital_port_invert_output, trigger_arm, trigger_disarm, matcher_timeout, matcher_hold_back, verbose_console);

private:
    std::optional<PicoscopeWrapper<TPSImpl>> _picoscope;

    std::array<bool, TPSImpl::kNAnalogChannels> _signalInfoTagPublished{false};
    bool                                        _isArmed      = false; // for RapidBlock mode only
    bool                                        _fetchPending = false; // RapidBlock: a disarmed acquisition the next poll (paused) ends and fetches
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

    struct HeldFetch {                                      // one acquisition's captures, held back until their timing tags can have arrived
        std::vector<std::vector<T>>           dataSets{};   // [output][capture], empty for an output not written
        std::vector<TDigitalOutput>           digital{};    // [capture], if written
        std::vector<std::vector<std::size_t>> edges{};      // [capture]: trigger edges, samples into the capture
        std::vector<std::uint64_t>            timestamps{}; // [capture]: device samples from the first capture's trigger; empty without
        std::vector<std::string>              channelIds{}; // `channel_ids` when fetched
        std::chrono::system_clock::time_point fetched{};
        float                                 sampleRate{};
    };
    std::deque<HeldFetch>         _heldFetches{};
    std::vector<gr::property_map> _captureTags{};               // rapid block: timing tags not yet paired with a capture
    bool                          _stopWhenPublished = false;   // rapid block, `trigger_once`: the stream ends once its capture is out
    std::atomic<std::int64_t>     _captureReadyNs{0};           // rapid block: host time [ns] the driver reported the captures complete (its thread)
    std::vector<ChannelIndices>   _channelIndices{};            // of `channel_ids`, see `channelIndices`
    bool                          _configurationError = false;  // reported by `configureDevice`: no acquisition until the settings are valid
    std::vector<std::string>      _heldChannelIds{};            // the `channel_ids` the held samples or captures were acquired with
    bool                          _heldDigitalAcquired = false; // and whether the digital word was

    std::size_t                                          _unpublishedSamples        = 0;     // The number of unpublished samples already written to the output buffer but not published. Since streaming ports are single producer, we can publish these on the next iteration.
    bool                                                 _acquisitionRestartPending = false; // an acquisition setting changed while active: restart before the next poll
    float                                                _reportedSampleRate        = 0.f;   // the driver's actual rate last handed to the matcher and the log
    std::size_t                                          _droppedSamples            = 0UZ;   // dropped since the last sample written (outputs full): tagged on the next one
    std::uint64_t                                        _samplesSinceStart         = 0U;    // streaming: the device's samples since the acquisition started (delivered, also those dropped, and estimated pause losses)
    std::optional<std::chrono::system_clock::time_point> _startHostTime;                     // streaming: host time of the acquisition's first sample, see `updateStartHostTime`
    std::chrono::system_clock::time_point                _startHostTimeUpdated{};
    bool                                                 _drainingBacklog = false; // streaming: the device's FIFO is past half full: chunks are dropped unconverted
    std::chrono::system_clock::time_point                _drainStart{};            // streaming: since when
    std::optional<std::chrono::system_clock::time_point> _restartGapFrom;          // streaming: host time of the first sample a FIFO overrun lost, until the restarted stream delivers

    using THeldSample = std::conditional_t<acquisitionMode == AcquisitionMode::Streaming, T, std::int16_t>; // streaming holds samples back
    std::array<detail::HeldSamples<THeldSample>, TPSImpl::kNAnalogChannels> _heldSamples{};                 // `_unpublishedSamples` each, per acquired channel
    detail::HeldSamples<std::uint16_t>                                      _heldDigital{};                 // and of the digital word, if acquired
    std::optional<bool>                                                     _triggerLevel{};                // trigger state after the newest held sample; empty: taken from the next sample
    std::vector<std::pair<std::size_t, std::int16_t>>                       _heldOverRange{};               // over-range bits of a chunk, at its first held sample

    TTagMatcher _tagMatcher{.timeout = std::chrono::nanoseconds(matcher_timeout.value), .sampleRate = sample_rate.value};

    gr::thread_pool::PooledIoTask _ioTask; // the acquisition loop; declared after `_picoscope`, so destruction joins it before the unit goes

public:
    ~Picoscope() { stop(); }
    using SuperT::SuperT; // inherit Block constructor

    gr::work::Result work(std::size_t requestedWork = std::numeric_limits<std::size_t>::max(), [[maybe_unused]] gr::device::DeviceContext& computeBackend = gr::device::hostBackend()) noexcept {
        if (auto done = this->ioTaskDone(requestedWork, _ioTask)) { // also when the acquisition ended (driver failure, `trigger_once`)
            return *done;
        }
        return {requestedWork, 1UZ, gr::work::Status::OK};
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
            std::this_thread::sleep_until(pollStart + kPollPeriod);
        }
        this->publishEoS();
        closeUnit(); // also after a stop requested from this thread, which `stop()` cannot join
    }

    gr::work::Status acquireOnce() {
        if (_configurationError && !_acquisitionRestartPending) { // reported once by `configureDevice`
            return gr::work::Status::INSUFFICIENT_INPUT_ITEMS;
        }
        const auto                                                  reserveAll  = [](auto& port) { return port.template tryReserve<gr::SpanReleasePolicy::ProcessNone>(port.isConnected() ? port.streamWriter().available() : 0UZ); };
        auto                                                        outputSpans = [&]<std::size_t... k>(std::index_sequence<k...>) { return std::array{reserveAll(out[k])...}; }(std::make_index_sequence<TPSImpl::kNAnalogChannels>{});
        auto                                                        digitalSpan = reserveAll(digitalOut);
        auto                                                        timingSpan  = timingIn.template get<gr::SpanReleasePolicy::ProcessNone>(timingIn.isConnected() ? timingIn.streamReader().available() : 0UZ);
        const std::span<typename decltype(outputSpans)::value_type> outputs(outputSpans);
        if constexpr (acquisitionMode == AcquisitionMode::Streaming) {
            return acquireStreaming(timingSpan, outputs, digitalSpan);
        } else {
            return acquireRapidBlock(timingSpan, outputs, digitalSpan);
        }
    }

    template<gr::OutputSpanLike TOutSpan>
    requires(acquisitionMode == AcquisitionMode::Streaming)
    gr::work::Status acquireStreaming(gr::InputSpanLike auto& timingInSpan, std::span<TOutSpan> outputs, gr::OutputSpanLike auto& digitalOutSpan) {
        const auto publishNothing = [&] {
            for (auto& output : outputs) {
                output.publish(0);
            }
            digitalOutSpan.publish(0);
            timingInSpan.consumeTags(0);
            std::ignore = timingInSpan.consume(0);
        };
        if (!_picoscope) { // closed by `stop()` (e.g. after `requestStop()`) while this call was scheduled
            publishNothing();
            return gr::work::Status::DONE;
        }
        // outputs that carry data: connected ones of `channel_ids` (and the digital word, if acquired); the others publish nothing
        const auto  written         = [&](std::size_t k) { return k < channel_ids.value.size() && outputs[k].isConnected; };
        const bool  digitalAcquired = TPSImpl::kNDigitalChannels > 0 && (digital_port_enable || detail::isDigitalTrigger(trigger_source)); // held, also for triggers
        const bool  digitalWritten  = digitalAcquired && digitalOutSpan.isConnected;
        std::size_t nSamples        = 0UZ;
        std::size_t samplesDropped  = 0UZ;
        std::size_t availableBuffer = std::numeric_limits<std::size_t>::max(); // held and new samples must fit, so the held ones can always be published
        for (std::size_t k = 0UZ; k < outputs.size(); ++k) {
            if (written(k)) {
                availableBuffer = std::min(availableBuffer, outputs[k].size());
            }
        }
        if (digitalWritten) {
            availableBuffer = std::min(availableBuffer, digitalOutSpan.size());
        }
        const std::size_t nAcquired = std::min(channel_ids.value.size(), outputs.size());
        const auto        copyHeld  = [&](std::size_t n) { // the oldest `n` held samples into the outputs (connected ones only)
            for (std::size_t k = 0UZ; k < nAcquired; ++k) {
                if (written(k)) {
                    std::ranges::copy(_heldSamples[k].view().first(n), outputs[k].begin());
                }
                _heldSamples[k].consume(n);
            }
            if (digitalAcquired) {
                if (digitalWritten) {
                    std::ranges::copy(_heldDigital.view().first(n), digitalOutSpan.begin());
                }
                _heldDigital.consume(n);
            }
        };
        const auto overRangeTag = [] {
            gr::property_map map;
            detail::setAcquisitionFlag(map, kOverRangeFlag);
            return map;
        };
        const auto overRangeTags = [&](std::size_t channelIdx, std::size_t n) { // the held over-range flags of the first `n` samples
            const auto hardwareBit = static_cast<std::int16_t>(1 << channelIndices(channelIdx).hardware);
            return _heldOverRange | std::views::filter([n, hardwareBit](const auto& flag) { return flag.first < n && (flag.second & hardwareBit) != 0; }) | std::views::keys;
        };
        if (_acquisitionRestartPending) { // publish what the previous acquisition delivered, then restart with the new settings
            const bool        sameLayout = channel_ids.value == _heldChannelIds && digitalAcquired == _heldDigitalAcquired;
            const std::size_t nFlush     = sameLayout ? std::min(_unpublishedSamples, availableBuffer) : 0UZ; // held per the old channels: never on new ones
            if (!sameLayout && _unpublishedSamples > 0UZ) {
                gr::log::warning("{}: the channels changed: {} held samples of the previous acquisition are discarded", this->name.value, _unpublishedSamples);
            }
            copyHeld(nFlush);
            for (std::size_t k = 0UZ; k < outputs.size(); ++k) {
                if (written(k) && nFlush > 0UZ) { // flushed only with the same, valid channels: `_channelIndices` may be of other ones
                    for (const std::size_t index : overRangeTags(k, nFlush)) {
                        outputs[k].publishTag(overRangeTag(), index);
                    }
                }
                outputs[k].publish(written(k) ? nFlush : 0UZ);
            }
            digitalOutSpan.publish(digitalWritten ? nFlush : 0UZ);
            _nSamplesPublished += nFlush;
            _droppedSamples += sameLayout ? _unpublishedSamples - nFlush : 0UZ; // what did not fit
            clearHeldSamples();
            startAcquisition();
            timingInSpan.consumeTags(0);
            std::ignore = timingInSpan.consume(0);
            return gr::work::Status::OK;
        }
        checkDeviceBacklog(std::chrono::system_clock::now());
        // Make acq time a member field and only update if there is new data?
        std::chrono::system_clock::time_point acquisitionTime = std::chrono::system_clock::now();
        const auto                            convert         = [&](std::span<std::span<const std::int16_t>> data, std::int16_t overflow) {
            nSamples = data[0].size();
            if (verbose_console) {
                const auto  thisAcquisitionTime = std::chrono::high_resolution_clock::now();
                static auto lastAcquisitionTime = thisAcquisitionTime;
                std::println("Streaming Update: {}; {}; {}; {}; {}", std::chrono::duration_cast<std::chrono::nanoseconds>(thisAcquisitionTime.time_since_epoch()).count(), nSamples, static_cast<float>(nSamples) * 1e9f / sample_rate.value, std::chrono::duration_cast<std::chrono::nanoseconds>(thisAcquisitionTime - lastAcquisitionTime).count(), std::this_thread::get_id());
                lastAcquisitionTime = thisAcquisitionTime;
            }
            if (nSamples + _unpublishedSamples > availableBuffer) { // keep what fits after the held-back samples, count the rest
                const std::size_t fits = availableBuffer > _unpublishedSamples ? availableBuffer - _unpublishedSamples : 0UZ;
                samplesDropped         = nSamples - fits;
                nSamples               = fits;
            }
            for (std::size_t channelIdx = 0UZ; channelIdx < nAcquired; ++channelIdx) {
                const ChannelConversion conversion = channelConversion(channelIdx);
                const auto              counts     = data[channelIndices(channelIdx).data];
                const auto              held       = _heldSamples[channelIdx].append(nSamples);
                for (std::size_t i = 0; i < nSamples; ++i) {
                    if constexpr (std::is_same_v<T, float>) {
                        held[i] = conversion.offset + conversion.gain * static_cast<float>(counts[i]);
                    } else if constexpr (std::is_same_v<T, gr::UncertainValue<float>>) {
                        held[i] = gr::UncertainValue(conversion.offset + conversion.gain * static_cast<float>(counts[i]), conversion.uncertainty);
                    } else if constexpr (std::is_same_v<T, int16_t>) {
                        held[i] = counts[i];
                    }
                }
            }
            if (overflow != 0 && nSamples > 0UZ) {
                _heldOverRange.emplace_back(_unpublishedSamples, overflow);
            }
            if constexpr (TPSImpl::kNDigitalChannels > 0) {
                if (digitalAcquired) {
                    std::ranges::transform(data.back().first(nSamples), _heldDigital.append(nSamples).begin(), [invert = digital_port_invert_output.value](std::int16_t word) { return invert ? static_cast<std::uint16_t>(~word) : static_cast<std::uint16_t>(word); });
                }
            }
        };
        std::expected<void, Error> pollResult;
        if (_drainingBacklog) {                          // short-circuit: whole chunks counted, never converted, as fast as the driver hands them over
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
        _droppedSamples += static_cast<std::size_t>(pauseLosses);
        _samplesSinceStart += pauseLosses + nSamples + samplesDropped;
        const float sampleRate = applyActualSampleRate();
        updateStartHostTime(std::chrono::system_clock::now(), nSamples + samplesDropped > 0UZ, sampleRate);
        if (_restartGapFrom && nSamples + samplesDropped > 0UZ) { // estimated: from the first lost sample to the restarted stream's first one
            _droppedSamples += static_cast<std::size_t>(std::max(0.0, std::round(std::chrono::duration<double>(*_startHostTime - *_restartGapFrom).count() * static_cast<double>(sampleRate))));
            _restartGapFrom.reset();
        }
        const auto timeOfSample  = [&](std::int64_t index) { return _startHostTime.value_or(acquisitionTime) + std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::duration<double>(static_cast<double>(index) / static_cast<double>(sampleRate))); };
        const auto firstNewIndex = static_cast<std::int64_t>(_samplesSinceStart - samplesDropped - nSamples);    // signed: held samples may precede a restarted stream
        const auto acqStartTime  = timeOfSample(firstNewIndex);                                                  // the first new sample
        acquisitionTime          = timeOfSample(firstNewIndex - static_cast<std::int64_t>(_unpublishedSamples)); // the first held sample
        if (!pollResult && driverFailed(pollResult.error())) {
            publishNothing();
            return gr::work::Status::DONE;
        }
        // a gap (samples dropped because the outputs were full) is tagged once, on the first sample written after it, with all dropped since
        const std::optional<std::size_t> droppedBefore = _droppedSamples > 0UZ && nSamples > 0UZ ? std::optional{_droppedSamples} : std::nullopt;
        _droppedSamples                                = (droppedBefore ? 0UZ : _droppedSamples) + samplesDropped;
        const bool gap                                 = droppedBefore.has_value() || samplesDropped > 0UZ; // publish all that is written, so no earlier tag is left pending
        if (nSamples + _unpublishedSamples == 0UZ || nSamples + _unpublishedSamples > availableBuffer) {    // nothing new, or no room for the held samples yet
            publishNothing();
            return nSamples + _unpublishedSamples == 0UZ ? gr::work::Status::INSUFFICIENT_INPUT_ITEMS : gr::work::Status::INSUFFICIENT_OUTPUT_ITEMS;
        }
        if (droppedBefore) {
            _triggerLevel.reset(); // the trigger state does not continue across dropped samples
        }
        const auto newEdges = [&]() -> std::vector<std::size_t> {
            if (detail::isAnalogTrigger(trigger_source)) {
                const auto position = static_cast<std::size_t>(std::ranges::distance(channel_ids.value.begin(), std::ranges::find(channel_ids.value, trigger_source.value)));
                return position < nAcquired ? findAnalogTriggers(position, _heldSamples[position].view().subspan(_unpublishedSamples), _triggerLevel) : std::vector<std::size_t>{};
            }
            if constexpr (TPSImpl::kNDigitalChannels > 0) {
                if (const auto pin = detail::parseDigitalTriggerSource(trigger_source); pin && digitalAcquired && *pin < TPSImpl::kNDigitalChannels * 8U) {
                    return findDigitalTriggers(*pin, _heldDigital.view().subspan(_unpublishedSamples), _triggerLevel);
                }
            }
            return {}; // none configured, or rejected by `configureDevice`
        }();
        // the matcher works on output-stream indices: samples published since the acquisition started, then the held and new ones
        const std::size_t                   firstUnpublished = _nSamplesPublished;
        const std::size_t                   acquiredEnd      = firstUnpublished + _unpublishedSamples + nSamples;
        const std::vector<std::size_t>      edges            = newEdges | std::views::transform([first = firstUnpublished + _unpublishedSamples](std::size_t offset) { return first + offset; }) | std::ranges::to<std::vector>();
        const std::vector<gr::property_map> timingTags       = timingInSpan.rawTags() | std::views::transform([](const auto& t) { return gr::property_map(t.map); }) | std::ranges::to<std::vector>();
        const timingmatcher::HostTimeBase   host{.startNs = std::chrono::duration_cast<std::chrono::nanoseconds>(acquisitionTime.time_since_epoch()).count() - std::llround(static_cast<double>(firstUnpublished) * 1e9 / static_cast<double>(sampleRate)), .sampleRate = static_cast<double>(sampleRate)};
        const auto                          heldBackEnd = [&] { // the samples taken `matcher_hold_back` ago or earlier: a timing tag arriving later still finds its sample held
            const auto   heldBackFrom = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count() - static_cast<std::int64_t>(matcher_hold_back.value);
            const double index        = std::floor(host.indexOf(heldBackFrom));
            return std::clamp(index > 0.0 ? static_cast<std::size_t>(index) : 0UZ, firstUnpublished, acquiredEnd);
        };
        const std::size_t publishEnd = gap ? acquiredEnd : heldBackEnd();
        if (droppedBefore) {
            _tagMatcher.resetFit(); // the new samples follow a gap: no prediction from before it
        }
        auto matchedTags = _tagMatcher.match(timingTags, edges, firstUnpublished, publishEnd, acquiredEnd, host);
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
                blockTags.emplace(std::ranges::lower_bound(blockTags, _unpublishedSamples, {}, &std::pair<std::size_t, gr::property_map>::first), _unpublishedSamples, gr::property_map{{gr::tag::kNDroppedSamples, static_cast<gr::Size_t>(*droppedBefore)}});
            }
            if (verbose_console && nSamples > 0UZ && nPublish > _unpublishedSamples) {
                blockTags.emplace_back(_unpublishedSamples, gr::property_map{{gr::tag::kUserData, gr::property_map{{"chunk_start_time", static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(acqStartTime.time_since_epoch()).count())}}}});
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
            output.publish(nPublish);
        }

        if (digitalWritten) {
            publishTagsInOrder(digitalOutSpan, std::nullopt);
        }
        digitalOutSpan.publish(digitalWritten ? nPublish : 0UZ);
        _nSamplesPublished += nPublish;
        assert(_unpublishedSamples + nSamples >= nPublish);
        _unpublishedSamples = _unpublishedSamples + nSamples - nPublish;
        std::erase_if(_heldOverRange, [nPublish](const auto& flag) { return flag.first < nPublish; });
        for (auto& flag : _heldOverRange) {
            flag.first -= nPublish;
        }
        // every timing tag went to the matcher, which keeps what it cannot place yet: the timing source never stalls on unread samples
        const std::size_t nTimingTags    = static_cast<std::size_t>(std::ranges::distance(timingInSpan.rawTags()));
        const std::size_t nTimingSamples = timingInSpan.size();
        timingInSpan.consumeRawTags(nTimingTags);
        std::ignore = timingInSpan.consume(nTimingSamples);
        for (const auto& msg : matchedTags.messages) { // dropped or doubtful timing events: for the operator, without stopping the acquisition
            gr::log::warning("{}: timing matcher: {}", this->name.value, msg);
        }
        const bool progressed = nPublish > 0UZ || nTimingTags > 0UZ || nTimingSamples > 0UZ;
        return progressed ? gr::work::Status::OK : gr::work::Status::INSUFFICIENT_INPUT_ITEMS;
    }

    template<gr::OutputSpanLike TOutSpan>
    requires(acquisitionMode == AcquisitionMode::RapidBlock)
    gr::work::Status acquireRapidBlock(gr::InputSpanLike auto& timingInSpan, std::span<TOutSpan> outputs, gr::OutputSpanLike auto& digitalOutSpan) {
        using TSample = typename T::value_type;
        // outputs that carry data: connected ones of `channel_ids` (and the digital word, if acquired); the others publish nothing
        const auto written         = [&](std::size_t k) { return k < channel_ids.value.size() && outputs[k].isConnected; };
        const bool digitalWritten  = TPSImpl::kNDigitalChannels > 0 && digitalOutSpan.isConnected && (digital_port_enable || detail::isDigitalTrigger(trigger_source));
        const auto publishCaptures = [&](std::size_t nPublish) {
            for (std::size_t k = 0UZ; k < outputs.size(); ++k) {
                outputs[k].publish(written(k) ? nPublish : 0UZ);
            }
            digitalOutSpan.publish(digitalWritten ? nPublish : 0UZ);
        };
        const auto publishNothing = [&] {
            for (auto& output : outputs) {
                output.publish(0);
            }
            digitalOutSpan.publish(0);
            std::ignore = timingInSpan.consume(0);
        };
        if (!_picoscope) { // closed by `stop()` (e.g. after `requestStop()`) while this call was scheduled
            publishNothing();
            return gr::work::Status::DONE;
        }
        if (_acquisitionRestartPending) {
            startAcquisition();
            publishNothing();
            return gr::work::Status::OK;
        }
        const ArmTransitions transitions = processTagsTriggered(timingInSpan);
        if (transitions.missedWindows > 0UZ) {
            gr::log::warning("{}: {} arm window(s) opened and closed before the device could be armed: not captured", this->name.value, transitions.missedWindows);
        }
        _isArmed = transitions.armed;
        _fetchPending |= transitions.disarmed;
        _picoscope->setPaused(_fetchPending || !_isArmed); // re-armed only once the disarmed acquisition was ended and fetched
        if (!_isArmed && !_fetchPending && _heldFetches.empty()) {
            for (auto& output : outputs) {
                output.publish(0);
            }
            digitalOutSpan.publish(0);
            return gr::work::Status::INSUFFICIENT_INPUT_ITEMS; // disarmed: idle until an arm tag
        }
        std::size_t outputSpace = std::numeric_limits<std::size_t>::max();
        for (std::size_t k = 0UZ; k < outputs.size(); ++k) {
            if (written(k)) {
                outputSpace = std::min(outputSpace, outputs[k].size());
            }
        }
        if (digitalWritten) {
            outputSpace = std::min(outputSpace, digitalOutSpan.size());
        }
        std::size_t nPublished  = 0UZ;
        const auto  publishHeld = [&](bool waitForHoldBack) { // the held acquisitions whose hold-back passed (or all), as far as the outputs take them
            const auto heldBack = waitForHoldBack ? std::chrono::nanoseconds(matcher_hold_back.value) : std::chrono::nanoseconds::min();
            for (; !_heldFetches.empty() && std::chrono::system_clock::now() >= _heldFetches.front().fetched + heldBack && outputSpace - nPublished >= _heldFetches.front().edges.size(); _heldFetches.pop_front()) {
                HeldFetch& fetch = _heldFetches.front();
                if (fetch.channelIds != channel_ids.value || fetch.digital.empty() == digitalWritten) { // fetched for other outputs
                    gr::log::warning("{}: the channels changed: {} held captures of the previous acquisition are discarded", this->name.value, fetch.edges.size());
                    continue;
                }
                const bool sameOutputs = std::ranges::all_of(std::views::iota(0UZ, outputs.size()), [&](std::size_t k) { return written(k) == !fetch.dataSets[k].empty(); }); // an output connected since holds no captures
                if (fetch.channelIds != channel_ids.value || fetch.digital.empty() == digitalWritten || !sameOutputs) {                                                       // fetched for other outputs
                    gr::log::warning("{}: the channels or their connections changed: {} held captures of the previous acquisition are discarded", this->name.value, fetch.edges.size());
                } else {
                    placeTimingEvents(fetch, written, digitalWritten);
                    for (std::size_t capture = 0UZ; capture < fetch.edges.size(); ++capture, ++nPublished) {
                        for (std::size_t k = 0UZ; k < outputs.size(); ++k) {
                            if (written(k)) {
                                outputs[k][nPublished] = std::move(fetch.dataSets[k][capture]);
                            }
                        }
                        if (digitalWritten) {
                            digitalOutSpan[nPublished] = std::move(fetch.digital[capture]);
                        }
                    }
                }
            }
        };
        publishHeld(true);

        constexpr std::size_t kMaxHeldFetches = 2UZ; // beyond, the outputs are full: the device waits with its next acquisition
        HeldFetch             fetch{.dataSets = std::vector<std::vector<T>>(outputs.size())};
        const bool            polls      = _heldFetches.size() < kMaxHeldFetches;
        const auto            pollResult = !polls ? std::expected<void, Error>{} : _picoscope->poll([&](const std::span<std::span<const std::int16_t>> data, const std::int16_t overflow) {
            const float sampleRate = applyActualSampleRate(); // the acquisition may have started within this poll
            fetch.sampleRate       = sampleRate;
            if (fetch.edges.empty()) { // when the driver reported the captures complete; else now, before the wrapper arms the device again
                const std::int64_t readyNs = _captureReadyNs.exchange(0, std::memory_order_acquire);
                fetch.fetched              = readyNs > 0 ? std::chrono::system_clock::time_point(std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::nanoseconds(readyNs))) : std::chrono::system_clock::now();
            }
            for (std::size_t channelIdx = 0; channelIdx < channel_ids.value.size(); channelIdx++) {
                if (!written(channelIdx)) {
                    continue;
                }
                const auto [hardwareIdx, dataIdx]  = channelIndices(channelIdx);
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
                if (digitalWritten) { // `data.back()` is the digital word only when it was acquired
                    TDigitalOutput& dataSet = fetch.digital.emplace_back(createDatasetDigital(data.back().size()));
                    for (std::size_t j = 0; j < data.back().size(); ++j) {
                        dataSet.signal_values[j] = digital_port_invert_output ? static_cast<std::uint16_t>(~data.back()[j]) : static_cast<std::uint16_t>(data.back()[j]);
                    }
                }
            }
            std::vector<std::size_t> edges = {pre_samples}; // the edge that triggered the capture, and others of the trigger channel if it is digitised
            if (detail::isDigitalTrigger(trigger_source)) {
                if constexpr (TPSImpl::kNDigitalChannels > 0) {
                    if (const std::expected<uint, gr::Error> digitalPin = detail::parseDigitalTriggerSource(trigger_source); digitalPin && digitalWritten) {
                        std::optional<bool> level; // each capture starts from its first sample
                        edges = findDigitalTriggers(digitalPin.value(), fetch.digital.back().signalValues(0UZ), level);
                    }
                }
            } else {
                for (const auto& [i, channel] : std::views::zip(std::views::iota(0U), channel_ids.value)) {
                    if (channel == std::string_view{trigger_source} && written(i)) {
                        std::optional<bool> level; // each capture starts from its first sample
                        edges = findAnalogTriggers(static_cast<std::size_t>(i), fetch.dataSets[i].back().signalValues(0UZ), level);
                    }
                }
            }
            fetch.edges.push_back(std::move(edges));
        });
        if (!fetch.edges.empty()) {
            fetch.timestamps = _picoscope->captureTimestamps() | std::ranges::to<std::vector>();
            fetch.channelIds = channel_ids.value;
            _heldFetches.push_back(std::move(fetch));
            if (trigger_once) {
                _picoscope->stopAcquisition();
                _stopWhenPublished = true;
            }
        }
        if (!pollResult && driverFailed(pollResult.error())) {
            publishHeld(false); // the acquisition ends with the driver: what it fetched goes out at once, without waiting for late tags
            publishCaptures(nPublished);
            return gr::work::Status::DONE;
        }
        if (polls && pollResult && _fetchPending) { // a poll while paused ends the running acquisition and fetches its captures
            _fetchPending = false;
            _picoscope->setPaused(!_isArmed);
        }
        publishCaptures(nPublished); // a fetch is published by a later call, after it read the timing tags that came in meanwhile
        if (_stopWhenPublished && _heldFetches.empty()) {
            return gr::work::Status::DONE;
        }
        return nPublished > 0UZ || !fetch.edges.empty() ? gr::work::Status::OK : gr::work::Status::INSUFFICIENT_INPUT_ITEMS;
    }

    /// pairs the timing tags with one acquisition's captures by time and adds them as timing events: the captures on one sample axis,
    /// from the device's trigger timestamps (3000A, 5000A, 6000); else one capture after the host time it was fetched at; else (4000A,
    /// several captures) capture k on the k-th last event announcing an edge, when there are as many; tags in no capture are dropped
    void placeTimingEvents(HeldFetch& fetch, const auto& written, bool digitalWritten) {
        const std::size_t             nCaptures   = fetch.edges.size();
        const std::size_t             captureSize = pre_samples + post_samples;
        const double                  fs          = static_cast<double>(fetch.sampleRate);
        const std::int64_t            fetchedNs   = std::chrono::duration_cast<std::chrono::nanoseconds>(fetch.fetched.time_since_epoch()).count();
        const auto                    wrTimeOf    = [](const gr::property_map& tag) { return tag.value_or<std::uint64_t>(gr::tag::kTriggerTime, 0U); };
        auto                          candidates  = std::ranges::partition(_captureTags, [&](const gr::property_map& tag) { return static_cast<std::int64_t>(wrTimeOf(tag)) <= fetchedNs; }); // later ones wait for the next acquisition
        std::vector<gr::property_map> tags(std::make_move_iterator(_captureTags.begin()), std::make_move_iterator(candidates.begin()));
        _captureTags.erase(_captureTags.begin(), candidates.begin());

        std::vector<std::size_t>    captureStarts(nCaptures);
        timingmatcher::HostTimeBase host{.startNs = 0, .sampleRate = fs};
        if (!fetch.timestamps.empty()) {
            std::ranges::copy(fetch.timestamps, captureStarts.begin());
            host.startNs = fetch.fetchedNs - std::llround(static_cast<double>(captureStarts.back() + captureSize) * 1e9 / fs);
        } else if (nCaptures == 1UZ) {
            host.startNs = fetch.fetchedNs - std::llround(static_cast<double>(captureSize) * 1e9 / fs);
        } else {
            std::vector<std::uint64_t> announced = tags | std::views::filter([](const gr::property_map& tag) { return tag.value_or<gr::property_map>(gr::tag::kTriggerMetaInfo, gr::property_map{}).value_or<bool>(std::string{kHwTriggerKey}, false); }) | std::views::transform(wrTimeOf) | std::ranges::to<std::vector>();
            std::ranges::sort(announced);
            if (announced.size() < nCaptures) {
                gr::log::warning("{}: {} captures without trigger timestamps, {} timing events announcing an edge: they cannot be paired, no timing events", this->name.value, nCaptures, announced.size());
                return;
            }
            const std::span<const std::uint64_t> triggers = std::span(announced).last(nCaptures); // the device was armed for the last ones
            for (std::size_t capture = 0UZ; capture < nCaptures; ++capture) {
                captureStarts[capture] = static_cast<std::size_t>(std::llround(static_cast<double>(triggers[capture] - triggers.front()) * fs * 1e-9));
            }
            host.startNs = static_cast<std::int64_t>(triggers.front()) - std::llround(static_cast<double>(pre_samples) * 1e9 / fs);
        }
        const std::int64_t earliestNs = host.timeOf(static_cast<double>(captureStarts.front())) - _tagMatcher.timeout.count(); // older tags precede every capture
        std::erase_if(tags, [&](const gr::property_map& tag) { return static_cast<std::int64_t>(wrTimeOf(tag)) < earliestNs; });
        std::vector<std::size_t> edges;
        for (std::size_t capture = 0UZ; capture < nCaptures; ++capture) {
            std::ranges::transform(fetch.edges[capture], std::back_inserter(edges), [base = captureStarts[capture]](std::size_t offset) { return base + offset; });
        }
        _tagMatcher.reset();
        const auto placed = _tagMatcher.match(tags, edges, 0UZ, captureStarts.back() + captureSize, std::numeric_limits<std::size_t>::max(), host);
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
            if (digitalWritten) {
                fetch.digital[*capture].timing_events[0].push_back({offset, map});
            }
        }
    }

    struct ArmTransitions {
        bool        armed         = false; // after the batch
        bool        disarmed      = false; // the acquisition armed when the batch began was disarmed in it
        std::size_t missedWindows = 0UZ;   // arm windows that opened and closed within the batch, before the device could be armed
    };

    /// applies the arm and disarm tags of one batch in stream order; every tag waits in `_captureTags` to be paired with a capture by time
    ArmTransitions processTagsTriggered(gr::InputSpanLike auto& tagData) {
        ArmTransitions result{.armed = _isArmed};
        const bool     usesArmTags = !trigger_arm.value.empty() || !trigger_disarm.value.empty();
        bool           openedHere  = false; // the armed window opened within this batch
        for (const auto& [i, tagMap] : tagData.tags()) {
            gr::property_map map = tagMap.get().owned();
            if (usesArmTags) {
                if (!result.armed && detail::tagContainsTrigger(map, _armTriggerNameAndCtx)) {
                    result.armed = true;
                    openedHere   = true;
                } else if (result.armed && detail::tagContainsTrigger(map, _disarmTriggerNameAndCtx)) {
                    result.armed = false;
                    result.disarmed |= !openedHere;
                    result.missedWindows += openedHere ? 1UZ : 0UZ;
                    openedHere = false;
                }
            }
            if (result.armed || _fetchPending || !_heldFetches.empty()) { // else no capture can take it
                _captureTags.push_back(std::move(map));
            }
        }
        constexpr std::size_t kMaxCaptureTags = 1UZ << 14; // armed without a trigger: tags pile up, the oldest cannot belong to a later capture
        if (_captureTags.size() > kMaxCaptureTags) {
            _captureTags.erase(_captureTags.begin(), _captureTags.end() - static_cast<std::ptrdiff_t>(kMaxCaptureTags));
        }
        std::ignore = tagData.consume(tagData.size());
        tagData.consumeRawTags(tagData.rawTags().size());
        return result;
    }

    std::optional<std::size_t> findChannelSettingIndex(const ChannelName channelName) {
        if (const auto it = std::ranges::find(channel_ids.value, magic_enum::enum_name(channelName)); it == std::ranges::end(channel_ids.value)) {
            return std::nullopt;
        } else {
            return std::ranges::distance(std::ranges::begin(channel_ids.value), it);
        }
    }

    [[nodiscard]] gr::property_map channelToTagMap(std::size_t channelIdx, float sampleRate) {
        gr::property_map info{
            {gr::tag::kSignalName, getChannelSetting(std::span(signal_names.value), channelIdx, {})},
            {gr::tag::kSampleRate, sampleRate},
            {gr::tag::kSignalQuantity, getChannelSetting(std::span(signal_quantities.value), channelIdx, {})},
        };
        const ChannelConversion conversion = channelConversion(channelIdx);
        if constexpr (kRawCounts) { // the limits of the counts, and what converts them: y = gain · c + offset
            const float maxCount = static_cast<float>(_picoscope->maxValue());
            info.insert_or_assign(gr::tag::kSignalUnit, std::string{"counts"});
            info.insert_or_assign(gr::tag::kSignalMin, -maxCount);
            info.insert_or_assign(gr::tag::kSignalMax, maxCount);
            info.insert_or_assign(gr::tag::kUserData, gr::property_map{{"conversion_gain", conversion.gain}, {"conversion_offset", conversion.offset}, {"physical_unit", getChannelSetting(std::span(signal_units.value), channelIdx, {})}});
        } else { // the input range, converted
            const float maxCount = static_cast<float>(_picoscope->maxValue());
            const float lower    = conversion.offset - conversion.gain * maxCount;
            const float upper    = conversion.offset + conversion.gain * maxCount;
            info.insert_or_assign(gr::tag::kSignalUnit, getChannelSetting(std::span(signal_units.value), channelIdx, {}));
            info.insert_or_assign(gr::tag::kSignalMin, std::min(lower, upper));
            info.insert_or_assign(gr::tag::kSignalMax, std::max(lower, upper));
        }
        return info;
    }

    /// where output `position` (`channel_ids[position]`) is in the driver's numbering (kept by `configureDevice`: parsing the ids costs
    /// 22 % of the acquisition thread when it is called per poll)
    [[nodiscard]] ChannelIndices channelIndices(std::size_t position) const { return _channelIndices[position]; }

    [[nodiscard]] std::vector<ChannelIndices> computeChannelIndices() const {
        const auto hardwareIndex = [](std::string_view id) {
            const std::optional<ChannelName> channel = toChannel(id);
            return static_cast<std::size_t>(std::ranges::distance(TPSImpl::kOutputs.begin(), std::ranges::find_if(TPSImpl::kOutputs, [&channel](const auto& output) { return channel == output.first; })));
        };
        const std::vector<std::size_t> hardware = channel_ids.value | std::views::transform(hardwareIndex) | std::ranges::to<std::vector>();
        return hardware | std::views::transform([&hardware](std::size_t index) { return ChannelIndices{.hardware = index, .data = static_cast<std::size_t>(std::ranges::count_if(hardware, [index](std::size_t other) { return other < index; }))}; }) | std::ranges::to<std::vector>();
    }

    struct ChannelConversion {
        float gain;        // s · R / M
        float offset;      // o − s · a
        float uncertainty; // |s| · σ(input), σ at least the quantisation step R / (M √3)
    };

    /// counts → input-referred physical value `y = s · (c · R / M − a) + o`: R the range the device uses, M its maximum count,
    /// a the analog offset it adds before the ADC, s and o `signal_scales` and `signal_offsets`
    [[nodiscard]] ChannelConversion channelConversion(std::size_t position) const {
        const float range        = toAnalogChannelRangeValue(_picoscope->getChannelConfig(channelIndices(position).hardware).range);
        const float maxCount     = static_cast<float>(_picoscope->maxValue());
        const float analogOffset = getChannelSetting(std::span(channel_analog_offsets.value), position, 0.0f);
        const float scale        = getChannelSetting(std::span(signal_scales.value), position, 1.0f);
        const float offset       = getChannelSetting(std::span(signal_offsets.value), position, 0.0f);
        const float quantisation = range / (maxCount * std::sqrt(3.f));
        return {.gain = scale * range / maxCount, .offset = offset - scale * analogOffset, .uncertainty = std::abs(scale) * std::hypot(TPSImpl::uncertainty(), quantisation)};
    }

    template<typename P>
    static std::remove_cv_t<P> getChannelSetting(const std::span<P> settingsArray, const std::size_t i, const std::type_identity_t<std::remove_cv_t<P>>& defaultValue) {
        if (settingsArray.size() > i) {
            return settingsArray[i];
        } else if (settingsArray.size() == 1UZ) {
            return settingsArray[0];
        } else {
            return defaultValue;
        }
    }

    void settingsChanged(const gr::property_map& oldSettings, const gr::property_map& newSettings) {
        _tagMatcher.sampleRate = sample_rate;
        _tagMatcher.timeout    = std::chrono::nanoseconds(matcher_timeout);

        const auto getOldSettingsSerialNumber = [&]() -> std::optional<std::string> {
            if (!oldSettings.contains("serial_number")) {
                return std::nullopt;
            }
            auto serialNumberValue = oldSettings.find_value("serial_number");
            assert(serialNumberValue && serialNumberValue->is_string() && "Unexpected type for serial_number, expected string");
            if (!serialNumberValue || !serialNumberValue->is_string()) {
                return {};
            }
            return serialNumberValue->value_or(std::string{});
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
        if (!_picoscope || serial_number != getOldSettingsSerialNumber()) {
            _picoscope.emplace(serial_number, verbose_console);
        }
        configureDevice();

        if (newSettings.contains("trigger_arm") || newSettings.contains("trigger_disarm")) {
            _armTriggerNameAndCtx    = detail::createTriggerNameAndCtx(trigger_arm);
            _disarmTriggerNameAndCtx = detail::createTriggerNameAndCtx(trigger_disarm);

            if (!trigger_arm.value.empty() && !trigger_disarm.value.empty() && trigger_arm == trigger_disarm) {
                this->emitErrorMessage(std::format("{}::settingsChanged()", this->name), gr::Error("Ill-formed settings: `trigger_arm` == `trigger_disarm`"));
            }
        }

        constexpr std::array kAcquisitionSettings{"serial_number", "sample_rate", "pre_samples", "post_samples", "n_captures", "channel_ids", "channel_ranges", "channel_analog_offsets", "channel_couplings", "trigger_source", "trigger_threshold", "trigger_direction", "digital_port_enable", "signal_scales", "signal_offsets"};
        const bool           rateInUse = _picoscope && sample_rate == _picoscope->actualSampleRate(); // put back by `applyActualSampleRate`
        const auto           changed   = [&](std::string_view key) {                                  // a context activation stages every stored setting, changed or not
            const auto now    = newSettings.find(key);
            const auto before = oldSettings.find(key);
            return now != newSettings.end() && (before == oldSettings.end() || !((*before).second == (*now).second));
        };
        if (matcher_hold_back.value < 2U * matcher_timeout.value) { // an edge is held while its event's window may still pair it
            gr::log::warning("{}: matcher_hold_back {} ns is below twice matcher_timeout ({} ns): {} ns is used", this->name.value, matcher_hold_back.value, matcher_timeout.value, 2U * matcher_timeout.value);
            matcher_hold_back = 2U * matcher_timeout.value;
        }
        if (std::ranges::any_of(std::array{"signal_names", "signal_units", "signal_quantities"}, changed)) {
            _signalInfoTagPublished.fill(false); // streaming: the next samples carry the signal info again (a DataSet reads them per capture)
        }
        if (gr::lifecycle::isActive(this->state()) && std::ranges::any_of(kAcquisitionSettings, [&](std::string_view key) { return changed(key) && !(rateInUse && key == "sample_rate"); })) {
            _acquisitionRestartPending = true;
        }
    }

    void start() {
        if (_picoscope) { // again: the initial settings are applied in `Block::init()`, before the scheduler connects the message ports, so what they reported reached no one
            configureDevice();
        }
        if (acquisitionMode == AcquisitionMode::Streaming) { // an output that carries data drops samples whenever its buffer cannot take the held-back samples and a driver chunk
            const std::size_t needed   = static_cast<std::size_t>(std::ceil(static_cast<double>(matcher_hold_back.value) * 1e-9 * static_cast<double>(sample_rate.value))) + detail::streamingChunkSamples(sample_rate);
            const auto        tooSmall = [&](std::string_view port, std::size_t size) { this->emitErrorMessage(std::format("{}::start()", this->name), gr::Error(std::format("port {} holds {} samples: the hold-back and a driver chunk need {}, samples will be dropped", port, size, needed))); };
            for (const auto& [i, port] : std::views::zip(std::views::iota(0UZ), out) | std::views::take(channel_ids.value.size())) {
                if (port.isConnected() && port.bufferSize() < needed) {
                    tooSmall(std::format("out[{}]", i), port.bufferSize());
                }
            }
            const bool digitalAcquired = TPSImpl::kNDigitalChannels > 0 && (digital_port_enable || detail::isDigitalTrigger(trigger_source));
            if (digitalAcquired && digitalOut.isConnected() && digitalOut.bufferSize() < needed) {
                tooSmall("digitalOut", digitalOut.bufferSize());
            }
        } else {
            for (const auto& [i, port] : std::views::zip(std::views::iota(0UZ), out | std::views::take(channel_ids.value.size()))) {
                if (port.bufferSize() < n_captures) {
                    this->emitErrorMessage(std::format("{}::start()", this->name), gr::Error(std::format("port out[{}] holds {} DataSets, fewer than n_captures = {}: no acquisition can be published", i, port.bufferSize(), n_captures.value)));
                }
            }
        }
        clearHeldSamples(); // a previous run's samples are stale
        _droppedSamples    = 0UZ;
        _nSamplesPublished = 0UZ;
        _isArmed           = false;
        _heldFetches.clear();
        _captureTags.clear();
        _stopWhenPublished = false;
        startAcquisition();                           // the loop polls: a poll without a data handler here would drop the data it fetches
        if (gr::lifecycle::isActive(this->state())) { // the loop's own condition: a `start()` outside the lifecycle (opening the unit early) only opens it
            _ioTask.start([this] { acquisitionLoop(); });
        }
    }

    void stop() {
        if (!_ioTask.stopAndJoin()) { // called from the acquisition loop itself (`requestStop()`): it closes the unit when it exits
            return;
        }
        closeUnit();
    }

    void closeUnit() {
        if (_picoscope) {
            _picoscope->stopAcquisition();
            _picoscope.reset(); // closes the unit, so that another process can open it
        }
    }

    void clearHeldSamples() {
        _unpublishedSamples = 0UZ;
        std::ranges::for_each(_heldSamples, &detail::HeldSamples<THeldSample>::clear);
        _heldDigital.clear();
        _heldOverRange.clear();
        _triggerLevel.reset();
    }

    /// the host time of the acquisition's first sample: the lower envelope over polls of (poll time − samples since the start / rate),
    /// since a sample reaches the host only after it was taken (a delivery delay makes a poll's estimate later, never earlier);
    /// it rises by at most `kDeviceClockTolerance` per second, so a device clock slower than the host's is followed
    void updateStartHostTime(std::chrono::system_clock::time_point pollTime, bool delivered, float sampleRate) {
        constexpr double kDeviceClockTolerance = 50e-6; // 4824A: −9.8 ppm against an NTP-disciplined host (measured)
        if (!delivered) {                               // a poll without samples (also those while the unit opens, which takes seconds) bounds nothing
            return;
        }
        const auto estimate = pollTime - std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::duration<double>(static_cast<double>(_samplesSinceStart) / static_cast<double>(sampleRate)));
        if (_startHostTime) {
            const auto allowedRise = std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::duration<double>(kDeviceClockTolerance * std::chrono::duration<double>(pollTime - _startHostTimeUpdated).count()));
            _startHostTime         = std::min(*_startHostTime + allowedRise, estimate);
        } else {
            _startHostTime = estimate;
        }
        _startHostTimeUpdated = pollTime;
    }

    /// the device's FIFO, from the time base (samples it acquired by `now` that were not fetched), before each poll: past half of it,
    /// whole chunks are dropped unconverted until it is under a quarter (the read-out catches up instead of the stream stopping);
    /// the stream is restarted when dropping does not get there within one FIFO duration (a link without headroom: 4824A at
    /// 20 MS/s on 8 channels) or the backlog passes three quarters: past all of it the device overruns, and what it delivers
    /// from then on is corrupt without a sign (the margin covers the estimate, which starts no earlier than the device did)
    void checkDeviceBacklog(std::chrono::system_clock::time_point now) {
        const float         rate = _picoscope->actualSampleRate();
        const std::uint64_t fifo = _picoscope->streamingFifoSamples();
        if (!_startHostTime || rate <= 0.f || fifo == 0U) {
            return;
        }
        const double samplesPerSecond = static_cast<double>(rate);
        const double fifoSamples      = static_cast<double>(fifo);
        const double backlog          = std::chrono::duration<double>(now - *_startHostTime).count() * samplesPerSecond - static_cast<double>(_samplesSinceStart);
        const bool   droppingTooLong  = _drainingBacklog && std::chrono::duration<double>(now - _drainStart).count() > fifoSamples / samplesPerSecond;
        if (backlog > 0.75 * fifoSamples || droppingTooLong) {
            gr::log::warning("{}: restarting the stream, {} ({:.0f} samples behind, the FIFO holds {})", this->name.value, droppingTooLong ? "dropping did not catch up within one FIFO duration" : "the FIFO is three quarters full", backlog, fifo);
            _restartGapFrom = *_startHostTime + std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::duration<double>(static_cast<double>(_samplesSinceStart) / samplesPerSecond));
            _picoscope->restartAcquisition();
            _samplesSinceStart = 0U; // the restarted stream has a time base of its own
            _startHostTime.reset();
            _drainingBacklog = false;
        } else if (backlog > 0.5 * fifoSamples) {
            if (!_drainingBacklog) {
                gr::log::warning("{}: the read-out falls behind the device ({:.0f} of {} FIFO samples): dropping until under a quarter", this->name.value, backlog, fifo);
                _drainStart = now;
            }
            _drainingBacklog = true;
        } else if (backlog < 0.25 * fifoSamples) {
            _drainingBacklog = false;
        }
    }

    /// opens the unit if it is closed (with all channel and trigger settings), then starts acquiring with the current settings
    void startAcquisition() {
        if (!_picoscope) {
            _picoscope.emplace(serial_number, verbose_console);
            configureDevice();
        }
        _acquisitionRestartPending = false;
        _fetchPending              = false; // a restart ends the running acquisition
        if (_configurationError) {
            _picoscope->stopAcquisition(); // what runs was configured otherwise; it resumes once the settings are valid again
            return;
        }
        _heldChannelIds      = channel_ids.value;
        _heldDigitalAcquired = TPSImpl::kNDigitalChannels > 0 && (digital_port_enable || detail::isDigitalTrigger(trigger_source));
        _samplesSinceStart   = 0U;
        _startHostTime.reset();
        _drainingBacklog = false;
        _restartGapFrom.reset();
        _reportedSampleRate = 0.f;
        _signalInfoTagPublished.fill(false);
        _tagMatcher.reset();
        if constexpr (acquisitionMode == AcquisitionMode::Streaming) {
            _picoscope->startStreamingAcquisition(sample_rate, digital_port_enable || detail::isDigitalTrigger(trigger_source));
        } else {
            _picoscope->startTriggeredAcquisition(
                sample_rate, pre_samples, post_samples, n_captures,
                [&]() {
                    if (verbose_console) {
                        std::println("Acquisition finished");
                    }
                    _captureReadyNs.store(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count(), std::memory_order_release); // the last capture ended
                    this->notifyProgress();                                                                                                                                              // the driver calls this from its own thread: wake a parked scheduler
                },
                digital_port_enable || detail::isDigitalTrigger(trigger_source));
        }
        if (auto_arm) {
            _picoscope->setPaused(false);
            _isArmed = true;
        }
    }

    /// one failure channel for driver errors: each is logged; `true` once the wrapper's retries are exhausted, after telling the flow graph
    [[nodiscard]] bool driverFailed(const Error& error) {
        if (!_picoscope->retriesExhausted()) {
            gr::log::warning("{}: driver error, retrying: {} ({})", this->name.value, error.getDescription(), error.getError());
            return false;
        }
        this->emitErrorMessage(std::format("{}::acquisitionLoop()", this->name), gr::Error(std::format("driver error, retries exhausted: {} ({})", error.getDescription(), error.getError())));
        return true;
    }

    /// the driver's actual sampling rate once acquiring, else the requested `sample_rate`; hands it to the matcher and, when it differs,
    /// puts it back into `sample_rate` (as `settingsChanged` does for `channel_ranges`), applied at the next settings check without a restart
    float applyActualSampleRate() {
        const float actual = _picoscope ? _picoscope->actualSampleRate() : 0.f;
        if (actual <= 0.f) {
            return sample_rate;
        }
        if (actual != _reportedSampleRate) {
            _reportedSampleRate    = actual;
            _tagMatcher.sampleRate = actual;
            if (actual != sample_rate) {
                gr::log::warning("{}: sample_rate {} Hz is not a rate of this device: {} Hz is used", this->name.value, sample_rate.value, actual);
                std::ignore = this->settings().set({{"sample_rate", actual}}); // as GR4's `nameTriggerAfterBlock`: stored,
                std::ignore = this->settings().activateContext();              // staged, applied at the loop's next settings check
            }
        }
        return actual;
    }

    /// channel and trigger configuration from the current settings; the wrapper applies what changed on its next poll
    void configureDevice() {
        _configurationError = true; // until the channels passed their checks (a rejected trigger leaves the acquisition running, untriggered)
        std::set<std::size_t> configuredSuccessfully{};
        for (const auto& [i, channelName] : std::views::zip(std::views::iota(0UZ), _picoscope->getChannelIds())) {
            ChannelConfig channelConfig = _picoscope->getChannelConfig(i);
            if (auto j = findChannelSettingIndex(channelName)) {
                configuredSuccessfully.insert(*j);
                channelConfig.enable                       = true;
                channelConfig.range                        = toAnalogChannelRange(getChannelSetting(std::span(channel_ranges.value), *j, 5.0f)).value_or(AnalogChannelRange::ps5V);
                channelConfig.offset                       = getChannelSetting(std::span(channel_analog_offsets.value), *j, 0.0f);
                const std::string             couplingName = getChannelSetting(std::span(channel_couplings.value), *j, std::string{"DC"});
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
        } else if (detail::isAnalogTrigger(trigger_source)) {
            const auto channel = magic_enum::enum_cast<ChannelName>(trigger_source.value);
            if (!channel) {
                this->emitErrorMessage("configureDevice()", gr::Error(std::format("Invalid trigger source: {}", trigger_source.value)));
                return;
            }
            // trigger_threshold is in the trigger channel's output units: volts at the ADC = (thr − o) / s + a
            const std::optional<std::size_t> position     = findChannelSettingIndex(*channel);
            const float                      scale        = position ? getChannelSetting(std::span(signal_scales.value), *position, 1.0f) : 1.0f;
            const float                      offset       = position ? getChannelSetting(std::span(signal_offsets.value), *position, 0.0f) : 0.0f;
            const float                      analogOffset = position ? getChannelSetting(std::span(channel_analog_offsets.value), *position, 0.0f) : 0.0f;
            const auto                       hardwareIdx  = static_cast<std::size_t>(*channel);
            const float                      range        = hardwareIdx < TPSImpl::kNAnalogChannels ? toAnalogChannelRangeValue(_picoscope->getChannelConfig(hardwareIdx).range) : 5.f;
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
            trigger.source = channel.value();
        }
        if (verbose_console) {
            gr::log::info("{}: trigger source '{}', threshold {} V at the ADC ({} set)", this->name.value, trigger_source.value, trigger.threshold, trigger_threshold.value);
        }
        _picoscope->configureTrigger(trigger);
    }

    constexpr T createDataset(const std::size_t channelIdx, std::size_t nSamples, float sampleRate)
    requires(acquisitionMode == AcquisitionMode::RapidBlock)
    {
        using TSample = typename T::value_type;
        T ds{};
        ds.timestamp = 0;

        ds.axis_names.emplace_back(getChannelSetting(std::span(signal_names.value), channelIdx, {}));
        ds.axis_units.emplace_back(getChannelSetting(std::span(signal_units.value), channelIdx, {}));

        ds.extents = {static_cast<int32_t>(nSamples)};
        ds.layout  = gr::LayoutRight{};
        ds.signal_names.emplace_back(getChannelSetting(std::span(signal_names.value), channelIdx, {}));
        ds.signal_units.emplace_back(getChannelSetting(std::span(signal_units.value), channelIdx, {}));
        ds.signal_quantities.emplace_back(getChannelSetting(std::span(signal_quantities.value), channelIdx, {}));

        ds.signal_values.resize(nSamples);
        ds.signal_ranges.resize(1);
        ds.timing_events.resize(1);
        ds.axis_values.resize(1);
        ds.axis_values[0].resize(nSamples);

        // generate time axis
        int         i            = 0;
        const auto  pre          = static_cast<int>(pre_samples);
        const float samplePeriod = 1.0f / sampleRate;
        std::ranges::generate(ds.axis_values[0], [&]() {
            if constexpr (std::is_same_v<TSample, float> || std::is_same_v<TSample, gr::UncertainValue<float>>) {
                float t = static_cast<float>(i - pre) * samplePeriod;
                ++i;
                return TSample{t};
            } else if constexpr (std::is_same_v<TSample, std::int16_t>) {
                return static_cast<std::int16_t>(i++ - pre);
                // return (i - pre) * static_cast<std::int16_t>(samplePeriod * 1e9); // alternatively give nanoseconds instead of index
            } else {
                static_assert(false, "unsupported sample type");
            }
        });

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
        // generate time axis
        int        i   = 0;
        const auto pre = static_cast<int>(pre_samples);
        ds.axis_values.resize(1);
        ds.axis_values[0].resize(nSamples);
        std::ranges::generate(ds.axis_values[0], [&i, pre]() { return static_cast<std::uint16_t>(i++ - pre); });
        return ds;
    }

    /// edges of output `position`, the trigger channel, in `samples`: compared in their unit (counts for raw output), see `detail::findEdges`
    template<typename TSample>
    std::vector<std::size_t> findAnalogTriggers(const std::size_t triggerIdx, std::span<TSample> samples, std::optional<bool>& level) {
        using enum TriggerDirection;
        if (samples.empty()) {
            return {};
        }

        std::vector<std::size_t> triggerOffsets; // relative offset of detected triggers
        // compare in the samples' unit: counts for raw output, the output unit otherwise; hysteresis 1 % of full scale
        const ChannelConversion conversion = channelConversion(triggerIdx);
        const float             maxCount   = static_cast<float>(_picoscope->maxValue());
        const float             threshold  = kRawCounts ? (trigger_threshold - conversion.offset) / conversion.gain : trigger_threshold.value;
        const float             band       = (kRawCounts ? 1.f : std::abs(conversion.gain)) * maxCount / 100.f;
        const bool              rising     = (trigger_direction == Rising || trigger_direction == High) != (kRawCounts && conversion.gain < 0.f); // counts fall where the output rises

        const auto toFloat = [](TSample raw) {
            if constexpr (std::is_same_v<TSample, float>) {
                return raw;
            } else if constexpr (std::is_same_v<TSample, int16_t>) {
                return static_cast<float>(raw);
            } else if constexpr (std::is_same_v<TSample, gr::UncertainValue<float>>) {
                return raw.value;
            } else {
                static_assert(gr::meta::always_false<TSample>, "This type is not supported.");
            }
        };

        bool triggerState = level.value_or(toFloat(samples[0]) >= threshold);
        if (rising) {
            for (std::size_t i = 0; i < samples.size(); i++) {
                if (const float value = toFloat(samples[i]); !triggerState && (value >= threshold)) {
                    triggerState = true;
                    triggerOffsets.push_back(i);
                } else if (triggerState && (value <= threshold - band)) {
                    triggerState = false;
                }
            }
        } else {
            for (std::size_t i = 0; i < samples.size(); i++) {
                if (const float value = toFloat(samples[i]); triggerState && (value <= threshold)) {
                    triggerState = false;
                    triggerOffsets.push_back(i);
                } else if (!triggerState && (value >= threshold + band)) {
                    triggerState = true;
                }
            }
        }
        level = triggerState;
        return triggerOffsets;
    }

    std::vector<std::size_t> findDigitalTriggers(const uint digitalChannelNumber, std::span<std::uint16_t> samples, std::optional<bool>& level)
    requires(TPSImpl::kNDigitalChannels > 0)
    {
        using enum TriggerDirection;
        if (samples.empty()) {
            return {};
        }
        const auto mask = static_cast<uint16_t>(1U << digitalChannelNumber);

        std::vector<std::size_t> triggerOffsets;

        bool triggerState = level.value_or((samples[0] & mask) > 0);
        if (trigger_direction == Rising || trigger_direction == High) {
            for (std::size_t i = 0; i < samples.size(); i++) {
                if (!triggerState && (samples[i] & mask)) {
                    triggerState = true;
                    triggerOffsets.push_back(i);
                } else if (triggerState && !(samples[i] & mask)) {
                    triggerState = false;
                }
            }
        } else if (trigger_direction == Falling || trigger_direction == Low) {
            for (std::size_t i = 0; i < samples.size(); i++) {
                if (triggerState && !(samples[i] & mask)) {
                    triggerState = false;
                    triggerOffsets.push_back(i);
                } else if (!triggerState && (samples[i] & mask)) {
                    triggerState = true;
                }
            }
        }
        level = triggerState;
        return triggerOffsets;
    }
};

} // namespace fair::picoscope

#endif
