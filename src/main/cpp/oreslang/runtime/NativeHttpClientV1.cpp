#include "oreslang/runtime/NativeHttpClientV1.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <sys/uio.h>
#include <netinet/tcp.h>
#include <unistd.h>

namespace oreslang::runtime::http_client {
namespace {
constexpr uint64_t ms = 1000000;
constexpr size_t max_head_bytes = 65536, max_headers = 128, max_request = 32768;
void close_fd(int fd) noexcept {
    if (fd >= 0)
        (void)::close(fd);
}
bool valid_header_name(std::string_view text) {
    return !text.empty() && std::all_of(text.begin(), text.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
    });
}
bool valid_header_value(std::string_view text) {
    return std::none_of(text.begin(), text.end(), [](unsigned char c) { return (c < 32 && c != '\t') || c == 127; });
}
bool same_name(std::string_view a, std::string_view b) {
    const auto fold = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [&](char x, char y) { return fold(x) == fold(y); });
}
std::string lower(std::string_view text) { return lowercase(text); }
std::string_view trim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
        text.remove_suffix(1);
    return text;
}
bool token_present(std::string_view list, std::string_view wanted) {
    do {
        const auto comma = list.find(',');
        if (lower(trim(list.substr(0, comma))) == wanted)
            return true;
        if (comma == std::string_view::npos)
            return false;
        list.remove_prefix(comma + 1);
    } while (!list.empty());
    return false;
}
bool decimal(std::string_view text, uint64_t &value) {
    if (text.empty())
        return false;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc() && result.ptr == text.data() + text.size();
}
bool reusable_socket(int fd) {
    char byte = 0;
    for (;;) {
        const auto n = ::recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
        if (n < 0 && errno == EINTR)
            continue;
        return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
    }
}
bool expired(uint64_t now, uint64_t since, uint64_t max_ms) { return now >= since && now - since >= max_ms * ms; }
} // namespace
std::string lowercase(std::string_view text) {
    std::string result(text);
    for (auto &c : result)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return result;
}
bool hop_by_hop(std::string_view name) noexcept {
    constexpr std::array<std::string_view, 12> names{
        "host", "content-length", "transfer-encoding", "connection", "keep-alive", "proxy-connection",
        "proxy-authorization", "proxy-authenticate", "te", "trailer", "upgrade", "expect"};
    return std::find(names.begin(), names.end(), name) != names.end();
}
bool named_by_connection(const Headers &headers, std::string_view name) {
    return std::any_of(headers.begin(), headers.end(), [&](const auto &field) {
        return field.first == "connection" && token_present(field.second, name);
    });
}
int close_socket(int fd) noexcept {
    close_fd(fd);
    return -1;
}
int open_origin_socket(const Endpoint &endpoint, bool &connected, Error &error) {
    connected = false;
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        error = {ErrorKind::transport, "HTTP socket allocation failed"};
        return -1;
    }
    const int flags = fcntl(fd, F_GETFL, 0);
    const int one = 1;
    bool ready = flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) >= 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) >= 0 &&
                 !setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
    ready = ready && !setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    if (!ready) {
        error = {ErrorKind::transport, "HTTP socket setup failed"};
        return close_socket(fd);
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(endpoint.port);
    if (::inet_pton(AF_INET, endpoint.address.c_str(), &address.sin_addr) != 1) {
        error = {ErrorKind::permission, "HTTP origin address rejected"};
        return close_socket(fd);
    }
    connected = ::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof address) == 0;
    if (!connected && errno != EINPROGRESS && errno != EINTR) {
        error = {ErrorKind::transport, "HTTP origin connection failed"};
        return close_socket(fd);
    }
    return fd;
}
Progress finish_origin_connect(int fd, const Endpoint &endpoint, Error &error) {
    int failure = 0;
    socklen_t length = sizeof failure;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &failure, &length) || failure) {
        error = {ErrorKind::transport, "HTTP origin connection failed"};
        return Progress::failed;
    }
    sockaddr_in peer{};
    length = sizeof peer;
    if (getpeername(fd, reinterpret_cast<sockaddr *>(&peer), &length)) {
        if (errno == ENOTCONN)
            return Progress::parked;
        error = {ErrorKind::transport, "HTTP origin peer unavailable"};
        return Progress::failed;
    }
    char address[INET_ADDRSTRLEN]{};
    if (!inet_ntop(AF_INET, &peer.sin_addr, address, sizeof address) || endpoint.address != address ||
        endpoint.port != ntohs(peer.sin_port)) {
        error = {ErrorKind::permission, "HTTP connected peer identity mismatch"};
        return Progress::failed;
    }
    return Progress::ready;
}
uint64_t monotonic_ns() noexcept {
    timespec value{};
    if (clock_gettime(CLOCK_MONOTONIC, &value) || value.tv_sec < 0)
        return 0;
    return static_cast<uint64_t>(value.tv_sec) * 1000000000 + static_cast<uint64_t>(value.tv_nsec);
}
bool Endpoint::operator<(const Endpoint &other) const noexcept {
    return address < other.address || (address == other.address && port < other.port);
}
bool Endpoint::operator==(const Endpoint &other) const noexcept {
    return address == other.address && port == other.port;
}
std::optional<Endpoint> numeric_endpoint(std::string_view text) {
    const auto colon = text.find(':');
    if (colon == std::string_view::npos || text.find(':', colon + 1) != std::string_view::npos || colon > 15)
        return std::nullopt;
    const auto address = text.substr(0, colon);
    if (address.find('\0') != std::string_view::npos)
        return std::nullopt;
    uint64_t port = 0;
    if (!decimal(text.substr(colon + 1), port) || !port || port > 65535)
        return std::nullopt;
    in_addr ip{};
    const std::string host(address);
    if (::inet_pton(AF_INET, host.c_str(), &ip) != 1)
        return std::nullopt;
    char canonical[INET_ADDRSTRLEN]{};
    if (!::inet_ntop(AF_INET, &ip, canonical, sizeof canonical) || host != canonical)
        return std::nullopt;
    return Endpoint{host, static_cast<uint16_t>(port)};
}
std::optional<Url> parse_http_url(std::string_view text) {
    constexpr std::string_view prefix = "http://";
    if (text.substr(0, prefix.size()) != prefix || text.size() > 8192 || text.find('#') != std::string_view::npos)
        return std::nullopt;
    text.remove_prefix(prefix.size());
    const auto split = text.find_first_of("/?");
    std::string authority(text.substr(0, split));
    if (authority.find(':') == std::string::npos)
        authority += ":80";
    auto endpoint = numeric_endpoint(authority);
    if (!endpoint)
        return std::nullopt;
    std::string target = split == std::string_view::npos ? "/" : std::string(text.substr(split));
    if (!target.empty() && target.front() == '?')
        target.insert(target.begin(), '/');
    if (target.empty() || target.front() != '/' ||
        std::any_of(target.begin(), target.end(), [](unsigned char c) { return c <= 32 || c >= 127; }))
        return std::nullopt;
    return Url{std::move(*endpoint), std::move(target)};
}
Pool::~Pool() {
    for (auto &[endpoint, origin] : origins_) {
        (void)endpoint;
        for (const auto &socket : origin.idle)
            close_fd(socket.fd);
    }
}
bool Pool::grant(const Endpoint &endpoint) {
    std::lock_guard<std::mutex> lock(mutex_);
    return allowed_.insert(endpoint).second;
}
bool Pool::authorized(const Endpoint &endpoint) {
    std::lock_guard<std::mutex> lock(mutex_);
    return allowed_.count(endpoint) != 0;
}
bool Pool::configure(std::string_view text, Limits limits, Error &error) {
    const auto url = parse_http_url(text);
    if (!url || url->target != "/" || !limits.max_connections || limits.max_connections > 64 ||
        limits.max_waiters > 1024 || !limits.idle_ms || limits.idle_ms > 3600000 || limits.max_age_ms < limits.idle_ms ||
        limits.max_age_ms > 86400000 || !limits.timeout_ms || limits.timeout_ms > 120000) {
        error = {ErrorKind::resource, "invalid HTTP origin pool configuration"};
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (origins_.size() >= 64 || origins_.count(url->endpoint)) {
        error = {ErrorKind::resource, "duplicate or excessive HTTP origin pools"};
        return false;
    }
    Origin origin;
    origin.limits = limits;
    origins_.emplace(url->endpoint, std::move(origin));
    return true;
}
void Pool::expire_locked(Origin &origin, uint64_t now) {
    for (auto it = origin.idle.begin(); it != origin.idle.end();) {
        if (expired(now, it->idle_since, origin.limits.idle_ms) ||
            expired(now, it->created, origin.limits.max_age_ms)) {
            close_fd(it->fd);
            it = origin.idle.erase(it);
            --origin.live;
            ++origin.counters.idle_expired;
        } else
            ++it;
    }
}
void Pool::notify_locked(Origin &origin) {
    if (origin.waiters.empty() || (origin.idle.empty() && origin.live >= origin.limits.max_connections))
        return;
    auto &waiter = origin.waiters.front();
    if (waiter.ticket.slot_generation) {
        const auto ticket = waiter.ticket;
        waiter.ticket = {};
        (void)ores_native_actor_scheduler_publish_wake(waiter.scheduler, ticket, ORES_NATIVE_WAKE_READY);
    }
}
bool Pool::begin(const Endpoint &endpoint, uint64_t &id, uint64_t &deadline, Error &error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!allowed_.count(endpoint)) {
        error = {ErrorKind::permission, "HTTP connect origin denied"};
        return false;
    }
    const auto found = origins_.find(endpoint);
    if (found == origins_.end() || next_id_ == UINT64_MAX) {
        error = {ErrorKind::resource, "HTTP origin pool unavailable"};
        return false;
    }
    const auto now = monotonic_ns();
    if (!now) {
        error = {ErrorKind::transport, "monotonic clock unavailable"};
        return false;
    }
    id = next_id_++;
    deadline = now + found->second.limits.timeout_ms * ms;
    return true;
}
bool Pool::begin_direct(const Endpoint &endpoint, uint64_t &id, Error &error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!allowed_.count(endpoint)) {
        error = {ErrorKind::permission, "HTTP connect origin denied"};
        return false;
    }
    if (next_id_ == UINT64_MAX) {
        error = {ErrorKind::resource, "HTTP operation identity exhausted"};
        return false;
    }
    id = next_id_++;
    return true;
}
Progress Pool::acquire(const Endpoint &endpoint, uint64_t id, Lease &lease, Error &error) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = origins_.find(endpoint);
    if (!allowed_.count(endpoint) || found == origins_.end()) {
        error = {ErrorKind::permission, "HTTP origin authority revoked"};
        return Progress::failed;
    }
    auto &origin = found->second;
    const auto now = monotonic_ns();
    expire_locked(origin, now);
    auto waiter =
        std::find_if(origin.waiters.begin(), origin.waiters.end(), [id](const Waiter &x) { return x.id == id; });
    const bool capacity = !origin.idle.empty() || origin.live < origin.limits.max_connections;
    if (!capacity || (!origin.waiters.empty() && waiter != origin.waiters.begin())) {
        if (waiter == origin.waiters.end()) {
            if (origin.waiters.size() >= origin.limits.max_waiters) {
                ++origin.counters.rejected;
                error = {ErrorKind::resource, "HTTP connection admission queue full"};
                return Progress::failed;
            }
            origin.waiters.push_back(Waiter{id, nullptr, {}});
        }
        return Progress::parked;
    }
    if (waiter != origin.waiters.end())
        origin.waiters.pop_front();
    while (!origin.idle.empty()) {
        const auto socket = origin.idle.front();
        origin.idle.pop_front();
        if (reusable_socket(socket.fd)) {
            lease = {endpoint, socket.fd, socket.created, true};
            ++origin.counters.reused;
            notify_locked(origin);
            return Progress::ready;
        }
        close_fd(socket.fd);
        --origin.live;
    }
    ++origin.live;
    lease = {endpoint, -1, now, true};
    ++origin.counters.physical_connects;
    notify_locked(origin);
    return Progress::ready;
}
bool Pool::arm_operation(const Endpoint &endpoint, uint64_t id, OresNativeActorScheduler *scheduler,
                         OresNativeWakeTicket ticket, bool pool_wait) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!scheduler || !ticket.slot_generation)
        return false;
    if (!allowed_.count(endpoint)) {
        (void)ores_native_actor_scheduler_publish_wake(scheduler, ticket, ORES_NATIVE_WAKE_CANCELLED);
        return true;
    }
    reactor_waits_[id] = Waiter{id, scheduler, ticket};
    if (pool_wait) {
        auto found = origins_.find(endpoint);
        if (found == origins_.end()) {
            reactor_waits_.erase(id);
            return false;
        }
        auto &origin = found->second;
        auto waiter =
            std::find_if(origin.waiters.begin(), origin.waiters.end(), [id](const Waiter &x) { return x.id == id; });
        if (waiter == origin.waiters.end()) {
            reactor_waits_.erase(id);
            return false;
        }
        waiter->scheduler = scheduler;
        waiter->ticket = ticket;
        expire_locked(origin, monotonic_ns());
        notify_locked(origin);
    }
    return true;
}
void Pool::disarm_operation(uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    reactor_waits_.erase(id);
}
void Pool::revoke() {
    std::lock_guard<std::mutex> lock(mutex_);
    allowed_.clear();
    epoch_.fetch_add(1, std::memory_order_release);
    for (auto &[endpoint, origin] : origins_) {
        (void)endpoint;
        for (const auto &socket : origin.idle)
            close_fd(socket.fd);
        origin.live -= origin.idle.size();
        origin.idle.clear();
        for (auto &waiter : origin.waiters)
            waiter.ticket = {};
    }
    for (const auto &[id, waiter] : reactor_waits_) {
        (void)id;
        (void)ores_native_actor_scheduler_publish_wake(waiter.scheduler, waiter.ticket, ORES_NATIVE_WAKE_CANCELLED);
    }
    reactor_waits_.clear();
}
void Pool::cancel_wait(const Endpoint &endpoint, uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    reactor_waits_.erase(id);
    const auto found = origins_.find(endpoint);
    if (found == origins_.end())
        return;
    auto &origin = found->second;
    auto waiter =
        std::find_if(origin.waiters.begin(), origin.waiters.end(), [id](const Waiter &x) { return x.id == id; });
    if (waiter != origin.waiters.end()) {
        origin.waiters.erase(waiter);
        notify_locked(origin);
    }
}
void Pool::release(Lease &lease, bool reusable) {
    if (!lease.owned)
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    auto &origin = origins_.at(lease.endpoint);
    const auto now = monotonic_ns();
    bool kept = false;
    if (reusable && lease.fd >= 0 && allowed_.count(lease.endpoint) &&
        !expired(now, lease.created, origin.limits.max_age_ms)) {
        // acquire() checks that the idle socket is still clean before it is reused.
        try {
            origin.idle.push_back(Socket{lease.fd, lease.created, now});
            kept = true;
        } catch (const std::bad_alloc &) {
        }
    }
    if (!kept) {
        close_fd(lease.fd);
        --origin.live;
    }
    lease = {};
    notify_locked(origin);
}
void Pool::expire() {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = monotonic_ns();
    for (auto &[endpoint, origin] : origins_) {
        (void)endpoint;
        expire_locked(origin, now);
        notify_locked(origin);
    }
}
std::optional<PoolCounters> Pool::counters(const Endpoint &endpoint) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto found = origins_.find(endpoint);
    if (found == origins_.end())
        return std::nullopt;
    auto result = found->second.counters;
    result.live = found->second.live;
    result.idle = found->second.idle.size();
    result.waiters = found->second.waiters.size();
    return result;
}
Exchange::~Exchange() {
    (void)close();
    settle();
}
void Exchange::settle() {
    if (!armed_)
        return;
    armed_ = false;
    pool_->disarm_operation(id_);
}
bool Exchange::authorized() { return pool_->epoch() == epoch_ || pool_->authorized(url_.endpoint); }
bool Exchange::begin_request(std::string_view method, std::string_view url) {
    if (id_ || phase_ == Phase::closed)
        return false;
    auto parsed = parse_http_url(url);
    constexpr std::array<std::string_view, 7> methods{"GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"};
    const auto known = std::find(methods.begin(), methods.end(), method);
    if (!parsed || known == methods.end() || (!forwarding_ && known - methods.begin() > 1)) {
        error_ = {ErrorKind::transport, "unsupported HTTP request method or numeric URL"};
        return false;
    }
    url_ = std::move(*parsed);
    head_only_ = method == "HEAD";
    request_.reserve(1024);
    request_.append(method).append(" ").append(url_.target).append(" HTTP/1.1\r\nHost: ");
    request_ += url_.endpoint.address + ":" + std::to_string(url_.endpoint.port) + "\r\nConnection: keep-alive\r\n";
    return true;
}
bool Exchange::add_header(std::string_view name, std::string_view value) {
    if (name.size() + value.size() + 4 > max_request - std::min(max_request, request_.size())) {
        error_ = {ErrorKind::resource, "HTTP request exceeds header byte limit"};
        return false;
    }
    request_.append(name).append(": ").append(value).append("\r\n");
    return true;
}
bool Exchange::start(std::string_view method, std::string_view url, const Headers &headers) {
    if (headers.size() > max_headers) {
        error_ = {ErrorKind::resource, "HTTP request header limit"};
        return false;
    }
    if (!begin_request(method, url))
        return false;
    for (const auto &[name, value] : headers) {
        const auto key = lower(name);
        if (!valid_header_name(name) || !valid_header_value(value) || key == "host" || key == "connection" ||
            key == "content-length" || key == "transfer-encoding" || key == "upgrade" || key == "proxy-connection" ||
            key == "keep-alive" || key == "te" || key == "trailer") {
            error_ = {ErrorKind::transport, "invalid HTTP request header"};
            return false;
        }
        if (!add_header(name, value))
            return false;
    }
    request_ += "\r\n";
    if (!pool_->begin(url_.endpoint, id_, deadline_, error_))
        return false;
    epoch_ = pool_->epoch();
    phase_ = Phase::acquire;
    return true;
}
bool Exchange::forward(std::string_view method, std::string_view url, const Headers &inbound, const Headers &changes,
                       const Upload &upload) {
    forwarding_ = true;
    body_limit_ = max_relay_body;
    if (inbound.size() > max_headers || changes.size() > max_headers) {
        error_ = {ErrorKind::resource, "HTTP request header limit"};
        return false;
    }
    if (!begin_request(method, url))
        return false;
    for (const auto &[name, value] : changes)
        if (!valid_header_name(name) || !valid_header_value(value) || hop_by_hop(lower(name))) {
            error_ = {ErrorKind::transport, "invalid HTTP request header"};
            return false;
        }
    for (const auto &[name, value] : inbound) {
        const bool changed = std::any_of(changes.begin(), changes.end(),
                                         [&key = name](const auto &entry) { return same_name(entry.first, key); });
        if (changed || hop_by_hop(name) || named_by_connection(inbound, name))
            continue;
        if (!add_header(name, value))
            return false;
    }
    for (const auto &[name, value] : changes)
        if (!value.empty() && !add_header(name, value))
            return false;
    if (upload.framing == Upload::Framing::length)
        request_ += "Content-Length: " + std::to_string(upload.body.size()) + "\r\n\r\n";
    else if (upload.framing == Upload::Framing::chunked) {
        request_ += "Transfer-Encoding: chunked\r\n\r\n";
        if (!upload.body.empty()) {
            char size[2 * sizeof(size_t)];
            const auto text = std::to_chars(size, size + sizeof size, upload.body.size(), 16);
            request_.append(size, text.ptr).append("\r\n");
            upload_end_ = "\r\n0\r\n\r\n";
        } else
            upload_end_ = "0\r\n\r\n";
    } else
        request_ += "\r\n";
    if (upload.framing != Upload::Framing::none)
        upload_ = upload.body;
    if (!pool_->begin(url_.endpoint, id_, deadline_, error_))
        return false;
    epoch_ = pool_->epoch();
    phase_ = Phase::acquire;
    return true;
}
Progress Exchange::fail(ErrorKind kind, std::string message) {
    error_ = {kind, std::move(message)};
    phase_ = Phase::failed;
    wait_ = {};
    if (id_)
        pool_->cancel_wait(url_.endpoint, id_);
    armed_ = false;
    pool_->release(lease_, false);
    return Progress::failed;
}
Progress Exchange::block(WaitKind kind) {
    wait_ = {kind, lease_.fd, deadline_};
    return Progress::parked;
}
Progress Exchange::receive() {
    // Scratch for one call only; every byte is appended before it returns.
    static thread_local std::array<char, transfer_buffer> bytes;
    for (;;) {
        const auto count = ::recv(lease_.fd, bytes.data(), bytes.size(), 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return block(WaitKind::readable);
        if (count < 0)
            return fail(ErrorKind::transport, "HTTP origin read failed");
        if (!count)
            eof_ = true;
        else
            input_.append(bytes.data(), static_cast<size_t>(count));
        return Progress::ready;
    }
}
// The origin may answer before it has read the whole request body. A final
// answer ends the upload; the connection then cannot carry another request.
Progress Exchange::early_response() {
    for (;;) {
        const auto parsed = parse_head();
        if (parsed == Progress::failed)
            return parsed;
        if (parsed == Progress::ready) {
            upload_stopped_ = true;
            keep_alive_ = false;
            return Progress::ready;
        }
        if (eof_)
            return fail(ErrorKind::transport, "HTTP response headers truncated");
        const auto result = receive();
        if (result != Progress::ready)
            return result;
    }
}
Progress Exchange::send_request() {
#ifdef MSG_NOSIGNAL
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    const std::array<std::string_view, 3> parts{request_, upload_, upload_end_};
    const size_t total = request_.size() + upload_.size() + upload_end_.size();
    while (sent_ < total) {
        std::array<iovec, 3> vectors{};
        int used = 0;
        size_t skip = sent_;
        for (const auto part : parts) {
            if (skip >= part.size()) {
                skip -= part.size();
                continue;
            }
            vectors[static_cast<size_t>(used++)] = {const_cast<char *>(part.data() + skip), part.size() - skip};
            skip = 0;
        }
        msghdr message{};
        message.msg_iov = vectors.data();
        message.msg_iovlen = static_cast<decltype(message.msg_iovlen)>(used);
        const auto count = ::sendmsg(lease_.fd, &message, flags);
        if (count > 0) {
            sent_ += static_cast<size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR)
            continue;
        const bool full = count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
        if (!full && upload_.empty())
            return fail(ErrorKind::transport, "HTTP origin request write failed");
        const auto early = early_response();
        if (early != Progress::parked)
            return early;
        if (!full)
            return fail(ErrorKind::transport, "HTTP origin request write failed");
        return block(WaitKind::either);
    }
    phase_ = Phase::headers;
    request_.clear();
    upload_ = upload_end_ = {};
    return Progress::ready;
}
Progress Exchange::advance_headers() {
    settle();
    if (phase_ == Phase::body)
        return Progress::ready;
    if (phase_ == Phase::failed || phase_ == Phase::closed)
        return Progress::failed;
    if (!authorized())
        return fail(ErrorKind::permission, "HTTP origin authority revoked");
    if (monotonic_ns() >= deadline_)
        return fail(ErrorKind::timeout, "HTTP request deadline exceeded");
    wait_ = {};
    if (phase_ == Phase::acquire) {
        Error error;
        const auto result = pool_->acquire(url_.endpoint, id_, lease_, error);
        if (result == Progress::failed)
            return fail(error.kind, std::move(error.message));
        if (result == Progress::parked)
            return block(WaitKind::pool);
        if (lease_.fd >= 0)
            phase_ = Phase::send;
        else {
            if (!authorized())
                return fail(ErrorKind::permission, "HTTP origin connect denied");
            bool connected = false;
            lease_.fd = open_origin_socket(url_.endpoint, connected, error);
            if (lease_.fd < 0)
                return fail(error.kind, std::move(error.message));
            phase_ = connected ? Phase::send : Phase::connect;
            if (!connected)
                return block(WaitKind::writable);
        }
    }
    if (phase_ == Phase::connect) {
        Error error;
        const auto result = finish_origin_connect(lease_.fd, url_.endpoint, error);
        if (result == Progress::failed)
            return fail(error.kind, std::move(error.message));
        if (result == Progress::parked)
            return block(WaitKind::writable);
        phase_ = Phase::send;
    }
    if (phase_ == Phase::send) {
        const auto result = send_request();
        if (result != Progress::ready)
            return result;
    }
    while (phase_ == Phase::headers) {
        // A request without an answer yet: skip the parse of an empty buffer.
        const auto parsed = input_.empty() && !eof_ ? Progress::parked : parse_head();
        if (parsed != Progress::parked)
            return parsed;
        if (eof_)
            return fail(ErrorKind::transport, "HTTP response headers truncated");
        const auto result = receive();
        if (result != Progress::ready)
            return result;
    }
    return Progress::ready;
}
Progress Exchange::parse_head() {
    const auto input = input_.view();
    const auto boundary = input.find("\r\n\r\n");
    if (boundary == std::string::npos) {
        if (input_.size() > max_head_bytes - header_total_)
            return fail(ErrorKind::resource, "HTTP response headers exceed byte limit");
        return Progress::parked;
    }
    if (boundary + 4 > max_head_bytes - header_total_)
        return fail(ErrorKind::resource, "HTTP response headers exceed byte limit");
    header_total_ += boundary + 4;
    const auto head = input.substr(0, boundary);
    const auto first_end = head.find("\r\n");
    const auto first = head.substr(0, first_end);
    const bool one_one = first.substr(0, 9) == "HTTP/1.1 ";
    if ((!one_one && first.substr(0, 9) != "HTTP/1.0 ") || first.size() < 12 || (first.size() > 12 && first[12] != ' '))
        return fail(ErrorKind::transport, "invalid HTTP response status line");
    uint64_t code = 0;
    if (!decimal(first.substr(9, 3), code) || code < 100 || code > 599)
        return fail(ErrorKind::transport, "invalid HTTP response status");
    Headers values;
    std::optional<uint64_t> length;
    bool chunked = false, transfer = false, connection_close = false, connection_keep = false;
    size_t cursor = first_end == std::string_view::npos ? head.size() : first_end + 2;
    while (cursor < head.size()) {
        const auto end = head.find("\r\n", cursor);
        const auto line = head.substr(cursor, end == std::string_view::npos ? head.size() - cursor : end - cursor);
        cursor = end == std::string_view::npos ? head.size() : end + 2;
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || !valid_header_name(line.substr(0, colon)) ||
            values.size() >= max_headers)
            return fail(ErrorKind::transport, "invalid HTTP response header");
        const auto key = lower(line.substr(0, colon));
        const auto value = trim(line.substr(colon + 1));
        if (!valid_header_value(value))
            return fail(ErrorKind::transport, "invalid HTTP response header value");
        if (key == "content-length") {
            uint64_t declared = 0;
            if (length || !decimal(value, declared))
                return fail(ErrorKind::transport, "ambiguous HTTP content length");
            length = declared;
        } else if (key == "transfer-encoding") {
            if (transfer || lower(value) != "chunked")
                return fail(ErrorKind::transport, "unsupported HTTP transfer encoding");
            transfer = true;
            chunked = true;
        } else if (key == "connection") {
            connection_close = connection_close || token_present(value, "close");
            connection_keep = connection_keep || token_present(value, "keep-alive");
        }
        values.emplace_back(key, value);
    }
    if (length && transfer)
        return fail(ErrorKind::transport, "conflicting HTTP response framing");
    input_.consume(boundary + 4);
    if (code < 200) {
        if (code == 101 || ++informational_ > 8 || length || transfer)
            return fail(ErrorKind::transport, "unsupported informational HTTP response");
        return parse_head();
    }
    status_ = static_cast<int>(code);
    headers_ = std::move(values);
    keep_alive_ = !connection_close && (one_one || connection_keep);
    phase_ = Phase::body;
    declared_ = length;
    if (head_only_ || status_ == 204 || status_ == 304) {
        if (status_ == 204 && ((length && *length) || transfer))
            return fail(ErrorKind::transport, "body framing on HTTP 204");
        framing_ = Framing::none;
        return complete_body();
    }
    if (chunked) {
        framing_ = Framing::chunked;
        chunk_phase_ = ChunkPhase::size;
    } else if (length) {
        if (*length > body_limit_)
            return fail(ErrorKind::resource, "HTTP response body exceeds provider limit");
        framing_ = Framing::length;
        remaining_ = *length;
        if (!remaining_)
            return complete_body();
    } else {
        framing_ = Framing::until_eof;
        keep_alive_ = false;
    }
    return Progress::ready;
}
Progress Exchange::complete_body() {
    if (!input_.empty())
        return fail(ErrorKind::transport, "unexpected bytes after HTTP response body");
    body_complete_ = true;
    return Progress::ready;
}
Progress Exchange::parse_chunk(char *out, size_t max, size_t &count) {
    for (;;) {
        const auto input = input_.view();
        switch (chunk_phase_) {
        case ChunkPhase::size: {
            const auto newline = input.find("\r\n");
            if (newline == std::string::npos) {
                if (input.size() > 1024)
                    return fail(ErrorKind::transport, "HTTP chunk size line too long");
                return Progress::parked;
            }
            if (newline > 1024)
                return fail(ErrorKind::transport, "HTTP chunk size line too long");
            const std::string_view line(input.data(), newline);
            const auto semicolon = line.find(';');
            const auto digits = line.substr(0, semicolon);
            uint64_t length = 0;
            const auto result = std::from_chars(digits.data(), digits.data() + digits.size(), length, 16);
            if (digits.empty() || result.ec != std::errc() || result.ptr != digits.data() + digits.size() ||
                (semicolon != std::string_view::npos && !valid_header_value(line.substr(semicolon + 1))))
                return fail(ErrorKind::transport, "invalid HTTP chunk size");
            if (length > body_limit_ - body_total_)
                return fail(ErrorKind::resource, "HTTP chunked body exceeds provider limit");
            input_.consume(newline + 2);
            chunk_remaining_ = length;
            chunk_phase_ = length ? ChunkPhase::data : ChunkPhase::trailers;
            break;
        }
        case ChunkPhase::data: {
            if (input_.empty())
                return Progress::parked;
            count = static_cast<size_t>(std::min<uint64_t>(chunk_remaining_, std::min(max, input.size())));
            std::memcpy(out, input.data(), count);
            input_.consume(count);
            chunk_remaining_ -= count;
            body_total_ += count;
            if (!chunk_remaining_)
                chunk_phase_ = ChunkPhase::ending;
            return Progress::ready;
        }
        case ChunkPhase::ending:
            if (input.size() < 2)
                return Progress::parked;
            if (input.substr(0, 2) != "\r\n")
                return fail(ErrorKind::transport, "invalid HTTP chunk delimiter");
            input_.consume(2);
            chunk_phase_ = ChunkPhase::size;
            break;
        case ChunkPhase::trailers: {
            const auto newline = input.find("\r\n");
            if (newline == std::string::npos) {
                if (input.size() > max_head_bytes - trailer_total_)
                    return fail(ErrorKind::resource, "HTTP trailers exceed limit");
                return Progress::parked;
            }
            if (newline + 2 > max_head_bytes - trailer_total_)
                return fail(ErrorKind::resource, "HTTP trailers exceed limit");
            trailer_total_ += newline + 2;
            if (!newline) {
                input_.consume(2);
                chunk_phase_ = ChunkPhase::done;
                return complete_body();
            }
            const std::string_view line(input.data(), newline);
            const auto colon = line.find(':');
            if (colon == std::string_view::npos || !valid_header_name(line.substr(0, colon)) ||
                !valid_header_value(line.substr(colon + 1)))
                return fail(ErrorKind::transport, "invalid HTTP trailer");
            const auto name = lower(line.substr(0, colon));
            if (name == "content-length" || name == "transfer-encoding" || name == "connection")
                return fail(ErrorKind::transport, "forbidden HTTP trailer framing");
            input_.consume(newline + 2);
            break;
        }
        case ChunkPhase::done:
            return complete_body();
        }
    }
}
bool Exchange::limit_body(uint64_t limit) {
    body_limit_ = body_total_ + limit;
    return framing_ != Framing::length || remaining_ <= limit;
}
Progress Exchange::read_chunk(size_t max, std::vector<uint8_t> &out) {
    out.clear();
    if (phase_ == Phase::body && (!max || max > max_body_chunk)) {
        settle();
        return fail(ErrorKind::resource, "HTTP body chunk limit");
    }
    if (body_limit_ > max_guest_body && phase_ == Phase::body && !limit_body(max_guest_body)) {
        settle();
        return fail(ErrorKind::resource, "HTTP response body exceeds provider limit");
    }
    size_t count = 0;
    out.resize(max);
    const auto result = read_body(reinterpret_cast<char *>(out.data()), max, count);
    out.resize(result == Progress::ready ? count : 0);
    return result;
}
Progress Exchange::read_body(char *out, size_t max, size_t &count) {
    settle();
    count = 0;
    wait_ = {};
    if (phase_ != Phase::body)
        return fail(ErrorKind::consumed, "HTTP response body unavailable");
    if (body_complete_)
        return Progress::ready;
    if (!authorized())
        return fail(ErrorKind::permission, "HTTP origin authority revoked");
    if (monotonic_ns() >= deadline_)
        return fail(ErrorKind::timeout, "HTTP response body deadline exceeded");
    for (;;) {
        if (framing_ == Framing::chunked) {
            const auto result = parse_chunk(out, max, count);
            if (result == Progress::failed)
                count = 0;
            if (result != Progress::parked)
                return result;
            if (eof_)
                return fail(ErrorKind::transport, "HTTP response body truncated");
            const auto received = receive();
            if (received != Progress::ready)
                return received;
            continue;
        }
        const auto wanted =
            framing_ == Framing::length ? static_cast<size_t>(std::min<uint64_t>(remaining_, max)) : max;
        if (!input_.empty()) {
            count = std::min(wanted, input_.size());
            std::memcpy(out, input_.view().data(), count);
            input_.consume(count);
        } else if (!eof_) {
            // Nothing is buffered, so the socket can fill the caller's buffer.
            const auto received = ::recv(lease_.fd, out, wanted, 0);
            if (received < 0 && errno == EINTR)
                continue;
            if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                return block(WaitKind::readable);
            if (received < 0)
                return fail(ErrorKind::transport, "HTTP origin read failed");
            if (!received) {
                eof_ = true;
                continue;
            }
            count = static_cast<size_t>(received);
        } else if (framing_ == Framing::until_eof)
            return complete_body();
        else
            return fail(ErrorKind::transport, "HTTP response body truncated");
        if (count > body_limit_ - body_total_) {
            count = 0;
            return fail(ErrorKind::resource, "HTTP response body exceeds provider limit");
        }
        body_total_ += count;
        if (framing_ == Framing::length) {
            remaining_ -= count;
            if (!remaining_ && complete_body() == Progress::failed) {
                count = 0;
                return Progress::failed;
            }
        }
        return Progress::ready;
    }
}
bool Exchange::arm_reactor_wait(OresNativeActorScheduler *scheduler, OresNativeWakeTicket ticket) {
    armed_ = wait_.kind != WaitKind::none &&
             pool_->arm_operation(url_.endpoint, id_, scheduler, ticket, wait_.kind == WaitKind::pool);
    return armed_;
}
bool Exchange::watch(OresNativeActorScheduler *scheduler, OresNativeWakeTicket ticket) {
    armed_ = pool_->arm_operation(url_.endpoint, id_, scheduler, ticket, false);
    return armed_;
}
bool Exchange::close() noexcept {
    if (phase_ == Phase::closed)
        return true;
    if (id_)
        pool_->cancel_wait(url_.endpoint, id_);
    armed_ = false;
    pool_->release(lease_, phase_ == Phase::body && body_complete_ && keep_alive_ && !eof_);
    phase_ = Phase::closed;
    wait_ = {};
    input_.clear();
    return true;
}
} // namespace oreslang::runtime::http_client
