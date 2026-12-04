#ifndef GR_DIGITIZERS_PICOSCOPEAPI_HPP
#define GR_DIGITIZERS_PICOSCOPEAPI_HPP

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <expected>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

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
#include <gnuradio-4.0/Logger.hpp>
#include <gnuradio-4.0/meta/formatter.hpp> // the enum formatter: the wrapper formats its enums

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

/// the input range [V] taken for a request that names none, and for the external and auxiliary inputs: ±5 V
inline constexpr float kDefaultRangeVolts = 5.f;

enum class Coupling {
    DC,     // DC, 1 MOhm
    AC,     // AC, 1 MOhm
    DC_50R, // DC, 50 Ohm (only supported on PS6000)
};

enum class TriggerDirection { Rising, Falling, Low, High };

enum class SignalType { Sine, Square, Triangle, RampUp, RampDown, Sinc, Gaussian, HalfSine, DcVoltage, Arbitrary }; // the signal generator's waveforms every family has; `Arbitrary`: a buffer of samples

enum class SigGenTrigger { None, Software }; // free-running, or a burst per `sigGenSoftwareControl`

enum class TimeUnits { fs, ps, ns, us, ms, s };

enum class ChannelName { A, B, C, D, E, F, G, H, EXTERNAL, AUX };
constexpr std::optional<ChannelName> toChannel(const std::string_view channelName) { return magic_enum::enum_cast<ChannelName>(channelName); }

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

/// the digital ports' logic threshold [V] unless a digital trigger sets one
inline constexpr float kDefaultDigitalThresholdVolts = 1.5f;

/// a family's timebase table: sampling interval `2^n / fastClockHz` for `firstTimebase <= n < firstLinearTimebase`, `(n - linearOffset) / linearClockHz` for `n >= firstLinearTimebase`
struct TimebaseLayout {
    double        fastClockHz;
    std::uint32_t firstTimebase;
    std::uint32_t firstLinearTimebase;
    double        linearClockHz;
    std::int64_t  linearOffset;
};

[[nodiscard]] constexpr double timebaseInterval(const TimebaseLayout& layout, std::uint32_t n) { return n < layout.firstLinearTimebase ? static_cast<double>(1ULL << n) / layout.fastClockHz : static_cast<double>(static_cast<std::int64_t>(n) - layout.linearOffset) / layout.linearClockHz; }

/// the family's fastest sampling rate [Hz]: its first timebase
[[nodiscard]] constexpr float fastestSampleRate(const TimebaseLayout& layout) { return static_cast<float>(1.0 / timebaseInterval(layout, layout.firstTimebase)); }

/// the valid timebase whose sampling interval is nearest to `1 / desiredFreq` (the fastest one for a non-positive rate), with its actual frequency
[[nodiscard]] constexpr TimebaseResult nearestTimebase(const TimebaseLayout& layout, float desiredFreq) {
    constexpr double kMaxTimebase = static_cast<double>(std::numeric_limits<std::uint32_t>::max()); // the driver's 32-bit timebase
    if (!(desiredFreq > 0.f)) {
        return {layout.firstTimebase, fastestSampleRate(layout)};
    }
    const double  desiredInterval = 1.0 / static_cast<double>(desiredFreq);
    const double  linearN         = std::clamp(desiredInterval * layout.linearClockHz + static_cast<double>(layout.linearOffset) + 0.5, static_cast<double>(layout.firstLinearTimebase), kMaxTimebase);
    std::uint32_t best            = static_cast<std::uint32_t>(linearN); // rounded, in range
    const auto    distance        = [&](std::uint32_t n) {
        const double d = timebaseInterval(layout, n) - desiredInterval;
        return d < 0.0 ? -d : d;
    };
    for (std::uint32_t n = layout.firstTimebase; n < layout.firstLinearTimebase; ++n) {
        if (distance(n) < distance(best)) {
            best = n;
        }
    }
    return {best, static_cast<float>(1.0 / timebaseInterval(layout, best))};
}

/// the units of a time interval per second: `interval · unit = 1 s / factor`
inline constexpr std::array<std::pair<TimeUnits, double>, 6> kTimeUnitFactors{{{TimeUnits::fs, 1e15}, {TimeUnits::ps, 1e12}, {TimeUnits::ns, 1e9}, {TimeUnits::us, 1e6}, {TimeUnits::ms, 1e3}, {TimeUnits::s, 1.}}};

[[nodiscard]] constexpr double timeUnitFactor(const TimeUnits unit) {
    const auto it = std::ranges::find(kTimeUnitFactors, unit, &std::pair<TimeUnits, double>::first);
    return it != kTimeUnitFactors.end() ? it->second : 1.;
}

/// the sampling interval in the finest unit whose count fits the driver's `uint32_t`: streaming returns the actual interval in the
/// requested unit, and in ps every family's sampling grid is exact (in ns the 4824A reports 12037.5 ns as 12037 ns: 40 ppm)
[[nodiscard]] constexpr TimeInterval convertSampleRateToTimeInterval(const float sampleRate) {
    constexpr double kMaxCount = static_cast<double>(std::numeric_limits<std::uint32_t>::max());
    if (sampleRate > 0.f) {
        for (const auto& [unit, factor] : kTimeUnitFactors | std::views::filter([](const auto& entry) { return entry.first != TimeUnits::fs && entry.first != TimeUnits::s; })) { // ps … ms
            if (const double count = factor / static_cast<double>(sampleRate); count <= kMaxCount) {
                return {unit, static_cast<std::uint32_t>(count)};
            }
        }
    }
    return {TimeUnits::ms, static_cast<std::uint32_t>(kMaxCount)}; // the slowest interval the driver can be asked for
}

[[nodiscard]] constexpr float convertTimeIntervalToSampleRate(const TimeInterval timeInterval) { return timeInterval.interval == 0 ? 1.f : static_cast<float>(timeUnitFactor(timeInterval.unit) / static_cast<double>(timeInterval.interval)); }

/// the driver's value for `type` in a family's `kWaveTypes` table; the built-in waveforms only (not `Arbitrary`)
template<typename TWaveType, std::size_t N>
[[nodiscard]] constexpr std::optional<TWaveType> toWaveType(const std::array<std::pair<SignalType, TWaveType>, N>& table, const SignalType type) {
    if (const auto it = std::ranges::find(table, type, &std::pair<SignalType, TWaveType>::first); it != table.end()) {
        return it->second;
    }
    return std::nullopt;
}

/// the trigger time stamps of the captures `fromSegmentIndex`…`toSegmentIndex`, one per capture into `samples`, from the family's
/// `GetTriggerInfoBulk`; a capture's own failed status (e.g. a counter reset) fails the call
template<typename TInfo>
[[nodiscard]] PICO_STATUS captureTimestamps(PICO_STATUS (*getTriggerInfoBulk)(std::int16_t, TInfo*, std::uint32_t, std::uint32_t), std::int16_t handle, std::uint32_t fromSegmentIndex, std::uint32_t toSegmentIndex, std::span<std::uint64_t> samples) {
    std::vector<TInfo> info(toSegmentIndex - fromSegmentIndex + 1U);
    const PICO_STATUS  status = getTriggerInfoBulk(handle, info.data(), fromSegmentIndex, toSegmentIndex);
    std::ranges::transform(info, samples.begin(), &TInfo::timeStampCounter);
    const auto failed = std::ranges::find_if(info, [](const TInfo& entry) { return entry.status != PICO_OK; });
    return status != PICO_OK || failed == info.end() ? status : failed->status;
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
    { T::convertToCoupling(std::declval<Coupling>()) } -> std::same_as<std::expected<typename T::CouplingType, Error>>;
    { T::kOutputs[0UZ].second } -> std::convertible_to<typename T::ChannelType>;
    { T::kRanges[0UZ].second } -> std::convertible_to<typename T::RangeType>;
    { picoScopeImpl.openUnitAsync(&i16, std::string{}) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.openUnitProgress(&i16, &i16) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.getNoOfCaptures(&ui32) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.getUnitInfo(std::declval<std::int8_t*>(), i16, &i16, std::declval<PICO_INFO>()) } -> std::same_as<PICO_STATUS>;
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
    { picoScopeImpl.setSigGenBuiltIn(i32, ui32, std::declval<SignalType>(), .0, ui32, std::declval<SigGenTrigger>()) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.setSigGenArbitrary(i32, ui32, ui32, std::declval<std::span<int16_t>>(), ui32, std::declval<SigGenTrigger>()) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.sigGenFrequencyToPhase(.0, ui32, &ui32) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.sigGenArbitraryMinMaxValues(&i16, &i16, &ui32, &ui32) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.sigGenSoftwareControl(i16) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.runBlock(i32, i32, ui32, &i32, ui32, std::declval<typename T::BlockReadyType>(), nullptr) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.isReady(&i16) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.getNoOfProcessedCaptures(&ui32) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.getValuesBulk(&ui32, ui32, ui32, ui32, std::declval<typename T::RatioModeType>(), &i16) } -> std::same_as<PICO_STATUS>;
    { picoScopeImpl.getStreamingLatestValues(std::declval<typename T::StreamingReadyType>(), nullptr) } -> std::same_as<PICO_STATUS>;
    requires(T::kNDigitalChannels == 0UZ) || requires(std::int16_t level) {
        { picoScopeImpl.setDigitalPorts(level, level) } -> std::same_as<PICO_STATUS>;
        { picoScopeImpl.setTriggerDigitalPort(0U, std::declval<TriggerDirection>()) } -> std::same_as<PICO_STATUS>;
    };
};

namespace detail {
inline constexpr std::size_t kStreamingChunkBaseSamples = 16384UZ; // the chunk's samples per channel up to `kStreamingChunkRateStepHz`
inline constexpr double      kStreamingChunkRateStepHz  = 1e6;     // the chunk grows by `kStreamingChunkBaseSamples` per started step of the sample rate

/// samples per channel one streaming poll can fetch at most (the driver's overview buffer): ≥ 16 ms of data
inline constexpr std::size_t kDriverRetries     = 3UZ;                            // after a driver error: retries before the block gives up
inline constexpr auto        kDriverRetryPeriod = std::chrono::milliseconds(500); // the wait before each

[[nodiscard]] inline std::int64_t nowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

[[nodiscard]] inline std::size_t streamingChunkSamples(float sampleRate) { return kStreamingChunkBaseSamples * std::max(1UZ, static_cast<std::size_t>(std::ceil(static_cast<double>(sampleRate) / kStreamingChunkRateStepHz))); }
} // namespace detail

/// the smallest input range of the model at or above `requested` [V], its largest when none is, ±5 V for a value that is not a range
template<PicoscopeImplementationLike TPSImpl>
[[nodiscard]] float supportedRange(float requested) {
    if (!(requested > 0.f)) {
        return kDefaultRangeVolts;
    }
    const auto ranges    = TPSImpl::kRanges | std::views::keys | std::views::transform(toAnalogChannelRangeValue);
    auto       atOrAbove = ranges | std::views::filter([requested](float range) { return range >= requested * (1.f - 1e-6f); }); // a value parsed from text may miss the table's float by an ulp
    return atOrAbove.empty() ? std::ranges::max(ranges) : std::ranges::min(atOrAbove);
}

struct DeviceInformation {
    std::string model;
    std::string serial;
    std::string hardwareVersion;
    bool        digitalPorts = false; // the family's digital inputs: only its mixed-signal models have them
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

    bool operator==(const TriggerConfig& other) const = default;
};

/**
 * One PicoScope unit, shared by every block that names its serial (an acquisition and a signal generator): the driver handle,
 * its asynchronous open, and the lock every driver call holds (the driver accepts one call at a time, `PICO_DRIVER_FUNCTION`).
 * The lock is the family's: every unit of one driver library shares it, since the one-call rule is not known to hold per handle
 * (unmeasured with two PicoScopes in one process). A driver callback must not take `mutex`. Found through `detail::UnitRegistry`;
 * the last holder closes the unit.
 */
/// a generator setting as the driver takes it: a built-in waveform, or `Arbitrary` samples played at `deltaPhase`; the default is
/// the output at 0 V
struct GeneratorSetting {
    std::int32_t              offsetMicroVolts = 0;
    std::uint32_t             pkToPkMicroVolts = 0U;
    SignalType                type             = SignalType::DcVoltage;
    double                    frequency        = 0.0; // built-in: periods per second
    std::vector<std::int16_t> samples{};              // Arbitrary
    std::uint32_t             deltaPhase = 0U;        // Arbitrary: the phase step per DAC sample
    std::uint32_t             shots      = 0U;        // periods per software trigger; 0: continuous
    SigGenTrigger             trigger    = SigGenTrigger::None;

    template<typename TDriver>
    [[nodiscard]] PICO_STATUS applyTo(TDriver& driver) {
        return type == SignalType::Arbitrary ? driver.setSigGenArbitrary(offsetMicroVolts, pkToPkMicroVolts, deltaPhase, samples, shots, trigger) //
                                             : driver.setSigGenBuiltIn(offsetMicroVolts, pkToPkMicroVolts, type, frequency, shots, trigger);
    }
};

template<PicoscopeImplementationLike TPSImpl>
struct PicoscopeUnit {
    static std::mutex& libraryMutex() {
        static auto* familyMutex = new std::mutex; // intentionally leaked: outlives every unit
        return *familyMutex;
    }

    std::mutex&                     mutex = libraryMutex();
    TPSImpl                         driver{};
    std::string                     serial; // as requested; empty: the first unit the driver finds
    DeviceInformation               info;
    std::int16_t                    maxValue     = std::numeric_limits<std::int16_t>::max();
    std::int16_t                    openStatus   = 0;
    std::int16_t                    openProgress = 0;
    std::int16_t                    openComplete = 0;
    bool                            infoRead     = false; // `maxValue` and `info`, read once the open completed
    bool                            acquiring    = false; // an acquisition (`PicoscopeWrapper`) holds the unit
    bool                            generating   = false; // a signal generator (`PicoscopeSignalGenerator`) holds the unit
    std::optional<GeneratorSetting> pendingGenerator;     // a generator setting the driver refuses while acquiring (`PICO_BUSY`; 4824A: any change of the setting in effect): applied while the acquisition pauses, or once it stopped
    std::optional<PICO_STATUS>      generatorStatus;      // the outcome of the pending setting, for the generator

    explicit PicoscopeUnit(std::string_view serial_) : serial(serial_) {}
    PicoscopeUnit(const PicoscopeUnit&)            = delete;
    PicoscopeUnit& operator=(const PicoscopeUnit&) = delete;
    ~PicoscopeUnit() {
        if (opened()) {                  // an open that never completed has no handle to close
            std::lock_guard lock(mutex); // another unit of the family may be in the driver
            std::ignore = driver.closeUnit();
        }
    }

    [[nodiscard]] bool opened() const { return openComplete == 1; }
    [[nodiscard]] bool ready() const { return opened() && infoRead; }

    /// a generator setting the driver refused while acquiring, applied while the device is idle: streaming pauses for it, rapid block takes
    /// it before arming (completed captures are never discarded for it); requires the lock
    void applyPendingGenerator() {
        if (pendingGenerator) {
            generatorStatus = pendingGenerator->applyTo(driver);
            pendingGenerator.reset();
        }
    }

    /// the refusal of a block that asks for a role another block holds (`role`: "acquiring" or "generating"); requires the lock
    [[nodiscard]] Error heldByAnother(std::string_view role) const { return Error(std::format("PicoScope '{}' is already {} for another block", serial.empty() ? info.serial : serial, role)); }

    std::expected<bool, Error> pollOpen() {
        if (openStatus != 1) {
            if (const PICO_STATUS ret = driver.openUnitAsync(&openStatus, serial); ret != PICO_OK && ret != PICO_OPEN_OPERATION_IN_PROGRESS) {
                return std::unexpected{Error{ret}};
            }
        }
        if (openStatus == 1 && openComplete != 1) {
            if (const PICO_STATUS ret = driver.openUnitProgress(&openProgress, &openComplete); ret != PICO_OK && ret != PICO_OPEN_OPERATION_IN_PROGRESS) {
                if (ret == PICO_USB3_0_DEVICE_NON_USB3_0_PORT) {
                    gr::log::warning("PicoscopeAPI: the PicoScope is connected to a non-USB3.0 port, switching it into non-USB3.0 power mode (PICO_USB3_0_DEVICE_NON_USB3_0_PORT)");
                }
                if (ret != PICO_POWER_SUPPLY_NOT_CONNECTED && ret != PICO_USB3_0_DEVICE_NON_USB3_0_PORT) {
                    return std::unexpected(Error{ret});
                }
                if (const PICO_STATUS ret2 = driver.changePowerSource(ret); ret2 != PICO_OK) {
                    return std::unexpected(Error{ret2});
                }
            }
        }
        if (opened() && !infoRead) {                                                      // also when the open completed with the power-source status (a 5444B on USB power, measured)
            if (const PICO_STATUS res = driver.maximumValue(&maxValue); res != PICO_OK) { // the trigger threshold needs it before any acquisition
                return std::unexpected(Error(res));
            }
            for (const auto& [key, field] : std::array<std::pair<PICO_INFO, std::string DeviceInformation::*>, 3UZ>{{{PICO_VARIANT_INFO, &DeviceInformation::model}, {PICO_HARDWARE_VERSION, &DeviceInformation::hardwareVersion}, {PICO_BATCH_AND_SERIAL, &DeviceInformation::serial}}}) {
                std::array<std::int8_t, 50> text{};
                std::int16_t                length = 0; // the driver's, with the terminating zero: bounded by the buffer, which a longer value is truncated to
                if (const PICO_STATUS res = driver.getUnitInfo(text.data(), static_cast<std::int16_t>(text.size()), &length, key); res != PICO_OK) {
                    return std::unexpected(Error(res));
                }
                info.*field = std::string(reinterpret_cast<const char*>(text.data()), static_cast<std::size_t>(std::clamp<std::int16_t>(length, 1, static_cast<std::int16_t>(text.size()))) - 1UZ);
            }
            // PicoSDK names the mixed-signal models "… MSO" (5444D MSO); on any other a digital-port call throws out of the C API (5444B)
            info.digitalPorts = TPSImpl::kNDigitalChannels > 0UZ && info.model.contains("MSO");
            infoRead          = true;
        }
        return ready();
    }
};

namespace detail {
/// the units of one family that are held, by serial: the shape of GR4's `soapy::detail::DeviceRegistry`. A block naming a serial while
/// another, given an empty serial, is still opening that PicoScope opens it a second time (the driver refuses): name a shared PicoScope
/// the same way in every block
template<PicoscopeImplementationLike TPSImpl>
struct UnitRegistry {
    static std::mutex& mutex() {
        static auto* registryMutex = new std::mutex; // intentionally leaked: outlives every unit
        return *registryMutex;
    }
    static std::map<std::string, std::weak_ptr<PicoscopeUnit<TPSImpl>>, std::less<>>& units() {
        static auto* held = new std::map<std::string, std::weak_ptr<PicoscopeUnit<TPSImpl>>, std::less<>>; // intentionally leaked
        return *held;
    }

    /// an empty serial takes a held unit of the family, if there is one; a unit opened for an empty serial also answers to the serial it reports
    static std::shared_ptr<PicoscopeUnit<TPSImpl>> findOrOpen(std::string_view serial) {
        std::lock_guard lock(mutex()); // order: registry, then unit
        auto&           held = units();
        std::erase_if(held, [](const auto& entry) { return entry.second.expired(); });
        for (const auto& [key, weak] : held) {
            if (auto unit = weak.lock()) {
                std::lock_guard unitLock(unit->mutex);
                if (serial.empty() || key == serial || unit->info.serial == serial) {
                    return unit;
                }
            }
        }
        auto unit = std::make_shared<PicoscopeUnit<TPSImpl>>(serial);
        held.insert_or_assign(std::string(serial), unit);
        std::lock_guard unitLock(unit->mutex);
        std::ignore = unit->pollOpen(); // starts the asynchronous open
        return unit;
    }
};

/// a block's hold on its unit and, unless another block holds it, on one role of the unit (`&PicoscopeUnit::acquiring` or
/// `::generating`): `release()`, or the destructor, runs `onRelease` while the role is still held, gives the role back, then
/// drops the unit, which closes with its last holder
template<PicoscopeImplementationLike TPSImpl>
struct UnitHold {
    using Role = bool PicoscopeUnit<TPSImpl>::*;

    std::shared_ptr<PicoscopeUnit<TPSImpl>> unit;
    Role                                    role    = nullptr;
    bool                                    claimed = false;   // false: another block holds the role, this one only shares the unit (and reports it when polled)
    void (*onRelease)(PicoscopeUnit<TPSImpl>&)      = nullptr; // with the unit's lock held

    UnitHold() = default;
    UnitHold(std::string_view serial, Role role_, void (*onRelease_)(PicoscopeUnit<TPSImpl>&) = nullptr) : unit(UnitRegistry<TPSImpl>::findOrOpen(serial)), role(role_), onRelease(onRelease_) {
        std::lock_guard lock(unit->mutex); // order: registry (in `findOrOpen`), then unit
        claimed           = !(unit.get()->*role);
        unit.get()->*role = true;
    }
    UnitHold(const UnitHold&)            = delete;
    UnitHold& operator=(const UnitHold&) = delete;
    UnitHold& operator=(UnitHold&& other) noexcept {
        if (this != &other) {
            release();
            unit      = std::exchange(other.unit, nullptr);
            role      = other.role;
            claimed   = std::exchange(other.claimed, false);
            onRelease = other.onRelease;
        }
        return *this;
    }
    ~UnitHold() { release(); }

    void release() noexcept {
        if (const std::shared_ptr<PicoscopeUnit<TPSImpl>> held = std::exchange(unit, nullptr)) { // unlocked before this, possibly the last holder, closes the unit
            std::lock_guard lock(held->mutex);
            if (claimed) {
                if (onRelease != nullptr) {
                    onRelease(*held);
                }
                held.get()->*role = false;
            }
            claimed = false;
        }
    }
};
} // namespace detail

namespace detail {
/// hands acquired data to a `poll()` handler: a callable, an optional one, or `std::nullopt` for none
template<typename THandler, typename... TArgs>
void callHandler(const THandler& handler, TArgs&&... args) {
    if constexpr (std::is_same_v<THandler, std::nullopt_t>) {
        // no handler
    } else if constexpr (requires { handler.has_value(); }) {
        if (handler.has_value()) {
            (*handler)(std::forward<TArgs>(args)...);
        }
    } else {
        handler(std::forward<TArgs>(args)...);
    }
}
} // namespace detail

/**
 * A simple C++ wrapper that abstracts away the picoscope-specific API and provides a simple C++ native API to be used in gnuradio4 blocks.
 * Also includes proper error handling and retry machinery to recover from temporary failures and prevent blocking calls.
 */
template<PicoscopeImplementationLike TPSImpl>
class PicoscopeWrapper {

    static constexpr std::size_t kDigitalPortBuffers = 2UZ; // the digital ports arrive in two driver buffers: the lower and the higher 8 bits
    struct StreamingAcquisitionContext {
        PicoscopeWrapper&         scope;
        bool                      started = false;
        float                     freq;
        float                     actualFreq    = 0.0f;
        bool                      enableDigital = false;
        std::vector<std::int16_t> dataDigital{};

        explicit StreamingAcquisitionContext(PicoscopeWrapper<TPSImpl>& wrapper, const float frequency, const bool digitalEnabled = false) : scope{wrapper}, freq{frequency}, enableDigital{digitalEnabled} {}

        StreamingAcquisitionContext(StreamingAcquisitionContext&)            = delete;
        StreamingAcquisitionContext& operator=(StreamingAcquisitionContext&) = delete;

        template<typename THandler>
        std::expected<void, Error> poll(const THandler& dataHandler) {
            if (scope._restartAcquisition) {
                if (auto res = scope.restartContext(*this); !res.has_value()) {
                    return res;
                }
                scope._restartAcquisition = false;
            }
            if (!started) {
                if (auto res = start(); !res.has_value()) {
                    return res;
                }
            }
            if (scope._pauseStart) { // estimated: the pause's duration at the actual rate
                scope._samplesLostToPauses += static_cast<std::uint64_t>(std::llround(std::chrono::duration<double>(std::chrono::steady_clock::now() - *scope._pauseStart).count() * static_cast<double>(actualFreq)));
                scope._pauseStart.reset();
            }
            struct Ctx {
                StreamingAcquisitionContext& ctx;
                const THandler&              handler;
            } valueContext{*this, dataHandler};
            auto streamingReadyCallback = static_cast<typename TPSImpl::StreamingReadyType>([](int16_t /*handle*/, typename TPSImpl::NSamplesType noOfSamples, uint32_t startIndex, int16_t overflow, uint32_t /*triggerAt*/, int16_t /*triggered*/, int16_t /*autoStop*/, void* vobj) {
                auto                                           dataContext = static_cast<Ctx*>(vobj);
                constexpr std::size_t                          channels    = TPSImpl::kNAnalogChannels + (TPSImpl::kNDigitalChannels > 0UZ ? 1UZ : 0UZ);
                std::array<std::span<const int16_t>, channels> acquisitionData;
                auto                                           activeChannels        = dataContext->ctx.scope.enabledAnalogChannels();
                auto                                           activeChannelsDigital = dataContext->ctx.enableDigital ? kDigitalPortBuffers : 0UZ;
                const std::span<const int16_t>                 dataBuffer            = dataContext->ctx.scope._data;
                const std::size_t                              segmentSize           = dataBuffer.size() / (activeChannels + activeChannelsDigital);
                const std::size_t                              start                 = std::min(static_cast<std::size_t>(startIndex), segmentSize); // the driver's range, bounded once to a channel's segment
                const std::size_t                              nSamples              = std::min(static_cast<std::size_t>(noOfSamples), segmentSize - start);
                for (std::size_t i = 0; i < activeChannels; i++) {
                    acquisitionData[i] = dataBuffer.subspan(i * segmentSize + start, nSamples);
                }
                if constexpr (TPSImpl::kNDigitalChannels > 0) {
                    if (dataContext->ctx.enableDigital) {
                        const auto lowerBits            = dataBuffer.subspan(activeChannels * segmentSize + start, nSamples);
                        const auto higherBits           = dataBuffer.subspan((activeChannels + 1) * segmentSize + start, nSamples);
                        acquisitionData[activeChannels] = mergeDigitalPorts(lowerBits, higherBits, dataContext->ctx.dataDigital);
                        ++activeChannels;
                    }
                }
                detail::callHandler(dataContext->handler, std::span(acquisitionData).subspan(0, activeChannels), overflow);
            });
            if (const PICO_STATUS res = scope._hold.unit->driver.getStreamingLatestValues(streamingReadyCallback, &valueContext); res != PICO_OK && res != PICO_BUSY) { // busy: no data ready yet (a 4824A under load), polled again next time
                return std::unexpected(Error(res));
            } else if (res == PICO_OK) {
                scope._lastFetch = std::chrono::steady_clock::now();
            }
            return {};
        }

        std::expected<void, Error> stop() {
            if (started) {
                if (const PICO_STATUS res = scope._hold.unit->driver.driverStop(); res != PICO_OK) {
                    return std::unexpected(Error(res));
                }
                started = false;
            }
            return {};
        }

        std::expected<void, Error> start() {
            if (!started) {
                auto activeChannels = scope.enabledAnalogChannels();
                activeChannels += enableDigital ? kDigitalPortBuffers : 0UZ;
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
                scope._data.resize(activeChannels * detail::streamingChunkSamples(std::min(freq, TPSImpl::kMaxSampleRate))); // the driver samples no faster
                const std::size_t segmentSize = scope._data.size() / activeChannels;
                std::size_t       j           = 0;
                for (const auto& [output, chan] : std::views::zip(TPSImpl::kOutputs, scope._channelConfig | std::views::transform(&Staged<ChannelConfig>::config))) {
                    if (chan.enable) {
                        auto channel = output.second;
                        ;
                        auto bufferStart = scope._data.data() + j * segmentSize;
                        if (const PICO_STATUS res = scope._hold.unit->driver.setDataBuffer(channel, bufferStart, static_cast<int32_t>(segmentSize), TPSImpl::kRatioNone); res != PICO_OK) {
                            return std::unexpected(Error(res));
                        }
                        j++;
                    }
                }
                if constexpr (TPSImpl::kNDigitalChannels > 0) {
                    if (auto result = scope.configureDigitalPorts(enableDigital); !result.has_value()) {
                        return result;
                    }
                    if (enableDigital) {
                        for (std::size_t i = 0; i < 2; i++) {
                            auto bufferStart = scope._data.data() + j * segmentSize;
                            if (const PICO_STATUS res = scope._hold.unit->driver.setDataBuffer(static_cast<typename TPSImpl::ChannelType>(TPSImpl::kDigiPort0 + i), bufferStart, static_cast<int32_t>(segmentSize), TPSImpl::kRatioNone); res != PICO_OK) {
                                return std::unexpected(Error(res));
                            }
                            j++;
                        }
                    } else {
                        std::vector<std::int16_t>{}.swap(dataDigital); // free the memory used to store the digital data
                    }
                }
                if (auto result = scope.refreshMaxValue(); !result.has_value()) {
                    return result;
                }
                std::int32_t memorySamples = 0; // one segment: the whole memory is the streaming FIFO (a rapid block may have split it)
                if (const PICO_STATUS res = scope._hold.unit->driver.memorySegments(1U, &memorySamples); res != PICO_OK) {
                    return std::unexpected(Error(res));
                }
                scope._streamingFifoSamples    = static_cast<std::uint64_t>(memorySamples) / activeChannels; // shared by the enabled channels (4824A: as for a segment; the digital ports' two buffers unverified)
                auto              timeInterval = detail::convertSampleRateToTimeInterval(freq);
                const PICO_STATUS res          = scope._hold.unit->driver.runStreaming( //
                    &timeInterval.interval,                                    // in: desired interval, out: actual interval
                    TPSImpl::convertTimeUnits(timeInterval.unit),              // time unit of the interval
                    0, static_cast<uint32_t>(segmentSize),                     // pre-trigger-samples (unused) and post-trigger-samples
                    false,                                                     // autoStop
                    1, scope._hold.unit->driver.kRatioNone,                    // downsampling ratio and mode
                    static_cast<uint32_t>(segmentSize));                       // the size of the overview buffers
                if (res != PICO_OK) {
                    return std::unexpected(Error(res));
                }
                scope._lastFetch = std::chrono::steady_clock::now(); // the device acquires from here on
                actualFreq       = detail::convertTimeIntervalToSampleRate(timeInterval);
                started          = true;
                if (scope._verbose) {
                    std::println("actualFreq:{}, timeInterval:{}, units:{}", actualFreq, timeInterval.interval, magic_enum::enum_name(timeInterval.unit));
                }
            }
            return {};
        }

        ~StreamingAcquisitionContext() { scope.stopContext(*this); }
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

        /// an arm's block-ready callback: the host time it came at dates that arm's captures only, so one coming after its poll fetched
        /// dates no later arm
        struct ArmReady {
            TriggeredAcquisitionContext* context;
            std::atomic<std::int64_t>    readyNs{0};
        };
        std::array<ArmReady, 2UZ> armReady{{{this}, {this}}};
        std::size_t               nArms = 0UZ;

        explicit TriggeredAcquisitionContext(PicoscopeWrapper<TPSImpl>& wrapper, const float frequency, const std::uint32_t preSamples, const std::uint32_t postSamples, const std::uint32_t captureCount, std::function<void()> fn, const bool digitalEnabled) : scope{wrapper}, freq{frequency}, pre{preSamples}, post{postSamples}, nCaptures{captureCount}, enableDigital{digitalEnabled}, callback{std::move(fn)} {}

        TriggeredAcquisitionContext(TriggeredAcquisitionContext&)            = delete;
        TriggeredAcquisitionContext& operator=(TriggeredAcquisitionContext&) = delete;

        template<typename THandler>
        std::expected<void, Error> poll(const THandler& dataHandler) {
            if (scope._restartAcquisition) {
                std::ignore               = scope.restartContext(*this);
                scope._restartAcquisition = false;
            }
            if (!started) {
                if (scope._running) {
                    scope._hold.unit->applyPendingGenerator(); // not armed: the device takes it
                    if (auto result = start(); !result) {
                        return result;
                    }
                } else {
                    return {};
                }
            }
            if (const PICO_STATUS res = scope._hold.unit->driver.isReady(&ready); res != PICO_OK) {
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
                    if (const PICO_STATUS res = scope._hold.unit->driver.driverStop(); res != PICO_OK) {
                        return std::unexpected(Error(res));
                    };
                }
                if (const PICO_STATUS res = scope._hold.unit->driver.getNoOfCaptures(&nCapturesCompleted); res != PICO_OK) {
                    return std::unexpected(Error(res));
                }
                if (const PICO_STATUS res = scope._hold.unit->driver.getNoOfProcessedCaptures(&nCapturesProcessed); res != PICO_OK) {
                    return std::unexpected(Error(res));
                }
                nCapturesCompleted = std::min(nCapturesCompleted, nCaptures); // bounded once: `_data` holds `nCaptures` captures
                if (!scope._running) {
                    gr::log::debug("PicoscopeAPI: stopped active acquisition: {} captures completed, {} captures processed", nCapturesCompleted, nCapturesProcessed);
                }
                if (nCapturesCompleted == 0U) { // stopped before the first capture completed: nothing to fetch, arm again once running
                    started = false;
                    ready   = false;
                    return {};
                }
                overRange.resize(nCapturesCompleted); // `getValuesBulk` writes one word per capture
                if (const PICO_STATUS res = scope._hold.unit->driver.getValuesBulk(&noOfSamples, 0U, nCapturesCompleted - 1, 1U, TPSImpl::kRatioNone, overRange.data()); res != PICO_OK) {
                    if (scope._verbose) {
                        std::println("Error: nCapturesCompleted: {}, nCapturesProcessed: {}, noOfSamples: {}, Error: {}: {}", nCapturesCompleted, nCapturesProcessed, noOfSamples, detail::statusToString(res), detail::statusToStringVerbose(res));
                    }
                    return std::unexpected(Error(res));
                }
                noOfSamples = std::min(noOfSamples, pre + post); // bounded once: a capture's share of `_data`
                if (const std::int64_t readyNs = armReady[(nArms - 1UZ) % armReady.size()].readyNs.load(std::memory_order_acquire); readyNs > 0) {
                    scope._captureReadyNs = readyNs;
                } else {
                    scope._captureReadyNs.reset();
                }
                scope._captureTimestamps.clear();
                if constexpr (requires(std::span<std::uint64_t> samples) { scope._hold.unit->driver.captureTimestamps(0U, 0U, samples); }) {
                    scope._captureTimestamps.resize(nCapturesCompleted);
                    if (scope._hold.unit->driver.captureTimestamps(0U, nCapturesCompleted - 1, scope._captureTimestamps) != PICO_OK) {
                        scope._captureTimestamps.clear(); // the captures pair as on a model without timestamps
                    }
                }
                constexpr std::size_t                          channels = TPSImpl::kNAnalogChannels + (TPSImpl::kNDigitalChannels > 0UZ ? 1UZ : 0UZ);
                std::array<std::span<const int16_t>, channels> acquisitionData;
                const std::size_t                              captureSize = pre + post;              // layout of `_data`, as registered in `start()`:
                const std::size_t                              channelSize = captureSize * nCaptures; // [channel][capture][sample]
                for (std::size_t i = 0UZ; i < nCapturesCompleted; i++) {
                    std::size_t j = 0;
                    for (auto& chan : scope._channelConfig | std::views::transform(&Staged<ChannelConfig>::config)) {
                        if (chan.enable) {
                            acquisitionData[j] = std::span(scope._data).subspan(j * channelSize + i * captureSize, noOfSamples);
                            ++j;
                        }
                    }
                    if constexpr (TPSImpl::kNDigitalChannels > 0) {
                        if (enableDigital) {
                            const auto lowerBits  = std::span{scope._data}.subspan(j * channelSize + i * captureSize, noOfSamples);
                            const auto higherBits = std::span{scope._data}.subspan((j + 1) * channelSize + i * captureSize, noOfSamples);
                            acquisitionData[j]    = mergeDigitalPorts(lowerBits, higherBits, dataDigital);
                            ++j;
                        }
                    }
                    detail::callHandler(dataHandler, std::span(acquisitionData).subspan(0, j), overRange[i]);
                }
                started            = false; // getValuesBulk automatically stops any acquisition that would still be in progress
                ready              = false;
                nCapturesCompleted = 0U;
                nCapturesProcessed = 0U;
                if (scope._running) {
                    scope._hold.unit->applyPendingGenerator(); // between acquisitions: the device takes it
                    std::ignore = start();                     // re-arm for next acquisition
                }
            }
            return {};
        }

        std::expected<void, Error> stop() {
            if (started) {
                if (const PICO_STATUS res = scope._hold.unit->driver.driverStop(); res != PICO_OK) {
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
                    auto activeChannels = scope.enabledAnalogChannels();
                    activeChannels += enableDigital ? kDigitalPortBuffers : 0UZ;
                    if (activeChannels == 0) { // early return if no channels are active
                        return std::unexpected{Error{"No channels configured"}};
                    }
                    if (auto result = scope.disableChannelsNotAcquired(); !result.has_value()) { // the enabled channels share a capture's memory
                        return result;
                    }
                    int32_t maxSamples = 0;
                    if (const auto status = scope._hold.unit->driver.memorySegments(nCaptures, &maxSamples); status != PICO_OK) {
                        return std::unexpected(Error(status));
                    }
                    if (const auto status = scope._hold.unit->driver.setNoOfCaptures(nCaptures); status != PICO_OK) {
                        return std::unexpected(Error(status));
                    }
                    // initialise data buffers to copy to
                    const std::size_t subsegmentSize       = pre + post;
                    const auto        analogChannels       = std::max(1UZ, scope.enabledAnalogChannels());          // none: digital ports only
                    const std::size_t maxSamplesPerChannel = static_cast<std::size_t>(maxSamples) / analogChannels; // a segment's memory is shared by the enabled channels (4824A: exactly; digital ports unverified)
                    if (subsegmentSize > maxSamplesPerChannel) {
                        return std::unexpected{Error{std::format("configured acquisition size (pre+post={}) does not fit into the memory per channel ({} = {} / {} enabled channels) for {} captures", subsegmentSize, maxSamplesPerChannel, maxSamples, analogChannels, nCaptures)}};
                    }
                    const std::size_t segmentSize = subsegmentSize * nCaptures;
                    scope._data.resize(segmentSize * activeChannels);
                    std::size_t j = 0;
                    for (const auto& [i, chan] : std::views::zip(std::views::iota(0UZ), scope._channelConfig | std::views::transform(&Staged<ChannelConfig>::config))) {
                        if (chan.enable) {
                            for (std::uint32_t segment = 0; segment < nCaptures; segment++) {
                                auto channel     = TPSImpl::kOutputs[i].second;
                                auto bufferStart = scope._data.data() + j * segmentSize + segment * subsegmentSize;
                                auto ratio       = TPSImpl::kRatioNone;
                                if (const PICO_STATUS res = scope._hold.unit->driver.setDataBuffer(channel, bufferStart, static_cast<int32_t>(subsegmentSize), segment, ratio); res != PICO_OK) {
                                    return std::unexpected(Error(res));
                                }
                            }
                            j++;
                        }
                    }
                    if constexpr (TPSImpl::kNDigitalChannels > 0) {
                        if (auto result = scope.configureDigitalPorts(enableDigital); !result.has_value()) {
                            return result;
                        }
                        if (enableDigital) {
                            for (std::size_t i = 0; i < 2; i++) {
                                for (std::uint32_t segment = 0; segment < nCaptures; segment++) {
                                    auto bufferStart = scope._data.data() + j * segmentSize + segment * subsegmentSize;
                                    if (const PICO_STATUS res = scope._hold.unit->driver.setDataBuffer(static_cast<typename TPSImpl::ChannelType>(TPSImpl::kDigiPort0 + i), bufferStart, static_cast<int32_t>(subsegmentSize), segment, TPSImpl::kRatioNone); res != PICO_OK) {
                                        return std::unexpected(Error(res));
                                    }
                                }
                                j++;
                            }
                        } else {
                            std::vector<std::int16_t>{}.swap(dataDigital); // free the memory used to store the digital data
                        }
                    }
                    if (auto result = scope.refreshMaxValue(); !result.has_value()) {
                        return result;
                    }
                    initialised = true;
                }
                const auto timebaseRes = scope._hold.unit->driver.convertSampleRateToTimebase(freq);
                if (!timebaseRes) {
                    return std::unexpected(timebaseRes.error());
                }
                int32_t   timeIndisposedMs;
                ArmReady& arm = armReady[nArms++ % armReady.size()];
                arm.readyNs.store(0, std::memory_order_relaxed);
                static auto redirector = [](int16_t, PICO_STATUS, void* vobj) {
                    auto* readyArm = static_cast<ArmReady*>(vobj);
                    readyArm->readyNs.store(detail::nowNs(), std::memory_order_release);
                    readyArm->context->callback();
                };
                const PICO_STATUS res = scope._hold.unit->driver.runBlock(          //
                    static_cast<int32_t>(pre), static_cast<int32_t>(post),          // pre- and post-samples to capture around the trigger
                    timebaseRes->timebase,                                          //
                    &timeIndisposedMs,                                              // returns the time spent in acquisition without waiting for timers and delays
                    0,                                                              // starting segment index
                    static_cast<typename TPSImpl::BlockReadyType>(redirector), &arm // called once the acquisition has completed, with this arm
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

        ~TriggeredAcquisitionContext() { scope.stopContext(*this); }
    };

    using ContextVariant = std::variant<std::monostate, StreamingAcquisitionContext, TriggeredAcquisitionContext>;
    detail::UnitHold<TPSImpl>   _hold; // declared first: the acquisition contexts call the driver until the end
    bool                        _verbose = false;
    ContextVariant              _activeContext{std::monostate{}};
    std::vector<int16_t>        _data;              // data buffer used by the picoscope to store acquisition data
    std::optional<std::int64_t> _captureReadyNs;    // rapid block: host time [ns] of the block-ready callback of the captures being fetched
    std::vector<std::uint64_t>  _captureTimestamps; // rapid block: device samples from the first capture's trigger to each one's; empty without

    template<typename TConfig>
    struct Staged {
        bool    modified = false; // not passed to the driver yet
        TConfig config{};
    };
    using ChannelConfigType = std::array<Staged<ChannelConfig>, TPSImpl::kNAnalogChannels>;
    ChannelConfigType     _channelConfig{};
    Staged<TriggerConfig> _triggerConfig{.modified = true};
    bool                  _restartAcquisition = false;

    std::optional<std::chrono::steady_clock::time_point> _pauseStart;                // the acquisition paused for a generator setting
    std::uint64_t                                        _samplesLostToPauses = 0U;  // streaming: not acquired during those pauses
    std::chrono::steady_clock::time_point                _lastFetch;                 // streaming: the last poll that fetched what the device had acquired
    std::uint64_t                                        _streamingFifoSamples = 0U; // streaming: the device's FIFO per enabled channel
    bool                                                 _running              = true;

    std::size_t                           _errorCount = 0; // store the performed retries in case of function failures
    std::chrono::steady_clock::time_point _lastTry;        // saves the timestamp of the last failed attempt.
    std::optional<Error>                  _lastError{};    // stores the last error when talking to the driver

    std::expected<void, Error> setChannel(const std::size_t id, ChannelConfig config) {
        if (std::holds_alternative<std::monostate>(_activeContext)) {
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
        const auto rng = toRangeEnum(config.range);
        if (!rng) {
            return std::unexpected(rng.error());
        }
        if (const PICO_STATUS status = _hold.unit->driver.setChannel(chan, config.enable, coupling.value(), *rng, config.offset); status != PICO_OK) {
            if (!config.enable && (status == PICO_INVALID_CHANNEL || status == PICO_CHANNEL_DISABLED_DUE_TO_USB_POWERED)) {
                return {}; // a smaller model of the family lacks the channel, or a 4-channel unit on USB power cannot power it
            }
            return std::unexpected(Error(std::format("setting channel {} to {}: {}: {}", magic_enum::enum_name(TPSImpl::kOutputs[id].first), magic_enum::enum_name(config.range), detail::statusToString(status), detail::statusToStringVerbose(status))));
        }
        return {};
    }

    std::expected<void, Error> setTrigger(TriggerConfig config) { // called once the unit is open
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
            const float range     = sourceIdx < TPSImpl::kNAnalogChannels ? toAnalogChannelRangeValue(_channelConfig[sourceIdx].config.range) : kDefaultRangeVolts; // EXTERNAL/AUX
            const auto  counts    = static_cast<std::int16_t>(std::lround(std::clamp(config.threshold / range, -1.f, 1.f) * static_cast<float>(_hold.unit->maxValue)));
            if (const PICO_STATUS res = _hold.unit->driver.setSimpleTrigger(true, chan.value(), counts, direction.value(), config.delay, config.auto_trigger_ms); res != PICO_OK) {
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
                if (!_hold.unit->info.digitalPorts) {
                    return std::unexpected(noDigitalInputs());
                }
                if (digitalPin >= TPSImpl::kNDigitalChannels) {
                    if (_verbose) {
                        std::println("Configured digital trigger pin {} out of range [0, {}]", digitalPin, TPSImpl::kNDigitalChannels);
                    }
                    return std::unexpected(Error{std::format("Configured digital trigger pin {} out of range [0, {}]", digitalPin, TPSImpl::kNDigitalChannels)});
                }
                if (const PICO_STATUS res = _hold.unit->driver.setTriggerDigitalPort(digitalPin, config.direction); res != PICO_OK) {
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

    /// the analog channels the acquisition reads
    [[nodiscard]] std::size_t enabledAnalogChannels() const {
        return static_cast<std::size_t>(std::ranges::count_if(_channelConfig, [](const auto& ch) { return ch.config.enable; }));
    }

    [[nodiscard]] Error noDigitalInputs() const { return Error(std::format("the PicoScope {} has no digital inputs: digital_port_enable and a digital trigger_source need a mixed-signal (MSO) model", _hold.unit->info.model)); }

    /// powers the digital ports for the digital acquisition or a digital trigger (at the trigger's threshold), else switches them off
    std::expected<void, Error> configureDigitalPorts([[maybe_unused]] const bool acquireDigital) {
        if constexpr (TPSImpl::kNDigitalChannels > 0) {
            const bool triggerOnPort = std::holds_alternative<unsigned int>(_triggerConfig.config.source);
            if (!_hold.unit->info.digitalPorts) { // nothing to switch off
                return acquireDigital || triggerOnPort ? std::unexpected(noDigitalInputs()) : std::expected<void, Error>{};
            }
            if (acquireDigital || triggerOnPort) {
                const std::int16_t digitalThreshold = detail::toLogicLevel(triggerOnPort ? _triggerConfig.config.threshold : detail::kDefaultDigitalThresholdVolts);
                if (_verbose) {
                    std::println("enable digital ports with threshold of {}", digitalThreshold);
                }
                if (const auto status = _hold.unit->driver.setDigitalPorts(true, digitalThreshold); status != PICO_OK) {
                    return std::unexpected(Error{status});
                }
            } else if (const auto status = _hold.unit->driver.setDigitalPorts(false, 0U); status != PICO_OK) {
                return std::unexpected(Error{status});
            }
        }
        return {};
    }

    /// the digital ports' two bytes as one 16-bit word per sample, in `merged` (reused between calls)
    static std::span<const std::int16_t> mergeDigitalPorts(const std::span<const std::int16_t> lowerBits, const std::span<const std::int16_t> higherBits, std::vector<std::int16_t>& merged) {
        merged.resize(lowerBits.size());
        std::ranges::transform(lowerBits, higherBits, merged.begin(), [](std::int16_t lower, std::int16_t higher) { return static_cast<std::int16_t>((lower & 0xFF) | ((higher << 8) & 0xFF00)); });
        return merged;
    }

    /// the full-scale ADC count, read again when an acquisition starts
    std::expected<void, Error> refreshMaxValue() {
        if (const PICO_STATUS res = _hold.unit->driver.maximumValue(&_hold.unit->maxValue); res != PICO_OK) {
            return std::unexpected(Error(res));
        }
        return {};
    }

    template<typename TContext>
    static std::expected<void, Error> restartContext(TContext& context) {
        if (const auto res = context.stop(); !res.has_value()) {
            return res;
        }
        return context.start();
    }

    /// the context's destructor: stops the driver; this is quite ugly, but the driver callback only takes a `void*`, so there is no way to tell
    /// a running thread that the acquisition and its buffers are gone
    template<typename TContext>
    static void stopContext(TContext& context) {
        if (const auto ret = context.stop(); !ret) {
            context.scope._lastError = ret.error();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1}); // wait for the driver to actually stop
    }

    std::expected<void, Error> disableChannelsNotAcquired() { // the device powers up with every channel enabled; a channel left at its default configuration is never set
        for (const auto& [id, chan] : std::views::zip(std::views::iota(0UZ), _channelConfig | std::views::transform(&Staged<ChannelConfig>::config))) {
            if (!chan.enable) {
                if (auto result = setChannel(id, chan); !result.has_value()) {
                    return result;
                }
            }
        }
        return {};
    }

    std::expected<void, Error> disableTrigger() {
        const auto direction = _hold.unit->driver.convertToThresholdDirection(TriggerDirection::Rising);
        if (!direction) {
            return std::unexpected(direction.error());
        }
        if (const auto status = _hold.unit->driver.setSimpleTrigger(false, TPSImpl::kOutputs[0].second, 0, direction.value(), 0 /* delay */, 0 /* auto trigger */); status != PICO_OK) {
            return std::unexpected(Error{status});
        }
        return {};
    }

public:
    static std::expected<typename TPSImpl::ChannelType, Error> toChannelEnum(ChannelName chan) {
        if (const auto it = std::ranges::find(TPSImpl::kOutputs, chan, &std::ranges::range_value_t<decltype(TPSImpl::kOutputs)>::first); it != TPSImpl::kOutputs.end()) {
            return it->second;
        }
        return std::unexpected(Error(std::format("Channel not found ({})", chan)));
    }

    static std::expected<typename TPSImpl::RangeType, Error> toRangeEnum(AnalogChannelRange range) {
        if (const auto it = std::ranges::find(TPSImpl::kRanges, range, &std::ranges::range_value_t<decltype(TPSImpl::kRanges)>::first); it != TPSImpl::kRanges.end()) {
            return it->second;
        }
        return std::unexpected(Error(std::format("Range {} is not supported by device", magic_enum::enum_name(range))));
    }

    explicit PicoscopeWrapper(const std::string_view serial, bool verbose) : _hold(serial, &PicoscopeUnit<TPSImpl>::acquiring), _verbose{verbose} {}

    ~PicoscopeWrapper() {
        {
            std::lock_guard lock(_hold.unit->mutex);
            _activeContext.template emplace<std::monostate>(); // stop currently running acquisition
            if (_hold.unit->opened()) {
                _hold.unit->applyPendingGenerator(); // the device is idle now
            }
        }
        _hold.release();
    }

    void startStreamingAcquisition(float freq, bool enableDigital = false) {
        std::lock_guard lock(_hold.unit->mutex);
        _activeContext.template emplace<StreamingAcquisitionContext>(*this, freq, enableDigital);
    }

    void startTriggeredAcquisition(float freq, std::size_t pre, std::size_t post, std::size_t nCaptures, const std::function<void()>& callback, bool enableDigital = false) {
        std::lock_guard lock(_hold.unit->mutex);
        _activeContext.template emplace<TriggeredAcquisitionContext>(*this, freq, pre, post, nCaptures, callback, enableDigital);
    }

    void stopAcquisition() {
        std::lock_guard lock(_hold.unit->mutex);
        _activeContext.template emplace<std::monostate>();
        if (_hold.unit->opened()) {
            _hold.unit->applyPendingGenerator(); // the device is idle now
        }
    }

    std::expected<void, Error> handleError(const Error& error) {
        _lastError = error;
        ++_errorCount;
        _lastTry = std::chrono::steady_clock::now();
        if (_verbose) {
            std::println("error occurred({}): {}:{}", _errorCount, _lastError->getError(), _lastError->getDescription());
        }
        return std::unexpected(error); // every failure reaches the caller; `poll()` retries after `detail::kDriverRetryPeriod` until `retriesExhausted()`
    }

    /// `poll()` has given up: the last error repeats until the wrapper is replaced
    [[nodiscard]] bool retriesExhausted() const { return _errorCount > detail::kDriverRetries; }

    /// `fn(channels, overflow)` per block of data fetched: a callable, an optional one, or none
    template<typename THandler = std::nullopt_t>
    std::expected<void, Error> poll(const THandler& fn = std::nullopt) {
        if (_errorCount > detail::kDriverRetries) {
            return std::unexpected(_lastError.value_or(Error("unknown error")));
        }
        if (_lastTry + detail::kDriverRetryPeriod > std::chrono::steady_clock::now()) {
            return {}; // wait for some time before retrying operation
        }
        std::lock_guard lock(_hold.unit->mutex);
        if (!_hold.claimed) {
            return handleError(_hold.unit->heldByAnother("acquiring"));
        }
        if (auto result = _hold.unit->pollOpen(); !result.has_value()) {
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
            if (auto result = setTrigger(_triggerConfig.config); !result.has_value()) {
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
        if (!_hold.unit->opened()) {
            _errorCount = 0;
            return {}; // acquisition not yet started
        }
        if (_hold.unit->pendingGenerator && std::holds_alternative<StreamingAcquisitionContext>(_activeContext)) { // the driver changes the generator's waveform only while idle
            auto&      streaming    = std::get<StreamingAcquisitionContext>(_activeContext);
            const bool wasStreaming = streaming.started;
            if (const auto stopped = streaming.stop(); !stopped.has_value()) {
                return handleError(stopped.error());
            }
            _hold.unit->applyPendingGenerator();
            if (wasStreaming) {
                _pauseStart = _lastFetch; // what the device acquired after the last fetch is lost too; the context's poll starts it again
            }
        }
        return std::visit(
            [&](auto& context) -> std::expected<void, Error> {
                if constexpr (requires { context.poll(fn); }) {
                    const auto result = context.poll(fn);
                    if (!result.has_value()) {
                        return handleError(result.error());
                    }
                }
                _errorCount = 0;
                return {};
            },
            _activeContext);
    }

    const DeviceInformation& getDeviceInfo() { return _hold.unit->info; }

    /// streaming samples not acquired while the acquisition paused for a generator setting, since the last call (estimated)
    [[nodiscard]] std::uint64_t takeSamplesLostToPauses() { return std::exchange(_samplesLostToPauses, 0U); }

    /// samples per enabled channel the device holds while streaming before it overruns (silently: what it delivers after is corrupt);
    /// 0 until streaming started
    [[nodiscard]] std::uint64_t streamingFifoSamples() const { return _streamingFifoSamples; }

    /// stops and starts the running acquisition at the next poll, with unchanged settings (streaming: after a FIFO overrun)
    void restartAcquisition() { _restartAcquisition = true; }

    /// the device's maximum ADC count (full scale), read when an acquisition starts
    [[nodiscard]] std::int16_t maxValue() const { return _hold.unit->maxValue; }

    /// rapid block, during a poll's captures: device samples from the first capture's trigger to each one's (3000A, 5000A, 6000); empty on
    /// models without trigger timestamps (4000A)
    [[nodiscard]] std::span<const std::uint64_t> captureTimestamps() const { return _captureTimestamps; }

    /// rapid block, during a poll's captures: the host time [ns] their arm's block-ready callback came at; none if it has not come yet
    [[nodiscard]] std::optional<std::int64_t> captureReadyNs() const { return _captureReadyNs; }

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

    bool ready() {
        std::lock_guard lock(_hold.unit->mutex);
        return _hold.unit->ready();
    }

    std::vector<ChannelName> getChannelIds() {
        return TPSImpl::kOutputs                                                                                  //
               | std::views::transform([](const auto& out) -> ChannelName { return std::get<ChannelName>(out); }) //
               | std::views::take(TPSImpl::kNAnalogChannels)                                                      //
               | std::ranges::to<std::vector>();
    }

    [[nodiscard]] const ChannelConfig& getChannelConfig(std::size_t id) const { return _channelConfig[id].config; };

    void configureChannel(std::size_t id, ChannelConfig chan) {
        const bool modified = _channelConfig[id].modified || _channelConfig[id].config != chan;
        _channelConfig[id]  = {.modified = modified, .config = chan};
    }

    [[nodiscard]] const TriggerConfig& getTriggerConfig() const { return _triggerConfig.config; };

    void configureTrigger(TriggerConfig config) {
        const bool modified = _triggerConfig.modified || _triggerConfig.config != config;
        _triggerConfig      = {.modified = modified, .config = config};
    }

    void setPaused(const bool value) { _running = !value; }
};

} // namespace fair::picoscope
#endif // GR_DIGITIZERS_PICOSCOPEAPI_HPP
