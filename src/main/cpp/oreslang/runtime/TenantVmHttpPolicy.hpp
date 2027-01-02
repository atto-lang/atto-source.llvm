#pragma once
// Which web servers a tenant may call, and how their answers are read. No I/O here, so that it can be tested by itself.
// Only for the tenant VM's own files. Everything that is read comes from a tenant or from a server that it chose.
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace oreslang::runtime::vm::http {

// An IPv4 address is kept as ::ffff:a.b.c.d, so each address has one form.
struct Address {
    std::array<std::uint8_t, 16> bytes{};
    bool is_v4() const;
    bool operator==(const Address& other) const { return bytes == other.bytes; }
};
bool parse_address(const std::string& text, Address& out); // as inet_pton, no brackets
bool is_loopback(const Address&);
// Whether anyone on the internet may be reached there. Not so for private networks, this machine, metadata services, and
// addresses that stand for another one, such as those of NAT64.
bool is_public(const Address&);

struct Url {
    bool tls = false;
    std::string host; // in lower case, without a dot at its end, or an address without brackets
    bool is_address = false;
    Address address; // if it is one
    std::uint16_t port = 0;
    std::string target; // path and query
    std::string authority() const; // as in the Host header
};
// http and https. No user name, no fragment, and a name has only ASCII letters, digits, "-" and ".".
bool parse_url(const std::string& text, Url& out);

// A list of "host", "host:port", "*.domain", "*.domain:port", an address, "[address]:port", or "*" for every public server.
class Scope {
public:
    Scope() = default;
    explicit Scope(const std::string& list); // throws ValueRefused. Empty for nothing.
    bool names(const Url&) const;
    // Also by address. "localhost" stands for the addresses of this machine.
    bool names_address(const Address&, std::uint16_t port) const;

private:
    struct Entry {
        bool any = false, below = false, is_address = false;
        std::string host;
        Address address;
        std::uint16_t port = 0; // 0 for all
    };
    std::vector<Entry> entries_;
};

struct Ceiling {
    Scope allow, deny;
};
// Whether the URL may be asked for at all. Before its name is looked up.
bool allowed(const std::vector<Ceiling>&, const Url&);
// Whether it may be reached at this address. One that is not public has to be allowed by itself, in every ceiling.
bool allowed_at(const std::vector<Ceiling>&, const Url&, const Address&);

using Headers = std::vector<std::pair<std::string, std::string>>;
// Empty if the method or a header is not valid, or is one that only the host may set.
std::string request_text(const std::string& method, const Url&, const Headers&, const std::string& body);

// Reads one answer, as its bytes come in.
class ResponseReader {
public:
    enum class State { More, Done, Bad, TooLarge };
    ResponseReader(bool head_only, std::size_t max_bytes) : head_only_(head_only), max_(max_bytes) {}
    State feed(const char* bytes, std::size_t count);
    State end(); // the server closed the connection

    int status = 0;
    Headers headers; // names in lower case
    std::string body;

private:
    enum class At { Head, Length, ToEnd, ChunkSize, Chunk, ChunkEnd, Trailers };
    State step();
    State head(std::size_t length);
    bool line(std::string& out); // the next one, if it is all there
    bool head_only_;
    std::size_t max_, seen_ = 0, at_ = 0, scanned_ = 0;
    std::uint64_t left_ = 0;
    std::string in_;
    At state_ = At::Head;
    State result_ = State::More;
    int early_ = 0;
};
} // namespace oreslang::runtime::vm::http
