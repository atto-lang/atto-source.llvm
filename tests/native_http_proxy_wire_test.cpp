// Runs a server compiled from tests/fixtures/http_proxy_data_path_v1.atto and
// checks on the wire what its one pooled actor does after each outcome.
//   native_http_proxy_wire_test SERVER_BINARY [CARRIERS]
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
namespace {
constexpr unsigned proxy_port = 21100, origin_port = 21101;
pid_t server = -1;
#define REQUIRE(condition)                                                                                             \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                       \
            if (server > 0)                                                                                            \
                (void)::kill(server, SIGKILL);                                                                         \
            std::_Exit(1);                                                                                             \
        }                                                                                                              \
    } while (0)
sockaddr_in loopback(unsigned port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return address;
}
void send_all(int fd, const std::string &bytes) {
    size_t at = 0;
    while (at < bytes.size()) {
        const auto count = ::send(fd, bytes.data() + at, bytes.size() - at, 0);
        if (count <= 0)
            return;
        at += static_cast<size_t>(count);
    }
}
std::string read_some(int fd, size_t limit) {
    std::string result(limit, 0);
    size_t at = 0;
    while (at < limit) {
        const auto count = ::recv(fd, result.data() + at, limit - at, 0);
        if (count <= 0)
            break;
        at += static_cast<size_t>(count);
    }
    result.resize(at);
    return result;
}
std::string read_head(int fd) {
    std::string result;
    while (result.find("\r\n\r\n") == std::string::npos) {
        const auto next = read_some(fd, 1);
        if (next.empty())
            break;
        result += next;
    }
    return result;
}
struct Socket {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    Socket() {
        const timeval limit{10, 0};
        REQUIRE(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit));
        const auto address = loopback(proxy_port);
        REQUIRE(!::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof address));
    }
    ~Socket() { ::close(fd); }
    Socket(const Socket &) = delete;
};
bool has(const std::string &text, const char *part) { return text.find(part) != std::string::npos; }
// One request on its own connection, read until the proxy closes it.
std::string ask(const std::string &line, const std::string &rest = "\r\n") {
    Socket client;
    send_all(client.fd, line + " HTTP/1.1\r\nHost: test\r\nConnection: close\r\n" + rest);
    return read_some(client.fd, 1 << 20);
}
std::atomic<int> origin_requests{0};
void origin(int fd) {
    for (;;) {
        const auto head = read_head(fd);
        if (head.empty())
            break;
        ++origin_requests;
        if (has(head, " /echo ")) {
            send_all(fd, "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nX-Origin: o\r\n\r\n" + read_some(fd, 4));
        } else if (has(head, " /limit ")) {
            send_all(fd, "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nbody");
        } else if (has(head, " /empty-cut ")) {
            send_all(fd, "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\n");
            break;
        } else if (has(head, " /cut ")) {
            send_all(fd, "HTTP/1.1 200 OK\r\nContent-Length: 400\r\n\r\npartial");
            // Long enough for the proxy to pass these bytes on first.
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            break;
        } else {
            send_all(fd, "HTTP/1.1 200 OK\r\nContent-Type: a/b\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nbody\r\n0\r\n\r\n");
        }
    }
    ::close(fd);
}
} // namespace
int main(int argc, char **argv) {
    REQUIRE(argc >= 2);
    (void)std::signal(SIGPIPE, SIG_IGN);
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0), one = 1;
    const auto address = loopback(origin_port);
    REQUIRE(!setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one));
    REQUIRE(!::bind(listener, reinterpret_cast<const sockaddr *>(&address), sizeof address) && !::listen(listener, 16));
    std::thread([listener] {
        for (;;)
            if (const int fd = ::accept(listener, nullptr, nullptr); fd >= 0)
                std::thread(origin, fd).detach();
    }).detach();

    const std::string carriers = argc > 2 ? argv[2] : "2";
    int ready[2];
    REQUIRE(!::socketpair(AF_UNIX, SOCK_STREAM, 0, ready));
    server = ::fork();
    if (!server) {
        (void)::dup2(ready[1], 1);
        ::close(listener);
        (void)::setenv("ATTO_ROOT_CARRIERS", carriers.c_str(), 1);
        ::execl(argv[1], argv[1], "0", "8", carriers.c_str(), "--allow-net-listen=127.0.0.1:21100",
                "--allow-net-connect=127.0.0.1:21101", static_cast<char *>(nullptr));
        std::_Exit(127);
    }
    ::close(ready[1]);
    REQUIRE(read_some(ready[0], 6) == "21100\n");

    auto seen = ask("GET /ok");
    REQUIRE(has(seen, "HTTP/1.1 203 ") && has(seen, "Content-Type: text/x-relay\r\n") && has(seen, "x-guest: 1\r\n"));
    REQUIRE(!has(seen, "a/b") && has(seen, "Transfer-Encoding: chunked") && has(seen, "4\r\nbody\r\n0\r\n\r\n"));
    // `response.close()` after a relay succeeds and does nothing.
    REQUIRE(has(ask("GET /closed"), "\r\n\r\n1"));
    // Above the limit, and truncated before the first byte: the guest answers.
    for (const auto *path : {"GET /limit", "GET /empty-cut"}) {
        seen = ask(path);
        REQUIRE(has(seen, "HTTP/1.1 502 ") && has(seen, "not relayed"));
    }
    // Truncated later: the client sees a short body and no second response.
    seen = ask("GET /cut");
    REQUIRE(has(seen, "HTTP/1.1 203 ") && has(seen, "Content-Length: 400\r\n") && !has(seen, "502"));
    REQUIRE(seen.size() >= 7 && seen.substr(seen.size() - 7) == "partial");
    // The body goes to the origin once, and only whole.
    seen = ask("POST /echo", "Content-Length: 4\r\n\r\nping");
    REQUIRE(has(seen, "HTTP/1.1 203 ") && seen.substr(seen.size() - 4) == "ping" && !has(seen, "x-origin"));
    const int before = origin_requests;
    REQUIRE(has(ask("POST /echo", "Content-Length: 9\r\n\r\n123456789"), "HTTP/1.1 413 "));
    REQUIRE(has(ask("POST /used", "Content-Length: 4\r\n\r\nping"), "HTTP/1.1 413 "));
    // A tunnel needs CONNECT and a granted address.
    REQUIRE(has(ask("GET /tunnel"), "HTTP/1.1 403 "));
    REQUIRE(has(ask("CONNECT 127.0.0.1:21102"), "HTTP/1.1 403 "));
    REQUIRE(has(ask("CONNECT 127.0.0.1"), "HTTP/1.1 400 "));
    REQUIRE(has(ask("CONNECT 127.0.0.1:21101", "Content-Length: 1\r\n\r\nx"), "HTTP/1.1 400 "));
    REQUIRE(has(ask("GET ftp://127.0.0.1:21101/"), "HTTP/1.1 400 "));
    REQUIRE(origin_requests == before);
    {
        // One reentrant actor serves other requests during a tunnel, and an
        // idle tunnel ends both sides.
        Socket tunnel;
        send_all(tunnel.fd, "CONNECT 127.0.0.1:21101 HTTP/1.1\r\nHost: 127.0.0.1:21101\r\n\r\nGET /limit HTTP/1.1\r\n\r\n");
        REQUIRE(read_head(tunnel.fd) == "HTTP/1.1 200 Connection Established\r\n\r\n");
        REQUIRE(has(read_head(tunnel.fd), "Content-Length: 4") && read_some(tunnel.fd, 4) == "body");
        REQUIRE(has(ask("GET /ok"), "HTTP/1.1 203 "));
        const auto start = std::chrono::steady_clock::now();
        REQUIRE(read_some(tunnel.fd, 1).empty());
        REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(5));
    }
    {
        // A keep-alive connection stays usable after a relay.
        Socket client;
        for (int i = 0; i < 20; ++i) {
            send_all(client.fd, "GET /limit2 HTTP/1.1\r\nHost: test\r\n\r\n");
            REQUIRE(has(read_head(client.fd), "Connection: keep-alive") && read_some(client.fd, 14) == "4\r\nbody\r\n0\r\n\r\n");
        }
        // The server is stopped while this connection and a tunnel are open.
        Socket tunnel;
        send_all(tunnel.fd, "CONNECT 127.0.0.1:21101 HTTP/1.1\r\nHost: a\r\n\r\n");
        (void)read_head(tunnel.fd);
        REQUIRE(!::kill(server, SIGTERM));
        REQUIRE(read_some(tunnel.fd, 1).empty());
    }
    int status = 0;
    for (int i = 0; i < 100 && !::waitpid(server, &status, WNOHANG); ++i) {
        REQUIRE(i < 99);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    REQUIRE(WIFEXITED(status) || WTERMSIG(status) == SIGTERM);
    std::printf("NATIVE_HTTP_PROXY_WIRE_PASS carriers=%s status=%d\n", carriers.c_str(), status);
    std::fflush(stdout);
    std::_Exit(0);
}
