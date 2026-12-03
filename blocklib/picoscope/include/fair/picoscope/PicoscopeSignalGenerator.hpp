#ifndef FAIR_PICOSCOPE_PICOSCOPESIGNALGENERATOR_HPP
#define FAIR_PICOSCOPE_PICOSCOPESIGNALGENERATOR_HPP

#include <fair/picoscope/PicoscopeAPI.hpp>

#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/Logger.hpp>
#include <gnuradio-4.0/Tensor.hpp>
#include <gnuradio-4.0/TriggerMatcher.hpp>
#include <gnuradio-4.0/thread/thread_pool.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace fair::picoscope {

struct ArbitraryWaveform {
    std::vector<std::int16_t> samples; // the driver's buffer, spanning [minValue, maxValue]
    std::int32_t              offsetMicroVolts = 0;
    std::uint32_t             pkToPkMicroVolts = 0;
};

/// `amplitude` · w + `offset` [V] as the driver's arbitrary buffer: the generator outputs the buffer's range [minValue, maxValue] as
/// offset ± pkToPk / 2, so w's extremes map onto that range (a negative amplitude inverts it)
[[nodiscard]] inline ArbitraryWaveform toArbitraryWaveform(std::span<const float> w, float amplitude, float offset, std::int16_t minValue, std::int16_t maxValue) {
    if (w.empty()) {
        return {};
    }
    const auto [lowest, highest] = std::ranges::minmax(w);
    const double range           = static_cast<double>(highest) - static_cast<double>(lowest);
    const double counts          = static_cast<double>(maxValue) - static_cast<double>(minValue);
    const auto   toSample        = [&](float x) {
        const double fraction = range > 0.0 ? (static_cast<double>(x) - static_cast<double>(lowest)) / range : 0.5;
        return static_cast<std::int16_t>(std::lround(static_cast<double>(minValue) + (amplitude < 0.f ? 1.0 - fraction : fraction) * counts));
    };
    const double midpointVolts = static_cast<double>(offset) + static_cast<double>(amplitude) * (static_cast<double>(highest) + static_cast<double>(lowest)) / 2.0;
    const double pkToPkVolts   = std::abs(static_cast<double>(amplitude)) * range;
    return {.samples = w | std::views::transform(toSample) | std::ranges::to<std::vector>(), .offsetMicroVolts = static_cast<std::int32_t>(std::lround(midpointVolts * 1e6)), .pkToPkMicroVolts = static_cast<std::uint32_t>(std::lround(pkToPkVolts * 1e6))};
}

template<PicoscopeImplementationLike TPSImpl>
struct PicoscopeSignalGenerator : gr::Block<PicoscopeSignalGenerator<TPSImpl>> {
    using Description = gr::Doc<R""(drives a PicoScope's signal generator: a built-in waveform, or the newest waveform on `in` (one item, one period), continuously or `burst_periods` periods per matching timing tag)"">;

    gr::TensorPortIn<float, gr::Async, gr::Optional>  in;       // arbitrary waveform: the newest item, used with `signal_type` Arbitrary
    gr::PortIn<std::uint8_t, gr::Async, gr::Optional> timingIn; // a burst per tag matching `trigger_filter`

    A<std::string, "serial number", gr::Doc<"empty: the PicoScope of this family another block holds, else the first found">>                                                                                                                                                                                                   serial_number;
    A<SignalType, "signal type", gr::Visible, gr::Doc<"a built-in waveform, or Arbitrary: the newest waveform on `in`">>                                                                                                                                                                                                        signal_type = SignalType::Sine;
    gr::Frequency                                                                                                                                                                                                                                                                                                               frequency   = 1000.0; // periods per second; Arbitrary: the waveform's repetitions per second
    A<float, "amplitude", gr::Visible, gr::Unit<"V">, gr::Doc<"peak; Arbitrary: scales the waveform">>                                                                                                                                                                                                                          amplitude   = 1.f;
    A<float, "offset", gr::Visible, gr::Unit<"V">>                                                                                                                                                                                                                                                                              offset      = 0.f;
    A<std::string, "trigger filter", gr::Doc<"`<trigger_name>[/<ctx>]`, as `gr::trigger::BasicTriggerNameCtxMatcher` reads it (`*`, `!`, lists): a burst per matching tag on `timingIn`, the output holding the waveform's first value before the first burst and its last value after one (4824A); empty: continuous output">> trigger_filter;
    A<gr::Size_t, "burst periods", gr::Doc<"waveform periods per burst">, gr::Limits<1U, std::numeric_limits<gr::Size_t>::max()>>                                                                                                                                                                                               burst_periods = 1U;

    GR_MAKE_REFLECTABLE(PicoscopeSignalGenerator, in, timingIn, serial_number, signal_type, frequency, amplitude, offset, trigger_filter, burst_periods);

    std::shared_ptr<PicoscopeUnit<TPSImpl>> _unit;
    bool                                    _claimed = false;
    std::atomic<bool>                       _changed{true}; // reconfigure the generator on the I/O thread
    std::vector<float>                      _waveform;      // the newest `in` item (I/O thread)
    detail::TriggerNameAndCtx               _triggerFilter;
    std::size_t                             _pendingBursts = 0UZ; // matching tags not fired yet: they wait while the generator's setting is pending
    gr::thread_pool::PooledIoTask           _ioTask;              // the generator loop; declared after `_unit`, so destruction joins it before the unit goes

    ~PicoscopeSignalGenerator() { stop(); }
    using gr::Block<PicoscopeSignalGenerator<TPSImpl>>::Block;

    void start() {
        _unit = detail::UnitRegistry<TPSImpl>::findOrOpen(serial_number.value);
        std::unique_lock lock(_unit->mutex);
        if constexpr (requires { _unit->driver.unusedSerial(); }) { // a simulated unit: a further generator gets a simulated unit of its own
            if (const std::optional<std::string> ownSerial = _unit->generating ? _unit->driver.unusedSerial() : std::nullopt) {
                lock.unlock();
                _unit = detail::UnitRegistry<TPSImpl>::findOrOpen(*ownSerial);
                lock  = std::unique_lock(_unit->mutex);
            }
        }
        _claimed          = !_unit->generating;
        _unit->generating = true;
        _changed          = true;
        lock.unlock();
        _ioTask.start([this] { generatorLoop(); });
    }

    void stop() {
        std::ignore = _ioTask.stopAndJoin();
        if (const std::shared_ptr<PicoscopeUnit<TPSImpl>> unit = std::exchange(_unit, nullptr)) { // unlocked before this, possibly the last holder, closes the unit
            std::lock_guard lock(unit->mutex);
            if (_claimed) {
                unit->pendingGenerator = nullptr; // a setting not applied yet does not outlive the generator
                unit->generatorStatus.reset();
                if (unit->opened()) { // the generator keeps running through acquisition stops: leave the output at 0 V (a DC level is taken while acquiring)
                    std::ignore = unit->driver.setSigGenBuiltIn(0, 0U, SignalType::DcVoltage, 0.0, 0U, SigGenTrigger::None);
                }
                unit->generating = false;
            }
            _claimed = false;
        }
        _pendingBursts = 0UZ;
    }

    gr::work::Result work(std::size_t requestedWork = std::numeric_limits<std::size_t>::max(), [[maybe_unused]] gr::device::DeviceContext& computeBackend = gr::device::hostBackend()) noexcept {
        if (auto done = this->ioTaskDone(requestedWork, _ioTask)) { // also when the generator loop gave up (driver failure)
            return *done;
        }
        return {requestedWork, 1UZ, gr::work::Status::OK};
    }

    void settingsChanged(const gr::property_map& /*oldSettings*/, const gr::property_map& /*newSettings*/) {
        _triggerFilter = detail::createTriggerNameAndCtx(trigger_filter.value);
        _changed       = true;
    }

    /// owns the generator side of the unit while running: reads `in` and `timingIn`, configures the generator when anything changed, fires a burst per matching tag
    void generatorLoop() {
        constexpr auto                        kPollPeriod = std::chrono::milliseconds(1);
        std::size_t                           failures    = 0UZ; // consecutive driver errors
        std::chrono::steady_clock::time_point retryAt{};         // after one: the next try, `detail::kDriverRetryPeriod` later, as the acquisition's
        while (gr::lifecycle::isActive(this->state()) && !_ioTask.stopRequested()) {
            const auto pollStart = std::chrono::steady_clock::now();
            this->applyChangedSettings(); // on the thread that drives the generator
            takeNewestWaveform();
            _pendingBursts += consumeMatchingTags();
            if (pollStart < retryAt) {
                std::this_thread::sleep_until(pollStart + kPollPeriod);
                continue;
            }
            if (const auto inEffect = drive(); inEffect.has_value()) {
                failures = *inEffect ? 0UZ : failures; // a setting waiting for the acquisition to pause has not succeeded yet
            } else if (++failures > detail::kDriverRetries) {
                this->emitErrorMessage("generatorLoop()", gr::Error(std::format("driver error, retries exhausted: {} ({})", inEffect.error().getDescription(), inEffect.error().getError())));
                this->requestStop();
                break;
            } else {
                gr::log::warning("{}: driver error, retrying: {} ({})", this->name.value, inEffect.error().getDescription(), inEffect.error().getError());
                retryAt = pollStart + detail::kDriverRetryPeriod;
            }
            std::this_thread::sleep_until(pollStart + kPollPeriod);
        }
    }

    void takeNewestWaveform() {
        if (!in.isConnected()) {
            return;
        }
        auto items = in.template get<gr::SpanReleasePolicy::ProcessAll>(in.streamReader().available());
        if (items.empty()) {
            return;
        }
        const auto& newest = items.back();
        _waveform.assign(newest.data(), newest.data() + newest.size()); // a view is valid only within its span
        _changed = signal_type.value == SignalType::Arbitrary || _changed;
    }

    /// consumes `timingIn`: the tags matching `trigger_filter`
    [[nodiscard]] std::size_t consumeMatchingTags() {
        if (!timingIn.isConnected()) {
            return 0UZ;
        }
        auto        samples = timingIn.template get<gr::SpanReleasePolicy::ProcessAll>(timingIn.streamReader().available());
        std::size_t matches = 0UZ;
        for (const gr::Tag& tag : samples.rawTags()) {
            matches += !trigger_filter.value.empty() && detail::tagContainsTrigger(gr::property_map(tag.map), _triggerFilter) ? 1UZ : 0UZ;
        }
        return matches;
    }

    /// `true`: the generator's setting is in effect and the matching tags fired their bursts; `false`: the unit is not open yet, or
    /// the setting waits for the acquisition to pause
    [[nodiscard]] std::expected<bool, Error> drive() {
        std::lock_guard lock(_unit->mutex);
        if (!_claimed) {
            return std::unexpected(Error(std::format("PicoScope '{}' is already generating for another block", _unit->serial.empty() ? _unit->info.serial : _unit->serial)));
        }
        if (const auto opened = unit.pollOpen(); !opened.has_value()) {
            return std::unexpected(opened.error());
        } else if (!*opened) {
            if (_pendingBursts > 0UZ) {
                gr::log::warning("{}: {} burst trigger(s) before the PicoScope was open, dropped", this->name.value, _pendingBursts);
                _pendingBursts = 0UZ;
            }
            return false;
        }
        if (!unit.acquiring) { // no acquisition left to pause for a pending setting: the device is idle
            unit.applyPendingGenerator();
        }
        if (const std::optional<PICO_STATUS> applied = std::exchange(unit.generatorStatus, std::nullopt); applied && *applied != PICO_OK) {
            _changed = true;
            return std::unexpected(Error(*applied));
        }
        if (_changed.exchange(false)) {
            if (auto configured = configure(); !configured.has_value()) {
                _changed = true;
                return std::unexpected(configured.error());
            }
        }
        if (unit.pendingGenerator) {
            return false;
        }
        if (_pendingBursts > 0UZ) { // tags closer together than a burst's duration yield one burst
            _pendingBursts = 0UZ;
            if (const PICO_STATUS status = unit.driver.sigGenSoftwareControl(1); status != PICO_OK) {
                return std::unexpected(Error(status));
            }
        }
        return true;
    }

    /// requires the unit's lock
    [[nodiscard]] std::expected<void, Error> configure() {
        const SigGenTrigger                  trigger = trigger_filter.value.empty() ? SigGenTrigger::None : SigGenTrigger::Software;
        const std::uint32_t                  shots   = trigger == SigGenTrigger::Software ? static_cast<std::uint32_t>(burst_periods.value) : 0U;
        std::function<PICO_STATUS(TPSImpl&)> setting;
        if (signal_type.value != SignalType::Arbitrary) {
            const auto offsetMicroVolts = static_cast<std::int32_t>(std::lround(static_cast<double>(offset.value) * 1e6));
            const auto pkToPkMicroVolts = static_cast<std::uint32_t>(std::lround(2.0 * std::abs(static_cast<double>(amplitude.value)) * 1e6));
            setting                     = [=, type = signal_type.value, hz = frequency.value](TPSImpl& driver) { return driver.setSigGenBuiltIn(offsetMicroVolts, pkToPkMicroVolts, type, hz, shots, trigger); };
        } else {
            if (_waveform.empty()) {
                return {}; // no waveform on `in` yet
            }
            std::int16_t  minValue  = 0;
            std::int16_t  maxValue  = 0;
            std::uint32_t minLength = 0U;
            std::uint32_t maxLength = 0U;
            if (const PICO_STATUS status = _unit->driver.sigGenArbitraryMinMaxValues(&minValue, &maxValue, &minLength, &maxLength); status != PICO_OK) {
                return std::unexpected(Error(status));
            }
            if (_waveform.size() < minLength || _waveform.size() > maxLength) {
                return std::unexpected(Error(std::format("arbitrary waveform of {} samples, the generator takes {} to {}", _waveform.size(), minLength, maxLength)));
            }
            ArbitraryWaveform waveform   = toArbitraryWaveform(_waveform, amplitude.value, offset.value, minValue, maxValue);
            std::uint32_t     deltaPhase = 0U;
            if (const PICO_STATUS status = _unit->driver.sigGenFrequencyToPhase(frequency.value, static_cast<std::uint32_t>(waveform.samples.size()), &deltaPhase); status != PICO_OK) {
                return std::unexpected(Error(status));
            }
            setting = [=, waveform = std::move(waveform)](TPSImpl& driver) mutable { return driver.setSigGenArbitrary(waveform.offsetMicroVolts, waveform.pkToPkMicroVolts, deltaPhase, waveform.samples, shots, trigger); };
        }
        _unit->pendingGenerator = nullptr; // superseded
        _unit->generatorStatus.reset();
        if (const PICO_STATUS status = setting(_unit->driver); status == PICO_BUSY && _unit->acquiring) {
            _unit->pendingGenerator = std::move(setting); // the acquisition pauses for it at its next poll
        } else if (status != PICO_OK) {
            return std::unexpected(Error(status));
        }
        return {};
    }
};

} // namespace fair::picoscope

#endif // FAIR_PICOSCOPE_PICOSCOPESIGNALGENERATOR_HPP
