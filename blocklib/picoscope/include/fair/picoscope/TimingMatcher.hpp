#ifndef GR_DIGITIZERS_TIMINGMATCHER_HPP
#define GR_DIGITIZERS_TIMINGMATCHER_HPP

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gnuradio-4.0/Tag.hpp>

namespace fair::picoscope {

/// a channel's input exceeded its range (GR4's `rx_overflow` means a buffer overrun)
inline constexpr std::string_view kOverRangeFlag = "over_range";
/// a timing event placed while no fitted WR time base confirmed it: paired by host time, or placed by it
inline constexpr std::string_view kUnconfirmedPairingFlag = "unconfirmed_pairing";
/// `trigger_meta_info` keys: the event announces an edge on the trigger channel (from the timing receiver)
inline constexpr std::string_view kHwTriggerKey = "HW-TRIGGER";
/// the events dropped as late so far, and the device clock's drift against WR (fitted), in each placed event
inline constexpr std::string_view kNLateEventsKey     = "n_late_events";
inline constexpr std::string_view kLocalClockDriftKey = "local_timing_clock_drift";
/// the name of an edge no timing event claimed
inline constexpr std::string_view kUnknownEventName = "UNKNOWN_EVENT";
/// in an `UNKNOWN_EVENT`'s `trigger_meta_info`: the unclaimed edges since the previous one that got no tag (closer than
/// `TimingMatcher::kMinUnknownSpacing`)
inline constexpr std::string_view kNSkippedEdgesKey = "n_skipped_edges";

namespace detail {
/// `trigger_meta_info.acquisition_flags.<flag>` = true, as GR4 spells acquisition flags
inline void setAcquisitionFlag(gr::property_map& map, std::string_view flag) {
    gr::property_map details = map.value_or<gr::property_map>(gr::tag::kTriggerMetaInfo, gr::property_map{});
    gr::property_map flags   = details.value_or<gr::property_map>(gr::tag::kAcquisitionFlags, gr::property_map{});
    flags.insert_or_assign(flag, true);
    details.insert_or_assign(gr::tag::kAcquisitionFlags, std::move(flags));
    map.insert_or_assign(gr::tag::kTriggerMetaInfo, std::move(details));
}
} // namespace detail

namespace timingmatcher {
using namespace std::chrono_literals;

struct PlacedTag {
    std::size_t      index; // samples since the acquisition started, on the output stream
    gr::property_map map;
};

struct MatcherResult {
    std::vector<PlacedTag>   tags;     // published by this call: by index, then WR time
    std::vector<std::string> messages; // late, ambiguous or invalid events, for the operator
};

/// the samples of one `match()` call, as indices since the acquisition started: `firstUnpublished` … `publishEnd`, the ones it
/// publishes; `acquiredEnd`, the ones received so far, where edges are known (`SIZE_MAX`: no more will come, as for a capture)
struct SampleRange {
    std::size_t firstUnpublished = 0UZ;
    std::size_t publishEnd       = 0UZ;
    std::size_t acquiredEnd      = std::numeric_limits<std::size_t>::max();
};

/// host time [ns since the epoch] of output sample `index`: the block's sample-counter time base
struct HostTimeBase {
    std::int64_t startNs    = 0;   // of sample 0
    double       sampleRate = 1.0; // [Hz]

    [[nodiscard]] std::int64_t timeOf(double index) const { return startNs + std::llround(index * 1e9 / sampleRate); }
    [[nodiscard]] double       indexOf(std::int64_t ns) const { return static_cast<double>(ns - startNs) * sampleRate * 1e-9; }

    /// the time base whose sample `index` is at `ns`
    [[nodiscard]] static HostTimeBase withSampleAt(std::int64_t ns, double index, double sampleRate) { return {.startNs = ns - std::llround(index * 1e9 / sampleRate), .sampleRate = sampleRate}; }
};

/**
 * Places timing events on the output stream: one announcing an edge (`HW-TRIGGER`) on that edge, one without at the sample of
 * its WR time (`trigger_time`). Both follow a fit index = a + b·trigger_time over the last pairs (event, edge), valid once three
 * agree; until then an event takes the only edge within ±`timeout` of its host time and is flagged `unconfirmed_pairing`.
 * An event whose sample was published already is late: dropped, logged and counted (`n_late_events`).
 */
struct TimingMatcher {
    static constexpr double                    kIndexTolerance    = 3.0;       // samples between a predicted and a found edge
    static constexpr std::size_t               kFitPairs          = 16UZ;      // the slope spans the last ones
    static constexpr std::size_t               kMinFitPairs       = 3UZ;       // that agree, for a valid fit
    static constexpr double                    kClockTolerance    = 50e-6;     // device clock against WR (4824A: −9.8 ppm measured)
    static constexpr std::size_t               kMaxPending        = 1UZ << 14; // events waiting for their samples: beyond, the oldest are dropped
    static constexpr std::chrono::microseconds kMinUnknownSpacing = 100us;     // between `UNKNOWN_EVENT` tags: a noisy trigger channel gives at most 10⁴ per second, a kHz pulse train each edge

    std::chrono::nanoseconds timeout = 10ms; // host-time error bound of the pairing before the fit is valid

    struct Pending {
        gr::property_map map;
        std::uint64_t    wrTime;
        bool             announcesEdge;
        bool             placed = false;
    };
    struct Pair {
        std::size_t   index;
        std::uint64_t wrTime;
    };

    std::vector<Pending>       _pending{}; // received, not placed; by WR time
    std::vector<std::size_t>   _edges{};   // found, not paired; ascending
    std::vector<Pair>          _pairs{};   // consecutive pairs that agree, oldest first: the fit
    std::vector<PlacedTag>     _placed{};  // placed, their sample not published yet
    std::uint64_t              _nLate = 0U;
    std::optional<std::size_t> _lastUnknown{};       // index of the last `UNKNOWN_EVENT`
    std::uint64_t              _nSkippedEdges = 0U;  // unclaimed edges since, without a tag of their own
    double                     _nominalRate   = 1.0; // [Hz], of the host time base `match` was last given

    /// a new time base (acquisition start, gap, restart): what is pending refers to the old one; the late count runs on.
    /// Returns the events discarded unplaced or unpublished.
    std::size_t reset() {
        const std::size_t discarded = _pending.size() + static_cast<std::size_t>(std::ranges::count_if(_placed, [](const PlacedTag& tag) { return tag.map.contains(gr::tag::kTriggerTime); }));
        _pending.clear();
        _edges.clear();
        _pairs.clear();
        _placed.clear();
        _lastUnknown.reset();
        _nSkippedEdges = 0U;
        return discarded;
    }

    /// the samples continue, but not from where the fit predicts (a gap): pairing starts again from the host time
    void resetFit() { _pairs.clear(); }

    /// `newEdges` ascending, above any given before
    [[nodiscard]] MatcherResult match(std::span<const gr::property_map> newTags, std::span<const std::size_t> newEdges, const SampleRange& samples, const HostTimeBase& host) {
        MatcherResult result;
        _nominalRate = host.sampleRate;
        for (const gr::property_map& tag : newTags) {
            const auto  wrTime = tag.get_if<std::uint64_t>(gr::tag::kTriggerTime);
            const auto  meta   = tag.get_if<gr::property_map>(gr::tag::kTriggerMetaInfo);
            const auto* edge   = meta ? meta->get_if<bool>(kHwTriggerKey) : nullptr;
            if (!wrTime || !edge || !tag.contains(gr::tag::kTriggerName)) {
                result.messages.push_back(std::format("invalid timing tag (trigger_time, trigger_name and trigger_meta_info.{} needed): {}", kHwTriggerKey, tag));
                continue;
            }
            _pending.push_back({.map = tag, .wrTime = *wrTime, .announcesEdge = *edge});
        }
        std::ranges::stable_sort(_pending, {}, &Pending::wrTime);
        if (_pending.size() > kMaxPending) {
            const std::size_t excess = _pending.size() - kMaxPending;
            _pending.erase(_pending.begin(), _pending.begin() + static_cast<std::ptrdiff_t>(excess));
            result.messages.push_back(std::format("{} timing events dropped unplaced, the oldest: more than {} waited for their samples", excess, kMaxPending));
        }
        _edges.insert(_edges.end(), newEdges.begin(), newEdges.end());

        for (Pending& event : _pending) { // oldest first; `place` reads the others, so they are erased only after
            event.placed = place(event, samples, host, result);
        }
        std::erase_if(_pending, [](const Pending& event) { return event.placed; });
        const auto   unclaimed = std::ranges::lower_bound(_edges, samples.publishEnd);                        // the published edges no event claimed: `_edges` ascends
        const double spacing   = std::chrono::duration<double>(kMinUnknownSpacing).count() * host.sampleRate; // [samples]
        for (const std::size_t edge : std::ranges::subrange(_edges.begin(), unclaimed)) {
            if (_lastUnknown && edge >= *_lastUnknown && static_cast<double>(edge - *_lastUnknown) < spacing) {
                ++_nSkippedEdges;
                continue;
            }
            gr::property_map meta{{gr::tag::kLocalTime, static_cast<std::uint64_t>(host.timeOf(static_cast<double>(edge)))}, {std::string{kHwTriggerKey}, false}};
            if (_nSkippedEdges > 0U) {
                meta.insert_or_assign(kNSkippedEdgesKey, std::exchange(_nSkippedEdges, 0U));
            }
            _placed.push_back({.index = edge, .map = gr::property_map{{gr::tag::kTriggerName, std::string{kUnknownEventName}}, {gr::tag::kTriggerOffset, 0.f}, {gr::tag::kTriggerMetaInfo, std::move(meta)}}});
            _lastUnknown = edge;
        }
        _edges.erase(_edges.begin(), unclaimed);

        const auto byIndexThenWr = [](const PlacedTag& tag) { return std::pair{tag.index, tag.map.value_or<std::uint64_t>(gr::tag::kTriggerTime, 0U)}; };
        std::ranges::stable_sort(_placed, {}, byIndexThenWr);
        const auto published = std::ranges::find_if(_placed, [&samples](const PlacedTag& tag) { return tag.index >= samples.publishEnd; });
        result.tags.assign(std::make_move_iterator(_placed.begin()), std::make_move_iterator(published));
        _placed.erase(_placed.begin(), published);
        return result;
    }

    [[nodiscard]] bool fitValid() const { return _pairs.size() >= kMinFitPairs; }

    /// samples per ns: across the pairs, the nominal rate before there are two
    [[nodiscard]] double slope() const {
        if (_pairs.size() < 2UZ) {
            return _nominalRate * 1e-9;
        }
        const auto dIndex = static_cast<std::int64_t>(_pairs.back().index) - static_cast<std::int64_t>(_pairs.front().index); // signed: a late tag can pair an older event last
        const auto dTime  = static_cast<std::int64_t>(_pairs.back().wrTime - _pairs.front().wrTime);
        return static_cast<double>(dIndex) / static_cast<double>(dTime);
    }

    [[nodiscard]] double predictedIndex(std::uint64_t wrTime) const { // the difference first: WR times are ~1.7e18 ns, beyond a double's resolution
        return static_cast<double>(_pairs.back().index) + slope() * static_cast<double>(static_cast<std::int64_t>(wrTime - _pairs.back().wrTime));
    }

    void addPair(Pair pair) {
        if (!_pairs.empty()) {
            const double expected = _nominalRate * 1e-9 * static_cast<double>(static_cast<std::int64_t>(pair.wrTime - _pairs.back().wrTime));
            const double found    = static_cast<double>(pair.index) - static_cast<double>(_pairs.back().index);
            if (std::abs(found - expected) > kIndexTolerance + kClockTolerance * std::abs(expected)) {
                _pairs.clear(); // a pair the earlier ones do not agree with starts a new fit
            }
        }
        _pairs.push_back(pair);
        if (_pairs.size() > kFitPairs) {
            _pairs.erase(_pairs.begin());
        }
    }

    /// `true`: placed (or late); `false`: it waits for samples, or for the fit while its sample is held back
    bool place(const Pending& event, const SampleRange& samples, const HostTimeBase& host, MatcherResult& result) {
        const std::string name      = event.map.value_or<std::string>(gr::tag::kTriggerName, std::string{});
        const double      hostIndex = host.indexOf(static_cast<std::int64_t>(event.wrTime)); // the host clock follows WR (NTP/PTP)
        const double      window    = static_cast<double>(timeout.count()) * 1e-9 * host.sampleRate;
        if (fitValid() && std::abs(predictedIndex(event.wrTime) - hostIndex) > window + kIndexTolerance) { // the fit disagrees with the host time: its pairs are one event period off
            result.messages.push_back(std::format("{}: the fitted time base is {:.1f} ms off the host time, it is dropped", name, (predictedIndex(event.wrTime) - hostIndex) / host.sampleRate * 1e3));
            _pairs.clear();
        }
        const std::optional<double> predictedByPairs = _pairs.empty() ? std::nullopt : std::optional(predictedIndex(event.wrTime)); // nearer than host time even before the fit is valid
        const std::optional<double> predictedByFit   = fitValid() ? predictedByPairs : std::nullopt;
        if (!event.announcesEdge) {
            if (!predictedByFit && hostIndex >= static_cast<double>(samples.publishEnd)) {
                return false;
            }
            const double p = predictedByPairs.value_or(hostIndex);
            store(event, std::floor(p), p, !predictedByFit, samples.firstUnpublished, result);
            return true;
        }
        const double toleranceNs = kIndexTolerance / slope(); // events this close in WR time share an edge
        if (const auto shared = std::ranges::find_if(_pairs, [&](const Pair& pair) { return std::abs(static_cast<double>(static_cast<std::int64_t>(event.wrTime - pair.wrTime))) <= toleranceNs; }); shared != _pairs.end()) {
            store(event, static_cast<double>(shared->index), predictedByFit.value_or(static_cast<double>(shared->index)), !fitValid(), samples.firstUnpublished, result);
            return true;
        }
        if (predictedByFit) {
            if (*predictedByFit + kIndexTolerance >= static_cast<double>(samples.acquiredEnd)) {
                return false;
            }
            if (const auto edge = std::ranges::find_if(_edges, [&](std::size_t index) { return std::abs(static_cast<double>(index) - *predictedByFit) <= kIndexTolerance; }); edge != _edges.end()) {
                const std::size_t index = *edge;
                _edges.erase(edge);
                addPair({.index = index, .wrTime = event.wrTime});
                store(event, static_cast<double>(index), *predictedByFit, false, samples.firstUnpublished, result);
                return true;
            }
            result.messages.push_back(std::format("{}: no edge within ±{} samples of {:.1f}, the fitted time base is dropped", name, kIndexTolerance, *predictedByFit));
            _pairs.clear();
        }
        if (hostIndex + window >= static_cast<double>(samples.acquiredEnd)) {
            return false;
        }
        const auto inWindow   = [window](double centre) { return [=](std::size_t index) { return std::abs(static_cast<double>(index) - centre) <= window; }; };
        auto       candidates = _edges | std::views::filter(inWindow(hostIndex));
        const auto claimed    = [&](std::size_t index) { // also in the window of another event that announces an edge
            return std::ranges::any_of(_pending, [&](const Pending& other) { return &other != &event && !other.placed && other.announcesEdge && inWindow(host.indexOf(static_cast<std::int64_t>(other.wrTime)))(index); });
        };
        if (std::ranges::distance(candidates) == 1 && !claimed(*candidates.begin())) {
            const std::size_t index = *candidates.begin();
            std::erase(_edges, index);
            addPair({.index = index, .wrTime = event.wrTime});
            store(event, static_cast<double>(index), static_cast<double>(index), true, samples.firstUnpublished, result);
            return true;
        }
        const double p = predictedByPairs.value_or(hostIndex);
        result.messages.push_back(std::format("{}: {} edges within ±{} of its host time, placed at {:.1f}", name, std::ranges::distance(candidates), timeout, p));
        store(event, std::floor(p), p, true, samples.firstUnpublished, result);
        return true;
    }

    /// `trigger_offset`: from the sample to the event, against the prediction `p` (the residual on an edge)
    void store(const Pending& event, double index, double p, bool unconfirmed, std::size_t firstUnpublished, MatcherResult& result) {
        const std::string name = event.map.value_or<std::string>(gr::tag::kTriggerName, std::string{});
        if (index < static_cast<double>(firstUnpublished)) {
            ++_nLate;
            result.messages.push_back(std::format("{}: late, its sample {:.0f} is published already (sample {} next); {} late so far", name, index, firstUnpublished, _nLate));
            return;
        }
        gr::property_map map = event.map;
        map.insert_or_assign(gr::tag::kTriggerOffset, static_cast<float>((index - p) / (slope() * 1e9)));
        gr::property_map meta = map.value_or<gr::property_map>(gr::tag::kTriggerMetaInfo, gr::property_map{});
        meta.insert_or_assign(kNLateEventsKey, _nLate);
        if (fitValid()) {
            meta.insert_or_assign(kLocalClockDriftKey, slope() * 1e9 / _nominalRate - 1.0);
        }
        map.insert_or_assign(gr::tag::kTriggerMetaInfo, std::move(meta));
        if (unconfirmed) {
            detail::setAcquisitionFlag(map, kUnconfirmedPairingFlag);
        }
        _placed.push_back({.index = static_cast<std::size_t>(index), .map = std::move(map)});
    }
};

/// the host time [ns] of a stream's sample 0: the lower envelope over polls of (poll time − samples since the start / rate), since a
/// sample reaches the host only after it was taken (a delivery delay makes a poll's estimate later, never earlier); it rises by at
/// most `TimingMatcher::kClockTolerance` per second, so a device clock slower than the host's is followed
struct StreamStartEstimate {
    std::optional<std::int64_t> startNs{};
    std::int64_t                updatedNs = 0;

    /// for a poll that delivered samples: one without bounds nothing (also those while the unit opens, which takes seconds)
    void update(std::int64_t pollNs, std::uint64_t samplesSinceStart, double sampleRate) {
        const std::int64_t estimate = pollNs - std::llround(static_cast<double>(samplesSinceStart) * 1e9 / sampleRate);
        startNs                     = startNs ? std::min<std::int64_t>(*startNs + std::llround(TimingMatcher::kClockTolerance * static_cast<double>(pollNs - updatedNs)), estimate) : estimate;
        updatedNs                   = pollNs;
    }
};

/// the end of the samples taken `holdBackNs` before `nowNs` or earlier, within `firstUnpublished` … `acquiredEnd`: a timing tag that
/// arrives later still finds its sample held
[[nodiscard]] inline std::size_t heldBackEnd(std::int64_t nowNs, std::int64_t holdBackNs, const HostTimeBase& host, std::size_t firstUnpublished, std::size_t acquiredEnd) {
    const double index = std::floor(host.indexOf(nowNs - holdBackNs));
    return std::clamp(index > 0.0 ? static_cast<std::size_t>(index) : 0UZ, firstUnpublished, acquiredEnd);
}

} // namespace timingmatcher
} // namespace fair::picoscope

#endif // GR_DIGITIZERS_TIMINGMATCHER_HPP
