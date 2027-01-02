#include "NativeSourceTcpV1.hpp"
#include <arpa/inet.h>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

namespace ores::source_tcp {
namespace {
constexpr size_t max_socket_handles = 1024;
Error failure(int code, std::string_view operation) {
    return {code, std::string(operation) + ": " + std::strerror(code)};
}
bool setup(int fd) {
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)
        return false;
#ifdef SO_NOSIGPIPE
    const int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one))
        return false;
#endif
    return true;
}
bool numeric_ipv4(std::string_view host, in_addr &address) {
    if (host.empty() || host.size() > INET_ADDRSTRLEN - 1 || host.find('\0') != std::string_view::npos)
        return false;
    return inet_pton(AF_INET, std::string(host).c_str(), &address) == 1;
}
} // namespace
Socket::~Socket() {
    if (fd >= 0)
        (void)::close(fd);
}
const Capability *Network::check(int64_t handle, int64_t owner, Kind kind) const {
    auto found = handles_.find(handle);
    return found != handles_.end() && found->second.owner == owner && found->second.kind == kind ? &found->second
                                                                                                 : nullptr;
}
bool Network::grant(std::string_view endpoint) {
    const auto colon = endpoint.rfind(':');
    if (colon == std::string_view::npos)
        return false;
    const auto host = endpoint.substr(0, colon);
    const auto text = endpoint.substr(colon + 1);
    unsigned port = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), port);
    in_addr address{};
    if (parsed.ec != std::errc() || parsed.ptr != text.data() + text.size() || port > 65535 ||
        !numeric_ipv4(host, address))
        return false;
    grants_.emplace(std::string(host), port);
    return true;
}
bool Network::listen(int64_t handle, int64_t owner, std::string_view host, int64_t port, Error &error) {
    in_addr address{};
    if (port < 0 || port > 65535 || !numeric_ipv4(host, address)) {
        error = failure(EINVAL, "numeric TCP endpoint");
        return false;
    }
    if (!grants_.count({std::string(host), static_cast<unsigned>(port)})) {
        error = failure(EACCES, "TCP listen authority");
        return false;
    }
    if (handles_.size() >= max_socket_handles || !handle || handles_.count(handle)) {
        error = failure(EMFILE, "TCP handle budget");
        return false;
    }
    auto socket = std::make_shared<Socket>();
    socket->fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (socket->fd < 0 || !setup(socket->fd)) {
        error = failure(errno, "TCP socket setup");
        return false;
    }
    const int reuse = 1;
    if (setsockopt(socket->fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse)) {
        error = failure(errno, "TCP reuse address");
        return false;
    }
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_port = htons(static_cast<uint16_t>(port));
    local.sin_addr = address;
    if (::bind(socket->fd, reinterpret_cast<sockaddr *>(&local), sizeof local) || ::listen(socket->fd, 128)) {
        error = failure(errno, "TCP listen");
        return false;
    }
    socklen_t length = sizeof local;
    if (getsockname(socket->fd, reinterpret_cast<sockaddr *>(&local), &length)) {
        error = failure(errno, "TCP local port");
        return false;
    }
    socket->port = ntohs(local.sin_port);
    handles_.emplace(handle, Capability{Kind::listener, owner, std::move(socket)});
    return true;
}
Progress Network::accept(int64_t listener, int64_t owner, int64_t connection, Error &error) {
    const auto *endpoint = check(listener, owner, Kind::listener);
    if (!endpoint) {
        error = failure(EBADF, "TCP listener");
        return Progress::failed;
    }
    if (handles_.size() >= max_socket_handles || !connection || handles_.count(connection)) {
        error = failure(EMFILE, "TCP handle budget");
        return Progress::failed;
    }
    for (;;) {
        const int fd = ::accept(endpoint->socket->fd, nullptr, nullptr);
        if (fd < 0 && errno == EINTR)
            continue;
        if (fd < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return Progress::parked;
        if (fd < 0) {
            error = failure(errno, "TCP accept");
            return Progress::failed;
        }
        std::shared_ptr<Socket> socket;
        try {
            socket = std::make_shared<Socket>();
        } catch (const std::bad_alloc &) {
            (void)::close(fd);
            error = failure(ENOMEM, "TCP socket storage");
            return Progress::failed;
        }
        socket->fd = fd;
        if (!setup(fd)) {
            error = failure(errno, "TCP accepted socket setup");
            return Progress::failed;
        }
        const int no_delay = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof no_delay);
        handles_.emplace(connection, Capability{Kind::connection, owner, std::move(socket)});
        return Progress::ready;
    }
}
bool Network::split(int64_t connection, int64_t owner, int64_t reader, int64_t writer, Error &error) {
    const auto *endpoint = check(connection, owner, Kind::connection);
    if (!endpoint || !reader || !writer || reader == writer || handles_.count(reader) || handles_.count(writer)) {
        error = failure(EBADF, "TCP split ownership");
        return false;
    }
    if (handles_.size() >= max_socket_handles) {
        error = failure(EMFILE, "TCP half budget");
        return false;
    }
    const auto socket = endpoint->socket;
    // Independent readiness registrations require distinct descriptors. Both
    // descriptors refer to the same TCP open file description; shutdown is
    // direction-specific and the last descriptor closes the physical socket.
    auto write_socket = std::make_shared<Socket>();
    write_socket->fd = fcntl(socket->fd, F_DUPFD_CLOEXEC, 0);
    if (write_socket->fd < 0) {
        error = failure(errno, "TCP split descriptor");
        return false;
    }
    try {
        handles_.emplace(reader, Capability{Kind::reader, owner, socket});
        handles_.emplace(writer, Capability{Kind::writer, owner, std::move(write_socket)});
    } catch (const std::bad_alloc &) {
        handles_.erase(reader);
        handles_.erase(writer);
        error = failure(ENOMEM, "TCP split storage");
        return false;
    }
    handles_.erase(connection);
    return true;
}
bool Network::can_move(int64_t handle, int64_t owner, Kind kind) const {
    return kind != Kind::listener && check(handle, owner, kind);
}
bool Network::move(int64_t handle, int64_t from, int64_t to, Kind kind) {
    if (!can_move(handle, from, kind))
        return false;
    handles_.at(handle).owner = to;
    return true;
}
int Network::descriptor(int64_t handle, int64_t owner) const {
    const auto found = handles_.find(handle);
    return found != handles_.end() && found->second.owner == owner ? found->second.socket->fd : -1;
}
bool Network::port(int64_t listener, int64_t owner, int64_t &out) const {
    const auto *endpoint = check(listener, owner, Kind::listener);
    if (!endpoint)
        return false;
    out = endpoint->socket->port;
    return true;
}
Progress Network::read(int64_t handle, int64_t owner, size_t max, source_bytes::Storage &result, Error &error) {
    const auto *endpoint = check(handle, owner, Kind::reader);
    if (!endpoint)
        endpoint = check(handle, owner, Kind::connection);
    if (!endpoint) {
        error = failure(EBADF, "TCP read authority");
        return Progress::failed;
    }
    if (!max || max > source_bytes::max_value_bytes) {
        error = failure(EINVAL, "TCP read bound");
        return Progress::failed;
    }
    std::vector<uint8_t> buffer(max);
    for (;;) {
        const auto count = ::recv(endpoint->socket->fd, buffer.data(), buffer.size(), 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return Progress::parked;
        if (count < 0) {
            error = failure(errno, "TCP read");
            return Progress::failed;
        }
        result = source_bytes::create({buffer.begin(), buffer.begin() + count});
        if (!result) {
            error = failure(ENOBUFS, "TCP receive Bytes quota");
            return Progress::failed;
        }
        return Progress::ready;
    }
}
Progress Network::write(int64_t handle, int64_t owner, const source_bytes::Storage &data, size_t &offset,
                        Error &error) {
    const auto *endpoint = check(handle, owner, Kind::writer);
    if (!endpoint)
        endpoint = check(handle, owner, Kind::connection);
    if (!endpoint || !data || offset > data->bytes.size()) {
        error = failure(EBADF, "TCP write authority");
        return Progress::failed;
    }
    for (unsigned attempt = 0; offset < data->bytes.size() && attempt < 16; ++attempt) {
#ifdef MSG_NOSIGNAL
        constexpr int flags = MSG_NOSIGNAL;
#else
        constexpr int flags = 0;
#endif
        const auto count =
            ::send(endpoint->socket->fd, data->bytes.data() + offset, data->bytes.size() - offset, flags);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return Progress::parked;
        if (count <= 0) {
            error = failure(count < 0 ? errno : EIO, "TCP write");
            return Progress::failed;
        }
        offset += static_cast<size_t>(count);
    }
    return offset == data->bytes.size() ? Progress::ready : Progress::parked;
}
void Network::close_owned(std::map<int64_t, Capability>::iterator found) {
    const auto &entry = found->second;
    if (entry.kind == Kind::reader)
        (void)::shutdown(entry.socket->fd, SHUT_RD);
    else if (entry.kind == Kind::writer)
        (void)::shutdown(entry.socket->fd, SHUT_WR);
    else if (entry.kind == Kind::connection)
        (void)::shutdown(entry.socket->fd, SHUT_RDWR);
    handles_.erase(found);
}
bool Network::close(int64_t handle, int64_t owner) {
    const auto found = handles_.find(handle);
    if (found == handles_.end() || found->second.owner != owner)
        return false;
    close_owned(found);
    return true;
}
void Network::retire_owner(int64_t owner) {
    for (auto it = handles_.begin(); it != handles_.end();) {
        if (it->second.owner == owner)
            close_owned(it++);
        else
            ++it;
    }
}
} // namespace ores::source_tcp
