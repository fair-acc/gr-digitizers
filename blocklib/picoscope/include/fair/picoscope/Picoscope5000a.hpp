#ifndef FAIR_PICOSCOPE_PICOSCOPE5000A_HPP
#define FAIR_PICOSCOPE_PICOSCOPE5000A_HPP

#include <fair/picoscope/PicoscopeAPI.hpp>
#include <span>

#include <ps5000aApi.h>

namespace fair::picoscope {

struct Picoscope5000a {
    static constexpr std::size_t                             kNDigitalChannels = 16UZ;
    static constexpr std::size_t                             kNAnalogChannels  = PS5000A_MAX_CHANNELS;
    static constexpr std::underlying_type_t<PS5000A_CHANNEL> kDigiPort0        = PS5000A_DIGITAL_PORT0;

    using ChannelType            = PS5000A_CHANNEL;
    using ConditionType          = PS5000A_CONDITION;
    using CouplingType           = PS5000A_COUPLING;
    using RangeType              = PS5000A_RANGE;
    using ChannelRangeType       = RangeType;
    using ThresholdDirectionType = PS5000A_THRESHOLD_DIRECTION;
    using TriggerStateType       = PS5000A_TRIGGER_STATE;
    // using TriggerChannelProperties = PS5000A_TRIGGER_CHANNEL_PROPERTIES_V2;
    using TriggerConditionsType = PS5000A_TRIGGER_CONDITIONS;
    using ConditionsInfoType    = PS5000A_CONDITIONS_INFO;
    using TimeUnitsType         = PS5000A_TIME_UNITS;
    using StreamingReadyType    = ps5000aStreamingReady;
    using BlockReadyType        = ps5000aBlockReady;
    using RatioModeType         = PS5000A_RATIO_MODE;
    using DeviceResolutionType  = PS5000A_DEVICE_RESOLUTION;

    static constexpr DeviceResolutionType kOpenResolution = PS5000A_DR_8BIT; // the unit is opened at
    using NSamplesType                                    = int32_t;

    int16_t _handle;

    static constexpr RatioModeType kRatioNone{PS5000A_RATIO_MODE_NONE};

    static constexpr std::array<std::pair<ChannelName, ChannelType>, 6> kOutputs{{
        {ChannelName::A, PS5000A_CHANNEL_A},
        {ChannelName::B, PS5000A_CHANNEL_B},
        {ChannelName::C, PS5000A_CHANNEL_C},
        {ChannelName::D, PS5000A_CHANNEL_D},
        {ChannelName::EXTERNAL, PS5000A_EXTERNAL},
        {ChannelName::AUX, PS5000A_TRIGGER_AUX},
    }};

    static constexpr std::array<std::pair<AnalogChannelRange, RangeType>, 12> kRanges = {{
        {AnalogChannelRange::ps10mV, PS5000A_10MV},
        {AnalogChannelRange::ps20mV, PS5000A_20MV},
        {AnalogChannelRange::ps50mV, PS5000A_50MV},
        {AnalogChannelRange::ps100mV, PS5000A_100MV},
        {AnalogChannelRange::ps200mV, PS5000A_200MV},
        {AnalogChannelRange::ps500mV, PS5000A_500MV},
        {AnalogChannelRange::ps1V, PS5000A_1V},
        {AnalogChannelRange::ps2V, PS5000A_2V},
        {AnalogChannelRange::ps5V, PS5000A_5V},
        {AnalogChannelRange::ps10V, PS5000A_10V},
        {AnalogChannelRange::ps20V, PS5000A_20V},
        {AnalogChannelRange::ps50V, PS5000A_50V},
    }};

    static TimeUnitsType convertTimeUnits(TimeUnits tu) {
        switch (tu) {
        case TimeUnits::fs: return PS5000A_FS;
        case TimeUnits::ps: return PS5000A_PS;
        case TimeUnits::ns: return PS5000A_NS;
        case TimeUnits::us: return PS5000A_US;
        case TimeUnits::ms: return PS5000A_MS;
        case TimeUnits::s: return PS5000A_S;
        }
        return PS5000A_MAX_TIME_UNITS;
    }

    /// the timebase table at an ADC resolution (picoscope-5000-series-a-api-programmers-guide.pdf, p. 28)
    [[nodiscard]] static std::expected<detail::TimebaseLayout, Error> timebaseLayout(DeviceResolutionType resolution) {
        switch (resolution) {
        case PS5000A_DR_8BIT: return detail::TimebaseLayout{.fastClockHz = 1e9, .firstTimebase = 0U, .firstLinearTimebase = 3U, .linearClockHz = 125e6, .linearOffset = 2};
        case PS5000A_DR_12BIT: return detail::TimebaseLayout{.fastClockHz = 1e9, .firstTimebase = 1U, .firstLinearTimebase = 4U, .linearClockHz = 62.5e6, .linearOffset = 3};
        case PS5000A_DR_14BIT:
        case PS5000A_DR_15BIT: return detail::TimebaseLayout{.fastClockHz = 1e9, .firstTimebase = 3U, .firstLinearTimebase = 3U, .linearClockHz = 125e6, .linearOffset = 2};
        case PS5000A_DR_16BIT: return detail::TimebaseLayout{.fastClockHz = 1e9, .firstTimebase = 4U, .firstLinearTimebase = 4U, .linearClockHz = 62.5e6, .linearOffset = 3};
        }
        return std::unexpected(Error(std::format("Unsupported device resolution: {}", static_cast<int>(resolution))));
    }

    [[nodiscard]] std::expected<TimebaseResult, Error> convertSampleRateToTimebase(const float desiredFreq) const {
        DeviceResolutionType deviceResolution;
        if (const auto status = getDeviceResolution(&deviceResolution); status != PICO_OK) {
            return std::unexpected(Error(status));
        }
        return timebaseLayout(deviceResolution).transform([desiredFreq](const detail::TimebaseLayout& layout) { return detail::nearestTimebase(layout, desiredFreq); });
    }

    static constexpr std::expected<CouplingType, Error> convertToCoupling(Coupling coupling) {
        if (coupling == Coupling::AC) {
            return PS5000A_AC;
        } else if (coupling == Coupling::DC) {
            return PS5000A_DC;
        }
        return std::unexpected(Error(std::format("Unsupported coupling mode: {}", static_cast<int>(coupling))));
    }

    static constexpr std::expected<ThresholdDirectionType, Error> convertToThresholdDirection(TriggerDirection direction) {
        using enum TriggerDirection;
        switch (direction) {
        case Rising: return PS5000A_RISING;
        case Falling: return PS5000A_FALLING;
        case Low: return PS5000A_BELOW;
        case High: return PS5000A_ABOVE;
        default: return std::unexpected(Error(std::format("Unsupported trigger direction: {}", static_cast<int>(direction))));
        }
    };

    static constexpr float uncertainty() {
        return 0.0000120f; // TODO https://www.picotech.com/oscilloscope/5000/picoscope-5000-specifications
    }

    PICO_STATUS setDataBuffer(ChannelType channel, int16_t* buffer, int32_t bufferLth, RatioModeType mode) const { return ps5000aSetDataBuffer(_handle, channel, buffer, bufferLth, 0UZ, mode); }

    PICO_STATUS setDataBuffer(ChannelType channel, int16_t* buffer, int32_t bufferLth, uint32_t segmentIndex, RatioModeType mode) const { return ps5000aSetDataBuffer(_handle, channel, buffer, bufferLth, segmentIndex, mode); }

    PICO_STATUS getTimebase2(uint32_t timebase, int32_t noSamples, float* timeIntervalNanoseconds, int32_t* maxSamples, uint32_t segmentIndex) const { return ps5000aGetTimebase2(_handle, timebase, noSamples, timeIntervalNanoseconds, maxSamples, segmentIndex); }

    PICO_STATUS openUnit(const std::string& serialNumber) {
        if (serialNumber.empty()) { // take any if no serial number is provided (useful for testing purposes)
            return ps5000aOpenUnit(&_handle, nullptr, kOpenResolution);
        } else {
            return ps5000aOpenUnit(&_handle, const_cast<int8_t*>(reinterpret_cast<const int8_t*>(serialNumber.data())), kOpenResolution);
        }
    }

    static PICO_STATUS openUnitAsync(std::int16_t* status, const std::string& serialNumber) {
        if (serialNumber.empty()) {
            return ps5000aOpenUnitAsync(status, nullptr, kOpenResolution);
        } else {
            return ps5000aOpenUnitAsync(status, const_cast<int8_t*>(reinterpret_cast<const int8_t*>(serialNumber.data())), kOpenResolution);
        }
    }

    PICO_STATUS openUnitProgress(std::int16_t* progressPercent, std::int16_t* complete) { return ps5000aOpenUnitProgress(&_handle, progressPercent, complete); }

    [[nodiscard]] bool isOpened() const { return _handle > 0; }

    [[nodiscard]] PICO_STATUS closeUnit() const { return ps5000aCloseUnit(_handle); }

    [[nodiscard]] PICO_STATUS changePowerSource(PICO_STATUS powerstate) const { return ps5000aChangePowerSource(_handle, powerstate); }

    PICO_STATUS maximumValue(int16_t* value) const { return ps5000aMaximumValue(_handle, value); }

    PICO_STATUS memorySegments(uint32_t nSegments, int32_t* nMaxSamples) const { return ps5000aMemorySegments(_handle, nSegments, nMaxSamples); }

    [[nodiscard]] PICO_STATUS setNoOfCaptures(uint32_t nCaptures) const { return ps5000aSetNoOfCaptures(_handle, nCaptures); }

    PICO_STATUS getNoOfCaptures(uint32_t* nCaptures) const { return ps5000aGetNoOfCaptures(_handle, nCaptures); }

    PICO_STATUS getNoOfProcessedCaptures(uint32_t* nProcessedCaptures) const { return ps5000aGetNoOfProcessedCaptures(_handle, nProcessedCaptures); }

    [[nodiscard]] PICO_STATUS setChannel(ChannelType channel, int16_t enabled, CouplingType type, ChannelRangeType range, float analogOffset) const { return ps5000aSetChannel(_handle, channel, enabled, type, range, analogOffset); }

    static int maxChannel() { return PS5000A_MAX_CHANNELS; }

    static int extTriggerMaxValue() { return PS5000A_EXT_MAX_VALUE; }

    static int extTriggerMinValue() { return PS5000A_EXT_MIN_VALUE; }

    static float extTriggerMaxValueVoltage() { return 5.f; }

    static float extTriggerMinValueVoltage() { return -5.f; }

    static CouplingType analogCoupling() { return PS5000A_AC; }

    static TriggerStateType conditionDontCare() { return PS5000A_CONDITION_DONT_CARE; }
    static TriggerStateType conditionTrue() { return PS5000A_CONDITION_TRUE; }
    static TriggerStateType conditionFalse() { return PS5000A_CONDITION_FALSE; }

    static ConditionsInfoType conditionsInfoClear() { return PS5000A_CLEAR; }

    static ConditionsInfoType conditionsInfoAdd() { return PS5000A_ADD; }

    [[nodiscard]] PICO_STATUS setSimpleTrigger(int16_t enable, ChannelType source, int16_t threshold, ThresholdDirectionType direction, uint32_t delay, int16_t autoTriggerMs) const { return ps5000aSetSimpleTrigger(_handle, enable, source, threshold, direction, delay, autoTriggerMs); }

    PICO_STATUS setTriggerChannelConditions(ConditionType* conditions, int16_t nConditions, ConditionsInfoType info) const { return ps5000aSetTriggerChannelConditionsV2(_handle, conditions, nConditions, info); }

    [[nodiscard]] PICO_STATUS driverStop() const { return ps5000aStop(_handle); }

    [[nodiscard]] PICO_STATUS setSigGenBuiltIn(int32_t offsetMicroVolts, uint32_t pkToPkMicroVolts, SignalType type, double frequency, uint32_t shots, SigGenTrigger trigger) const {
        const auto waveType = detail::toWaveType(kWaveTypes, type);
        if (!waveType) {
            return PICO_INVALID_PARAMETER;
        }
        return ps5000aSetSigGenBuiltInV2(_handle, offsetMicroVolts, pkToPkMicroVolts, *waveType, frequency, frequency, 0., 0., PS5000A_UP, PS5000A_ES_OFF, shots, 0U, PS5000A_SIGGEN_RISING, trigger == SigGenTrigger::Software ? PS5000A_SIGGEN_SOFT_TRIG : PS5000A_SIGGEN_NONE, 0);
    }

    [[nodiscard]] PICO_STATUS setSigGenArbitrary(int32_t offsetMicroVolts, uint32_t pkToPkMicroVolts, uint32_t deltaPhase, std::span<int16_t> waveform, uint32_t shots, SigGenTrigger trigger) const { return ps5000aSetSigGenArbitrary(_handle, offsetMicroVolts, pkToPkMicroVolts, deltaPhase, deltaPhase, 0U, 0U, waveform.data(), static_cast<int32_t>(waveform.size()), PS5000A_UP, PS5000A_ES_OFF, PS5000A_SINGLE, shots, 0U, PS5000A_SIGGEN_RISING, trigger == SigGenTrigger::Software ? PS5000A_SIGGEN_SOFT_TRIG : PS5000A_SIGGEN_NONE, 0); }

    [[nodiscard]] PICO_STATUS sigGenFrequencyToPhase(double frequency, uint32_t bufferLength, uint32_t* phase) const { return ps5000aSigGenFrequencyToPhase(_handle, frequency, PS5000A_SINGLE, bufferLength, phase); }

    [[nodiscard]] PICO_STATUS sigGenArbitraryMinMaxValues(int16_t* minValue, int16_t* maxValue, uint32_t* minLength, uint32_t* maxLength) const { return ps5000aSigGenArbitraryMinMaxValues(_handle, minValue, maxValue, minLength, maxLength); }

    [[nodiscard]] PICO_STATUS sigGenSoftwareControl(int16_t state) const { return ps5000aSigGenSoftwareControl(_handle, state); }

    static constexpr std::array<std::pair<SignalType, PS5000A_WAVE_TYPE>, 9> kWaveTypes{{
        {SignalType::Sine, PS5000A_SINE},
        {SignalType::Square, PS5000A_SQUARE},
        {SignalType::Triangle, PS5000A_TRIANGLE},
        {SignalType::RampUp, PS5000A_RAMP_UP},
        {SignalType::RampDown, PS5000A_RAMP_DOWN},
        {SignalType::Sinc, PS5000A_SINC},
        {SignalType::Gaussian, PS5000A_GAUSSIAN},
        {SignalType::HalfSine, PS5000A_HALF_SINE},
        {SignalType::DcVoltage, PS5000A_DC_VOLTAGE},
    }};

    PICO_STATUS runBlock(int32_t noOfPreTriggerSamples, int32_t noOfPostTriggerSamples, uint32_t timebase, int32_t* timeIndisposed, uint32_t segmentIndex, BlockReadyType ready, void* param) const { return ps5000aRunBlock(_handle, noOfPreTriggerSamples, noOfPostTriggerSamples, timebase, timeIndisposed, segmentIndex, ready, param); }

    PICO_STATUS runStreaming(uint32_t* sampleInterval, TimeUnitsType timeUnits, uint32_t maxPreTriggerSamples, uint32_t maxPostTriggerSamples, int16_t autoStop, uint32_t downSampleRatio, RatioModeType downSampleRatioMode, uint32_t overviewBufferSize) const { return ps5000aRunStreaming(_handle, sampleInterval, timeUnits, maxPreTriggerSamples, maxPostTriggerSamples, autoStop, downSampleRatio, downSampleRatioMode, overviewBufferSize); }

    PICO_STATUS getStreamingLatestValues(StreamingReadyType ready, void* param) const { return ps5000aGetStreamingLatestValues(_handle, ready, param); }

    PICO_STATUS getValues(uint32_t startIndex, uint32_t* noOfSamples, uint32_t downSampleRatio, RatioModeType downSampleRatioMode, uint32_t segmentIndex, int16_t* overflow) const { return ps5000aGetValues(_handle, startIndex, noOfSamples, downSampleRatio, downSampleRatioMode, segmentIndex, overflow); }

    PICO_STATUS getValuesBulk(uint32_t* noOfSamples, uint32_t fromSegmentIndex, uint32_t toSegmentIndex, uint32_t downSampleRatio, RatioModeType downSampleRatioMode, int16_t* overflow) const { return ps5000aGetValuesBulk(_handle, noOfSamples, fromSegmentIndex, toSegmentIndex, downSampleRatio, downSampleRatioMode, overflow); }
    /// samples from the first capture's trigger to each capture's of segments `from` … `to` (the driver's `timeStampCounter`)
    PICO_STATUS captureTimestamps(uint32_t fromSegmentIndex, uint32_t toSegmentIndex, std::span<std::uint64_t> samples) const { return detail::captureTimestamps(ps5000aGetTriggerInfoBulk, _handle, fromSegmentIndex, toSegmentIndex, samples); }

    PICO_STATUS getValuesOverlappedBulk(uint32_t startIndex, uint32_t* noOfSamples, uint32_t downSampleRatio, RatioModeType downSampleRatioMode, uint32_t fromSegmentIndex, uint32_t toSegmentIndex, int16_t* overflow) const { return ps5000aGetValuesOverlappedBulk(_handle, startIndex, noOfSamples, downSampleRatio, downSampleRatioMode, fromSegmentIndex, toSegmentIndex, overflow); }

    PICO_STATUS isReady(int16_t* ready) const { return ps5000aIsReady(_handle, ready); }

    PICO_STATUS getValuesTriggerTimeOffsetBulk64(int64_t* times, TimeUnitsType* timeUnits, uint32_t fromSegmentIndex, uint32_t toSegmentIndex) const { return ps5000aGetValuesTriggerTimeOffsetBulk64(_handle, times, timeUnits, fromSegmentIndex, toSegmentIndex); }

    PICO_STATUS getUnitInfo(int8_t* string, int16_t stringLength, int16_t* requiredSize, PICO_INFO info) const { return ps5000aGetUnitInfo(_handle, string, stringLength, requiredSize, info); }

    PICO_STATUS getDeviceResolution(DeviceResolutionType* deviceResolution) const { return ps5000aGetDeviceResolution(_handle, deviceResolution); }

    // Digital picoscope inputs

    [[nodiscard]] PICO_STATUS setDigitalPorts(int16_t enabled, int16_t digitalPortThreshold) const {
        for (std::size_t i = 0UZ; i < 2UZ; i++) {
            const PS5000A_CHANNEL channelId = (i == 0UZ ? PS5000A_DIGITAL_PORT0 : PS5000A_DIGITAL_PORT1);
            if (const PICO_STATUS status = ps5000aSetDigitalPort(_handle, channelId, enabled, digitalPortThreshold); status != PICO_OK) {
                return status;
            }
        }
        return PICO_OK;
    }

    [[nodiscard]] PICO_STATUS setTriggerDigitalPort(uint pinNumber, TriggerDirection direction) const {
        if (pinNumber > 15U) {
            return PICO_INVALID_DIGITAL_CHANNEL;
        }
        PS5000A_DIGITAL_DIRECTION digitalDirection;
        switch (direction) {
        case TriggerDirection::Rising: digitalDirection = PS5000A_DIGITAL_DIRECTION_RISING; break;
        case TriggerDirection::Falling: digitalDirection = PS5000A_DIGITAL_DIRECTION_FALLING; break;
        case TriggerDirection::Low: digitalDirection = PS5000A_DIGITAL_DIRECTION_LOW; break;
        case TriggerDirection::High: digitalDirection = PS5000A_DIGITAL_DIRECTION_HIGH; break;
        default: return PICO_INVALID_DIGITAL_TRIGGER_DIRECTION;
        }

        PS5000A_CONDITION cond;
        cond.source    = pinNumber < 8U ? PS5000A_DIGITAL_PORT0 : PS5000A_DIGITAL_PORT1;
        cond.condition = PS5000A_CONDITION_TRUE;
        if (const PICO_STATUS status = ps5000aSetTriggerChannelConditionsV2(_handle, &cond, 1, static_cast<PS5000A_CONDITIONS_INFO>(PS5000A_CLEAR | PS5000A_ADD)); status != PICO_OK) {
            return status;
        }

        PS5000A_DIGITAL_CHANNEL_DIRECTIONS pinTrig;
        pinTrig.channel   = static_cast<PS5000A_DIGITAL_CHANNEL>(pinNumber);
        pinTrig.direction = digitalDirection;
        if (const PICO_STATUS status = ps5000aSetTriggerDigitalPortProperties(_handle, &pinTrig, 1); status != PICO_OK) {
            return status;
        }

        return PICO_OK;
    }

    static PICO_STATUS enumerateUnits(int16_t* count, int8_t* serials, int16_t* serialsSize) { return ps5000aEnumerateUnits(count, serials, serialsSize); };
};

static_assert(PicoscopeImplementationLike<Picoscope5000a>);

} // namespace fair::picoscope

#endif
