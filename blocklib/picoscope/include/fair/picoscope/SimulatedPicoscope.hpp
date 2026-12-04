#ifndef FAIR_PICOSCOPE_SIMULATEDPICOSCOPE_HPP
#define FAIR_PICOSCOPE_SIMULATEDPICOSCOPE_HPP

#include <fair/picoscope/Picoscope3000a.hpp>
#include <fair/picoscope/Picoscope4000a.hpp>
#include <fair/picoscope/Picoscope5000a.hpp>
#include <fair/picoscope/Picoscope6000.hpp>
#include <fair/picoscope/PicoscopeAPI.hpp>

#include <gnuradio-4.0/meta/utils.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <numbers>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace fair::picoscope {

inline constexpr std::string_view kSimulatedSerial = "SIM/0001"; // the device an empty serial opens

/// the simulated bench, in V at `t` seconds: the generator on the first and last channel (without a generator: a 1 V, 1 ms
/// pulse each second, on the second channel's rising zero crossing), then in channel order sine and cosine 1 V @ 1 Hz, a
/// quadrature square pair ±1 V @ 10 Hz (the second 90° behind) and sine and cosine 1 V @ 1 kHz
[[nodiscard]] inline double benchVolts(std::size_t channel, std::size_t nChannels, double t) {
    constexpr double kTwoPi     = 2.0 * std::numbers::pi;
    constexpr double kPulseSecs = 1e-3;
    const auto       phase      = [](double cycles) { return cycles - std::floor(cycles); }; // in [0, 1)
    if (channel == 0UZ || channel + 1UZ == nChannels) {
        return phase(t) < kPulseSecs ? 1.0 : 0.0;
    }
    switch (channel) {
    case 1UZ: return std::sin(kTwoPi * t);
    case 2UZ: return std::cos(kTwoPi * t);
    case 3UZ: return phase(10.0 * t) < 0.5 ? 1.0 : -1.0;
    case 4UZ: return phase(10.0 * t - 0.25) < 0.5 ? 1.0 : -1.0;
    case 5UZ: return std::sin(kTwoPi * 1e3 * t);
    case 6UZ: return std::cos(kTwoPi * 1e3 * t);
    default: return 0.0;
    }
}

/// a simulated signal generator's setting, as the driver calls left it
struct SimulatedGenerator {
    static constexpr double       kDacHz           = 80e6; // the arbitrary waveform's phase accumulator clock (4000A)
    static constexpr std::int16_t kArbitraryMin    = -32768;
    static constexpr std::int16_t kArbitraryMax    = 32767;
    static constexpr std::size_t  kArbitraryMinLen = 10UZ;
    static constexpr std::size_t  kArbitraryMaxLen = 16384UZ;
    static constexpr auto         kUploadDuration  = std::chrono::milliseconds(2);

    bool                      on          = false;
    SignalType                type        = SignalType::DcVoltage;
    double                    frequency   = 0.0; // Hz: periods per second (an arbitrary buffer: repetitions per second)
    double                    offsetVolts = 0.0;
    double                    pkToPkVolts = 0.0;
    std::vector<std::int16_t> arbitrary;
    std::uint32_t             shots   = 0U; // periods per software trigger; 0: continuous
    SigGenTrigger             trigger = SigGenTrigger::None;
    std::vector<double>       triggers; // software triggers [s since the device's epoch]
};

/// the generator's output in V at `t` seconds: continuous, or `shots` periods after each software trigger; before the first burst it
/// holds the waveform's first value, after a burst its last one, and the square and triangle start as on a 4824A (measured)
[[nodiscard]] inline double generatorVolts(const SimulatedGenerator& generator, double t) {
    const auto unitAt = [&generator](double phase) { // −1 … 1 at phase ∈ [0, 1]
        using enum SignalType;
        switch (generator.type) {
        case Sine: return std::sin(2.0 * std::numbers::pi * phase);
        case Square: return phase >= 0.25 && phase < 0.75 ? 1.0 : -1.0;
        case Triangle: {
            if (phase < 0.25) {
                return 4.0 * phase;
            }
            return phase < 0.75 ? 2.0 - 4.0 * phase : 4.0 * phase - 4.0;
        }
        case RampUp: return 2.0 * phase - 1.0;
        case RampDown: return 1.0 - 2.0 * phase;
        case Sinc: return phase == 0.5 ? 1.0 : std::sin(10.0 * std::numbers::pi * (phase - 0.5)) / (10.0 * std::numbers::pi * (phase - 0.5));
        case Gaussian: return 2.0 * std::exp(-std::pow(6.0 * (phase - 0.5), 2.0)) - 1.0;
        case HalfSine: return 2.0 * std::sin(std::numbers::pi * phase) - 1.0;
        case Arbitrary: {
            if (generator.arbitrary.empty()) {
                return 0.0;
            }
            const auto sample = generator.arbitrary[std::min(generator.arbitrary.size() - 1UZ, static_cast<std::size_t>(phase * static_cast<double>(generator.arbitrary.size())))];
            return 2.0 * (static_cast<double>(sample) - SimulatedGenerator::kArbitraryMin) / (SimulatedGenerator::kArbitraryMax - SimulatedGenerator::kArbitraryMin) - 1.0;
        }
        case DcVoltage:
        default: return 0.0;
        }
    };
    double phase = generator.frequency * t;
    if (generator.trigger == SigGenTrigger::Software) {
        const auto burst = std::ranges::find_if(generator.triggers | std::views::reverse, [t](double trigger) { return trigger <= t; });
        if (burst == (generator.triggers | std::views::reverse).end()) {
            return generator.offsetVolts + generator.pkToPkVolts / 2.0 * unitAt(0.0);
        }
        phase = (t - *burst) * generator.frequency;
        if (generator.shots > 0U && phase >= static_cast<double>(generator.shots)) {
            return generator.offsetVolts + generator.pkToPkVolts / 2.0 * unitAt(std::nextafter(1.0, 0.0));
        }
    }
    return generator.offsetVolts + generator.pkToPkVolts / 2.0 * unitAt(phase - std::floor(phase));
}

/// `channel · 4096 + (capture · 256 + index) mod 4096`: streaming (capture 0) keeps the index mod 4096,
/// rapid block keeps capture mod 16 and index < 256; channels 0..7 stay within [0, 32767]
[[nodiscard]] constexpr std::int16_t encodeSample(std::size_t channel, std::uint64_t capture, std::uint64_t index) { return static_cast<std::int16_t>(channel * 4096U + (capture * 256U + index) % 4096U); }

/// what a real-time simulated device delivers after its FIFO overran (`Config::deviceFifoSamples`)
inline constexpr std::int16_t kCorruptSample = std::numeric_limits<std::int16_t>::min();

struct DecodedSample {
    std::size_t   channel;
    std::uint64_t rest; // (capture · 256 + index) mod 4096

    [[nodiscard]] constexpr std::uint64_t capture() const { return rest / 256U; }
    [[nodiscard]] constexpr std::uint64_t indexInCapture() const { return rest % 256U; }
};

[[nodiscard]] constexpr DecodedSample decodeSample(std::int16_t value) { return {.channel = static_cast<std::size_t>(value) / 4096UZ, .rest = static_cast<std::uint64_t>(value) % 4096U}; }

struct SimulatedDevice {
    struct Config {
        std::size_t                                                                                  openProgressPolls = 1UZ; // `openUnitProgress` calls reporting "in progress" first (the real open takes seconds)
        std::int16_t                                                                                 maxValue          = 32767;
        std::uint32_t                                                                                memorySamples     = 1U << 24; // shared by all segments
        std::vector<std::size_t>                                                                     streamingChunks{1000UZ};      // samples per `getStreamingLatestValues`, cycled
        std::uint64_t                                                                                streamingTotal    = std::numeric_limits<std::uint64_t>::max();
        std::uint32_t                                                                                capturesPerArm    = std::numeric_limits<std::uint32_t>::max(); // captures completed per `runBlock`, clipped to `setNoOfCaptures`
        std::size_t                                                                                  armsAvailable     = std::numeric_limits<std::size_t>::max();   // `runBlock` calls that ever complete
        std::size_t                                                                                  readyAfterPolls   = 0UZ;                                       // `isReady` calls after `runBlock` before it reports ready
        bool                                                                                         lateReadyCallback = false;                                     // an arm's block-ready callback comes with the next `runBlock`, after its captures were fetched (the driver's thread lags)
        std::function<std::int16_t(std::size_t channel, std::uint64_t capture, std::uint64_t index)> signal            = encodeSample;                              // scripted mode: `encodeSample` lets a test decode channel, capture and index
        std::function<std::uint16_t(std::uint64_t capture, std::uint64_t index)>                     digitalSignal     = [](std::uint64_t capture, std::uint64_t index) { return static_cast<std::uint16_t>(capture * 256U + index); };
        std::function<std::int16_t(std::uint64_t firstSample, std::size_t nSamples)>                 streamingOverRange{}; // over-range bits of one streaming callback
        std::function<std::int16_t(std::uint64_t capture)>                                           captureOverRange{};   // over-range bits of one capture
        std::function<std::uint32_t(std::uint32_t requested, double secondsPerUnit)>                 streamingInterval{};  // actual interval `runStreaming` returns, in the requested unit
        std::function<PICO_STATUS(std::string_view call, std::size_t nthCall)>                       fault{};              // the status any call returns instead of acting; PICO_OK: no fault
        std::chrono::milliseconds                                                                    pollDelay{0};         // `getStreamingLatestValues` spends this long inside the driver (models its latency)
        // real-time device (instead of `streamingChunks`): samples accrue at the streaming rate into a FIFO of this many samples;
        // a backlog beyond it corrupts the stream silently until it restarts (as measured on a 4824A polled too slowly)
        std::uint64_t                                   deviceFifoSamples = 0U;
        std::function<double(double secondsSinceStart)> deliveryLag{};                                                // real-time device: how long the newest samples are held back [s] (a USB or host stall), by the time since the stream started
        double                                          maxStreamingRate   = 0.0;                                     // S/s summed over the enabled channels that `runStreaming` accepts; 0: no limit
        std::size_t                                     modelChannels      = std::numeric_limits<std::size_t>::max(); // analog channels of the model; a family's smaller models lack the higher ones
        std::size_t                                     usbPoweredChannels = std::numeric_limits<std::size_t>::max(); // analog channels a 4-channel unit powers from USB alone; the higher ones refuse any setting (a 5444B: A, B)
        bool                                            digitalPorts       = true;                                    // a mixed-signal model: its variant reads "Simulated MSO"; without, its digital-port calls are refused (a 5444B's driver throws)
        bool                                            powerSupplyMissing = false;                                   // the open completes with `PICO_POWER_SUPPLY_NOT_CONNECTED`, `complete` already 1 (a 5444B on USB power, measured)
        bool                                            bench              = false;                                   // `benchVolts` in real time at the channel's range and offset instead of the script (a device created on first use); rapid block triggers on the bench signal with the simple trigger, else right after the pre-trigger samples
    };

    struct ChannelSetting {
        bool               enabled = false;
        std::optional<int> coupling{};
        std::optional<int> range{};
        float              analogOffset = 0.f;
    };

    struct SimpleTrigger {
        static constexpr int kDigitalPort = -2; // `source` of a digital-port trigger

        bool               enabled = false;
        std::optional<int> source{};
        std::int16_t       threshold = 0;
        std::optional<int> direction{};
        std::uint32_t      delay         = 0U;
        std::int16_t       autoTriggerMs = 0;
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
        bool                                  streaming             = false;
        std::uint32_t                         requestedInterval     = 0U;
        std::uint32_t                         overviewSize          = 0U;
        std::uint32_t                         writePosition         = 0U;
        std::uint64_t                         streamed              = 0U; // samples delivered since the device was reset
        std::size_t                           chunkIndex            = 0UZ;
        std::size_t                           streamsWithTrigger    = 0UZ;                              // streams started while a driver trigger was armed
        std::size_t                           callsAfterClose       = 0UZ;                              // driver calls that found the unit closed: a use after close
        std::uint64_t                         streamedAtStreamStart = 0U;                               // `streamed` when the current stream started
        std::chrono::steady_clock::time_point epoch                 = std::chrono::steady_clock::now(); // t = 0 of the bench signals
        SimulatedGenerator                    generator;
        std::size_t                           overlappingCalls = 0UZ; // driver calls made while another was in flight (refused: `PICO_DRIVER_FUNCTION`)
        std::chrono::steady_clock::time_point streamStart{};
        double                                streamRate  = 0.0;   // Hz, from the interval `runStreaming` returned
        bool                                  fifoOverrun = false; // the real-time device lost data: everything delivered since is corrupt
        // rapid block
        std::uint32_t       nCaptures         = 1U;
        std::uint32_t       memorySegments    = 1U;
        std::uint32_t       timebase          = 0U;
        std::int32_t        preSamples        = 0;
        std::int32_t        postSamples       = 0;
        bool                armed             = false;
        bool                readyNotified     = false;
        std::size_t         arms              = 0UZ;
        std::size_t         pollsSinceArm     = 0UZ;
        std::uint64_t       firstCaptureOfArm = 0U;  // global number of the first capture of the current arm
        double              benchInterval     = 0.0; // bench: the rapid-block sampling interval [s]
        std::vector<double> captureTriggers;         // bench: trigger time of each capture of the current arm [s since `epoch`]
        void (*blockReady)(std::int16_t, PICO_STATUS, void*)                    = nullptr;
        void* blockReadyParameter                                               = nullptr;
        void (*lateBlockReady)(std::int16_t, PICO_STATUS, void*)                = nullptr; // `Config::lateReadyCallback`: the previous arm's, not called yet
        void*                                           lateBlockReadyParameter = nullptr;
        std::map<std::string, std::size_t, std::less<>> calls; // every driver call, counted by name
    };

    std::mutex       mutex;
    std::string      serial;
    Config           config;
    State            state;
    std::atomic<int> callsInFlight{0}; // the driver accepts one call at a time and refuses another with `PICO_DRIVER_FUNCTION`

    PICO_STATUS refuseOverlap() {
        std::scoped_lock lock(mutex);
        ++state.overlappingCalls;
        return PICO_DRIVER_FUNCTION;
    }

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
    [[nodiscard]] PICO_STATUS recordCall(std::string_view call) {
        auto it = state.calls.find(call);
        if (it == state.calls.end()) {
            it = state.calls.emplace(std::string{call}, 0UZ).first;
        }
        const std::size_t nthCall = it->second++;
        return config.fault ? config.fault(call, nthCall) : PICO_OK;
    }
};

namespace detail {
/// the simulated devices by serial, kept as `UnitRegistry` keeps the units
struct SimulatedDevices {
    static std::mutex& mutex() {
        static auto* devicesMutex = new std::mutex; // intentionally leaked: outlives every device
        return *devicesMutex;
    }
    static std::map<std::string, SimulatedDevice, std::less<>>& devices() {              // node-stable
        static auto* bySerial = new std::map<std::string, SimulatedDevice, std::less<>>; // intentionally leaked: a device outlives its handles, as hardware does
        return *bySerial;
    }

    /// the device with `serial`, created in bench mode on first use; requires `mutex()`
    static SimulatedDevice& findOrCreate(std::string_view serial) {
        auto [it, created] = devices().try_emplace(std::string(serial));
        if (created) {
            it->second.serial                   = serial;
            it->second.config.bench             = true;
            it->second.config.deviceFifoSamples = it->second.config.memorySamples;
        }
        return it->second;
    }
};
} // namespace detail

/// the simulated device with `serial`, created in bench mode on first use
inline SimulatedDevice& simulatedDevice(std::string_view serial = kSimulatedSerial) {
    std::lock_guard lock(detail::SimulatedDevices::mutex());
    return detail::SimulatedDevices::findOrCreate(serial);
}

/// a serial no simulated device has yet; creates that device (bench mode)
inline std::string unusedSimulatedSerial() {
    std::lock_guard lock(detail::SimulatedDevices::mutex());
    for (std::size_t n = 1UZ;; ++n) {
        if (std::string serial = std::format("SIM/{:04}", n); !detail::SimulatedDevices::devices().contains(serial)) {
            std::ignore = detail::SimulatedDevices::findOrCreate(serial);
            return serial;
        }
    }
}

/// A simulated PicoScope driver: `Picoscope<T, Simulated4000a>` (and the other families) runs without hardware, in CI and in flow graphs.
/// It derives from a real family backend, so types, constants, channel and range tables and conversions are the family's own, and replaces
/// every vendor-driver call by a model of the documented and measured driver behaviour on the `SimulatedDevice` of the requested serial
/// (`simulatedDevice(serial)`, created in bench mode on first use). A device outlives its handles, as hardware does.
template<PicoscopeImplementationLike TBase>
struct SimulatedPicoscope : TBase {
    using typename TBase::BlockReadyType;
    using typename TBase::ChannelType;
    using typename TBase::CouplingType;
    using typename TBase::RangeType;
    using typename TBase::RatioModeType;
    using typename TBase::StreamingReadyType;
    using typename TBase::ThresholdDirectionType;
    using typename TBase::TimeUnitsType;

    /// calls into this family's library while another one, on any of its devices, was in it: the block keeps the driver's one-call
    /// rule per library, as far as known the rule's scope (a refused call costs a retry pause)
    static std::atomic<std::size_t>& libraryOverlaps() {
        static std::atomic<std::size_t> overlaps{0UZ};
        return overlaps;
    }

    static std::atomic<std::size_t>& libraryCallsInFlight() {
        static std::atomic<std::size_t> inFlight{0UZ};
        return inFlight;
    }

    static PICO_STATUS enumerateUnits(std::int16_t* count, std::int8_t* serials, std::int16_t* serialsLength) {
        std::lock_guard lock(detail::SimulatedDevices::mutex());
        std::ignore         = detail::SimulatedDevices::findOrCreate(kSimulatedSerial);
        const auto& devices = detail::SimulatedDevices::devices();
        std::string list; // comma-separated, as the driver lists them
        for (const auto& serial : devices | std::views::keys) {
            list += list.empty() ? serial : "," + serial;
        }
        *count = static_cast<std::int16_t>(devices.size());
        if (serials != nullptr && *serialsLength > static_cast<std::int16_t>(list.size())) {
            std::memcpy(serials, list.data(), list.size());
            serials[list.size()] = 0;
        }
        *serialsLength = static_cast<std::int16_t>(list.size());
        return PICO_OK;
    }

    PICO_STATUS openUnit(const std::string& serialNumber) {
        _openSerial = serialNumber.empty() ? std::string(kSimulatedSerial) : serialNumber;
        return onDevice("openUnit", [this](SimulatedDevice& device) -> PICO_STATUS {
            if (device.state.open) {
                return PICO_NOT_FOUND; // a unit in use is not found again (4824A, measured)
            }
            _device           = &device;
            this->_handle     = 1;
            device.state.open = true;
            return PICO_OK;
        });
    }

    PICO_STATUS openUnitAsync(std::int16_t* status, const std::string& serialNumber) {
        _openSerial = serialNumber.empty() ? std::string(kSimulatedSerial) : serialNumber;
        *status     = 0;
        return onDevice("openUnitAsync", [status](SimulatedDevice& device) -> PICO_STATUS {
            if (device.state.open) {
                return PICO_NOT_FOUND; // a unit in use is not found again (4824A, measured)
            }
            *status = 1;
            return PICO_OK;
        });
    }

    PICO_STATUS openUnitProgress(std::int16_t* progressPercent, std::int16_t* complete) {
        return onDevice("openUnitProgress", [this, progressPercent, complete](SimulatedDevice& device) -> PICO_STATUS {
            if (device.state.openProgressCalls++ < device.config.openProgressPolls) {
                *progressPercent = 50;
                *complete        = 0;
                return PICO_OK;
            }
            _device           = &device;
            this->_handle     = 1;
            *progressPercent  = 100;
            *complete         = 1;
            device.state.open = true;
            return device.config.powerSupplyMissing ? PICO_POWER_SUPPLY_NOT_CONNECTED : PICO_OK;
        });
    }

    [[nodiscard]] PICO_STATUS setSigGenBuiltIn(std::int32_t offsetMicroVolts, std::uint32_t pkToPkMicroVolts, SignalType type, double frequency, std::uint32_t shots, SigGenTrigger trigger) const {
        if (type == SignalType::Arbitrary) {
            return PICO_INVALID_PARAMETER;
        }
        return setGenerator("setSigGenBuiltIn", {.on = true, .type = type, .frequency = frequency, .offsetVolts = offsetMicroVolts * 1e-6, .pkToPkVolts = pkToPkMicroVolts * 1e-6, .arbitrary = {}, .shots = shots, .trigger = trigger, .triggers = {}});
    }

    [[nodiscard]] PICO_STATUS setSigGenArbitrary(std::int32_t offsetMicroVolts, std::uint32_t pkToPkMicroVolts, std::uint32_t deltaPhase, std::span<std::int16_t> waveform, std::uint32_t shots, SigGenTrigger trigger) const {
        if (waveform.size() < SimulatedGenerator::kArbitraryMinLen || waveform.size() > SimulatedGenerator::kArbitraryMaxLen) {
            return PICO_SIGGEN_WAVEFORM_SETUP_FAILED;
        }
        const double frequency = static_cast<double>(deltaPhase) * SimulatedGenerator::kDacHz / (kPhaseSpan * static_cast<double>(waveform.size())); // inverse of `sigGenFrequencyToPhase`
        return setGenerator("setSigGenArbitrary", {.on = true, .type = SignalType::Arbitrary, .frequency = frequency, .offsetVolts = offsetMicroVolts * 1e-6, .pkToPkVolts = pkToPkMicroVolts * 1e-6, .arbitrary = {waveform.begin(), waveform.end()}, .shots = shots, .trigger = trigger, .triggers = {}});
    }

    [[nodiscard]] PICO_STATUS sigGenFrequencyToPhase(double frequency, std::uint32_t bufferLength, std::uint32_t* phase) const {
        return onDevice("sigGenFrequencyToPhase", [&](SimulatedDevice&) -> PICO_STATUS {
            *phase = static_cast<std::uint32_t>(std::llround(frequency * static_cast<double>(bufferLength) * kPhaseSpan / SimulatedGenerator::kDacHz));
            return PICO_OK;
        });
    }

    [[nodiscard]] PICO_STATUS sigGenArbitraryMinMaxValues(std::int16_t* minValue, std::int16_t* maxValue, std::uint32_t* minLength, std::uint32_t* maxLength) const {
        return onDevice("sigGenArbitraryMinMaxValues", [&](SimulatedDevice&) -> PICO_STATUS {
            *minValue  = SimulatedGenerator::kArbitraryMin;
            *maxValue  = SimulatedGenerator::kArbitraryMax;
            *minLength = static_cast<std::uint32_t>(SimulatedGenerator::kArbitraryMinLen);
            *maxLength = static_cast<std::uint32_t>(SimulatedGenerator::kArbitraryMaxLen);
            return PICO_OK;
        });
    }

    [[nodiscard]] PICO_STATUS sigGenSoftwareControl(std::int16_t /*state*/) const {
        return onDevice("sigGenSoftwareControl", [](SimulatedDevice& device) -> PICO_STATUS {
            device.state.generator.triggers.push_back(secondsSinceEpoch(device.state));
            return PICO_OK;
        });
    }

    [[nodiscard]] PICO_STATUS closeUnit() const {
        return onDevice("closeUnit", [](SimulatedDevice& device) -> PICO_STATUS {
            device.state.open      = false;
            device.state.streaming = false;
            device.state.armed     = false;
            device.state.buffers.clear(); // the owner of the buffers is gone
            return PICO_OK;
        });
    }

    [[nodiscard]] PICO_STATUS changePowerSource(PICO_STATUS /*powerState*/) const {
        return onDevice("changePowerSource", [](SimulatedDevice&) -> PICO_STATUS { return PICO_OK; });
    }

    PICO_STATUS getUnitInfo(std::int8_t* string, std::int16_t stringLength, std::int16_t* requiredSize, PICO_INFO info) const {
        return onDevice("getUnitInfo", [&](SimulatedDevice& device) -> PICO_STATUS {
            const std::string_view value = [&device, info]() -> std::string_view {
                switch (info) {
                case PICO_BATCH_AND_SERIAL: return device.serial;
                case PICO_VARIANT_INFO: return device.config.digitalPorts ? "Simulated MSO" : "Simulated";
                default: return "1";
                }
            }();
            *requiredSize = static_cast<std::int16_t>(value.size() + 1UZ);
            if (stringLength < *requiredSize) {
                return PICO_INVALID_PARAMETER;
            }
            std::memcpy(string, value.data(), value.size());
            string[value.size()] = 0;
            return PICO_OK;
        });
    }

    PICO_STATUS maximumValue(std::int16_t* value) const {
        return onDevice("maximumValue", [value](SimulatedDevice& device) -> PICO_STATUS {
            *value = device.config.maxValue;
            return PICO_OK;
        });
    }

    PICO_STATUS memorySegments(std::uint32_t nSegments, std::int32_t* nMaxSamples) const {
        return onDevice("memorySegments", [&](SimulatedDevice& device) -> PICO_STATUS {
            if (nSegments == 0U) {
                return PICO_INVALID_PARAMETER;
            }
            device.state.memorySegments = nSegments;
            *nMaxSamples                = static_cast<std::int32_t>(device.config.memorySamples / nSegments);
            return PICO_OK;
        });
    }

    [[nodiscard]] PICO_STATUS setNoOfCaptures(std::uint32_t nCaptures) const {
        return onDevice("setNoOfCaptures", [nCaptures](SimulatedDevice& device) -> PICO_STATUS {
            if (nCaptures == 0U || nCaptures > device.state.memorySegments) {
                return PICO_INVALID_PARAMETER;
            }
            device.state.nCaptures = nCaptures;
            return PICO_OK;
        });
    }

    PICO_STATUS getNoOfCaptures(std::uint32_t* nCaptures) const {
        return onDevice("getNoOfCaptures", [nCaptures](SimulatedDevice& device) -> PICO_STATUS {
            *nCaptures = completedCaptures(device);
            return PICO_OK;
        });
    }

    PICO_STATUS getNoOfProcessedCaptures(std::uint32_t* nProcessedCaptures) const {
        return onDevice("getNoOfProcessedCaptures", [nProcessedCaptures](SimulatedDevice& device) -> PICO_STATUS {
            *nProcessedCaptures = completedCaptures(device);
            return PICO_OK;
        });
    }

    [[nodiscard]] PICO_STATUS setChannel(ChannelType channel, std::int16_t enabled, CouplingType coupling, RangeType range, float analogOffset) const {
        return onDevice("setChannel", [&](SimulatedDevice& device) -> PICO_STATUS {
            if (static_cast<std::size_t>(channel) >= device.config.modelChannels) {
                return PICO_INVALID_CHANNEL;
            }
            if (static_cast<std::size_t>(channel) >= device.config.usbPoweredChannels) {
                return PICO_CHANNEL_DISABLED_DUE_TO_USB_POWERED; // also when disabling it, as measured on a 5444B
            }
            device.state.channels[static_cast<int>(channel)] = {.enabled = enabled != 0, .coupling = static_cast<int>(coupling), .range = static_cast<int>(range), .analogOffset = analogOffset};
            return PICO_OK;
        });
    }

    PICO_STATUS setDataBuffer(ChannelType channel, std::int16_t* buffer, std::int32_t bufferLength, RatioModeType mode) const { return setDataBuffer(channel, buffer, bufferLength, 0U, mode); }

    PICO_STATUS setDataBuffer(ChannelType channel, std::int16_t* buffer, std::int32_t bufferLength, std::uint32_t segmentIndex, RatioModeType /*mode*/) const {
        return onDevice("setDataBuffer", [&](SimulatedDevice& device) -> PICO_STATUS {
            const auto key = std::pair{static_cast<int>(channel), segmentIndex};
            if (buffer == nullptr || bufferLength <= 0) {
                device.state.buffers.erase(key);
            } else {
                device.state.buffers[key] = std::span(buffer, static_cast<std::size_t>(bufferLength));
            }
            return PICO_OK;
        });
    }

    [[nodiscard]] PICO_STATUS setSimpleTrigger(std::int16_t enable, ChannelType source, std::int16_t threshold, ThresholdDirectionType direction, std::uint32_t delay, std::int16_t autoTriggerMs) const {
        return onDevice("setSimpleTrigger", [&](SimulatedDevice& device) -> PICO_STATUS {
            device.state.trigger = SimulatedDevice::SimpleTrigger{.enabled = enable != 0, .source = static_cast<int>(source), .threshold = threshold, .direction = static_cast<int>(direction), .delay = delay, .autoTriggerMs = autoTriggerMs};
            return PICO_OK;
        });
    }

    [[nodiscard]] PICO_STATUS setDigitalPorts(std::int16_t enabled, std::int16_t digitalPortThreshold) const {
        return onDevice("setDigitalPorts", [&](SimulatedDevice& device) -> PICO_STATUS {
            if (!device.config.digitalPorts) {
                return PICO_NOT_SUPPORTED_BY_THIS_DEVICE;
            }
            device.state.digitalPortsEnabled = enabled != 0;
            device.state.digitalThreshold    = digitalPortThreshold;
            return PICO_OK;
        });
    }

    [[nodiscard]] PICO_STATUS setTriggerDigitalPort(unsigned int /*pinNumber*/, TriggerDirection /*direction*/) const {
        return onDevice("setTriggerDigitalPort", [](SimulatedDevice& device) -> PICO_STATUS {
            if (!device.config.digitalPorts) {
                return PICO_NOT_SUPPORTED_BY_THIS_DEVICE;
            }
            device.state.trigger = SimulatedDevice::SimpleTrigger{.enabled = true, .source = SimulatedDevice::SimpleTrigger::kDigitalPort}; // cleared by a disabled simple trigger
            return PICO_OK;
        });
    }

    [[nodiscard]] PICO_STATUS driverStop() const {
        return onDevice("driverStop", [](SimulatedDevice& device) -> PICO_STATUS {
            device.state.streaming = false;
            device.state.armed     = false;
            return PICO_OK;
        });
    }

    PICO_STATUS runStreaming(std::uint32_t* sampleInterval, TimeUnitsType timeUnits, std::uint32_t /*maxPreTriggerSamples*/, std::uint32_t /*maxPostTriggerSamples*/, std::int16_t /*autoStop*/, std::uint32_t /*downSampleRatio*/, RatioModeType /*downSampleRatioMode*/, std::uint32_t overviewBufferSize) const {
        return onDevice("runStreaming", [&](SimulatedDevice& device) -> PICO_STATUS {
            device.state.requestedInterval = *sampleInterval;
            if (device.config.streamingInterval) {
                *sampleInterval = device.config.streamingInterval(*sampleInterval, secondsPerUnit(timeUnits));
            }
            const double rate            = 1.0 / (static_cast<double>(*sampleInterval) * secondsPerUnit(timeUnits));
            const auto   enabledChannels = std::ranges::count_if(std::views::iota(0, static_cast<int>(TBase::kNAnalogChannels)), [&device](int channel) { return enabledOnDevice(device, channel); });
            if (device.config.maxStreamingRate > 0.0 && rate * static_cast<double>(enabledChannels) > device.config.maxStreamingRate) {
                return PICO_INVALID_SAMPLE_INTERVAL;
            }
            if (device.config.deviceFifoSamples > 0U && device.state.streamRate > 0.0) { // a restart: the device's counter runs on in real time, past what was
                const auto acquired   = device.state.streamedAtStreamStart + static_cast<std::uint64_t>(std::chrono::duration<double>(std::chrono::steady_clock::now() - device.state.streamStart).count() * device.state.streamRate);
                device.state.streamed = std::max(device.state.streamed, acquired); // still in the FIFO and what the stop missed: lost
            }
            device.state.overviewSize          = overviewBufferSize;
            device.state.writePosition         = 0U;
            device.state.streaming             = true;
            device.state.streamStart           = std::chrono::steady_clock::now();
            device.state.streamRate            = rate;
            device.state.fifoOverrun           = false;
            device.state.streamedAtStreamStart = device.state.streamed;
            device.state.streamsWithTrigger += device.state.trigger && device.state.trigger->enabled ? 1UZ : 0UZ;
            return PICO_OK;
        });
    }

    PICO_STATUS getStreamingLatestValues(StreamingReadyType ready, void* parameter) const {
        return onDevice("getStreamingLatestValues", [&](SimulatedDevice& device, DeviceLock& lock) -> PICO_STATUS {
            SimulatedDevice::State&        state  = device.state;
            const SimulatedDevice::Config& config = device.config;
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
                const double elapsed     = std::chrono::duration<double>(std::chrono::steady_clock::now() - state.streamStart).count();
                const auto   acquired    = state.streamedAtStreamStart + static_cast<std::uint64_t>(elapsed * state.streamRate);
                const auto   deliverable = state.streamedAtStreamStart + static_cast<std::uint64_t>(std::max(0.0, elapsed - (config.deliveryLag ? config.deliveryLag(elapsed) : 0.0)) * state.streamRate);
                const auto   backlog     = acquired - std::min(acquired, state.streamed);
                state.fifoOverrun        = state.fifoOverrun || backlog > config.deviceFifoSamples;
                nSamples                 = deliverable - std::min(deliverable, state.streamed);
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
                if (key.second != 0U || buffer.size() < state.writePosition + nSamples || !acquires(device, key.first)) { // the driver writes only what it acquires: a disabled channel's buffer may be gone
                    continue;
                }
                const double firstSeconds = std::chrono::duration<double>(state.streamStart - state.epoch).count() + static_cast<double>(state.streamed - state.streamedAtStreamStart) / state.streamRate;
                for (std::size_t i = 0UZ; i < nSamples; ++i) {
                    buffer[state.writePosition + i] = state.fifoOverrun ? kCorruptSample : sampleValue(device, key.first, 0U, state.streamed + i, firstSeconds + static_cast<double>(i) / state.streamRate);
                }
            }
            const std::int16_t  overRange  = config.streamingOverRange ? config.streamingOverRange(state.streamed, nSamples) : std::int16_t{0};
            const std::uint32_t startIndex = state.writePosition;
            state.writePosition += static_cast<std::uint32_t>(nSamples);
            state.streamed += nSamples;
            lock.unlock(); // the callback runs the wrapper's and the block's code
            ready(this->_handle, static_cast<typename TBase::NSamplesType>(nSamples), startIndex, overRange, 0U, 0, 0, parameter);
            return PICO_OK;
        });
    }

    PICO_STATUS runBlock(std::int32_t noOfPreTriggerSamples, std::int32_t noOfPostTriggerSamples, std::uint32_t timebase, std::int32_t* timeIndisposed, std::uint32_t /*segmentIndex*/, BlockReadyType ready, void* parameter) const {
        return onDevice("runBlock", [&](SimulatedDevice& device, DeviceLock& lock) -> PICO_STATUS {
            const auto enabledChannels = std::ranges::count_if(std::views::iota(0, static_cast<int>(TBase::kNAnalogChannels)), [&device](int channel) { return enabledOnDevice(device, channel); });
            if (static_cast<std::uint64_t>(noOfPreTriggerSamples + noOfPostTriggerSamples) * static_cast<std::uint64_t>(enabledChannels) > device.config.memorySamples / device.state.memorySegments) {
                return PICO_TOO_MANY_SAMPLES; // the enabled channels share a segment's memory (measured on a 4824A: exactly nMaxSamples / enabled)
            }
            SimulatedDevice::State& state = device.state;
            state.preSamples              = noOfPreTriggerSamples;
            state.postSamples             = noOfPostTriggerSamples;
            state.timebase                = timebase;
            state.armed                   = true;
            state.readyNotified           = false;
            state.pollsSinceArm           = 0UZ;
            state.firstCaptureOfArm       = static_cast<std::uint64_t>(state.arms) * state.nCaptures;
            state.blockReady              = ready;
            state.blockReadyParameter     = parameter;
            ++state.arms;
            if (device.config.bench) { // each capture: its pre-trigger samples, then the trigger, then its post-trigger samples, in real time
                state.benchInterval = sampleInterval(timebase);
                state.captureTriggers.clear();
                double earliest = secondsSinceEpoch(state) + static_cast<double>(noOfPreTriggerSamples) * state.benchInterval;
                for (std::uint32_t capture = 0U; capture < state.nCaptures; ++capture) {
                    const double trigger = benchTriggerTime(device, earliest);
                    state.captureTriggers.push_back(trigger);
                    earliest = trigger + static_cast<double>(noOfPostTriggerSamples + noOfPreTriggerSamples) * state.benchInterval;
                }
            }
            if (timeIndisposed != nullptr) {
                *timeIndisposed = 0;
            }
            if (auto* const late = std::exchange(state.lateBlockReady, nullptr)) { // the previous arm's callback, after its captures were fetched
                void* const lateContext = std::exchange(state.lateBlockReadyParameter, nullptr);
                lock.unlock();
                late(this->_handle, PICO_OK, lateContext);
            }
            return PICO_OK;
        });
    }

    PICO_STATUS isReady(std::int16_t* ready) const {
        return onDevice("isReady", [this, ready](SimulatedDevice& device, DeviceLock& lock) -> PICO_STATUS {
            SimulatedDevice::State& state     = device.state;
            const bool              completed = state.armed && state.arms <= device.config.armsAvailable && completedCaptures(device) == state.nCaptures && state.pollsSinceArm++ >= device.config.readyAfterPolls;
            *ready                            = completed ? 1 : 0;
            if (!completed || state.readyNotified || state.blockReady == nullptr) {
                return PICO_OK;
            }
            state.readyNotified = true;
            if (device.config.lateReadyCallback) {
                state.lateBlockReady          = state.blockReady;
                state.lateBlockReadyParameter = state.blockReadyParameter;
                return PICO_OK;
            }
            auto* const notify        = state.blockReady;
            void* const notifyContext = state.blockReadyParameter;
            lock.unlock();
            notify(this->_handle, PICO_OK, notifyContext);
            return PICO_OK;
        });
    }

    /// the family's trigger timestamps (3000A, 5000A, 6000; the 4000A has none): bench captures at their trigger times, scripted ones
    /// back to back with a capture's length between them
    PICO_STATUS captureTimestamps(std::uint32_t fromSegmentIndex, std::uint32_t toSegmentIndex, std::span<std::uint64_t> samples) const
    requires requires(const TBase& base, std::span<std::uint64_t> span) { base.captureTimestamps(0U, 0U, span); }
    {
        return onDevice("captureTimestamps", [&](SimulatedDevice& device) -> PICO_STATUS {
            const SimulatedDevice::State& state       = device.state;
            const std::uint64_t           captureSize = static_cast<std::uint64_t>(state.preSamples + state.postSamples);
            for (std::uint32_t segment = fromSegmentIndex; segment <= toSegmentIndex; ++segment) {
                const bool bench                    = device.config.bench && segment < state.captureTriggers.size();
                samples[segment - fromSegmentIndex] = bench ? static_cast<std::uint64_t>(std::llround((state.captureTriggers[segment] - state.captureTriggers.front()) / state.benchInterval)) : segment * 2U * captureSize;
            }
            return PICO_OK;
        });
    }

    PICO_STATUS getValuesBulk(std::uint32_t* noOfSamples, std::uint32_t fromSegmentIndex, std::uint32_t toSegmentIndex, std::uint32_t /*downSampleRatio*/, RatioModeType /*downSampleRatioMode*/, std::int16_t* overflow) const {
        return onDevice("getValuesBulk", [&](SimulatedDevice& device) -> PICO_STATUS {
            SimulatedDevice::State& state = device.state;
            if (fromSegmentIndex > toSegmentIndex || toSegmentIndex >= state.nCaptures) {
                return PICO_SEGMENT_OUT_OF_RANGE;
            }
            const auto nSamples = std::min<std::uint32_t>(*noOfSamples, static_cast<std::uint32_t>(state.preSamples + state.postSamples));
            for (std::uint32_t segment = fromSegmentIndex; segment <= toSegmentIndex; ++segment) {
                const std::uint64_t capture = state.firstCaptureOfArm + segment;
                for (const auto& [key, buffer] : state.buffers) {
                    if (key.second != segment || !acquires(device, key.first)) {
                        continue;
                    }
                    const double firstSeconds = segment < state.captureTriggers.size() ? state.captureTriggers[segment] - static_cast<double>(state.preSamples) * state.benchInterval : 0.0;
                    for (std::size_t i = 0UZ; i < std::min<std::size_t>(nSamples, buffer.size()); ++i) {
                        buffer[i] = sampleValue(device, key.first, capture, i, firstSeconds + static_cast<double>(i) * state.benchInterval);
                    }
                }
                overflow[segment - fromSegmentIndex] = device.config.captureOverRange ? device.config.captureOverRange(capture) : std::int16_t{0}; // one word per segment, as documented
            }
            *noOfSamples = nSamples;
            state.armed  = false; // fetching the values ends the acquisition
            return PICO_OK;
        });
    }

    /// the base's, but the 5000A's at the resolution it opens at: the base asks the driver, a call the simulator cannot intercept
    [[nodiscard]] std::expected<TimebaseResult, Error> convertSampleRateToTimebase(float desiredFreq) const { return detail::nearestTimebase(openTimebaseLayout(), desiredFreq); }

private:
    using DeviceLock = std::unique_lock<std::mutex>;

    static constexpr double kPhaseSpan                 = 4294967296.0; // 2^32: the generator's phase accumulator
    static constexpr double kMinScanStep               = 1e-5;         // [s] the coarse grid on which the bench trigger scan looks for a crossing
    static constexpr double kDefaultAutoTriggerSeconds = 2.0;          // [s] the bench trigger waits for a crossing without an auto-trigger time

    SimulatedDevice* _device = nullptr; // bound when the open completes
    std::string      _openSerial{kSimulatedSerial};

    [[nodiscard]] SimulatedDevice& device() const { return _device != nullptr ? *_device : simulatedDevice(_openSerial); }

    static double secondsPerUnit(TimeUnitsType units) {
        const auto it = std::ranges::find_if(detail::kTimeUnitFactors, [units](const auto& unit) { return TBase::convertTimeUnits(unit.first) == units; });
        return it == detail::kTimeUnitFactors.end() ? 1e-9 : 1.0 / it->second;
    }

    /// the preamble of every driver call: the driver takes one call at a time (an overlapping one is refused with `PICO_DRIVER_FUNCTION`),
    /// the call is counted, and an injected fault is returned before the call acts, as a failing driver call on hardware does;
    /// then `body(device)` or `body(device, lock)` runs under the device's mutex (the lock lets a body unlock around a callback or a delay)
    template<typename TBody>
    [[nodiscard]] PICO_STATUS onDevice(std::string_view call, TBody&& body) const {
        if (libraryCallsInFlight().fetch_add(1UZ) > 0UZ) {
            libraryOverlaps().fetch_add(1UZ);
        }
        const gr::on_scope_exit leaveLibrary = [] { libraryCallsInFlight().fetch_sub(1UZ); };
        SimulatedDevice&        device       = this->device();
        const bool              overlaps     = device.callsInFlight.fetch_add(1) > 0;
        const gr::on_scope_exit leave        = [&device] { device.callsInFlight.fetch_sub(1); };
        if (overlaps) {
            return device.refuseOverlap();
        }
        DeviceLock lock(device.mutex);
        if (const PICO_STATUS status = device.recordCall(call); status != PICO_OK) {
            return status;
        }
        if constexpr (std::invocable<TBody&, SimulatedDevice&, DeviceLock&>) {
            return body(device, lock);
        } else {
            return body(device);
        }
    }

    /// while streaming or armed only the setting in effect is taken; any change, a DC level too, is refused with `PICO_BUSY` (4824A, measured)
    [[nodiscard]] PICO_STATUS setGenerator(std::string_view name, SimulatedGenerator generator) const {
        return onDevice(name, [&generator](SimulatedDevice& device, DeviceLock& lock) -> PICO_STATUS {
            const SimulatedGenerator& current     = device.state.generator;
            const bool                sameSetting = current.on && current.type == generator.type && current.frequency == generator.frequency && current.offsetVolts == generator.offsetVolts && current.pkToPkVolts == generator.pkToPkVolts && current.arbitrary == generator.arbitrary;
            if ((device.state.streaming || device.state.armed) && !sameSetting) {
                return PICO_BUSY;
            }
            if (generator.type == SignalType::Arbitrary) { // loading the waveform takes the driver a while (4824A: a few ms)
                lock.unlock();
                std::this_thread::sleep_for(SimulatedGenerator::kUploadDuration);
                lock.lock();
            }
            device.state.generator = std::move(generator);
            return PICO_OK;
        });
    }

    /// captures completed by the current arm; requires `device.mutex`
    static std::uint32_t completedCaptures(const SimulatedDevice& device) {
        if (device.state.arms == 0UZ || device.state.arms > device.config.armsAvailable) {
            return 0U;
        }
        if (device.config.bench) {
            const double now = secondsSinceEpoch(device.state);
            return static_cast<std::uint32_t>(std::ranges::count_if(device.state.captureTriggers, [&](double trigger) { return trigger + static_cast<double>(device.state.postSamples) * device.state.benchInterval <= now; }));
        }
        return std::min(device.config.capturesPerArm, device.state.nCaptures);
    }

    /// an enabled analog channel, or a digital port while the digital ports are on; requires `device.mutex`
    static bool acquires(const SimulatedDevice& device, int channel) {
        if constexpr (TBase::kNDigitalChannels > 0UZ) {
            if (const int port = channel - static_cast<int>(TBase::kDigiPort0); port == 0 || port == 1) {
                return device.state.digitalPortsEnabled;
            }
        }
        return enabledOnDevice(device, channel);
    }

    /// a channel never set keeps its power-on state: enabled, if the model has it; requires `device.mutex`
    static bool enabledOnDevice(const SimulatedDevice& device, int channel) {
        const auto it = device.state.channels.find(channel);
        return it == device.state.channels.end() ? static_cast<std::size_t>(channel) < device.config.modelChannels : it->second.enabled;
    }

    /// value of a channel's sample, or the low/high byte of the digital ports; requires `device.mutex`
    static std::int16_t sampleValue(const SimulatedDevice& device, int channel, std::uint64_t capture, std::uint64_t index, double seconds) {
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
        return device.config.bench ? benchCounts(device, channel, seconds) : device.config.signal(static_cast<std::size_t>(channel), capture, index);
    }

    /// `benchVolts` of an analog channel at `seconds`, in counts at its range and analog offset; requires `device.mutex`
    static std::int16_t benchCounts(const SimulatedDevice& device, int channel, double seconds) {
        const auto        setting    = device.state.channels.find(channel);
        const double      rangeVolts = setting == device.state.channels.end() ? static_cast<double>(kDefaultRangeVolts) : rangeInVolts(setting->second.range);
        const double      offset     = setting == device.state.channels.end() ? 0.0 : static_cast<double>(setting->second.analogOffset);
        const std::size_t nChannels  = std::min(TBase::kNAnalogChannels, device.config.modelChannels);
        const bool        generated  = device.state.generator.on && (channel == 0 || static_cast<std::size_t>(channel) + 1UZ == nChannels); // the bench wires the generator to the first and last channel
        const double      volts      = generated ? generatorVolts(device.state.generator, seconds) : benchVolts(static_cast<std::size_t>(channel), nChannels, seconds);
        const double      counts     = (volts + offset) / rangeVolts * static_cast<double>(device.config.maxValue);
        return static_cast<std::int16_t>(std::clamp(std::lround(counts), -static_cast<long>(device.config.maxValue), static_cast<long>(device.config.maxValue)));
    }

    /// the family's range code in V (±); ±5 V for an unknown code or none set
    static double rangeInVolts(std::optional<int> rangeCode) {
        const auto it = std::ranges::find_if(TBase::kRanges, [rangeCode](const auto& entry) { return rangeCode == static_cast<int>(entry.second); });
        return it == TBase::kRanges.end() ? static_cast<double>(kDefaultRangeVolts) : static_cast<double>(toAnalogChannelRangeValue(it->first));
    }

    /// the family's timebase table; the 5000A's at the resolution it opens at
    static detail::TimebaseLayout openTimebaseLayout() {
        if constexpr (requires { TBase::kTimebaseLayout; }) {
            return TBase::kTimebaseLayout;
        } else {
            return *TBase::timebaseLayout(TBase::kOpenResolution);
        }
    }

    /// the sampling interval of a rapid-block timebase [s]
    static double sampleInterval(std::uint32_t timebase) { return detail::timebaseInterval(openTimebaseLayout(), timebase); }

    static double secondsSinceEpoch(const SimulatedDevice::State& state) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - state.epoch).count(); }

    /// bench: the first sample at or after `earliest` where the simple trigger's channel crosses its threshold (scanned on a 10 µs
    /// grid, then sample by sample), `earliest` without an analog trigger, `earliest` + the auto-trigger time (2 s if none) without
    /// a crossing; requires `device.mutex`
    double benchTriggerTime(const SimulatedDevice& device, double earliest) const {
        const auto& trigger = device.state.trigger;
        if (!trigger || !trigger->enabled || !trigger->source || *trigger->source < 0 || *trigger->source >= static_cast<int>(TBase::kNAnalogChannels)) {
            return earliest;
        }
        const bool rising  = trigger->direction == static_cast<int>(this->convertToThresholdDirection(TriggerDirection::Rising).value_or(ThresholdDirectionType{}));
        const auto crossed = [&](double before, double after) {
            const auto a = benchCounts(device, *trigger->source, before);
            const auto b = benchCounts(device, *trigger->source, after);
            return rising ? (a < trigger->threshold && b >= trigger->threshold) : (a > trigger->threshold && b <= trigger->threshold);
        };
        const double interval = device.state.benchInterval;
        const double step     = std::max(interval, kMinScanStep);
        const double limit    = earliest + (trigger->autoTriggerMs > 0 ? static_cast<double>(trigger->autoTriggerMs) * 1e-3 : kDefaultAutoTriggerSeconds);
        for (double t = earliest; t < limit; t += step) {
            if (crossed(t, t + step)) {
                for (double sample = t; sample < t + step; sample += interval) {
                    if (crossed(sample, sample + interval)) {
                        return sample + interval;
                    }
                }
                return t + step;
            }
        }
        return limit;
    }
};

using Simulated3000a = SimulatedPicoscope<Picoscope3000a>;
using Simulated4000a = SimulatedPicoscope<Picoscope4000a>;
using Simulated5000a = SimulatedPicoscope<Picoscope5000a>;
using Simulated6000  = SimulatedPicoscope<Picoscope6000>;

} // namespace fair::picoscope

#endif // FAIR_PICOSCOPE_SIMULATEDPICOSCOPE_HPP
