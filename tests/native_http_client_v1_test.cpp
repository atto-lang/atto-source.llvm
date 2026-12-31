#include "oreslang/runtime/NativeHttpClientV1.hpp"
#include <chrono>
#include <cstdlib>
#include <poll.h>
#include <thread>
using namespace oreslang::runtime::http_client;
namespace {
void require(bool condition) {
    if (!condition)
        std::abort();
}
Progress head(Exchange &exchange) {
    for (;;) {
        auto result = exchange.advance_headers();
        if (result != Progress::parked)
            return result;
        const auto wait = exchange.wait();
        if (wait.kind == WaitKind::pool)
            return result;
        pollfd fd{wait.fd, static_cast<short>(wait.kind == WaitKind::readable ? POLLIN : POLLOUT), 0};
        require(poll(&fd, 1, 2000) > 0);
    }
}
Progress chunk(Exchange &exchange, size_t size, std::vector<uint8_t> &out) {
    for (;;) {
        auto result = exchange.read_chunk(size, out);
        if (result != Progress::parked)
            return result;
        pollfd fd{exchange.wait().fd, POLLIN, 0};
        require(poll(&fd, 1, 2000) > 0);
    }
}
std::string body(Exchange &exchange) {
    std::string result;
    std::vector<uint8_t> bytes;
    for (;;) {
        require(chunk(exchange, 3, bytes) == Progress::ready);
        if (bytes.empty())
            break;
        result.append(bytes.begin(), bytes.end());
    }
    return result;
}
} // namespace
int main(int argc, char **argv) {
    require(argc == 2);
    const std::string origin = "http://127.0.0.1:" + std::string(argv[1]);
    const auto endpoint = parse_http_url(origin)->endpoint;
    Pool pool;
    Error error;
    require(pool.configure(origin, Limits{1, 1, 30, 1000, 2000}, error));
    {
        Exchange denied(pool);
        require(!denied.start("GET", origin + "/fixed", {}));
        require(denied.error().kind == ErrorKind::permission);
    }
    require(pool.grant(endpoint));
    require(!pool.configure(origin, Limits{1, 1, 30, 1000, 2000}, error));
    {
        Exchange first(pool);
        require(first.start("GET", origin + "/fixed", {{"Accept", "application/octet-stream"}}));
        require(head(first) == Progress::ready && first.status() == 200);
        require(body(first) == std::string("A\0B", 3));
        require(first.close());
    }
    {
        Exchange second(pool);
        require(second.start("GET", origin + "/chunked", {}));
        require(head(second) == Progress::ready);
        require(body(second) == "abcde");
        require(second.close());
    }
    auto counters = pool.counters(endpoint);
    require(counters && counters->physical_connects == 1 && counters->reused == 1 && counters->idle == 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    pool.expire();
    counters = pool.counters(endpoint);
    require(counters && counters->live == 0 && counters->idle_expired == 1);
    {
        Exchange held(pool), waiting(pool), rejected(pool);
        require(held.start("GET", origin + "/fixed", {}));
        require(head(held) == Progress::ready);
        require(waiting.start("GET", origin + "/fixed", {}));
        require(head(waiting) == Progress::parked && waiting.wait().kind == WaitKind::pool);
        require(rejected.start("GET", origin + "/fixed", {}));
        require(head(rejected) == Progress::failed && rejected.error().kind == ErrorKind::resource);
        require(held.close());
        require(head(waiting) == Progress::ready);
        require(body(waiting) == std::string("A\0B", 3));
    }
    {
        Exchange bad(pool);
        require(bad.start("GET", origin + "/bad", {}));
        require(head(bad) == Progress::failed);
    }
    {
        Exchange truncated(pool);
        require(truncated.start("GET", origin + "/truncated", {}));
        require(head(truncated) == Progress::ready);
        std::vector<uint8_t> bytes;
        require(chunk(truncated, 3, bytes) == Progress::ready && bytes.size() == 2);
        require(chunk(truncated, 3, bytes) == Progress::failed);
    }
    {
        Exchange closed(pool);
        require(closed.start("GET", origin + "/close", {}));
        require(head(closed) == Progress::ready);
        require(body(closed) == "close");
    }
    {
        Exchange huge(pool);
        require(huge.start("GET", origin + "/huge", {}));
        require(head(huge) == Progress::failed && huge.error().kind == ErrorKind::resource);
    }
    // The provider owns these fields, so each is refused before any I/O.
    for (const char *name : {"Host", "Content-Length", "Transfer-Encoding", "Connection", "Keep-Alive",
                             "Proxy-Connection", "TE", "te", "Trailer", "Upgrade"}) {
        Exchange reserved(pool);
        require(!reserved.start("GET", origin + "/fixed", {{name, "trailers"}}));
        require(reserved.error().kind == ErrorKind::transport);
    }
    {
        Exchange largest(pool);
        require(largest.start("GET", origin + "/fixed", {}));
        require(head(largest) == Progress::ready);
        std::vector<uint8_t> bytes;
        require(chunk(largest, 8192, bytes) == Progress::ready && bytes.size() == 3);
        require(largest.close());
    }
    for (const size_t size : {size_t{0}, size_t{8193}, size_t{65536}}) {
        Exchange bounded(pool);
        require(bounded.start("GET", origin + "/fixed", {}));
        require(head(bounded) == Progress::ready);
        std::vector<uint8_t> bytes;
        require(chunk(bounded, size, bytes) == Progress::failed);
        require(bounded.error().kind == ErrorKind::resource);
    }
    counters = pool.counters(endpoint);
    require(counters && counters->live == 0 && counters->waiters == 0 && counters->rejected == 1);
}
