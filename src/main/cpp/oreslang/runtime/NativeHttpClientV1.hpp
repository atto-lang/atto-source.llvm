#pragma once
#include "oreslang/runtime/NativeActorScheduler.h"
#include <atomic>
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
// Largest body that one guest-visible response or request body may have.
inline constexpr uint64_t max_guest_body = 8 * 1024 * 1024;
// One bounded transfer buffer. A relay or one tunnel direction owns one.
inline constexpr size_t transfer_buffer = 65536;
// Largest body that the runtime copies without making guest values.
inline constexpr uint64_t max_relay_body = INT32_MAX;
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
// `yield` has no event: the caller must run again after other work had a turn.
// `poller` watches a private readiness descriptor, never a data socket.
enum class WaitKind { none, pool, readable, writable, either, poller, yield };
struct Wait {
    WaitKind kind = WaitKind::none;
    int fd = -1;
    uint64_t deadline = 0;
};
struct PoolCounters {
    uint64_t physical_connects = 0, reused = 0, idle_expired = 0, rejected = 0;
    size_t live = 0, idle = 0, waiters = 0;
};
// Names that describe one connection. A proxy never copies them.
bool hop_by_hop(std::string_view lowercase_name) noexcept;
// True when `name` is listed in a Connection header of these fields.
bool named_by_connection(const Headers &, std::string_view lowercase_name);
std::string lowercase(std::string_view);
int close_socket(int fd) noexcept;
// Starts a nonblocking connect. Returns -1 on failure, and sets `connected`
// when no wait is needed.
int open_origin_socket(const Endpoint &, bool &connected, Error &);
// Checks the finished connect and that the peer is the granted address.
Progress finish_origin_connect(int fd, const Endpoint &, Error &);
class ByteQueue {
    std::string bytes_;
    size_t head_ = 0;

  public:
    std::string_view view() const noexcept { return std::string_view(bytes_).substr(head_); }
    size_t size() const noexcept { return bytes_.size() - head_; }
    bool empty() const noexcept { return size() == 0; }
    void clear() noexcept {
        bytes_.clear();
        head_ = 0;
    }
    void consume(size_t count) noexcept {
        head_ += count;
        if (head_ == bytes_.size())
            clear();
    }
    void append(const char *data, size_t count) {
        if (head_ && bytes_.size() + count > bytes_.capacity()) {
            bytes_.erase(0, head_);
            head_ = 0;
        }
        bytes_.append(data, count);
    }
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
    // Grants only grow until revoke, so an unchanged epoch proves authority.
    std::atomic<uint64_t> epoch_{1};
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
    uint64_t epoch() const noexcept { return epoch_.load(std::memory_order_acquire); }
    bool begin(const Endpoint &, uint64_t &id, uint64_t &deadline, Error &error);
    // Authority for one socket that never enters an origin pool (a tunnel).
    bool begin_direct(const Endpoint &, uint64_t &id, Error &error);
    Progress acquire(const Endpoint &, uint64_t id, Lease &, Error &error);
    bool arm_operation(const Endpoint &, uint64_t id, OresNativeActorScheduler *, OresNativeWakeTicket, bool pool_wait);
    void disarm_operation(uint64_t id);
    void revoke();
    void cancel_wait(const Endpoint &, uint64_t id);
    void release(Lease &, bool reusable);
    void expire();
    std::optional<PoolCounters> counters(const Endpoint &);
};
// The request body of `forward`. The bytes stay owned by the caller.
struct Upload {
    enum class Framing { none, length, chunked };
    Framing framing = Framing::none;
    std::string_view body;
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
    std::string request_;
    std::string_view upload_, upload_end_;
    ByteQueue input_;
    size_t sent_ = 0, header_total_ = 0, trailer_total_ = 0;
    uint64_t remaining_ = 0, chunk_remaining_ = 0, body_total_ = 0;
    uint64_t epoch_ = 0, body_limit_ = max_guest_body;
    std::optional<uint64_t> declared_;
    unsigned informational_ = 0;
    bool armed_ = false, forwarding_ = false, upload_stopped_ = false;
    bool head_only_ = false, keep_alive_ = false, eof_ = false, body_complete_ = false;
    Framing framing_ = Framing::none;
    ChunkPhase chunk_phase_ = ChunkPhase::size;
    int status_ = 0;
    Headers headers_;
    Progress fail(ErrorKind, std::string);
    Progress block(WaitKind);
    Progress receive();
    Progress parse_head();
    Progress send_request();
    Progress early_response();
    bool authorized();
    bool begin_request(std::string_view method, std::string_view url);
    bool add_header(std::string_view name, std::string_view value);
    Progress parse_chunk(char *out, size_t max, size_t &count);
    Progress complete_body();

  public:
    explicit Exchange(Pool &pool) : pool_(&pool) {}
    ~Exchange();
    Exchange(const Exchange &) = delete;
    Exchange &operator=(const Exchange &) = delete;
    bool start(std::string_view method, std::string_view url, const Headers &);
    // Copies the end-to-end `inbound` fields. Each `changes` entry replaces a
    // name, or removes it when its value is empty. `upload.body` must outlive
    // the headers phase.
    bool forward(std::string_view method, std::string_view url, const Headers &inbound, const Headers &changes,
                 const Upload &upload);
    Progress advance_headers();
    // Copies at most `max` body bytes. Ready with count 0 means the body ended.
    Progress read_body(char *out, size_t max, size_t &count);
    // Bounds the unread rest of the body. Returns false if its declared length is above it.
    bool limit_body(uint64_t limit);
    // Declared length of the unread rest, or of the absent body after HEAD.
    std::optional<uint64_t> declared_length() const noexcept {
        return framing_ == Framing::length ? remaining_ : declared_;
    }
    uint64_t deadline() const noexcept { return deadline_; }
    // Wakes `ticket` if outbound authority is revoked during a wait.
    bool watch(OresNativeActorScheduler *, OresNativeWakeTicket);
    void settle();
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
