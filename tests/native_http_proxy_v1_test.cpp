// Relay, forward and tunnel against real loopback sockets. The state machines
// are driven by poll() here; the hosted server drives them by actor wakes.
#include "oreslang/runtime/NativeHttpProxyV1.hpp"
#include <arpa/inet.h>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <functional>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
using namespace oreslang::runtime::http_client;
namespace {
#define REQUIRE(condition)                                                                                             \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                       \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (0)

void send_all(int fd, std::string_view bytes) {
    while (!bytes.empty()) {
        const auto count = ::send(fd, bytes.data(), bytes.size(), 0);
        if (count <= 0)
            return;
        bytes.remove_prefix(static_cast<size_t>(count));
    }
}
std::string read_to_end(int fd) {
    std::string result;
    char bytes[65536];
    for (;;) {
        const auto count = ::recv(fd, bytes, sizeof bytes, 0);
        if (count <= 0)
            return result;
        result.append(bytes, static_cast<size_t>(count));
    }
}
std::string read_head(int fd) {
    std::string result;
    char byte;
    while (result.find("\r\n\r\n") == std::string::npos && ::recv(fd, &byte, 1, 0) == 1)
        result.push_back(byte);
    return result;
}
void quiet(int fd) {
#ifdef SO_NOSIGPIPE
    const int one = 1;
    REQUIRE(!setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one));
#else
    (void)fd;
#endif
}
// Accepts one connection and runs `script` on it.
class Origin {
    int listener_ = -1;
    std::thread thread_;

  public:
    std::string url, authority;
    Endpoint endpoint;
    explicit Origin(std::function<void(int)> script) {
        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof address;
        REQUIRE(!::bind(listener_, reinterpret_cast<sockaddr *>(&address), length) && !::listen(listener_, 4) &&
                !::getsockname(listener_, reinterpret_cast<sockaddr *>(&address), &length));
        authority = "127.0.0.1:" + std::to_string(ntohs(address.sin_port));
        url = "http://" + authority;
        endpoint = *numeric_endpoint(authority);
        thread_ = std::thread([this, script = std::move(script)] {
            const int fd = ::accept(listener_, nullptr, nullptr);
            if (fd < 0)
                return;
            quiet(fd);
            script(fd);
            ::close(fd);
        });
    }
    ~Origin() {
        (void)::shutdown(listener_, SHUT_RDWR);
        ::close(listener_);
        thread_.join();
    }
};
struct Client {
    int peer = -1;
    Downstream down;
    explicit Client(int buffer = 0) {
        int pair[2];
        REQUIRE(!::socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
        peer = pair[1];
        down.fd = pair[0];
        quiet(peer);
        quiet(down.fd);
        if (buffer)
            REQUIRE(!setsockopt(down.fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof buffer));
        REQUIRE(::fcntl(down.fd, F_SETFL, O_NONBLOCK) == 0);
    }
    ~Client() {
        ::close(down.fd);
        leave();
    }
    void leave() {
        if (peer >= 0)
            ::close(peer);
        peer = -1;
    }
};
void wait_for(const Wait &wait) {
    if (wait.kind == WaitKind::yield || wait.kind == WaitKind::pool)
        return;
    short events = 0;
    if (wait.kind != WaitKind::writable)
        events |= POLLIN;
    if (wait.kind == WaitKind::writable || wait.kind == WaitKind::either)
        events |= POLLOUT;
    pollfd fd{wait.fd, events, 0};
    const auto now = monotonic_ns();
    const auto left = wait.deadline > now ? (wait.deadline - now) / 1000000 + 1 : 0;
    REQUIRE(poll(&fd, 1, static_cast<int>(std::min<uint64_t>(left, 5000))) >= 0);
}
Progress head(Exchange &exchange) {
    for (;;) {
        const auto result = exchange.advance_headers();
        if (result != Progress::parked)
            return result;
        wait_for(exchange.wait());
    }
}
Progress finish(Transfer &transfer) {
    for (;;) {
        const auto result = transfer.step();
        if (result != Progress::parked)
            return result;
        REQUIRE(transfer.wait().kind != WaitKind::none);
        wait_for(transfer.wait());
    }
}
void configure(Pool &pool, const Origin &origin, uint64_t timeout_ms = 3000) {
    Error error;
    REQUIRE(pool.grant(origin.endpoint));
    REQUIRE(pool.configure(origin.url, Limits{2, 2, 1000, 1000, timeout_ms}, error));
}
size_t idle(Pool &pool, const Origin &origin) { return pool.counters(origin.endpoint)->idle; }
size_t live(Pool &pool, const Origin &origin) { return pool.counters(origin.endpoint)->live; }
const std::string first_line = "HTTP/1.1 200 Response\r\n";

// Relays `answer` and returns what the client saw.
struct Relayed {
    Progress result;
    Error error;
    Downstream down;
    std::string seen;
    size_t idle, live;
};
Relayed relay(std::string answer, uint64_t limit, bool is_head = false, int status = 200, bool close_origin = false) {
    Origin origin([&](int fd) {
        (void)read_head(fd);
        send_all(fd, answer);
        if (!close_origin)
            (void)read_to_end(fd);
    });
    Relayed out{};
    {
        Pool pool;
        configure(pool, origin, 400);
        Client client;
        client.down.head = is_head;
        std::thread reader([&] { out.seen = read_to_end(client.peer); });
        {
            Exchange exchange(pool);
            REQUIRE(exchange.start(is_head ? "HEAD" : "GET", origin.url + "/", {}));
            REQUIRE(head(exchange) == Progress::ready);
            Relay transfer(client.down, exchange, status, first_line, limit);
            out.result = finish(transfer);
            out.error = transfer.error();
            out.down = client.down;
            out.idle = idle(pool, origin);
            out.live = live(pool, origin);
        }
        (void)::shutdown(client.down.fd, SHUT_RDWR);
        reader.join();
    }
    return out;
}
std::string sized(size_t declared, const std::string &body) {
    return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(declared) + "\r\n\r\n" + body;
}
void relay_framing() {
    const std::string body(300000, 'x');
    auto r = relay(sized(body.size(), body), 1 << 20);
    REQUIRE(r.result == Progress::ready && r.down.finished && r.down.succeeded && !r.down.close && r.idle == 1);
    REQUIRE(r.seen == first_line + "Content-Length: 300000\r\n\r\n" + body);
    r = relay("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n2;x=y\r\nde\r\n0\r\nX-T: 1\r\n\r\n", 5);
    REQUIRE(r.result == Progress::ready && r.idle == 1);
    REQUIRE(r.seen == first_line + "Transfer-Encoding: chunked\r\n\r\n5\r\nabcde\r\n0\r\n\r\n");
    r = relay("HTTP/1.1 200 OK\r\n\r\nuntil end", 100, false, 200, true);
    REQUIRE(r.result == Progress::ready && r.live == 0);
    REQUIRE(r.seen == first_line + "Transfer-Encoding: chunked\r\n\r\n9\r\nuntil end\r\n0\r\n\r\n");
    r = relay(sized(0, ""), 0);
    REQUIRE(r.result == Progress::ready && r.idle == 1 && r.seen == first_line + "Content-Length: 0\r\n\r\n");
    r = relay(sized(77, ""), 0, true);
    REQUIRE(r.result == Progress::ready && r.idle == 1 && r.seen == first_line + "Content-Length: 77\r\n\r\n");
    // A body that the guest hides behind 204 must not reach the client or the pool.
    r = relay(sized(3, "abc"), 10, false, 204);
    REQUIRE(r.result == Progress::ready && r.live == 0 && r.seen == first_line + "\r\n");
}
void relay_failures() {
    auto r = relay(sized(11, "abcdefghijk"), 10);
    REQUIRE(r.result == Progress::failed && r.error.kind == ErrorKind::resource);
    REQUIRE(!r.down.committed && !r.down.finished && r.seen.empty() && r.live == 0);
    // Truncated before the first byte: another response is still possible.
    r = relay(sized(50, ""), 100, false, 200, true);
    REQUIRE(r.result == Progress::failed && !r.down.committed && r.seen.empty() && r.live == 0);
    // Truncated later: a short Content-Length body and a closed connection.
    r = relay(sized(500000, std::string(200000, 'y')), 1 << 20, false, 200, true);
    REQUIRE(r.result == Progress::failed && r.down.finished && !r.down.succeeded && r.down.close && r.live == 0);
    REQUIRE(r.seen.size() < 200100);
    // An undeclared body that crosses the limit never gets its last chunk.
    std::string chunks = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    for (int i = 0; i < 30; ++i)
        chunks += "2710\r\n" + std::string(10000, 'z') + "\r\n";
    r = relay(chunks + "0\r\n\r\n", 250000);
    REQUIRE(r.result == Progress::failed && r.error.kind == ErrorKind::resource && r.down.finished && r.live == 0);
    REQUIRE(r.seen.find("0\r\n\r\n", r.seen.size() - std::min<size_t>(r.seen.size(), 5)) == std::string::npos);
    // The origin stalls after some bytes: the deadline ends both sockets.
    r = relay(sized(100, "partial"), 100);
    REQUIRE(r.result == Progress::failed && r.error.kind == ErrorKind::timeout && r.down.finished && r.live == 0);
}
void client_disconnect_and_backpressure() {
    std::atomic<size_t> sent{0};
    Origin origin([&](int fd) {
        (void)read_head(fd);
        send_all(fd, "HTTP/1.1 200 OK\r\nContent-Length: 200000000\r\n\r\n");
        const std::string block(65536, 'b');
        for (size_t i = 0; i < 3000; ++i) {
            if (::send(fd, block.data(), block.size(), 0) <= 0)
                return;
            sent += block.size();
        }
    });
    Pool pool;
    configure(pool, origin);
    Client client(65536);
    Exchange exchange(pool);
    REQUIRE(exchange.forward("GET", origin.url + "/", {}, {}, {}));
    REQUIRE(head(exchange) == Progress::ready);
    Relay transfer(client.down, exchange, 200, first_line, max_relay_body);
    // Nobody reads: the relay must stop at the client, not read on.
    Progress result = Progress::parked;
    for (int i = 0; i < 100 && transfer.wait().kind != WaitKind::writable; ++i) {
        result = transfer.step();
        REQUIRE(result == Progress::parked);
        if (transfer.wait().kind == WaitKind::readable)
            wait_for(transfer.wait());
    }
    REQUIRE(transfer.wait().kind == WaitKind::writable && transfer.wait().fd == client.down.fd);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    REQUIRE(sent < 20000000);
    client.leave();
    REQUIRE(finish(transfer) == Progress::failed);
    REQUIRE(transfer.error().kind == ErrorKind::transport && client.down.finished && !client.down.succeeded);
    REQUIRE(live(pool, origin) == 0);
}
void forward_requests() {
    std::string seen;
    const std::string body(3000000, 'u');
    {
        Origin origin([&](int fd) {
            seen = read_head(fd);
            std::string rest(body.size(), 0);
            size_t at = 0;
            while (at < rest.size()) {
                const auto count = ::recv(fd, rest.data() + at, rest.size() - at, 0);
                REQUIRE(count > 0);
                at += static_cast<size_t>(count);
            }
            REQUIRE(rest == body);
            send_all(fd, sized(2, "ok"));
            (void)read_to_end(fd);
        });
        Pool pool;
        configure(pool, origin);
        Exchange exchange(pool);
        const Headers inbound{{"host", "client.test"}, {"accept", "text/x"}, {"cookie", "a=1"}, {"cookie", "b=2"},
                              {"connection", "keep-alive, X-Private"}, {"x-private", "1"}, {"te", "trailers"},
                              {"proxy-authorization", "secret"}, {"upgrade", "h2c"}, {"content-length", "3000000"},
                              {"x-drop", "1"}, {"via", "old"}};
        REQUIRE(exchange.forward("POST", origin.url + "/p?q=1", inbound, {{"Via", "1.1 atto"}, {"X-Drop", ""}},
                                 {Upload::Framing::length, body}));
        REQUIRE(head(exchange) == Progress::ready && exchange.status() == 200);
        std::vector<uint8_t> bytes;
        REQUIRE(exchange.read_chunk(10, bytes) == Progress::ready && bytes.size() == 2);
        REQUIRE(exchange.close() && idle(pool, origin) == 1);
    }
    REQUIRE(seen.rfind("POST /p?q=1 HTTP/1.1\r\n", 0) == 0);
    for (const auto *wanted : {"accept: text/x\r\ncookie: a=1\r\ncookie: b=2\r\n", "Via: 1.1 atto\r\n", "Content-Length: 3000000\r\n"})
        REQUIRE(seen.find(wanted) != std::string::npos);
    for (const auto *hidden : {"client.test", "rivate", "trailers", "secret", "h2c", "x-drop", "X-Drop", "old", "Transfer-Encoding"})
        REQUIRE(seen.find(hidden) == std::string::npos);
    {
        Origin origin([&](int fd) {
            seen = read_head(fd);
            while (seen.find("0\r\n\r\n") == std::string::npos) {
                char byte;
                REQUIRE(::recv(fd, &byte, 1, 0) == 1);
                seen.push_back(byte);
            }
            send_all(fd, sized(0, ""));
            (void)read_to_end(fd);
        });
        Pool pool;
        configure(pool, origin);
        Exchange exchange(pool);
        REQUIRE(exchange.forward("PUT", origin.url + "/", {{"transfer-encoding", "chunked"}}, {}, {Upload::Framing::chunked, "hello"}));
        REQUIRE(head(exchange) == Progress::ready);
        REQUIRE(seen.find("Transfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n") != std::string::npos);
    }
    {
        // An early answer stops the upload and retires the connection.
        Origin origin([&](int fd) {
            (void)read_head(fd);
            send_all(fd, "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 413 Too Large\r\nContent-Length: 2\r\n\r\nno");
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        });
        Pool pool;
        configure(pool, origin);
        Exchange exchange(pool);
        const std::string large(64 * 1024 * 1024, 'l');
        REQUIRE(exchange.forward("POST", origin.url + "/", {}, {}, {Upload::Framing::length, large}));
        REQUIRE(head(exchange) == Progress::ready && exchange.status() == 413);
        std::vector<uint8_t> bytes;
        REQUIRE(exchange.read_chunk(10, bytes) == Progress::ready && bytes.size() == 2);
        REQUIRE(exchange.close() && live(pool, origin) == 0);
    }
    Pool none;
    Exchange denied(none), hop(none), method(none);
    REQUIRE(!denied.forward("GET", "http://127.0.0.1:1/", {}, {}, {}) && denied.error().kind == ErrorKind::permission);
    REQUIRE(!hop.forward("GET", "http://127.0.0.1:1/", {}, {{"Transfer-Encoding", "chunked"}}, {}));
    REQUIRE(hop.error().kind == ErrorKind::transport);
    REQUIRE(!method.forward("CONNECT", "http://127.0.0.1:1/", {}, {}, {}));
}
void response_fields() {
    std::string text;
    append_end_to_end(text, {{"content-type", "a/b"}, {"set-cookie", "one=1"}, {"set-cookie", "two=2"}, {"via", "1.1 x"},
                             {"connection", "keep-alive, X-Hop"}, {"x-hop", "1"}, {"content-length", "4"},
                             {"keep-alive", "timeout=5"}, {"etag", "\"v\""}}, {{"via", "1.1 atto"}});
    REQUIRE(text == "content-type: a/b\r\nset-cookie: one=1\r\nset-cookie: two=2\r\netag: \"v\"\r\n");
}
void tunnel() {
    constexpr std::string_view established = "HTTP/1.1 200 Connection Established\r\n\r\n";
    const std::string body(5000000, 't');
    {
        // Half-close: the origin answers only after the client ended its side.
        Origin origin([&](int fd) {
            const auto all = read_to_end(fd);
            send_all(fd, "total=" + std::to_string(all.size()) + all.substr(0, 5));
        });
        Pool pool;
        REQUIRE(pool.grant(origin.endpoint));
        Client client;
        client.down.connect = true;
        client.down.early = "early";
        std::string seen;
        std::thread user([&] {
            send_all(client.peer, body);
            REQUIRE(!::shutdown(client.peer, SHUT_WR));
            seen = read_to_end(client.peer);
        });
        Tunnel transfer(client.down, pool, origin.endpoint, 3000);
        REQUIRE(finish(transfer) == Progress::ready);
        REQUIRE(client.down.finished && client.down.succeeded && client.down.close);
        user.join();
        REQUIRE(seen == std::string(established) + "total=5000005early");
    }
    {
        // The origin may end first while the client still sends.
        std::string received;
        {
            Origin origin([&](int fd) {
                send_all(fd, body);
                REQUIRE(!::shutdown(fd, SHUT_WR));
                received = read_to_end(fd);
            });
            Pool pool;
            REQUIRE(pool.grant(origin.endpoint));
            Client client(65536);
            std::string seen;
            std::thread user([&] {
                seen = read_to_end(client.peer);
                send_all(client.peer, "after");
                REQUIRE(!::shutdown(client.peer, SHUT_WR));
            });
            Tunnel transfer(client.down, pool, origin.endpoint, 3000);
            REQUIRE(finish(transfer) == Progress::ready);
            user.join();
            REQUIRE(seen == std::string(established) + body);
        }
        REQUIRE(received == "after");
    }
    {
        Origin origin([](int fd) { (void)read_to_end(fd); });
        Pool pool;
        REQUIRE(pool.grant(origin.endpoint));
        Client client;
        Tunnel transfer(client.down, pool, origin.endpoint, 80);
        REQUIRE(finish(transfer) == Progress::failed && transfer.error().kind == ErrorKind::timeout);
        REQUIRE(client.down.finished && !client.down.succeeded);
        REQUIRE(read_to_end(client.peer) == established);
    }
    {
        // Revoked authority ends a tunnel at its next step.
        Origin origin([](int fd) { (void)read_to_end(fd); });
        Pool pool;
        REQUIRE(pool.grant(origin.endpoint));
        Client client;
        Tunnel transfer(client.down, pool, origin.endpoint, 3000);
        while (!client.down.committed) {
            REQUIRE(transfer.step() == Progress::parked);
            if (!client.down.committed)
                wait_for(transfer.wait());
        }
        pool.revoke();
        REQUIRE(transfer.step() == Progress::failed && transfer.error().kind == ErrorKind::permission);
    }
    std::string closed;
    { closed = Origin([](int) {}).authority; }
    for (const bool granted : {false, true}) {
        Pool pool;
        const auto endpoint = *numeric_endpoint(closed);
        if (granted)
            REQUIRE(pool.grant(endpoint));
        Client client;
        Tunnel transfer(client.down, pool, endpoint, 3000);
        REQUIRE(finish(transfer) == Progress::failed);
        REQUIRE(transfer.error().kind == (granted ? ErrorKind::transport : ErrorKind::permission));
        // Nothing was sent, so the guest can still answer 403 or 502.
        REQUIRE(!client.down.committed && !client.down.finished);
    }
}
} // namespace
int main() {
    relay_framing();
    relay_failures();
    client_disconnect_and_backpressure();
    forward_requests();
    response_fields();
    tunnel();
    std::puts("NATIVE_HTTP_PROXY_V1_PASS");
}
