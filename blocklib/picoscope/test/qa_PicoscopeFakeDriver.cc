#include <boost/ut.hpp>

#include "FakePicoscope.hpp"

#include <fair/picoscope/Picoscope4000a.hpp>

#include <array>
#include <cstdint>
#include <format>
#include <span>
#include <vector>

/**
 * Wrapper and block scenarios against the scripted driver of `FakePicoscope.hpp`: no hardware needed, run by ctest.
 * The ground truth is the fake's sample encoding (channel, capture and index of every value), not the code under test.
 */
namespace fair::picoscope::test {

using Fake4000a = FakePicoscope<Picoscope4000a>;
static_assert(PicoscopeImplementationLike<Fake4000a>);

constexpr std::size_t kChannelB = 1UZ;
constexpr std::size_t kChannelD = 3UZ;

/// polls the wrapper until `nPolls` polls are done or `done()`; every chunk is appended per delivered channel
template<typename TWrapper, typename TDone>
std::vector<std::vector<std::int16_t>> pollWrapper(TWrapper& scope, std::size_t nPolls, TDone done) {
    using namespace boost::ut;
    std::vector<std::vector<std::int16_t>> received;
    for (std::size_t poll = 0UZ; poll < nPolls && !done(received); ++poll) {
        const auto result = scope.poll([&received](std::span<std::span<const std::int16_t>> data, std::int16_t /*overRange*/) {
            received.resize(std::max(received.size(), data.size()));
            for (std::size_t channel = 0UZ; channel < data.size(); ++channel) {
                received[channel].insert(received[channel].end(), data[channel].begin(), data[channel].end());
            }
        });
        expect(result.has_value()) << [&] { return std::format("poll {} failed: {}", poll, result.error().getDescription()); } << fatal;
    }
    return received;
}

const boost::ut::suite<"fake driver: PicoscopeWrapper"> wrapperTests = [] {
    using namespace boost::ut;

    "streaming delivers every sample of each enabled channel once, in acquisition order"_test = [] {
        constexpr std::size_t kTotal = 50'000UZ;
        fakeDevice().reset({.streamingChunks = {700UZ, 0UZ, 1300UZ, 2048UZ}, .streamingTotal = kTotal}); // crosses the 16384-sample overview buffer end
        PicoscopeWrapper<Fake4000a> scope("", false);
        scope.configureChannel(kChannelB, ChannelConfig{.enable = true});
        scope.configureChannel(kChannelD, ChannelConfig{.enable = true});
        scope.startStreamingAcquisition(1e6f);

        const auto received = pollWrapper(scope, 1000UZ, [](const auto& data) { return data.size() == 2UZ && data[0].size() >= kTotal; });

        expect(eq(received.size(), 2UZ) >> fatal);
        for (const auto& [position, channel] : std::array{std::pair{0UZ, kChannelB}, std::pair{1UZ, kChannelD}}) {
            expect(eq(received[position].size(), kTotal));
            std::size_t mismatches = 0UZ;
            for (std::size_t i = 0UZ; i < received[position].size(); ++i) {
                const DecodedSample sample = decodeSample(received[position][i]);
                mismatches += (sample.channel != channel || sample.rest != i % 4096UZ) ? 1UZ : 0UZ;
            }
            expect(eq(mismatches, 0UZ)) << std::format("channel {} at data position {}", channel, position);
        }
    };

    "rapid block with one capture delivers pre- and post-trigger samples of each enabled channel"_test = [] {
        constexpr std::size_t kPre  = 10UZ;
        constexpr std::size_t kPost = 90UZ;
        fakeDevice().reset();
        PicoscopeWrapper<Fake4000a> scope("", false);
        scope.configureChannel(kChannelB, ChannelConfig{.enable = true});
        scope.configureChannel(kChannelD, ChannelConfig{.enable = true});
        scope.startTriggeredAcquisition(1e6f, kPre, kPost, 1UZ, [] {});

        const auto received = pollWrapper(scope, 100UZ, [](const auto& data) { return !data.empty() && !data[0].empty(); });

        expect(eq(received.size(), 2UZ) >> fatal);
        for (const auto& [position, channel] : std::array{std::pair{0UZ, kChannelB}, std::pair{1UZ, kChannelD}}) {
            expect(eq(received[position].size(), kPre + kPost));
            for (std::size_t i = 0UZ; i < received[position].size(); ++i) {
                const DecodedSample sample = decodeSample(received[position][i]);
                expect(eq(sample.channel, channel) && eq(sample.capture(), 0U) && eq(sample.indexInCapture(), i)) << std::format("channel {} sample {}", channel, i);
            }
        }
    };
};

} // namespace fair::picoscope::test

int main() { return boost::ut::cfg<>.run({.report_errors = true}) ? 1 : 0; }
