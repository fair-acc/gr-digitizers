#ifndef FAIR_PICOSCOPE_TEST_FAKE_PICOSCOPE_HPP
#define FAIR_PICOSCOPE_TEST_FAKE_PICOSCOPE_HPP

#include <fair/picoscope/PicoscopeAPI.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

/**
 * A scripted stand-in for the PicoScope driver, so the wrapper and the block run without hardware (and in CI).
 *
 * `FakePicoscope<TBase>` derives from a real family backend (e.g. `Picoscope4000a`): types, constants, channel and
 * range tables and the conversion functions are the family's own; every call into the vendor driver is replaced by a
 * model of the documented driver behaviour, scripted through the one `fakeDevice()`:
 * - streaming: each `getStreamingLatestValues` delivers the next chunk of `Config::streamingChunks` (0 = no data),
 *   written into the registered buffers at the overview-buffer position, never wrapping within one callback;
 * - rapid block: `runBlock` arms; `isReady` reports completion after `Config::readyAfterPolls` polls (and fires the
 *   block-ready callback once); `getValuesBulk` fills every registered segment buffer and one over-range word per segment;
 * - sample values are `Config::signal(channel, capture, index)`; the default `encodeSample` lets a test decode the
 *   channel, capture and sample index from every value it receives;
 * - a channel never set keeps its power-on state, enabled (as measured on a 4824A); `runStreaming` refuses a rate beyond
 *   `Config::maxStreamingRate` summed over the enabled channels, as the driver does;
 * - `Config::fault` injects a status for any call; all calls are counted and their arguments recorded in `State`.
 * One device is shared by all instances; tests run one after the other and call `fakeDevice().reset(...)` first.
 */
namespace fair::picoscope::test {

/// `channel · 4096 + (capture · 256 + index) mod 4096`: streaming (capture 0) keeps the index mod 4096,
/// rapid block keeps capture mod 16 and index < 256; channels 0..7 stay within [0, 32767]
[[nodiscard]] constexpr std::int16_t encodeSample(std::size_t channel, std::uint64_t capture, std::uint64_t index) { return static_cast<std::int16_t>(channel * 4096U + (capture * 256U + index) % 4096U); }

/// what a real-time fake device delivers after its FIFO overran (`Config::deviceFifoSamples`)
inline constexpr std::int16_t kCorruptSample = std::numeric_limits<std::int16_t>::min();

struct DecodedSample {
    std::size_t   channel;
    std::uint64_t rest; // (capture · 256 + index) mod 4096

    [[nodiscard]] constexpr std::uint64_t capture() const { return rest / 256U; }
    [[nodiscard]] constexpr std::uint64_t indexInCapture() const { return rest % 256U; }
};

[[nodiscard]] constexpr DecodedSample decodeSample(std::int16_t value) { return {.channel = static_cast<std::size_t>(value) / 4096UZ, .rest = static_cast<std::uint64_t>(value) % 4096U}; }

struct FakeDevice {
    struct Config {
        std::size_t                                                                                  openProgressPolls = 1UZ; // `openUnitProgress` calls reporting "in progress" first (the real open takes seconds)
        std::int16_t                                                                                 maxValue          = 32767;
        std::uint32_t                                                                                memorySamples     = 1U << 24; // shared by all segments
        std::vector<std::size_t>                                                                     streamingChunks{1000UZ};      // samples per `getStreamingLatestValues`, cycled
        std::uint64_t                                                                                streamingTotal  = std::numeric_limits<std::uint64_t>::max();
        std::uint32_t                                                                                capturesPerArm  = std::numeric_limits<std::uint32_t>::max(); // captures completed per `runBlock`, clipped to `setNoOfCaptures`
        std::size_t                                                                                  armsAvailable   = std::numeric_limits<std::size_t>::max();   // `runBlock` calls that ever complete
        std::size_t                                                                                  readyAfterPolls = 0UZ;                                       // `isReady` calls after `runBlock` before it reports ready
        std::function<std::int16_t(std::size_t channel, std::uint64_t capture, std::uint64_t index)> signal          = encodeSample;
        std::function<std::uint16_t(std::uint64_t capture, std::uint64_t index)>                     digitalSignal   = [](std::uint64_t capture, std::uint64_t index) { return static_cast<std::uint16_t>(capture * 256U + index); };
        std::function<std::int16_t(std::uint64_t firstSample, std::size_t nSamples)>                 streamingOverRange{}; // over-range bits of one streaming callback
        std::function<std::int16_t(std::uint64_t capture)>                                           captureOverRange{};   // over-range bits of one capture
        std::function<std::uint32_t(std::uint32_t requested, double secondsPerUnit)>                 streamingInterval{};  // actual interval `runStreaming` returns, in the requested unit
        std::function<PICO_STATUS(std::string_view call, std::size_t nthCall)>                       fault{};              // PICO_OK: no fault
        std::chrono::milliseconds                                                                    pollDelay{0};         // `getStreamingLatestValues` spends this long inside the driver (models its latency)
        // real-time device (instead of `streamingChunks`): samples accrue at the streaming rate into a FIFO of this many samples;
        // a backlog beyond it corrupts the stream silently until it restarts (as measured on a 4824A polled too slowly)
        std::uint64_t deviceFifoSamples = 0U;
        double        maxStreamingRate  = 0.0;                                     // S/s summed over the enabled channels that `runStreaming` accepts; 0: no limit
        std::size_t   modelChannels     = std::numeric_limits<std::size_t>::max(); // analog channels of the model; a family's smaller models lack the higher ones
    };

    struct ChannelSetting {
        bool  enabled      = false;
        int   coupling     = -1;
        int   range        = -1;
        float analogOffset = 0.f;
    };

    struct SimpleTrigger {
        static constexpr int kDigitalPort = -2; // `source` of a digital-port trigger

        bool          enabled       = false;
        int           source        = -1;
        std::int16_t  threshold     = 0;
        int           direction     = -1;
        std::uint32_t delay         = 0U;
        std::int16_t  autoTriggerMs = 0;
    };

    struct State {
        bool                                                             open              = false;
        std::size_t                                                      openProgressCalls = 0UZ;
        std::map<int, ChannelSetting>                                    channels;
        std::map<std::pair<int, std::uint32_t>, std::span<std::int16_t>> buffers; // (channel, segment) → registered buffer
        std::optional<SimpleTrigger>                                     trigger;
        bool                                                             digitalPortsEnabled = false;
        std::int16_t                                                     digitalThreshold    = 0;
        // streaming
        bool                                  streaming          = false;
        std::uint32_t                         requestedInterval  = 0U;
        int                                   intervalUnits      = -1;
        std::uint32_t                         overviewSize       = 0U;
        std::uint32_t                         writePosition      = 0U;
        std::uint64_t                         streamed           = 0U; // samples delivered since the device was reset
        std::size_t                           chunkIndex         = 0UZ;
        std::size_t                           streamingCallbacks = 0UZ;
        std::size_t                           streamsWithTrigger = 0UZ; // streams started while a driver trigger was armed
        std::size_t                           callsAfterClose    = 0UZ; // driver calls that found the unit closed: a use after close
        std::uint64_t                         deviceStreamed     = 0U;  // `streamed` when the current stream started
        std::chrono::steady_clock::time_point streamStart{};
        double                                streamRate  = 0.0;   // Hz, from the interval `runStreaming` returned
        bool                                  fifoOverrun = false; // the real-time device lost data: everything delivered since is corrupt
        // rapid block
        std::uint32_t nCaptures                                             = 1U;
        std::uint32_t memorySegments                                        = 1U;
        std::uint32_t timebase                                              = 0U;
        std::int32_t  preSamples                                            = 0;
        std::int32_t  postSamples                                           = 0;
        bool          armed                                                 = false;
        bool          readyNotified                                         = false;
        std::size_t   arms                                                  = 0UZ;
        std::size_t   pollsSinceArm                                         = 0UZ;
        std::uint64_t captureBase                                           = 0U; // global number of the first capture of the current arm
        void (*blockReady)(std::int16_t, PICO_STATUS, void*)                = nullptr;
        void*                                           blockReadyParameter = nullptr;
        std::map<std::string, std::size_t, std::less<>> calls;
    };

    std::mutex mutex;
    Config     config;
    State      state;

    void reset(Config newConfig) {
        std::scoped_lock lock(mutex);
        config = std::move(newConfig);
        state  = {};
    }

    void reset() { reset(Config{}); } // not a default argument: GCC rejects a nested class's default member initialisers there (CWG 1397)

    [[nodiscard]] std::size_t callCount(std::string_view call) {
        std::scoped_lock lock(mutex);
        const auto       it = state.calls.find(call);
        return it == state.calls.end() ? 0UZ : it->second;
    }

    /// counts the call and returns the injected status; requires `mutex`
    [[nodiscard]] PICO_STATUS enter(std::string_view call) {
        auto it = state.calls.find(call);
        if (it == state.calls.end()) {
            it = state.calls.emplace(std::string{call}, 0UZ).first;
        }
        const std::size_t nthCall = it->second++;
        return config.fault ? config.fault(call, nthCall) : PICO_OK;
    }
};

inline FakeDevice& fakeDevice() {
    static FakeDevice device;
    return device;
}

template<PicoscopeImplementationLike TBase>
struct FakePicoscope : TBase {
    using typename TBase::BlockReadyType;
    using typename TBase::ChannelType;
    using typename TBase::CouplingType;
    using typename TBase::RangeType;
    using typename TBase::RatioModeType;
    using typename TBase::StreamingReadyType;
    using typename TBase::ThresholdDirectionType;
    using typename TBase::TimeUnitsType;

    static PICO_STATUS enumerateUnits(std::int16_t* count, std::int8_t* serials, std::int16_t* serialsLength) {
        constexpr std::string_view kSerial = "FAKE/0001";
        *count                             = 1;
        if (serials != nullptr && *serialsLength > static_cast<std::int16_t>(kSerial.size())) {
            std::memcpy(serials, kSerial.data(), kSerial.size());
            serials[kSerial.size()] = 0;
        }
        *serialsLength = static_cast<std::int16_t>(kSerial.size());
        return PICO_OK;
    }

    PICO_STATUS openUnit(const std::string& /*serialNumber*/) {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        if (const PICO_STATUS status = device.enter("openUnit"); status != PICO_OK) {
            return status;
        }
        this->_handle     = 1;
        device.state.open = true;
        return PICO_OK;
    }

    static PICO_STATUS openUnitAsync(std::int16_t* status, const std::string& /*serialNumber*/) {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        if (const PICO_STATUS injected = device.enter("openUnitAsync"); injected != PICO_OK) {
            *status = 0;
            return injected;
        }
        *status = 1;
        return PICO_OK;
    }

    PICO_STATUS openUnitProgress(std::int16_t* progressPercent, std::int16_t* complete) {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        if (const PICO_STATUS status = device.enter("openUnitProgress"); status != PICO_OK) {
            return status;
        }
        if (device.state.openProgressCalls++ < device.config.openProgressPolls) {
            *progressPercent = 50;
            *complete        = 0;
            return PICO_OK;
        }
        this->_handle     = 1;
        *progressPercent  = 100;
        *complete         = 1;
        device.state.open = true;
        return PICO_OK;
    }

    [[nodiscard]] PICO_STATUS closeUnit() const {
        FakeDevice&       device = fakeDevice();
        std::scoped_lock  lock(device.mutex);
        const PICO_STATUS status = device.enter("closeUnit");
        device.state.open        = false;
        device.state.streaming   = false;
        device.state.armed       = false;
        device.state.buffers.clear(); // the owner of the buffers is gone
        return status;
    }

    [[nodiscard]] PICO_STATUS changePowerSource(PICO_STATUS /*powerState*/) const { return call("changePowerSource"); }

    PICO_STATUS getUnitInfo(std::int8_t* string, std::int16_t stringLength, std::int16_t* requiredSize, PICO_INFO info) const {
        if (const PICO_STATUS status = call("getUnitInfo"); status != PICO_OK) {
            return status;
        }
        const std::string_view value = info == PICO_BATCH_AND_SERIAL ? "FAKE/0001" : info == PICO_VARIANT_INFO ? "FAKE" : "1";
        *requiredSize                = static_cast<std::int16_t>(value.size() + 1UZ);
        if (stringLength < *requiredSize) {
            return PICO_INVALID_PARAMETER;
        }
        std::memcpy(string, value.data(), value.size());
        string[value.size()] = 0;
        return PICO_OK;
    }

    PICO_STATUS maximumValue(std::int16_t* value) const {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        *value = device.config.maxValue;
        return device.enter("maximumValue");
    }

    PICO_STATUS memorySegments(std::uint32_t nSegments, std::int32_t* nMaxSamples) const {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        if (const PICO_STATUS status = device.enter("memorySegments"); status != PICO_OK) {
            return status;
        }
        if (nSegments == 0U) {
            return PICO_INVALID_PARAMETER;
        }
        device.state.memorySegments = nSegments;
        *nMaxSamples                = static_cast<std::int32_t>(device.config.memorySamples / nSegments);
        return PICO_OK;
    }

    [[nodiscard]] PICO_STATUS setNoOfCaptures(std::uint32_t nCaptures) const {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        if (const PICO_STATUS status = device.enter("setNoOfCaptures"); status != PICO_OK) {
            return status;
        }
        if (nCaptures == 0U || nCaptures > device.state.memorySegments) {
            return PICO_INVALID_PARAMETER;
        }
        device.state.nCaptures = nCaptures;
        return PICO_OK;
    }

    PICO_STATUS getNoOfCaptures(std::uint32_t* nCaptures) const {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        *nCaptures = completedCaptures(device);
        return device.enter("getNoOfCaptures");
    }

    PICO_STATUS getNoOfProcessedCaptures(std::uint32_t* nProcessedCaptures) const {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        *nProcessedCaptures = completedCaptures(device);
        return device.enter("getNoOfProcessedCaptures");
    }

    [[nodiscard]] PICO_STATUS setChannel(ChannelType channel, std::int16_t enabled, CouplingType coupling, RangeType range, float analogOffset) const {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        if (const PICO_STATUS status = device.enter("setChannel"); status != PICO_OK) {
            return status;
        }
        if (static_cast<std::size_t>(channel) >= device.config.modelChannels) {
            return PICO_INVALID_CHANNEL;
        }
        device.state.channels[static_cast<int>(channel)] = {.enabled = enabled != 0, .coupling = static_cast<int>(coupling), .range = static_cast<int>(range), .analogOffset = analogOffset};
        return PICO_OK;
    }

    PICO_STATUS setDataBuffer(ChannelType channel, std::int16_t* buffer, std::int32_t bufferLength, RatioModeType mode) const { return setDataBuffer(channel, buffer, bufferLength, 0U, mode); }

    PICO_STATUS setDataBuffer(ChannelType channel, std::int16_t* buffer, std::int32_t bufferLength, std::uint32_t segmentIndex, RatioModeType /*mode*/) const {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        if (const PICO_STATUS status = device.enter("setDataBuffer"); status != PICO_OK) {
            return status;
        }
        const auto key = std::pair{static_cast<int>(channel), segmentIndex};
        if (buffer == nullptr || bufferLength <= 0) {
            device.state.buffers.erase(key);
        } else {
            device.state.buffers[key] = std::span(buffer, static_cast<std::size_t>(bufferLength));
        }
        return PICO_OK;
    }

    [[nodiscard]] PICO_STATUS setSimpleTrigger(std::int16_t enable, ChannelType source, std::int16_t threshold, ThresholdDirectionType direction, std::uint32_t delay, std::int16_t autoTriggerMs) const {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        if (const PICO_STATUS status = device.enter("setSimpleTrigger"); status != PICO_OK) {
            return status;
        }
        device.state.trigger = FakeDevice::SimpleTrigger{.enabled = enable != 0, .source = static_cast<int>(source), .threshold = threshold, .direction = static_cast<int>(direction), .delay = delay, .autoTriggerMs = autoTriggerMs};
        return PICO_OK;
    }

    [[nodiscard]] PICO_STATUS setDigitalPorts(std::int16_t enabled, std::int16_t digitalPortThreshold) const {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        device.state.digitalPortsEnabled = enabled != 0;
        device.state.digitalThreshold    = digitalPortThreshold;
        return device.enter("setDigitalPorts");
    }

    [[nodiscard]] PICO_STATUS setTriggerDigitalPort(unsigned int /*pinNumber*/, TriggerDirection /*direction*/) const {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        if (const PICO_STATUS status = device.enter("setTriggerDigitalPort"); status != PICO_OK) {
            return status;
        }
        device.state.trigger = FakeDevice::SimpleTrigger{.enabled = true, .source = FakeDevice::SimpleTrigger::kDigitalPort}; // cleared by a disabled simple trigger
        return PICO_OK;
    }

    [[nodiscard]] PICO_STATUS driverStop() const {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        device.state.streaming = false;
        device.state.armed     = false;
        return device.enter("driverStop");
    }

    PICO_STATUS runStreaming(std::uint32_t* sampleInterval, TimeUnitsType timeUnits, std::uint32_t /*maxPreTriggerSamples*/, std::uint32_t /*maxPostTriggerSamples*/, std::int16_t /*autoStop*/, std::uint32_t /*downSampleRatio*/, RatioModeType /*downSampleRatioMode*/, std::uint32_t overviewBufferSize) const {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        if (const PICO_STATUS status = device.enter("runStreaming"); status != PICO_OK) {
            return status;
        }
        device.state.requestedInterval = *sampleInterval;
        device.state.intervalUnits     = static_cast<int>(timeUnits);
        if (device.config.streamingInterval) {
            *sampleInterval = device.config.streamingInterval(*sampleInterval, secondsPerUnit(timeUnits));
        }
        const double rate            = 1.0 / (static_cast<double>(*sampleInterval) * secondsPerUnit(timeUnits));
        const auto   enabledChannels = std::ranges::count_if(std::views::iota(0, static_cast<int>(TBase::kNAnalogChannels)), [&device](int channel) { return enabledOnDevice(device, channel); });
        if (device.config.maxStreamingRate > 0.0 && rate * static_cast<double>(enabledChannels) > device.config.maxStreamingRate) {
            return PICO_INVALID_SAMPLE_INTERVAL;
        }
        device.state.overviewSize   = overviewBufferSize;
        device.state.writePosition  = 0U;
        device.state.streaming      = true;
        device.state.streamStart    = std::chrono::steady_clock::now();
        device.state.streamRate     = rate;
        device.state.fifoOverrun    = false;
        device.state.deviceStreamed = device.state.streamed;
        device.state.streamsWithTrigger += device.state.trigger && device.state.trigger->enabled ? 1UZ : 0UZ;
        return PICO_OK;
    }

    PICO_STATUS getStreamingLatestValues(StreamingReadyType ready, void* parameter) const {
        FakeDevice&               device = fakeDevice();
        std::unique_lock          lock(device.mutex);
        FakeDevice::State&        state  = device.state;
        const FakeDevice::Config& config = device.config;
        if (const PICO_STATUS status = device.enter("getStreamingLatestValues"); status != PICO_OK) {
            return status;
        }
        if (config.pollDelay.count() > 0) {
            const std::chrono::milliseconds delay = config.pollDelay;
            lock.unlock();
            std::this_thread::sleep_for(delay);
            lock.lock();
        }
        if (!state.open) {
            ++state.callsAfterClose;
            return PICO_INVALID_HANDLE;
        }
        if (!state.streaming || state.overviewSize == 0U) {
            return PICO_NOT_USED_IN_THIS_CAPTURE_MODE;
        }
        std::size_t nSamples = config.streamingChunks.empty() ? 0UZ : config.streamingChunks[state.chunkIndex++ % config.streamingChunks.size()];
        if (config.deviceFifoSamples > 0U) { // what the device acquired since the stream started and nobody fetched yet
            const auto acquired = state.deviceStreamed + static_cast<std::uint64_t>(std::chrono::duration<double>(std::chrono::steady_clock::now() - state.streamStart).count() * state.streamRate);
            const auto backlog  = acquired - std::min(acquired, state.streamed);
            state.fifoOverrun   = state.fifoOverrun || backlog > config.deviceFifoSamples;
            nSamples            = static_cast<std::size_t>(backlog);
        }
        nSamples = static_cast<std::size_t>(std::min<std::uint64_t>(nSamples, config.streamingTotal - std::min(config.streamingTotal, state.streamed)));
        if (state.writePosition >= state.overviewSize) {
            state.writePosition = 0U;
        }
        nSamples = std::min<std::size_t>(nSamples, state.overviewSize - state.writePosition);
        if (nSamples == 0UZ) {
            return PICO_OK;
        }
        for (const auto& [key, buffer] : state.buffers) {
            if (key.second != 0U || buffer.size() < state.writePosition + nSamples) {
                continue;
            }
            for (std::size_t i = 0UZ; i < nSamples; ++i) {
                buffer[state.writePosition + i] = state.fifoOverrun ? kCorruptSample : sampleValue(device, key.first, 0U, state.streamed + i);
            }
        }
        const std::int16_t  overRange  = config.streamingOverRange ? config.streamingOverRange(state.streamed, nSamples) : std::int16_t{0};
        const std::uint32_t startIndex = state.writePosition;
        state.writePosition += static_cast<std::uint32_t>(nSamples);
        state.streamed += nSamples;
        ++state.streamingCallbacks;
        lock.unlock(); // the callback runs the wrapper's and the block's code
        ready(this->_handle, static_cast<typename TBase::NSamplesType>(nSamples), startIndex, overRange, 0U, 0, 0, parameter);
        return PICO_OK;
    }

    PICO_STATUS runBlock(std::int32_t noOfPreTriggerSamples, std::int32_t noOfPostTriggerSamples, std::uint32_t timebase, std::int32_t* timeIndisposed, std::uint32_t /*segmentIndex*/, BlockReadyType ready, void* parameter) const {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        if (const PICO_STATUS status = device.enter("runBlock"); status != PICO_OK) {
            return status;
        }
        const auto enabledChannels = std::ranges::count_if(std::views::iota(0, static_cast<int>(TBase::kNAnalogChannels)), [&device](int channel) { return enabledOnDevice(device, channel); });
        if (static_cast<std::uint64_t>(noOfPreTriggerSamples + noOfPostTriggerSamples) * static_cast<std::uint64_t>(enabledChannels) > device.config.memorySamples / device.state.memorySegments) {
            return PICO_TOO_MANY_SAMPLES; // the enabled channels share a segment's memory (measured on a 4824A: exactly nMaxSamples / enabled)
        }
        FakeDevice::State& state  = device.state;
        state.preSamples          = noOfPreTriggerSamples;
        state.postSamples         = noOfPostTriggerSamples;
        state.timebase            = timebase;
        state.armed               = true;
        state.readyNotified       = false;
        state.pollsSinceArm       = 0UZ;
        state.captureBase         = static_cast<std::uint64_t>(state.arms) * state.nCaptures;
        state.blockReady          = ready;
        state.blockReadyParameter = parameter;
        ++state.arms;
        if (timeIndisposed != nullptr) {
            *timeIndisposed = 0;
        }
        return PICO_OK;
    }

    PICO_STATUS isReady(std::int16_t* ready) const {
        FakeDevice&      device = fakeDevice();
        std::unique_lock lock(device.mutex);
        if (const PICO_STATUS status = device.enter("isReady"); status != PICO_OK) {
            return status;
        }
        FakeDevice::State& state     = device.state;
        const bool         completed = state.armed && state.arms <= device.config.armsAvailable && completedCaptures(device) == state.nCaptures && state.pollsSinceArm++ >= device.config.readyAfterPolls;
        *ready                       = completed ? 1 : 0;
        if (!completed || state.readyNotified || state.blockReady == nullptr) {
            return PICO_OK;
        }
        state.readyNotified       = true;
        auto* const notify        = state.blockReady;
        void* const notifyContext = state.blockReadyParameter;
        lock.unlock();
        notify(this->_handle, PICO_OK, notifyContext);
        return PICO_OK;
    }

    PICO_STATUS getValuesBulk(std::uint32_t* noOfSamples, std::uint32_t fromSegmentIndex, std::uint32_t toSegmentIndex, std::uint32_t /*downSampleRatio*/, RatioModeType /*downSampleRatioMode*/, std::int16_t* overflow) const {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        if (const PICO_STATUS status = device.enter("getValuesBulk"); status != PICO_OK) {
            return status;
        }
        FakeDevice::State& state = device.state;
        if (fromSegmentIndex > toSegmentIndex || toSegmentIndex >= state.nCaptures) {
            return PICO_SEGMENT_OUT_OF_RANGE;
        }
        const auto nSamples = std::min<std::uint32_t>(*noOfSamples, static_cast<std::uint32_t>(state.preSamples + state.postSamples));
        for (std::uint32_t segment = fromSegmentIndex; segment <= toSegmentIndex; ++segment) {
            const std::uint64_t capture = state.captureBase + segment;
            for (const auto& [key, buffer] : state.buffers) {
                if (key.second != segment) {
                    continue;
                }
                for (std::size_t i = 0UZ; i < std::min<std::size_t>(nSamples, buffer.size()); ++i) {
                    buffer[i] = sampleValue(device, key.first, capture, i);
                }
            }
            overflow[segment - fromSegmentIndex] = device.config.captureOverRange ? device.config.captureOverRange(capture) : std::int16_t{0}; // one word per segment, as documented
        }
        *noOfSamples = nSamples;
        state.armed  = false; // fetching the values ends the acquisition
        return PICO_OK;
    }

private:
    static double secondsPerUnit(TimeUnitsType units) {
        constexpr std::array<std::pair<TimeUnits, double>, 6> kSeconds{{{TimeUnits::fs, 1e-15}, {TimeUnits::ps, 1e-12}, {TimeUnits::ns, 1e-9}, {TimeUnits::us, 1e-6}, {TimeUnits::ms, 1e-3}, {TimeUnits::s, 1.0}}};
        const auto                                            it = std::ranges::find_if(kSeconds, [units](const auto& unit) { return TBase::convertTimeUnits(unit.first) == units; });
        return it == kSeconds.end() ? 1e-9 : it->second;
    }

    static PICO_STATUS call(std::string_view name) {
        FakeDevice&      device = fakeDevice();
        std::scoped_lock lock(device.mutex);
        return device.enter(name);
    }

    /// captures completed by the current arm; requires `device.mutex`
    static std::uint32_t completedCaptures(const FakeDevice& device) {
        if (device.state.arms == 0UZ || device.state.arms > device.config.armsAvailable) {
            return 0U;
        }
        return std::min(device.config.capturesPerArm, device.state.nCaptures);
    }

    /// a channel never set keeps its power-on state: enabled, if the model has it; requires `device.mutex`
    static bool enabledOnDevice(const FakeDevice& device, int channel) {
        const auto it = device.state.channels.find(channel);
        return it == device.state.channels.end() ? static_cast<std::size_t>(channel) < device.config.modelChannels : it->second.enabled;
    }

    /// value of a channel's sample, or the low/high byte of the digital ports; requires `device.mutex`
    static std::int16_t sampleValue(const FakeDevice& device, int channel, std::uint64_t capture, std::uint64_t index) {
        if constexpr (TBase::kNDigitalChannels > 0UZ) {
            const int port = channel - static_cast<int>(TBase::kDigiPort0);
            if (port == 0 || port == 1) {
                const std::uint16_t word = device.config.digitalSignal(capture, index);
                return static_cast<std::int16_t>(port == 0 ? (word & 0xFFU) : (word >> 8U));
            }
        }
        if (!enabledOnDevice(device, channel)) {
            return 0;
        }
        return device.config.signal(static_cast<std::size_t>(channel), capture, index);
    }
};

/// polls `condition` every millisecond until it holds or `timeout` expires (state owned by the scheduler's threads)
template<typename TCondition>
[[nodiscard]] bool awaitCondition(std::chrono::milliseconds timeout, TCondition condition) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return condition();
}

} // namespace fair::picoscope::test

#endif // FAIR_PICOSCOPE_TEST_FAKE_PICOSCOPE_HPP
