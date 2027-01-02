#pragma once
#include "oreslang/runtime/NativeHttpClientV1.hpp"
#include <memory>

// Byte movement between one claimed client connection and one origin. These
// state machines run inside the owning actor's own turns: they never block a
// carrier, never create a thread, and never turn a byte into a guest value.
namespace oreslang::runtime::http_client {

// The client side of one exchange, lent to the actor while it owns the
// exchange. The transport does not watch or write the socket in that time.
struct Downstream {
    int fd = -1;
    bool close = false;       // The client connection ends after this response.
    bool head = false;        // The request method is HEAD.
    bool connect = false;     // The request method is CONNECT.
    bool committed = false;   // At least one response byte reached the socket.
    bool finished = false;    // The runtime wrote the whole response, or cut it off.
    bool succeeded = false;   // `finished` and the response is complete.
    std::string_view early;   // Bytes that arrived behind a CONNECT head.
    // Cuts the connection, so that a partial response cannot look complete.
    void abort() noexcept;
};

// Work that a relay or tunnel does before it lets other actors run.
inline constexpr size_t transfer_turn_bytes = 1024 * 1024;

class Transfer {
  protected:
    Wait wait_{};
    Error error_{};
    Downstream &client_;
    explicit Transfer(Downstream &client) : client_(client) {}
    Progress park(WaitKind kind, int fd, uint64_t deadline) {
        wait_ = {kind, fd, deadline};
        return Progress::parked;
    }

  public:
    virtual ~Transfer() = default;
    Transfer(const Transfer &) = delete;
    Transfer &operator=(const Transfer &) = delete;
    virtual Progress step() = 0;
    // Ends the operation on every path that is not its own success.
    virtual Progress fail(ErrorKind, std::string message) = 0;
    virtual bool watch(OresNativeActorScheduler *, OresNativeWakeTicket) = 0;
    const Wait &wait() const noexcept { return wait_; }
    const Error &error() const noexcept { return error_; }
};

class Relay final : public Transfer {
    Exchange &origin_;
    std::string head_;
    std::unique_ptr<char[]> buffer_;
    size_t head_sent_ = 0, begin_ = 0, end_ = 0;
    uint64_t max_bytes_;
    bool chunked_ = false, bodyless_, prepared_ = false, last_ = false;
    Progress flush();
    Progress fill();

  public:
    // `head` holds the status line and every field except the framing.
    Relay(Downstream &client, Exchange &origin, int status, std::string head, uint64_t max_bytes);
    ~Relay() override;
    Progress step() override;
    Progress fail(ErrorKind, std::string message) override;
    bool watch(OresNativeActorScheduler *, OresNativeWakeTicket) override;
};

class Tunnel final : public Transfer {
    struct Lane {
        std::unique_ptr<char[]> buffer;
        size_t begin = 0, end = 0;
        bool ended = false, shut = false;
    };
    Pool &pool_;
    Endpoint endpoint_;
    uint64_t id_ = 0, epoch_ = 0, idle_ns_, active_ = 0;
    int origin_ = -1, poller_ = -1;
    bool armed_ = false, copying_ = false;
    Lane up_, down_;
    void settle();
    void retire();
    bool open_poller();
    bool want_write(int fd);
    void drain_poller();
    Progress connect();
    // Ready means that bytes moved, parked that neither socket could go on.
    Progress pump(int from, int to, Lane &lane, size_t &budget);

  public:
    Tunnel(Downstream &client, Pool &pool, Endpoint endpoint, uint64_t idle_ms);
    ~Tunnel() override;
    Progress step() override;
    Progress fail(ErrorKind, std::string message) override;
    bool watch(OresNativeActorScheduler *, OresNativeWakeTicket) override;
};

// Appends the origin's end-to-end fields, in order and with duplicates. A name
// in `replaced` is left out, because the guest set it on the exchange.
void append_end_to_end(std::string &head, const Headers &origin, const Headers &replaced);
} // namespace oreslang::runtime::http_client
