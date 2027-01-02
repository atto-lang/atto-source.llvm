// Swaps the code of one live HTTP actor and checks what it keeps and when it
// changes. Run by scripts/test-native-http-actor-upgrade.sh.
//   native_http_actor_upgrade_test SERVER IMAGE SHA256 OTHER_IMAGE SHA256
#include <arpa/inet.h>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
namespace {
using Clock = std::chrono::steady_clock;
pid_t server = -1;
int control = -1, output = -1;
uint16_t port = 0;
#define REQUIRE(condition)                                                                                             \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                       \
            if (server > 0)                                                                                            \
                (void)::kill(server, SIGKILL);                                                                         \
            std::_Exit(1);                                                                                             \
        }                                                                                                              \
    } while (0)
std::string line(int fd) {
    std::string result;
    for (char byte = 0; ::read(fd, &byte, 1) == 1 && byte != '\n';)
        result += byte;
    return result;
}
std::string operate(const std::string &request) {
    const auto text = request + "\n";
    REQUIRE(::write(control, text.data(), text.size()) == static_cast<ssize_t>(text.size()));
    return line(control);
}
struct Answer {
    std::string body;
    Clock::time_point at;
};
Answer get(const char *path) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const timeval limit{10, 0};
    REQUIRE(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit));
    REQUIRE(!::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof address));
    const auto text = std::string("GET ") + path + " HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n";
    REQUIRE(::send(fd, text.data(), text.size(), 0) == static_cast<ssize_t>(text.size()));
    std::string seen;
    char bytes[4096];
    for (ssize_t count; (count = ::recv(fd, bytes, sizeof bytes, 0)) > 0;)
        seen.append(bytes, static_cast<size_t>(count));
    ::close(fd);
    REQUIRE(seen.rfind("HTTP/1.1 200 ", 0) == 0);
    return {seen.substr(seen.find("\r\n\r\n") + 4), Clock::now()};
}
std::future<Answer> later(const char *path) {
    auto result = std::async(std::launch::async, get, path);
    // Keep the order in which the actor receives them.
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    return result;
}
} // namespace
int main(int argc, char **argv) {
    REQUIRE(argc == 6);
    int operators[2], pipes[2];
    REQUIRE(!::socketpair(AF_UNIX, SOCK_STREAM, 0, operators) && !::pipe(pipes));
    server = ::fork();
    if (!server) {
        (void)::dup2(pipes[1], 1);
        ::close(operators[0]);
        const auto fd = std::to_string(operators[1]);
        (void)::setenv("ATTO_ROOT_CARRIERS", "2", 1);
        ::execl(argv[1], argv[1], "0", "8", "2", "--actor-control-fd", fd.c_str(), static_cast<char *>(nullptr));
        std::_Exit(127);
    }
    ::close(operators[1]);
    ::close(pipes[1]);
    control = operators[0];
    output = pipes[0];
    port = static_cast<uint16_t>(std::atoi(line(output).c_str()));
    REQUIRE(port);

    REQUIRE(get("/").body == "v1 kept 1");
    // Only the exact bytes are loaded, and loading alone changes nothing.
    const std::string path = argv[2], sha = argv[3];
    REQUIRE(operate("load " + std::string(64, 'a') + " " + path) == "error 1 INVALID_ARTIFACT");
    REQUIRE(operate("load " + sha + " " + path) == "ok image=2");
    REQUIRE(get("/").body == "v1 kept 2");

    // A suspended receive stays on its code. Mail is kept, and the actor
    // changes before the first message after the last old receive.
    auto slow = later("/slow");
    REQUIRE(operate("rollout 1 2 10000 0 0 Counter") == "ok generation=1");
    REQUIRE(operate("progress Counter") == "ok generation=1 moved=0 waiting=1 failed=0 other=0");
    auto first = later("/"), second = later("/"), third = later("/");
    const auto ended = slow.get();
    REQUIRE(ended.body == "v1 slow");
    REQUIRE(first.get().body == "v1 kept 3");
    const auto held = second.get();
    REQUIRE(held.body == "v2 kept 4" && held.at >= ended.at - std::chrono::milliseconds(50));
    REQUIRE(third.get().body == "v2 kept 5");
    REQUIRE(operate("progress Counter") == "ok generation=1 moved=1 waiting=0 failed=0 other=0");

    // Refusals leave the actor as it was.
    REQUIRE(operate("load " + std::string(argv[5]) + " " + argv[4]) == "ok image=3");
    REQUIRE(operate("rollout 2 3 10000 0 1 Counter") == "error 2 INCOMPATIBLE");
    REQUIRE(operate("rollout 1 2 10000 0 0 Counter") == "error 3 STALE_GENERATION");
    REQUIRE(operate("rollout 1 9 10000 0 1 Counter") == "error 6 BAD_MEMBER");
    REQUIRE(operate("rollout 1 2 10001 0 1 Counter") == "error 7 INVALID_ARGUMENT");
    REQUIRE(get("/").body == "v2 kept 6");

    // Back to the program's own code, again with its state.
    REQUIRE(operate("rollout 1 2 0 0 1 Counter") == "ok generation=2");
    REQUIRE(get("/").body == "v1 kept 7");

    // The server does not need its operator.
    ::close(control);
    REQUIRE(get("/").body == "v1 kept 8");
    REQUIRE(!::kill(server, SIGTERM));
    int status = 0;
    REQUIRE(::waitpid(server, &status, 0) == server && WIFEXITED(status));
    std::puts("NATIVE_HTTP_ACTOR_UPGRADE_PASS");
}
