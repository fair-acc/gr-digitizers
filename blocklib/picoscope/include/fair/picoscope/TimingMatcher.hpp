#ifndef GR_DIGITIZERS_TIMINGMATCHER_HPP
#define GR_DIGITIZERS_TIMINGMATCHER_HPP
#include <cmath>
#include <deque>
#include <string_view>

#include <gnuradio-4.0/Buffer.hpp>
#include <gnuradio-4.0/Tag.hpp>

namespace fair::picoscope::timingmatcher {
using namespace std::chrono_literals;

struct MatcherResult {
    std::size_t                  processedTags    = 0;
    std::size_t                  processedSamples = 0;
    std::size_t                  processedEdges   = 0; // the leading trigger edges consumed (matched or published as UNKNOWN_EVENT); the caller presents the others again
    std::deque<gr::property_map> tagMaps{};            // owns property_map data; tags reference these (deque doesn't reallocate)
    std::vector<gr::Tag>         tags{};               // Tags reference maps in tagMaps
    std::vector<std::string>     messages{};           // diagnostic or error messages

    MatcherResult()                                = default;
    MatcherResult(const MatcherResult&)            = delete;
    MatcherResult& operator=(const MatcherResult&) = delete;
    MatcherResult(MatcherResult&&)                 = default;
    MatcherResult& operator=(MatcherResult&&)      = default;
};

/**
 * matches each tag from a span of tags to a corresponding trigger pulse.
 *
 *  idx                  123456789012345678901234567890
 *                             ┌─┐       ┌─┐      ┌──┐
 *  pulse                ──────┘ └───────┘ └──────┘  └─
 *  triggerSampleIndices       2                  3
 *  tag                 x   x  x    x             xx       x
 *  tag0 ───────────────┘   │  │    │             ││       │  outdated tag: cannot be matched any more and has to be dropped
 *  evtA ───────────────────┘  │    │             ││       │  tag without corresponding pulse, tag["HW-TRIGGER"] = false and no existing matched tag
 *  evt1 ──────────────────────┘    │             ││       │  regular tag with a corresponding hw edge
 *  evtB ───────────────────────────┘             ││       │  tag without corresponding pulse, tag["HW-TRIGGER"] = false but a tag was matched before
 *                                       !        ││       │  pulse without a tag metadata -> EVENT_UNKNOWN
 *  evt4 ─────────────────────────────────────────┘│       │  first of two overlapping hardware pulses can be treated like a regular pulse
 *  evt5 ──────────────────────────────────────────┘       │  trigger pulses overlap -> position tag relative to the last matched tag
 *  evt6 ──────────────────────────────────────────────────┘  corresponding pulse not yet occurred, has to be retained for the next chunk of data
 */
struct TimingMatcher {
    std::chrono::nanoseconds timeout;
    float                    sampleRate = 1000.f;

    std::optional<std::pair<std::ptrdiff_t, std::uint64_t>> _lastMatchedTag{}; // last successfully matched tag: idx relative to the next unprocessed chunk -> time in ns

    /***
     * verifies that a timing tag contains all the required fields with correct types, so we do not have to have checks everywhere in the matcher code
     */
    static bool checkValidTimingTag(const gr::property_map& tag) {
        constexpr std::array<std::string_view, 4> kRequiredKeys{
            gr::tag::kTriggerTime,
            gr::tag::kTriggerOffset,
            gr::tag::kTriggerName,
            gr::tag::kTriggerMetaInfo,
        };
        if (!std::ranges::all_of(kRequiredKeys, [&tag](auto& k) { return tag.contains(k); })) {
            return false;
        }
        auto metaMapPtr = tag.get_if<gr::property_map>(gr::tag::kTriggerMetaInfo);
        if (!metaMapPtr) {
            return false;
        }
        auto&                                     metaMap = *metaMapPtr;
        constexpr std::array<std::string_view, 2> kRequiredMetaKeys{gr::tag::kLocalTime, "HW-TRIGGER"};
        if (!std::ranges::all_of(kRequiredMetaKeys, [&metaMap](auto& k) { return metaMap.contains(k); })) {
            return false;
        }
        return true;
    }

    // Creates a property_map, stores it in result.tagMaps, and returns a Tag referencing it
    static std::pair<std::size_t, std::size_t> addUnknownEventTag(MatcherResult& result, std::size_t index, std::chrono::nanoseconds currentFlankTime) {
        result.tagMaps.emplace_back(gr::property_map{
            {gr::tag::kTriggerName, "UNKNOWN_EVENT"},
            {gr::tag::kTriggerOffset, 0.0f},
            {gr::tag::kTriggerMetaInfo,
                gr::property_map{
                    {gr::tag::kLocalTime, static_cast<std::uint64_t>(currentFlankTime.count())},
                    {"HW-TRIGGER", false},
                }},
        });
        return {index, result.tagMaps.size() - 1};
    }

    std::optional<std::pair<std::size_t, std::size_t>> alignTagRelativeToLastMatchedAndStore(MatcherResult& result, const gr::property_map& currentTag) {
        if (!_lastMatchedTag.has_value()) {
            return std::nullopt;
        }
        const auto maybeTriggerTime = currentTag.get_if<std::uint64_t>(gr::tag::kTriggerTime);
        const auto maybeTagOffset   = currentTag.get_if<float>(gr::tag::kTriggerOffset);
        assert(maybeTriggerTime && maybeTagOffset);
        if (!maybeTriggerTime || !maybeTagOffset) {
            return std::nullopt;
        }
        const auto currentTagWRTime      = std::chrono::nanoseconds(*maybeTriggerTime);
        const auto currentTagOffset      = std::chrono::round<std::chrono::nanoseconds>(std::chrono::duration<double>(*maybeTagOffset));
        auto [lastIdx, lastTime]         = *_lastMatchedTag;
        const auto           deltaTime   = currentTagWRTime + currentTagOffset - std::chrono::nanoseconds(lastTime);
        const double         delta       = static_cast<double>(deltaTime.count()) * static_cast<double>(sampleRate) / 1e9; // in samples; multiplied first, so whole-sample cases stay exact, and a gap of hours at 80 MS/s stays within one sample
        const auto           deltaIdx    = static_cast<std::ptrdiff_t>(std::floor(delta));
        const auto           deltaOffset = static_cast<float>((delta - static_cast<double>(deltaIdx)) / static_cast<double>(sampleRate));
        const std::ptrdiff_t idx         = lastIdx + deltaIdx;
        if (idx < 0) { // tag was before the current chunk of data
            return std::nullopt;
        };
        std::size_t mapIdx = result.tagMaps.size();
        result.tagMaps.push_back(currentTag);
        result.tagMaps.back().insert_or_assign(gr::tag::kTriggerOffset, deltaOffset);
        return std::make_pair(static_cast<std::size_t>(idx), mapIdx);
    }

    std::pair<std::size_t, std::size_t> getOffsetAdjustedTagAndStore(MatcherResult& result, std::size_t currentFlankIndex, std::chrono::nanoseconds currentTagOffset, const gr::property_map& tagMap) {
        std::size_t mapIdx = result.tagMaps.size();
        result.tagMaps.push_back(tagMap);
        const double deltaT    = static_cast<double>(currentTagOffset.count()) * static_cast<double>(sampleRate) / 1e9; // multiplied first: whole-sample offsets stay exact
        const auto   offsetIdx = static_cast<std::ptrdiff_t>(std::floor(deltaT));
        const double offset    = deltaT - static_cast<double>(offsetIdx);
        const auto   idx       = static_cast<std::ptrdiff_t>(currentFlankIndex) + offsetIdx;
        result.tagMaps.back().insert_or_assign(gr::tag::kTriggerOffset, static_cast<float>(offset / static_cast<double>(sampleRate)));
        return std::make_pair(static_cast<std::size_t>(idx), mapIdx);
    }

    MatcherResult match(const std::span<const gr::property_map> tags, const std::span<const std::size_t>& triggerSampleIndices, const std::size_t nSamples, const std::chrono::nanoseconds localAcqTime) {
        MatcherResult            result;
        std::size_t              triggerIndex = 0;
        std::size_t              nextTag      = 0; // tags before it are consumed or pending
        std::vector<std::size_t> pendingTags;      // events without an edge while no edge was matched yet: placed relative to the next matched edge
        const auto               timeOfSample    = [&](std::size_t index) { return localAcqTime + std::chrono::nanoseconds(std::llround(static_cast<double>(index) * 1e9 / static_cast<double>(sampleRate))); };
        const auto               maxDelaySamples = static_cast<std::size_t>(static_cast<double>(timeout.count()) * 1e-9 * static_cast<double>(sampleRate));
        const std::size_t        safeSamples     = nSamples > maxDelaySamples ? nSamples - maxDelaySamples : 0;
        result.processedSamples                  = safeSamples; // consume at least all samples up to the deadline
        auto pushTagOrdered                      = [&](gr::Tag&& tag, std::string_view source) {
            if (!result.tags.empty() && result.tags.back().index > tag.index) {
                result.messages.emplace_back(std::format("Dropping unordered tag (source={}, newIndex={}, lastIndex={})", source, tag.index, result.tags.back().index));
                return false;
            }
            result.tags.push_back(std::move(tag));
            return true;
        };
        while (nextTag < tags.size() || triggerIndex < triggerSampleIndices.size()) { // keep processing as long as there is either unprocessed pulses or hw edges
            if (nextTag >= tags.size()) {                                             // all event tags processed, checking for potential hw edges
                const auto currentFlankIndex = triggerSampleIndices[triggerIndex];
                const auto currentFlankTime  = timeOfSample(currentFlankIndex);
                if (currentFlankIndex < safeSamples) {
                    // unmatched hw edge found and deadline for tag to arrive has passed -> publish UNKNOWN_EVENT // evtX
                    if (!result.tags.empty() && result.tags.back().index > currentFlankIndex) {
                        // this should normally not happen, but there are some cases where a hardware event is published based on realigning it instead of the hardware edge and so the hardware edge is not consumed
                        result.messages.emplace_back(std::format("Cannot publish UNKNOWN_EVENT at {}, there have already been tags published before at {}", currentFlankIndex, result.tags.back().index));
                    } else {
                        auto [streamIdx, mapIdx] = addUnknownEventTag(result, currentFlankIndex, currentFlankTime);
                        pushTagOrdered({streamIdx, result.tagMaps[mapIdx]}, "UNKNOWN_EVENT");
                    }
                    triggerIndex++;
                    continue;
                } else {
                    break; // hw-edge is too recent -> stop processing and check in the next invocation if we have a matching event tag
                }
            }
            const std::size_t       tagIndex   = nextTag;
            const gr::property_map& currentTag = tags[tagIndex];
            if (!checkValidTimingTag(currentTag)) {
                result.messages.emplace_back(std::format("Invalid timing tag at index {}: {}", tagIndex, currentTag));
                nextTag++;
                continue;
            }
            auto metaMap = currentTag.get_if<gr::property_map>(gr::tag::kTriggerMetaInfo);
            if (!metaMap) {
                nextTag++;
                result.messages.emplace_back(std::format("Invalid type for trigger_meta_info value, expected property map, at index {}: {}", tagIndex, currentTag));
                continue;
            }
            auto* maybeTagLocalTime  = metaMap->get_if<std::uint64_t>(gr::tag::kLocalTime);
            auto* maybeTriggerTime   = currentTag.get_if<std::uint64_t>(gr::tag::kTriggerTime);
            auto* maybeTriggerOffset = currentTag.get_if<float>(gr::tag::kTriggerOffset);
            auto* maybeHWTrigger     = metaMap->get_if<bool>("HW-TRIGGER");
            if (!maybeTagLocalTime || !maybeTriggerTime || !maybeTriggerOffset || !maybeHWTrigger) {
                nextTag++;
                result.messages.emplace_back(std::format("Invalid type for local_time/trigger_time/trigger_offset/HW-TRIGGER, expected uint64_t/uint64_t/float/bool, at index {}: {}", tagIndex, currentTag));
                continue;
            }
            const auto currentTagLocalTime = std::chrono::nanoseconds(*maybeTagLocalTime);
            const auto currentTagWRTime    = std::chrono::nanoseconds(*maybeTriggerTime);
            const auto currentTagOffset    = std::chrono::round<std::chrono::nanoseconds>(std::chrono::duration<double>(*maybeTriggerOffset));
            const auto placeWithoutEdge    = [&] { // relative to the last matched edge, or pending until an edge is matched; `false`: beyond this chunk, look again next time
                if (!_lastMatchedTag) {
                    pendingTags.push_back(tagIndex);
                    nextTag++;
                    return true;
                }
                if (auto opt = alignTagRelativeToLastMatchedAndStore(result, currentTag)) {
                    auto [streamIdx, mapIdx] = *opt;
                    if (streamIdx >= nSamples) {
                        result.tagMaps.pop_back();
                        return false;
                    }
                    result.processedSamples = std::max(result.processedSamples, streamIdx);
                    pushTagOrdered({streamIdx, result.tagMaps[mapIdx]}, "realigned");
                } else {
                    result.messages.emplace_back(std::format("Failed to realign tag relative to last matched trigger: {}", currentTag));
                }
                nextTag++;
                return true;
            };
            if (triggerIndex >= triggerSampleIndices.size()) {                                      // there are remaining events, but no more hw edges to match
                if (!*maybeHWTrigger || (currentTagLocalTime + timeout) < timeOfSample(nSamples)) { // no edge announced, or it cannot arrive any more
                    if (placeWithoutEdge()) {
                        continue;
                    }
                }
                break; // tag will not be consumed and handled in the next iteration
            }
            // below we still have tags and hw edges to match
            const auto currentFlankIndex = triggerSampleIndices[triggerIndex];
            const auto currentFlankTime  = timeOfSample(currentFlankIndex);

            if ((currentTagLocalTime + timeout) < localAcqTime) { // outdated tag -> drop // evt0 in diagram
                nextTag++;
                result.messages.emplace_back(std::format("dropping outdated tag1: {}", currentTag));
                continue;
            }

            if (!*maybeHWTrigger || (currentTagLocalTime + timeout) < currentFlankTime) {
                // event either explicitly has no hardware trigger or the next hw edge is too far away // evtA, evtB or evt5 in the diagram
                if (placeWithoutEdge()) {
                    continue;
                }
                break;
            }

            if ((currentFlankTime + timeout) < currentTagLocalTime) { // hw edge without corresponding event
                if (!result.tags.empty() && result.tags.back().index > currentFlankIndex) {
                    result.messages.emplace_back(std::format("Cannot publish UNKNOWN_EVENT at {}, there have already been tags published before at {}", currentFlankIndex, result.tags.back().index));
                } else {
                    auto [streamIdx, mapIdx] = addUnknownEventTag(result, currentFlankIndex, currentFlankTime);
                    pushTagOrdered({streamIdx, result.tagMaps[mapIdx]}, "UNKNOWN_EVENT");
                }
                result.processedSamples = std::max(result.processedSamples, currentFlankIndex);
                triggerIndex++; // skip outdated timing message(s)
                continue;
            }

            if (auto idx = alignTagRelativeToLastMatchedAndStore(result, currentTag)) {
                constexpr std::size_t kIndexTolerance = 3;
                if (std::max(idx->first, currentFlankIndex) - std::min(idx->first, currentFlankIndex) > kIndexTolerance) {
                    result.messages.emplace_back(std::format("Possible wrong matching, lastMatchedTag can be wrongly assigned. Difference between currentTagIndex:{} and currentFlankIndex:{} is more than tolerance ({})", //
                        idx->first, currentFlankIndex, kIndexTolerance));
                }
                // Note: alignTagRelativeToLastMatchedAndStore already added the map to result.tagMaps
                result.tagMaps.pop_back(); // undo the addition since we're only using it for diagnostics
            }

            // regular case, next hw edge belongs to the next tag
            _lastMatchedTag = {currentFlankIndex, std::chrono::nanoseconds(currentTagWRTime).count()};
            for (const std::size_t pending : pendingTags) { // align all previously unaligned tags relative to this one
                if (auto opt = alignTagRelativeToLastMatchedAndStore(result, tags[pending])) {
                    auto [streamIdx, mapIdx] = *opt;
                    pushTagOrdered({streamIdx, result.tagMaps[mapIdx]}, "realigned-unmatchedEvent");
                } else {
                    result.messages.emplace_back(std::format("Failed to realign tag relative to last matched trigger: {}", tags[pending]));
                }
            }
            pendingTags.clear();
            {
                auto [streamIdx, mapIdx] = getOffsetAdjustedTagAndStore(result, currentFlankIndex, currentTagOffset, currentTag);
                pushTagOrdered({streamIdx, result.tagMaps[mapIdx]}, "matched");
            }
            result.processedSamples = std::max(result.processedSamples, currentFlankIndex);
            nextTag++;
            triggerIndex++;
        } // (nextTag < tags.size() || triggerIndex < triggerSampleIndices.size())

        if (_lastMatchedTag) { // re-adjust the last matched tag index relative to the start of the next sample chunk
            _lastMatchedTag->first -= static_cast<long>(result.processedSamples);
        }
        const auto  lastSampleTime = timeOfSample(nSamples);
        std::size_t nOutdated      = 0UZ; // drop pending events that can no longer be matched, oldest first
        for (const std::size_t pending : pendingTags) {
            const auto pendingLocalTime = std::chrono::nanoseconds(*tags[pending].get_if<gr::property_map>(gr::tag::kTriggerMetaInfo)->get_if<std::uint64_t>(gr::tag::kLocalTime)); // checked when it became pending
            if (pendingLocalTime >= lastSampleTime - 2 * timeout) {                                                                                                                 // needs twice the timeout, since it is already contained once in the unpublished samples
                break;
            }
            result.messages.emplace_back(std::format("dropping outdated(lastSampletTime={}, timeout={}) tag3: {}", lastSampleTime, timeout, tags[pending]));
            ++nOutdated;
        }
        pendingTags.erase(pendingTags.begin(), pendingTags.begin() + static_cast<std::ptrdiff_t>(nOutdated));
        result.processedTags  = pendingTags.empty() ? nextTag : pendingTags.front(); // the caller consumes a prefix: from the first pending event on, tags are presented again
        result.processedEdges = triggerIndex;
        return result;
    }

    void reset() { _lastMatchedTag = std::nullopt; }
};

} // namespace fair::picoscope::timingmatcher

#endif // GR_DIGITIZERS_TIMINGMATCHER_HPP
