#include "oreslang/runtime/NativeHttpClientV1.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

namespace oreslang::runtime::http_client {
namespace {
constexpr uint64_t ms = 1000000;
constexpr size_t max_head_bytes = 65536, max_headers = 128, max_body = 8 * 1024 * 1024,
                 max_request = 32768;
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
std::string lower(std::string_view text) {
    std::string result(text);
    for (auto &c : result)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return result;
}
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
        limits.max_waiters > 128 || !limits.idle_ms || limits.idle_ms > 3600000 || limits.max_age_ms < limits.idle_ms ||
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
    auto found = origins_.find(endpoint);
    if (found == origins_.end())
        return false;
    reactor_waits_[id] = Waiter{id, scheduler, ticket};
    if (pool_wait) {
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
        !expired(now, lease.created, origin.limits.max_age_ms) && reusable_socket(lease.fd)) {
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
Exchange::~Exchange() { (void)close(); }
bool Exchange::start(std::string_view method, std::string_view url, const Headers &headers) {
    if (id_ || phase_ == Phase::closed)
        return false;
    const auto parsed = parse_http_url(url);
    if (!parsed || (method != "GET" && method != "HEAD")) {
        error_ = {ErrorKind::transport, "unsupported HTTP request method or numeric URL"};
        return false;
    }
    if (headers.size() > max_headers) {
        error_ = {ErrorKind::resource, "HTTP request header limit"};
        return false;
    }
    url_ = *parsed;
    head_only_ = method == "HEAD";
    request_ = std::string(method) + " " + url_.target + " HTTP/1.1\r\nHost: " + url_.endpoint.address + ":" +
               std::to_string(url_.endpoint.port) + "\r\nConnection: keep-alive\r\n";
    for (const auto &[name, value] : headers) {
        const auto key = lower(name);
        if (!valid_header_name(name) || !valid_header_value(value) || key == "host" || key == "connection" ||
            key == "content-length" || key == "transfer-encoding" || key == "upgrade" || key == "proxy-connection" ||
            key == "keep-alive" || key == "te" || key == "trailer") {
            error_ = {ErrorKind::transport, "invalid HTTP request header"};
            return false;
        }
        if (name.size() + value.size() + 4 > max_request - request_.size()) {
            error_ = {ErrorKind::resource, "HTTP request exceeds header byte limit"};
            return false;
        }
        request_ += name + ": " + value + "\r\n";
    }
    request_ += "\r\n";
    if (!pool_->begin(url_.endpoint, id_, deadline_, error_))
        return false;
    phase_ = Phase::acquire;
    return true;
}
Progress Exchange::fail(ErrorKind kind, std::string message) {
    error_ = {kind, std::move(message)};
    phase_ = Phase::failed;
    wait_ = {};
    if (id_)
        pool_->cancel_wait(url_.endpoint, id_);
    pool_->release(lease_, false);
    return Progress::failed;
}
Progress Exchange::block(WaitKind kind) {
    wait_ = {kind, lease_.fd, deadline_};
    return Progress::parked;
}
Progress Exchange::receive() {
    std::array<char, 8192> bytes{};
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
Progress Exchange::advance_headers() {
    pool_->disarm_operation(id_);
    if (phase_ == Phase::body)
        return Progress::ready;
    if (phase_ == Phase::failed || phase_ == Phase::closed)
        return Progress::failed;
    if (!pool_->authorized(url_.endpoint))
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
            lease_.fd = ::socket(AF_INET, SOCK_STREAM, 0);
            if (lease_.fd < 0)
                return fail(ErrorKind::transport, "HTTP socket allocation failed");
            const int flags = fcntl(lease_.fd, F_GETFL, 0);
            if (flags < 0 || fcntl(lease_.fd, F_SETFL, flags | O_NONBLOCK) < 0 ||
                fcntl(lease_.fd, F_SETFD, FD_CLOEXEC) < 0)
                return fail(ErrorKind::transport, "HTTP socket setup failed");
#ifdef SO_NOSIGPIPE
            const int one = 1;
            if (setsockopt(lease_.fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one))
                return fail(ErrorKind::transport, "HTTP socket setup failed");
#endif
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = htons(url_.endpoint.port);
            if (::inet_pton(AF_INET, url_.endpoint.address.c_str(), &address.sin_addr) != 1)
                return fail(ErrorKind::permission, "HTTP origin address rejected");
            if (!pool_->authorized(url_.endpoint))
                return fail(ErrorKind::permission, "HTTP origin connect denied");
            if (::connect(lease_.fd, reinterpret_cast<sockaddr *>(&address), sizeof address) == 0)
                phase_ = Phase::send;
            else if (errno == EINPROGRESS || errno == EINTR) {
                phase_ = Phase::connect;
                return block(WaitKind::writable);
            } else
                return fail(ErrorKind::transport, "HTTP origin connection failed");
        }
    }
    if (phase_ == Phase::connect) {
        int error = 0;
        socklen_t length = sizeof error;
        if (getsockopt(lease_.fd, SOL_SOCKET, SO_ERROR, &error, &length) || error)
            return fail(ErrorKind::transport, "HTTP origin connection failed");
        sockaddr_in peer{};
        length = sizeof peer;
        if (getpeername(lease_.fd, reinterpret_cast<sockaddr *>(&peer), &length)) {
            if (errno == ENOTCONN)
                return block(WaitKind::writable);
            return fail(ErrorKind::transport, "HTTP origin peer unavailable");
        }
        char address[INET_ADDRSTRLEN]{};
        if (!inet_ntop(AF_INET, &peer.sin_addr, address, sizeof address) || url_.endpoint.address != address ||
            url_.endpoint.port != ntohs(peer.sin_port))
            return fail(ErrorKind::permission, "HTTP connected peer identity mismatch");
        phase_ = Phase::send;
    }
    if (phase_ == Phase::send) {
        while (sent_ < request_.size()) {
#ifdef MSG_NOSIGNAL
            constexpr int flags = MSG_NOSIGNAL;
#else
            constexpr int flags = 0;
#endif
            const auto count = ::send(lease_.fd, request_.data() + sent_, request_.size() - sent_, flags);
            if (count < 0 && errno == EINTR)
                continue;
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                return block(WaitKind::writable);
            if (count <= 0)
                return fail(ErrorKind::transport, "HTTP origin request write failed");
            sent_ += static_cast<size_t>(count);
        }
        phase_ = Phase::headers;
        request_.clear();
    }
    while (phase_ == Phase::headers) {
        const auto parsed = parse_head();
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
    const auto boundary = input_.find("\r\n\r\n");
    if (boundary == std::string::npos) {
        if (input_.size() > max_head_bytes - header_total_)
            return fail(ErrorKind::resource, "HTTP response headers exceed byte limit");
        return Progress::parked;
    }
    if (boundary + 4 > max_head_bytes - header_total_)
        return fail(ErrorKind::resource, "HTTP response headers exceed byte limit");
    header_total_ += boundary + 4;
    const std::string_view head(input_.data(), boundary);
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
    input_.erase(0, boundary + 4);
    if (code < 200) {
        if (code == 101 || ++informational_ > 8 || length || transfer)
            return fail(ErrorKind::transport, "unsupported informational HTTP response");
        return parse_head();
    }
    status_ = static_cast<int>(code);
    headers_ = std::move(values);
    keep_alive_ = !connection_close && (one_one || connection_keep);
    phase_ = Phase::body;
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
        if (*length > max_body)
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
Progress Exchange::parse_chunk(size_t max, std::vector<uint8_t> &out) {
    for (;;) {
        switch (chunk_phase_) {
        case ChunkPhase::size: {
            const auto newline = input_.find("\r\n");
            if (newline == std::string::npos) {
                if (input_.size() > 1024)
                    return fail(ErrorKind::transport, "HTTP chunk size line too long");
                return Progress::parked;
            }
            if (newline > 1024)
                return fail(ErrorKind::transport, "HTTP chunk size line too long");
            const std::string_view line(input_.data(), newline);
            const auto semicolon = line.find(';');
            const auto digits = line.substr(0, semicolon);
            uint64_t count = 0;
            const auto result = std::from_chars(digits.data(), digits.data() + digits.size(), count, 16);
            if (digits.empty() || result.ec != std::errc() || result.ptr != digits.data() + digits.size() ||
                (semicolon != std::string_view::npos && !valid_header_value(line.substr(semicolon + 1))))
                return fail(ErrorKind::transport, "invalid HTTP chunk size");
            if (count > max_body - body_total_)
                return fail(ErrorKind::resource, "HTTP chunked body exceeds provider limit");
            input_.erase(0, newline + 2);
            chunk_remaining_ = count;
            chunk_phase_ = count ? ChunkPhase::data : ChunkPhase::trailers;
            break;
        }
        case ChunkPhase::data: {
            if (input_.empty())
                return Progress::parked;
            const auto count = static_cast<size_t>(std::min<uint64_t>(chunk_remaining_, std::min(max, input_.size())));
            out.assign(input_.begin(), input_.begin() + count);
            input_.erase(0, count);
            chunk_remaining_ -= count;
            body_total_ += count;
            if (!chunk_remaining_)
                chunk_phase_ = ChunkPhase::ending;
            return Progress::ready;
        }
        case ChunkPhase::ending:
            if (input_.size() < 2)
                return Progress::parked;
            if (input_.substr(0, 2) != "\r\n")
                return fail(ErrorKind::transport, "invalid HTTP chunk delimiter");
            input_.erase(0, 2);
            chunk_phase_ = ChunkPhase::size;
            break;
        case ChunkPhase::trailers: {
            const auto newline = input_.find("\r\n");
            if (newline == std::string::npos) {
                if (input_.size() > max_head_bytes - trailer_total_)
                    return fail(ErrorKind::resource, "HTTP trailers exceed limit");
                return Progress::parked;
            }
            if (newline + 2 > max_head_bytes - trailer_total_)
                return fail(ErrorKind::resource, "HTTP trailers exceed limit");
            trailer_total_ += newline + 2;
            if (!newline) {
                input_.erase(0, 2);
                chunk_phase_ = ChunkPhase::done;
                return complete_body();
            }
            const std::string_view line(input_.data(), newline);
            const auto colon = line.find(':');
            if (colon == std::string_view::npos || !valid_header_name(line.substr(0, colon)) ||
                !valid_header_value(line.substr(colon + 1)))
                return fail(ErrorKind::transport, "invalid HTTP trailer");
            const auto name = lower(line.substr(0, colon));
            if (name == "content-length" || name == "transfer-encoding" || name == "connection")
                return fail(ErrorKind::transport, "forbidden HTTP trailer framing");
            input_.erase(0, newline + 2);
            break;
        }
        case ChunkPhase::done:
            return complete_body();
        }
    }
}
Progress Exchange::read_chunk(size_t max, std::vector<uint8_t> &out) {
    pool_->disarm_operation(id_);
    out.clear();
    wait_ = {};
    if (phase_ != Phase::body)
        return fail(ErrorKind::consumed, "HTTP response body unavailable");
    if (!max || max > max_body_chunk)
        return fail(ErrorKind::resource, "HTTP body chunk limit");
    if (body_complete_)
        return Progress::ready;
    if (!pool_->authorized(url_.endpoint))
        return fail(ErrorKind::permission, "HTTP origin authority revoked");
    if (monotonic_ns() >= deadline_)
        return fail(ErrorKind::timeout, "HTTP response body deadline exceeded");
    for (;;) {
        if (framing_ == Framing::chunked) {
            const auto result = parse_chunk(max, out);
            if (result != Progress::parked)
                return result;
        } else if (!input_.empty()) {
            const auto count = framing_ == Framing::length
                                   ? static_cast<size_t>(std::min<uint64_t>(remaining_, std::min(max, input_.size())))
                                   : std::min(max, input_.size());
            if (count > max_body - body_total_)
                return fail(ErrorKind::resource, "HTTP response body exceeds provider limit");
            out.assign(input_.begin(), input_.begin() + count);
            input_.erase(0, count);
            body_total_ += count;
            if (framing_ == Framing::length) {
                remaining_ -= count;
                if (!remaining_ && complete_body() == Progress::failed) {
                    out.clear();
                    return Progress::failed;
                }
            }
            return Progress::ready;
        }
        if (eof_) {
            if (framing_ == Framing::until_eof)
                return complete_body();
            return fail(ErrorKind::transport, "HTTP response body truncated");
        }
        const auto result = receive();
        if (result != Progress::ready)
            return result;
    }
}
bool Exchange::arm_reactor_wait(OresNativeActorScheduler *scheduler, OresNativeWakeTicket ticket) {
    return wait_.kind != WaitKind::none &&
           pool_->arm_operation(url_.endpoint, id_, scheduler, ticket, wait_.kind == WaitKind::pool);
}
bool Exchange::close() noexcept {
    if (phase_ == Phase::closed)
        return true;
    if (id_)
        pool_->cancel_wait(url_.endpoint, id_);
    pool_->release(lease_, phase_ == Phase::body && body_complete_ && keep_alive_ && !eof_);
    phase_ = Phase::closed;
    wait_ = {};
    input_.clear();
    return true;
}
} // namespace oreslang::runtime::http_client
