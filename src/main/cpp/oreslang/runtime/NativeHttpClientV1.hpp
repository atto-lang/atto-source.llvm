#pragma once
#include "oreslang/runtime/NativeActorScheduler.h"
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace oreslang::runtime::http_client {
// Largest body chunk a guest may ask for (atto-spec hosted-http-byte-pool-v1).
inline constexpr size_t max_body_chunk = 8192;
using Headers = std::vector<std::pair<std::string, std::string>>;
enum class ErrorKind : int64_t {
    transport = 1,
    permission = 2,
    resource = 3,
    timeout = 4,
    invalid_utf8 = 5,
    consumed = 6
};
struct Error {
    ErrorKind kind = ErrorKind::transport;
    std::string message;
};
struct Endpoint {
    std::string address;
    uint16_t port = 0;
    bool operator<(const Endpoint &other) const noexcept;
    bool operator==(const Endpoint &other) const noexcept;
};
struct Url {
    Endpoint endpoint;
    std::string target;
};
std::optional<Endpoint> numeric_endpoint(std::string_view text);
std::optional<Url> parse_http_url(std::string_view text);
uint64_t monotonic_ns() noexcept;
struct Limits {
    uint64_t max_connections = 0, max_waiters = 0, idle_ms = 0, max_age_ms = 0, timeout_ms = 0;
};
enum class Progress { ready, parked, failed };
enum class WaitKind { none, pool, readable, writable };
struct Wait {
    WaitKind kind = WaitKind::none;
    int fd = -1;
    uint64_t deadline = 0;
};
struct PoolCounters {
    uint64_t physical_connects = 0, reused = 0, idle_expired = 0, rejected = 0;
    size_t live = 0, idle = 0, waiters = 0;
};
class Pool {
    struct Socket {
        int fd = -1;
        uint64_t created = 0, idle_since = 0;
    };
    struct Waiter {
        uint64_t id = 0;
        OresNativeActorScheduler *scheduler = nullptr;
        OresNativeWakeTicket ticket{};
    };
    struct Origin {
        Limits limits;
        size_t live = 0;
        std::deque<Socket> idle;
        std::deque<Waiter> waiters;
        PoolCounters counters;
    };
    std::mutex mutex_;
    std::set<Endpoint> allowed_;
    std::map<Endpoint, Origin> origins_;
    uint64_t next_id_ = 1;
    std::map<uint64_t, Waiter> reactor_waits_;
    void expire_locked(Origin &, uint64_t now);
    void notify_locked(Origin &);

  public:
    struct Lease {
        Endpoint endpoint;
        int fd = -1;
        uint64_t created = 0;
        bool owned = false;
    };
    Pool() = default;
    ~Pool();
    Pool(const Pool &) = delete;
    Pool &operator=(const Pool &) = delete;
    bool grant(const Endpoint &endpoint);
    bool authorized(const Endpoint &endpoint);
    bool configure(std::string_view origin, Limits limits, Error &error);
    bool begin(const Endpoint &, uint64_t &id, uint64_t &deadline, Error &error);
    Progress acquire(const Endpoint &, uint64_t id, Lease &, Error &error);
    bool arm_operation(const Endpoint &, uint64_t id, OresNativeActorScheduler *, OresNativeWakeTicket, bool pool_wait);
    void disarm_operation(uint64_t id);
    void revoke();
    void cancel_wait(const Endpoint &, uint64_t id);
    void release(Lease &, bool reusable);
    void expire();
    std::optional<PoolCounters> counters(const Endpoint &);
};
class Exchange {
    enum class Phase { acquire, connect, send, headers, body, failed, closed };
    enum class Framing { none, length, chunked, until_eof };
    enum class ChunkPhase { size, data, ending, trailers, done };
    Pool *pool_;
    Url url_{};
    Pool::Lease lease_{};
    uint64_t id_ = 0, deadline_ = 0;
    Phase phase_ = Phase::failed;
    Wait wait_{};
    Error error_{};
    std::string request_, input_;
    size_t sent_ = 0, header_total_ = 0, trailer_total_ = 0;
    uint64_t remaining_ = 0, chunk_remaining_ = 0, body_total_ = 0;
    unsigned informational_ = 0;
    bool head_only_ = false, keep_alive_ = false, eof_ = false, body_complete_ = false;
    Framing framing_ = Framing::none;
    ChunkPhase chunk_phase_ = ChunkPhase::size;
    int status_ = 0;
    Headers headers_;
    Progress fail(ErrorKind, std::string);
    Progress block(WaitKind);
    Progress receive();
    Progress parse_head();
    Progress parse_chunk(size_t max, std::vector<uint8_t> &out);
    Progress complete_body();

  public:
    explicit Exchange(Pool &pool) : pool_(&pool) {}
    ~Exchange();
    Exchange(const Exchange &) = delete;
    Exchange &operator=(const Exchange &) = delete;
    bool start(std::string_view method, std::string_view url, const Headers &);
    Progress advance_headers();
    Progress read_chunk(size_t max, std::vector<uint8_t> &out);
    bool arm_reactor_wait(OresNativeActorScheduler *, OresNativeWakeTicket);
    const Wait &wait() const noexcept { return wait_; }
    const Error &error() const noexcept { return error_; }
    int status() const noexcept { return status_; }
    const Headers &headers() const noexcept { return headers_; }
    bool body_complete() const noexcept { return body_complete_; }
    bool close() noexcept;
};
} // namespace oreslang::runtime::http_client
