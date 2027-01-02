// Which servers a tenant may call, and how hostile answers are read. No network.
#include "oreslang/runtime/TenantVmHttpPolicy.hpp"
#include "oreslang/runtime/TenantVmTypes.hpp"

#include <cstdio>
#include <cstdlib>
#include <random>

using namespace oreslang::runtime::vm;
using namespace oreslang::runtime::vm::http;

namespace {
#define CHECK(condition)                                                                \
    do {                                                                                \
        if (!(condition)) {                                                             \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            std::_Exit(1);                                                              \
        }                                                                               \
    } while (0)
void expect(bool ok, const std::string& what) {
    if (ok) return;
    std::fprintf(stderr, "  FAIL %.300s\n", what.c_str());
    std::_Exit(1);
}

Url url(const std::string& text) {
    Url out;
    expect(parse_url(text, out), text);
    return out;
}
Address address(const std::string& text) {
    Address out;
    expect(parse_address(text, out), text);
    return out;
}

void urls() {
    const Url a = url("HTTPS://Example.COM./a/../b?q=%20");
    CHECK(a.tls && a.host == "example.com" && a.port == 443 && a.target == "/a/../b?q=%20" && a.authority() == "example.com");
    CHECK(url("http://a.b:8080?x").target == "/?x" && url("http://a.b:8080?x").authority() == "a.b:8080");
    CHECK(url("http://a.b").target == "/" && url("http://a.b:80/").authority() == "a.b");
    CHECK(url("http://[::1]:81/").authority() == "[::1]:81" && url("http://[::1]/").is_address);
    CHECK(url("http://[::ffff:8.8.8.8]:81/").authority() == "[::ffff:8.8.8.8]:81");
    CHECK(url("http://127.0.0.1/").address == url("http://[::ffff:127.0.0.1]/").address);
    for (const char* bad : {"", "example.com", "ftp://a.b/", "file:///etc/passwd", "http://", "http:///x", "http://a b/", "http://a.b/ x", "http://a.b/\r\nX: 1",
                            "http://user@a.b/", "http://a.b@c.d/", "http://a.b#@c.d/", "http://a.b\\@c.d/", "http://a.b:0/", "http://a.b:65536/",
                            "http://a.b:/", "http://a.b:80:81/", "http://[::1/", "http://[::1]x/", "http://[a.b]/", "http://[127.0.0.1]/", "http://::1/",
                            "http://127.1/", "http://2130706433/", "http://0x7f000001/", "http://0x7f.1/", "http://127.0.0.01/", "http://1.2.3.4.5/",
                            "http://a..b/", "http://.a/", "http://-a.b/", "http://b\xc3\xbc.de/", "http://a%2eb/", "http://[fe80::1%25en0]/"}) {
        Url out;
        expect(!parse_url(bad, out), std::string("accepted ") + bad);
    }
    CHECK(!parse_url(std::string("http://a.b/\0c", 13), *std::make_unique<Url>()));
}

void addresses() {
    for (const char* text : {"1.1.1.1", "8.8.8.8", "172.15.0.1", "172.32.0.1", "100.63.0.1", "100.128.0.1", "223.255.255.255", "::ffff:8.8.8.8",
                             "2606:4700::1111", "2a00:1450::1", "2001:200::1", "2001:4860::8888"})
        expect(is_public(address(text)), std::string(text) + " is public");
    for (const char* text : {"0.0.0.0", "10.1.2.3", "100.64.0.1", "127.0.0.1", "127.255.0.1", "169.254.169.254", "172.16.0.1", "172.31.255.255", "192.0.0.1",
                             "192.0.2.1", "192.88.99.1", "192.168.0.1", "198.18.0.1", "198.19.255.255", "198.51.100.1", "203.0.113.1", "224.0.0.1",
                             "240.0.0.1", "255.255.255.255", "::", "::1", "::ffff:127.0.0.1", "::ffff:10.0.0.1", "::127.0.0.1", "64:ff9b::7f00:1",
                             "64:ff9b:1::1", "100::1", "2001::1", "2001:db8::1", "2002:7f00:1::1", "3fff::1", "fc00::1", "fd00:ec2::254", "fe80::1", "fec0::1", "ff02::1"})
        expect(!is_public(address(text)), std::string(text) + " is not public");
    CHECK(is_loopback(address("127.9.9.9")) && is_loopback(address("::1")) && is_loopback(address("::ffff:127.0.0.1")));
    CHECK(!is_loopback(address("128.0.0.1")) && !is_loopback(address("::")) && !is_loopback(address("::2")));
}

std::vector<Ceiling> ceilings(const std::string& allow, const std::string& deny = "") {
    return std::vector<Ceiling>(6, Ceiling{Scope(allow), Scope(deny)});
}

void scopes() {
    struct Case { const char *allow, *deny, *url; bool want; };
    for (const Case& c : std::vector<Case>{
             {"", "", "http://a.com/", false}, {"*", "", "http://a.com/", true}, {"*", "*", "http://a.com/", false},
             {"a.com", "", "http://A.com./", true}, {"A.com", "", "http://a.com:81/", true}, {"a.com:80", "", "http://a.com:81/", false},
             {"a.com:443", "", "https://a.com/", true}, {"a.com", "", "http://b.a.com/", false}, {"a.com", "", "http://xa.com/", false},
             {"*.a.com", "", "http://b.a.com/", true}, {"*.a.com", "", "http://c.b.a.com/", true}, {"*.a.com", "", "http://a.com/", false},
             {"*.a.com", "", "http://xa.com/", false}, {"*.a.com:443", "", "http://b.a.com/", false}, {"b.com,a.com", "", "http://a.com/", true},
             {"*", "a.com", "http://a.com/", false}, {"*", "a.com:443", "http://a.com/", true}, {"*", "*.a.com", "http://b.a.com/", false},
             {"1.1.1.1", "", "http://1.1.1.1/", true}, {"1.1.1.1", "", "http://[::ffff:1.1.1.1]/", true}, {"2606::1", "", "http://[2606:0::1]/", true},
             {"[2606::1]:80", "", "http://[2606::1]:81/", false}, {"*", "1.1.1.1", "http://1.1.1.1/", false}, {"*", "localhost", "http://[::1]/", false}})
        expect(allowed(ceilings(c.allow, c.deny), url(c.url)) == c.want, std::string(c.allow) + " -" + c.deny + " " + c.url);

    // A name that stands for an address of this machine or a private network.
    const Url a = url("http://a.com/"), here = url("http://localhost/");
    CHECK(allowed_at(ceilings("*"), a, address("1.1.1.1")) && allowed_at(ceilings("a.com"), a, address("2606::1")));
    for (const char* inside : {"127.0.0.1", "::1", "10.0.0.1", "169.254.169.254", "fd00::1"}) {
        CHECK(!allowed_at(ceilings("*"), a, address(inside)) && !allowed_at(ceilings("*,a.com,*.com"), a, address(inside)));
        CHECK(allowed_at(ceilings(std::string("a.com,") + inside), a, address(inside)));
        const std::string bracketed = address(inside).is_v4() ? inside : "[" + std::string(inside) + "]";
        CHECK(!allowed_at(ceilings("a.com," + bracketed + ":81"), a, address(inside)) && allowed_at(ceilings("a.com," + bracketed + ":80"), a, address(inside)));
        CHECK(!allowed_at(ceilings(inside), a, address(inside))); // the name is not allowed
    }
    CHECK(allowed_at(ceilings("localhost"), here, address("127.0.0.1")) && allowed_at(ceilings("localhost:80"), here, address("::1")));
    CHECK(!allowed_at(ceilings("localhost"), here, address("10.0.0.1")) && !allowed_at(ceilings("localhost:81,*"), here, address("::1")));
    CHECK(!allowed_at(ceilings("*", "1.1.1.1"), a, address("1.1.1.1")) && !allowed_at(ceilings("a.com,localhost", "127.0.0.1"), a, address("127.0.0.1")));
    for (std::size_t i = 0; i < 6; ++i) { // each ceiling counts
        for (const char* narrow : {"", "b.com", "*"}) {
            auto one = ceilings("a.com,localhost");
            one[i].allow = Scope(narrow);
            CHECK(!allowed_at(one, a, address("127.0.0.1")));
        }
        auto one = ceilings("*");
        one[i].deny = Scope("a.com");
        CHECK(!allowed(one, a));
    }
    CHECK(!allowed({}, a));
    for (const char* bad : {",", "a.com,", ",a.com", "a b", "*a.com", "*.", "*.*.com", "a.com:", "a.com:0", "http://a.com", "a.com/x", "*.1.1.1.1", "[::1", "::g", "127.1", "*:80"}) {
        try {
            Scope scope(bad);
            expect(false, std::string("accepted the scope ") + bad);
        } catch (const ValueRefused&) {
        }
    }
}

void requests() {
    const Url a = url("http://a.com:81/x?y");
    const std::string head = " /x?y HTTP/1.1\r\nHost: a.com:81\r\nConnection: close\r\n", plain = "Accept-Encoding: identity\r\n";
    CHECK(request_text("GET", a, {}, "") == "GET" + head + plain + "\r\n");
    CHECK(request_text("POST", a, {{"X-A", " b "}}, "hey") == "POST" + head + "X-A: b\r\n" + plain + "Content-Length: 3\r\n\r\nhey");
    CHECK(request_text("PUT", a, {{"accept-encoding", "gzip"}}, "") == "PUT" + head + "accept-encoding: gzip\r\nContent-Length: 0\r\n\r\n");
    for (const char* method : {"", "get", "CONNECT", "TRACE", "GET /", "GET\r\n"}) CHECK(request_text(method, a, {}, "").empty());
    const Headers bad = {{"", "x"}, {"a b", "x"}, {"a:", "x"}, {"a", "x\r\nb: c"}, {"a", "x\ny"}, {"a\r\n", "x"}, {"a", std::string(1, '\0')}, {"b\xc3\xbc", "x"},
                         {"Host", "x"}, {"CONNECTION", "x"}, {"content-length", "1"}, {"Transfer-Encoding", "chunked"}, {"TE", "x"}, {"Trailer", "x"},
                         {"Upgrade", "x"}, {"Keep-Alive", "x"}, {"Expect", "x"}, {"Proxy-Authorization", "x"}, {"a", std::string(40000, 'x')}};
    for (const auto& header : bad) expect(request_text("GET", a, {header}, "").empty(), "accepted the header " + header.first);
    CHECK(request_text("GET", a, Headers(129, {"a", "b"}), "").empty());
}

using State = ResponseReader::State;
struct Read {
    State state;
    int status;
    std::string body;
    std::size_t headers;
    bool operator==(const Read& o) const { return state == o.state && (state != State::Done || (status == o.status && body == o.body && headers == o.headers)); }
};
// In pieces of `size`, and then the connection ends.
Read read(const std::string& text, std::size_t size, bool head_only = false, std::size_t max = 1000) {
    ResponseReader reader(head_only, max);
    State state = State::More;
    for (std::size_t at = 0; at < text.size() && state == State::More; at += size) state = reader.feed(text.data() + at, std::min(size, text.size() - at));
    if (state == State::More) state = reader.end();
    return {state, reader.status, reader.body, reader.headers.size()};
}

void answers() {
    const std::string ok = "HTTP/1.1 200 OK\r\n", chunked = ok + "Transfer-Encoding: chunked\r\n\r\n";
    struct Case { std::string text; State state; int status; std::string body; };
    const std::vector<Case> cases = {
        {ok + "Content-Length: 5\r\n\r\nhello", State::Done, 200, "hello"},
        {ok + "Content-Length: 5\r\n\r\nhello, and more", State::Done, 200, "hello"},
        {ok + "content-length:0\r\n\r\n", State::Done, 200, ""},
        {ok + "\r\nall of it", State::Done, 200, "all of it"},
        {"HTTP/1.0 404\r\n\r\n", State::Done, 404, ""},
        {"HTTP/1.1 204 No\r\nContent-Length: 5\r\n\r\nhello", State::Done, 204, ""},
        {"HTTP/1.1 100 Go on\r\n\r\nHTTP/1.1 103 Early\r\nA: b\r\n\r\n" + ok + "Content-Length: 2\r\n\r\nhi", State::Done, 200, "hi"},
        {chunked + "5\r\nhello\r\n1;a=b\r\n,\r\n00A\r\n0123456789\r\n0\r\nX: y\r\n\r\n", State::Done, 200, "hello,0123456789"},
        {chunked + "0\r\n\r\n", State::Done, 200, ""},
        {ok + "Content-Length: 1000\r\n\r\n" + std::string(1000, 'x'), State::Done, 200, std::string(1000, 'x')},
        // Cut short, or not what it says.
        {"", State::Bad, 0, ""}, {ok, State::Bad, 0, ""}, {ok + "Content-Length: 6\r\n\r\nhello", State::Bad, 0, ""},
        {chunked + "5\r\nhello\r\n", State::Bad, 0, ""}, {chunked + "5\r\nhello\r\n0\r\n", State::Bad, 0, ""}, {chunked + "5\r\nhelloXX", State::Bad, 0, ""},
        {chunked + "g\r\n", State::Bad, 0, ""}, {chunked + "\r\n", State::Bad, 0, ""}, {chunked + "-1\r\n", State::Bad, 0, ""}, {chunked + "0x1\r\na\r\n", State::Bad, 0, ""},
        {chunked + "100000000\r\n", State::Bad, 0, ""}, {chunked + std::string(300, '0'), State::Bad, 0, ""},
        {ok + "Content-Length: 5\r\nContent-Length: 5\r\n\r\nhello", State::Bad, 0, ""}, {ok + "Content-Length: +5\r\n\r\nhello", State::Bad, 0, ""},
        {ok + "Content-Length: 5, 5\r\n\r\nhello", State::Bad, 0, ""}, {ok + "Content-Length: 99999999999999999999\r\n\r\n", State::Bad, 0, ""},
        {ok + "Content-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", State::Bad, 0, ""}, {ok + "Transfer-Encoding: gzip, chunked\r\n\r\n", State::Bad, 0, ""},
        {ok + "a\r\n\r\n", State::Bad, 0, ""}, {ok + "a : b\r\n\r\n", State::Bad, 0, ""}, {ok + "a: b\r\n folded\r\n\r\n", State::Bad, 0, ""},
        {ok + "a: b\nc: d\r\n\r\n", State::Bad, 0, ""}, {"HTTP/2 200\r\n\r\n", State::Bad, 0, ""}, {"HTTP/1.1 20\r\n\r\n", State::Bad, 0, ""},
        {"HTTP/1.1 2000\r\n\r\n", State::Bad, 0, ""}, {"HTTP/1.1 099\r\n\r\n", State::Bad, 0, ""}, {"HTTP/1.1 600\r\n\r\n", State::Bad, 0, ""},
        {"HTTP/1.1 101 Switch\r\n\r\n", State::Bad, 0, ""}, {"<html>\r\n\r\n", State::Bad, 0, ""},
        // Too much.
        {ok + "Content-Length: 1001\r\n\r\n", State::TooLarge, 0, ""}, {ok + "Content-Length: 18446744073709551615\r\n\r\n", State::TooLarge, 0, ""},
        {ok + "\r\n" + std::string(1001, 'x'), State::TooLarge, 0, ""}, {chunked + "3e9\r\n" + std::string(1001, 'x'), State::TooLarge, 0, ""},
        {chunked + "1f4\r\n" + std::string(500, 'x') + "\r\n1f5\r\n" + std::string(501, 'x') + "\r\n0\r\n\r\n", State::TooLarge, 0, ""},
        {ok + "a: " + std::string(40000, 'x') + "\r\n\r\n", State::TooLarge, 0, ""}, {std::string(40000, 'x'), State::TooLarge, 0, ""},
        {chunked + "0\r\na: " + std::string(40000, 'x') + "\r\n\r\n", State::TooLarge, 0, ""},
    };
    for (const Case& c : cases) {
        for (std::size_t size = 1; size <= 64; size += size < 8 ? 1 : 7) {
            const Read got = read(c.text, size);
            expect(got.state == c.state && (c.state != State::Done || (got.status == c.status && got.body == c.body)),
                   "in pieces of " + std::to_string(size) + ", state " + std::to_string(static_cast<int>(got.state)) + ": " + c.text);
        }
        expect(read(c.text, 1 << 20) == read(c.text, 1), "at once: " + c.text);
    }
    CHECK(read(ok + "Content-Length: 5000\r\n\r\n", 7, true) == (Read{State::Done, 200, "", 1}));

    std::string many;
    for (int i = 0; i < 9; ++i) many += "HTTP/1.1 100 Go on\r\n\r\n";
    CHECK(read(many + ok + "\r\n", 9).state == State::Bad);

    // Damaged answers are read the same way however they come in, and never become longer than they may be.
    std::mt19937 random(1);
    const std::string letters = "\r\n\r\n 0123456789abcdef:;,xX-\xff";
    for (int round = 0; round < 60000; ++round) {
        std::string text = cases[random() % 10].text;
        for (unsigned changes = random() % 4 + 1; changes; --changes) {
            const std::size_t at = random() % (text.size() + 1);
            const char c = letters[random() % letters.size()];
            switch (random() % 3) {
            case 0: text.insert(at, 1, c); break;
            case 1: text.erase(at, random() % 3); break;
            default: if (at < text.size()) text[at] = c;
            }
        }
        const Read whole = read(text, text.size() + 1), split = read(text, random() % 9 + 1);
        expect(whole.body.size() <= 1000, "too long: " + text);
        expect(whole == split || (whole.state != State::Done && split.state != State::Done), "read in two ways: " + text);
    }
}
} // namespace

int main() {
    urls();
    addresses();
    scopes();
    requests();
    answers();
    std::puts("HTTP_POLICY_TEST_PASS");
}
