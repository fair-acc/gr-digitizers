#ifndef GR_DIGITIZERS_PICOSCOPEAPI_HPP
#define GR_DIGITIZERS_PICOSCOPEAPI_HPP

#include <algorithm>
#include <cmath>
#include <source_location>
#include <thread>
#include <utility>

#ifdef __GNUC__
#pragma GCC diagnostic push // ignore warning of external libraries that from this lib-context we do not have any control over
#ifndef __clang__
#pragma GCC diagnostic ignored "-Wuseless-cast"
#endif
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wconversion"
#endif
#include <magic_enum.hpp>
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

#include "fair/picoscope/StatusMessages.hpp"

#include <PicoConnectProbes.h>
#include <fair/picoscope/TimingMatcher.hpp>

namespace fair::picoscope {

struct Error {
    std::variant<PICO_STATUS, std::string> error;
    std::source_location                   location;

    explicit Error(PICO_STATUS errorCode, const std::source_location sourceLocation = std::source_location::current()) : error{errorCode}, location{sourceLocation} {}
    explicit Error(const std::string& errorMsg, const std::source_location sourceLocation = std::source_location::current()) : error{errorMsg}, location{sourceLocation} {}

    [[nodiscard]] std::string_view getError() const { return std::holds_alternative<PICO_STATUS>(error) ? detail::statusToString(std::get<PICO_STATUS>(error)) : "PICOSCOPE_WRAPPER_ERROR"; }
    [[nodiscard]] std::string_view getDescription() const { return std::holds_alternative<PICO_STATUS>(error) ? detail::statusToStringVerbose(std::get<PICO_STATUS>(error)) : std::get<std::string>(error); }
};

enum class AcquisitionMode { Streaming, RapidBlock };

enum class AnalogChannelRange { ps10mV, ps20mV, ps50mV, ps100mV, ps200mV, ps500mV, ps1V, ps2V, ps5V, ps10V, ps20V, ps50V, ps100V, ps200V, ps500V };
constexpr std::array<std::pair<float, AnalogChannelRange>, magic_enum::enum_count<AnalogChannelRange>()> kAnalogChannelRanges{{
    {000.01f, AnalogChannelRange::ps10mV},
    {000.02f, AnalogChannelRange::ps20mV},
    {000.05f, AnalogChannelRange::ps50mV},
    {000.10f, AnalogChannelRange::ps100mV},
    {000.20f, AnalogChannelRange::ps200mV},
    {000.50f, AnalogChannelRange::ps500mV},
    {001.00f, AnalogChannelRange::ps1V},
    {002.00f, AnalogChannelRange::ps2V},
    {005.00f, AnalogChannelRange::ps5V},
    {010.00f, AnalogChannelRange::ps10V},
    {020.00f, AnalogChannelRange::ps20V},
    {050.00f, AnalogChannelRange::ps50V},
    {100.00f, AnalogChannelRange::ps100V},
    {200.00f, AnalogChannelRange::ps200V},
    {500.00f, AnalogChannelRange::ps500V},
}};
inline std::expected<AnalogChannelRange, Error>                                                          toAnalogChannelRange(const float value) {
    if (const auto it = std::ranges::find(kAnalogChannelRanges, value, &std::pair<float, AnalogChannelRange>::first); it != kAnalogChannelRanges.end()) {
        return it->second;
    }
    return std::unexpected(Error{std::format("unsupported analog channel range: {}", value)});
}
inline float toAnalogChannelRangeValue(const AnalogChannelRange range) {
    if (const auto it = std::ranges::find(kAnalogChannelRanges, range, &std::pair<float, AnalogChannelRange>::second); it != kAnalogChannelRanges.end()) {
        return it->first;
    }
    return 0.0f; // should never be reached. kAnalogChannelRanges contains all defined enum values
}

enum class Coupling {
    DC,     // DC, 1 MOhm
    AC,     // AC, 1 MOhm
    DC_50R, // DC, 50 Ohm (only supported on PS6000)
};

enum class TriggerDirection { Rising, Falling, Low, High };

enum class TimeUnits { fs, ps, ns, us, ms, s };

enum class ChannelName { A, B, C, D, E, F, G, H, EXTERNAL, AUX };
constexpr std::optional<ChannelName> toChannel(const std::string_view channelName) { return magic_enum::enum_cast<ChannelName>(channelName); }
constexpr std::string_view           toChannelString(const ChannelName channel) { return magic_enum::enum_name(channel); }

struct TimebaseResult {
    uint32_t timebase;
    float    actualFreq;
};

struct TimeInterval {
    TimeUnits unit;
    uint32_t  interval;
};

namespace detail {

inline constexpr float kLogicLevelRangeVolts = 5.f; // ±, of the digital inputs' threshold

/// digital-port logic level in the driver's units: −32767 … 32767 for −5 V … +5 V
[[nodiscard]] inline std::int16_t toLogicLevel(float volts) { return static_cast<std::int16_t>(std::lround(std::clamp(volts, -kLogicLevelRangeVolts, kLogicLevelRangeVolts) / kLogicLevelRangeVolts * 32767.f)); }

/// a family's timebase table: sampling interval `2^n / fastClock` for `nFirst <= n < nLinear`, `(n - linearOffset) / linearClock` for `n >= nLinear`
struct TimebaseLayout {
    double        fastClock;    // Hz
    std::uint32_t nFirst;       // smallest valid timebase
    std::uint32_t nLinear;      // first timebase of the linear part
    double        linearClock;  // Hz
    std::int64_t  linearOffset; // interval(n) = (n - linearOffset) / linearClock
};

[[nodiscard]] constexpr double timebaseInterval(const TimebaseLayout& layout, std::uint32_t n) { return n < layout.nLinear ? static_cast<double>(1ULL << n) / layout.fastClock : static_cast<double>(static_cast<std::int64_t>(n) - layout.linearOffset) / layout.linearClock; }

/// the valid timebase whose sampling interval is nearest to `1 / desiredFreq` (the fastest one for a non-positive rate), with its actual frequency
[[nodiscard]] constexpr TimebaseResult nearestTimebase(const TimebaseLayout& layout, float desiredFreq) {
    constexpr double kMaxTimebase = static_cast<double>(std::numeric_limits<std::uint32_t>::max()); // the driver's 32-bit timebase
    if (!(desiredFreq > 0.f)) {
        return {layout.nFirst, static_cast<float>(1.0 / timebaseInterval(layout, layout.nFirst))};
    }
    const double  desiredInterval = 1.0 / static_cast<double>(desiredFreq);
    const double  linearN         = std::clamp(desiredInterval * layout.linearClock + static_cast<double>(layout.linearOffset) + 0.5, static_cast<double>(layout.nLinear), kMaxTimebase);
    std::uint32_t best            = static_cast<std::uint32_t>(linearN); // rounded, in range
    const auto    distance        = [&](std::uint32_t n) {
        const double d = timebaseInterval(layout, n) - desiredInterval;
        return d < 0.0 ? -d : d;
    };
    for (std::uint32_t n = layout.nFirst; n < layout.nLinear; ++n) {
        if (distance(n) < distance(best)) {
            best = n;
        }
    }
    return {best, static_cast<float>(1.0 / timebaseInterval(layout, best))};
}

/// the sampling interval in the finest unit whose count fits the driver's `uint32_t`: streaming returns the actual interval in the
/// requested unit, and in ps every family's sampling grid is exact (in ns the 4824A reports 12037.5 ns as 12037 ns: 40 ppm)
[[nodiscard]] constexpr TimeInterval convertSampleRateToTimeInterval(const float sampleRate) {
    constexpr double kMaxCount = static_cast<double>(std::numeric_limits<std::uint32_t>::max());
    if (sampleRate > 0.f) {
        for (const auto& [unit, factor] : {std::pair{TimeUnits::ps, 1e12}, std::pair{TimeUnits::ns, 1e9}, std::pair{TimeUnits::us, 1e6}, std::pair{TimeUnits::ms, 1e3}}) {
            if (const double count = factor / static_cast<double>(sampleRate); count <= kMaxCount) {
                return {unit, static_cast<std::uint32_t>(count)};
            }
        }
    }
    return {TimeUnits::ms, static_cast<std::uint32_t>(kMaxCount)}; // the slowest interval the driver can be asked for
}

[[nodiscard]] constexpr float convertTimeIntervalToSampleRate(const TimeInterval timeInterval) {
    double factor;
    switch (timeInterval.unit) {
    case TimeUnits::fs: factor = 1e15; break;
    case TimeUnits::ps: factor = 1e12; break;
    case TimeUnits::ns: factor = 1e9; break;
    case TimeUnits::us: factor = 1e6; break;
    case TimeUnits::ms: factor = 1e3; break;
    default: factor = 1.; break;
    }
    return timeInterval.interval == 0 ? 1.f : static_cast<float>(factor / static_cast<double>(timeInterval.interval));
}
} // end namespace detail

/**
 * Concept with the required methods that need to be implemented by picoscope devices. Closely wraps the C API provided by picoscope.
 **/
template<typename T>
concept PicoscopeImplementationLike = requires(T picoScopeImpl, PICO_STATUS status, int16_t i16, uint32_t ui32, int32_t i32) {
    { T::enumerateUnits(&i16, std::declval<std::int8_t*>(), &i16) } -> std::same_as<PICO_STATUS>;
    { T::kNDigitalChannels } -> std::convertible_to<const std::size_t>;
    { T::kRatioNone } -> std::convertible_to<const typename T::RatioModeType&>;
    { picoScopeImpl.openUnit(std::string{}) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.changePowerSource(status) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.closeUnit() } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.convertSampleRateToTimebase(.0f) } -> std::same_as<std::expected<TimebaseResult, Error>>;
    { picoScopeImpl.convertTimeUnits(std::declval<TimeUnits>()) } -> std::same_as<typename T::TimeUnitsType>;
    { picoScopeImpl.convertToThresholdDirection(std::declval<TriggerDirection>()) } -> std::same_as<std::expected<typename T::ThresholdDirectionType, Error>>;
    // TODO: These are currently not used and not provided (natively) by ps6000
    //{ picoScopeImpl.extTriggerMaxValue() } -> std::same_as<int>;
    //{ picoScopeImpl.extTriggerMinValue() } -> std::same_as<int>;
    //{ picoScopeImpl.extTriggerMaxValueVoltage() } -> std::same_as<float>;
    //{ picoScopeImpl.extTriggerMinValueVoltage() } -> std::same_as<float>;
    { picoScopeImpl.getNoOfCaptures(&ui32) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.getUnitInfo(std::declval<std::int8_t*>(), i16, &i16, std::declval<PICO_INFO>()) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.maxChannel() } -> std::same_as<int>;
    { picoScopeImpl.maximumValue(&i16) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.memorySegments(ui32, &i32) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.runStreaming(&ui32, std::declval<typename T::TimeUnitsType>(), ui32, ui32, i16, ui32, std::declval<typename T::RatioModeType>(), ui32) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.driverStop() } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.setChannel(std::declval<typename T::ChannelType>(), i16, std::declval<typename T::CouplingType>(), std::declval<typename T::RangeType>(), .0f) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.setDataBuffer(std::declval<typename T::ChannelType>(), &i16, i32, std::declval<typename T::RatioModeType>()) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.setDataBuffer(std::declval<typename T::ChannelType>(), &i16, i32, ui32, std::declval<typename T::RatioModeType>()) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.setNoOfCaptures(ui32) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.setSimpleTrigger(i16, std::declval<typename T::ChannelType>(), i16, std::declval<typename T::ThresholdDirectionType>(), ui32, i16) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.uncertainty() } -> std::same_as<float>;
    requires requires {
        T::kNDigitalChannels == 0 || requires {
            { picoScopeImpl.setDigitalPorts() } -> std::same_as<PICO_STATUS>;
            { picoScopeImpl.setTriggerDigitalPort(0, std::declval<TriggerDirection>()) } -> std::same_as<PICO_STATUS>;
        };
    };
};

struct DeviceInformation {
    std::string model;
    std::string serial;
    std::string hardwareVersion;
};

struct ChannelConfig {
    bool               enable   = false;
    AnalogChannelRange range    = AnalogChannelRange::ps5V;
    float              offset   = 0.0f;
    Coupling           coupling = Coupling::DC;

    bool operator==(const ChannelConfig&) const = default;
};

struct TriggerConfig {
    using TriggerSource = std::variant<std::monostate, ChannelName, uint>;
    TriggerSource    source{};
    TriggerDirection direction       = TriggerDirection::Rising;
    float            threshold       = 0.f; // V at the ADC (after the analog offset); for a digital source the logic level
    uint32_t         delay           = 0U;
    int16_t          auto_trigger_ms = 0u;
    bool             modified        = true;

    bool operator==(const TriggerConfig& other) const = default;
};

/**
 * A simple C++ wrapper that abstracts away the picoscope-specific API and provides a simple C++ native API to be used in gnuradio4 blocks.
 * Also includes proper error handling and retry machinery to recover from temporary failures and prevent blocking calls.
 */
template<PicoscopeImplementationLike TPSImpl>
class PicoscopeWrapper {
    using HandlerT = std::optional<std::function<void(std::span<std::span<const std::int16_t>>, std::int16_t)>>;
    struct OpeningContext {
        PicoscopeWrapper& scope;
        std::int16_t      status   = 0;
        std::int16_t      progress = 0;
        std::int16_t      complete = 0;

        explicit OpeningContext(PicoscopeWrapper<TPSImpl>& wrapper) : scope{wrapper} { std::ignore = poll(); }

        OpeningContext(OpeningContext&)            = delete;
        OpeningContext& operator=(OpeningContext&) = delete;

        [[nodiscard]] bool ready() const { return complete == 1; }

        std::expected<bool, Error> poll() {
            if (status != 1) { // Trigger Async Open
                if (const PICO_STATUS ret = scope._instance.openUnitAsync(&status, scope._serial); ret != PICO_OK && ret != PICO_OPEN_OPERATION_IN_PROGRESS) {
                    return std::unexpected{Error{ret}};
                }
            }
            if (status == 1 && complete != 1) { // Check AsyncOpen progress
                if (const PICO_STATUS ret = scope._instance.openUnitProgress(&progress, &complete); ret != PICO_OK && ret != PICO_OPEN_OPERATION_IN_PROGRESS) {
                    if (ret == PICO_USB3_0_DEVICE_NON_USB3_0_PORT) {
                        std::println("PicoscopeAPI - Warning! Picoscope is connected to non-USB3.0 port. Switch picoscope into non-USB 3.0-power mode. Status code: PICO_USB3_0_DEVICE_NON_USB3_0_PORT");
                    }
                    if (ret == PICO_POWER_SUPPLY_NOT_CONNECTED || ret == PICO_USB3_0_DEVICE_NON_USB3_0_PORT) {
                        if (const PICO_STATUS ret2 = scope._instance.changePowerSource(ret); ret2 != PICO_OK) {
                            return std::unexpected(Error{ret2});
                        }
                        return false;
                    }
                    return std::unexpected(Error{ret});
                }
                if (complete == 1) {                                                                              // update picoscope metainformation
                    if (const PICO_STATUS res = scope._instance.maximumValue(&scope._maxValue); res != PICO_OK) { // the trigger threshold needs it before any acquisition
                        return std::unexpected(Error(res));
                    }
                    std::array<int8_t, 50> string{};
                    int16_t                len;
                    if (const PICO_STATUS res = scope._instance.getUnitInfo(string.data(), static_cast<int16_t>(string.size()), &len, PICO_VARIANT_INFO); res == PICO_OK) {
                        scope._info.model = {reinterpret_cast<char*>(string.data()), static_cast<std::size_t>(len - 1)};
                    } else {
                        return std::unexpected(Error(res));
                    }
                    if (const PICO_STATUS res = scope._instance.getUnitInfo(string.data(), static_cast<int16_t>(string.size()), &len, PICO_HARDWARE_VERSION); res == PICO_OK) {
                        scope._info.hardwareVersion = {reinterpret_cast<char*>(string.data()), static_cast<std::size_t>(len - 1)};
                    } else {
                        return std::unexpected(Error(res));
                    }
                    if (const PICO_STATUS res = scope._instance.getUnitInfo(string.data(), static_cast<int16_t>(string.size()), &len, PICO_BATCH_AND_SERIAL); res == PICO_OK) {
                        scope._info.serial = {reinterpret_cast<char*>(string.data()), static_cast<std::size_t>(len - 1)};
                    } else {
                        return std::unexpected(Error(res));
                    }
                }
            }
            return status == 1 && complete == 1;
        }
    };

    struct StreamingAcquisitionContext {
        PicoscopeWrapper&         scope;
        bool                      started = false;
        float                     freq;
        float                     actualFreq    = 0.0f;
        bool                      enableDigital = false;
        std::size_t               samples       = 0UZ;
        std::vector<std::int16_t> dataDigital{};

        explicit StreamingAcquisitionContext(PicoscopeWrapper<TPSImpl>& wrapper, const float frequency, const bool digitalEnabled = false) : scope{wrapper}, freq{frequency}, enableDigital{digitalEnabled} {}

        StreamingAcquisitionContext(StreamingAcquisitionContext&)            = delete;
        StreamingAcquisitionContext& operator=(StreamingAcquisitionContext&) = delete;

        std::expected<void, Error> poll(const HandlerT& dataHandler) {
            if (scope._restartAcquisition) {
                if (auto res = restart(); !res.has_value()) {
                    return res;
                }
                scope._restartAcquisition = false;
            }
            if (!started) {
                if (auto res = start(); !res.has_value()) {
                    return res;
                }
            }
            struct Ctx {
                StreamingAcquisitionContext& ctx;
                const HandlerT&              handler;
            } valueContext{*this, dataHandler};
            auto streamingReadyCallback = static_cast<typename TPSImpl::StreamingReadyType>([](int16_t /*handle*/, typename TPSImpl::NSamplesType noOfSamples, uint32_t startIndex, int16_t overflow, uint32_t /*triggerAt*/, int16_t /*triggered*/, int16_t /*autoStop*/, void* vobj) {
                auto                                           dataContext = static_cast<Ctx*>(vobj);
                constexpr std::size_t                          channels    = TPSImpl::kNAnalogChannels + (TPSImpl::kNDigitalChannels > 0UZ ? 1UZ : 0UZ);
                std::array<std::span<const int16_t>, channels> acquisitionData;
                auto                                           activeChannels        = static_cast<std::size_t>(std::ranges::count_if(dataContext->ctx.scope._channelConfig, [](const auto& ch) { return ch.second.enable; }));
                auto                                           activeChannelsDigital = dataContext->ctx.enableDigital ? 2UZ : 0UZ; // The digital ports use 2 buffers for the lower and higher 8 bit
                const std::span<const int16_t>                 dataBuffer            = dataContext->ctx.scope._data;
                const std::size_t                              segmentSize           = dataBuffer.size() / (activeChannels + activeChannelsDigital);
                for (std::size_t i = 0; i < activeChannels; i++) {
                    acquisitionData[i] = dataBuffer.subspan(i * segmentSize + startIndex, static_cast<std::size_t>(noOfSamples));
                }
                if constexpr (TPSImpl::kNDigitalChannels > 0) {
                    if (dataContext->ctx.enableDigital) {
                        const auto lowerBits  = dataBuffer.subspan(activeChannels * segmentSize + startIndex, static_cast<std::size_t>(noOfSamples));
                        const auto higherBits = dataBuffer.subspan((activeChannels + 1) * segmentSize + startIndex, static_cast<std::size_t>(noOfSamples));
                        dataContext->ctx.dataDigital.clear();
                        dataContext->ctx.dataDigital.resize(static_cast<std::size_t>(noOfSamples));
                        for (std::size_t i = 0; i < dataContext->ctx.dataDigital.size(); i++) {
                            dataContext->ctx.dataDigital[i] = static_cast<int16_t>((lowerBits[i] & 0xFF) | ((higherBits[i] << 8) & 0xFF00));
                        }
                        acquisitionData[activeChannels] = std::span{dataContext->ctx.dataDigital};
                        ++activeChannels;
                    }
                }
                if (dataContext->handler) {
                    dataContext->handler.value()(std::span(acquisitionData).subspan(0, activeChannels), overflow);
                }
            });
            if (const PICO_STATUS res = scope._instance.getStreamingLatestValues(streamingReadyCallback, &valueContext); res != PICO_OK && res != PICO_BUSY) { // busy: no data ready yet (a 4824A under load), polled again next time
                return std::unexpected(Error(res));
            }
            return {};
        }

        std::expected<void, Error> stop() {
            if (started) {
                if (const PICO_STATUS res = scope._instance.driverStop(); res != PICO_OK) {
                    return std::unexpected(Error(res));
                }
                started = false;
            }
            return {};
        }

        std::expected<void, Error> start() {
            if (!started) {
                auto activeChannels = static_cast<std::size_t>(std::ranges::count_if(scope._channelConfig, [](const auto& ch) { return ch.second.enable; }));
                activeChannels += enableDigital ? 2 : 0; // The digital ports use 2 buffers for the lower and higher 8 bit
                if (scope._verbose) {
                    std::println("starting streaming: active channels: {}, enableDigital: {}", activeChannels, enableDigital);
                }
                if (activeChannels == 0) { // early return if no channels are active
                    return std::unexpected{Error{"No channels configured"}};
                }
                if (auto result = scope.disableChannelsNotAcquired(); !result.has_value()) { // the device streams every enabled channel
                    return result;
                }
                if (auto result = scope.disableTrigger(); !result.has_value()) { // the edges are found in software; an armed driver trigger keeps a PicoSDK thread spinning (4824A: one core at any rate)
                    return result;
                }
                const std::size_t kBaseBuf = 16384;
                const std::size_t mult     = std::max<std::size_t>(1, static_cast<std::size_t>(std::ceil(static_cast<double>(freq) / 1e6)));
                scope._data.resize(activeChannels * mult * kBaseBuf);
                const std::size_t segmentSize = scope._data.size() / activeChannels;
                std::size_t       j           = 0;
                for (const auto& [output, chan] : std::views::zip(TPSImpl::kOutputs, scope._channelConfig | std::views::values)) {
                    if (chan.enable) {
                        auto channel = output.second;
                        ;
                        auto bufferStart = scope._data.data() + j * segmentSize;
                        if (const PICO_STATUS res = scope._instance.setDataBuffer(channel, bufferStart, static_cast<int32_t>(segmentSize), TPSImpl::kRatioNone); res != PICO_OK) {
                            return std::unexpected(Error(res));
                        }
                        j++;
                    }
                }
                if constexpr (TPSImpl::kNDigitalChannels > 0) {
                    if (enableDigital || std::holds_alternative<unsigned int>(scope._triggerConfig.source)) {
                        const std::int16_t digitalThreshold = detail::toLogicLevel(std::holds_alternative<unsigned int>(scope._triggerConfig.source) ? scope._triggerConfig.threshold : 1.5f);
                        if (scope._verbose) {
                            std::println("enable digital ports with threshold of {}", digitalThreshold);
                        }
                        if (const auto status = scope._instance.setDigitalPorts(true, digitalThreshold); status != PICO_OK) {
                            return std::unexpected(Error{status});
                        }
                    } else {
                        if (const auto status = scope._instance.setDigitalPorts(false, 0U); status != PICO_OK) {
                            return std::unexpected(Error{status});
                        }
                    }
                    if (enableDigital) {
                        for (std::size_t i = 0; i < 2; i++) {
                            auto bufferStart = scope._data.data() + j * segmentSize;
                            if (const PICO_STATUS res = scope._instance.setDataBuffer(static_cast<typename TPSImpl::ChannelType>(TPSImpl::kDigiPort0 + i), bufferStart, static_cast<int32_t>(segmentSize), TPSImpl::kRatioNone); res != PICO_OK) {
                                return std::unexpected(Error(res));
                            }
                            j++;
                        }
                    } else {
                        std::vector<std::int16_t>{}.swap(dataDigital); // free the memory used to store the digital data
                    }
                }
                if (const PICO_STATUS res = scope._instance.maximumValue(&scope._maxValue); res != PICO_OK) {
                    return std::unexpected(Error(res));
                }
                auto              timeInterval = detail::convertSampleRateToTimeInterval(freq);
                const PICO_STATUS res          = scope._instance.runStreaming( //
                    &timeInterval.interval,                           // in: desired interval, out: actual interval
                    TPSImpl::convertTimeUnits(timeInterval.unit),     // time unit of the interval
                    0, static_cast<uint32_t>(segmentSize),            // pre-trigger-samples (unused) and post-trigger-samples
                    false,                                            // autoStop
                    1, scope._instance.kRatioNone,                    // downsampling ratio and mode
                    static_cast<uint32_t>(segmentSize));              // the size of the overview buffers
                if (res != PICO_OK) {
                    return std::unexpected(Error(res));
                }
                actualFreq = detail::convertTimeIntervalToSampleRate(timeInterval);
                started    = true;
                if (scope._verbose) {
                    std::println("actualFreq:{}, timeInterval:{}, units:{}", actualFreq, timeInterval.interval, magic_enum::enum_name(timeInterval.unit));
                }
            }
            return {};
        }

        std::expected<void, Error> restart() {
            if (const auto res = stop(); !res.has_value()) {
                return res;
            }
            if (const auto res = start(); !res.has_value()) {
                return res;
            }
            return {};
        }

        ~StreamingAcquisitionContext() {
            if (const auto ret = stop(); !ret) {
                scope._lastError = ret.error();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1}); // Wait for the driver to actually stop
            // This is quite ugly. However, since the driver callback only takes a void* ptr there is no way to manage the lifetime for anything to communicate
            // to the running thread that the picoscope is already deconstructed and the buffer does not exist any more.
        }
    };

    struct TriggeredAcquisitionContext {
        PicoscopeWrapper&         scope;
        bool                      started     = false;
        bool                      initialised = false;
        float                     freq;
        float                     actualFreq         = 0.0f;
        std::uint32_t             pre                = 0U;
        std::uint32_t             post               = 1024U;
        std::uint32_t             nCaptures          = 1U;
        bool                      enableDigital      = false;
        std::uint32_t             nCapturesCompleted = 0U;
        std::uint32_t             nCapturesProcessed = 0U;
        std::int16_t              ready              = false;
        std::function<void()>     callback;
        std::vector<std::int16_t> dataDigital{};
        std::vector<std::int16_t> overRange{}; // over-range bits per completed capture

        explicit TriggeredAcquisitionContext(PicoscopeWrapper<TPSImpl>& wrapper, const float frequency, const std::uint32_t preSamples, const std::uint32_t postSamples, const std::uint32_t captureCount, std::function<void()> fn, const bool digitalEnabled) : scope{wrapper}, freq{frequency}, pre{preSamples}, post{postSamples}, nCaptures{captureCount}, enableDigital{digitalEnabled}, callback{std::move(fn)} {}

        TriggeredAcquisitionContext(TriggeredAcquisitionContext&)            = delete;
        TriggeredAcquisitionContext& operator=(TriggeredAcquisitionContext&) = delete;

        std::expected<void, Error> poll(const HandlerT& dataHandler) {
            if (scope._restartAcquisition) {
                std::ignore               = restart();
                scope._restartAcquisition = false;
            }
            if (!started) {
                if (scope._running) {
                    if (auto result = start(); !result) {
                        return result;
                    }
                } else {
                    return {};
                }
            }
            if (const PICO_STATUS res = scope._instance.isReady(&ready); res != PICO_OK) {
                return std::unexpected(Error(res));
            }
            if (ready && scope._verbose) {
                std::println("\nready: {}", ready);
            }
            if (ready || !scope._running) { // acquisition has terminated naturally or was requested to be ended
                std::uint32_t noOfSamples = pre + post;
                if (!scope._running) { // was requested to be closed -> abort running acquisition
                    if (scope._verbose) {
                        std::println("stopping active acquisition");
                    }
                    if (const PICO_STATUS res = scope._instance.driverStop(); res != PICO_OK) {
                        return std::unexpected(Error(res));
                    };
                }
                if (const PICO_STATUS res = scope._instance.getNoOfCaptures(&nCapturesCompleted); res != PICO_OK) {
                    return std::unexpected(Error(res));
                }
                if (const PICO_STATUS res = scope._instance.getNoOfProcessedCaptures(&nCapturesProcessed); res != PICO_OK) {
                    return std::unexpected(Error(res));
                }
                if (!scope._running) {
                    gr::log::debug("PicoscopeAPI: stopped active acquisition: {} captures completed, {} captures processed", nCapturesCompleted, nCapturesProcessed);
                }
                if (nCapturesCompleted == 0U) { // stopped before the first capture completed: nothing to fetch, arm again once running
                    started = false;
                    ready   = false;
                    return {};
                }
                overRange.resize(nCapturesCompleted); // `getValuesBulk` writes one word per capture
                if (const PICO_STATUS res = scope._instance.getValuesBulk(&noOfSamples, 0U, nCapturesCompleted - 1, 1U, TPSImpl::kRatioNone, overRange.data()); res != PICO_OK) {
                    if (scope._verbose) {
                        std::println("Error: nCapturesCompleted: {}, nCapturesProcessed: {}, noOfSamples: {}, Error: {}: {}", nCapturesCompleted, nCapturesProcessed, noOfSamples, detail::statusToString(res), detail::statusToStringVerbose(res));
                    }
                    return std::unexpected(Error(res));
                };
                constexpr std::size_t                          channels = TPSImpl::kNAnalogChannels + (TPSImpl::kNDigitalChannels > 0UZ ? 1UZ : 0UZ);
                std::array<std::span<const int16_t>, channels> acquisitionData;
                const std::size_t                              captureSize = pre + post;              // layout of `_data`, as registered in `start()`:
                const std::size_t                              channelSize = captureSize * nCaptures; // [channel][capture][sample]
                for (std::size_t i = 0UZ; i < nCapturesCompleted; i++) {
                    std::size_t j = 0;
                    for (auto& chan : scope._channelConfig | std::views::values) {
                        if (chan.enable) {
                            acquisitionData[j] = std::span(scope._data).subspan(j * channelSize + i * captureSize, noOfSamples);
                            ++j;
                        }
                    }
                    if constexpr (TPSImpl::kNDigitalChannels > 0) {
                        if (enableDigital) {
                            const auto lowerBits  = std::span{scope._data}.subspan(j * channelSize + i * captureSize, noOfSamples);
                            const auto higherBits = std::span{scope._data}.subspan((j + 1) * channelSize + i * captureSize, noOfSamples);
                            dataDigital.clear();
                            dataDigital.resize(noOfSamples);
                            for (std::size_t k = 0; k < dataDigital.size(); k++) {
                                dataDigital[k] = static_cast<int16_t>((lowerBits[k] & 0xFF) | ((higherBits[k] << 8) & 0xFF00));
                            }
                            acquisitionData[j] = std::span{dataDigital}.subspan(0, noOfSamples);
                            ++j;
                        }
                    }
                    if (dataHandler) {
                        dataHandler.value()(std::span(acquisitionData).subspan(0, j), overRange[i]);
                    }
                }
                started            = false; // getValuesBulk automatically stops any acquisition that would still be in progress
                ready              = false;
                nCapturesCompleted = 0U;
                nCapturesProcessed = 0U;
                if (scope._running) {
                    std::ignore = start(); // re-arm for next acquisition
                }
            }
            return {};
        }

        std::expected<void, Error> stop() {
            if (started) {
                if (const PICO_STATUS res = scope._instance.driverStop(); res != PICO_OK) {
                    return std::unexpected(Error(res));
                }
                started     = false;
                initialised = false;
            }
            return {};
        }

        std::expected<void, Error> start() {
            if (!started) {
                if (scope._verbose) {
                    std::println("starting triggered acquisition, enableDigital: {}", enableDigital);
                }
                if (!initialised) {
                    auto activeChannels = static_cast<std::size_t>(std::ranges::count_if(scope._channelConfig, [](const auto& ch) { return ch.second.enable; }));
                    activeChannels += enableDigital ? 2 : 0; // The digital ports use 2 buffers for the lower and higher 8 bit
                    if (activeChannels == 0) {               // early return if no channels are active
                        return std::unexpected{Error{"No channels configured"}};
                    }
                    if (auto result = scope.disableChannelsNotAcquired(); !result.has_value()) { // the enabled channels share a capture's memory
                        return result;
                    }
                    int32_t maxSamples = 0;
                    if (const auto status = scope._instance.memorySegments(nCaptures, &maxSamples); status != PICO_OK) {
                        return std::unexpected(Error(status));
                    }
                    if (const auto status = scope._instance.setNoOfCaptures(nCaptures); status != PICO_OK) {
                        return std::unexpected(Error(status));
                    }
                    // initialise data buffers to copy to
                    const std::size_t subsegmentSize       = pre + post;
                    const auto        analogChannels       = std::max(1UZ, static_cast<std::size_t>(std::ranges::count_if(scope._channelConfig, [](const auto& ch) { return ch.second.enable; }))); // none: digital ports only
                    const std::size_t maxSamplesPerChannel = static_cast<std::size_t>(maxSamples) / analogChannels;                                                                                 // a segment's memory is shared by the enabled channels (4824A: exactly; digital ports unverified)
                    if (subsegmentSize > maxSamplesPerChannel) {
                        return std::unexpected{Error{std::format("configured acquisition size (pre+post={}) does not fit into the memory per channel ({} = {} / {} enabled channels) for {} captures", subsegmentSize, maxSamplesPerChannel, maxSamples, analogChannels, nCaptures)}};
                    }
                    const std::size_t segmentSize = subsegmentSize * nCaptures;
                    scope._data.resize(segmentSize * activeChannels);
                    std::size_t j = 0;
                    for (const auto& [i, chan] : std::views::zip(std::views::iota(0UZ), scope._channelConfig | std::views::values)) {
                        if (chan.enable) {
                            for (std::uint32_t segment = 0; segment < nCaptures; segment++) {
                                auto channel     = TPSImpl::kOutputs[i].second;
                                auto bufferStart = scope._data.data() + j * segmentSize + segment * subsegmentSize;
                                auto ratio       = TPSImpl::kRatioNone;
                                if (const PICO_STATUS res = scope._instance.setDataBuffer(channel, bufferStart, static_cast<int32_t>(subsegmentSize), segment, ratio); res != PICO_OK) {
                                    return std::unexpected(Error(res));
                                }
                            }
                            j++;
                        }
                    }
                    if constexpr (TPSImpl::kNDigitalChannels > 0) {
                        if (enableDigital || std::holds_alternative<unsigned int>(scope._triggerConfig.source)) {
                            const std::int16_t digitalThreshold = detail::toLogicLevel(std::holds_alternative<unsigned int>(scope._triggerConfig.source) ? scope._triggerConfig.threshold : 1.5f);
                            if (scope._verbose) {
                                std::println("enable digital ports with threshold of {}", digitalThreshold);
                            }
                            if (const auto status = scope._instance.setDigitalPorts(true, digitalThreshold); status != PICO_OK) {
                                return std::unexpected(Error{status});
                            }
                        } else {
                            if (const auto status = scope._instance.setDigitalPorts(false, 0U); status != PICO_OK) {
                                return std::unexpected(Error{status});
                            }
                        }
                        if (enableDigital) {
                            for (std::size_t i = 0; i < 2; i++) {
                                for (std::uint32_t segment = 0; segment < nCaptures; segment++) {
                                    auto bufferStart = scope._data.data() + j * segmentSize + segment * subsegmentSize;
                                    if (const PICO_STATUS res = scope._instance.setDataBuffer(static_cast<typename TPSImpl::ChannelType>(TPSImpl::kDigiPort0 + i), bufferStart, static_cast<int32_t>(subsegmentSize), segment, TPSImpl::kRatioNone); res != PICO_OK) {
                                        return std::unexpected(Error(res));
                                    }
                                }
                                j++;
                            }
                        } else {
                            std::vector<std::int16_t>{}.swap(dataDigital); // free the memory used to store the digital data
                        }
                    }
                    // update maximum value
                    if (const PICO_STATUS res = scope._instance.maximumValue(&scope._maxValue); res != PICO_OK) {
                        return std::unexpected(Error(res));
                    }
                    initialised = true;
                }
                const auto timebaseRes = scope._instance.convertSampleRateToTimebase(freq);
                if (!timebaseRes) {
                    return std::unexpected(timebaseRes.error());
                }
                int32_t           timeIndisposedMs;
                static auto       redirector = [](int16_t, PICO_STATUS, void* vobj) { static_cast<decltype(this)>(vobj)->callback(); };
                const PICO_STATUS res        = scope._instance.runBlock(                   //
                    static_cast<int32_t>(pre), static_cast<int32_t>(post),          // pre- and post-samples to capture around the trigger
                    timebaseRes->timebase,                                          //
                    &timeIndisposedMs,                                              // returns the time spent in acquisition without waiting for timers and delays
                    0,                                                              // starting segment index
                    static_cast<typename TPSImpl::BlockReadyType>(redirector), this // callback to be called once acquisition has completed and the void* pointer passed to it
                );
                if (res != PICO_OK) {
                    return std::unexpected(Error(res));
                }
                actualFreq = timebaseRes->actualFreq;
                started    = true;
                if (scope._verbose) {
                    std::println("started triggered acquisition");
                }
            }
            return {};
        }

        std::expected<void, Error> restart() {
            if (const auto res = stop(); !res.has_value()) {
                return res;
            }
            if (const auto res = start(); !res.has_value()) {
                return res;
            }
            return {};
        }

        ~TriggeredAcquisitionContext() {
            if (const auto ret = stop(); !ret) {
                scope._lastError = ret.error();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1}); // Wait for the driver to actually stop
            // This is quite ugly. However, since the driver callback only takes a void* ptr there is no way to manage the lifetime for anything to communicate
            // to the running thread that the picoscope is already deconstructed and the buffer does not exist any more.
        }
    };

    using ContextVariant = std::variant<std::monostate, StreamingAcquisitionContext, TriggeredAcquisitionContext>;
    std::string          _serial;
    bool                 _verbose = false;
    ContextVariant       _activeContext{std::monostate{}};
    TPSImpl              _instance; // mainly stores the handle
    std::vector<int16_t> _data;     // data buffer used by the picoscope to store acquisition data
    AcquisitionMode      _acquisitionMode = AcquisitionMode::Streaming;

    using ChannelConfigType = std::array<std::pair<bool, ChannelConfig>, TPSImpl::kNAnalogChannels>;
    ChannelConfigType _channelConfig{};
    TriggerConfig     _triggerConfig;
    bool              _restartAcquisition = false;
    bool              _running            = true;

    static constexpr std::size_t          kMaxErrors   = 3UZ;                            // retries before `poll()` gives up
    static constexpr auto                 kRetryPeriod = std::chrono::milliseconds(500); // the wait between retries
    std::size_t                           _errorCount  = 0;                              // store the performed retries in case of function failures
    std::chrono::steady_clock::time_point _lastTry;                                      // saves the timestamp of the last failed attempt.
    std::optional<Error>                  _lastError{};                                  // stores the last error when talking to the driver

    std::int16_t _maxValue = std::numeric_limits<std::int16_t>::max();

    DeviceInformation _info;

    OpeningContext _openingContext{}; // declared last: its constructor polls the driver through `_instance` and may fill `_info`

    std::expected<void, Error> setChannel(const std::size_t id, ChannelConfig config) {
        if (!_openingContext.ready() || std::holds_alternative<std::monostate>(_activeContext)) {
            return std::unexpected(Error("Trying to set channel on picoscope that is not yet started"));
        }
        if (id >= TPSImpl::kOutputs.size()) {
            return std::unexpected(Error(std::format("Invalid channel id {}", id)));
        }
        auto       chan     = TPSImpl::kOutputs[id].second;
        const auto coupling = TPSImpl::convertToCoupling(config.coupling);
        if (!coupling) {
            return std::unexpected(coupling.error());
        }
        typename TPSImpl::RangeType rng = toRangeEnum(config.range).value();
        if (const PICO_STATUS status = _instance.setChannel(chan, config.enable, coupling.value(), rng, config.offset); status != PICO_OK) {
            if (!config.enable && status == PICO_INVALID_CHANNEL) {
                return {}; // a smaller model of the family lacks the channel
            }
            return std::unexpected(Error(std::format("setting channel {} to {}: {}: {}", magic_enum::enum_name(TPSImpl::kOutputs[id].first), magic_enum::enum_name(config.range), detail::statusToString(status), detail::statusToStringVerbose(status))));
        }
        return {};
    }

    std::expected<void, Error> setTrigger(TriggerConfig config) {
        if (!_openingContext.ready()) {
            return std::unexpected(Error("Trying to set trigger on picoscope that is not yet started"));
        }
        if (std::holds_alternative<ChannelName>(config.source)) { // analog trigger
            auto chan = toChannelEnum(std::get<ChannelName>(config.source));
            if (!chan.has_value()) {
                return std::unexpected(chan.error());
            }
            const auto direction = TPSImpl::convertToThresholdDirection(config.direction);
            if (!direction) {
                return std::unexpected(direction.error());
            }
            const auto  sourceIdx = static_cast<std::size_t>(std::get<ChannelName>(config.source));
            const float range     = sourceIdx < TPSImpl::kNAnalogChannels ? toAnalogChannelRangeValue(_channelConfig[sourceIdx].second.range) : 5.f; // EXTERNAL/AUX: ±5 V
            const auto  counts    = static_cast<std::int16_t>(std::lround(std::clamp(config.threshold / range, -1.f, 1.f) * static_cast<float>(_maxValue)));
            if (const PICO_STATUS res = _instance.setSimpleTrigger(true, chan.value(), counts, direction.value(), config.delay, config.auto_trigger_ms); res != PICO_OK) {
                return std::unexpected(Error{res});
            }
            if (_verbose) {
                std::println("configured analog trigger: {} {} {} {} {}", magic_enum::enum_name(std::get<ChannelName>(config.source)), magic_enum::enum_name(config.direction), config.threshold, config.delay, config.auto_trigger_ms);
            }
            return {};
        }
        if (std::holds_alternative<uint>(config.source)) { // digital trigger
            if constexpr (TPSImpl::kNDigitalChannels > 0UZ) {
                uint digitalPin = std::get<uint>(config.source);
                if (_verbose) {
                    std::println("setting up digital trigger for D{}", digitalPin);
                }
                if (digitalPin >= TPSImpl::kNDigitalChannels) {
                    if (_verbose) {
                        std::println("Configured digital trigger pin {} out of range [0, {}]", digitalPin, TPSImpl::kNDigitalChannels);
                    }
                    return std::unexpected(Error{std::format("Configured digital trigger pin {} out of range [0, {}]", digitalPin, TPSImpl::kNDigitalChannels)});
                }
                if (const PICO_STATUS res = _instance.setTriggerDigitalPort(digitalPin, config.direction); res != PICO_OK) {
                    if (_verbose) {
                        std::println("error setting up digital trigger for D{}: {}: {}", digitalPin, detail::statusToString(res), detail::statusToStringVerbose((res)));
                    }
                    return std::unexpected(Error{res});
                }
                if (_verbose) {
                    std::println("configured digital trigger");
                }
                return {};
            } else {
                if (_verbose) {
                    std::println("tried to set up digital trigger but scope has no digital inputs");
                }
                return std::unexpected(Error{"Picoscope model does not support digital triggers"});
            }
        }
        if (_verbose) {
            std::println("clearing all triggers");
        }
        return disableTrigger();
    }

    std::expected<void, Error> disableChannelsNotAcquired() { // the device powers up with every channel enabled; a channel left at its default configuration is never set
        for (const auto& [id, chan] : std::views::zip(std::views::iota(0UZ), _channelConfig | std::views::values)) {
            if (!chan.enable) {
                if (auto result = setChannel(id, chan); !result.has_value()) {
                    return result;
                }
            }
        }
        return {};
    }

    std::expected<void, Error> disableTrigger() {
        const auto direction = _instance.convertToThresholdDirection(TriggerDirection::Rising);
        if (!direction) {
            return std::unexpected(direction.error());
        }
        if (const auto status = _instance.setSimpleTrigger(false, TPSImpl::kOutputs[0].second, 0, direction.value(), 0 /* delay */, 0 /* auto trigger */); status != PICO_OK) {
            return std::unexpected(Error{status});
        }
        return {};
    }

public:
    static std::expected<typename TPSImpl::ChannelType, Error> toChannelEnum(ChannelName chan) {
        for (auto& [globalEnum, deviceEnum] : TPSImpl::kOutputs) {
            if (globalEnum == chan) {
                return deviceEnum;
            }
        }
        return std::unexpected(Error(std::format("Channel not found ({})", chan)));
    }

    static std::expected<typename TPSImpl::RangeType, Error> toRangeEnum(AnalogChannelRange range) {
        for (auto& [globalEnum, deviceEnum] : TPSImpl::kRanges) {
            if (globalEnum == range) {
                return deviceEnum;
            }
        }
        return std::unexpected(Error(std::format("Range {} is not supported by device", magic_enum::enum_name(range))));
    }

    explicit PicoscopeWrapper(const std::string_view serial, bool verbose) : _serial{serial}, _verbose{verbose}, _openingContext{*this} {}

    ~PicoscopeWrapper() {
        _activeContext.template emplace<std::monostate>(); // stop currently running acquisition
        if (const PICO_STATUS ret = _instance.closeUnit(); ret != PICO_OK) {
            _lastError = Error{ret};
        }
    }

    void startStreamingAcquisition(float freq, bool enableDigital = false) { _activeContext.template emplace<StreamingAcquisitionContext>(*this, freq, enableDigital); }

    void startTriggeredAcquisition(float freq, std::size_t pre, std::size_t post, std::size_t nCaptures, const std::function<void()>& callback, bool enableDigital = false) { _activeContext.template emplace<TriggeredAcquisitionContext>(*this, freq, pre, post, nCaptures, callback, enableDigital); }

    void stopAcquisition() { _activeContext.template emplace<std::monostate>(); }

    std::expected<void, Error> handleError(const Error& error) {
        _lastError = error;
        ++_errorCount;
        _lastTry = std::chrono::steady_clock::now();
        if (_verbose) {
            std::println("error occurred({}): {}:{}", _errorCount, _lastError->getError(), _lastError->getDescription());
        }
        return std::unexpected(error); // every failure reaches the caller; `poll()` retries after `kRetryPeriod` until `retriesExhausted()`
    }

    /// `poll()` has given up: the last error repeats until the wrapper is replaced
    [[nodiscard]] bool retriesExhausted() const { return _errorCount > kMaxErrors; }

    std::expected<void, Error> poll(const HandlerT& fn = std::nullopt) {
        if (_errorCount > kMaxErrors) {
            return std::unexpected(_lastError.value_or(Error("unknown error")));
        }
        if (_lastTry + kRetryPeriod > std::chrono::steady_clock::now()) {
            return {}; // wait for some time before retrying operation
        }
        if (auto result = _openingContext.poll(); !result.has_value()) {
            return handleError(result.error()); // error checking opening progress
        } else if (!*result) {
            _errorCount = 0;
            return {}; // scope has not yet finished opening
        }
        std::size_t i = 0UZ;
        for (auto& [modified, chan] : _channelConfig) {
            if (modified) {
                if (auto result = setChannel(i, chan); !result.has_value()) {
                    return handleError(result.error());
                }
                modified            = false;
                _restartAcquisition = true;
            }
            i++;
        }
        if (_triggerConfig.modified) {
            if (_verbose) {
                std::println("configuring trigger");
            }
            if (auto result = setTrigger(_triggerConfig); !result.has_value()) {
                if (_verbose) {
                    std::println("error configuring trigger");
                }
                return handleError(result.error());
            }
            _triggerConfig.modified = false;
            _restartAcquisition     = true;
            if (_verbose) {
                std::println("configured trigger");
            }
        }
        if (!_openingContext.ready()) {
            _errorCount = 0;
            return {}; // acquisition not yet started
        }
        if (std::holds_alternative<StreamingAcquisitionContext>(_activeContext)) {
            const auto result = std::get<StreamingAcquisitionContext>(_activeContext).poll(fn);
            if (!result.has_value()) {
                return handleError(result.error());
            }
            _errorCount = 0;
            return result;
        }
        if (std::holds_alternative<TriggeredAcquisitionContext>(_activeContext)) {
            const auto result = std::get<TriggeredAcquisitionContext>(_activeContext).poll(fn);
            if (!result.has_value()) {
                return handleError(result.error());
            }
            _errorCount = 0;
            return result;
        }
        _errorCount = 0;
        return {};
    }

    const DeviceInformation& getDeviceInfo() { return _info; }

    /// the device's maximum ADC count (full scale), read when an acquisition starts
    [[nodiscard]] std::int16_t maxValue() const { return _maxValue; }

    /// the sampling rate the driver uses for the running acquisition; 0 until it started
    [[nodiscard]] float actualSampleRate() const {
        return std::visit(
            [](const auto& context) {
                if constexpr (requires { context.actualFreq; }) {
                    return context.actualFreq;
                } else {
                    return 0.f;
                }
            },
            _activeContext);
    }

    [[nodiscard]] const std::optional<Error>& getLastError() const { return _lastError; };

    bool ready() { return _openingContext.ready(); }

    std::vector<ChannelName> getChannelIds() {
        return TPSImpl::kOutputs                                                                                  //
               | std::views::transform([](const auto& out) -> ChannelName { return std::get<ChannelName>(out); }) //
               | std::views::take(TPSImpl::kNAnalogChannels)                                                      //
               | std::ranges::to<std::vector>();
    }

    [[nodiscard]] const ChannelConfig& getChannelConfig(std::size_t id) const { return _channelConfig[id].second; };

    void configureChannel(std::size_t id, ChannelConfig chan) {
        const bool modified = _channelConfig[id].first || _channelConfig[id].second != chan;
        _channelConfig[id]  = {modified, chan};
    }

    [[nodiscard]] const TriggerConfig& getTriggerConfig() const { return _triggerConfig; };

    void configureTrigger(TriggerConfig config) {
        config.modified = _triggerConfig.modified || _triggerConfig != config;
        _triggerConfig  = config;
    }

    void setPaused(const bool value) { _running = !value; }

    std::size_t convertToOutputIndex(const std::string_view name) {
        for (std::size_t i = 0; i < TPSImpl::kOutputs.size(); i++) {
            if (TPSImpl::kOutputs[i].first == toChannel(name)) {
                return i;
            }
        }
        return std::numeric_limits<std::size_t>::max();
    }
};

/**
 * Type erased Wrapper (mainly used for interactive demo).
 */
class PicoscopeDynamicWrapperBase {
public:
    virtual ~PicoscopeDynamicWrapperBase()                                                                                                                                                                = default;
    virtual std::expected<void, Error>                poll(std::optional<std::function<void(std::span<std::span<const std::int16_t>>, int16_t)>> fn)                                                      = 0;
    virtual std::vector<ChannelName>                  getChannelIds()                                                                                                                                     = 0;
    [[nodiscard]] virtual const ChannelConfig&        getChannelConfig(std::size_t) const                                                                                                                 = 0;
    virtual void                                      configureChannel(std::size_t, ChannelConfig)                                                                                                        = 0;
    [[nodiscard]] virtual const TriggerConfig&        getTriggerConfig() const                                                                                                                            = 0;
    virtual void                                      configureTrigger(TriggerConfig config)                                                                                                              = 0;
    [[nodiscard]] virtual const std::optional<Error>& getLastError() const                                                                                                                                = 0;
    virtual bool                                      ready()                                                                                                                                             = 0;
    virtual const DeviceInformation&                  getDeviceInfo()                                                                                                                                     = 0;
    [[nodiscard]] virtual std::int16_t                maxValue() const                                                                                                                                    = 0;
    virtual void                                      startStreamingAcquisition(float freq, bool enableDigital)                                                                                           = 0;
    virtual void                                      startTriggeredAcquisition(float freq, std::size_t pre, std::size_t post, std::size_t nCaptures, std::function<void()> callback, bool enableDigital) = 0;
    virtual void                                      stopAcquisition()                                                                                                                                   = 0;
};
template<PicoscopeImplementationLike TPSImplementation>
class PicoscopeDynamicWrapper final : public PicoscopeDynamicWrapperBase {
public:
    PicoscopeWrapper<TPSImplementation> instance;
    explicit PicoscopeDynamicWrapper(std::string_view serial, bool verbose) : instance{serial, verbose} {};
    ~PicoscopeDynamicWrapper() override = default;
    std::expected<void, Error>                poll(std::optional<std::function<void(std::span<std::span<const std::int16_t>>, int16_t)>> fn) override { return instance.poll(fn); }
    std::vector<ChannelName>                  getChannelIds() override { return instance.getChannelIds(); };
    [[nodiscard]] const ChannelConfig&        getChannelConfig(std::size_t id) const override { return instance.getChannelConfig(id); };
    void                                      configureChannel(std::size_t id, ChannelConfig config) override { return instance.configureChannel(id, config); };
    [[nodiscard]] const TriggerConfig&        getTriggerConfig() const override { return instance.getTriggerConfig(); };
    void                                      configureTrigger(TriggerConfig config) override { return instance.configureTrigger(config); };
    [[nodiscard]] const std::optional<Error>& getLastError() const override { return instance.getLastError(); };
    bool                                      ready() override { return instance.ready(); };
    const DeviceInformation&                  getDeviceInfo() override { return instance.getDeviceInfo(); }
    [[nodiscard]] std::int16_t                maxValue() const override { return instance.maxValue(); }
    void                                      startStreamingAcquisition(float freq, bool enableDigital) override { instance.startStreamingAcquisition(freq, enableDigital); }
    void                                      startTriggeredAcquisition(float freq, std::size_t pre, std::size_t post, std::size_t nCaptures, const std::function<void()> callback, bool enableDigital) override { instance.startTriggeredAcquisition(freq, pre, post, nCaptures, callback, enableDigital); }
    void                                      stopAcquisition() override { instance.stopAcquisition(); };
};

} // namespace fair::picoscope
#endif // GR_DIGITIZERS_PICOSCOPEAPI_HPP
