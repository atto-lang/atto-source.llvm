#pragma once
#include "NativeSourceBytesV1.hpp"
#include <map>
#include <set>
#include <string>
#include <string_view>

namespace ores::source_tcp {
enum class Kind { listener, connection, reader, writer };
enum class Progress { ready, parked, failed };
struct Error {
    int code = 0;
    std::string message;
};
struct Socket {
    int fd = -1;
    unsigned port = 0;
    Socket() = default;
    Socket(const Socket &) = delete;
    Socket &operator=(const Socket &) = delete;
    ~Socket();
};
struct Capability {
    Kind kind;
    int64_t owner;
    std::shared_ptr<Socket> socket;
};
class Network {
    std::map<int64_t, Capability> handles_;
    std::set<std::pair<std::string, unsigned>> grants_;
    const Capability *check(int64_t handle, int64_t owner, Kind kind) const;
    void close_owned(std::map<int64_t, Capability>::iterator found);

  public:
    bool grant(std::string_view endpoint);
    bool listen(int64_t handle, int64_t owner, std::string_view host, int64_t port, Error &error);
    Progress accept(int64_t listener, int64_t owner, int64_t connection, Error &error);
    bool split(int64_t connection, int64_t owner, int64_t reader, int64_t writer, Error &error);
    bool can_move(int64_t handle, int64_t owner, Kind kind) const;
    bool move(int64_t handle, int64_t from, int64_t to, Kind kind);
    int descriptor(int64_t handle, int64_t owner) const;
    bool port(int64_t listener, int64_t owner, int64_t &out) const;
    Progress read(int64_t handle, int64_t owner, size_t max, source_bytes::Storage &result, Error &error);
    Progress write(int64_t handle, int64_t owner, const source_bytes::Storage &data, size_t &offset, Error &error);
    bool close(int64_t handle, int64_t owner);
    void retire_owner(int64_t owner);
};
} // namespace ores::source_tcp
