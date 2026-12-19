#include <gnuradio-4.0/Block.hpp>
#include <gnuradio-4.0/Graph.hpp>
#include <gnuradio-4.0/Scheduler.hpp>

#include <fair/opencmw/OpenCmwSource.hpp>
#include <gnuradio-4.0/algorithm/ImChart.hpp>
#include <gnuradio-4.0/meta/UnitTestHelper.hpp>
#include <gnuradio-4.0/testing/TagMonitors.hpp>

#include <boost/ut.hpp>

#include <cstdint>
#include <format>
#include <print>
#include <tuple>
#include <type_traits>

#include "ProcessHelper.hpp"

const boost::ut::suite OpenCmwSourceTests = [] {
    using namespace boost::ut;
    using namespace std::literals;
    using namespace gr;
    using namespace gr::testing;

    "OpenCmwSourceBlockDev"_test = [](bool verbose = true) {
        /* This unit-test depends on the availability of internal infrastructure and will be skipped if the required environment variables are not set up */
        std::println("# CmwSourceBlock DEV - started");

        const char* envNameserver = std::getenv("CMW_NAMESERVER");
        if (envNameserver == nullptr) {
            std::println("skipping BasicCmwLight example test as it relies on the availability of network infrastructure. Define CMW_NAMESERVER environment variable to run this test.");
            return; // skip test
        }

        std::string DEVICE_NAME = "GSITemplateDevice";
        std::string deviceHost{""}; // by default, perform name lookup on the nameserver, explicitly setting this to localhost might be needed in case ssh tunnels are required
        if (const char* envCmwHost = std::getenv("CMW_DEVICE_HOST"); envCmwHost != nullptr) {
            deviceHost = std::string{envCmwHost};
        }

        Graph testGraph;
        auto& src                 = testGraph.emplaceBlock<fair::opencmw::OpenCmwSource>({
            {"url", "rda3://" + deviceHost + "/GSITemplateDevice/Acquisition?ctx=FAIR.SELECTOR.ALL"},
            {"verbose_console", verbose},
        });
        auto& extractFromMapBlock = testGraph.emplaceBlock<fair::opencmw::ExtractFromMap<double>>({{"fieldname", "voltage"}});
        auto& sink                = testGraph.emplaceBlock<TagSink<double, ProcessFunction::USE_PROCESS_ONE>>({{"name", "TagSink1"}});
        expect(testGraph.connect<"out", "in">(src, extractFromMapBlock).has_value());
        expect(testGraph.connect<"out", "in">(extractFromMapBlock, sink).has_value());

        scheduler::Simple<scheduler::ExecutionPolicy::multiThreaded> sched{};
        std::ignore = sched.exchange(std::move(testGraph));
        MsgPortOut toScheduler;
        expect(toScheduler.connect(sched.msgIn).has_value()) << fatal;
        expect(sched.changeStateTo(lifecycle::State::INITIALISED).has_value());
        expect(sched.changeStateTo(lifecycle::State::RUNNING).has_value());
        std::this_thread::sleep_for(5s);
        std::println("stopping scheduler");
        gr::emit<message::Command::Set>(toScheduler, {{gr::message::key::kState, std::string(magic_enum::enum_name(lifecycle::State::REQUESTED_STOP))}}, {.endpoint = block::property::kLifeCycleState, .serviceName = sched.unique_name, .clientRequestID = "test"});
        for (const auto deadline = std::chrono::steady_clock::now() + 5s; sched.state() != lifecycle::State::STOPPED && std::chrono::steady_clock::now() < deadline;) { // the stop request is a message: the sink is read once the scheduler stopped
            std::this_thread::sleep_for(10ms);
        }
        expect(sched.state() == lifecycle::State::STOPPED) << fatal;

        expect(sink._nSamplesProduced == 4_i);
        std::println("sink received samples: {}", sink._samples);

        std::println("# CmwSourceBlock - finished");
    };

    "OpenCmwSourceBlockLocal"_test = []<typename TPolicy>(TPolicy) {
        constexpr bool kVerbose = true;
        std::println("# CmwSourceBlock local mock rda3 server - started");

        // a server per run: `qa_OpenCmwClient` runs its server on 12345 at the same time under `ctest -j`, and the global client context keeps the previous run's connection
        constexpr auto kRda3Port = static_cast<std::uint16_t>(12346U + static_cast<unsigned>(TPolicy::value));
        Process        rda3Server({"java", "-jar", "./DemoRda3Server.jar", "-cfg", std::format("--cmw.rda3.transport.server.port={}", kRda3Port), "-sleep", "1400"});
        expect(awaitTcpPort(kRda3Port, 30s)) << "the RDA3 server did not start" << fatal;

        std::string DEVICE_NAME = "GSITemplateDevice";
        std::string deviceHost  = std::format("rda3://localhost:{}", kRda3Port);

        Graph testGraph;
        auto& src                 = testGraph.emplaceBlock<fair::opencmw::OpenCmwSource>({
            {"url", deviceHost + "/GSITemplateDevice/Acquisition?ctx=FAIR.SELECTOR.ALL"},
            {"verbose_console", kVerbose},
        });
        auto& extractFromMapBlock = testGraph.emplaceBlock<fair::opencmw::ExtractFromMap<double>>({{"fieldname", "voltage"}});
        auto& sink                = testGraph.emplaceBlock<TagSink<double, ProcessFunction::USE_PROCESS_ONE>>({{"name", "TagSink1"}});
        expect(testGraph.connect<"out", "in">(src, extractFromMapBlock).has_value());
        expect(testGraph.connect<"out", "in">(extractFromMapBlock, sink).has_value());

        scheduler::Simple<TPolicy::value> sched{};
        if constexpr (scheduler::blocksWhenIdle(TPolicy::value)) {
            sched.watchdog_timeout = 60'000U; // within the test, only the source's progress notification wakes the parked scheduler
        }
        std::ignore = sched.exchange(std::move(testGraph));
        MsgPortOut toScheduler;
        expect(toScheduler.connect(sched.msgIn).has_value()) << fatal;
        expect(sched.changeStateTo(lifecycle::State::INITIALISED).has_value());
        expect(sched.changeStateTo(lifecycle::State::RUNNING).has_value());
        for (const auto deadline = std::chrono::steady_clock::now() + 20s; sink._nSamplesProduced < 4U && std::chrono::steady_clock::now() < deadline;) { // the server publishes every 1.4 s
            std::this_thread::sleep_for(10ms);
        }
        std::println("stopping scheduler");
        gr::emit<message::Command::Set>(toScheduler, {{gr::message::key::kState, std::string(magic_enum::enum_name(lifecycle::State::REQUESTED_STOP))}}, {.endpoint = block::property::kLifeCycleState, .serviceName = sched.unique_name, .clientRequestID = "test"});
        for (const auto deadline = std::chrono::steady_clock::now() + 5s; sched.state() != lifecycle::State::STOPPED && std::chrono::steady_clock::now() < deadline;) { // the stop request is a message: the sink is read once the scheduler stopped
            std::this_thread::sleep_for(10ms);
        }
        expect(sched.state() == lifecycle::State::STOPPED) << fatal;

        expect(ge(sink._nSamplesProduced, 4U)) << "updates from the server";
        std::println("sink received samples: {}", sink._samples);

        std::println("# CmwSourceBlock - finished");
    } | std::tuple<std::integral_constant<scheduler::ExecutionPolicy, scheduler::ExecutionPolicy::multiThreaded>, std::integral_constant<scheduler::ExecutionPolicy, scheduler::ExecutionPolicy::multiThreadedBlocking>>{};
};

int main() { return boost::ut::cfg<>.run({.report_errors = true}) ? 1 : 0; }
