// Random input for the parts of the core that read what a tenant, its customers or a web server wrote.
//
// It looks for more than crashes. What was accepted has to come back the same, an answer has to read the same however
// its bytes arrive, and anything refused has to be refused with ValueRefused. Host calls with random arguments are in
// tenant_vm_test (hostile_host_calls_fuzz), and the lowering of guests has its own fuzz next to it.
//
//   tenant_vm_core_fuzz [inputs] [seed]     inputs that it makes up itself, the same ones each time
//   tenant_vm_core_fuzz FILE                one input, such as a crash that libFuzzer found
// With -DTENANT_VM_LIBFUZZER=ON this is a libFuzzer target instead, which follows the coverage.
#include "oreslang/runtime/TenantVmGuestLoader.hpp"
#include "oreslang/runtime/TenantVmHttpPolicy.hpp"
#include "oreslang/runtime/TenantVmJson.hpp"
#include "oreslang/runtime/TenantVmTypes.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <random>

using namespace oreslang::runtime::vm;

namespace {
std::string json_text(const std::string& s) { return oreslang::runtime::vm::quoted(s); } // not std::quoted
std::string about; // what is being looked at, for the message of a failure
#define CHECK(condition)                                                                \
    do {                                                                                \
        if (!(condition)) {                                                             \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n  with %s\n", __FILE__, __LINE__, #condition, json_text(about).c_str()); \
            std::abort();                                                               \
        }                                                                               \
    } while (0)

// Reads choices from the input, and zeros after its end.
class Choices {
public:
    Choices(const std::uint8_t* at, std::size_t size) : at_(at), end_(at + size) {}
    unsigned byte() { return at_ == end_ ? 0 : *at_++; }
    unsigned below(unsigned n) { return byte() % n; }
    std::size_t left() const { return static_cast<std::size_t>(end_ - at_); }
    std::string bytes(std::size_t most) {
        const std::size_t n = std::min(most, left());
        std::string out(reinterpret_cast<const char*>(at_), n);
        at_ += n;
        return out;
    }
    std::string rest() { return bytes(left()); }
    std::int64_t number() {
        static const std::int64_t edges[] = {0, -1, -32, -33, 127, 128, 255, 256, 65535, 65536, -128, -129, -32768, -32769, INT64_C(4294967295),
                                             INT64_C(4294967296), INT64_C(-2147483648), INT64_C(-2147483649), INT64_MAX, INT64_MIN};
        const unsigned which = byte();
        if (which < std::size(edges)) return edges[which];
        std::uint64_t n = 0;
        for (unsigned i = which % 9; i; --i) n = n << 8 | byte();
        return static_cast<std::int64_t>(n);
    }

private:
    const std::uint8_t* at_;
    const std::uint8_t* const end_;
};

const std::string library(64, 'a');

// ------------------------------------------------------------ messages

// A type as the compiler writes it, its shape, and values of it.
struct Type {
    char kind = 'I'; // as in the shape, and C for a class, E for an enum, e for an enum without fields, V for void
    std::string text, shape;
    std::vector<std::pair<std::string, Type>> parts; // of an enum: a class for each case
    std::string cells = {}; // what it takes in an enum, or nothing if it cannot be there
};
// The cells of an enum: which case it is, and then as many of each form as the case that needs most of them, in the order in
// which they are first needed. So the n-th number of every case is in the same cell.
std::string cells_of(const std::vector<std::string>& cases) {
    std::string cells = "I";
    std::size_t numbers = 0, texts = 0;
    for (const std::string& one : cases) {
        std::size_t of_numbers = 0, of_texts = 0;
        for (const char form : one) {
            if (form == 'S' ? ++of_texts <= texts : ++of_numbers <= numbers) continue;
            ++(form == 'S' ? texts : numbers);
            cells += form;
        }
    }
    return cells;
}
std::string list_of_cells(const std::string& cells) {
    std::string out = "T[I";
    for (std::size_t i = 1; i < cells.size(); ++i) (out += ',') += cells[i];
    return out + "]";
}
Type make_type(Choices& in, int depth, int& names) {
    Type t;
    const unsigned pick = depth ? in.below(11) : in.below(4);
    const auto inner = [&] { return make_type(in, depth - 1, names); };
    const auto fields = [&](Type& of, bool binding) {
        of.kind = 'C';
        of.text += "{";
        for (unsigned n = in.below(4), i = 0; i < n; ++i) {
            std::string name = "f";
            name += std::to_string(i);
            Type part = inner();
            if (!binding && part.cells.empty()) { part = Type(); part.text = "int"; part.shape = part.cells = "I"; }
            of.cells += part.cells;
            of.text += (binding ? in.below(2) ? "let " : "val " : "") + name + ":" + part.text + ";";
            of.shape += (i ? "," : "") + part.shape;
            of.parts.emplace_back(name, std::move(part));
        }
        of.text += "}";
    };
    switch (pick) {
    case 1: t.kind = 'B'; t.text = "bool"; t.shape = "B"; t.cells = "I"; break;
    case 2: t.kind = 'S'; t.text = "String"; t.shape = t.cells = "S"; break;
    case 3: t.kind = 'V'; t.text = "void"; t.shape = "N"; break;
    case 4: case 5: {
        t.kind = pick == 4 ? 'A' : 'O';
        t.parts.emplace_back("", inner());
        t.text = (pick == 4 ? "[" : "Option<") + t.parts[0].second.text + (pick == 4 ? "]" : ">");
        t.shape = std::string(1, t.kind) + "[" + t.parts[0].second.shape + "]";
        break;
    }
    case 6:
        t.kind = 'R';
        t.parts.emplace_back("Ok", inner());
        t.parts.emplace_back("Err", inner());
        t.text = "Result<" + t.parts[0].second.text + "," + t.parts[1].second.text + ">";
        t.shape = "R[" + t.parts[0].second.shape + "," + t.parts[1].second.shape + "]";
        break;
    case 7: case 8:
        t.text = "class C" + std::to_string(names++);
        fields(t, true);
        t.cells.clear();
        t.shape = "T[" + t.shape + "]";
        break;
    case 9: case 10: {
        t.text = "enum E" + std::to_string(names++) + "{";
        std::vector<std::string> cells;
        for (unsigned n = 1 + in.below(4), i = 0; i < n; ++i) {
            Type one;
            fields(one, false);
            cells.push_back(one.cells);
            std::string name = "K";
            name += std::to_string(i);
            t.text += (i ? "," : "") + name + one.text;
            t.parts.emplace_back(name, std::move(one));
        }
        t.text += "}";
        t.cells = cells_of(cells);
        if (t.cells.size() > 32) { t = Type(); t.text = "int"; t.shape = t.cells = "I"; break; }
        t.kind = t.cells == "I" ? 'e' : 'E';
        t.shape = t.kind == 'E' ? list_of_cells(t.cells) : "I";
        break;
    }
    default: t.text = "int"; t.shape = t.cells = "I"; break;
    }
    return t;
}
// Mostly letters, and now and then something that could mean more.
std::string make_text(Choices& in, const std::vector<std::string>& special) {
    std::string s;
    for (unsigned n = in.below(24); n; --n) {
        const unsigned b = in.byte();
        if (b < 32) s += special[b % special.size()];
        else s += static_cast<char>(33 + b % 94);
    }
    return s;
}
const std::vector<std::string> in_values = {"\"", "\\", "\n", std::string(1, '\0'), "\x1f", "\x7f", "\u00e9", "\u20ac", "\U0001F600", "\\u0041", "\r", "/"};
const std::vector<std::string> in_json = {"\"", "\\", "\\u", "\\ud800", "\\udc00", "\\uD83D\\uDE00", "\\n", "9223372036854775807", "9223372036854775808", "-9223372036854775808",
                                          "-9223372036854775809", "-0", "0", "00", "1.5", "1e3", "null", "true", "false", "[", "]", "{", "}", ",", ":", " ", "\t",
                                          "\"None\"", "{\"Some\":", "\"f0\":", "\xc3", "\xed\xa0\x80"};
// As the core writes it, without spaces and with the fields in their order.
std::string make_value(Choices& in, const Type& t) {
    const auto object = [&](const Type& of) {
        std::string out = "{";
        for (const auto& part : of.parts) out += (out.size() > 1 ? "," : "") + json_text(part.first) + ":" + make_value(in, part.second);
        return out + "}";
    };
    switch (t.kind) {
    case 'B': return in.below(2) ? "true" : "false";
    case 'S': return json_text(make_text(in, in_values));
    case 'V': return "null";
    case 'A': {
        std::string out = "[";
        for (unsigned n = in.left() ? in.below(20) : 0, i = 0; i < n; ++i) out += (i ? "," : "") + make_value(in, t.parts[0].second);
        return out + "]";
    }
    case 'O': return in.below(2) ? "{\"Some\":" + make_value(in, t.parts[0].second) + "}" : "\"None\"";
    case 'R': { const auto& one = t.parts[in.below(2)]; return "{" + json_text(one.first) + ":" + make_value(in, one.second) + "}"; }
    case 'C': return object(t);
    case 'E': case 'e': {
        const auto& one = t.parts[in.below(static_cast<unsigned>(t.parts.size()))];
        return one.second.parts.empty() ? json_text(one.first) : "{" + json_text(one.first) + ":" + object(one.second) + "}";
    }
    default: return std::to_string(in.number());
    }
}
// Walks over the value by its shape alone, which shares nothing with the core but the format.
const char* walk(const char* shape, const std::uint8_t*& at, const std::uint8_t* end) {
    const auto number = [&](int size) {
        CHECK(end - at >= size);
        std::uint64_t n = 0;
        while (size--) n = n << 8 | *at++;
        return n;
    };
    // The length of a text or a list: in the first byte, or after it, in the form that starts at `longer`.
    const auto length = [&](std::uint64_t first, unsigned mask, unsigned short_form, unsigned longer) {
        if ((first & mask) == short_form) return first & ~std::uint64_t{mask};
        CHECK(first >= longer && first < longer + 3 && first <= 0xDD);
        return number(longer == 0xD9 ? 1 << (first - longer) : 2 << (first - longer));
    };
    const auto take = [&](std::uint64_t n) { CHECK(static_cast<std::uint64_t>(end - at) >= n); at += n; };
    const char kind = *shape++;
    const std::uint64_t first = number(1);
    if (kind == 'I') {
        if (first >= 0x80 && first < 0xE0) { CHECK(first >= 0xCC && first <= 0xD3); take(std::uint64_t{1} << (first & 3)); }
    } else if (kind == 'B') {
        CHECK(first == 0xC2 || first == 0xC3);
    } else if (kind == 'N') {
        CHECK(first == 0xC0);
    } else if (kind == 'S') {
        take(length(first, 0xE0, 0xA0, 0xD9));
    } else {
        const std::uint64_t count = length(first, 0xF0, 0x90, 0xDC);
        CHECK(*shape == '[');
        const char* const parts = ++shape;
        int depth = 1;
        while (depth) { depth += *shape == '[' ? 1 : *shape == ']' ? -1 : 0; ++shape; }
        if (kind == 'A' || kind == 'O') {
            CHECK(kind == 'A' || count < 2);
            for (std::uint64_t i = 0; i < count; ++i) walk(parts, at, end);
        } else if (kind == 'R') {
            CHECK(count == 2);
            const bool ok = number(1) == 0xC3;
            const char* part = parts;
            for (int open = 0; !ok; ++part) { // to the second one
                if (*part == ',' && !open) { ++part; break; }
                open += *part == '[' ? 1 : *part == ']' ? -1 : 0;
            }
            walk(part, at, end);
        } else {
            CHECK(kind == 'T');
            std::uint64_t found = 0;
            for (const char* part = parts; *part != ']'; ++found) {
                part = walk(part, at, end);
                if (*part == ',') ++part;
            }
            CHECK(found == count);
        }
    }
    return shape;
}
// After the 2, the name of the type and the digest of its shape.
constexpr std::size_t kPrefix = 1 + 1 + 2 + 77 + 2 + 32;
void has_the_shape(const Type& t, const std::vector<std::uint8_t>& frame) {
    CHECK(frame.size() > kPrefix);
    const std::uint8_t *at = frame.data() + kPrefix, *const end = frame.data() + frame.size();
    CHECK(!*walk(t.shape.c_str(), at, end) && at == end);
}

std::string wire(const Type& t) {
    return "{\"type\":" + json_text(t.text) + ",\"schema\":\"atto.type.v1." + sha256_hex(t.text.data(), t.text.size()) + "\",\"shape\":" + json_text(t.shape) + "}";
}
std::string actors_json(const Type& t) {
    return "{\"schema\":\"atto-tenant-vm-actors-v1\",\"library_sha256\":\"" + library + "\",\"actors\":[{\"name\":\"A\",\"init\":null,\"receives\":[{\"message\":" +
           wire(t) + ",\"reply\":" + wire(t) + "}]}],\"main\":" + wire(t) + "}";
}
bool any_enum(const Type& t) {
    if (t.kind == 'E') return true;
    for (const auto& part : t.parts) if (any_enum(part.second)) return true;
    return false;
}

using Bytes = std::vector<std::uint8_t>;
// A copy of the exact size, so that a sanitizer sees a read after its end.
std::string from_frame(const ActorTypes& types, std::uint32_t kind, const Bytes& frame) {
    const std::unique_ptr<std::uint8_t[]> exact(new std::uint8_t[frame.size()]);
    std::copy(frame.begin(), frame.end(), exact.get());
    return types.from_frame(kind, exact.get(), frame.size());
}

void values_come_back(Choices& in) {
    int names = 0;
    const Type t = make_type(in, 4, names);
    about = t.text;
    const ActorTypes types(actors_json(t), library); // a type that the compiler can write is never refused
    const std::string value = make_value(in, t);
    about += " " + value;
    const Bytes frame = types.to_frame(0, "", value);
    CHECK(from_frame(types, 0, frame) == value && from_frame(types, 1, frame) == value);
    has_the_shape(t, frame);
    const std::string message = types.message_from_frame(0, frame.data(), frame.size());
    CHECK(message.size() > value.size() + 1 && message.compare(message.size() - value.size() - 1, std::string::npos, value + "}") == 0);

    // The same frame, changed. It is refused, or it is a value again.
    Bytes other = frame;
    for (unsigned n = 1 + in.below(4); n; --n) {
        if (other.size() <= kPrefix) break;
        const std::size_t where = static_cast<std::size_t>(in.byte() << 8 | in.byte());
        const std::size_t at = in.below(16) ? kPrefix + where % (other.size() - kPrefix) : where; // mostly the value
        switch (in.below(6)) {
        case 0: other[at % other.size()] = static_cast<std::uint8_t>(in.byte()); break;
        case 1: other.insert(other.begin() + static_cast<std::ptrdiff_t>(at % (other.size() + 1)), static_cast<std::uint8_t>(in.byte())); break;
        case 2: ++other[at % other.size()]; break;
        case 3: --other[at % other.size()]; break;
        case 4: other.erase(other.begin() + static_cast<std::ptrdiff_t>(at % other.size())); break;
        default: other.resize(at % (other.size() + 1)); break;
        }
    }
    std::string changed;
    try {
        changed = from_frame(types, 0, other);
    } catch (const ValueRefused&) {
        return;
    }
    has_the_shape(t, other);
    const Bytes again = types.to_frame(0, "", changed);
    CHECK(from_frame(types, 0, again) == changed);
    CHECK(again == other || any_enum(t)); // the fields of other cases are not in the JSON, and come back as zeros
}

// JSON that nobody checked, as a value and as the file itself.
void any_json(Choices& in) {
    int names = 0;
    const Type t = make_type(in, 2, names);
    std::string text = in.below(4) ? make_value(in, t) : "";
    if (text.empty() || in.below(2)) text.insert(in.byte() % (text.size() + 1), make_text(in, in_json));
    if (text.size() > 1 && in.below(8) == 0) text.erase(in.byte() % text.size(), 1 + in.below(4));
    const std::string file = actors_json(t);
    about = t.text + " " + text;
    const ActorTypes types(file, library);
    try {
        const Bytes frame = types.to_frame(0, "", text);
        const std::string plain = from_frame(types, 0, frame);
        CHECK(types.to_frame(0, t.text, plain) == frame);
    } catch (const ValueRefused&) {
    }
    for (const std::string& one : {text, "\"" + text + "\"", text.substr(0, text.find_first_not_of("-0123456789"))}) {
        about = one;
        Json json;
        try {
            json = JsonReader(one).read();
        } catch (const ValueRefused&) {
            continue;
        }
        if (json.kind == Json::Text) CHECK(valid_utf8(json.text) && JsonReader(json_text(json.text)).read().text == json.text);
        if (json.kind == Json::Int && one != "-0") CHECK(one.find(std::to_string(json.number)) != std::string::npos);
    }
    std::string broken = file;
    for (unsigned n = 1 + in.below(3); n; --n) {
        const std::size_t at = static_cast<std::size_t>(in.byte() << 8 | in.byte()) % broken.size();
        if (in.below(3) == 0) broken.erase(at, 1 + in.below(30));
        else broken.replace(at, in.below(2), in.bytes(1 + in.below(20)));
        if (broken.empty()) break;
    }
    try {
        const ActorTypes other(broken, library);
        from_frame(other, 0, other.to_frame(0, "", "0"));
    } catch (const ValueRefused&) {
    }
}

// ---------------------------------------------------------------- HTTP

struct Answer {
    http::ResponseReader::State state = http::ResponseReader::State::More;
    int status = 0;
    http::Headers headers;
    std::string body;
};
template <class Next>
Answer read_answer(const std::string& text, bool head_only, std::size_t most, Next next) {
    using State = http::ResponseReader::State;
    http::ResponseReader reader(head_only, most);
    State state = State::More;
    for (std::size_t at = 0; at < text.size() && state == State::More;) {
        const std::size_t n = std::min(text.size() - at, next());
        const std::unique_ptr<char[]> exact(new char[n]);
        text.copy(exact.get(), n, at);
        state = reader.feed(exact.get(), n);
        at += n;
    }
    if (state == State::More) state = reader.end();
    CHECK(state != State::More);
    if (state != State::Done) return {state, 0, {}, {}};
    CHECK(reader.body.size() <= most && (!head_only || reader.body.empty()) && reader.status >= 200 && reader.status <= 999);
    return {state, reader.status, reader.headers, reader.body};
}
void an_answer_reads_the_same_in_any_pieces(Choices& in) {
    static const char* const parts[] = {
        "HTTP/1.1 200 OK\r\n", "HTTP/1.0 404 \r\n", "HTTP/1.1 100 Continue\r\n\r\n", "HTTP/1.1 204 No\r\n", "HTTP/1.1 304 x\r\n", "Content-Length: ", "content-length:",
        "Transfer-Encoding: chunked\r\n", "transfer-encoding: gzip, chunked\r\n", "Connection: close\r\n", "X-A: b\r\n", "\r\n", "\r\n\r\n", "\n", "\r", "0\r\n\r\n",
        "5\r\nhello\r\n", "a;x=y\r\n0123456789\r\n", "ffffffffffffffff\r\n", "0", "5", "10", "18446744073709551616", "-1", "+5", " ", "\t", ":", ",", "hello", "HTTP/1.1 ", "200"};
    const bool head_only = in.below(4) == 0;
    const std::size_t most = std::size_t{1} << in.below(12);
    std::string text = in.below(8) ? parts[in.below(5)] : "";
    for (unsigned n = in.below(24); n; --n) {
        const unsigned pick = in.byte();
        if (pick < 192) text += parts[pick % std::size(parts)];
        else text += in.bytes(1 + pick % 16);
    }
    about = text;
    const Answer whole = read_answer(text, head_only, most, [&] { return text.size(); });
    for (int round = 0; round < 2; ++round) {
        const Answer pieces = read_answer(text, head_only, most, [&]() -> std::size_t { return round ? 1 + in.below(7) : 1; });
        CHECK(pieces.state == whole.state && pieces.status == whole.status && pieces.headers == whole.headers && pieces.body == whole.body);
    }
}

void addresses_and_requests(Choices& in) {
    static const char* const starts[] = {"http://", "https://", "HTTP://", "", "ftp://", "http:/", "//"};
    static const char* const hosts[] = {"example.com", "a.b.example.com.", "127.0.0.1", "[::1]", "[::ffff:10.0.0.1]", "10.1.2.3", "localhost", "169.254.169.254",
                                        "[64:ff9b::a00:1]", "8.8.8.8", "0x7f.1", "1.1", "user@example.com", "[fe80::1%25en0]", "EXAMPLE.com", ""};
    static const char* const ends[] = {"", "/", ":80", ":443/", ":0", ":65536", "/a?b=c", "?q", "#f", ":", "/a b", "/\r\nX: y"};
    std::string text = std::string(starts[in.below(std::size(starts))]) + hosts[in.below(std::size(hosts))] + ends[in.below(std::size(ends))];
    for (unsigned n = in.below(3); n; --n) text.insert(in.byte() % (text.size() + 1), in.bytes(1 + in.below(3)));
    about = text;
    http::Url url;
    if (!http::parse_url(text, url)) return;
    for (const char c : url.host + url.target) CHECK(static_cast<std::uint8_t>(c) > ' ' && c != 127);
    http::Url again;
    CHECK(http::parse_url((url.tls ? "https://" : "http://") + url.authority() + url.target, again));
    CHECK(again.tls == url.tls && again.host == url.host && again.port == url.port && again.target == url.target && again.is_address == url.is_address && again.address == url.address);

    // "*" alone never reaches an address that is not public, and a deny wins.
    const std::vector<http::Ceiling> any = {{http::Scope("*"), http::Scope("")}};
    http::Address address;
    for (auto& b : address.bytes) b = static_cast<std::uint8_t>(in.byte());
    if (in.below(2)) std::fill(address.bytes.begin(), address.bytes.begin() + 10, std::uint8_t{0}), address.bytes[10] = address.bytes[11] = 0xFF;
    CHECK(!http::allowed_at(any, url, address) || http::is_public(address));
    if (url.is_address && !http::is_public(url.address)) CHECK(!http::allowed_at(any, url, url.address));
    const std::vector<http::Ceiling> both = {{http::Scope("*"), http::Scope(url.is_address ? url.authority() : url.host)}};
    CHECK(!http::allowed(both, url) || !http::allowed_at(both, url, address));
    try {
        const http::Scope scope(in.bytes(in.below(40)));
        static_cast<void>(scope.names(url) || scope.names_address(address, url.port));
    } catch (const ValueRefused&) {
    }

    // No text of the guest may add a line to the request.
    static const char* const methods[] = {"GET", "POST", "HEAD", "DELETE", "get", "PUT"};
    static const char* const names[] = {"X-Name", "Accept-Encoding", "Host", "hOST", "Content-Length", "transfer-encoding", "Connection", "TE", "Proxy-Authorization", "", "A b"};
    static const std::vector<std::string> in_headers = {" ", "\t", "\u00e9", "a", "b", "c", "\r", "\n", "\r\n", "\r\nHost: x", ":", std::string(1, '\0')};
    http::Headers headers;
    for (unsigned n = in.below(3); n; --n) {
        std::string name = in.below(4) ? names[in.below(2) ? 0 : in.below(std::size(names))] : make_text(in, in_headers);
        headers.emplace_back(std::move(name), make_text(in, in_headers));
    }
    const std::string body = in.bytes(in.below(30)), method = in.below(4) ? methods[in.below(std::size(methods))] : in.bytes(in.below(8));
    const std::string request = http::request_text(method, url, headers, body);
    if (request.empty()) return;
    about = request;
    const std::size_t end = request.find("\r\n\r\n");
    CHECK(end != std::string::npos && request.substr(end + 4) == body);
    std::size_t lines = 0;
    for (std::size_t i = 0; i < end + 2; ++i) {
        if (request[i] == '\n') { CHECK(i && request[i - 1] == '\r'); ++lines; }
        if (request[i] == '\r') CHECK(request[i + 1] == '\n');
        CHECK(request[i] != '\0');
    }
    const std::size_t own = lines - 1 - headers.size(); // after the first line: Host, Connection and so on
    CHECK(lines > headers.size() + 1 && own <= 5);
    std::string lower = request.substr(0, end + 2);
    for (char& c : lower) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    const auto count = [&](const std::string& name) {
        std::size_t n = 0;
        for (std::size_t at = 0; (at = lower.find("\r\n" + name, at)) != std::string::npos; ++at) ++n;
        return n;
    };
    CHECK(count("host:") == 1 && count("connection:") == 1 && count("content-length:") <= 1 && count("transfer-encoding:") == 0 && count("te:") == 0 && count("proxy-") == 0);
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    Choices in(data, size);
    switch (in.below(5)) {
    case 0: case 1: values_come_back(in); break;
    case 2: any_json(in); break;
    case 3: an_answer_reads_the_same_in_any_pieces(in); break;
    default: addresses_and_requests(in); break;
    }
    return 0;
}

#ifndef TENANT_VM_LIBFUZZER
int main(int argc, char** argv) {
    char* end = nullptr;
    const unsigned long long inputs = argc > 1 ? std::strtoull(argv[1], &end, 10) : 20000;
    if (end && *end) {
        std::ifstream file(argv[1], std::ios::binary);
        if (!file) { std::perror(argv[1]); return 2; }
        const std::string text{std::istreambuf_iterator<char>(file), {}};
        return LLVMFuzzerTestOneInput(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    }
    std::mt19937_64 random(argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1);
    std::vector<std::uint8_t> input;
    for (unsigned long long i = 0; i < inputs; ++i) {
        input.resize(random() % (random() % 8 ? 200 : 2000));
        for (auto& b : input) b = static_cast<std::uint8_t>(random() % 4 ? random() : random() % 24);
        LLVMFuzzerTestOneInput(input.data(), input.size());
    }
    std::printf("[ PASS ] %llu inputs\n", inputs);
}
#endif
