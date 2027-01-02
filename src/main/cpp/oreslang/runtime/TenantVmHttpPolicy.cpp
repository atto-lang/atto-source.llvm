#include "oreslang/runtime/TenantVmHttpPolicy.hpp"
#include "oreslang/runtime/TenantVmJson.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cstring>

namespace oreslang::runtime::vm::http {
namespace {
constexpr std::size_t kMaxHead = std::size_t{32} << 10, kMaxHeaders = 128, kMaxUrl = 8192;

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }
std::string lower(std::string text) {
    for (char& c : text) c = lower(c);
    return text;
}
bool digit(char c) { return c >= '0' && c <= '9'; }
bool letter(char c) { return lower(c) >= 'a' && lower(c) <= 'z'; }

bool number(const std::string& text, std::uint64_t max, std::uint64_t& out) {
    if (text.empty() || !std::all_of(text.begin(), text.end(), digit)) return false;
    out = 0;
    for (const char c : text) {
        const std::uint64_t d = static_cast<std::uint64_t>(c - '0');
        if (out > (max - d) / 10) return false;
        out = out * 10 + d;
    }
    return true;
}
bool parse_port(const std::string& text, std::uint16_t& out) {
    std::uint64_t port = 0;
    if (!number(text, 65535, port) || port == 0) return false;
    out = static_cast<std::uint16_t>(port);
    return true;
}

bool valid_name(const std::string& host) {
    if (host.empty() || host.size() > 253) return false;
    std::size_t start = 0;
    for (;;) {
        const std::size_t dot = std::min(host.find('.', start), host.size());
        const std::string label = host.substr(start, dot - start);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') return false;
        for (const char c : label) if (!letter(c) && !digit(c) && c != '-' && c != '_') return false;
        if (dot == host.size()) // "127.1" and "0x7f000001" are addresses to some resolvers
            return !digit(label.front());
        start = dot + 1;
    }
}

// "host", "host:port", "address", "[address]" or "[address]:port". A name may end in a dot.
bool split(const std::string& text, std::string& host, bool& is_address, Address& address, std::uint16_t& port) {
    std::string rest;
    if (!text.empty() && text.front() == '[') {
        const std::size_t end = text.find(']');
        if (end == std::string::npos) return false;
        host = text.substr(1, end - 1);
        rest = text.substr(end + 1);
        if (host.find(':') == std::string::npos || !parse_address(host, address)) return false;
        is_address = true;
    } else {
        const std::size_t colon = text.find(':');
        host = lower(text.substr(0, colon));
        if (colon != std::string::npos) rest = text.substr(colon);
        is_address = parse_address(host, address);
        if (!is_address) {
            if (!host.empty() && host.back() == '.') host.pop_back();
            if (!valid_name(host)) return false;
        }
    }
    return rest.empty() || (rest.front() == ':' && parse_port(rest.substr(1), port));
}

bool token(const std::string& text) {
    return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) {
        return letter(c) || digit(c) || (c != '\0' && std::strchr("!#$%&'*+-.^_`|~", c));
    });
}
bool field_value(const std::string& text) {
    return std::none_of(text.begin(), text.end(), [](char c) { return (static_cast<unsigned char>(c) < 32 && c != '\t') || c == 127; });
}
std::string trim(const std::string& text) {
    const std::size_t first = text.find_first_not_of(" \t");
    return first == std::string::npos ? "" : text.substr(first, text.find_last_not_of(" \t") - first + 1);
}
bool within(const Address& address, std::initializer_list<std::uint8_t> prefix, unsigned bits, unsigned from = 0) {
    std::size_t at = from;
    for (const std::uint8_t byte : prefix) {
        if (bits == 0) break;
        const unsigned here = std::min(bits, 8u);
        const auto mask = static_cast<std::uint8_t>(0xFF00u >> here);
        if ((address.bytes[at++] ^ byte) & mask) return false;
        bits -= here;
    }
    return true;
}
} // namespace

bool Address::is_v4() const { return within(*this, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF}, 96); }

bool parse_address(const std::string& text, Address& out) {
    if (text.find_first_not_of("0123456789abcdefABCDEF:.") != std::string::npos) return false; // macOS takes fe80::1%en0
    out = {};
    if (inet_pton(AF_INET6, text.c_str(), out.bytes.data()) == 1) return true;
    out.bytes = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
    char again[INET_ADDRSTRLEN];
    return inet_pton(AF_INET, text.c_str(), out.bytes.data() + 12) == 1 &&
           inet_ntop(AF_INET, out.bytes.data() + 12, again, sizeof again) && text == again; // macOS takes 127.0.0.01
}

bool is_loopback(const Address& a) {
    if (a.is_v4()) return a.bytes[12] == 127;
    Address one;
    one.bytes[15] = 1;
    return a == one;
}

bool is_public(const Address& a) {
    if (a.is_v4()) {
        const auto in = [&](std::initializer_list<std::uint8_t> prefix, unsigned bits) { return within(a, prefix, bits, 12); };
        return !(in({0}, 8) || in({10}, 8) || in({100, 64}, 10) || in({127}, 8) || in({169, 254}, 16) || in({172, 16}, 12) ||
                 in({192, 0, 0}, 24) || in({192, 0, 2}, 24) || in({192, 88, 99}, 24) || in({192, 168}, 16) || in({198, 18}, 15) ||
                 in({198, 51, 100}, 24) || in({203, 0, 113}, 24) || in({224}, 3));
    }
    // All that is given out is in 2000::/3. In there, 2001::/23 is for protocols, 2002::/16 stands for IPv4 addresses, and
    // two parts are for documents.
    return within(a, {0x20}, 3) && !within(a, {0x20, 0x01, 0x00}, 23) && !within(a, {0x20, 0x02}, 16) &&
           !within(a, {0x20, 0x01, 0x0D, 0xB8}, 32) && !within(a, {0x3F, 0xFF, 0x00}, 20);
}

std::string Url::authority() const {
    std::string out = host.find(':') == std::string::npos ? host : "[" + host + "]"; // also ::ffff:1.2.3.4
    if (port != (tls ? 443 : 80)) out += ":" + std::to_string(port);
    return out;
}

bool parse_url(const std::string& text, Url& out) {
    if (text.size() > kMaxUrl) return false;
    for (const char c : text) if (static_cast<unsigned char>(c) <= 32 || static_cast<unsigned char>(c) >= 127) return false;
    const std::size_t scheme = text.find("://");
    if (scheme == std::string::npos) return false;
    const std::string name = lower(text.substr(0, scheme));
    if (name != "http" && name != "https") return false;
    out = {};
    out.tls = name == "https";
    out.port = out.tls ? 443 : 80;
    const std::string rest = text.substr(scheme + 3);
    // A "\" is a "/" to some, and "@" would end a user name.
    if (rest.find_first_of("#\\") != std::string::npos) return false;
    const std::size_t end = std::min(rest.find_first_of("/?"), rest.size());
    if (!split(rest.substr(0, end), out.host, out.is_address, out.address, out.port)) return false;
    out.target = rest.substr(end);
    if (out.target.empty() || out.target.front() != '/') out.target.insert(0, "/");
    return true;
}

Scope::Scope(const std::string& list) {
    if (list.empty()) return;
    for (std::size_t start = 0;;) {
        const std::size_t comma = std::min(list.find(',', start), list.size());
        std::string text = list.substr(start, comma - start);
        Entry entry;
        if (text == "*") {
            entry.any = true;
        } else {
            if (text.compare(0, 2, "*.") == 0) {
                entry.below = true;
                text.erase(0, 2);
            }
            // More than one colon and no bracket is an address of IPv6 by itself.
            const bool bare = text.find(':') != text.rfind(':') && text.front() != '[';
            if (!split(bare ? "[" + text + "]" : text, entry.host, entry.is_address, entry.address, entry.port) ||
                (entry.below && entry.is_address))
                refuse("\"" + list.substr(start, comma - start) + "\" is no host, address or *");
        }
        entries_.push_back(std::move(entry));
        if (comma == list.size()) return;
        start = comma + 1;
    }
}

bool Scope::names(const Url& url) const {
    if (url.is_address && names_address(url.address, url.port)) return true;
    return std::any_of(entries_.begin(), entries_.end(), [&](const Entry& entry) {
        if (entry.any) return true;
        if ((entry.port && entry.port != url.port) || entry.is_address || url.is_address) return false;
        if (!entry.below) return entry.host == url.host;
        const std::size_t a = url.host.size(), b = entry.host.size();
        return a > b + 1 && url.host[a - b - 1] == '.' && url.host.compare(a - b, b, entry.host) == 0;
    });
}

bool Scope::names_address(const Address& address, std::uint16_t port) const {
    return std::any_of(entries_.begin(), entries_.end(), [&](const Entry& entry) {
        if (entry.any || entry.below || (entry.port && entry.port != port)) return false;
        return entry.is_address ? entry.address == address : entry.host == "localhost" && is_loopback(address);
    });
}

bool allowed(const std::vector<Ceiling>& ceilings, const Url& url) {
    return !ceilings.empty() && std::all_of(ceilings.begin(), ceilings.end(), [&](const Ceiling& ceiling) {
        return ceiling.allow.names(url) && !ceiling.deny.names(url);
    });
}

bool allowed_at(const std::vector<Ceiling>& ceilings, const Url& url, const Address& address) {
    return allowed(ceilings, url) && std::all_of(ceilings.begin(), ceilings.end(), [&](const Ceiling& ceiling) {
        return !ceiling.deny.names_address(address, url.port) &&
               (is_public(address) || ceiling.allow.names_address(address, url.port));
    });
}

std::string request_text(const std::string& method, const Url& url, const Headers& headers, const std::string& body) {
    static const char* const methods[] = {"GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"};
    if (std::none_of(std::begin(methods), std::end(methods), [&](const char* m) { return method == m; })) return "";
    if (headers.size() > kMaxHeaders) return "";
    std::string out = method + " " + url.target + " HTTP/1.1\r\nHost: " + url.authority() + "\r\nConnection: close\r\n";
    bool encoding = false;
    for (const auto& [name, value] : headers) {
        static const char* const ours[] = {"host", "connection", "content-length", "transfer-encoding", "keep-alive", "te", "trailer", "upgrade", "expect"};
        const std::string key = lower(name);
        if (!token(name) || !field_value(value) || key.compare(0, 6, "proxy-") == 0 ||
            std::any_of(std::begin(ours), std::end(ours), [&](const char* h) { return key == h; }))
            return "";
        encoding = encoding || key == "accept-encoding";
        out += name + ": " + trim(value) + "\r\n";
    }
    if (!encoding) out += "Accept-Encoding: identity\r\n";
    if (!body.empty() || method == "POST" || method == "PUT" || method == "PATCH") out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    if (out.size() > kMaxHead) return "";
    return out + "\r\n" + body;
}

ResponseReader::State ResponseReader::feed(const char* bytes, std::size_t count) {
    if (result_ != State::More) return result_;
    in_.append(bytes, count);
    while (result_ == State::More) {
        const std::size_t was_at = at_;
        const At was = state_;
        result_ = step();
        if (was_at == at_ && was == state_) break; // it needs more
    }
    in_.erase(0, at_);
    scanned_ -= std::min(scanned_, at_);
    at_ = 0;
    return result_;
}

ResponseReader::State ResponseReader::end() {
    if (result_ == State::More) result_ = state_ == At::ToEnd ? State::Done : State::Bad;
    return result_;
}

bool ResponseReader::line(std::string& out) {
    const std::size_t end = in_.find("\r\n", std::max(at_, scanned_));
    if (end == std::string::npos) {
        scanned_ = in_.empty() ? 0 : in_.size() - 1;
        return false;
    }
    out = in_.substr(at_, end - at_);
    at_ = scanned_ = end + 2;
    return true;
}

ResponseReader::State ResponseReader::step() {
    const auto take = [&](std::uint64_t most) {
        const std::size_t count = static_cast<std::size_t>(std::min<std::uint64_t>(most, in_.size() - at_));
        if (body.size() + count > max_) return false;
        body.append(in_, at_, count);
        at_ += count;
        return true;
    };
    std::string text;
    switch (state_) {
    case At::Head: {
        const std::size_t end = in_.find("\r\n\r\n", std::max(at_, scanned_));
        if (end == std::string::npos) {
            scanned_ = in_.size() < 3 ? 0 : in_.size() - 3;
            return in_.size() - at_ > kMaxHead ? State::TooLarge : State::More;
        }
        if (end - at_ > kMaxHead) return State::TooLarge;
        return head(end);
    }
    case At::Length:
    case At::Chunk: {
        const std::size_t before = body.size();
        if (left_ > max_ || !take(left_)) return State::TooLarge;
        left_ -= body.size() - before;
        if (left_) return State::More;
        if (state_ == At::Length) return State::Done;
        state_ = At::ChunkEnd;
        return State::More;
    }
    case At::ToEnd:
        return take(in_.size()) ? State::More : State::TooLarge;
    case At::ChunkEnd:
        if (in_.size() - at_ < 2) return State::More;
        if (in_.compare(at_, 2, "\r\n") != 0) return State::Bad;
        at_ += 2;
        scanned_ = at_;
        state_ = At::ChunkSize;
        return State::More;
    case At::ChunkSize: {
        if (!line(text)) return in_.size() - at_ > 256 ? State::Bad : State::More;
        const std::string size = trim(text.substr(0, text.find(';')));
        if (size.empty() || size.size() > 8 || !field_value(text)) return State::Bad;
        left_ = 0;
        for (const char c : size) {
            const char d = lower(c);
            if (!digit(d) && (d < 'a' || d > 'f')) return State::Bad;
            left_ = left_ * 16 + static_cast<std::uint64_t>(digit(d) ? d - '0' : d - 'a' + 10);
        }
        state_ = left_ ? At::Chunk : At::Trailers;
        return State::More;
    }
    case At::Trailers: // read and thrown away
        if (!line(text)) return in_.size() - at_ > kMaxHead ? State::TooLarge : State::More;
        if (text.empty()) return State::Done;
        seen_ += text.size();
        return seen_ > kMaxHead ? State::TooLarge : State::More;
    }
    return State::Bad;
}

ResponseReader::State ResponseReader::head(std::size_t end) {
    const std::string text = in_.substr(at_, end - at_);
    at_ = scanned_ = end + 4;
    std::size_t next = std::min(text.find("\r\n"), text.size());
    const std::string first = text.substr(0, next);
    std::uint64_t code = 0;
    if (first.size() < 12 || (first.compare(0, 9, "HTTP/1.1 ") != 0 && first.compare(0, 9, "HTTP/1.0 ") != 0) ||
        !number(first.substr(9, 3), 599, code) || code < 100 || (first.size() > 12 && first[12] != ' ') || !field_value(first))
        return State::Bad;
    Headers found;
    bool chunked = false, sized = false;
    while (next < text.size()) {
        const std::size_t start = next + 2;
        next = std::min(text.find("\r\n", start), text.size());
        const std::string one = text.substr(start, next - start);
        const std::size_t colon = one.find(':');
        const std::string name = lower(one.substr(0, colon)), value = colon == std::string::npos ? "" : trim(one.substr(colon + 1));
        if (colon == std::string::npos || !token(name) || !field_value(value)) return State::Bad;
        if (found.size() == kMaxHeaders) return State::TooLarge;
        if (name == "content-length") {
            std::uint64_t length = 0;
            if (sized || !number(value, UINT64_MAX, length)) return State::Bad;
            sized = true;
            left_ = length;
        } else if (name == "transfer-encoding") {
            if (chunked || lower(value) != "chunked") return State::Bad;
            chunked = true;
        }
        found.emplace_back(name, value);
    }
    if (chunked && sized) return State::Bad;
    if (code < 200) return code == 101 || ++early_ > 8 ? State::Bad : State::More; // the real one follows
    status = static_cast<int>(code);
    headers = std::move(found);
    if (head_only_ || code == 204 || code == 304) return State::Done;
    if (!chunked && sized && left_ > max_) return State::TooLarge;
    state_ = chunked ? At::ChunkSize : sized ? At::Length : At::ToEnd;
    return state_ == At::Length && !left_ ? State::Done : State::More;
}
} // namespace oreslang::runtime::vm::http
