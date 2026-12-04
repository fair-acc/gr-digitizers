#ifndef GR_DIGITIZERS_PROCESSHELPER_HPP
#define GR_DIGITIZERS_PROCESSHELPER_HPP
#include <arpa/inet.h>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <netinet/in.h>
#include <signal.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

class Process {
public:
    explicit Process(const std::vector<std::string>& args) {
        if (const pid_t pid = fork(); pid == -1) {
            throw std::runtime_error("fork failed");
        } else if (pid == 0) { // Child process: build argv and exec
            std::vector<char*> argv;
            for (const auto& arg : args) {
                argv.push_back(const_cast<char*>(arg.c_str()));
            }
            argv.push_back(nullptr);
            execvp(argv[0], argv.data()); // replace the forked process with the requested one
            std::exit(EXIT_FAILURE);
        } else { // Parent process: store pid
            _pid = pid;
        }
    }

    ~Process() {
        if (_pid > 0) {
            kill(_pid, SIGTERM);
            waitpid(_pid, nullptr, 0);
        }
    }

    // Prevent copying/moving
    Process(const Process&)            = delete;
    Process& operator=(const Process&) = delete;
    Process(Process&&)                 = delete;
    Process& operator=(Process&&)      = delete;

private:
    pid_t _pid = -1;
};

/// `true` once a server accepts TCP connections on `port` of localhost, `false` after `timeout` (a JVM takes seconds to start under load)
[[nodiscard]] inline bool awaitTcpPort(std::uint16_t port, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    do {
        sockaddr_in address{};
        address.sin_family      = AF_INET;
        address.sin_port        = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        const int  fd           = socket(AF_INET, SOCK_STREAM, 0);
        const bool accepted     = fd >= 0 && connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
        if (fd >= 0) {
            close(fd);
        }
        if (accepted) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

#endif // GR_DIGITIZERS_PROCESSHELPER_HPP
