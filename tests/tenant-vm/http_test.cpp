// What a tenant can reach through the HTTP service, through the C API.
//   tenant_vm_http_test LOWERED_FOLDER
// fetcher.atto: an actor Fetcher passes each call on to the service, and the answer to an actor whose work this test does.
// pages.atto: an actor Browser awaits `http.get` of std.http, and reports to a Log whose work this test does.
// The server here does to its callers what a hostile one would.
#include "typed_host.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef TENANT_VM_HAVE_TLS
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif

namespace {
enum { HTTP, REPORT, FETCHER };
using Clock = std::chrono::steady_clock;

const std::string kOk = "HTTP/1.1 200 OK\r\n";
std::string sized(const std::string& body) { return kOk + "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body; }

// The body that /seen got last.
std::mutex seen_mutex;
std::string seen;

// What to send for a path. It ends the connection afterwards.
std::string answer_to(const std::string& path, const std::string& request) {
    if (path == "/hello") return sized("hello");
    if (path == "/echo") return sized(request);
    if (path == "/seen") {
        std::lock_guard<std::mutex> lock(seen_mutex);
        seen = (request.find("X-Relay: atto\r\n") == std::string::npos ? "no header " : "") + request.substr(request.find("\r\n\r\n") + 4);
        return sized("");
    }
    if (path.compare(0, 6, "/seen?") == 0) {
        std::lock_guard<std::mutex> lock(seen_mutex);
        seen = path.substr(6);
        return sized("");
    }
    if (path == "/chunked") return kOk + "Transfer-Encoding: chunked\r\n\r\n3\r\none\r\n4\r\n two\r\n0\r\n\r\n";
    if (path == "/to-the-end") return kOk + "\r\nall of it";
    if (path == "/missing") return "HTTP/1.1 404 Not Found\r\nContent-Length: 2\r\n\r\nno";
    if (path == "/moved") return "HTTP/1.1 302 Found\r\nLocation: http://169.254.169.254/\r\nContent-Length: 0\r\n\r\n";
    if (path == "/a/old") return "HTTP/1.1 301 Moved\r\nLocation: ../b/./older?q=1#there\r\nContent-Length: 0\r\n\r\n";
    if (path == "/b/older?q=1") return "HTTP/1.1 307 Moved\r\nLocation: /hello\r\nContent-Length: 0\r\n\r\n";
    if (path == "/loop") return "HTTP/1.1 302 Found\r\nLocation: loop\r\nContent-Length: 0\r\n\r\n";
    if (path == "/to-a-file") return "HTTP/1.1 302 Found\r\nLocation: file:///etc/passwd\r\nContent-Length: 0\r\n\r\n";
    if (path == "/tea") return kOk + "X-Tea: green\r\nContent-Length: 0\r\nx-tea: black\r\n\r\n";
    if (path == "/head") return kOk + "Content-Length: 5000\r\n\r\n";
    if (path == "/latin1") return sized("\xfc");
    if (path == "/latin1-header") return kOk + "A: \xfc\r\nContent-Length: 0\r\n\r\n";
    if (path == "/cut") return kOk + "Content-Length: 50\r\n\r\nonly this";
    if (path == "/garbage") return "SSH-2.0-OpenSSH_9.9\r\n";
    if (path == "/two-lengths") return kOk + "Content-Length: 1\r\nContent-Length: 2\r\n\r\nab";
    if (path == "/long") return sized(std::string(100'000, 'x')); // longer than a message may be
    if (path == "/huge") return sized(std::string(3 << 20, 'x')); // longer than the service reads
    if (path.compare(0, 4, "/id/") == 0) return sized("this is " + path.substr(4));
    return "";
}

struct Server {
    int listener = -1, port = 0;
    std::atomic<int> connections{0}, now{0};
    std::atomic<bool> closing{false};
    std::thread thread;
#ifdef TENANT_VM_HAVE_TLS
    SSL_CTX* tls = nullptr;
#endif

    Server() {
        listener = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof address;
        CHECK(listener >= 0 && bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0 && listen(listener, 128) == 0 &&
              getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0);
        port = ntohs(address.sin_port);
    }
    void start() {
        thread = std::thread([this] {
            while (!closing) {
                pollfd wait{listener, POLLIN, 0};
                if (poll(&wait, 1, 50) != 1) continue;
                const int fd = accept(listener, nullptr, nullptr);
                if (fd < 0) continue;
                ++connections;
                ++now;
                std::thread([this, fd] {
#ifdef SO_NOSIGPIPE
                    const int one = 1;
                    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
                    sigset_t pipe; // only here. The service has to see to its own.
                    sigemptyset(&pipe);
                    sigaddset(&pipe, SIGPIPE);
                    pthread_sigmask(SIG_BLOCK, &pipe, nullptr);
                    talk(fd);
                    close(fd);
                    --now;
                }).detach();
            }
        });
    }
    ~Server() {
        closing = true;
        thread.join();
        while (now) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        close(listener);
    }
    std::string at(const std::string& path) const { return "http://127.0.0.1:" + std::to_string(port) + path; }

    void talk(int fd) {
        using Read = std::function<long(char*, std::size_t)>;
        using Write = std::function<long(const char*, std::size_t)>;
        const auto serve = [&](const Read& read, const Write& write) {
            std::string request;
            char bytes[4096];
            for (;;) {
                const std::size_t end = request.find("\r\n\r\n"), length = request.find("Content-Length: ");
                if (end != std::string::npos &&
                    request.size() >= end + 4 + (length < end ? std::strtoul(request.c_str() + length + 16, nullptr, 10) : 0)) break;
                const long got = read(bytes, sizeof bytes);
                if (got <= 0) return false;
                request.append(bytes, static_cast<std::size_t>(got));
                if (request.front() == 0x16) return false; // TLS, at a server without it
                if (request.compare(0, 13, "POST /refused") == 0) { // without reading the rest
                    const std::string no = "HTTP/1.1 413 Too Large\r\nContent-Length: 0\r\n\r\n";
                    write(no.data(), no.size());
                    shutdown(fd, SHUT_WR);
                    while (read(bytes, sizeof bytes) > 0) {}
                    return false;
                }
            }
            const std::size_t space = request.find(' ') + 1;
            const std::string path = request.substr(space, request.find(' ', space) - space);
            if (path == "/never" || path == "/drip") {
                for (const auto until = Clock::now() + std::chrono::seconds(20); !closing && Clock::now() < until;) {
                    pollfd gone{fd, POLLIN, 0};
                    if (poll(&gone, 1, 20) == 1) break; // the caller has hung up
                    if (path == "/drip" && write("x", 1) != 1) break;
                }
                return false;
            }
            const std::string answer = answer_to(path, request);
            for (std::size_t sent = 0; sent < answer.size();) {
                const long got = write(answer.data() + sent, answer.size() - sent);
                if (got <= 0) return false;
                sent += static_cast<std::size_t>(got);
            }
            return path != "/to-the-end-cut";
        };
#ifdef TENANT_VM_HAVE_TLS
        if (tls) {
            SSL* const ssl = SSL_new(tls);
            SSL_set_fd(ssl, fd);
            if (SSL_accept(ssl) == 1 &&
                serve([&](char* to, std::size_t size) { return static_cast<long>(SSL_read(ssl, to, static_cast<int>(size))); },
                      [&](const char* from, std::size_t size) { return static_cast<long>(SSL_write(ssl, from, static_cast<int>(size))); }) &&
                !cut)
                SSL_shutdown(ssl);
            SSL_free(ssl);
            return;
        }
#endif
        serve([&](char* to, std::size_t size) { return static_cast<long>(recv(fd, to, size, 0)); },
              [&](const char* from, std::size_t size) { return static_cast<long>(send(fd, from, size, 0)); });
    }
    std::atomic<bool> cut{false}; // ends TLS connections without saying so
};

OresVmCHttpGrant grant(const char* allow, const char* deny = nullptr) { // the same from all six
    OresVmCHttpGrant out{};
    for (auto& ceiling : out.ceilings) ceiling = {allow, deny};
    return out;
}

struct Host : TypedHost {
    OresVmCHttp* http;
    explicit Host(const std::string& folder, const char* ca_file = nullptr) : TypedHost(folder) {
        char why[300];
        http = ores_vm_c_http_new(host, 2, ca_file, why, sizeof why);
        SAME(why, "");
        CHECK(http);
    }
    ~Host() { ores_vm_c_http_free(http); }
};

struct Tenant {
    Host& on;
    OresVmCServices* services = ores_vm_c_services_new();
    OresVmCVm* vm;
    OresVmCActor *report, *http, *fetcher;
    int asked = 0;

    Tenant(Host& host, const OresVmCHttpGrant& allowed) : on(host) {
        static std::atomic<int> number{0};
        std::int32_t status = -1;
        char why[300];
        vm = ores_vm_c_open_guest(on.host, ("tenant" + std::to_string(++number)).c_str(), on.guest, 5000, &status);
        CHECK(vm && services);
        report = ores_vm_c_spawn_service(on.host, vm, REPORT, services, 0, &status);
        http = ores_vm_c_http_open(on.http, vm, HTTP, on.types, &allowed, &status, why, sizeof why);
        SAME(why, "");
        fetcher = ores_vm_c_spawn(on.host, vm, FETCHER, &status);
        CHECK(report && http && fetcher);
        on.tell(fetcher, FETCHER, "init", "[{\"ActorRef\": 0}, {\"ActorRef\": 1}]", {http, report});
    }
    ~Tenant() {
        ores_vm_c_kill(on.host, vm);
        for (OresVmCActor* actor : {report, http, fetcher}) ores_vm_c_actor_free(actor);
        ores_vm_c_vm_free(vm);
        ores_vm_c_services_close(services);
        ores_vm_c_services_free(services);
    }
    void ask(const std::string& method, const std::string& url, const std::string& headers = "", const std::string& body = "") {
        on.tell(fetcher, FETCHER, "HttpCall", "{\"id\": " + std::to_string(++asked) + ", \"method\": \"" + method + "\", \"url\": \"" + url +
                                                  "\", \"headers\": [" + headers + "], \"body\": \"" + body + "\"}");
    }
    // "ID outcome"
    std::string next() {
        const std::string json = on.take(services, REPORT), before = "{\"type\":\"HttpAnswer\",\"value\":{\"id\":";
        SAME(json.substr(0, before.size()), before);
        const std::size_t comma = json.find(',', before.size());
        const std::string outcome = json.substr(comma + 11, json.size() - comma - 13);
        return json.substr(before.size(), comma - before.size()) + " " +
               (outcome.compare(0, 7, "{\"Err\":") == 0 ? outcome.substr(8, outcome.size() - 10) : outcome.substr(6, outcome.size() - 7));
    }
    std::string call(const std::string& method, const std::string& url, const std::string& headers = "", const std::string& body = "") {
        ask(method, url, headers, body);
        const std::string got = next(), number = std::to_string(asked) + " ";
        SAME(got.substr(0, number.size()), number);
        return got.substr(number.size());
    }
    std::string get(const std::string& url) { return call("GET", url); }
};

std::string reply(int status, const std::string& headers, const std::string& body) {
    return "{\"status\":" + std::to_string(status) + ",\"headers\":[" + headers + "],\"body\":\"" + body + "\"}";
}
std::string header(const std::string& name, const std::string& value) { return "{\"name\":\"" + name + "\",\"value\":\"" + value + "\"}"; }
std::string length(int n) { return header("content-length", std::to_string(n)); }

void calls_servers(Host& host, Server& server) {
    Tenant tenant(host, grant("127.0.0.1,localhost"));
    SAME(tenant.get(server.at("/hello")), reply(200, length(5), "hello"));
    SAME(tenant.get("http://LOCALHOST:" + std::to_string(server.port) + "/hello"), reply(200, length(5), "hello"));
    SAME(tenant.get(server.at("/chunked")), reply(200, header("transfer-encoding", "chunked"), "one two"));
    SAME(tenant.get(server.at("/to-the-end")), reply(200, "", "all of it"));
    SAME(tenant.get(server.at("/missing")), reply(404, length(2), "no"));
    SAME(tenant.call("HEAD", server.at("/head")), reply(200, length(5000), ""));
    SAME(tenant.get(server.at("/moved")), reply(302, header("location", "http://169.254.169.254/") + "," + length(0), ""));
    const std::string host_header = "Host: 127.0.0.1:" + std::to_string(server.port);
    const std::string sent = "POST /echo HTTP/1.1\\r\\n" + host_header + "\\r\\nConnection: close\\r\\nX-Key: a b\\r\\nAccept-Encoding: identity\\r\\n"
                             "Content-Length: 5\\r\\n\\r\\ngr\xc3\xbc\\n";
    SAME(tenant.call("POST", server.at("/echo"), header("X-Key", "a b"), "gr\xc3\xbc\\n"), reply(200, length(static_cast<int>(sent.size()) - 15), sent));
}

void survives_bad_servers(Host& host, Server& server) {
    OresVmCHttpGrant allowed = grant("127.0.0.1");
    allowed.timeout_ms = 300;
    Tenant tenant(host, allowed);
    for (const char* path : {"/cut", "/garbage", "/two-lengths", "/nothing"}) SAME(tenant.get(server.at(path)), "transport");
    SAME(tenant.get(server.at("/latin1")), "invalid_utf8");
    SAME(tenant.get(server.at("/latin1-header")), "invalid_utf8");
    SAME(tenant.get(server.at("/long")), "resource_limit");
    SAME(tenant.get(server.at("/huge")), "resource_limit");
    SAME(tenant.call("POST", server.at("/refused"), "", std::string(20'000, 'x')), reply(413, length(0), ""));
    for (const char* path : {"/never", "/drip"}) {
        const auto start = Clock::now();
        SAME(tenant.get(server.at(path)), "timeout");
        const auto took = Clock::now() - start;
        CHECK(took >= std::chrono::milliseconds(290) && took < std::chrono::seconds(3));
    }
    // A port where nobody listens.
    const int unused = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof address;
    CHECK(bind(unused, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0 && getsockname(unused, reinterpret_cast<sockaddr*>(&address), &size) == 0);
    close(unused);
    SAME(tenant.get("http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/"), "transport");
    SAME(tenant.get(server.at("/hello")), reply(200, length(5), "hello"));
}

void refuses_bad_calls(Host& host, Server& server) {
    Tenant tenant(host, grant("127.0.0.1"));
    const int before = server.connections;
    for (const char* url : {"", "127.0.0.1", "ftp://127.0.0.1/", "http://127.1/", "http://user@127.0.0.1/", "http://127.0.0.1/a b"})
        SAME(tenant.get(url), "invalid_request");
    for (const char* method : {"get", "CONNECT", "GET / HTTP/1.1\\r\\nX:"}) SAME(tenant.call(method, server.at("/hello")), "invalid_request");
    for (const auto& bad : {header("Host", "a.com"), header("Transfer-Encoding", "chunked"), header("a", "b\\r\\nc: d"), header("a\\r\\nb", "c"), header("", "")})
        SAME(tenant.call("GET", server.at("/hello"), bad), "invalid_request");
    CHECK(server.connections == before);
}

void reaches_what_every_ceiling_allows(Host& host, Server& server) {
    const int before = server.connections;
    // "*" and names are for public servers only.
    for (const char* allow : {"", "*", "a.com", "*,10.0.0.1", "127.0.0.2", "127.0.0.1:1"}) {
        Tenant tenant(host, grant(allow));
        SAME(tenant.get(server.at("/hello")), "permission_denied");
        SAME(tenant.get("http://localhost:" + std::to_string(server.port) + "/hello"), "permission_denied");
    }
    for (const char* deny : {"*", "127.0.0.1", "localhost"}) SAME(Tenant(host, grant("127.0.0.1", deny)).get(server.at("/hello")), "permission_denied");
    for (int i = 0; i < 6; ++i) {
        OresVmCHttpGrant allowed = grant("127.0.0.1");
        allowed.ceilings[i].allow = i % 2 ? "*" : nullptr;
        SAME(Tenant(host, allowed).get(server.at("/hello")), "permission_denied");
        allowed = grant("127.0.0.1");
        allowed.ceilings[i].deny = "127.0.0.1";
        SAME(Tenant(host, allowed).get(server.at("/hello")), "permission_denied");
    }
    // A name that stands for an address which is not public. This one comes from the hosts file, without a name server.
    int tried = 0;
    for (const char* name : {"broadcasthost", "ip6-localhost", "ip6-loopback"}) {
        addrinfo* found = nullptr;
        if (getaddrinfo(name, nullptr, nullptr, &found) != 0) continue;
        freeaddrinfo(found);
        ++tried;
        for (const std::string& allow : {std::string("*"), std::string(name), "*," + std::string(name)})
            SAME(Tenant(host, grant(allow.c_str())).get("http://" + std::string(name) + ":" + std::to_string(server.port) + "/hello"), "permission_denied");
    }
    if (!tried) std::puts("  NOT_EXECUTED: this machine's hosts file has no name for an address that is not public");
    CHECK(server.connections == before);
    SAME(Tenant(host, grant("no-such-name.invalid")).get("http://no-such-name.invalid/"), "not_resolved");
}

// relay.atto and relay_waits.atto, as the hosts in other languages use them: an actor Relayer gets one page and tells
// another server of it. The second one waits for both.
void relays(const std::string& guest, Server& server, bool waits) {
    const std::uint32_t web = waits ? 1 : 0, kind = 1 - web; // the kind for std.http comes after those of the program
    Host host(guest);
    std::int32_t status = -1;
    char why[300];
    OresVmCVm* const vm = ores_vm_c_open_guest(host.host, "relay", host.guest, 5000, &status);
    const OresVmCHttpGrant allowed = grant("127.0.0.1");
    OresVmCActor* const http = ores_vm_c_http_open(host.http, vm, web, host.types, &allowed, &status, why, sizeof why);
    OresVmCActor* const relayer = ores_vm_c_spawn(host.host, vm, kind, &status);
    CHECK(vm && http && relayer);
    if (!waits) host.tell(relayer, kind, "init", "[{\"ActorRef\": 0}]", {http});
    for (const auto& [from, want] : std::vector<std::pair<std::string, std::string>>{
             {server.at("/hello"), "200 hello"}, {server.at("/missing"), "404 no"}, {"http://10.0.0.1/", "permission_denied"}, {"x", "invalid_request"}}) {
        host.tell(relayer, kind, "Relay", "{\"source\": \"" + from + "\", \"to\": \"" + server.at("/seen") + "\"}");
        CHECK(ores_vm_c_wait_idle(host.host, vm, 5000) == ORES_VM_C_OK);
        std::lock_guard<std::mutex> lock(seen_mutex);
        std::string expected = want;
        if (waits && expected.find(' ') != std::string::npos) expected[expected.find(' ')] = '-'; // no address has a space
        SAME(seen, expected);
    }
    ores_vm_c_kill(host.host, vm);
    for (OresVmCActor* actor : {http, relayer}) ores_vm_c_actor_free(actor);
    ores_vm_c_vm_free(vm);
}

void grants_are_checked(Host& host) {
    std::int32_t status = -1;
    char why[300];
    OresVmCVm* const vm = ores_vm_c_open_guest(host.host, "checked", host.guest, 5000, &status);
    OresVmCHttpGrant bad = grant("a.com,");
    CHECK(!ores_vm_c_http_open(host.http, vm, HTTP, host.types, &bad, &status, why, sizeof why) && status == ORES_VM_C_INVALID_ARGUMENT);
    SAME(why, "\"\" is no host, address or *");
    const OresVmCHttpGrant good = grant("*");
    CHECK(!ores_vm_c_http_open(host.http, vm, REPORT, host.types, &good, &status, why, sizeof why));
    CHECK(std::strstr(why, "HttpCall"));
    ores_vm_c_kill(host.host, vm);
    ores_vm_c_vm_free(vm);
    CHECK(!ores_vm_c_http_new(host.host, 1, "/none.pem", why, sizeof why) && why[0]);
}

void has_few_calls_open(Host& host, Server& server) {
    OresVmCHttpGrant allowed = grant("127.0.0.1");
    allowed.max_open = 2;
    allowed.timeout_ms = 500;
    Tenant tenant(host, allowed), other(host, allowed);
    for (const char* path : {"/never", "/never", "/hello"}) tenant.ask("GET", server.at(path));
    SAME(tenant.next(), "3 resource_limit");
    SAME(other.get(server.at("/hello")), reply(200, length(5), "hello")); // another tenant does not wait
    CHECK((std::set<std::string>{tenant.next(), tenant.next()} == std::set<std::string>{"1 timeout", "2 timeout"}));
    tenant.asked = 3;
    SAME(tenant.get(server.at("/hello")), reply(200, length(5), "hello"));
}

void tenants_end_while_calls_are_open(Host& host, Server& server) {
    for (int round = 0; round < 20; ++round) {
        Tenant tenant(host, grant("127.0.0.1"));
        for (int i = 0; i < 4; ++i) tenant.ask("GET", server.at(i % 2 ? "/never" : "/hello"));
        if (round % 2) std::this_thread::sleep_for(std::chrono::milliseconds(round));
        const auto start = Clock::now();
        CHECK(ores_vm_c_kill(host.host, tenant.vm) == ORES_VM_C_OK);
        ores_vm_c_wait_closed(host.host, tenant.vm);
        CHECK(Clock::now() - start < std::chrono::seconds(3)); // the calls take 10
    }
}

void many_at_once(Host& host, Server& server) {
    std::vector<std::thread> threads;
    for (int t = 0; t < 16; ++t) {
        threads.emplace_back([&, t] {
            Tenant tenant(host, grant("127.0.0.1"));
            for (int i = 0; i < 10; ++i) {
                std::set<std::string> want, got;
                for (int k = 0; k < 4; ++k) {
                    const std::string id = std::to_string(t * 1000 + i * 10 + k);
                    tenant.ask("GET", server.at("/id/" + id));
                    want.insert(std::to_string(tenant.asked) + " " + reply(200, length(static_cast<int>(id.size()) + 8), "this is " + id));
                }
                for (int k = 0; k < 4; ++k) got.insert(tenant.next());
                CHECK(got == want);
            }
        });
    }
    for (auto& thread : threads) thread.join();
}

#ifdef TENANT_VM_HAVE_TLS
// A certificate that signs itself, for these names.
SSL_CTX* server_tls(const char* names, const std::string& file, long valid_for = 3600) {
    EVP_PKEY* const key = EVP_EC_gen("P-256");
    X509* const cert = X509_new();
    X509_set_version(cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert), -7200);
    X509_gmtime_adj(X509_getm_notAfter(cert), valid_for);
    X509_NAME* const name = X509_NAME_new();
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(names), -1, -1, 0);
    CHECK(X509_set_subject_name(cert, name) == 1 && X509_set_issuer_name(cert, name) == 1);
    X509_NAME_free(name);
    X509_set_pubkey(cert, key);
    X509_EXTENSION* const extension = X509V3_EXT_conf_nid(nullptr, nullptr, NID_subject_alt_name, names);
    CHECK(extension && X509_add_ext(cert, extension, -1) == 1 && X509_sign(cert, key, EVP_sha256()) > 0);
    FILE* const out = std::fopen(file.c_str(), "w");
    CHECK(out && PEM_write_X509(out, cert) == 1 && std::fclose(out) == 0);
    SSL_CTX* const context = SSL_CTX_new(TLS_server_method());
    CHECK(SSL_CTX_use_certificate(context, cert) == 1 && SSL_CTX_use_PrivateKey(context, key) == 1);
    X509_EXTENSION_free(extension);
    X509_free(cert);
    EVP_PKEY_free(key);
    return context;
}

void calls_servers_with_tls(const std::string& guest) {
    const std::string file = "http-test-" + std::to_string(getpid()) + ".pem", other = file + "2";
    struct Case { const char* names; long valid_for; const char *host, *want; };
    for (const Case& c : {Case{"DNS:localhost,IP:127.0.0.1", 3600, "localhost", "hello"}, Case{"DNS:localhost,IP:127.0.0.1", 3600, "127.0.0.1", "hello"},
                          Case{"DNS:localhost", 3600, "127.0.0.1", "tls"}, Case{"DNS:a.com,IP:127.0.0.1", 3600, "localhost", "tls"},
                          Case{"DNS:localhost,IP:127.0.0.1", -3600, "localhost", "tls"}}) {
        Server server;
        server.tls = server_tls(c.names, file, c.valid_for);
        server.start();
        const std::string base = "https://" + std::string(c.host) + ":" + std::to_string(server.port);
        {
            Host host(guest, file.c_str());
            Tenant tenant(host, grant("127.0.0.1,localhost"));
            SAME(tenant.get(base + "/hello"), std::string(c.want) == "hello" ? reply(200, length(5), "hello") : c.want);
            if (std::string(c.want) == "hello") {
                SAME(tenant.get(base + "/to-the-end"), reply(200, "", "all of it"));
                const std::string body(20'000, 'x');
                CHECK(tenant.call("POST", base + "/echo", "", body).find(body) != std::string::npos);
                server.cut = true;
                SAME(tenant.get(base + "/to-the-end"), "transport"); // someone on the way may have cut it short
                SAME(tenant.get(base + "/hello"), reply(200, length(5), "hello"));
                SAME(tenant.get("http://127.0.0.1:" + std::to_string(server.port) + "/hello"), "transport"); // it speaks TLS
            }
        }
        {
            Host host(guest); // knows nothing of this certificate
            SAME(Tenant(host, grant("127.0.0.1,localhost")).get(base + "/hello"), "tls");
            SSL_CTX_free(server_tls(c.names, other));
            Host third(guest, other.c_str());
            SAME(Tenant(third, grant("127.0.0.1,localhost")).get(base + "/hello"), "tls");
        }
        Server plain;
        plain.start();
        Host host(guest, file.c_str());
        SAME(Tenant(host, grant("127.0.0.1")).get("https://127.0.0.1:" + std::to_string(plain.port) + "/hello"), "tls");
        server.closing = true;
        while (server.now) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        SSL_CTX_free(server.tls);
    }
    unlink(file.c_str());
    unlink(other.c_str());
}
#endif

void ends_with_calls_open(const std::string& guest, Server& server) {
    auto host = std::make_unique<Host>(guest);
    Tenant tenant(*host, grant("127.0.0.1"));
    const int before = server.connections;
    for (int i = 0; i < 4; ++i) tenant.ask("GET", server.at("/never"));
    while (server.connections < before + 4) std::this_thread::sleep_for(std::chrono::milliseconds(1)); // all were taken
    const auto start = Clock::now();
    ores_vm_c_http_free(host->http);
    host->http = nullptr;
    CHECK(Clock::now() - start < std::chrono::seconds(3));
    CHECK(ores_vm_c_wait_idle(host->host, tenant.vm, 3000) == ORES_VM_C_OK);
}

// A tenant whose Browser awaits `http.get`, and a file after it.
struct Reader {
    enum { LOG, BROWSER, FILES, WEB };
    Host& on;
    OresVmCServices* services = ores_vm_c_services_new();
    OresVmCVm* vm;
    OresVmCActor *log, *browser, *files = nullptr, *web = nullptr;

    Reader(Host& host, const OresVmCHttpGrant* allowed, OresVmCFiles* with = nullptr, const char* root = nullptr) : on(host) {
        static int number = 0;
        std::int32_t status = -1;
        char why[300];
        vm = ores_vm_c_open_guest(on.host, ("reader" + std::to_string(++number)).c_str(), on.guest, 5000, &status);
        CHECK(vm && services);
        log = ores_vm_c_spawn_service(on.host, vm, LOG, services, 0, &status);
        browser = ores_vm_c_spawn(on.host, vm, BROWSER, &status);
        CHECK(log && browser);
        if (allowed) {
            web = ores_vm_c_http_open(on.http, vm, WEB, on.types, allowed, &status, why, sizeof why);
            SAME(why, "");
            CHECK(web);
        }
        if (with) {
            OresVmCFileGrant grant{root, {}, 0};
            for (auto& ceiling : grant.ceilings) ceiling = {"*", nullptr, nullptr, nullptr};
            files = ores_vm_c_files_open(with, vm, FILES, on.types, &grant, &status, why, sizeof why);
            SAME(why, "");
            CHECK(files);
        }
    }
    ~Reader() {
        ores_vm_c_kill(on.host, vm);
        for (OresVmCActor* actor : {log, browser, files, web}) ores_vm_c_actor_free(actor);
        ores_vm_c_vm_free(vm);
        ores_vm_c_services_close(services);
        ores_vm_c_services_free(services);
    }
    void ask(const std::string& what, const std::string& url) {
        on.tell(browser, BROWSER, "Ask", "{\"to\": {\"ActorRef\": 0}, \"what\": \"" + what + "\", \"url\": \"" + url + "\"}", {log});
    }
    std::string next() {
        const std::string json = on.take(services, LOG), before = "{\"type\":\"Line\",\"value\":{\"text\":\"";
        SAME(json.substr(0, before.size()), before);
        return json.substr(before.size(), json.size() - before.size() - 3);
    }
    // Without the number of the question.
    std::string told(const std::string& what, const std::string& url) {
        ask(what, url);
        const std::string got = next();
        return got.substr(got.find(' ') + 1);
    }
};

void awaits_pages(const std::string& guest, Server& server) {
    Host host(guest);
    OresVmCHttpGrant allowed = grant("127.0.0.1");
    allowed.timeout_ms = 1000;
    {
        Reader t(host, &allowed);
        SAME(t.told("page", server.at("/hello#part")), "200 ok " + server.at("/hello") + " hello");
        SAME(t.told("page", server.at("/missing")), "404 not ok " + server.at("/missing") + " no");
        SAME(t.told("page", server.at("/a/old")), "200 ok " + server.at("/hello") + " hello");
        SAME(t.told("headers", server.at("/tea")), "3 2,green,black 0");
        SAME(t.told("twice", server.at("/hello")), "hello then get " + server.at("/hello") + ": body_consumed");
        int before = server.connections;
        SAME(t.told("page", server.at("/loop")), "get " + server.at("/loop") + ": too_many_redirects (many)");
        CHECK(server.connections == before + 11);
        // The grant counts for each redirect, and no scheme but http and https is followed.
        before = server.connections;
        SAME(t.told("page", server.at("/moved")), "get http://169.254.169.254/: permission_denied");
        SAME(t.told("page", server.at("/to-a-file")), "get " + server.at("/to-a-file") + ": invalid_request");
        CHECK(server.connections == before + 2);
        SAME(t.told("function", server.at("/id/1")), "200 ok " + server.at("/id/1") + " this is 1 and 200 ok " + server.at("/id/12") + " this is 12");
        SAME(t.told("trap", "http://10.0.0.1/"), "no: get http://10.0.0.1/: permission_denied");
        SAME(t.told("trap", "ftp://127.0.0.1/"), "no: get ftp://127.0.0.1/: invalid_request");
        SAME(t.told("trap", server.at("/latin1")), "no: get " + server.at("/latin1") + ": invalid_utf8");
        SAME(t.told("trap", server.at("/long")), "no: get " + server.at("/long") + ": resource_limit");
        SAME(t.told("trap", server.at("/garbage")), "no: get " + server.at("/garbage") + ": transport");
    }
    {
        OresVmCHttpGrant more = allowed; // one page never comes, and the others do not wait for it
        more.max_open = 5;
        Reader t(host, &more);
        t.ask("trap", server.at("/never"));
        for (int i = 0; i < 4; ++i) t.ask("page", server.at("/id/" + std::to_string(i)));
        std::set<std::string> got, want;
        for (int i = 0; i < 4; ++i) {
            const std::string url = server.at("/id/" + std::to_string(i));
            got.insert(t.next());
            want.insert(std::to_string(i + 2) + " 200 ok " + url + " this is " + std::to_string(i));
        }
        CHECK(got == want);
        SAME(t.next(), "1 no: get " + server.at("/never") + ": timeout");
    }
    SAME(Reader(host, nullptr).told("trap", server.at("/hello")), "no: get " + server.at("/hello") + ": permission_denied");
    for (int round = 0; round < 20; ++round) { // tenants end while they wait
        Reader t(host, &allowed);
        for (int i = 0; i < 3; ++i) t.ask("page", server.at(i ? "/hello" : "/never"));
        if (round % 2) std::this_thread::sleep_for(std::chrono::milliseconds(round));
    }
    char here[4096], name[] = "http-test-XXXXXX"; // not in /tmp, which is a link on macOS
    CHECK(getcwd(here, sizeof here) && mkdtemp(name));
    const std::string root = std::string(here) + "/" + name, file = root + "/name";
    std::ofstream(file) << "saved ";
    OresVmCFiles* const files = ores_vm_c_files_new(host.host, 1);
    SAME(Reader(host, &allowed, files, root.c_str()).told("save", server.at("/hello")), "saved 200hello");
    SAME(Reader(host, &allowed, files, root.c_str()).told("kept", server.at("/hello")), "saved 200hello");
    ores_vm_c_files_free(files);
    CHECK(unlink(file.c_str()) == 0 && rmdir(root.c_str()) == 0);
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::string guest = std::string(argv[1]) + "/atto_typed_fetcher";
    Server server;
    server.start();
    const auto say = [](const char* name) {
        std::printf("%s\n", name);
        std::fflush(stdout);
    };
    {
        Host host(guest);
        say("calls_servers"), calls_servers(host, server);
        say("survives_bad_servers"), survives_bad_servers(host, server);
        say("refuses_bad_calls"), refuses_bad_calls(host, server);
        say("reaches_what_every_ceiling_allows"), reaches_what_every_ceiling_allows(host, server);
        say("grants_are_checked"), grants_are_checked(host);
        say("has_few_calls_open"), has_few_calls_open(host, server);
        say("tenants_end_while_calls_are_open"), tenants_end_while_calls_are_open(host, server);
        say("many_at_once"), many_at_once(host, server);
    }
    say("relays"), relays(std::string(argv[1]) + "/atto_typed_relay", server, false);
    say("relays that wait"), relays(std::string(argv[1]) + "/atto_typed_relay_waits", server, true);
    say("awaits_pages"), awaits_pages(std::string(argv[1]) + "/atto_typed_pages", server);
    say("ends_with_calls_open"), ends_with_calls_open(guest, server);
#ifdef TENANT_VM_HAVE_TLS
    CHECK(ores_vm_c_http_has_tls());
    say("calls_servers_with_tls"), calls_servers_with_tls(guest);
#else
    CHECK(!ores_vm_c_http_has_tls());
    say("NOT_EXECUTED: calls_servers_with_tls, this build has no TLS");
#endif
    std::puts("HTTP_TEST_PASS");
}
