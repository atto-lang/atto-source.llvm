#include "oreslang/runtime/NativeHttpProxyV1.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/epoll.h>
#else
#include <sys/event.h>
#endif

namespace oreslang::runtime::http_client {
namespace {
#ifdef MSG_NOSIGNAL
constexpr int send_flags = MSG_NOSIGNAL;
#else
constexpr int send_flags = 0;
#endif
// Room in front of the payload for one chunk-size line, and behind it for the
// chunk end plus the last chunk. One buffer then leaves in one write.
constexpr size_t chunk_lead = 8, chunk_tail = 7;
constexpr size_t payload_size = transfer_buffer - chunk_lead - chunk_tail;
bool would_block() noexcept { return errno == EAGAIN || errno == EWOULDBLOCK; }
} // namespace

void Downstream::abort() noexcept {
    (void)::shutdown(fd, SHUT_RDWR);
    close = finished = true;
    succeeded = false;
}
void append_end_to_end(std::string &head, const Headers &origin, const Headers &replaced) {
    for (const auto &[name, value] : origin) {
        const bool changed = std::any_of(replaced.begin(), replaced.end(),
                                         [&key = name](const auto &field) { return field.first == key; });
        if (!changed && !hop_by_hop(name) && !named_by_connection(origin, name))
            head.append(name).append(": ").append(value).append("\r\n");
    }
}

Relay::Relay(Downstream &client, Exchange &origin, int status, std::string head, uint64_t max_bytes)
    : Transfer(client), origin_(origin), head_(std::move(head)), max_bytes_(max_bytes),
      bodyless_(client.head || status == 204 || status == 205 || status == 304) {
    // 205 and HEAD may describe a length; 204 and 304 must not invent one.
    if (status == 205)
        head_ += "Content-Length: 0\r\n";
}
Relay::~Relay() {
    if (client_.committed && !client_.finished)
        client_.abort();
}
Progress Relay::fail(ErrorKind kind, std::string message) {
    error_ = {kind, std::move(message)};
    wait_ = {};
    origin_.settle();
    (void)origin_.close();
    if (client_.committed)
        client_.abort();
    return Progress::failed;
}
bool Relay::watch(OresNativeActorScheduler *scheduler, OresNativeWakeTicket ticket) {
    return origin_.watch(scheduler, ticket);
}
Progress Relay::flush() {
    while (head_sent_ < head_.size() || begin_ < end_) {
        std::array<iovec, 2> parts{};
        size_t used = 0;
        if (head_sent_ < head_.size())
            parts[used++] = {head_.data() + head_sent_, head_.size() - head_sent_};
        if (begin_ < end_)
            parts[used++] = {buffer_.get() + begin_, end_ - begin_};
        msghdr message{};
        message.msg_iov = parts.data();
        message.msg_iovlen = static_cast<decltype(message.msg_iovlen)>(used);
        const auto count = ::sendmsg(client_.fd, &message, send_flags);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0 && would_block())
            return park(WaitKind::writable, client_.fd, origin_.deadline());
        if (count <= 0) {
            // Nobody is left to read another answer, even if none was started.
            client_.committed = true;
            return fail(ErrorKind::transport, "HTTP client disconnected");
        }
        client_.committed = true;
        const auto from_head = std::min(static_cast<size_t>(count), head_.size() - head_sent_);
        head_sent_ += from_head;
        begin_ += static_cast<size_t>(count) - from_head;
    }
    return Progress::ready;
}
Progress Relay::fill() {
    size_t used = 0;
    char *const payload = buffer_.get() + chunk_lead;
    while (used < payload_size && !last_) {
        size_t count = 0;
        const auto result = origin_.read_body(payload + used, payload_size - used, count);
        if (result == Progress::failed)
            return fail(origin_.error().kind, origin_.error().message);
        if (result == Progress::parked) {
            if (used)
                break;
            wait_ = origin_.wait();
            return Progress::parked;
        }
        used += count;
        last_ = origin_.body_complete();
    }
    // The body was read to its end, so another request may use this socket now.
    if (last_)
        (void)origin_.close();
    begin_ = chunk_lead;
    end_ = chunk_lead + used;
    if (chunked_) {
        if (used) {
            std::array<char, chunk_lead> size{};
            const auto text = std::to_chars(size.data(), size.data() + size.size() - 2, used, 16);
            const auto digits = static_cast<size_t>(text.ptr - size.data());
            begin_ -= digits + 2;
            std::memcpy(buffer_.get() + begin_, size.data(), digits);
            std::memcpy(buffer_.get() + begin_ + digits, "\r\n", 2);
            std::memcpy(buffer_.get() + end_, "\r\n", 2);
            end_ += 2;
        }
        if (last_) {
            std::memcpy(buffer_.get() + end_, "0\r\n\r\n", 5);
            end_ += 5;
        }
    }
    return Progress::ready;
}
Progress Relay::step() {
    origin_.settle();
    wait_ = {};
    if (!prepared_) {
        prepared_ = true;
        const auto declared = origin_.declared_length();
        if (bodyless_) {
            if (client_.head && declared)
                head_ += "Content-Length: " + std::to_string(*declared) + "\r\n";
            (void)origin_.close();
            last_ = true;
        } else {
            if (!origin_.limit_body(max_bytes_))
                return fail(ErrorKind::resource, "HTTP response body exceeds the relay limit");
            chunked_ = !declared;
            head_ += chunked_ ? "Transfer-Encoding: chunked\r\n"
                              : "Content-Length: " + std::to_string(*declared) + "\r\n";
            if (declared && !*declared) {
                last_ = true;
                (void)origin_.close();
            } else
                buffer_.reset(new char[transfer_buffer]);
        }
        head_ += "\r\n";
    }
    if (monotonic_ns() >= origin_.deadline())
        return fail(ErrorKind::timeout, "HTTP relay deadline exceeded");
    for (size_t moved = 0;;) {
        // The head leaves together with the first body bytes, never before them.
        if (begin_ < end_ || last_) {
            const auto size = end_ - begin_;
            const auto result = flush();
            if (result != Progress::ready)
                return result;
            moved += size;
            if (last_) {
                client_.finished = client_.succeeded = true;
                return Progress::ready;
            }
        }
        if (moved >= transfer_turn_bytes)
            return park(WaitKind::yield, -1, origin_.deadline());
        const auto result = fill();
        if (result != Progress::ready)
            return result;
    }
}

Tunnel::Tunnel(Downstream &client, Pool &pool, Endpoint endpoint, uint64_t idle_ms)
    : Transfer(client), pool_(pool), endpoint_(std::move(endpoint)), idle_ns_(idle_ms * 1000000) {}
Tunnel::~Tunnel() {
    if (copying_ && !client_.finished)
        client_.abort();
    retire();
}
void Tunnel::settle() {
    if (!armed_)
        return;
    armed_ = false;
    pool_.disarm_operation(id_);
}
void Tunnel::retire() {
    settle();
    poller_ = close_socket(poller_);
    origin_ = close_socket(origin_);
}
Progress Tunnel::fail(ErrorKind kind, std::string message) {
    error_ = {kind, std::move(message)};
    wait_ = {};
    retire();
    if (copying_)
        client_.abort();
    return Progress::failed;
}
bool Tunnel::watch(OresNativeActorScheduler *scheduler, OresNativeWakeTicket ticket) {
    armed_ = pool_.arm_operation(endpoint_, id_, scheduler, ticket, false);
    return armed_;
}
// Two sockets share one scheduler wake through a private readiness queue. It
// reports edges, and every step retries each socket until it would block.
bool Tunnel::open_poller() {
#if defined(__linux__)
    poller_ = epoll_create1(EPOLL_CLOEXEC);
    if (poller_ < 0)
        return false;
    for (const int fd : {client_.fd, origin_}) {
        epoll_event event{};
        event.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET;
        event.data.fd = fd;
        if (epoll_ctl(poller_, EPOLL_CTL_ADD, fd, &event))
            return false;
    }
    return true;
#else
    poller_ = kqueue();
    if (poller_ < 0)
        return false;
    std::array<struct kevent, 2> changes{};
    EV_SET(&changes[0], static_cast<uintptr_t>(client_.fd), EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    EV_SET(&changes[1], static_cast<uintptr_t>(origin_), EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    return kevent(poller_, changes.data(), 2, nullptr, 0, nullptr) == 0;
#endif
}
bool Tunnel::want_write(int fd) {
#if defined(__linux__)
    (void)fd;
    return true;
#else
    // A standing write filter would wake the actor for every acknowledgement.
    struct kevent change{};
    EV_SET(&change, static_cast<uintptr_t>(fd), EVFILT_WRITE, EV_ADD | EV_ONESHOT, 0, 0, nullptr);
    return kevent(poller_, &change, 1, nullptr, 0, nullptr) == 0;
#endif
}
void Tunnel::drain_poller() {
#if defined(__linux__)
    std::array<epoll_event, 4> events{};
    (void)epoll_wait(poller_, events.data(), static_cast<int>(events.size()), 0);
#else
    std::array<struct kevent, 4> events{};
    const timespec now{};
    (void)kevent(poller_, nullptr, 0, events.data(), static_cast<int>(events.size()), &now);
#endif
}
Progress Tunnel::connect() {
    if (origin_ < 0) {
        if (!pool_.begin_direct(endpoint_, id_, error_))
            return Progress::failed;
        epoch_ = pool_.epoch();
        active_ = monotonic_ns();
        bool connected = false;
        origin_ = open_origin_socket(endpoint_, connected, error_);
        if (origin_ < 0)
            return Progress::failed;
        if (!connected)
            return park(WaitKind::writable, origin_, active_ + idle_ns_);
    }
    const auto result = finish_origin_connect(origin_, endpoint_, error_);
    if (result == Progress::parked)
        return park(WaitKind::writable, origin_, active_ + idle_ns_);
    return result;
}
Progress Tunnel::pump(int from, int to, Lane &lane, size_t &budget) {
    bool moved = false;
    for (;;) {
        while (lane.begin < lane.end) {
            const auto count = ::send(to, lane.buffer.get() + lane.begin, lane.end - lane.begin, send_flags);
            if (count < 0 && errno == EINTR)
                continue;
            if (count < 0 && would_block())
                return !want_write(to) ? Progress::failed : moved ? Progress::ready : Progress::parked;
            if (count <= 0)
                return Progress::failed;
            lane.begin += static_cast<size_t>(count);
            budget -= std::min(budget, static_cast<size_t>(count));
            moved = true;
        }
        lane.begin = lane.end = 0;
        if (lane.ended) {
            if (!lane.shut) {
                // The peer may already be gone; its own lane reports that.
                (void)::shutdown(to, SHUT_WR);
                lane.shut = true;
                lane.buffer.reset();
                moved = true;
            }
            return moved ? Progress::ready : Progress::parked;
        }
        if (!budget)
            return Progress::ready;
        const auto count = ::recv(from, lane.buffer.get(), transfer_buffer, 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0 && would_block())
            return moved ? Progress::ready : Progress::parked;
        if (count < 0)
            return Progress::failed;
        if (!count)
            lane.ended = true;
        lane.end = static_cast<size_t>(count);
    }
}
Progress Tunnel::step() {
    settle();
    wait_ = {};
    if (id_ && pool_.epoch() != epoch_ && !pool_.authorized(endpoint_))
        return fail(ErrorKind::permission, "HTTP origin authority revoked");
    const auto now = monotonic_ns();
    if (!copying_) {
        if (active_ && now >= active_ + idle_ns_)
            return fail(ErrorKind::timeout, "HTTP tunnel connect deadline exceeded");
        const auto result = connect();
        if (result == Progress::failed) {
            auto error = error_;
            return fail(error.kind, std::move(error.message));
        }
        if (result == Progress::parked)
            return result;
        if (!open_poller())
            return fail(ErrorKind::resource, "HTTP tunnel readiness queue unavailable");
        constexpr std::string_view established = "HTTP/1.1 200 Connection Established\r\n\r\n";
        up_.buffer.reset(new char[std::max(transfer_buffer, client_.early.size())]);
        down_.buffer.reset(new char[transfer_buffer]);
        std::memcpy(up_.buffer.get(), client_.early.data(), client_.early.size());
        up_.end = client_.early.size();
        std::memcpy(down_.buffer.get(), established.data(), established.size());
        down_.end = established.size();
        copying_ = client_.committed = client_.close = true;
        active_ = now;
    }
    drain_poller();
    size_t budget = transfer_turn_bytes;
    for (;;) {
        const auto up = pump(client_.fd, origin_, up_, budget);
        const auto down = pump(origin_, client_.fd, down_, budget);
        if (up == Progress::failed || down == Progress::failed)
            return fail(ErrorKind::transport, "HTTP tunnel connection reset");
        if (up_.shut && down_.shut) {
            retire();
            client_.finished = client_.succeeded = true;
            return Progress::ready;
        }
        if (up == Progress::ready || down == Progress::ready)
            active_ = now;
        else
            break;
        if (!budget)
            return park(WaitKind::yield, -1, active_ + idle_ns_);
    }
    if (now >= active_ + idle_ns_)
        return fail(ErrorKind::timeout, "HTTP tunnel idle timeout");
    return park(WaitKind::poller, poller_, active_ + idle_ns_);
}
} // namespace oreslang::runtime::http_client
