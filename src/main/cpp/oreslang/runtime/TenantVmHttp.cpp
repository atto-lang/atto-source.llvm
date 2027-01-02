#include "oreslang/runtime/TenantVmHttp.hpp"
#include "oreslang/runtime/TenantVmHttpPolicy.hpp"
#include "oreslang/runtime/TenantVmJson.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <list>
#include <mutex>
#include <condition_variable>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#ifdef TENANT_VM_HAVE_TLS
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif

namespace oreslang::runtime::vm {
namespace {
using Clock = std::chrono::steady_clock;
using http::Address;
using http::ResponseReader;

struct Grant {
    std::uint32_t kind = 0;
    std::string names; // what comes before the names of HttpCall and HttpAnswer
    std::shared_ptr<const ActorTypes> types;
    std::vector<http::Ceiling> ceilings;
    std::uint32_t max_open = 0;
    std::chrono::milliseconds timeout{0};
    std::size_t max_body = 0;
    std::atomic<std::uint32_t> open{0};
    bool looking = false; // has one of the lookup threads. Guarded by the service's mutex.
};

struct Lookup {
    std::shared_ptr<Grant> grant;
    std::string host;
    std::atomic<bool> wanted{true}, done{false};
    std::vector<Address> found; // only once it is done
};

enum class Io { Done, Read, Write, Closed, Failed }; // Read and Write: wait until the socket is ready for it

#ifdef TENANT_VM_HAVE_TLS
struct Tls {
    struct Free { void operator()(SSL_CTX* c) const { SSL_CTX_free(c); } void operator()(SSL* s) const { SSL_free(s); } };
    std::unique_ptr<SSL_CTX, Free> context;

    explicit Tls(const std::string& ca_file) : context(SSL_CTX_new(TLS_client_method())) {
        if (!context) throw std::bad_alloc();
        SSL_CTX_set_min_proto_version(context.get(), TLS1_2_VERSION);
        SSL_CTX_set_verify(context.get(), SSL_VERIFY_PEER, nullptr);
        SSL_CTX_set_mode(context.get(), SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
        SSL_CTX_set_session_cache_mode(context.get(), SSL_SESS_CACHE_OFF); // tenants share no sessions
        const int ok = ca_file.empty() ? SSL_CTX_set_default_verify_paths(context.get())
                                       : SSL_CTX_load_verify_locations(context.get(), ca_file.c_str(), nullptr);
        ERR_clear_error();
        if (ok != 1) refuse("the certificates in " + (ca_file.empty() ? "the system" : ca_file) + " cannot be read");
    }

    struct Stream {
        std::unique_ptr<SSL, Free> ssl;
        Io result(int got) {
            const int error = SSL_get_error(ssl.get(), got);
            ERR_clear_error();
            return error == SSL_ERROR_WANT_READ ? Io::Read : error == SSL_ERROR_WANT_WRITE ? Io::Write
                   : error == SSL_ERROR_ZERO_RETURN ? Io::Closed : Io::Failed; // a cut connection is not the end of an answer
        }
        Io handshake() {
            const int got = SSL_connect(ssl.get());
            return got == 1 ? Io::Done : result(got);
        }
        Io read(char* to, std::size_t size, std::size_t& count) {
            const int got = SSL_read_ex(ssl.get(), to, size, &count);
            return got == 1 ? Io::Done : result(got);
        }
        Io write(const char* from, std::size_t size, std::size_t& count) {
            const int got = SSL_write_ex(ssl.get(), from, size, &count);
            return got == 1 ? Io::Done : result(got);
        }
    };
    bool start(Stream& out, int fd, const http::Url& url) {
        out.ssl.reset(SSL_new(context.get()));
        SSL* const ssl = out.ssl.get();
        const bool ok = ssl && SSL_set_fd(ssl, fd) == 1 &&
                        (url.is_address ? X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), url.host.c_str()) == 1
                                        : X509_VERIFY_PARAM_set1_host(SSL_get0_param(ssl), url.host.data(), url.host.size()) == 1 &&
                                              SSL_set_tlsext_host_name(ssl, url.host.c_str()) == 1);
        if (ok) SSL_set_hostflags(ssl, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        ERR_clear_error();
        return ok;
    }
};
#else
struct Tls {
    explicit Tls(const std::string& ca_file) { if (!ca_file.empty()) refuse("this library was built without TLS"); }
    struct Stream {
        Io handshake() { return Io::Failed; }
        Io read(char*, std::size_t, std::size_t&) { return Io::Failed; }
        Io write(const char*, std::size_t, std::size_t&) { return Io::Failed; }
    };
    bool start(Stream&, int, const http::Url&) { return false; }
};
#endif

struct Socket {
    int fd = -1;
    Socket() = default;
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ~Socket() { reset(); }
    void reset() {
        if (fd >= 0) ::close(fd);
        fd = -1;
    }
    // Whether the connection is made or under way.
    bool connect(const Address& to, std::uint16_t port) {
        reset();
        fd = ::socket(to.is_v4() ? AF_INET : AF_INET6, SOCK_STREAM, 0);
        if (fd < 0) return false;
        const int flags = ::fcntl(fd, F_GETFL), one = 1;
        if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 || ::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return false;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        int got = 0;
        if (to.is_v4()) {
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = htons(port);
            std::memcpy(&address.sin_addr, to.bytes.data() + 12, 4);
            got = ::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof address);
        } else {
            sockaddr_in6 address{};
            address.sin6_family = AF_INET6;
            address.sin6_port = htons(port);
            std::memcpy(&address.sin6_addr, to.bytes.data(), 16);
            got = ::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof address);
        }
        return got == 0 || errno == EINPROGRESS || errno == EINTR;
    }
    static Io failed() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? Io::Done : Io::Failed; }
    Io read(char* to, std::size_t size, std::size_t& count) {
        const ssize_t got = ::recv(fd, to, size, 0);
        if (got > 0) count = static_cast<std::size_t>(got);
        return got > 0 ? Io::Done : got == 0 ? Io::Closed : failed() == Io::Done ? Io::Read : Io::Failed;
    }
    Io write(const char* from, std::size_t size, std::size_t& count) {
        const ssize_t got = ::send(fd, from, size, 0); // SIGPIPE is blocked in this thread
        if (got >= 0) count = static_cast<std::size_t>(got);
        return got >= 0 ? Io::Done : failed() == Io::Done ? Io::Write : Io::Failed;
    }
};

struct Call {
    enum class Step { Lookup, Connect, Handshake, Send, Receive };
    ServiceMail mail;
    std::shared_ptr<Grant> grant;
    std::string id, out;
    http::Url url;
    Step step = Step::Lookup;
    std::shared_ptr<Lookup> lookup;
    std::vector<Address> addresses; // allowed ones that were not tried yet, the next one last
    Clock::time_point deadline, attempt; // of the whole call, and of this connection
    Socket socket;
    Tls::Stream tls;
    std::size_t sent = 0;
    ResponseReader reader;
    short wants = 0;

    Call(ServiceMail&& from, std::shared_ptr<Grant> by, bool head_only)
        : mail(std::move(from)), grant(std::move(by)), deadline(Clock::now() + grant->timeout), attempt(deadline),
          reader(head_only, grant->max_body) { ++grant->open; }
    Call(const Call&) = delete;
    Call& operator=(const Call&) = delete;
    ~Call() {
        if (lookup) lookup->wanted = false;
        leave();
    }
    // Before the answer, because whoever gets that may call again at once.
    void leave() {
        if (counted) --grant->open;
        counted = false;
    }
    bool counted = true;
};

Status send(ServiceMail& mail, const Grant& grant, const std::string& id, const std::string& outcome) {
    return mail.answer(grant.types->to_frame(mail.sender_kind, grant.names + "HttpAnswer", "{\"id\":" + id + ",\"outcome\":" + outcome + "}"));
}
void fail(ServiceMail& mail, const Grant& grant, const std::string& id, const char* why) {
    try {
        send(mail, grant, id, "{\"Err\":\"" + std::string(why) + "\"}");
    } catch (...) { // a sender that takes no HttpAnswer, or no memory. Nobody can be told.
    }
    mail.finish();
}
void fail(Call& call, const char* why) {
    call.leave();
    fail(call.mail, *call.grant, call.id, why);
}

void succeed(Call& call) {
    const ResponseReader& reply = call.reader;
    bool text = valid_utf8(reply.body);
    for (const auto& header : reply.headers) text = text && valid_utf8(header.second);
    if (!text) return fail(call, "invalid_utf8");
    std::string json = "{\"Ok\":{\"status\":" + std::to_string(reply.status) + ",\"headers\":[";
    for (const auto& header : reply.headers) {
        if (json.back() != '[') json += ',';
        json += "{\"name\":" + quoted(header.first) + ",\"value\":" + quoted(header.second) + "}";
    }
    call.leave();
    const Status status = send(call.mail, *call.grant, call.id, json + "],\"body\":" + quoted(reply.body) + "}}");
    if (status == Status::PayloadTooLarge || status == Status::Busy) return fail(call, "resource_limit");
    call.mail.finish();
}
} // namespace

struct TenantHttp::Impl {
    TenantVmHost& host;
    Tls tls;
    ServiceQueue queue;
    int wake[2] = {-1, -1};
    std::mutex mutex;
    std::condition_variable to_look_up;
    std::deque<std::shared_ptr<Lookup>> lookups;
    std::list<Call> arrived;
    bool closed = false;
    std::list<Call> calls; // only the loop's
    std::vector<std::thread> threads;

    Impl(TenantVmHost& h, std::uint32_t count, const std::string& ca_file) : host(h), tls(ca_file) {
        if (::pipe(wake) != 0) throw std::bad_alloc();
        for (const int end : wake) {
            ::fcntl(end, F_SETFD, FD_CLOEXEC);
            ::fcntl(end, F_SETFL, O_NONBLOCK);
        }
        try {
            threads.emplace_back([this] { take(); });
            threads.emplace_back([this] { loop(); });
            for (std::uint32_t i = 0; i < std::max(count, 1u); ++i) threads.emplace_back([this] { look_up(); });
        } catch (...) {
            stop();
            throw;
        }
    }
    ~Impl() { stop(); }
    void stop() {
        queue.close();
        {
            std::lock_guard<std::mutex> lock(mutex);
            closed = true;
        }
        to_look_up.notify_all();
        ring();
        for (auto& thread : threads) thread.join();
        for (const int end : wake) ::close(end);
    }
    void ring() {
        const char byte = 0;
        while (::write(wake[1], &byte, 1) < 0 && errno == EINTR) {} // a full pipe wakes as well
    }

    // ---- Requests ----
    void take() {
        ServiceMail mail;
        while (queue.take(mail)) {
            const auto grant = std::static_pointer_cast<Grant>(std::move(mail.context));
            std::string id;
            try {
                begin(mail, grant, id);
            } catch (...) { // a message of another type, or no memory
                if (!id.empty()) fail(mail, *grant, id, "resource_limit");
            }
            mail.finish();
        }
    }
    void begin(ServiceMail& mail, const std::shared_ptr<Grant>& grant, std::string& id) {
        const Json message = JsonReader(grant->types->message_from_frame(grant->kind, mail.payload.data(), mail.payload.size())).read();
        if (message.find("type")->text != grant->names + "HttpCall") return; // the kind may receive more, but not from here
        const Json& asked = *message.find("value");
        id = std::to_string(asked.find("id")->number);
        const std::string& method = asked.find("method")->text;
        http::Url url;
        if (!http::parse_url(asked.find("url")->text, url)) return fail(mail, *grant, id, "invalid_request");
        if (!http::allowed(grant->ceilings, url)) return fail(mail, *grant, id, "permission_denied");
        http::Headers headers;
        for (const Json& header : asked.find("headers")->items) headers.emplace_back(header.find("name")->text, header.find("value")->text);
        std::string out = http::request_text(method, url, headers, asked.find("body")->text);
        if (out.empty()) return fail(mail, *grant, id, "invalid_request");
        if (url.tls && !has_tls()) return fail(mail, *grant, id, "tls");
        if (grant->open >= grant->max_open) return fail(mail, *grant, id, "resource_limit");

        std::list<Call> one;
        mail.payload = {};
        Call& call = one.emplace_back(std::move(mail), grant, method == "HEAD");
        call.id = id;
        call.out = std::move(out);
        call.lookup = std::make_shared<Lookup>();
        call.lookup->grant = grant;
        call.lookup->host = url.host;
        if (url.is_address) {
            call.lookup->found = {url.address};
        } else if (url.host == "localhost") { // never what somebody's name server says
            call.lookup->found.resize(2);
            http::parse_address("127.0.0.1", call.lookup->found[0]);
            http::parse_address("::1", call.lookup->found[1]);
        }
        call.lookup->done = !call.lookup->found.empty();
        call.url = std::move(url);
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!call.lookup->done) lookups.push_back(call.lookup);
            arrived.splice(arrived.end(), one);
        }
        to_look_up.notify_one();
        ring();
    }

    // ---- Names ----
    void look_up() {
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            lookups.erase(std::remove_if(lookups.begin(), lookups.end(), [](const auto& l) { return !l->wanted; }), lookups.end());
            const auto next = std::find_if(lookups.begin(), lookups.end(), [](const auto& l) { return !l->grant->looking; });
            if (closed) return;
            if (next == lookups.end()) {
                to_look_up.wait(lock);
                continue;
            }
            const std::shared_ptr<Lookup> one = *next;
            lookups.erase(next);
            one->grant->looking = true;
            lock.unlock();
            addrinfo hints{}, *found = nullptr;
            hints.ai_family = AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            hints.ai_flags = AI_ADDRCONFIG;
            try {
                if (::getaddrinfo(one->host.c_str(), nullptr, &hints, &found) != 0) found = nullptr;
                for (const addrinfo* at = found; at && one->found.size() < 16; at = at->ai_next) {
                    Address address;
                    if (at->ai_family == AF_INET) {
                        address.bytes = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
                        std::memcpy(address.bytes.data() + 12, &reinterpret_cast<const sockaddr_in*>(at->ai_addr)->sin_addr, 4);
                    } else if (at->ai_family == AF_INET6) {
                        std::memcpy(address.bytes.data(), &reinterpret_cast<const sockaddr_in6*>(at->ai_addr)->sin6_addr, 16);
                    } else {
                        continue;
                    }
                    one->found.push_back(address);
                }
            } catch (...) { // no memory. What was found will do.
            }
            if (found) ::freeaddrinfo(found);
            one->done = true;
            ring();
            lock.lock();
            one->grant->looking = false;
            to_look_up.notify_one(); // perhaps one of this tenant waits
        }
    }

    // ---- Connections ----
    void loop() {
        sigset_t pipe;
        sigemptyset(&pipe);
        sigaddset(&pipe, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &pipe, nullptr); // TLS writes with write()
        std::vector<pollfd> waits;
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (closed) {
                    arrived.clear();
                    break;
                }
                calls.splice(calls.end(), arrived);
            }
            const Clock::time_point now = Clock::now();
            Clock::time_point first = now + std::chrono::hours(1);
            std::size_t at = 1;
            for (auto call = calls.begin(); call != calls.end();) {
                // New ones have no place in `waits` yet.
                const short ready = at < waits.size() ? waits[at].revents : 0;
                ++at;
                bool open = false;
                try {
                    open = go_on(*call, ready, now);
                } catch (...) {
                    fail(*call, "resource_limit");
                }
                if (open) {
                    first = std::min(first, std::min(call->deadline, call->attempt));
                    ++call;
                } else {
                    call = calls.erase(call);
                }
            }
            waits.clear();
            waits.push_back({wake[0], POLLIN, 0});
            for (const Call& call : calls) waits.push_back({call.socket.fd, call.wants, 0}); // poll skips a fd of -1
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(first - Clock::now()).count();
            ::poll(waits.data(), static_cast<nfds_t>(waits.size()), static_cast<int>(std::max<long long>(left, 0)));
            char bytes[256];
            while (::read(wake[0], bytes, sizeof bytes) > 0) {}
        }
        calls.clear();
    }

    // Whether the call is still under way.
    bool go_on(Call& call, short ready, Clock::time_point now) {
        const auto over = [&](const char* why) {
            fail(call, why);
            return false;
        };
        if (now >= call.deadline) return over("timeout");
        if (call.step == Call::Step::Lookup) {
            if (!call.lookup->done) return true;
            const auto& found = call.lookup->found;
            if (found.empty()) return over("not_resolved");
            for (auto address = found.rbegin(); address != found.rend(); ++address)
                if (http::allowed_at(call.grant->ceilings, call.url, *address)) call.addresses.push_back(*address);
            if (call.addresses.empty()) return over("permission_denied");
            return connect(call, now) || over("transport");
        }
        if (call.step == Call::Step::Connect) {
            if (!ready && now < call.attempt) return true;
            int error = 0;
            socklen_t length = sizeof error;
            if (!ready || ::getsockopt(call.socket.fd, SOL_SOCKET, SO_ERROR, &error, &length) != 0 || error)
                return connect(call, now) || over("transport");
            call.attempt = call.deadline;
            call.step = call.url.tls ? Call::Step::Handshake : Call::Step::Send;
            if (call.url.tls && !tls.start(call.tls, call.socket.fd, call.url)) return over("tls");
        } else if (!ready) {
            return true;
        }
        const auto wait_for = [&](Io io) {
            call.wants = io == Io::Read ? POLLIN : POLLOUT;
            return true;
        };
        if (call.step == Call::Step::Handshake) {
            const Io io = call.tls.handshake();
            if (io == Io::Read || io == Io::Write) return wait_for(io);
            if (io != Io::Done) return over("tls");
            call.step = Call::Step::Send;
        }
        while (call.step == Call::Step::Send) {
            std::size_t count = 0;
            const char* const from = call.out.data() + call.sent;
            const std::size_t left = call.out.size() - call.sent;
            const Io io = call.url.tls ? call.tls.write(from, left, count) : call.socket.write(from, left, count);
            if (io == Io::Read || io == Io::Write) return wait_for(io);
            call.sent += count;
            // A server may refuse a call before it has read all of it. Then there is an answer to read.
            if (io != Io::Done || call.sent == call.out.size()) call.step = Call::Step::Receive;
        }
        for (int round = 0; round < 16; ++round) { // then it is the others' turn
            char bytes[16384];
            std::size_t count = 0;
            const Io io = call.url.tls ? call.tls.read(bytes, sizeof bytes, count) : call.socket.read(bytes, sizeof bytes, count);
            if (io == Io::Read || io == Io::Write) return wait_for(io);
            if (io == Io::Failed) return over("transport");
            const auto state = io == Io::Closed ? call.reader.end() : call.reader.feed(bytes, count);
            if (state == ResponseReader::State::Done) {
                succeed(call);
                return false;
            }
            if (state != ResponseReader::State::More) return over(state == ResponseReader::State::TooLarge ? "resource_limit" : "transport");
        }
        call.wants = POLLIN | POLLOUT; // there may be more inside TLS, which poll cannot see
        return true;
    }

    // To the next address that is left. Each gets its share of the time.
    bool connect(Call& call, Clock::time_point now) {
        while (!call.addresses.empty()) {
            const auto share = (call.deadline - now) / static_cast<int>(call.addresses.size());
            const Address to = call.addresses.back();
            call.addresses.pop_back();
            if (!call.socket.connect(to, call.url.port)) continue;
            call.attempt = now + share;
            call.step = Call::Step::Connect;
            call.wants = POLLOUT;
            return true;
        }
        return false;
    }
};

bool TenantHttp::has_tls() noexcept {
#ifdef TENANT_VM_HAVE_TLS
    return true;
#else
    return false;
#endif
}

TenantHttp::TenantHttp(TenantVmHost& host, std::uint32_t lookups, const std::string& ca_file)
    : impl_(std::make_unique<Impl>(host, lookups, ca_file)) {}
TenantHttp::~TenantHttp() = default;

namespace {
// Refuses a kind that does not take a call with these fields and no others.
void check_kind(const ActorTypes& types, std::uint32_t kind, const std::string& names) {
    types.to_frame(kind, names + "HttpCall", "{\"id\":0,\"method\":\"\",\"url\":\"\",\"headers\":[{\"name\":\"\",\"value\":\"\"}],\"body\":\"\"}");
}
// The compiler's own kind for std.http takes `std.http.HttpCall`, and one that the guest declares `HttpCall`.
std::string names_of(const ActorTypes& types, std::uint32_t kind) {
    try {
        check_kind(types, kind, "std.http.");
        return "std.http.";
    } catch (const ValueRefused&) {
    }
    check_kind(types, kind, "");
    return "";
}
} // namespace

VmSpawnResult TenantHttp::open(const VmHandle& vm, std::uint32_t kind, std::shared_ptr<const ActorTypes> types, const HttpGrant& grant) {
    std::string names = names_of(*types, kind);
    if (!grant.max_open || !grant.timeout_ms) refuse("the grant allows no call at all");
    auto made = std::make_shared<Grant>();
    made->kind = kind;
    made->names = std::move(names);
    made->types = std::move(types);
    for (const HttpScopes& scopes : grant.ceilings) made->ceilings.push_back({http::Scope(scopes.allow), http::Scope(scopes.deny)});
    made->max_open = grant.max_open;
    made->timeout = std::chrono::milliseconds(grant.timeout_ms);
    made->max_body = std::min(grant.max_body_bytes, std::size_t{1} << 20);
    return impl_->host.spawn_service(vm, kind, impl_->queue, 0, std::move(made));
}
} // namespace oreslang::runtime::vm
