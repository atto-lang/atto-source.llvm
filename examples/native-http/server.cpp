// Native HTTP host for both a single legacy compiled actor and the complete
// compiler-emitted source supervisor/actor graph. All turns use the bounded
// VM-owned actor scheduler, including socket readiness and continuations.
#include "oreslang/runtime/ActorOwnedI64Heap.h"
#include "oreslang/runtime/NativeActorScheduler.h"
#include "oreslang/runtime/NativeOresVM.h"
#include "oreslang/runtime/NativeSourceHttpSupervisorV1.h"
#include "oreslang/runtime/NativeSourceHttpDescriptorsV1.hpp"
#include "oreslang/runtime/NativeHttpActorUpgradeV1.hpp"
#include "oreslang/runtime/NativeSourceHttpOperationsV1.h"
#include "oreslang/runtime/NativeRecordRegion.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include "oreslang/runtime/NativeStringRegionInternal.h"
#include "oreslang/runtime/SourceActorBootstrap.h"
#include "oreslang/runtime/NativeHttpActorTurn.hpp"
#include "oreslang/runtime/NativeHttpExchange.hpp"
#include "oreslang/runtime/BoundedMpscQueue.hpp"
#include "oreslang/runtime/NativeHttpAcceptInbox.hpp"
#include "oreslang/runtime/NativeHttpControlDoorbell.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <system_error>
#include <unistd.h>
#include <array>
#include <charconv>
#include <chrono>
#include <csignal>
#include <condition_variable>
#include <mutex>
#include <pthread.h>
#include <cstring>
#include <new>
#include <cstdlib>
#include <limits>
#include <poll.h>
#include <iostream>
#include <sstream>
#include <set>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/random.h>
#include <sys/stat.h>

#if !defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
extern "C" void oreslang_actor_HttpWorker_init(OresActorI64Heap*, uint64_t, uint64_t);
extern "C" int64_t oreslang_actor_HttpWorker_receive_string(OresActorI64Heap*, uint64_t, uint64_t, int64_t);
extern "C" int32_t oreslang_actor_HttpWorker_http_terminal();
extern "C" int32_t oreslang_actor_HttpWorker_http_execution_domain();
extern "C" int64_t oreslang_actor_HttpWorker_http_heap_slots();
// Unmodified adapters and compiler artifacts remain compatible with ordinary
// ingress. Only the additive authenticated metadata enables a typed turn.
#if defined(__APPLE__)
extern "C" int32_t oreslang_actor_HttpWorker_http_unary() __attribute__((weak_import));
extern "C" int32_t oreslang_actor_HttpWorker_http_receive_mode() __attribute__((weak_import));
#else
extern "C" int32_t oreslang_actor_HttpWorker_http_unary() __attribute__((weak));
extern "C" int32_t oreslang_actor_HttpWorker_http_receive_mode() __attribute__((weak));
#endif
#if defined(ORES_NATIVE_HTTP_HAS_RESUME)
extern "C" int64_t oreslang_actor_HttpWorker_http_resume_string(OresActorI64Heap*, uint64_t, uint64_t, int64_t);
static constexpr OresSourceActorMessage http_resume_callback = oreslang_actor_HttpWorker_http_resume_string;
#else
static constexpr OresSourceActorMessage http_resume_callback = nullptr;
#endif
#endif
#if defined(ATTO_SOURCE_ACTOR_UPGRADE) && ATTO_SOURCE_ACTOR_UPGRADE
#define ATTO_HTTP_ACTOR_UPGRADE 1
#endif
struct SourceHttpHandler {
    OresSourceHttpHandleV1 handle = 0;
    const OresSourceHttpActorDescriptorV1* descriptor = nullptr;
    std::size_t pool_size = 0, next_slot = 0;
    std::uint64_t created = 0, reused = 0;
    std::vector<std::size_t> slots;
};

enum class RootAwait { none, accept, shutdown, output, response, serve };
enum class RootFuture { none, response, text, bytes, serve, shutdown };
struct OresSourceHttpRootContextV1 {
    void* owner = nullptr;
    OresNativeActorRef actor{};
    OresNativeRetainedDataTicket retained{};
    OresNativeWakeTicket park_ticket{}, wait_ticket{};
    RootAwait wait_kind = RootAwait::none;
    std::uint64_t lane_index = 0;
    bool lane_active = false, lane_finished = false;
    // The last runtime call failed because of this exchange's client, not the guest.
    bool client_fault = false;
    OresDetachedStringScratch* string_scratch = nullptr;
    OresDetachedRecordScratch* record_scratch = nullptr;
    std::atomic<bool> response_done{true};
    std::atomic<OresNativeWakeOutcome> response_outcome{ORES_NATIVE_WAKE_READY};
    std::atomic<std::uint64_t> response_generation{0};
    std::uint64_t park_generation = 0;
    OresDetachedStringRegion* strings = nullptr;
    OresRecordRegionRootHolder* records = nullptr;
    RootAwait staged = RootAwait::none, resumed = RootAwait::none;
    std::int64_t resume_pc = 0;
    OresSourceHttpHandleV1 server_handle = 0, exchange_handle = 0;
    std::size_t exchange_slot = 0;
    bool exchange_moved = false, streaming = false, scratch = false, retiring = false;
    std::vector<SourceHttpHandler> handlers;
    OresSourceHttpHandleV1 response_future = 0;
    RootFuture future_kind = RootFuture::none;
    std::string future_bytes;
    std::size_t body_offset = 0;
    std::string output;
    int output_channel = 0;
    bool exit_code_set = false;
    int exit_code = 0;
    void* storage = nullptr;
    std::uint64_t storage_size = 0, storage_alignment = 0;
};
using namespace oreslang::runtime;
namespace {
[[maybe_unused]] thread_local OresSourceHttpRootContextV1* current_source_root = nullptr;
void require(bool ok) { if (!ok) std::abort(); }
std::uint64_t now() {
    timespec time{};
    require(clock_gettime(CLOCK_MONOTONIC, &time) == 0 && time.tv_sec >= 0);
    return static_cast<std::uint64_t>(time.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(time.tv_nsec);
}
void system_check(bool ok, const char* operation) { if (!ok) throw std::system_error(errno, std::generic_category(), operation); }
class Fd {
public:
    Fd() : fd_(-1) {}
    explicit Fd(int fd) : fd_(fd) {}
    ~Fd() { close(); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int get() const { return fd_; }
    int release() { int result = fd_; fd_ = -1; return result; }
    void set(int fd) { close(); fd_ = fd; }
    void close() { if (fd_ >= 0) { ::close(fd_); fd_ = -1; } }
private: int fd_;
};
// A receipt path is claimed exclusively before source admission. Unless the
// complete receipt is published, the claim is withdrawn, so a run which failed
// to start can be retried with the same path. Only the file created here is
// ever removed: an existing file, or one which replaced it, is left alone.
class ReceiptFile {
public:
    ReceiptFile() = default;
    ~ReceiptFile() {
        struct stat found{};
        if (claimed_ && ::lstat(path_.c_str(), &found) == 0
                && found.st_dev == identity_.st_dev && found.st_ino == identity_.st_ino)
            (void)::unlink(path_.c_str());
    }
    ReceiptFile(const ReceiptFile&) = delete;
    ReceiptFile& operator=(const ReceiptFile&) = delete;
    void claim(const std::string& path) {
        require(!claimed_ && fd_.get() < 0);
        path_ = path;
        fd_.set(::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600));
        system_check(fd_.get() >= 0, "open carrier topology receipt");
        system_check(::fstat(fd_.get(), &identity_) == 0, "inspect carrier topology receipt");
        claimed_ = true;
    }
    void publish(std::string_view bytes) {
        require(claimed_);
        while (!bytes.empty()) {
            const auto written = ::write(fd_.get(), bytes.data(), bytes.size());
            if (written < 0 && errno == EINTR) continue;
            system_check(written > 0, "write carrier topology receipt");
            bytes.remove_prefix(static_cast<std::size_t>(written));
        }
        system_check(::close(fd_.release()) == 0, "close carrier topology receipt");
        claimed_ = false;
    }
private:
    std::string path_;
    Fd fd_;
    struct stat identity_{};
    bool claimed_ = false;
};
void nonblocking(int fd) {
    system_check(::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK) >= 0, "O_NONBLOCK");
    system_check(::fcntl(fd, F_SETFD, FD_CLOEXEC) >= 0, "FD_CLOEXEC");
#if defined(__APPLE__)
    int one = 1;
    system_check(::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) == 0, "SO_NOSIGPIPE");
#endif
}
std::string lower(std::string text) {
    for (char& c : text) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 'a' - 'A');
    return text;
}
std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}
constexpr std::size_t max_header_bytes = 8192;
struct RequestFrame {
    std::size_t method_size = 0, target_end = 0, body_offset = 0, body_size = 0;
    bool chunked = false;
};
bool valid_authority(std::string_view value) {
    if (value.empty()) return false;
    for (unsigned char byte : value) if (byte <= 32 || byte >= 127 || std::string_view(",%/@?#\\").find(byte) != std::string_view::npos) return false;
    std::size_t port_start = std::string_view::npos;
    if (value.front() == '[') {
        const auto end = value.find(']');
        if (end == std::string_view::npos) return false;
        in6_addr address{};
        const std::string host(value.substr(1, end - 1));
        if (inet_pton(AF_INET6, host.c_str(), &address) != 1) return false;
        if (end + 1 < value.size()) {
            if (value[end + 1] != ':') return false;
            port_start = end + 2;
        }
    } else {
        const auto colon = value.find(':');
        const auto name = value.substr(0, colon);
        if (name.empty()) return false;
        for (unsigned char byte : name)
            if (!(byte >= 'a' && byte <= 'z') && !(byte >= 'A' && byte <= 'Z') && !(byte >= '0' && byte <= '9')
                    && byte != '.' && byte != '-' && byte != '_') return false;
        if (colon != std::string_view::npos) port_start = colon + 1;
    }
    if (port_start == std::string_view::npos) return true;
    const auto port = value.substr(port_start);
    unsigned number = 0;
    const auto converted = std::from_chars(port.data(), port.data() + port.size(), number);
    return !port.empty() && converted.ec == std::errc{} && converted.ptr == port.data() + port.size() && number <= 65535;
}

// Parse headers once, then gather exactly Content-Length bytes before
// publishing the frame. Only one frame is in flight per connection.
// The authority of an absolute-form target, or empty when it is not one.
std::string_view absolute_authority(std::string_view target) {
    constexpr std::string_view scheme = "http://";
    if (lower(std::string(target.substr(0, scheme.size()))) != scheme) return {};
    target.remove_prefix(scheme.size());
    return target.substr(0, target.find_first_of("/?#"));
}
bool valid_target(std::string_view method, std::string_view target, bool proxy) {
    if (method == "CONNECT" && proxy) return valid_authority(target) && target.find(':', target.rfind(']') + 1) != std::string_view::npos;
    if (!target.empty() && target.front() == '/') return true;
    return proxy && valid_authority(absolute_authority(target));
}
bool valid_connection(std::string_view value, bool& close) {
    bool keep = false;
    for (std::size_t at = 0; at <= value.size();) {
        const auto comma = std::min(value.find(',', at), value.size());
        const auto token = lower(std::string(trim(value.substr(at, comma - at))));
        if (token.empty() || std::any_of(token.begin(), token.end(), [](char c) {
                return std::string_view("!#$%&'*+-.^_`|~0123456789abcdefghijklmnopqrstuvwxyz").find(c) == std::string_view::npos; }))
            return false;
        close = close || token == "close";
        keep = keep || token == "keep-alive";
        at = comma + 1;
    }
    return !(close && keep);
}
int parse_headers(std::string_view bytes, std::size_t end, RequestFrame& frame, bool& close, std::size_t body_limit, bool source_mode, bool proxy = false) {
    auto line_end = bytes.find("\r\n");
    auto line = bytes.substr(0, line_end);
    auto space = line.find(' '), last = line.rfind(' ');
    if (space == std::string_view::npos || last == space || line.substr(last + 1) != "HTTP/1.1") return 400;
    auto method = line.substr(0, space), path = line.substr(space + 1, last - space - 1);
    if (method.empty() || !valid_target(method, path, proxy) ||
            path.find(' ') != std::string_view::npos) return 400;
    for (unsigned char c : line) if (c < 32 || c > 126) return 400;
    for (unsigned char c : method) if (c < 'A' || c > 'Z') return 400;
    bool host = false, content_length = false, connection = false, transfer_encoding = false;
    std::size_t body_size = 0;
    std::size_t at = line_end + 2, headers = 0;
    while (at < end) {
        auto next = bytes.find("\r\n", at);
        std::string_view h(bytes.data() + at, next - at);
        auto colon = h.find(':');
        if (colon == std::string_view::npos || !colon || ++headers > 64) return 400;
        auto key = lower(std::string(h.substr(0, colon)));
        for (unsigned char c : key) if (std::string_view("!#$%&'*+-.^_`|~0123456789abcdefghijklmnopqrstuvwxyz").find(static_cast<char>(c)) == std::string_view::npos) return 400;
        auto value = trim(h.substr(colon + 1));
        for (unsigned char c : value) if ((c < 32 && c != '\t') || c == 127) return 400;
        if (key == "host") { if (host || !valid_authority(value)) return 400; host = true; }
        if (key == "content-length") {
            if (content_length || value.empty()) return 400;
            content_length = true;
            const auto* last_digit = value.data() + value.size();
            const auto parsed = std::from_chars(value.data(), last_digit, body_size);
            if (parsed.ptr != last_digit || parsed.ec == std::errc::invalid_argument) return 400;
            if (parsed.ec == std::errc::result_out_of_range ||
                    body_size > body_limit) return 413;
        }
        if (key == "transfer-encoding") {
            if (transfer_encoding || !source_mode || lower(std::string(value)) != "chunked") return 400;
            transfer_encoding = true;
        }
        // A server may ignore Upgrade. Source handlers never see a switched protocol.
        if (key == "expect" || (key == "upgrade" && !source_mode)) return 400;
        if (key == "connection") {
            if (connection) return 400;
            connection = true;
            if (source_mode) {
                close = false;
                if (!valid_connection(value, close)) return 400;
                at = next + 2;
                continue;
            }
            auto v = lower(std::string(value));
            if (v != "close" && v != "keep-alive") return 400;
            close = v == "close";
        }
        at = next + 2;
    }
    if (!host || (transfer_encoding && content_length)) return 400;
    // CONNECT has no body. Bytes behind its head already belong to the tunnel.
    if (proxy && method == "CONNECT" && (transfer_encoding || content_length)) return 400;
    frame = {space, last, end + 4, body_size, transfer_encoding};
    return 0;
}
struct Connection {
    Fd fd;
    std::uint32_t incarnation = 0;
    bool used = false, pending = false, busy = false, close = false;
    bool admitted = false, root_reply = false, post_wire_pending = false, wire_final = true, aborted = false;
    // The actor itself wrote the complete response (relay or tunnel).
    bool transferred = false;
    OresSourceHttpRootContextV1* root_reply_owner = nullptr;
    std::uint64_t root_reply_generation = 0;
    OresNativeWakeTicket response_wake{}, io_watch{};
    std::uint32_t io_direction = 0;
    std::string input, output, decoded_body;
    std::size_t chunk_cursor = 0, chunk_remaining = 0, chunk_count = 0, trailer_bytes = 0, trailer_count = 0;
    enum class ChunkPhase { size, bytes, trailers } chunk_phase = ChunkPhase::size;
    std::size_t sent = 0, actor = 0;
    RequestFrame request;
    int status = 200;
    std::uint64_t first_byte = 0, parsed = 0, started = 0, finished = 0, progress = 0;
    NativeHttpExchange exchange;
    NativeHttpResponseHeaders response_headers;
    NativeHttpRequestMetadata metadata;
};
// 0: need more socket bytes, 1: complete decoded body, otherwise HTTP error.
int decode_chunked(Connection& c, std::size_t limit) {
    if (!c.chunk_cursor) c.chunk_cursor = c.request.body_offset;
    const std::size_t max_chunks = 4096 + limit / 1024;
    while (true) {
        const std::string_view input(c.input);
        if (c.chunk_phase == Connection::ChunkPhase::bytes) {
            const auto available = input.size() - c.chunk_cursor;
            if (available < c.chunk_remaining + 2) return 0;
            if (input.substr(c.chunk_cursor + c.chunk_remaining, 2) != "\r\n") return 400;
            c.decoded_body.append(input.substr(c.chunk_cursor, c.chunk_remaining));
            c.chunk_cursor += c.chunk_remaining + 2;
            c.chunk_phase = Connection::ChunkPhase::size;
            continue;
        }
        const auto end = input.find("\r\n", c.chunk_cursor);
        const auto line_limit = c.chunk_phase == Connection::ChunkPhase::size ? 1024u : max_header_bytes;
        if (end == std::string_view::npos) return input.size() - c.chunk_cursor > line_limit ? 400 : 0;
        if (end - c.chunk_cursor > line_limit) return 400;
        const auto line = input.substr(c.chunk_cursor, end - c.chunk_cursor);
        c.chunk_cursor = end + 2;
        if (c.chunk_phase == Connection::ChunkPhase::size) {
            if (++c.chunk_count > max_chunks) return 413;
            const auto extension = line.find(';');
            const auto digits = line.substr(0, extension);
            if (digits.empty()) return 400;
            for (unsigned char byte : digits) if (std::string_view("0123456789ABCDEFabcdef").find(byte) == std::string_view::npos) return 400;
            if (extension != std::string_view::npos)
                for (unsigned char byte : line.substr(extension + 1)) if (byte < 32 || byte == 127) return 400;
            std::size_t size = 0;
            const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), size, 16);
            if (parsed.ec == std::errc::result_out_of_range || size > limit - c.decoded_body.size()) return 413;
            if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size()) return 400;
            c.chunk_remaining = size;
            c.chunk_phase = size ? Connection::ChunkPhase::bytes : Connection::ChunkPhase::trailers;
            continue;
        }
        c.trailer_bytes += line.size() + 2;
        if (c.trailer_bytes > max_header_bytes || ++c.trailer_count > 65) return 400;
        if (line.empty()) {
            if (c.chunk_cursor != input.size()) return 400;
            c.request.body_size = c.decoded_body.size();
            c.input.resize(c.request.body_offset);
            c.input += c.decoded_body;
            c.decoded_body.clear();
            return 1;
        }
        const auto colon = line.find(':');
        if (!colon || colon == std::string_view::npos) return 400;
        const auto key = lower(std::string(line.substr(0, colon)));
        for (unsigned char byte : key) if (std::string_view("!#$%&'*+-.^_`|~0123456789abcdefghijklmnopqrstuvwxyz").find(byte) == std::string_view::npos) return 400;
        if (key == "host" || key == "content-length" || key == "transfer-encoding") return 400;
        for (unsigned char byte : line.substr(colon + 1)) if ((byte < 32 && byte != '\t') || byte == 127) return 400;
    }
}
void reset_request(Connection& c) {
    // Do not keep the memory of an unusually large request body.
    if (c.input.capacity() > 256u * 1024) std::string{}.swap(c.input);
    if (c.decoded_body.capacity() > 256u * 1024) std::string{}.swap(c.decoded_body);
    c.input.clear(); c.output.clear(); c.request = {};
    c.response_headers.clear(); c.metadata = {}; c.decoded_body.clear();
    c.chunk_cursor = c.chunk_remaining = c.chunk_count = c.trailer_bytes = c.trailer_count = 0;
    c.chunk_phase = Connection::ChunkPhase::size;
    c.sent = 0; c.first_byte = 0;
}
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
int hex_digit(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
bool decode_component(std::string_view text, bool query, std::string& result) {
    result.clear();
    for (std::size_t i = 0; i < text.size(); ++i) {
        auto c = text[i];
        if (c == '%') {
            if (i + 2 >= text.size()) return false;
            const int hi = hex_digit(text[i + 1]), lo = hex_digit(text[i + 2]);
            if (hi < 0 || lo < 0) return false;
            c = static_cast<char>(hi * 16 + lo);
            i += 2;
        } else if (query && c == '+') c = ' ';
        if (static_cast<unsigned char>(c) < 32 || c == 127) return false;
        result.push_back(c);
    }
    return ores_source_actor_string_valid_utf8(result.data(), result.size());
}
std::string request_uuid() {
    static const auto seed = [] {
        std::array<unsigned char, 8> bytes{};
        require(getentropy(bytes.data(), bytes.size()) == 0);
        return bytes;
    }();
    static std::atomic<std::uint64_t> sequence{1};
    const auto id = sequence.fetch_add(1, std::memory_order_relaxed);
    require(id && id < (std::uint64_t{1} << 62));
    std::array<unsigned char, 16> bytes{};
    std::copy(seed.begin(), seed.end(), bytes.begin());
    for (std::size_t i = 0; i < 8; ++i) bytes[8 + i] = static_cast<unsigned char>(id >> (56 - i * 8));
    bytes[6] = static_cast<unsigned char>((bytes[6] & 15) | 0x40);
    bytes[8] = static_cast<unsigned char>((bytes[8] & 63) | 0x80);
    constexpr char hex[] = "0123456789abcdef";
    std::string text;
    text.reserve(36);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) text.push_back('-');
        text.push_back(hex[bytes[i] >> 4]); text.push_back(hex[bytes[i] & 15]);
    }
    return text;
}
bool initialize_source_metadata(Connection& c) {
    auto& m = c.metadata;
    m = {};
    std::string_view target(c.input.data() + c.request.method_size + 1,
        c.request.target_end - c.request.method_size - 1);
    // Only http.listen_proxy admits a target that does not start with a slash.
    if (!target.empty() && target.front() != '/') {
        const auto authority = absolute_authority(target);
        if (authority.empty()) target = {};
        else target.remove_prefix(static_cast<std::size_t>(authority.data() - target.data()) + authority.size());
    }
    const auto query_start = target.find('?');
    auto path = target.substr(0, query_start);
    if (path.find('#') != std::string_view::npos) return false;
    if (path.size() > 1) {
        std::size_t start = 1;
        do {
            const auto end = path.find('/', start);
            std::string segment;
            if (!decode_component(path.substr(start, end == std::string_view::npos ? end : end - start), false, segment)) return false;
            m.path.push_back(std::move(segment));
            if (end == std::string_view::npos) break;
            start = end + 1;
        } while (start <= path.size());
    }
    if (query_start != std::string_view::npos) {
        std::size_t start = query_start + 1;
        while (start < target.size()) {
            const auto end = target.find('&', start);
            const auto field = target.substr(start, end == std::string_view::npos ? end : end - start);
            const auto eq = field.find('=');
            std::string name, value;
            if (!decode_component(field.substr(0, eq), true, name) ||
                !decode_component(eq == std::string_view::npos ? std::string_view{} : field.substr(eq + 1), true, value)) return false;
            m.query.emplace_back(std::move(name), std::move(value));
            if (end == std::string_view::npos) break;
            start = end + 1;
        }
    }
    std::string_view bytes(c.input);
    std::size_t start = bytes.find("\r\n") + 2;
    while (start < c.request.body_offset - 2) {
        const auto end = bytes.find("\r\n", start);
        const auto field = bytes.substr(start, end - start);
        const auto colon = field.find(':');
        if (colon == std::string_view::npos) return false;
        m.headers.emplace_back(lower(std::string(field.substr(0, colon))), std::string(trim(field.substr(colon + 1))));
        start = end + 2;
    }
    m.request_id = request_uuid();
    m.admitted_ns = now();
    m.http_queued_ns = m.admitted_ns;
    m.accept_ready_ns = m.http_queued_ns;
    m.measure_timing = true;
    return true;
}
#endif
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
std::vector<OresSourceHttpActorDescriptorV1> source_descriptors() {
    return oreslang::runtime::read_http_actor_descriptors(
        oreslang_source_http_actor_count, oreslang_source_http_actor_descriptor);
}
#endif
class Server;
enum class ReceiveDeadline { none, unanswered, linger };
struct PendingResponse {
    OresNativeWakeTicket wake{};
    OresNativeRetainedDataTicket retained{};
    std::uint64_t payload = 0;
    std::unique_ptr<NativeHttpSuspension> invocation;
    ReceiveDeadline deadline = ReceiveDeadline::none;
};
struct Actor {
    Server* owner = nullptr;
    std::size_t index = 0;
    const OresSourceHttpActorDescriptorV1* descriptor = nullptr;
#if defined(ATTO_HTTP_ACTOR_UPGRADE)
    oreslang::runtime::HttpActorSlot slot;
    bool draining = false;
    const OresSourceHttpActorDescriptorV1* wanted() const {
        const auto* type = slot.type.load(std::memory_order_relaxed);
        return type ? type->rollout.load(std::memory_order_acquire)->code(index) : descriptor;
    }
#endif
    bool fresh = false;
    OresNativeActorScheduler* worker_pool = nullptr;
    OresNativeActorRef pool_supervisor{};
    bool reclaim_pending = false;
    std::atomic<bool> deadline_waiting{false};
    std::atomic<bool> reclaim_ready{false};
    OresNativeActorRef ref{};
    OresActorI64Heap* heap = nullptr;
    OresNativeActorLogicalFramesV1* frames = nullptr;
    std::uint64_t requests = 0, data_turns = 0;
    bool reserved = false;
    std::atomic<bool> wire_done{false}, failed_init{false};
    std::array<PendingResponse, ORES_NATIVE_WAKE_CREDITS_PER_ACTOR> response_waits{};
    std::size_t peak_live_receives = 0;
    std::uint64_t responses_ready = 0, responses_failed = 0, timer_turns = 0, abandoned_receives = 0, cleanup_turns = 0, cancelled_wakes = 0;
    std::uint64_t invalid_body_text = 0;
};
struct CarrierProfile {
    std::size_t control, shared = 0, isolated = 0;
    std::string receipt;
    bool split() const { return shared != 0; }
};
struct SourceWorkerDomain {
    OresNativeActorScheduler* scheduler = nullptr;
    OresNativeActorRef supervisor{};
    BoundedMpscQueue<std::size_t, 2048> reclaim_queue;
    std::atomic<bool> control_queued{false};
    std::atomic<std::uint64_t> reclaim_turns{0};
};
class Server {
    static constexpr std::size_t max_connections = 1024;
    static constexpr std::size_t watches_per_shard = ORES_NATIVE_WAKE_CREDITS_PER_ACTOR / 2;
    static constexpr std::size_t watch_shard_count = max_connections / watches_per_shard;
    static constexpr std::uint64_t listener_slot = max_connections + 1;
    static constexpr std::uint64_t retry_slot = max_connections + 2;
    static constexpr std::uint64_t output_slot = max_connections + 3;
    static constexpr std::uint64_t pool_slot = output_slot + 2;
    static constexpr std::uint64_t drain_slot = pool_slot + 1;
    struct IoCompletion {
        OresNativeWakeTicket ticket;
        OresNativeWakeOutcome outcome;
        std::uint32_t events;
    };
    struct OutputItem {
        OresNativeActorScheduler* target;
        OresNativeWakeTicket wake;
        std::string bytes;
        std::size_t offset = 0;
        OresSourceHttpRootContextV1* root = nullptr;
    };
    struct OutputLane {
        BoundedMpscQueue<OutputItem*, 2048> pending;
        std::unique_ptr<OutputItem> active;
        OresNativeWakeTicket watch{};
        std::uint64_t generation = 0;
    };
    std::array<OutputLane, 2> output_lanes;
    OresNativeActorRef transport{}, source_root{};
    OresSourceHttpRootContextV1 root_context{};
    std::array<OresSourceHttpRootContextV1, 6> serve_lanes{};
    [[maybe_unused]] OresSourceHttpServeStepV1 serve_step = nullptr;
    [[maybe_unused]] OresSourceHttpServeRetireV1 serve_retire = nullptr;
    [[maybe_unused]] std::int64_t serve_receiver = 0;
    [[maybe_unused]] std::size_t serve_lane_count = 0;
    [[maybe_unused]] bool serve_running = false, serve_failed = false;
    std::mutex root_wait_mutex, root_admission_mutex;
    oreslang::runtime::NativeHttpAcceptInbox root_accept_queue{root_wait_mutex};
    [[maybe_unused]] bool root_admission_closed = false;
    std::atomic<bool> root_done{false}, external_stop{false};
    [[maybe_unused]] int source_exit = 0;
    [[maybe_unused]] OresSourceHttpHandleV1 next_source_handle = 0;
    std::atomic<bool> listener_ready{false};
    [[maybe_unused]] std::size_t allocated_workers = 0;
    std::size_t max_body = ORES_SOURCE_ACTOR_STRING_MAX_BYTES;
    std::size_t listener_capacity = max_connections;
    std::uint64_t request_timeout_ns = 15000000000ull;
    std::atomic<std::uint64_t> source_active_count{0}, source_accepted_count{0}, source_completed_count{0}, source_rejected_count{0}, source_peak_count{0};
    unsigned bound_port = 0;
    CarrierProfile carrier_profile;
    ReceiptFile receipt_file;
    SourceWorkerDomain source_shared, source_private;
    std::array<OresNativeActorRef, watch_shard_count> watch_shards{};
    http_client::Pool client_pool;
    std::set<unsigned> listener_grants;
    bool client_configured = false, proxy_targets = false;
    OresNativeWakeTicket listener_watch{}, retry_watch{}, pool_watch{};
    std::uint64_t pool_generation = 0;
    // shutdown(timeout): accepted exchanges get this long before they are aborted.
    OresNativeWakeTicket drain_watch{};
    std::atomic<std::int64_t> drain_timeout_ms{-1};
    std::atomic<bool> drain_expired{false};
    bool drain_due = false, drain_final = false;
    // Extra time for actors that were only waiting for their deadline to retire.
    static constexpr std::uint64_t retire_grace_ns = 250'000'000;
    std::uint64_t retry_generation = 0;
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
    static constexpr bool source_root_mode = true;
    const bool terminal_actor = false, isolated_actor = false;
    const int receive_mode = 1;
    [[maybe_unused]] const std::size_t receive_limit = 1;
    const std::int64_t heap_slots = 0;
#else
    static constexpr bool source_root_mode = false;
    const bool terminal_actor = oreslang_actor_HttpWorker_http_terminal() == 1;
    const bool unary_actor = oreslang_actor_HttpWorker_http_unary &&
        oreslang_actor_HttpWorker_http_unary() == 1;
    const bool isolated_actor = oreslang_actor_HttpWorker_http_execution_domain() == 1;
    const int receive_mode = oreslang_actor_HttpWorker_http_receive_mode
        ? oreslang_actor_HttpWorker_http_receive_mode() : 1;
    // Keep one WAKE credit available for a resumed invocation to stage
    // its next suspension. Fresh one-shot actors never admit another DATA.
    const std::size_t receive_limit = terminal_actor || receive_mode == 1
        ? 1 : ORES_NATIVE_WAKE_CREDITS_PER_ACTOR - 1;
    const std::int64_t heap_slots = oreslang_actor_HttpWorker_http_heap_slots();
#endif
    std::vector<OresSourceHttpActorDescriptorV1> descriptors;
    OresSourceHttpActorDescriptorV1 legacy_descriptor{};
#if defined(ATTO_HTTP_ACTOR_UPGRADE)
    std::unique_ptr<oreslang::runtime::HttpActorUpgrades> upgrades;
#endif
    std::atomic<std::uint64_t> private_control_turns{0};
    BoundedMpscQueue<IoCompletion, 2048> io_completions;
    std::atomic<bool> control_queued{false}, stop_requested{false}, transport_done{false};
    oreslang::runtime::NativeHttpControlDoorbell root_control;
    std::mutex done_mutex;
    std::condition_variable done_condition;
    bool started = false, closing = false;
    std::atomic<std::uint64_t> transport_wake_turns{0}, transport_timer_turns{0};
    std::uint64_t io_completions_consumed = 0, control_turns = 0;
    Fd listener;
    std::array<Connection, max_connections> connections{};
    std::vector<Actor> actors;
    BoundedMpscQueue<std::uint64_t, 2048> completions, post_response_completions;
    OresNativeVM* vm = nullptr;
    OresNativeActorScheduler* scheduler = nullptr;
    std::size_t next_actor = 0, live = 0, peak = 0;
    std::size_t in_flight = 0;
    std::size_t pending_dispatches = 0;
    std::uint64_t accepted = 0, completed = 0, bad_frames = 0, mailbox_retries = 0, fresh_restarts = 0;
    std::uint64_t queue_ns = 0, actor_ns = 0, completion_ns = 0, exchange_ns = 0, errors = 0;
public:
    Server(unsigned port, std::size_t count, CarrierProfile profile,
           const std::vector<http_client::Endpoint>& connect_grants, std::set<unsigned> listen_grants)
        : carrier_profile(std::move(profile)), listener_grants(std::move(listen_grants)), actors(count) {
        const auto carriers = carrier_profile.control;
        if (!source_root_mode && carrier_profile.split())
            throw std::invalid_argument("split carrier profile requires a compiled source root");
        if (!carrier_profile.receipt.empty()) receipt_file.claim(carrier_profile.receipt);
        for (const auto& endpoint : connect_grants) (void)client_pool.grant(endpoint);
        if (receive_mode < 0 || receive_mode > 1) throw std::invalid_argument("invalid HTTP receive mode");
        if (heap_slots < 0 || heap_slots > 64) throw std::invalid_argument("invalid compiled actor heap layout");
#if !defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
        legacy_descriptor = {ORES_SOURCE_HTTP_ACTOR_ABI_V1, sizeof(OresSourceHttpActorDescriptorV1),
            "HttpWorker", 10, oreslang_actor_HttpWorker_init, oreslang_actor_HttpWorker_receive_string,
            http_resume_callback, static_cast<std::uint64_t>(heap_slots),
            static_cast<std::uint32_t>(isolated_actor), static_cast<std::uint32_t>(unary_actor),
            static_cast<std::uint32_t>(receive_mode), static_cast<std::uint32_t>(terminal_actor)};
#endif
        // The hosted isolation profile reserves one lazy carrier per private
        // actor slot. Bound total possible carriers, including shared transport.
        if (isolated_actor && count + carriers > 64)
            throw std::invalid_argument("isolated private carrier quota exceeded");
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
        (void)port;
        descriptors = source_descriptors();
#if defined(ATTO_HTTP_ACTOR_UPGRADE)
        upgrades = std::make_unique<oreslang::runtime::HttpActorUpgrades>(descriptors);
#endif
#else
        open_listener(port, max_connections);
#endif
        OresNativeVMConfig vm_config{};
        OresNativeVMWakeConfig wake_config{};
        for (std::size_t i = 0; i < ORES_NATIVE_VM_DOMAIN_COUNT; ++i) {
            auto& domain = vm_config.domains[i];
            domain.actor_slots = 1;
            domain.mailbox_capacity = 1;
            domain.carrier_workers = 1;
            domain.on_message = deliver;
            domain.context = this;
        }
        auto& main = vm_config.domains[ORES_NATIVE_VM_MAIN];
        main.actor_slots = count + 1 + watch_shard_count + (source_root_mode ? 1 : 0);
        main.mailbox_capacity = 128;
        main.carrier_workers = carriers;
        main.on_control = control;
        main.on_failure = panic;
        wake_config.domains[ORES_NATIVE_VM_MAIN] = wake;
        if (source_root_mode) {
            // Isolated actors share a separately governed, lazy VM carrier
            // pool. Actor incarnation/heap identity remains lane-specific.
            auto& private_domain = vm_config.domains[ORES_NATIVE_VM_TRUSTED_PRIVATE];
            private_domain.actor_slots = count + 1;
            private_domain.mailbox_capacity = 128;
            private_domain.carrier_workers = carrier_profile.split() ? carrier_profile.isolated : carriers;
            private_domain.on_message = source_worker_deliver<true>;
            private_domain.on_control = source_worker_control<true>;
            private_domain.on_failure = source_worker_panic<true>;
            wake_config.domains[ORES_NATIVE_VM_TRUSTED_PRIVATE] = source_worker_wake<true>;
            if (carrier_profile.split()) {
                auto& shared_domain = vm_config.domains[ORES_NATIVE_VM_SHARED];
                shared_domain.actor_slots = count + 1;
                shared_domain.mailbox_capacity = 128;
                shared_domain.carrier_workers = carrier_profile.shared;
                shared_domain.on_message = source_worker_deliver<false>;
                shared_domain.on_control = source_worker_control<false>;
                shared_domain.on_failure = source_worker_panic<false>;
                wake_config.domains[ORES_NATIVE_VM_SHARED] = source_worker_wake<false>;
            }
        }
        vm = ores_native_vm_open_for_throughput(&vm_config, &wake_config);
        if (!vm) throw std::runtime_error("native VM allocation failed");
        scheduler = ores_native_vm_host_scheduler(vm, ORES_NATIVE_VM_MAIN);
        require(scheduler != nullptr);
        require(ores_native_actor_scheduler_configure_timers(scheduler, max_connections * 2 + 4));
        require(ores_native_actor_scheduler_configure_io(scheduler, max_connections * 2 + 4));
        require(ores_native_actor_scheduler_configure_retained_cleanup(scheduler, cancel_response));
        transport = ores_native_actor_scheduler_spawn(scheduler, count);
        require(transport.scheduler_domain != 0);
        for (std::size_t i = 0; i < watch_shard_count; ++i) {
            watch_shards[i] = ores_native_actor_scheduler_spawn(scheduler, count + 1 + i);
            require(watch_shards[i].scheduler_domain != 0);
        }
        if (source_root_mode) {
            source_root = ores_native_actor_scheduler_spawn_with_receive_limit(scheduler, count + 1 + watch_shard_count, ORES_NATIVE_WAKE_CREDITS_PER_ACTOR - 1);
            require(source_root.scheduler_domain != 0);
            root_context.owner = this;
            root_context.actor = source_root;
            for (std::size_t i = 0; i < serve_lanes.size(); ++i) { serve_lanes[i].owner = this; serve_lanes[i].actor = source_root; serve_lanes[i].lane_index = i + 1; }
            configure_source_worker_domain<true>(count);
            if (carrier_profile.split()) configure_source_worker_domain<false>(count);
        }
        for (std::size_t i = 0; i < count; ++i) {
            auto& a = actors[i];
            a.owner = this;
            a.index = i;
            if (source_root_mode) continue;
            a.descriptor = &legacy_descriptor;
            a.fresh = terminal_actor;
            if (isolated_actor) {
                // A distinct scheduler per isolated worker, with a local
                // trusted supervisor. The same private carrier runs DATA,
                // response WAKE and supervisor CONTROL. No reactor thread.
                a.worker_pool = ores_native_actor_scheduler_open_with_wakes(
                    2, 128, 1, private_deliver, private_control, private_panic, private_wake, &a);
                require(a.worker_pool);
                require(ores_native_actor_scheduler_configure_retained_cleanup(a.worker_pool, private_cancel));
                require(ores_native_actor_scheduler_configure_timers(a.worker_pool, ORES_NATIVE_WAKE_CREDITS_PER_ACTOR));
                a.pool_supervisor = ores_native_actor_scheduler_spawn(a.worker_pool, 1);
            }
            spawn_worker(a);
        }
        if (!source_root_mode) {
            // Bootstrap-only output; source mode prints from the compiled root.
            std::cout << "LISTENING port=" << bound_port << " pid=" << getpid()
                      << " actors=" << count << " carriers=" << carriers
                      << " execution_domain=" << (isolated_actor ? "isolated" : "shared") << std::endl;
        }
        if (carrier_profile.split()) {
            for (auto* pool : {scheduler, source_shared.scheduler, source_private.scheduler}) {
                if (!carrier_profile.receipt.empty())
                    require(ores_native_actor_scheduler_enable_carrier_observation(pool));
                require(ores_native_actor_scheduler_prestart_carriers(pool));
            }
        }
    }
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
    bool source_root_authorized() const {
        return current_source_root && current_source_root->owner == this &&
            ores_native_actor_scheduler_is_current_actor(scheduler, source_root);
    }
    OresSourceHttpHandleV1 new_handle() {
        require(next_source_handle != INT64_MAX);
        return ++next_source_handle;
    }
    void publish_root_wait_locked(OresSourceHttpRootContextV1& ctx, RootAwait kind, OresNativeWakeOutcome outcome) {
        if (ctx.wait_kind != kind) return;
        const auto ticket = ctx.wait_ticket;
        ctx.wait_ticket = {};
        ctx.wait_kind = RootAwait::none;
        require(ores_native_actor_scheduler_publish_wake(scheduler, ticket, outcome)
            == ORES_NATIVE_WAKE_PUBLISHED);
    }
    void publish_root_wait(OresSourceHttpRootContextV1& ctx, RootAwait kind, OresNativeWakeOutcome outcome) {
        std::lock_guard<std::mutex> lock(root_wait_mutex);
        publish_root_wait_locked(ctx, kind, outcome);
    }
    bool stage_root_wait(RootAwait kind, std::int64_t pc) {
        auto& ctx = *current_source_root;
        if (!source_root_authorized() || ctx.retiring || ctx.staged != RootAwait::none || pc <= 0)
            return false;
        ctx.staged = kind;
        ctx.resume_pc = pc;
        return true;
    }
    void park_source_root() {
        auto& ctx = *current_source_root;
        require(ctx.staged != RootAwait::none && ctx.resume_pc > 0 && ctx.park_generation != UINT64_MAX);
        ++ctx.park_generation;
        require(ores_native_actor_scheduler_reserve_wake(scheduler, source_root, source_root,
            ctx.lane_index + 1, ctx.park_generation, 1, ctx.park_generation, &ctx.park_ticket));
        require(ores_native_actor_scheduler_transfer_wake(scheduler, ctx.park_ticket));
        if (!ctx.retained.execution_id)
            require(ores_native_actor_scheduler_retain_current_data(scheduler, &ctx.retained));
        if (ctx.lane_index) {
            if (ctx.scratch) {
                require(ores_record_region_scratch_detach(&ctx.record_scratch));
                require(ores_string_region_scratch_detach(&ctx.string_scratch));
            }
            require(ores_record_region_root_detach(root_context.records));
            root_context.strings = ores_string_region_detach(64u * 1024 * 1024, 65536);
            require(root_context.strings != nullptr);
        } else {
            require(ores_record_region_root_detach(ctx.records));
            ctx.strings = ores_string_region_detach(64u * 1024 * 1024, 65536);
            require(ctx.strings != nullptr);
        }
        {
            std::lock_guard<std::mutex> lock(root_wait_mutex);
            require(ctx.wait_kind == RootAwait::none);
            ctx.wait_ticket = ctx.park_ticket;
            ctx.wait_kind = ctx.staged;
        }
        if (ctx.staged == RootAwait::accept) {
            if (external_stop.load(std::memory_order_acquire)) publish_root_wait(ctx, ctx.staged, ORES_NATIVE_WAKE_CANCELLED);
            else if (root_accept_queue.has_ready()) publish_root_wait(ctx, ctx.staged, ORES_NATIVE_WAKE_READY);
        } else if (ctx.staged == RootAwait::shutdown && source_shutdown_done()) {
            publish_root_wait(ctx, ctx.staged, ORES_NATIVE_WAKE_READY);
        } else if (ctx.staged == RootAwait::output) {
            if (!queue_output(ctx.output_channel, scheduler, ctx.park_ticket, std::move(ctx.output), &ctx))
                publish_root_wait(ctx, ctx.staged, ORES_NATIVE_WAKE_FAILED);
        } else if (ctx.staged == RootAwait::response && ctx.response_done.load(std::memory_order_acquire)) {
            publish_root_wait(ctx, ctx.staged, ctx.response_outcome.load(std::memory_order_acquire));
        } else if (ctx.staged == RootAwait::serve) {
            require(!ctx.lane_index && serve_running);
            notify_control();
        }
    }
    void discard_root_exchange() {
        auto& ctx = *current_source_root;
        if (!ctx.exchange_handle || ctx.exchange_moved) return;
        auto& c = connections[ctx.exchange_slot];
        c.close = true;
        if (ctx.streaming) { abort_root(); return; }
        if (ctx.client_fault) respond_root(400, "text/plain", "400\n");
        else respond_root(500, "text/plain", "500\n");
    }
    void close_root_admission() {
        auto& ctx = *current_source_root;
        {
            std::lock_guard<std::mutex> lock(root_admission_mutex);
            root_admission_closed = true;
        }
        // The closing root still owns every admitted but unaccepted exchange.
        // Fail queued requests closed and let transport drain the actual writes.
        const auto prior_slot = ctx.exchange_slot;
        const auto prior_handle = ctx.exchange_handle;
        const auto prior_moved = ctx.exchange_moved;
        std::uint64_t slot;
        while (root_accept_queue.try_pop(slot)) {
            ctx.exchange_slot = static_cast<std::size_t>(slot);
            ctx.exchange_handle = new_handle();
            ctx.exchange_moved = false;
            connections[ctx.exchange_slot].close = true;
            respond_root(503, "text/plain", "503\n");
        }
        ctx.exchange_slot = prior_slot;
        ctx.exchange_handle = prior_handle;
        ctx.exchange_moved = prior_moved;
    }
    void retire_root(bool success) {
        auto& ctx = *current_source_root;
        ctx.retiring = true;
        discard_root_exchange();
        close_root_admission();
        oreslang_source_http_main_retire(&ctx);
        if (ctx.scratch) {
            require(ores_record_region_scratch_end());
            require(ores_string_region_scratch_end());
            ctx.scratch = false;
        }
        require(ores_record_region_root_detach(ctx.records));
        require(ores_record_region_root_drop(ctx.records));
        ctx.records = nullptr;
        require(ores_string_region_end() == 0);
        std::free(ctx.storage);
        ctx.storage = nullptr;
        if (ctx.retained.execution_id) {
            require(ores_native_actor_scheduler_complete_retained_data(scheduler, ctx.retained));
            ctx.retained = {};
        }
        source_exit = success ? ctx.exit_code : 1;
        root_done.store(true, std::memory_order_release);
        stop_requested.store(true, std::memory_order_release);
        notify_control();
        done_condition.notify_all();
    }
    void source_root_turn(bool resume, OresNativeWakeOutcome wake_outcome = ORES_NATIVE_WAKE_READY) {
        auto& ctx = root_context;
        require(current_source_root == nullptr);
        current_source_root = &ctx;
        require(source_root_authorized());
        if (resume) {
            require(ores_string_region_attach(&ctx.strings));
            require(ores_record_region_root_attach(ctx.records));
            ctx.resumed = ctx.staged;
            ctx.staged = RootAwait::none;
            ctx.park_ticket = {};
        } else {
            require(ores_string_region_begin(0) == 0);
            require(ores_record_region_root_create(&ctx.records));
            require(ores_record_region_root_attach(ctx.records));
        }
        if (resume && wake_outcome != ORES_NATIVE_WAKE_READY && ctx.resumed != RootAwait::response) {
            retire_root(external_stop.load(std::memory_order_acquire));
        } else {
            const auto status = resume ? oreslang_source_http_main_resume(&ctx, ctx.resume_pc)
                : oreslang_source_http_main_init(&ctx);
            if (status == ORES_SOURCE_HTTP_ROOT_SUSPENDED && ctx.staged != RootAwait::none) park_source_root();
            else retire_root(status == ORES_SOURCE_HTTP_ROOT_COMPLETED && ctx.staged == RootAwait::none);
        }
        current_source_root = nullptr;
    }
    int source_serve(OresSourceHttpHandleV1 handle, std::int64_t receiver, std::int64_t lanes,
            OresSourceHttpServeStepV1 step, OresSourceHttpServeRetireV1 retire, OresSourceHttpHandleV1* out) {
        if (!root_server_matches(handle) || current_source_root != &root_context || !receiver || !out || !step || !retire
                || serve_running || root_context.response_future || root_context.scratch) return ORES_HTTP_DENIED;
        if (lanes <= 0 || lanes > static_cast<std::int64_t>(serve_lanes.size())) return ORES_HTTP_THROW;
        serve_step = step;
        serve_retire = retire;
        serve_receiver = receiver;
        serve_lane_count = static_cast<std::size_t>(lanes);
        serve_running = true;
        serve_failed = false;
        root_context.response_future = new_handle();
        root_context.future_kind = RootFuture::serve;
        *out = root_context.response_future;
        return ORES_HTTP_OK;
    }
    bool source_serve_done() const { return !serve_running; }
    bool source_serve_success() const { return !serve_failed; }
    int root_parent_storage(OresSourceHttpRootContextV1* ctx, std::uint64_t bytes, std::uint64_t alignment, void** out) {
        if (!source_root_authorized() || ctx != current_source_root || !ctx->lane_index || !out
                || !root_context.storage || root_context.storage_size != bytes || root_context.storage_alignment != alignment)
            return ORES_HTTP_DENIED;
        *out = root_context.storage;
        return ORES_HTTP_OK;
    }
    void pump_serve() {
        if (!serve_running) return;
        require(ores_native_actor_scheduler_is_current_actor(scheduler, source_root));
        std::size_t active = 0;
        for (std::size_t i = 0; i < serve_lane_count; ++i) {
            auto& ctx = serve_lanes[i];
            if (ctx.lane_active && ctx.lane_finished && ctx.response_done.load(std::memory_order_acquire)) ctx.lane_active = false;
            if (ctx.lane_active) { ++active; continue; }
            if (transport_done.load(std::memory_order_acquire)) continue;
            std::uint64_t slot;
            if (!root_accept_queue.try_pop(slot)) continue;
            require(!ctx.storage && !ctx.record_scratch && !ctx.string_scratch && !ctx.retained.execution_id);
            ctx.lane_active = true;
            ctx.lane_finished = ctx.client_fault = false;
            ctx.retiring = false;
            ctx.staged = ctx.resumed = RootAwait::none;
            ctx.resume_pc = 0;
            ctx.server_handle = root_context.server_handle;
            ctx.exchange_slot = static_cast<std::size_t>(slot);
            ctx.exchange_handle = new_handle();
            ctx.exchange_moved = ctx.streaming = ctx.scratch = false;
            ctx.response_future = 0; ctx.future_kind = RootFuture::none; ctx.future_bytes.clear();
            ctx.body_offset = 0; ctx.output.clear(); ctx.output_channel = 0;
            ctx.response_done.store(true, std::memory_order_release);
            ++active;
            require(ores_native_actor_scheduler_try_send(scheduler, source_root, ctx.lane_index) == ORES_NATIVE_SEND_ACCEPTED);
        }
        if (!active && source_shutdown_done()) {
            serve_running = false;
            serve_step = nullptr;
            serve_retire = nullptr;
            publish_root_wait(root_context, RootAwait::serve, ORES_NATIVE_WAKE_READY);
        }
    }
    void source_lane_turn(OresSourceHttpRootContextV1& ctx, bool resume,
            OresNativeWakeOutcome outcome = ORES_NATIVE_WAKE_READY) {
        require(serve_running && ctx.lane_active && !ctx.lane_finished && current_source_root == nullptr);
        current_source_root = &ctx;
        require(source_root_authorized());
        require(ores_string_region_attach(&root_context.strings));
        require(ores_record_region_root_attach(root_context.records));
        if (resume) {
            ctx.resumed = ctx.staged;
            ctx.staged = RootAwait::none;
            ctx.park_ticket = {};
            if (ctx.scratch) {
                require(ores_record_region_scratch_attach(&ctx.record_scratch));
                require(ores_string_region_scratch_attach(&ctx.string_scratch));
            }
        } else {
            require(source_request_begin() == ORES_HTTP_OK);
        }
        const auto status = !resume || outcome == ORES_NATIVE_WAKE_READY || ctx.resumed == RootAwait::response
            ? serve_step(&ctx, serve_receiver, ctx.exchange_handle, resume ? ctx.resume_pc : 0)
            : ORES_SOURCE_HTTP_ROOT_FAILED;
        if (status == ORES_SOURCE_HTTP_ROOT_SUSPENDED && ctx.staged != RootAwait::none) {
            park_source_root();
        } else {
            const bool success = status == ORES_SOURCE_HTTP_ROOT_COMPLETED && ctx.staged == RootAwait::none;
            ctx.retiring = true;
            discard_root_exchange();
            serve_retire(&ctx);
            if (ctx.scratch) {
                require(ores_record_region_scratch_end());
                require(ores_string_region_scratch_end());
                ctx.scratch = false;
            }
            require(ores_record_region_root_detach(root_context.records));
            root_context.strings = ores_string_region_detach(64u * 1024 * 1024, 65536);
            require(root_context.strings != nullptr);
            std::free(ctx.storage);
            ctx.storage = nullptr;
            ctx.storage_size = ctx.storage_alignment = 0;
            if (ctx.retained.execution_id) {
                require(ores_native_actor_scheduler_complete_retained_data(scheduler, ctx.retained));
                ctx.retained = {};
            }
            ctx.lane_finished = true;
            if (!success && !ctx.client_fault) {
                serve_failed = true;
                stop_requested.store(true, std::memory_order_release);
                notify_control();
            }
        }
        current_source_root = nullptr;
        pump_serve();
    }
    bool root_can_respond(OresSourceHttpHandleV1 exchange) const {
        return source_root_authorized() && exchange && exchange == current_source_root->exchange_handle
            && !current_source_root->exchange_moved && !current_source_root->streaming;
    }
    bool root_server_matches(OresSourceHttpHandleV1 handle) const {
        return source_root_authorized() && handle && handle == root_context.server_handle;
    }
    SourceHttpHandler* find_handler(OresSourceHttpHandleV1 handle) {
        if (!source_root_authorized() || !handle) return nullptr;
        for (auto& handler : root_context.handlers) if (handler.handle == handle) return &handler;
        return nullptr;
    }
    void mark_root_reply(Connection& c, OresSourceHttpRootContextV1& ctx) {
        std::lock_guard<std::mutex> lock(root_wait_mutex);
        const auto generation = ctx.response_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
        require(generation != 0);
        ctx.response_done.store(false, std::memory_order_release);
        c.root_reply_owner = &ctx;
        c.root_reply_generation = generation;
    }
    void finish_root_reply(Connection& c, OresNativeWakeOutcome outcome) {
        auto* ctx = c.root_reply_owner;
        require(ctx != nullptr);
        std::lock_guard<std::mutex> lock(root_wait_mutex);
        if (ctx->response_generation.load(std::memory_order_acquire) != c.root_reply_generation) return;
        ctx->response_outcome.store(outcome, std::memory_order_release);
        ctx->response_done.store(true, std::memory_order_release);
        if (ctx->wait_kind == RootAwait::response) {
            const auto ticket = ctx->wait_ticket;
            ctx->wait_ticket = {};
            ctx->wait_kind = RootAwait::none;
            require(ores_native_actor_scheduler_publish_wake(scheduler, ticket, outcome) == ORES_NATIVE_WAKE_PUBLISHED);
        }
    }
    void respond_root(int status, std::string_view content_type, std::string_view body) {
        auto& ctx = *current_source_root;
        require(root_can_respond(ctx.exchange_handle));
        auto& c = connections[ctx.exchange_slot];
        require(c.exchange.enqueue(source_root));
        const auto token = c.exchange.token();
        require(c.exchange.claim(token));
        c.root_reply = true;
        c.wire_final = true;
        c.status = status;
        c.started = now();
        c.output = response(status, c.close, body, content_type, false, 0, c.response_headers,
            std::string_view(c.input).substr(0, c.request.method_size) == "HEAD");
        c.finished = now();
        ctx.exchange_moved = true;
        mark_root_reply(c, ctx);
        require(c.exchange.complete(token));
        require(completions.try_push((token.generation << 10) | ctx.exchange_slot));
        notify_control();
    }
    void abort_root() {
        auto& ctx = *current_source_root;
        require(source_root_authorized() && ctx.exchange_handle && !ctx.exchange_moved);
        auto& c = connections[ctx.exchange_slot];
        if (!ctx.streaming) {
            require(c.exchange.enqueue(source_root));
            require(c.exchange.claim(c.exchange.token()));
        }
        const auto token = c.exchange.token();
        c.root_reply = true;
        c.wire_final = true;
        ctx.streaming = false;
        c.aborted = true;
        c.close = true;
        c.started = c.finished = now();
        ctx.exchange_moved = true;
        mark_root_reply(c, ctx);
        require(c.exchange.complete(token));
        require(completions.try_push((token.generation << 10) | ctx.exchange_slot));
        notify_control();
    }
#endif
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
    void source_reclaim_workers() {
        require(ores_native_actor_scheduler_is_current_actor(scheduler, source_root));
        for (auto& a : actors) {
            if (!(a.fresh && a.reserved) && !a.failed_init.load(std::memory_order_acquire)) continue;
            if (!a.wire_done.load(std::memory_order_acquire)) continue;
            if (a.reclaim_pending) {
                if (!a.reclaim_ready.exchange(false, std::memory_order_acquire)) continue;
                a.reclaim_pending = false;
            } else {
                if (!ores_native_actor_scheduler_poll_done(worker_scheduler(a), a.ref)) continue;
                if (a.worker_pool) {
                    a.reclaim_pending = true;
                    auto& domain = a.worker_pool == source_private.scheduler ? source_private : source_shared;
                    require(a.worker_pool == domain.scheduler);
                    require(domain.reclaim_queue.try_push(a.index));
                    notify_worker_control(domain);
                    continue;
                }
                reclaim_worker(a);
            }
            a.ref = {};
            a.reserved = false;
            a.failed_init.store(false, std::memory_order_release);
        }
    }
    bool allocate_worker(SourceHttpHandler& handler, std::size_t& index) {
        if (allocated_workers >= actors.size()) return false;
        auto& a = actors[allocated_workers];
        if (handler.descriptor->execution_domain == ORES_SOURCE_HTTP_ISOLATED) {
            a.worker_pool = source_private.scheduler;
            a.pool_supervisor = source_private.supervisor;
        } else if (carrier_profile.split()) {
            a.worker_pool = source_shared.scheduler;
            a.pool_supervisor = source_shared.supervisor;
        }
        a.descriptor = handler.descriptor;
#if defined(ATTO_HTTP_ACTOR_UPGRADE)
        a.slot.type.store(upgrades->type({a.descriptor->name_utf8, static_cast<std::size_t>(a.descriptor->name_bytes)}), std::memory_order_release);
#endif
        a.fresh = !handler.pool_size;
        index = allocated_workers++;
        handler.slots.push_back(index);
        return true;
    }
    int source_dispatch(SourceHttpHandler& handler, OresSourceHttpHandleV1 exchange) {
        if (!root_can_respond(exchange)) return ORES_HTTP_DENIED;
        auto& ctx = *current_source_root;
        auto& c = connections[ctx.exchange_slot];
        std::size_t index = actors.size();
        if (handler.pool_size) {
            if (handler.slots.size() < handler.pool_size) {
                if (!allocate_worker(handler, index)) return ORES_HTTP_THROW;
            } else {
                index = handler.slots[handler.next_slot++ % handler.slots.size()];
#if defined(ATTO_HTTP_ACTOR_UPGRADE)
                // An actor that has to change its code first finishes what it
                // began, such as a tunnel. Give new requests to the others.
                auto least = upgrade_load(actors[index]);
                for (std::size_t i = 1; least && i < handler.slots.size(); ++i) {
                    const auto other = handler.slots[(handler.next_slot + i - 1) % handler.slots.size()];
                    if (const auto load = upgrade_load(actors[other]); load < least) { least = load; index = other; }
                }
#endif
            }
        } else {
            for (auto slot : handler.slots) if (!actors[slot].reserved) { index = slot; break; }
            if (index == actors.size() && !allocate_worker(handler, index)) return ORES_HTTP_THROW;
        }
        auto& a = actors[index];
        if (a.failed_init.load(std::memory_order_acquire)) return ORES_HTTP_THROW;
        bool created = !a.ref.scheduler_domain;
        if (created) spawn_worker(a);
        if (a.fresh) { a.reserved = true; a.wire_done.store(false, std::memory_order_release); }
        c.actor = index;
        c.metadata.mailbox_admitted_ns = now();
        if (!c.exchange.enqueue(a.ref)) return ORES_HTTP_DENIED;
        const auto token = c.exchange.token();
        require(token.generation <= (UINT64_MAX >> 10));
        const auto status = ores_native_actor_scheduler_try_send(worker_scheduler(a), a.ref,
            (token.generation << 10) | ctx.exchange_slot);
        if (status != ORES_NATIVE_SEND_ACCEPTED) {
            require(c.exchange.rollback(token));
            if (a.fresh) a.reserved = false;
            return status == ORES_NATIVE_SEND_MAILBOX_FULL ? ORES_HTTP_THROW : ORES_HTTP_DENIED;
        }
        ctx.exchange_moved = true;
        if (created) ++handler.created; else ++handler.reused;
        return ORES_HTTP_OK;
    }
#if defined(ATTO_HTTP_ACTOR_UPGRADE)
    // Requests that this actor must finish or start before it can change its
    // code. Zero if it runs the wanted code already.
    std::size_t upgrade_load(const Actor& a) const {
        return !a.ref.scheduler_domain || a.slot.code.load(std::memory_order_acquire) == a.wanted() ? 0
            : ores_native_actor_scheduler_data_load(worker_scheduler(a), a.ref);
    }
    // At the start of a receive. Code changes only while no receive of the old
    // code runs or is suspended. Otherwise this one still runs on the old code,
    // and the mailbox waits until all of them have ended.
    void adopt_code(Actor& a) {
        const auto* wanted = a.wanted();
        if (wanted == a.descriptor && !a.draining) return;
        auto* pool = worker_scheduler(a);
        const bool busy = wanted != a.descriptor && ores_native_actor_scheduler_retained_data_count(pool, a.ref);
        if (!busy) {
            a.descriptor = wanted;
            a.slot.code.store(wanted, std::memory_order_release);
        }
        if (busy != a.draining) require(ores_native_actor_scheduler_drain_receives(pool, busy));
        a.draining = busy;
    }
#endif
    int source_handler(std::string_view name, OresSourceHttpHandleV1* out) {
        if (!source_root_authorized() || !out || root_context.handlers.size() >= 256) return ORES_HTTP_DENIED;
        for (const auto& descriptor : descriptors) {
            if (std::string_view(descriptor.name_utf8, descriptor.name_bytes) != name) continue;
            SourceHttpHandler handler;
            handler.handle = new_handle();
            handler.descriptor = &descriptor;
            root_context.handlers.push_back(std::move(handler));
            *out = root_context.handlers.back().handle;
            return ORES_HTTP_OK;
        }
        return ORES_HTTP_THROW;
    }
    bool source_client_configure(std::string_view origin, http_client::Limits limits, http_client::Error& error) {
        if (!source_root_authorized() || current_source_root != &root_context || root_context.server_handle) return false;
        if (!client_pool.configure(origin, limits, error)) return false;
        client_configured = true;
        return true;
    }
    int source_listen(std::string_view host, std::int64_t port, std::int64_t backlog,
            std::int64_t body_limit, std::int64_t timeout, OresSourceHttpHandleV1* out, bool proxy = false) {
        if (!source_root_authorized() || !out || root_context.server_handle) return ORES_HTTP_DENIED;
        if (host != "127.0.0.1" || port < 0 || port > 65535 || backlog <= 0 || backlog > INT32_MAX
                || body_limit <= 0 || body_limit > 16 * 1024 * 1024 || timeout <= 0 || timeout > INT64_MAX / 1000000) return ORES_HTTP_THROW;
        if ((client_configured || !listener_grants.empty()) && !listener_grants.count(static_cast<unsigned>(port))) return ORES_HTTP_THROW;
        try { open_listener(static_cast<unsigned>(port), static_cast<std::size_t>(backlog)); }
        catch (const std::system_error&) { listener.close(); return ORES_HTTP_THROW; }
        max_body = static_cast<std::size_t>(body_limit);
        proxy_targets = proxy;
        request_timeout_ns = static_cast<std::uint64_t>(timeout) * 1000000;
        root_context.server_handle = new_handle();
        *out = root_context.server_handle;
        listener_ready.store(true, std::memory_order_release);
        notify_control();
        return ORES_HTTP_OK;
    }
    int source_accept(OresSourceHttpHandleV1 server, std::int64_t pc) {
        if (!root_server_matches(server) || current_source_root != &root_context || root_context.exchange_handle || root_context.scratch || serve_running) return ORES_HTTP_AWAIT_DENIED;
        if (root_accept_queue.has_ready()) return ORES_HTTP_AWAIT_READY;
        if (!stage_root_wait(RootAwait::accept, pc)) return ORES_HTTP_AWAIT_DENIED;
        return ORES_HTTP_AWAIT_PARKED;
    }
    int source_accept_result(OresSourceHttpHandleV1 server, OresSourceHttpHandleV1* out) {
        if (!root_server_matches(server) || current_source_root != &root_context || !out || root_context.exchange_handle || serve_running) return ORES_HTTP_DENIED;
        std::uint64_t slot;
        if (!root_accept_queue.try_pop(slot)) return ORES_HTTP_THROW;
        root_context.exchange_slot = static_cast<std::size_t>(slot);
        root_context.exchange_handle = new_handle();
        root_context.exchange_moved = false;
        root_context.streaming = false;
        root_context.body_offset = 0;
        *out = root_context.exchange_handle;
        return ORES_HTTP_OK;
    }
    int source_request_begin() {
        auto& ctx = *current_source_root;
        if (!source_root_authorized() || ctx.retiring) return ORES_HTTP_DENIED;
        if (ctx.scratch) return ctx.lane_index ? ORES_HTTP_OK : ORES_HTTP_DENIED;
        if (!ores_record_region_scratch_begin()) return ORES_HTTP_DENIED;
        if (!ores_string_region_scratch_begin()) { (void)ores_record_region_scratch_end(); return ORES_HTTP_DENIED; }
        ctx.scratch = true;
        return ORES_HTTP_OK;
    }
    int source_request_end() {
        auto& ctx = *current_source_root;
        if (!source_root_authorized() || ctx.retiring) return ORES_HTTP_DENIED;
        if (!ctx.scratch) return ctx.lane_index ? ORES_HTTP_OK : ORES_HTTP_DENIED;
        discard_root_exchange();
        ctx.exchange_handle = 0;
        ctx.response_future = 0;
        ctx.future_kind = RootFuture::none;
        ctx.future_bytes.clear();
        ctx.scratch = false;
        ctx.exchange_moved = false;
        const auto record_ok = ores_record_region_scratch_end();
        const auto string_ok = ores_string_region_scratch_end();
        return record_ok && string_ok ? ORES_HTTP_OK : ORES_HTTP_DENIED;
    }
    Connection* source_exchange(OresSourceHttpHandleV1 exchange, bool writable = false) {
        if (!source_root_authorized() || !exchange || exchange != current_source_root->exchange_handle
                || current_source_root->exchange_moved) return nullptr;
        if (writable && (current_source_root->retiring || current_source_root->streaming)) return nullptr;
        return &connections[current_source_root->exchange_slot];
    }
    int source_stream(OresSourceHttpHandleV1 handle, NativeHttpWireAction action, int status,
            std::string_view type, std::string_view bytes, OresSourceHttpHandleV1* out) {
        auto& ctx = *current_source_root;
        if (!source_root_authorized() || !out || ctx.retiring || !handle || handle != ctx.exchange_handle
                || ctx.exchange_moved || ctx.response_future) return ORES_HTTP_DENIED;
        const bool start = action == NativeHttpWireAction::stream_start;
        if (start == ctx.streaming) return ORES_HTTP_DENIED;
        auto& c = connections[ctx.exchange_slot];
        if (start) {
            require(c.exchange.enqueue(source_root));
            require(c.exchange.claim(c.exchange.token()));
            ctx.streaming = true;
            c.root_reply = true;
            c.status = status;
            c.started = now();
        }
        const auto token = c.exchange.token();
        const bool head = std::string_view(c.input).substr(0, c.request.method_size) == "HEAD";
        c.sent = 0;
        c.wire_final = action == NativeHttpWireAction::stream_finish;
        if (start) c.output = chunked_response_headers(status, c.close, type, c.response_headers, head);
        else if (c.wire_final) {
            c.output = head ? std::string{} : "0\r\n\r\n";
            ctx.exchange_moved = true;
            ctx.streaming = false;
            require(c.exchange.complete(token));
        } else c.output = head ? std::string{} : chunk_frame(bytes);
        c.finished = now();
        ctx.response_future = new_handle();
        ctx.future_kind = RootFuture::response;
        *out = ctx.response_future;
        mark_root_reply(c, ctx);
        require(completions.try_push((token.generation << 10) | ctx.exchange_slot));
        notify_control();
        return ORES_HTTP_OK;
    }
    bool source_shutdown_start(OresSourceHttpHandleV1 server, std::int64_t timeout) {
        if (!root_server_matches(server) || timeout < 0 || (current_source_root->exchange_handle && !current_source_root->exchange_moved)) return false;
        close_root_admission();
        std::int64_t unset = -1;
        (void)drain_timeout_ms.compare_exchange_strong(unset, timeout, std::memory_order_acq_rel);
        stop_requested.store(true, std::memory_order_release);
        notify_control();
        return true;
    }
    int source_shutdown(OresSourceHttpHandleV1 server, std::int64_t timeout, std::int64_t pc) {
        if (!source_shutdown_start(server, timeout)) return ORES_HTTP_AWAIT_DENIED;
        if (source_shutdown_done()) return ORES_HTTP_AWAIT_READY;
        return stage_root_wait(RootAwait::shutdown, pc) ? ORES_HTTP_AWAIT_PARKED : ORES_HTTP_AWAIT_DENIED;
    }
    int source_shutdown_future(OresSourceHttpHandleV1 server, std::int64_t timeout, OresSourceHttpHandleV1* out) {
        if (!source_root_authorized() || !out || current_source_root->response_future || !source_shutdown_start(server, timeout)) return ORES_HTTP_DENIED;
        current_source_root->response_future = new_handle();
        current_source_root->future_kind = RootFuture::shutdown;
        *out = current_source_root->response_future;
        return ORES_HTTP_OK;
    }
    int source_println(std::string_view text, std::int64_t pc, int channel = 1) {
        auto& ctx = *current_source_root;
        if (!source_root_authorized() || !ctx.output.empty() || ctx.output_channel || text.size() > 65536
                || !stage_root_wait(RootAwait::output, pc)) return ORES_HTTP_AWAIT_DENIED;
        ctx.output = text;
        ctx.output += '\n';
        ctx.output_channel = channel;
        return ORES_HTTP_AWAIT_PARKED;
    }
    std::uint64_t source_active() const { return source_active_count.load(std::memory_order_acquire); }
    std::uint64_t source_accepted() const { return source_accepted_count.load(std::memory_order_acquire); }
    std::uint64_t source_completed() const { return source_completed_count.load(std::memory_order_acquire); }
    std::uint64_t source_rejected() const { return source_rejected_count.load(std::memory_order_acquire); }
    std::uint64_t source_peak_active() const { return source_peak_count.load(std::memory_order_acquire); }
    unsigned source_port() const { return bound_port; }
    bool source_shutdown_done() const {
        return transport_done.load(std::memory_order_acquire) || drain_expired.load(std::memory_order_acquire);
    }
    bool source_response_done() const { return current_source_root->response_done.load(std::memory_order_acquire); }
    OresNativeWakeOutcome source_response_outcome() const { return current_source_root->response_outcome.load(std::memory_order_acquire); }
#endif
    void open_listener(unsigned port, std::size_t capacity) {
        require(listener.get() < 0 && capacity > 0 && capacity <= static_cast<std::size_t>(INT32_MAX));
        listener_capacity = capacity;
        listener.set(::socket(AF_INET, SOCK_STREAM, 0));
        system_check(listener.get() >= 0, "socket"); nonblocking(listener.get());
        int one = 1;
        system_check(::setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0, "SO_REUSEADDR");
        sockaddr_in address{}; address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(static_cast<std::uint16_t>(port));
        system_check(::bind(listener.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0, "bind");
        system_check(::listen(listener.get(), static_cast<int>(std::min(capacity, max_connections))) == 0, "listen");
        socklen_t length = sizeof(address);
        system_check(::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&address), &length) == 0, "getsockname");
        bound_port = ntohs(address.sin_port);
    }
#if defined(ATTO_HTTP_ACTOR_UPGRADE)
    void serve_operator(int socket) {
        std::vector<oreslang::runtime::HttpActorSlot*> slots;
        for (auto& a : actors) slots.push_back(&a.slot);
        upgrades->serve(socket, std::move(slots));
    }
    void serve_deploys(const std::string& path, const std::string& service) {
        std::vector<oreslang::runtime::HttpActorSlot*> slots;
        for (auto& a : actors) slots.push_back(&a.slot);
        upgrades->serve_deploys(path, service, std::move(slots));
    }
#endif
    ~Server() {
#if defined(ATTO_HTTP_ACTOR_UPGRADE)
        upgrades->stop();
#endif
        if (vm) {
            require(ores_native_vm_close(vm));
            vm = nullptr;
            scheduler = nullptr;
        }
        for (auto& a : actors) {
            if (a.worker_pool && !source_root_mode) {
                ores_native_actor_scheduler_retire(a.worker_pool);
                require(ores_native_actor_scheduler_drain(a.worker_pool));
                require(ores_native_actor_scheduler_try_destroy(a.worker_pool));
            }
            retire_heap(a);
        }
    }
    OresNativeActorScheduler* worker_scheduler(const Actor& a) const {
        return a.worker_pool ? a.worker_pool : scheduler;
    }
    OresNativeActorRef worker_supervisor(const Actor& a) const {
        return a.worker_pool ? a.pool_supervisor : source_root_mode ? source_root : transport;
    }
    void spawn_worker(Actor& a) {
        auto* pool = worker_scheduler(a);
#if defined(ATTO_HTTP_ACTOR_UPGRADE)
        a.descriptor = a.wanted();
        a.draining = false;
        a.slot.code.store(a.descriptor, std::memory_order_release);
#endif
        require(a.descriptor != nullptr);
        const std::size_t limit = a.fresh || a.descriptor->receive_mode == ORES_SOURCE_HTTP_SERIAL
            ? 1 : ORES_NATIVE_WAKE_CREDITS_PER_ACTOR - 1;
        a.ref = ores_native_actor_scheduler_spawn_with_receive_limit(
            pool, a.worker_pool && !source_root_mode ? 0 : a.index, limit);
        require(a.ref.scheduler_domain != 0);
        if (source_root_mode || a.fresh || a.worker_pool)
            require(ores_native_actor_scheduler_bind_supervisor(pool, worker_supervisor(a), a.ref));
    }
    void reclaim_worker(Actor& a) {
#if defined(ATTO_HTTP_ACTOR_UPGRADE)
        a.slot.code.store(nullptr, std::memory_order_release);
#endif
        retire_heap(a);
        require(ores_native_actor_scheduler_reclaim_stopped_leaf_v1(
            worker_scheduler(a), worker_supervisor(a), a.ref));
    }
    bool queue_output(int channel, OresNativeActorScheduler* target, OresNativeWakeTicket wake,
            std::string bytes, OresSourceHttpRootContextV1* root) {
        if (!source_root_mode || channel < 1 || channel > 2 || bytes.size() > 65537) return false;
        auto item = std::unique_ptr<OutputItem>(new (std::nothrow) OutputItem{target, wake, std::move(bytes), 0, root});
        if (!item || !output_lanes[static_cast<std::size_t>(channel - 1)].pending.try_push(item.get())) return false;
        (void)item.release();
        notify_control();
        return true;
    }
    void finish_output(OutputLane& lane, OresNativeWakeOutcome outcome) {
        require(lane.active != nullptr);
        auto item = std::move(lane.active);
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
        if (item->root) {
            std::lock_guard<std::mutex> lock(root_wait_mutex);
            auto& ctx = *item->root;
            if (ctx.wait_kind == RootAwait::output && same_io(ctx.wait_ticket, item->wake)) {
                ctx.wait_ticket = {};
                ctx.wait_kind = RootAwait::none;
                require(ores_native_actor_scheduler_publish_wake(item->target, item->wake, outcome) == ORES_NATIVE_WAKE_PUBLISHED);
            }
            return;
        }
#endif
        const auto result = ores_native_actor_scheduler_publish_wake(item->target, item->wake, outcome);
        require(result == ORES_NATIVE_WAKE_PUBLISHED || result == ORES_NATIVE_WAKE_TARGET_RETIRED
            || result == ORES_NATIVE_WAKE_PRODUCER_RETIRED);
    }
    void flush_outputs() {
        for (std::size_t channel = 0; channel < output_lanes.size(); ++channel) {
            auto& lane = output_lanes[channel];
            if (lane.watch.slot_generation) continue;
            const int fd = static_cast<int>(channel) + STDOUT_FILENO;
            for (std::size_t attempt = 0; attempt < 16; ++attempt) {
                if (!lane.active) {
                    OutputItem* item = nullptr;
                    if (!lane.pending.try_pop(item)) break;
                    lane.active.reset(item);
                }
                auto& item = *lane.active;
                const auto n = ::write(fd, item.bytes.data() + item.offset, item.bytes.size() - item.offset);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        require(lane.generation != UINT64_MAX);
                        lane.watch = arm_io(transport, output_slot + channel, ++lane.generation, fd, ORES_NATIVE_IO_WRITABLE, false);
                        break;
                    }
                    finish_output(lane, ORES_NATIVE_WAKE_FAILED);
                    continue;
                }
                if (!n) { finish_output(lane, ORES_NATIVE_WAKE_FAILED); continue; }
                item.offset += static_cast<std::size_t>(n);
                if (item.offset == item.bytes.size()) finish_output(lane, ORES_NATIVE_WAKE_READY);
            }
            if (!lane.watch.slot_generation && (lane.active || lane.pending.has_ready())) notify_control();
        }
    }
    template<bool isolated> SourceWorkerDomain& source_domain() {
        return isolated ? source_private : source_shared;
    }
    template<bool isolated> void configure_source_worker_domain(std::size_t count) {
        auto& domain = source_domain<isolated>();
        domain.scheduler = ores_native_vm_host_scheduler(vm,
            isolated ? ORES_NATIVE_VM_TRUSTED_PRIVATE : ORES_NATIVE_VM_SHARED);
        require(domain.scheduler != nullptr);
        require(ores_native_actor_scheduler_configure_retained_cleanup(domain.scheduler, source_worker_cancel<isolated>));
        require(ores_native_actor_scheduler_configure_timers(domain.scheduler, max_connections + 1));
        require(ores_native_actor_scheduler_configure_io(domain.scheduler, max_connections + 1));
        domain.supervisor = ores_native_actor_scheduler_spawn(domain.scheduler, count);
        require(domain.supervisor.scheduler_domain != 0);
    }
    void notify_worker_control(SourceWorkerDomain& domain) {
        if (!domain.control_queued.exchange(true, std::memory_order_acq_rel))
            require(ores_native_actor_scheduler_publish_control(domain.scheduler, domain.supervisor, 0));
    }
    template<bool isolated> static void source_worker_control(void* raw, std::size_t slot, std::uint64_t payload) {
        auto& s = *static_cast<Server*>(raw);
        auto& domain = s.source_domain<isolated>();
        require(slot == s.actors.size() && payload == 0);
        require(ores_native_actor_scheduler_is_current_actor(domain.scheduler, domain.supervisor));
        // An exchange, not a store: a notifier that still saw true relies on
        // this turn seeing the work it published before.
        (void)domain.control_queued.exchange(false, std::memory_order_acq_rel);
        std::size_t index;
        for (std::size_t count = 0; count < 64 && domain.reclaim_queue.try_pop(index); ++count) {
            auto& a = s.actors.at(index);
            require(a.worker_pool == domain.scheduler);
            s.reclaim_worker(a);
            domain.reclaim_turns.fetch_add(1, std::memory_order_relaxed);
            a.reclaim_ready.store(true, std::memory_order_release);
        }
        if (domain.reclaim_queue.has_ready()) s.notify_worker_control(domain);
        s.notify_control();
    }
    template<bool isolated> static void source_worker_panic(void* raw, std::size_t slot, OresNativeActorTerminalFailure failure) {
        auto& s = *static_cast<Server*>(raw);
        require(slot == s.actors.size() && failure.child.actor_slot < s.actors.size());
        require(ores_native_actor_scheduler_is_current_actor(s.source_domain<isolated>().scheduler,
            s.source_domain<isolated>().supervisor));
        // Source startup and receive failures are contained by the exchange
        // admission path. An unexpected scheduler-level failure is fatal so
        // no stale actor capability can be recycled.
        std::abort();
    }
    template<bool isolated> static void source_worker_deliver(void* raw, std::size_t slot, std::uint64_t payload) {
        auto& s = *static_cast<Server*>(raw);
        require(slot < s.actors.size() && s.actors[slot].worker_pool == s.source_domain<isolated>().scheduler);
        deliver(raw, slot, payload);
    }
    template<bool isolated> static void source_worker_wake(void* raw, std::size_t slot, OresNativeWakeTicket ticket, OresNativeWakeOutcome outcome) {
        auto& s = *static_cast<Server*>(raw);
        require(slot < s.actors.size() && s.actors[slot].worker_pool == s.source_domain<isolated>().scheduler);
        resume_response(raw, slot, ticket, outcome);
    }
    template<bool isolated> static int source_worker_cancel(void* raw, std::size_t slot, OresNativeRetainedDataTicket ticket) {
        auto& s = *static_cast<Server*>(raw);
        require(slot < s.actors.size() && s.actors[slot].worker_pool == s.source_domain<isolated>().scheduler);
        return cancel_response(raw, slot, ticket);
    }
    static void private_deliver(void* raw, std::size_t slot, std::uint64_t payload) {
        auto& a = *static_cast<Actor*>(raw);
        require(slot == 0);
        deliver(a.owner, a.index, payload);
    }
    static void private_control(void* raw, std::size_t slot, std::uint64_t payload) {
        auto& a = *static_cast<Actor*>(raw);
        require(slot == 1 && payload == 0);
        require(ores_native_actor_scheduler_is_current_actor(a.worker_pool, a.pool_supervisor));
        a.owner->reclaim_worker(a);
        a.owner->private_control_turns.fetch_add(1, std::memory_order_relaxed);
        a.reclaim_ready.store(true, std::memory_order_release);
        a.owner->notify_control();
    }
    static void private_panic(void*, std::size_t, OresNativeActorTerminalFailure) {
        // This hosted profile has no typed guest panic branch. Never let
        // a failed actor be silently recycled as a normal response.
        std::abort();
    }
    static void private_wake(void* raw, std::size_t slot, OresNativeWakeTicket ticket,
                            OresNativeWakeOutcome outcome) {
        auto& a = *static_cast<Actor*>(raw);
        require(slot == 0);
        resume_response(a.owner, a.index, ticket, outcome);
    }
    static int private_cancel(void* raw, std::size_t slot, OresNativeRetainedDataTicket ticket) {
        auto& a = *static_cast<Actor*>(raw);
        require(slot == 0);
        return cancel_response(a.owner, a.index, ticket);
    }
    static void retire_heap(Actor& actor) {
        for (auto& waiting : actor.response_waits) {
            require(!waiting.retained.execution_id && !waiting.invocation);
            waiting = {};
        }
        if (!actor.heap) return;
        require(ores_logical_frames_v1_close(actor.frames));
        ores_actor_i64_heap_retire(actor.heap);
        require(ores_actor_i64_heap_try_destroy(actor.heap));
        actor.frames = nullptr;
        actor.heap = nullptr;
    }
    static int cancel_response(void* raw, std::size_t index, OresNativeRetainedDataTicket ticket) {
        auto& s = *static_cast<Server*>(raw);
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
        if (index == s.source_root.actor_slot) return 0;
#endif
        auto& a = s.actors.at(index);
        for (auto& waiting : a.response_waits) {
            if (waiting.retained.execution_id == ticket.execution_id
                    && waiting.retained.slot == ticket.slot
                    && waiting.retained.slot_generation == ticket.slot_generation) {
                ++a.abandoned_receives;
                ++a.cleanup_turns;
                if (waiting.deadline != ReceiveDeadline::none) {
                    a.deadline_waiting.store(false, std::memory_order_release);
                    (void)ores_native_actor_scheduler_cancel_wake_timer(s.worker_scheduler(a), waiting.wake);
                    auto& c = s.connections[waiting.payload & 1023u];
                    c.close = true;
                    if (waiting.deadline == ReceiveDeadline::linger) {
                        require(s.post_response_completions.try_push(waiting.payload));
                        s.notify_control();
                    } else s.publish_guest_result(a, c, waiting.payload, false, false, {}, {}, 504);
                    waiting.deadline = ReceiveDeadline::none;
                } else if (waiting.invocation) {
                    (void)ores_native_actor_scheduler_cancel_wake_timer(
                        s.worker_scheduler(a), waiting.wake);
                    const auto payload = waiting.payload;
                    auto& c = s.connections[payload & 1023u];
                    require(c.busy && c.actor == a.index
                        && c.exchange.token().generation == (payload >> 10));
                    waiting.invocation->cancel_client();
                    waiting.invocation.reset();
                    s.settle_transfer(a, c, payload);
                    c.close = true;
                    if (c.post_wire_pending && !c.response_wake.slot_generation) {
                        // The response is over. Only the connection is left.
                        waiting.retained = {};
                        waiting.payload = 0;
                        require(s.post_response_completions.try_push(payload));
                        s.notify_control();
                        return 1;
                    }
                    s.publish_guest_result(a, c, payload, false, false, {}, {});
                }
                // A cancellation may race a queued WAKE. Retain only its
                // exact tombstone until scheduler retirement, never the frame.
                waiting.retained = {};
                waiting.payload = 0;
                return 1;
            }
        }
        return 0;
    }
    static void resume_response(void* raw, std::size_t index, OresNativeWakeTicket ticket,
                                OresNativeWakeOutcome outcome) {
        auto& s = *static_cast<Server*>(raw);
        auto& a = s.actors.at(index);
        require(ores_native_actor_scheduler_is_current_wake(s.worker_scheduler(a), ticket));
        auto waiting = std::find_if(a.response_waits.begin(), a.response_waits.end(),
            [&](const auto& item) {
                return item.retained.execution_id && same_io(item.wake, ticket)
                    && item.wake.code_generation == ticket.code_generation;
            });
        if (waiting == a.response_waits.end()) {
            auto cancelled = std::find_if(a.response_waits.begin(), a.response_waits.end(),
                [&](const auto& item) { return !item.retained.execution_id && same_io(item.wake, ticket); });
            require(cancelled != a.response_waits.end());
            cancelled->wake = {};
            ++a.cancelled_wakes;
            return;
        }
        if (waiting->deadline != ReceiveDeadline::none) {
            s.finish_receive_deadline(a, *waiting, outcome);
            return;
        }
        if (waiting->invocation) {
            auto& c = s.connections[waiting->payload & 1023u];
            if (c.post_wire_pending && !waiting->invocation->client_waiting()) s.resume_source_response(a, *waiting, ticket, outcome);
            else s.resume_timer(a, *waiting, ticket, outcome);
            return;
        }
        require(ores_native_actor_scheduler_complete_retained_data(
            s.worker_scheduler(a), waiting->retained));
        *waiting = {};
        if (outcome == ORES_NATIVE_WAKE_READY) ++a.responses_ready;
        else ++a.responses_failed;
        if (a.fresh) require(ores_native_actor_scheduler_stop_sealed(s.worker_scheduler(a), a.ref));
        s.notify_control();
    }
    void notify_control() {
        if (transport_done.load(std::memory_order_acquire) && (!source_root_mode || root_done.load(std::memory_order_acquire))) return;
        if (!control_queued.exchange(true, std::memory_order_acq_rel)) {
            if (!ores_native_actor_scheduler_publish_control(scheduler, transport, 0))
                require(transport_done.load(std::memory_order_acquire));
        }
    }
    void notify_source_root() {
        if (!source_root_mode || root_done.load(std::memory_order_acquire)) return;
        if (root_control.try_queue()) {
            // The scheduler still authenticates and charges every actual
            // CONTROL admission. A real denial is a failure unless the
            // source root has concurrently completed shutdown.
            if (!ores_native_actor_scheduler_publish_control(scheduler, source_root, 0))
                require(root_done.load(std::memory_order_acquire));
        }
    }
    static void wake(void* raw, std::size_t index, OresNativeWakeTicket ticket,
                        OresNativeWakeOutcome outcome) {
        auto& s = *static_cast<Server*>(raw);
        if (index < s.actors.size()) { resume_response(raw, index, ticket, outcome); return; }
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
        if (index == s.source_root.actor_slot) {
            require(ticket.continuation_slot && ticket.continuation_slot <= s.serve_lanes.size() + 1);
            auto& ctx = ticket.continuation_slot == 1 ? s.root_context : s.serve_lanes[ticket.continuation_slot - 2];
            require(same_io(ctx.park_ticket, ticket));
            require(ores_native_actor_scheduler_is_current_wake(s.scheduler, ticket));
            require(ores_native_actor_scheduler_is_current_retained_data(s.scheduler, ctx.retained));
            {
                std::lock_guard<std::mutex> lock(s.root_wait_mutex);
                if (same_io(ctx.wait_ticket, ticket)) { ctx.wait_ticket = {}; ctx.wait_kind = RootAwait::none; }
            }
            if (ctx.lane_index) s.source_lane_turn(ctx, true, outcome);
            else s.source_root_turn(true, outcome);
            return;
        }
#endif
        require(ores_native_actor_scheduler_is_current_wake(s.scheduler, ticket));
        const auto event = ores_native_actor_scheduler_current_wake_io_events(s.scheduler, ticket);
        if (ticket.continuation_slot == retry_slot) s.transport_timer_turns.fetch_add(1, std::memory_order_relaxed);
        else s.transport_wake_turns.fetch_add(1, std::memory_order_relaxed);
        require(s.io_completions.try_push({ticket, outcome, event}));
        s.notify_control();
    }
    static void panic(void* raw, std::size_t index, OresNativeActorTerminalFailure failure) {
        auto& s = *static_cast<Server*>(raw);
        require((index == s.actors.size() || (source_root_mode && index == s.source_root.actor_slot))
            && failure.child.actor_slot < s.actors.size());
        ++s.errors;
    }
    static void control(void* raw, std::size_t index, std::uint64_t payload) {
        auto& s = *static_cast<Server*>(raw);
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
        if (index == s.source_root.actor_slot) {
            require(payload == 0);
            // The scheduler has claimed the pending slot. A notification
            // racing this turn after the clear must queue a successor.
            require(s.root_control.begin_turn());
            s.source_reclaim_workers();
            s.pump_serve();
            return;
        }
#endif
        require(index == s.actors.size() && payload == 0);
        require(ores_native_actor_scheduler_is_current_actor(s.scheduler, s.transport));
        // An exchange, not a store: a notifier that still saw true relies on
        // this turn seeing the work it published before.
        (void)s.control_queued.exchange(false, std::memory_order_acq_rel);
        s.control_turn();
    }
    bool reserve_receive_wake(Actor& a, Connection& c, std::size_t slot,
                              std::uint64_t generation, OresNativeWakeTicket& wake) {
        auto* pool = worker_scheduler(a);
        if (!ores_native_actor_scheduler_reserve_wake(
                pool, a.ref, a.ref, slot + 1, generation, 1, c.incarnation, &wake))
            return false;
        if (!ores_native_actor_scheduler_transfer_wake(pool, wake)) {
            require(ores_native_actor_scheduler_cancel_wake(pool, wake));
            wake = {};
            return false;
        }
        return true;
    }
    PendingResponse* retain_wait(Actor& a, Connection& c, std::size_t slot,
                                  std::uint64_t generation) {
        auto* pool = worker_scheduler(a);
        auto waiting = std::find_if(a.response_waits.begin(), a.response_waits.end(),
            [](const auto& item) { return !item.retained.execution_id && !item.wake.slot_generation; });
        if (waiting == a.response_waits.end()) return nullptr;
        OresNativeWakeTicket wake{};
        if (!reserve_receive_wake(a, c, slot, generation, wake)) return nullptr;
        if (!ores_native_actor_scheduler_retain_current_data(pool, &waiting->retained)) {
            require(ores_native_actor_scheduler_abort_transferred_wake(pool, wake));
            return nullptr;
        }
        waiting->wake = wake;
        waiting->payload = (generation << 10) | slot;
        a.peak_live_receives = std::max(a.peak_live_receives,
            ores_native_actor_scheduler_retained_data_count(pool, a.ref));
        return &*waiting;
    }
    bool suspend_response(Actor& a, Connection& c, std::size_t slot, std::uint64_t generation) {
        auto* waiting = retain_wait(a, c, slot, generation);
        if (!waiting) return false;
        c.response_wake = waiting->wake;
        return true;
    }
    void arm_receive_timer(Actor& a, PendingResponse& waiting) {
        require(waiting.invocation != nullptr);
        auto* pool = worker_scheduler(a);
        if (waiting.invocation->client_waiting()) {
            const auto wait = waiting.invocation->client_wait();
            const auto time = now();
            const auto remaining = wait.deadline > time ? wait.deadline - time : 1;
            bool armed = false;
            if (wait.kind == http_client::WaitKind::none || wait.kind == http_client::WaitKind::yield) {
                // No event to wait for: continue after other queued turns.
                require(ores_native_actor_scheduler_publish_wake(pool, waiting.wake, ORES_NATIVE_WAKE_READY) == ORES_NATIVE_WAKE_PUBLISHED);
                return;
            }
            if (wait.kind == http_client::WaitKind::poller)
                armed = ores_native_actor_scheduler_arm_wake_io_observe_timeout(pool, waiting.wake, wait.fd, ORES_NATIVE_IO_READABLE, remaining);
            else if (wait.kind == http_client::WaitKind::either)
                armed = ores_native_actor_scheduler_arm_wake_io_timeout(pool, waiting.wake, wait.fd,
                    ORES_NATIVE_IO_READABLE | ORES_NATIVE_IO_WRITABLE, remaining);
            else if (wait.kind == http_client::WaitKind::pool)
                armed = ores_native_actor_scheduler_arm_wake_timer(pool, waiting.wake, remaining);
            else if (wait.kind == http_client::WaitKind::readable || wait.kind == http_client::WaitKind::writable)
                armed = ores_native_actor_scheduler_arm_wake_io_timeout(pool, waiting.wake, wait.fd,
                    wait.kind == http_client::WaitKind::readable ? ORES_NATIVE_IO_READABLE : ORES_NATIVE_IO_WRITABLE, remaining);
            if (!armed || !waiting.invocation->arm_client_pool(pool, waiting.wake))
                (void)ores_native_actor_scheduler_publish_wake(pool, waiting.wake, ORES_NATIVE_WAKE_FAILED);
            return;
        }
        if (waiting.invocation->output_channel) {
            if (!queue_output(waiting.invocation->output_channel, pool, waiting.wake,
                    std::move(waiting.invocation->output_text), nullptr))
                require(ores_native_actor_scheduler_publish_wake(pool, waiting.wake, ORES_NATIVE_WAKE_FAILED) == ORES_NATIVE_WAKE_PUBLISHED);
            return;
        }
        if (waiting.invocation->cooperate) {
            require(ores_native_actor_scheduler_publish_wake(pool, waiting.wake, ORES_NATIVE_WAKE_READY) == ORES_NATIVE_WAKE_PUBLISHED);
            return;
        }
        if (!ores_native_actor_scheduler_arm_wake_timer(
                pool, waiting.wake, waiting.invocation->delay_ns)) {
            require(ores_native_actor_scheduler_publish_wake(pool, waiting.wake,
                ORES_NATIVE_WAKE_FAILED) == ORES_NATIVE_WAKE_PUBLISHED);
        }
    }
    bool suspend_timer(Actor& a, Connection& c, std::size_t slot, std::uint64_t generation,
                       std::unique_ptr<NativeHttpSuspension> invocation) {
        auto* waiting = retain_wait(a, c, slot, generation);
        if (!waiting) return false;
        waiting->invocation = std::move(invocation);
        arm_receive_timer(a, *waiting);
        return true;
    }
    void publish_guest_result(Actor& a, Connection& c, std::uint64_t payload,
                              bool responding, bool invalid_text,
                              const NativeHttpTextResponse& reply, const NativeHttpResponseHeaders& headers, int failure_status = 500) {
        const NativeHttpExchange::Token token{payload >> 10, a.ref};
        const std::string_view bytes(c.input);
        const auto method = bytes.substr(0, c.request.method_size);
        c.status = responding ? reply.status : invalid_text ? 400 : failure_status;
        c.output = responding
            ? response(c.status, c.close, reply.body, reply.content_type, !source_root_mode, a.index, headers, method == "HEAD")
            : response(c.status, c.close, std::to_string(c.status) + "\n");
        c.finished = now();
        if (c.exchange.phase() == NativeHttpExchange::Phase::actor)
            require(c.exchange.complete(token));
        else
            require(!responding && c.exchange.reject_unclaimed(token));
        require(completions.try_push(payload));
        notify_control();
    }
    void arm_deadline(Actor& a, Connection& c, PendingResponse& waiting, ReceiveDeadline kind) {
        auto* pool = worker_scheduler(a);
        waiting.deadline = kind;
        const auto elapsed = now() - c.parsed;
        const auto remaining = elapsed < request_timeout_ns ? request_timeout_ns - elapsed : 1;
        if (!ores_native_actor_scheduler_arm_wake_timer(pool, waiting.wake, remaining))
            require(ores_native_actor_scheduler_publish_wake(pool, waiting.wake, ORES_NATIVE_WAKE_FAILED) == ORES_NATIVE_WAKE_PUBLISHED);
        a.deadline_waiting.store(true, std::memory_order_release);
    }
    void finish_receive_deadline(Actor& a, PendingResponse& waiting, OresNativeWakeOutcome) {
        const auto payload = waiting.payload;
        auto& c = connections[payload & 1023u];
        const auto kind = waiting.deadline;
        a.deadline_waiting.store(false, std::memory_order_release);
        require(c.busy && c.actor == a.index && c.exchange.token().generation == (payload >> 10));
        require(ores_native_actor_scheduler_complete_retained_data(worker_scheduler(a), waiting.retained));
        waiting = {};
        require(ores_native_actor_scheduler_stop_sealed(worker_scheduler(a), a.ref));
        if (kind == ReceiveDeadline::linger) {
            require(c.post_wire_pending);
            require(post_response_completions.try_push(payload));
            notify_control();
        } else {
            publish_guest_result(a, c, payload, false, false, {}, {}, 504);
        }
    }
    void finish_guest(Actor& a, Connection& c, std::size_t slot, std::uint64_t payload,
                      NativeHttpActorResult outcome, std::int64_t completion,
                      const NativeHttpTextResponse& reply, const NativeHttpResponseHeaders& headers,
                      PendingResponse* waiting = nullptr, bool abandon = false) {
        const bool served = outcome == NativeHttpActorResult::completed;
        const bool invalid_text = outcome == NativeHttpActorResult::invalid_body_text;
        if (invalid_text) ++a.invalid_body_text;
        if (served) {
            require(completion == 0);
            ++a.requests;
            require(source_root_mode || reply.end_actor_after_response == (a.descriptor->terminal != 0));
        }
        bool responding = false;
        if (source_root_mode && served && a.fresh && !a.descriptor->unary && !reply.status && !reply.end_actor_after_response) {
            if (waiting) {
                OresNativeWakeTicket deadline_wake{};
                if (reserve_receive_wake(a, c, slot, payload >> 10, deadline_wake)) {
                    waiting->invocation.reset(); waiting->wake = deadline_wake;
                    arm_deadline(a, c, *waiting, ReceiveDeadline::unanswered);
                    return;
                }
            } else if (auto* pending = retain_wait(a, c, slot, payload >> 10)) {
                arm_deadline(a, c, *pending, ReceiveDeadline::unanswered);
                return;
            }
        }
        if (served && reply.status && reply.action == NativeHttpWireAction::abort) {
            if (waiting) {
                waiting->invocation.reset();
                require(ores_native_actor_scheduler_complete_retained_data(worker_scheduler(a), waiting->retained));
                *waiting = {};
            }
            if (a.fresh || reply.end_actor_after_response)
                require(ores_native_actor_scheduler_stop_sealed(worker_scheduler(a), a.ref));
            c.aborted = true;
            c.close = true;
            c.output.clear();
            c.finished = now();
            require(c.exchange.complete({payload >> 10, a.ref}));
            require(completions.try_push(payload));
            notify_control();
            return;
        }
        if (served && reply.status) {
            if (waiting) {
                OresNativeWakeTicket response_wake{};
                if (reserve_receive_wake(a, c, slot, payload >> 10, response_wake)) {
                    waiting->wake = response_wake;
                    waiting->invocation.reset();
                    c.response_wake = response_wake;
                    responding = true;
                }
            } else {
                responding = suspend_response(a, c, slot, payload >> 10);
            }
        }
        if (waiting && !responding) {
            waiting->invocation.reset();
            if (abandon) {
                require(ores_native_actor_scheduler_abandon_retained_data(worker_scheduler(a), waiting->retained));
                ++a.abandoned_receives;
            } else {
                require(ores_native_actor_scheduler_complete_retained_data(worker_scheduler(a), waiting->retained));
            }
            *waiting = {};
        }
        if (!responding && a.fresh)
            require(ores_native_actor_scheduler_stop_sealed(worker_scheduler(a), a.ref));
        publish_guest_result(a, c, payload, responding, invalid_text, reply, headers);
    }
    void publish_source_wire(Actor& a, Connection& c, std::uint64_t payload,
            const NativeHttpTextResponse& reply, const NativeHttpResponseHeaders& headers) {
        const NativeHttpExchange::Token token{payload >> 10, a.ref};
        const auto method = std::string_view(c.input).substr(0, c.request.method_size);
        c.sent = 0;
        switch (reply.action) {
        case NativeHttpWireAction::fixed:
            c.status = reply.status;
            c.output = response(c.status, c.close, reply.body, reply.content_type, false, 0, headers, method == "HEAD");
            break;
        case NativeHttpWireAction::stream_start:
            c.status = reply.status;
            c.output = chunked_response_headers(c.status, c.close, reply.content_type, headers, method == "HEAD");
            break;
        case NativeHttpWireAction::stream_chunk:
            c.output = method == "HEAD" ? std::string{} : chunk_frame(reply.body);
            break;
        case NativeHttpWireAction::stream_finish:
            c.output = method == "HEAD" ? std::string{} : "0\r\n\r\n";
            break;
        case NativeHttpWireAction::abort:
            c.aborted = true;
            c.close = true;
            c.output.clear();
            break;
        }
        c.finished = now();
        if (c.wire_final) require(c.exchange.complete(token));
        else require(c.exchange.phase() == NativeHttpExchange::Phase::actor);
        require(completions.try_push(payload));
        notify_control();
    }
    bool suspend_source_response(Actor& a, Connection& c, std::size_t slot, std::uint64_t payload,
            const NativeHttpTextResponse& reply, const NativeHttpResponseHeaders& headers,
            std::unique_ptr<NativeHttpSuspension> invocation, PendingResponse* existing = nullptr) {
        require(invocation && invocation->awaiting_response && reply.status);
        if (existing) {
            OresNativeWakeTicket next{};
            if (!reserve_receive_wake(a, c, slot, payload >> 10, next)) return false;
            existing->wake = next;
        } else {
            existing = retain_wait(a, c, slot, payload >> 10);
            if (!existing) return false;
        }
        existing->invocation = std::move(invocation);
        c.response_wake = existing->wake;
        c.post_wire_pending = true;
        c.wire_final = existing->invocation->wire_final;
        publish_source_wire(a, c, payload, reply, headers);
        return true;
    }
    void resume_source_response(Actor& a, PendingResponse& waiting, OresNativeWakeTicket ticket,
            OresNativeWakeOutcome outcome) {
        const auto payload = waiting.payload;
        const auto slot = static_cast<std::size_t>(payload & 1023u);
        auto& c = connections[slot];
        require(c.busy && c.post_wire_pending && c.actor == a.index && c.exchange.token().generation == (payload >> 10));
        auto result = NativeHttpActorResult::rejected;
        NativeHttpTextResponse reply;
        NativeHttpResponseHeaders headers;
        std::int64_t completion = -1;
        if (outcome == ORES_NATIVE_WAKE_READY) {
            auto turn = ores_actor_i64_heap_enter(a.heap, a.ref.actor_slot + 1, a.ref.generation);
            result = resume_native_http_actor(worker_scheduler(a), c.exchange, ticket,
                waiting.retained, a.frames, a.heap, turn, a.descriptor->resume_string,
                waiting.invocation, headers, &completion, &reply);
            ores_actor_i64_heap_leave(a.heap, turn);
        }
        finish_source_wire(a, c, waiting, payload, result, completion, reply, headers);
    }
    // The actor wrote the response itself, so the exchange is complete before
    // the receive returns. From here only the connection is left to recycle.
    void settle_transfer(Actor& a, Connection& c, std::uint64_t payload) {
        const auto& client = c.metadata.downstream;
        if (!client.finished || c.post_wire_pending) return;
        c.post_wire_pending = c.wire_final = true;
        c.transferred = client.succeeded;
        c.close = c.close || client.close;
        c.finished = now();
        require(c.exchange.complete({payload >> 10, a.ref}));
    }
    // The receive returned or parked after its final response was written.
    void finish_source_wire(Actor& a, Connection& c, PendingResponse& waiting, std::uint64_t payload,
            NativeHttpActorResult result, std::int64_t completion, const NativeHttpTextResponse& reply,
            const NativeHttpResponseHeaders& headers) {
        const auto slot = static_cast<std::size_t>(payload & 1023u);
        if (result == NativeHttpActorResult::response_suspended) {
            if (suspend_source_response(a, c, slot, payload, reply, headers, std::move(waiting.invocation), &waiting)) return;
            result = NativeHttpActorResult::rejected;
        } else if (result == NativeHttpActorResult::suspended) {
            OresNativeWakeTicket next{};
            if (reserve_receive_wake(a, c, slot, payload >> 10, next)) {
                waiting.wake = next;
                arm_receive_timer(a, waiting);
                return;
            }
        }
        const bool aborted = result == NativeHttpActorResult::completed && reply.action == NativeHttpWireAction::abort;
        const bool served = result == NativeHttpActorResult::completed && completion == 0 && (!reply.status || aborted);
        if (source_root_mode && served && a.fresh && !a.descriptor->unary && !reply.end_actor_after_response && c.wire_final && !aborted) {
            OresNativeWakeTicket deadline_wake{};
            if (reserve_receive_wake(a, c, slot, payload >> 10, deadline_wake)) {
                waiting.invocation.reset(); waiting.wake = deadline_wake;
                arm_deadline(a, c, waiting, ReceiveDeadline::linger);
                return;
            }
        }
        if (!c.wire_final) {
            // Returning or panicking before stream.finish retires the writer.
            // The transport may close a partial stream, never append a second HTTP response.
            c.close = true;
            c.wire_final = true;
            require(c.exchange.complete({payload >> 10, a.ref}));
        }
        waiting.invocation.reset();
        if (served) {
            require(ores_native_actor_scheduler_complete_retained_data(worker_scheduler(a), waiting.retained));
            ++a.requests;
            ++a.responses_ready;
        } else {
            require(ores_native_actor_scheduler_abandon_retained_data(worker_scheduler(a), waiting.retained));
            ++a.abandoned_receives;
            ++a.responses_failed;
        }
        waiting = {};
        if (a.fresh || reply.end_actor_after_response)
            require(ores_native_actor_scheduler_stop_sealed(worker_scheduler(a), a.ref));
        require(post_response_completions.try_push(payload));
        notify_control();
    }
    void resume_timer(Actor& a, PendingResponse& waiting, OresNativeWakeTicket ticket,
                      OresNativeWakeOutcome outcome) {
        require(waiting.invocation != nullptr);
        ++a.timer_turns;
        const auto payload = waiting.payload;
        const auto slot = static_cast<std::size_t>(payload & 1023u);
        auto& c = connections[slot];
        require(c.busy && c.actor == a.index && c.exchange.token().generation == (payload >> 10));
        if (waiting.invocation->client_waiting() && outcome != ORES_NATIVE_WAKE_CANCELLED) {
            const auto progress = waiting.invocation->advance_client(outcome != ORES_NATIVE_WAKE_READY);
            if (progress == http_client::Progress::parked) {
                OresNativeWakeTicket next{};
                if (reserve_receive_wake(a, c, slot, payload >> 10, next)) {
                    waiting.wake = next;
                    arm_receive_timer(a, waiting);
                    return;
                }
                outcome = ORES_NATIVE_WAKE_FAILED;
            } else outcome = ORES_NATIVE_WAKE_READY;
        } else if (outcome != ORES_NATIVE_WAKE_READY) waiting.invocation->cancel_client();
        settle_transfer(a, c, payload);
        if (c.post_wire_pending) {
            resume_source_response(a, waiting, ticket, outcome);
            return;
        }
        NativeHttpResponseHeaders headers;
        NativeHttpTextResponse reply;
        std::int64_t completion = -1;
        auto result = NativeHttpActorResult::rejected;
        bool abandon = outcome != ORES_NATIVE_WAKE_READY;
        if (!abandon) {
            const auto heap_owner = a.ref.actor_slot + 1;
            auto turn = ores_actor_i64_heap_enter(a.heap, heap_owner, a.ref.generation);
            result = resume_native_http_actor(worker_scheduler(a), c.exchange, ticket,
                waiting.retained, a.frames, a.heap, turn, a.descriptor->resume_string,
                waiting.invocation, headers, &completion, &reply);
            ores_actor_i64_heap_leave(a.heap, turn);
            settle_transfer(a, c, payload);
            if (c.post_wire_pending) {
                finish_source_wire(a, c, waiting, payload, result, completion, reply, headers);
                return;
            }
            if (result == NativeHttpActorResult::response_suspended) {
                if (suspend_source_response(a, c, slot, payload, reply, headers, std::move(waiting.invocation), &waiting)) return;
                result = NativeHttpActorResult::rejected;
                abandon = true;
            } else if (result == NativeHttpActorResult::suspended) {
                OresNativeWakeTicket next{};
                if (reserve_receive_wake(a, c, slot, payload >> 10, next)) {
                    waiting.wake = next;
                    arm_receive_timer(a, waiting);
                    return;
                }
                result = NativeHttpActorResult::rejected;
                abandon = true;
            }
        }
        finish_guest(a, c, slot, payload, result, completion, reply, headers, &waiting, abandon);
    }
    static void deliver(void* raw, std::size_t index, std::uint64_t payload) {
        auto& s = *static_cast<Server*>(raw);
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
        if (index == s.source_root.actor_slot) {
            require(payload <= s.serve_lanes.size());
            if (!payload) s.source_root_turn(false);
            else s.source_lane_turn(s.serve_lanes[payload - 1], false);
            return;
        }
#endif
        require(index < s.actors.size());
        auto& a = s.actors[index];
        require(ores_native_actor_scheduler_is_current_actor(s.worker_scheduler(a), a.ref));
        ++a.data_turns;
        auto slot = payload & 1023u;
        auto& c = s.connections[slot];
        NativeHttpExchange::Token token{payload >> 10, a.ref};
        c.started = now();
        const auto heap_owner = a.ref.actor_slot + 1;
#if defined(ATTO_HTTP_ACTOR_UPGRADE)
        s.adopt_code(a);
#endif
        if (!a.heap) {
            a.heap = ores_actor_i64_heap_open(heap_owner, a.ref.generation, static_cast<std::size_t>(std::max<std::uint64_t>(1, a.descriptor->heap_slots)));
            a.frames = ores_logical_frames_v1_open(heap_owner, a.ref.generation, 1, 16, 64);
            require(a.heap && a.frames);
            auto turn = ores_actor_i64_heap_enter(a.heap, heap_owner, a.ref.generation);
            if (source_root_mode) require(ores_string_region_begin(0) == 0);
            a.descriptor->init(a.heap, turn.domain, turn.epoch);
            const bool initialized = !source_root_mode || ores_string_region_end() == 0;
            ores_actor_i64_heap_leave(a.heap, turn);
            if (!initialized) {
                // The compiler's void startup callback faults its authenticated
                // invocation region on an uncaught source panic. Contain it in
                // this exact incarnation; no DATA callback receives the exchange.
                a.failed_init.store(true, std::memory_order_release);
                require(ores_native_actor_scheduler_stop_sealed(s.worker_scheduler(a), a.ref));
                s.publish_guest_result(a, c, payload, false, false, {}, {});
                return;
            }
        }
        auto turn = ores_actor_i64_heap_enter(a.heap, heap_owner, a.ref.generation);
        std::int64_t completion = -1;
        const std::string_view bytes(c.input);
        const auto& frame = c.request;
        const auto method = bytes.substr(0, frame.method_size);
        c.metadata.client_pool = source_root_mode ? &s.client_pool : nullptr;
        c.metadata.downstream = {};
        c.metadata.downstream.fd = c.fd.get();
        c.metadata.downstream.close = c.close;
        c.metadata.downstream.head = method == "HEAD";
        c.metadata.downstream.connect = s.proxy_targets && method == "CONNECT";
        if (c.metadata.downstream.connect) c.metadata.downstream.early = bytes.substr(frame.body_offset);
        const NativeHttpRequestView request{method,
            bytes.substr(frame.method_size + 1, frame.target_end - frame.method_size - 1),
            bytes.substr(frame.body_offset, frame.body_size), source_root_mode ? &c.metadata : nullptr};
        NativeHttpResponseHeaders headers = c.response_headers;
        NativeHttpTextResponse reply;
        std::unique_ptr<NativeHttpSuspension> pending;
        auto outcome = invoke_native_http_actor(s.worker_scheduler(a), c.exchange, token, a.frames,
                a.heap, turn, a.descriptor->receive_string, request, headers,
                &completion, &reply, a.descriptor->unary != 0,
                a.descriptor->resume_string ? &pending : nullptr);
        ores_actor_i64_heap_leave(a.heap, turn);
        if (outcome == NativeHttpActorResult::response_suspended) {
            require(pending != nullptr);
            if (s.suspend_source_response(a, c, slot, payload, reply, headers, std::move(pending))) return;
            outcome = NativeHttpActorResult::rejected;
        } else if (outcome == NativeHttpActorResult::suspended) {
            require(pending != nullptr);
            if (s.suspend_timer(a, c, slot, token.generation, std::move(pending))) return;
            outcome = NativeHttpActorResult::rejected;
        }
        s.finish_guest(a, c, slot, payload, outcome, completion, reply, headers);
    }
    static std::string response(int status, bool close, std::string_view body,
                                std::string_view content_type = {}, bool actor = false,
                                std::size_t index = 0, const NativeHttpResponseHeaders& headers = {},
                                bool head = false) {
        const bool no_content = status == 204 || status == 205 || status == 304;
        std::string output = "HTTP/1.1 " + std::to_string(status) + " Response";
        if (status != 204 && status != 304)
            output += "\r\nContent-Length: " + std::to_string(no_content ? 0 : body.size());
        output += std::string("\r\nConnection: ") + (close ? "close" : "keep-alive")
            + (actor ? "\r\nX-Actor-Id: " + std::to_string(index + 1) + "\r\nX-Guest-AOT: 1" : "");
        if (!content_type.empty()) {
            output += "\r\nContent-Type: ";
            output += content_type;
        }
        for (const auto& [name, value] : headers) {
            if (name != "x-actor-id" && name != "x-guest-aot" && name != "content-type")
                output += "\r\n" + name + ": " + value;
        }
        output += "\r\n\r\n";
        if (!head && !no_content) output += body;
        return output;
    }
    static std::string chunked_response_headers(int status, bool close, std::string_view type,
            const NativeHttpResponseHeaders& headers, bool head) {
        std::string output = "HTTP/1.1 " + std::to_string(status) + " Response\r\n";
        if (!head) output += "Transfer-Encoding: chunked\r\n";
        output += std::string("Connection: ") + (close ? "close" : "keep-alive") + "\r\n";
        output += "Content-Type: "; output += type; output += "\r\n";
        for (const auto& [name, value] : headers)
            if (name != "content-type") output += name + ": " + value + "\r\n";
        output += "\r\n";
        return output;
    }
    static std::string chunk_frame(std::string_view bytes) {
        if (bytes.empty()) return {};
        char size[2 * sizeof(std::size_t)];
        const auto result = std::to_chars(size, size + sizeof size, bytes.size(), 16);
        require(result.ec == std::errc{});
        std::string output(size, result.ptr);
        output += "\r\n"; output += bytes; output += "\r\n";
        return output;
    }
    OresNativeWakeTicket arm_io(OresNativeActorRef producer, std::uint64_t slot,
            std::uint64_t generation, int fd, std::uint32_t direction, bool timed) {
        OresNativeWakeTicket ticket{};
        require(ores_native_actor_scheduler_reserve_wake(scheduler, producer, producer,
                slot, generation, 1, generation, &ticket));
        require(ores_native_actor_scheduler_transfer_wake(scheduler, ticket));
        const bool armed = timed
            ? ores_native_actor_scheduler_arm_wake_io_timeout(scheduler, ticket, fd, direction, request_timeout_ns)
            : ores_native_actor_scheduler_arm_wake_io(scheduler, ticket, fd, direction);
        if (!armed) {
            require(ores_native_actor_scheduler_abort_transferred_wake(scheduler, ticket));
            throw std::runtime_error("native HTTP scheduler I/O admission failed");
        }
        return ticket;
    }
    void cancel_io(OresNativeWakeTicket& ticket) {
        if (!ticket.slot_generation) return;
        // Readiness may already have won. Either winner removes the kernel
        // registration; the exact ticket fences a queued stale completion.
        (void)ores_native_actor_scheduler_cancel_wake_io(scheduler, ticket);
        ticket = {};
    }
    static bool same_io(OresNativeWakeTicket a, OresNativeWakeTicket b) {
        return a.slot_generation && a.slot == b.slot && a.slot_generation == b.slot_generation
            && a.continuation_slot == b.continuation_slot
            && a.continuation_generation == b.continuation_generation
            && a.descriptor_generation == b.descriptor_generation;
    }
    void arm_listener() {
        require(!listener_watch.slot_generation && !closing);
        listener_watch = arm_io(transport, listener_slot, 1, listener.get(), ORES_NATIVE_IO_READABLE, false);
    }
    void interest(std::size_t i, bool read, bool write) {
        auto& c = connections[i];
        require(!(read && write));
        if (!read && !write) { cancel_io(c.io_watch); c.io_direction = 0; return; }
        require(!c.io_watch.slot_generation);
        c.io_direction = read ? ORES_NATIVE_IO_READABLE : ORES_NATIVE_IO_WRITABLE;
        c.io_watch = arm_io(watch_shards[i / watches_per_shard], i + 1, c.incarnation,
                c.fd.get(), c.io_direction, true);
    }
    void release(std::size_t i) {
        auto& c = connections[i]; require(!c.busy);
        cancel_io(c.io_watch); c.io_direction = 0;
        if (c.post_wire_pending || (c.root_reply && !c.wire_final)) c.close = true;
        finish_response(c, ORES_NATIVE_WAKE_FAILED);
        if (c.post_wire_pending || (c.root_reply && !c.wire_final)) return;
        clear_pending_dispatch(c);
        c.fd.close(); reset_request(c); c.used = false;
        --live;
    }
    void clear_pending_dispatch(Connection& c) {
        if (!c.pending) return;
        require(pending_dispatches != 0);
        c.pending = false;
        --pending_dispatches;
    }
    void finish_response(Connection& c, OresNativeWakeOutcome outcome) {
        if (!c.admitted) return;
        if (c.post_wire_pending) {
            require(c.response_wake.slot_generation && !c.busy);
            c.busy = true;
            const auto wake = c.response_wake;
            c.response_wake = {};
            require(ores_native_actor_scheduler_publish_wake(worker_scheduler(actors[c.actor]), wake, outcome)
                == ORES_NATIVE_WAKE_PUBLISHED);
            return;
        }
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
        if (c.root_reply && !c.wire_final) {
            c.busy = true;
            finish_root_reply(c, outcome);
            return;
        }
#endif
        c.admitted = false;
        --in_flight;
        if (source_root_mode) source_active_count.fetch_sub(1, std::memory_order_release);
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
        if (c.root_reply) {
            c.root_reply = false;
            finish_root_reply(c, outcome);
            return;
        }
#endif
        if (actors[c.actor].fresh || actors[c.actor].failed_init.load(std::memory_order_acquire)) actors[c.actor].wire_done = true;
        if (c.response_wake.slot_generation) {
            const auto published = ores_native_actor_scheduler_publish_wake(
                worker_scheduler(actors[c.actor]), c.response_wake, outcome);
            require(published == ORES_NATIVE_WAKE_PUBLISHED
                || published == ORES_NATIVE_WAKE_TARGET_RETIRED
                || published == ORES_NATIVE_WAKE_PRODUCER_RETIRED);
            c.response_wake = {};
        }
    }
    void accept_ready() {
        for (unsigned n = 0; n < 256; ++n) {
            Fd client(::accept(listener.get(), nullptr, nullptr));
            if (client.get() < 0) {
                if (errno == EINTR || errno == ECONNABORTED) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return;
                throw std::system_error(errno, std::generic_category(), "accept");
            }
            // A client may reset before it is accepted. macOS then refuses to
            // set options on its socket, which ends only that connection.
            try {
                nonblocking(client.get());
                int one = 1;
                system_check(::setsockopt(client.get(), IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0, "TCP_NODELAY");
            } catch (const std::system_error& error) {
                if (error.code().value() != EINVAL && error.code().value() != ECONNRESET) throw;
                ++errors;
                continue;
            }
            auto it = std::find_if(connections.begin(), connections.end(), [](const auto& c) { return !c.used && c.incarnation != UINT32_MAX; });
            if (it == connections.end() || (!source_root_mode && live == listener_capacity)) { ++errors; continue; }
            auto i = static_cast<std::size_t>(it - connections.begin());
            // dup is unnecessary: transfer ownership explicitly, not via a syscall.
            // Fd has no copy; release only for this accept->reactor ownership move.
            it->fd.set(client.release());
            ++it->incarnation; it->used = true; it->busy = it->close = false;
            it->sent = 0; it->first_byte = 0; it->progress = now();
            ++live; peak = std::max(peak, live);
            interest(i, true, false);
        }
    }
    void defer_dispatch(Connection& c) {
        if (!c.pending) { c.pending = true; ++pending_dispatches; }
    }
    bool reserve_fresh_actor(Connection& c) {
        for (std::size_t n = 0; n < actors.size(); ++n) {
            auto index = (next_actor + n) % actors.size();
            auto& a = actors[index];
            if (a.reserved) {
                if (a.reclaim_pending) {
                    if (!a.reclaim_ready.exchange(false, std::memory_order_acquire)) continue;
                    a.reclaim_pending = false;
                } else {
                    if (!a.wire_done || !ores_native_actor_scheduler_poll_done(worker_scheduler(a), a.ref)) continue;
                    if (a.worker_pool) {
                        a.reclaim_pending = true;
                        require(ores_native_actor_scheduler_publish_control(a.worker_pool, a.pool_supervisor, 0));
                        continue;
                    }
                    reclaim_worker(a);
                }
                spawn_worker(a);
                a.reserved = false;
                ++fresh_restarts;
            }
            c.actor = index;
            a.reserved = true;
            a.wire_done = false;
            next_actor = (index + 1) % actors.size();
            return true;
        }
        return false;
    }
    void dispatch(std::size_t i) {
        auto& c = connections[i];
        if (terminal_actor && !reserve_fresh_actor(c)) { defer_dispatch(c); return; }
        if (!c.exchange.enqueue(actors[c.actor].ref)) throw std::runtime_error("exchange generation exhausted");
        auto token = c.exchange.token();
        if (token.generation > (UINT64_MAX >> 10)) throw std::runtime_error("mailbox token generation exhausted");
        auto payload = (token.generation << 10) | i;
        c.busy = true;
        auto result = ores_native_actor_scheduler_try_send(worker_scheduler(actors[c.actor]), actors[c.actor].ref, payload);
        if (result != ORES_NATIVE_SEND_ACCEPTED) {
            require(c.exchange.rollback(token)); c.busy = false;
            if (result != ORES_NATIVE_SEND_MAILBOX_FULL) throw std::runtime_error("actor mailbox unavailable");
            if (terminal_actor) actors[c.actor].reserved = false;
            defer_dispatch(c);
            ++mailbox_retries;
            return;
        }
        clear_pending_dispatch(c);
        c.admitted = true; ++in_flight; ++accepted;
    }
    void read_ready(std::size_t i) {
        auto& c = connections[i];
        if (c.busy || c.pending || !c.output.empty()) return;
        static thread_local std::array<char, 65536> buffer;
        const auto n = ::recv(c.fd.get(), buffer.data(), buffer.size(), 0);
        if (n <= 0) {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
            if (n == 0 && !c.input.empty()) reject_request(i, 400);
            else release(i);
            return;
        }
        c.progress = now(); if (!c.first_byte) c.first_byte = c.progress;
        c.input.append(buffer.data(), static_cast<std::size_t>(n));
        if (!c.request.body_offset) {
            const auto end = c.input.find("\r\n\r\n");
            if (end == std::string::npos) {
                if (c.input.size() > max_header_bytes) reject_request(i, 400);
                return;
            }
            const int rejection = end + 4 > max_header_bytes ? 400 : parse_headers(c.input, end, c.request, c.close, max_body, source_root_mode, proxy_targets);
            if (rejection) {
                reject_request(i, rejection);
                return;
            }
        }
        if (c.request.body_size > max_body) { reject_request(i, 413); return; }
        if (c.request.chunked) {
            const auto decoded = decode_chunked(c, max_body);
            if (!decoded) return;
            if (decoded != 1) { reject_request(i, decoded); return; }
        } else {
            const auto expected = c.request.body_offset + c.request.body_size;
            if (c.input.size() < expected) return;
            if (c.input.size() > expected) {
                if (!proxy_targets || std::string_view(c.input).substr(0, c.request.method_size) != "CONNECT") { reject_request(i, 400); return; }
                // These bytes are not HTTP. Without a tunnel the connection must end.
                c.close = true;
            }
        }
        c.parsed = now();
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
        if (!initialize_source_metadata(c)) { reject_request(i, 400); return; }
#endif
        interest(i, false, false);
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
        {
            std::lock_guard<std::mutex> lock(root_admission_mutex);
            if (root_admission_closed) { release(i); return; }
            if (in_flight >= listener_capacity) {
                source_rejected_count.fetch_add(1, std::memory_order_release);
                c.close = true; c.status = 503;
                c.output = response(503, true, "503\n");
                interest(i, false, true);
                return;
            }
            c.busy = true;
            c.admitted = true;
            ++in_flight;
            ++accepted;
            source_accepted_count.fetch_add(1, std::memory_order_release);
            const auto active = source_active_count.fetch_add(1, std::memory_order_release) + 1;
            source_peak_count.store(std::max(source_peak_count.load(std::memory_order_relaxed), active), std::memory_order_release);
            c.metadata.http_queued_ns = now();
            c.metadata.accept_ready_ns = now();
            // Admission precedes waiter publication. Keep the inbox push
            // and the notification in the same waiter critical section so
            // a direct accept cannot consume this item, then park a newer
            // accept that receives the old item's wake.
            require(root_accept_queue.push_and_publish(i, [&] {
                publish_root_wait_locked(root_context, RootAwait::accept, ORES_NATIVE_WAKE_READY);
            }));
        }
#else
        if (!terminal_actor) c.actor = next_actor++ % actors.size();
        dispatch(i);
#endif
    }
    void reject_request(std::size_t i, int status) {
        auto& c = connections[i];
        ++bad_frames;
        c.status = status;
        c.close = true;
        c.output = response(status, true, status == 413 ? "413\n" : "400\n");
        interest(i, false, true);
    }
    void complete_ready() {
        std::uint64_t payload;
        for (std::size_t count = 0; count < 64 && completions.try_pop(payload); ++count) {
            auto i = payload & 1023u; auto& c = connections[i];
            require(c.busy);
            if ((c.post_wire_pending || c.root_reply) && !c.wire_final) {
                require(c.exchange.phase() == NativeHttpExchange::Phase::actor && c.exchange.token().generation == (payload >> 10));
            } else {
                require(c.exchange.reclaim({payload >> 10, c.root_reply ? source_root : actors[c.actor].ref}));
                queue_ns += c.started - c.parsed; actor_ns += c.finished - c.started;
                completion_ns += now() - c.finished;
            }
            c.busy = false; c.progress = now();
            if (c.aborted || drain_expired.load(std::memory_order_relaxed)) { c.aborted = false; release(i); }
            else if (c.output.empty() && (c.post_wire_pending || c.root_reply)) {
                finish_response(c, ORES_NATIVE_WAKE_READY);
                if (!c.busy) {
                    if (c.close || closing) release(i);
                    else { reset_request(c); interest(i, true, false); }
                }
            }
            else write_ready(i);
        }
    }
    void write_ready(std::size_t i) {
        auto& c = connections[i];
        if (c.busy || c.output.empty()) return;
#if defined(__linux__)
        constexpr int flags = MSG_NOSIGNAL;
#else
        constexpr int flags = 0;
#endif
        auto n = ::send(c.fd.get(), c.output.data() + c.sent, c.output.size() - c.sent, flags);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) { interest(i, false, true); return; }
            ++errors; release(i); return;
        }
        c.sent += static_cast<std::size_t>(n); c.progress = now();
        if (c.sent != c.output.size()) { interest(i, false, true); return; }
        if (c.admitted && (!(c.post_wire_pending || c.root_reply) || c.wire_final)) {
            ++completed; exchange_ns += now() - c.first_byte;
            if (source_root_mode) source_completed_count.fetch_add(1, std::memory_order_release);
        }
        finish_response(c, ORES_NATIVE_WAKE_READY);
        if (c.post_wire_pending || (c.root_reply && !c.wire_final)) return;
        if (c.close || closing) { release(i); return; }
        reset_request(c);
        interest(i, true, false);
    }
    void complete_post_response_ready() {
        std::uint64_t payload;
        for (std::size_t count = 0; count < 64 && post_response_completions.try_pop(payload); ++count) {
            const auto i = static_cast<std::size_t>(payload & 1023u);
            auto& c = connections[i];
            require(c.used && c.busy && c.post_wire_pending && c.admitted && !c.response_wake.slot_generation
                && c.exchange.token().generation == (payload >> 10));
            if (c.exchange.phase() == NativeHttpExchange::Phase::completed)
                require(c.exchange.reclaim({payload >> 10, actors[c.actor].ref}));
            else require(c.exchange.phase() == NativeHttpExchange::Phase::reactor);
            c.post_wire_pending = false;
            c.wire_final = true;
            c.busy = false;
            if (c.transferred) {
                c.transferred = false;
                ++completed; exchange_ns += now() - c.first_byte;
                if (source_root_mode) source_completed_count.fetch_add(1, std::memory_order_release);
            }
            c.admitted = false;
            --in_flight;
            if (source_root_mode) source_active_count.fetch_sub(1, std::memory_order_release);
            if (actors[c.actor].fresh) actors[c.actor].wire_done.store(true, std::memory_order_release);
            if (c.close || closing) { release(i); continue; }
            reset_request(c);
            interest(i, true, false);
        }
    }
    void process_io() {
        IoCompletion event{};
        for (std::size_t count = 0; count < 64 && io_completions.try_pop(event); ++count) {
            ++io_completions_consumed;
            if (source_root_mode && event.ticket.continuation_slot >= output_slot && event.ticket.continuation_slot < output_slot + output_lanes.size()) {
                auto& lane = output_lanes[event.ticket.continuation_slot - output_slot];
                if (!same_io(lane.watch, event.ticket)) continue;
                lane.watch = {};
                if (event.outcome != ORES_NATIVE_WAKE_READY || (event.events & ORES_NATIVE_IO_ERROR)) {
                    if (lane.active) finish_output(lane, ORES_NATIVE_WAKE_FAILED);
                }
                continue;
            }
            if (event.ticket.continuation_slot == pool_slot) {
                if (same_io(pool_watch, event.ticket)) pool_watch = {};
                continue;
            }
            if (event.ticket.continuation_slot == drain_slot) {
                if (same_io(drain_watch, event.ticket)) { drain_watch = {}; drain_due = true; }
                continue;
            }
            if (event.ticket.continuation_slot == retry_slot) {
                if (same_io(retry_watch, event.ticket)) retry_watch = {};
                continue;
            }
            if (event.ticket.continuation_slot == listener_slot) {
                if (!same_io(listener_watch, event.ticket)) continue;
                listener_watch = {};
                if (!closing) {
                    require(event.outcome == ORES_NATIVE_WAKE_READY && (event.events & ORES_NATIVE_IO_READABLE));
                    accept_ready();
                    arm_listener();
                }
                continue;
            }
            const auto slot = event.ticket.continuation_slot;
            if (!slot || slot > max_connections) continue;
            auto i = static_cast<std::size_t>(slot - 1);
            auto& c = connections[i];
            if (!c.used || !same_io(c.io_watch, event.ticket)) continue;
            c.io_watch = {};
            const auto direction = c.io_direction;
            c.io_direction = 0;
            if (event.outcome != ORES_NATIVE_WAKE_READY || !event.events || (event.events & ORES_NATIVE_IO_ERROR)) {
                ++errors; release(i); continue;
            }
            if (direction == ORES_NATIVE_IO_READABLE) {
                if (closing) { release(i); continue; }
                read_ready(i);
                if (c.used && !c.busy && !c.pending && c.output.empty() && !c.io_watch.slot_generation)
                    interest(i, true, false);
            } else if (direction == ORES_NATIVE_IO_WRITABLE) {
                write_ready(i);
            }
        }
    }
    void arm_retry() {
        if (retry_watch.slot_generation || closing || !pending_dispatches) return;
        require(retry_generation != UINT64_MAX);
        ++retry_generation;
        require(ores_native_actor_scheduler_reserve_wake(scheduler, transport, transport,
                retry_slot, retry_generation, 1, retry_generation, &retry_watch));
        require(ores_native_actor_scheduler_transfer_wake(scheduler, retry_watch));
        require(ores_native_actor_scheduler_arm_wake_timer(scheduler, retry_watch, 1000000));
    }
    void arm_drain_deadline() {
        const auto timeout = drain_timeout_ms.load(std::memory_order_acquire);
        if (!closing || timeout < 0 || drain_watch.slot_generation || drain_due || drain_expired.load(std::memory_order_relaxed)) return;
        const std::uint64_t generation = drain_final ? 2 : 1;
        require(ores_native_actor_scheduler_reserve_wake(scheduler, transport, transport,
            drain_slot, generation, 1, generation, &drain_watch));
        require(ores_native_actor_scheduler_transfer_wake(scheduler, drain_watch));
        const auto milliseconds = static_cast<std::uint64_t>(std::min<std::int64_t>(timeout, 86400000));
        require(ores_native_actor_scheduler_arm_wake_timer(scheduler, drain_watch,
            drain_final ? retire_grace_ns : std::max<std::uint64_t>(milliseconds * 1000000, 1)));
    }
    void abort_undrained() {
        // Wake every receive that still waits for an origin or a tunnel.
        client_pool.revoke();
        for (std::size_t i = 0; i < connections.size(); ++i) {
            auto& c = connections[i];
            if (!c.used) continue;
            // A handler still owns a busy exchange: only its client is cut off
            // here, and the slot is released when the handler lets go of it.
            if (c.busy) (void)::shutdown(c.fd.get(), SHUT_RDWR);
            else release(i);
        }
    }
    // An actor whose receive has returned but that never ended itself runs no
    // guest code. It only waits for its request deadline, so end it now.
    bool stop_deadline_waiters() {
        bool stopped = false;
        for (auto& a : actors)
            if (a.deadline_waiting.exchange(false, std::memory_order_acq_rel)) {
                (void)ores_native_actor_scheduler_stop_sealed(worker_scheduler(a), a.ref);
                stopped = true;
            }
        return stopped;
    }
    void control_turn() {
        ++control_turns;
        if (transport_done.load(std::memory_order_acquire)) {
            if (source_root_mode) {
                process_io(); flush_outputs(); if (io_completions.has_ready()) notify_control();
                notify_source_root();
            }
            return;
        }
        if (!started) {
            if (source_root_mode && !listener_ready.load(std::memory_order_acquire)) {
                if (!stop_requested.load(std::memory_order_acquire)) {
                    // Source may print before it opens the HTTP listener.
                    // The VM output readiness service is already live.
                    process_io();
                    flush_outputs();
                    if (io_completions.has_ready()) notify_control();
                    return;
                }
            } else { started = true; arm_listener(); }
        }
        if (stop_requested.load(std::memory_order_acquire) && !closing) {
            closing = true;
            cancel_io(listener_watch);
            if (retry_watch.slot_generation) {
                (void)ores_native_actor_scheduler_cancel_wake_timer(scheduler, retry_watch);
                retry_watch = {};
            }
            if (pool_watch.slot_generation) {
                (void)ores_native_actor_scheduler_cancel_wake_timer(scheduler, pool_watch);
                pool_watch = {};
            }
            if (external_stop.load(std::memory_order_acquire)) client_pool.revoke();
            listener.close();
            for (std::size_t i = 0; i < connections.size(); ++i) {
                auto& c = connections[i];
                if (c.used && !c.busy && !c.admitted) release(i);
            }
        }
        process_io();
        if (source_root_mode) flush_outputs();
        if (client_configured && !closing && !pool_watch.slot_generation) {
            client_pool.expire();
            ++pool_generation;
            require(ores_native_actor_scheduler_reserve_wake(scheduler, transport, transport,
                pool_slot, pool_generation, 1, pool_generation, &pool_watch));
            require(ores_native_actor_scheduler_transfer_wake(scheduler, pool_watch));
            require(ores_native_actor_scheduler_arm_wake_timer(scheduler, pool_watch, 100000000));
        }
        complete_ready();
        complete_post_response_ready();
        if (!closing && pending_dispatches) {
            for (std::size_t i = 0; i < connections.size() && pending_dispatches; ++i)
                if (connections[i].pending) dispatch(i);
            // A response WAKE can notify before STOP has physically retired.
            // The retry timer remains on the same scheduling carriers.
            if (terminal_actor && pending_dispatches) arm_retry();
        }
        arm_drain_deadline();
        if (drain_due && !drain_expired.load(std::memory_order_relaxed)) {
            if (!drain_final) {
                abort_undrained();
                drain_final = true;
                drain_due = false;
                if (stop_deadline_waiters() && in_flight) arm_drain_deadline();
                else drain_due = true;
            }
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
            if (drain_due && in_flight) {
                drain_expired.store(true, std::memory_order_release);
                publish_root_wait(root_context, RootAwait::shutdown, ORES_NATIVE_WAKE_READY);
                for (auto& lane : serve_lanes) publish_root_wait(lane, RootAwait::shutdown, ORES_NATIVE_WAKE_READY);
                done_condition.notify_all();
            }
#endif
        }
        if (closing && !in_flight) {
            require(live == 0);
            if (drain_watch.slot_generation) {
                (void)ores_native_actor_scheduler_cancel_wake_timer(scheduler, drain_watch);
                drain_watch = {};
            }
            {
                std::lock_guard<std::mutex> lock(done_mutex);
                transport_done.store(true, std::memory_order_release);
            }
            done_condition.notify_all();
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
            publish_root_wait(root_context, RootAwait::shutdown, ORES_NATIVE_WAKE_READY);
            for (auto& lane : serve_lanes) publish_root_wait(lane, RootAwait::shutdown, ORES_NATIVE_WAKE_READY);
            if (!root_done.load(std::memory_order_acquire)) notify_source_root();
#endif
            return;
        }
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
        if (!root_done.load(std::memory_order_acquire)) {
            // Source root owns supervision/reclamation of shared worker slots.
            notify_source_root();
        }
#endif
        if (io_completions.has_ready() || completions.has_ready() || post_response_completions.has_ready()) notify_control();
    }
    void write_topology_receipt() {
        if (carrier_profile.receipt.empty()) return;
        struct PoolInfo {
            const char* name;
            OresNativeActorScheduler* scheduler;
            std::uint64_t domain;
            std::size_t configured;
        };
        const std::array<PoolInfo, 3> pools{{
            {"control", scheduler, transport.scheduler_domain, carrier_profile.control},
            {"shared", source_shared.scheduler, source_shared.supervisor.scheduler_domain, carrier_profile.shared},
            {"isolated", source_private.scheduler, source_private.supervisor.scheduler_domain, carrier_profile.isolated},
        }};
        std::ostringstream out;
        out << "{\"topology\":\"split-control-shared-coarse-isolated\",\"configured\":{";
        for (std::size_t i = 0; i < pools.size(); ++i) {
            const auto& pool = pools[i];
            out << (i ? "," : "") << '"' << pool.name << "\":" << pool.configured;
        }
        out << "},\"started\":{";
        for (std::size_t i = 0; i < pools.size(); ++i) {
            const auto& pool = pools[i];
            out << (i ? "," : "") << '"' << pool.name << "\":"
                << ores_native_actor_scheduler_started_carriers(pool.scheduler);
        }
        out << "},\"pools\":{";
        bool drained = true;
        std::set<std::uint64_t> identities, os_thread_ids;
        for (std::size_t i = 0; i < pools.size(); ++i) {
            const auto& pool = pools[i];
            const auto started_count = ores_native_actor_scheduler_started_carriers(pool.scheduler);
            std::vector<OresNativeCarrierObservation> observations(started_count);
            std::size_t peak_running = 0;
            require(started_count == pool.configured &&
                ores_native_actor_scheduler_observe_carriers(pool.scheduler, observations.data(), started_count, &peak_running));
            std::uint64_t turns = 0, data_turns = 0, wake_turns = 0, control_turns_count = 0;
            std::uint64_t io_polls = 0, io_parks = 0, timer_polls = 0;
            for (const auto& carrier : observations) {
                require(carrier.thread_identity && identities.insert(carrier.thread_identity).second);
                if (carrier.os_thread_id) require(os_thread_ids.insert(carrier.os_thread_id).second);
                turns += carrier.turns;
                data_turns += carrier.data_turns;
                wake_turns += carrier.wake_turns;
                control_turns_count += carrier.control_turns;
                io_polls += carrier.io_polls;
                io_parks += carrier.io_parks;
                timer_polls += carrier.timer_polls;
            }
            const auto admissions = ores_native_actor_scheduler_accepted(pool.scheduler);
            const auto completions_count = ores_native_actor_scheduler_completed(pool.scheduler);
            const auto abandoned = ores_native_actor_scheduler_abandoned_data(pool.scheduler);
            const auto pending_io = ores_native_actor_scheduler_pending_io_watches(pool.scheduler);
            const auto pending_timers = ores_native_actor_scheduler_pending_timers(pool.scheduler);
            const auto reclaims = i == 1 ? source_shared.reclaim_turns.load(std::memory_order_relaxed)
                : i == 2 ? source_private.reclaim_turns.load(std::memory_order_relaxed) : 0;
            drained = drained && completions_count <= admissions
                && abandoned == admissions - completions_count && !pending_io && !pending_timers;
            out << (i ? "," : "") << '"' << pool.name << "\":{\"domain\":" << pool.domain
                << ",\"configured\":" << pool.configured << ",\"started\":" << started_count
                << ",\"turns\":" << turns << ",\"data_turns\":" << data_turns
                << ",\"wake_turns\":" << wake_turns << ",\"control_turns\":" << control_turns_count
                << ",\"reclaims\":" << reclaims
                << ",\"io_polls\":" << io_polls << ",\"io_parks\":" << io_parks
                << ",\"timer_polls\":" << timer_polls << ",\"peak_running\":" << peak_running
                << ",\"accepted\":" << admissions << ",\"completed\":" << completions_count
                << ",\"abandoned\":" << abandoned
                << ",\"rejected\":" << ores_native_actor_scheduler_rejected(pool.scheduler)
                << ",\"pending_io\":" << pending_io << ",\"pending_timers\":" << pending_timers
                << ",\"carrier_ids\":[";
            for (std::size_t k = 0; k < observations.size(); ++k)
                out << (k ? "," : "") << observations[k].thread_identity;
            out << "],\"carriers\":[";
            for (std::size_t k = 0; k < observations.size(); ++k) {
                const auto& carrier = observations[k];
                out << (k ? "," : "") << "{\"id\":" << carrier.thread_identity
                    << ",\"os_thread_id\":" << carrier.os_thread_id
                    << ",\"turns\":" << carrier.turns << ",\"data_turns\":" << carrier.data_turns
                    << ",\"wake_turns\":" << carrier.wake_turns << ",\"control_turns\":" << carrier.control_turns
                    << ",\"io_polls\":" << carrier.io_polls << ",\"io_parks\":" << carrier.io_parks
                    << ",\"timer_polls\":" << carrier.timer_polls << '}';
            }
            out << "]}";
        }
        out << "},\"root_control_coalesced\":" << root_control.coalesced()
            << ",\"drained\":" << (drained ? "true" : "false") << "}\n";
        receipt_file.publish(out.str());
        if (!drained) throw std::runtime_error("carrier topology retirement failed");
    }
    int run(const sigset_t& shutdown_signals) {
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
        const int stdout_flags = fcntl(STDOUT_FILENO, F_GETFL);
        const int stderr_flags = fcntl(STDERR_FILENO, F_GETFL);
        require(stdout_flags >= 0 && fcntl(STDOUT_FILENO, F_SETFL, stdout_flags | O_NONBLOCK) == 0);
        require(stderr_flags >= 0 && fcntl(STDERR_FILENO, F_SETFL, stderr_flags | O_NONBLOCK) == 0);
        require(::signal(SIGPIPE, SIG_IGN) != SIG_ERR);
        require(ores_native_actor_scheduler_try_send(scheduler, source_root, 0) == ORES_NATIVE_SEND_ACCEPTED);
        while (!root_done.load(std::memory_order_acquire) || !source_shutdown_done()) {
            sigset_t pending;
            require(sigpending(&pending) == 0);
            if (!external_stop.load(std::memory_order_relaxed) &&
                    (sigismember(&pending, SIGINT) || sigismember(&pending, SIGTERM))) {
                int received;
                require(::sigwait(&shutdown_signals, &received) == 0);
                external_stop.store(true, std::memory_order_release);
                stop_requested.store(true, std::memory_order_release);
                publish_root_wait(root_context, RootAwait::accept, ORES_NATIVE_WAKE_CANCELLED);
                notify_control();
            }
            std::unique_lock<std::mutex> lock(done_mutex);
            done_condition.wait_for(lock, std::chrono::milliseconds(10));
        }
        if (!transport_done.load(std::memory_order_acquire)) {
            // main has returned and its shutdown deadline has passed, but a
            // handler never finished. Joining its carrier could block forever.
            require(fcntl(STDOUT_FILENO, F_SETFL, stdout_flags) == 0);
            require(fcntl(STDERR_FILENO, F_SETFL, stderr_flags) == 0);
            std::_Exit(source_exit);
        }
        require(ores_native_actor_scheduler_drain(scheduler));
        require(ores_native_actor_scheduler_drain(source_private.scheduler));
        if (source_shared.scheduler) require(ores_native_actor_scheduler_drain(source_shared.scheduler));
        ores_native_vm_retire(vm);
        require(ores_native_actor_scheduler_drain(scheduler));
        if (carrier_profile.split()) {
            require(ores_native_actor_scheduler_drain(source_shared.scheduler));
            require(ores_native_actor_scheduler_drain(source_private.scheduler));
        }
        require(fcntl(STDOUT_FILENO, F_SETFL, stdout_flags) == 0);
        require(fcntl(STDERR_FILENO, F_SETFL, stderr_flags) == 0);
        write_topology_receipt();
        return source_exit;
#else
        // The process supervisor waits for SIGTERM/SIGINT. All accept/read/write,
        // readiness polling and actor guest turns execute on scheduler carriers.
        notify_control();
        int received = 0;
        require(::sigwait(&shutdown_signals, &received) == 0);
        stop_requested.store(true, std::memory_order_release);
        notify_control();
        {
            std::unique_lock<std::mutex> lock(done_mutex);
            done_condition.wait(lock, [&] { return transport_done.load(std::memory_order_acquire); });
        }
        // Complete the retained response awaits before sealing the scheduler.
        require(ores_native_actor_scheduler_drain(scheduler));
        require(ores_native_actor_scheduler_pending_io_watches(scheduler) == 0);
        require(ores_native_actor_scheduler_pending_timers(scheduler) == 0);
        const auto shared_carriers = ores_native_actor_scheduler_started_carriers(scheduler);
        std::size_t isolated_carriers = 0;
        std::uint64_t isolated_turns = 0;
        for (auto& a : actors) if (a.worker_pool) {
            require(ores_native_actor_scheduler_drain(a.worker_pool));
            isolated_carriers += ores_native_actor_scheduler_started_carriers(a.worker_pool);
            ores_native_actor_scheduler_retire(a.worker_pool);
            require(ores_native_actor_scheduler_drain(a.worker_pool));
            require(ores_native_actor_scheduler_pending_timers(a.worker_pool) == 0);
            isolated_turns += ores_native_actor_scheduler_completed(a.worker_pool);
        }
        ores_native_vm_retire(vm);
        require(ores_native_actor_scheduler_drain(scheduler));
        std::size_t used = 0, peak_live_receives = 0;
        std::uint64_t responses_ready = 0, responses_failed = 0, invalid_body_text = 0, guest_data_turns = 0;
        std::uint64_t guest_timer_turns = 0, abandoned_receives = 0, cleanup_turns = 0, cancelled_wakes = 0;
        for (const auto& a : actors) {
            if (a.requests) ++used;
            peak_live_receives = std::max(peak_live_receives, a.peak_live_receives);
            guest_data_turns += a.data_turns;
            responses_ready += a.responses_ready;
            responses_failed += a.responses_failed;
            guest_timer_turns += a.timer_turns;
            abandoned_receives += a.abandoned_receives;
            cleanup_turns += a.cleanup_turns;
            cancelled_wakes += a.cancelled_wakes;
            invalid_body_text += a.invalid_body_text;
        }
        const double denominator = static_cast<double>(accepted ? accepted : 1) * 1000000.0;
        std::cout << "{\"accepted\":" << accepted << ",\"completed\":" << completed
            << ",\"scheduler_completed\":" << ores_native_actor_scheduler_completed(scheduler) + isolated_turns
            << ",\"guest_scheduler_completed\":" << guest_data_turns - abandoned_receives
                + guest_timer_turns + responses_ready + responses_failed + cleanup_turns + cancelled_wakes
            << ",\"guest_timer_turns\":" << guest_timer_turns
            << ",\"abandoned_receives\":" << abandoned_receives
            << ",\"guest_cleanup_turns\":" << cleanup_turns
            << ",\"cancelled_wakes\":" << cancelled_wakes
            << ",\"transport_io_turns\":" << transport_wake_turns.load(std::memory_order_relaxed)
            << ",\"transport_timer_turns\":" << transport_timer_turns.load(std::memory_order_relaxed)
            << ",\"transport_io_completions\":" << io_completions_consumed
            << ",\"transport_control_turns\":" << control_turns
            << ",\"scheduler_carriers\":" << shared_carriers + isolated_carriers
            << ",\"vm_owned_scheduler\":true"
            << ",\"shared_carriers\":" << shared_carriers
            << ",\"isolated_carriers\":" << isolated_carriers
            << ",\"isolated_control_turns\":" << private_control_turns.load(std::memory_order_relaxed)
            << ",\"isolated_domains\":" << (isolated_actor ? actors.size() : 0)
            << ",\"pending_io_watches\":" << ores_native_actor_scheduler_pending_io_watches(scheduler)
            << ",\"pending_timers\":" << ores_native_actor_scheduler_pending_timers(scheduler)
            << ",\"fresh_restarts\":" << fresh_restarts
            << ",\"response_await_ready\":" << responses_ready
            << ",\"response_await_failed\":" << responses_failed
            << ",\"invalid_body_text\":" << invalid_body_text
            << ",\"actors_used\":" << used << ",\"peak_connections\":" << peak
            << ",\"receive_limit\":" << receive_limit
            << ",\"peak_live_receives\":" << peak_live_receives
            << ",\"mailbox_retries\":" << mailbox_retries << ",\"bad_frames\":" << bad_frames
            << ",\"transport_errors\":" << errors << ",\"queue_mean_ms\":" << queue_ns / denominator
            << ",\"actor_mean_ms\":" << actor_ns / denominator << ",\"completion_mean_ms\":" << completion_ns / denominator
            << ",\"server_mean_ms\":" << exchange_ns / denominator << "}" << std::endl;
        return 0;
#endif
    }
};
unsigned number(const char* text, unsigned maximum) {
    std::string s(text); std::size_t consumed = 0; auto n = std::stoul(s, &consumed);
    if (consumed != s.size() || n > maximum) throw std::invalid_argument("invalid numeric argument");
    return static_cast<unsigned>(n);
}
CarrierProfile carrier_profile_from_environment(unsigned control) {
    CarrierProfile profile{control, 0, 0, {}};
    const auto* control_env = std::getenv("ATTO_CONTROL_CARRIERS");
    const auto* shared_env = std::getenv("ATTO_SHARED_CARRIERS");
    const auto* isolated_env = std::getenv("ATTO_ISOLATED_CARRIERS");
    const auto* receipt = std::getenv("ATTO_SCHEDULER_RECEIPT");
    if (!control_env && !shared_env && !isolated_env && !receipt) return profile;
    if (!control_env || !shared_env || !isolated_env || std::getenv("ATTO_ROOT_CARRIERS"))
        throw std::invalid_argument("split carrier profile requires the three carrier counts without ATTO_ROOT_CARRIERS");
    if (number(control_env, 64) != control)
        throw std::invalid_argument("positional CARRIERS must equal ATTO_CONTROL_CARRIERS");
    profile.shared = number(shared_env, 64);
    profile.isolated = number(isolated_env, 64);
    if (!profile.shared || !profile.isolated)
        throw std::invalid_argument("split carrier profile requires positive counts");
    if (control + profile.shared + profile.isolated > 64)
        throw std::invalid_argument("split carrier profile exceeds aggregate carrier quota of 64");
    if (receipt) {
        if (*receipt != '/') throw std::invalid_argument("ATTO_SCHEDULER_RECEIPT must be an absolute path");
        profile.receipt = receipt;
    }
    return profile;
}
} // namespace
#if defined(ORES_NATIVE_HTTP_SOURCE_ROOT)
namespace {
Server* root_server() {
    auto* context = current_source_root;
    if (!context) return nullptr;
    auto* server = static_cast<Server*>(context->owner);
    context->client_fault = false;
    return server && server->source_root_authorized() ? server : nullptr;
}
bool root_text(OresSourceStringHandleV1 handle, std::string_view& value) {
    const char* bytes = nullptr;
    std::size_t size = 0;
    if (!ores_string_region_view(handle, &bytes, &size)) return false;
    value = std::string_view(bytes ? bytes : "", size);
    return true;
}
int32_t root_put_text(std::string_view text, OresSourceStringHandleV1* out) {
    if (!out) return ORES_HTTP_DENIED;
    const auto handle = ores_string_region_owned_copy(text.data(), text.size());
    if (!handle) return ORES_HTTP_DENIED;
    *out = handle;
    return ORES_HTTP_OK;
}
int32_t root_put_int(std::int64_t value, std::int64_t* out) {
    if (!out) return ORES_HTTP_DENIED;
    *out = value;
    return ORES_HTTP_OK;
}
Connection* root_exchange(OresSourceHttpHandleV1 handle, bool writable = false) {
    auto* server = root_server();
    return server ? server->source_exchange(handle, writable) : nullptr;
}
std::string_view find_field(const NativeHttpResponseHeaders& fields, std::string_view name, std::size_t index = 0) {
    for (const auto& [key, value] : fields) if (key == name && !index--) return value;
    return {};
}
bool root_valid_header(std::string_view name, std::string_view value) {
    if (name.empty() || name.size() > 128 || value.size() > 4096) return false;
    constexpr std::string_view token = "!#$%&'*+-.^_`|~0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    for (unsigned char c : name) if (token.find(c) == std::string_view::npos) return false;
    for (unsigned char c : value) if ((c < 32 && c != '\t') || c == 127) return false;
    return true;
}
}
extern "C" int32_t ores_source_http_client_configure_pool(int64_t origin, int64_t connections, int64_t waiters,
        int64_t idle, int64_t age, int64_t timeout, int64_t* code, int64_t* message) {
    auto* server = root_server();
    std::string_view text;
    if (!server || !root_text(origin,text) || !code || !message) return ORES_HTTP_DENIED;
    http_client::Error error{http_client::ErrorKind::resource, "invalid HTTP pool configuration"};
    if (connections >= 0 && waiters >= 0 && idle >= 0 && age >= 0 && timeout >= 0 &&
        server->source_client_configure(text, {static_cast<uint64_t>(connections), static_cast<uint64_t>(waiters),
            static_cast<uint64_t>(idle), static_cast<uint64_t>(age), static_cast<uint64_t>(timeout)}, error)) return ORES_HTTP_OK;
    *code = static_cast<int64_t>(error.kind);
    return root_put_text(error.message, message) == ORES_HTTP_OK ? ORES_HTTP_THROW : ORES_HTTP_DENIED;
}
extern "C" int ores_source_http_root_is_current(void) { return root_server() != nullptr; }
extern "C" int32_t ores_source_http_root_parent_storage(OresSourceHttpRootContextV1* ctx, uint64_t bytes, uint64_t alignment, void** out) {
    auto* server = root_server();
    return server ? server->root_parent_storage(ctx, bytes, alignment, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_storage(OresSourceHttpRootContextV1* ctx, uint64_t bytes, uint64_t alignment, void** out) {
    if (!root_server() || ctx != current_source_root || !out || !bytes || bytes > 64u * 1024 * 1024
            || alignment < sizeof(void*) || alignment > 4096 || (alignment & (alignment - 1))) return ORES_HTTP_DENIED;
    if (!ctx->storage) {
        if (ctx->retiring || posix_memalign(&ctx->storage, alignment, bytes)) return ORES_HTTP_DENIED;
        std::memset(ctx->storage, 0, bytes);
        ctx->storage_size = bytes;
        ctx->storage_alignment = alignment;
    }
    if (ctx->storage_size != bytes || ctx->storage_alignment != alignment) return ORES_HTTP_DENIED;
    *out = ctx->storage;
    return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_root_set_exit_code(int64_t code) {
    if (!root_server()) return ORES_HTTP_DENIED;
    auto& ctx = *current_source_root;
    if (ctx.lane_index || ctx.retiring || ctx.exit_code_set || ctx.staged != RootAwait::none) return ORES_HTTP_DENIED;
    // Match the ordinary native process entry's observable POSIX exit status.
    ctx.exit_code = static_cast<int>(static_cast<uint64_t>(code) & UINT64_C(255));
    ctx.exit_code_set = true;
    return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_root_request_begin(OresSourceHttpRootContextV1* ctx) {
    auto* server = root_server();
    return server && ctx == current_source_root ? server->source_request_begin() : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_request_end(OresSourceHttpRootContextV1* ctx) {
    auto* server = root_server();
    return server && ctx == current_source_root ? server->source_request_end() : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_listen(OresSourceStringHandleV1 host, int64_t port, int64_t backlog,
    int64_t max_body_bytes, int64_t timeout_ms, OresSourceHttpHandleV1* out) {
    auto* server = root_server();
    std::string_view name;
    return server && root_text(host, name) ? server->source_listen(name, port, backlog, max_body_bytes, timeout_ms, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_listen_proxy(OresSourceStringHandleV1 host, int64_t port, int64_t backlog,
    int64_t max_body_bytes, int64_t timeout_ms, OresSourceHttpHandleV1* out) {
    auto* server = root_server();
    std::string_view name;
    return server && root_text(host, name) ? server->source_listen(name, port, backlog, max_body_bytes, timeout_ms, out, true) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_server_port(OresSourceHttpHandleV1 handle, int64_t* out) {
    auto* server = root_server();
    return server && server->root_server_matches(handle) ? root_put_int(server->source_port(), out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_server_active(OresSourceHttpHandleV1 handle, int64_t* out) {
    auto* server = root_server();
    return server && server->root_server_matches(handle) ? root_put_int(server->source_active(), out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_server_accepted(OresSourceHttpHandleV1 handle, int64_t* out) {
    auto* server = root_server();
    return server && server->root_server_matches(handle) ? root_put_int(server->source_accepted(), out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_server_completed(OresSourceHttpHandleV1 handle, int64_t* out) {
    auto* server = root_server();
    return server && server->root_server_matches(handle) ? root_put_int(server->source_completed(), out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_server_rejected(OresSourceHttpHandleV1 handle, int64_t* out) {
    auto* server = root_server();
    return server && server->root_server_matches(handle) ? root_put_int(server->source_rejected(), out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_server_peak_active(OresSourceHttpHandleV1 handle, int64_t* out) {
    auto* server = root_server();
    return server && server->root_server_matches(handle) ? root_put_int(server->source_peak_active(), out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_server_accept(OresSourceHttpHandleV1 handle, int64_t pc) {
    auto* server = root_server();
    return server ? server->source_accept(handle, pc) : ORES_HTTP_AWAIT_DENIED;
}
extern "C" int32_t ores_source_http_accept_result(OresSourceHttpHandleV1 handle, OresSourceHttpHandleV1* out) {
    auto* server = root_server();
    return server ? server->source_accept_result(handle, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_server_shutdown(OresSourceHttpHandleV1 handle, int64_t timeout, int64_t pc) {
    auto* server = root_server();
    return server ? server->source_shutdown(handle, timeout, pc) : ORES_HTTP_AWAIT_DENIED;
}
extern "C" int32_t ores_source_http_shutdown_result(OresSourceHttpHandleV1 handle) {
    auto* server = root_server();
    return server && server->root_server_matches(handle) && server->source_shutdown_done() ? ORES_HTTP_OK : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_server_shutdown_future(OresSourceHttpHandleV1 handle, int64_t timeout, OresSourceHttpHandleV1* out) {
    auto* server = root_server();
    return server ? server->source_shutdown_future(handle, timeout, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_server_serve(OresSourceHttpHandleV1 handle, int64_t receiver, int64_t lanes,
        OresSourceHttpServeStepV1 step, OresSourceHttpServeRetireV1 retire, OresSourceHttpHandleV1* out) {
    auto* server = root_server();
    return server ? server->source_serve(handle, receiver, lanes, step, retire, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_handler(OresSourceStringHandleV1 name, OresSourceHttpHandleV1* out) {
    auto* server = root_server();
    std::string_view value;
    return server && root_text(name, value) ? server->source_handler(value, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_handler_pooled(OresSourceHttpHandleV1 handle, int64_t pool_size, OresSourceHttpHandleV1* out) {
    auto* server = root_server();
    auto* handler = server ? server->find_handler(handle) : nullptr;
    if (!handler || !out || !handler->slots.empty() || handler->pool_size) return ORES_HTTP_DENIED;
    if (pool_size <= 0 || pool_size > 1024 || handler->descriptor->terminal) return ORES_HTTP_THROW;
    handler->pool_size = static_cast<std::size_t>(pool_size);
    handler->handle = server->new_handle();
    *out = handler->handle;
    return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_handler_isolated(OresSourceHttpHandleV1 handle, int64_t* out) {
    auto* server = root_server();
    auto* handler = server ? server->find_handler(handle) : nullptr;
    return handler ? root_put_int(handler->descriptor->execution_domain == ORES_SOURCE_HTTP_ISOLATED, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_handler_created(OresSourceHttpHandleV1 handle, int64_t* out) {
    auto* server = root_server();
    auto* handler = server ? server->find_handler(handle) : nullptr;
    return handler ? root_put_int(handler->created, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_handler_reused(OresSourceHttpHandleV1 handle, int64_t* out) {
    auto* server = root_server();
    auto* handler = server ? server->find_handler(handle) : nullptr;
    return handler ? root_put_int(handler->reused, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_handler_dispatch(OresSourceHttpHandleV1 handle, OresSourceHttpHandleV1 exchange) {
    auto* server = root_server();
    auto* handler = server ? server->find_handler(handle) : nullptr;
    return handler ? server->source_dispatch(*handler, exchange) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_exchange_method(OresSourceHttpHandleV1 handle, OresSourceStringHandleV1* out) {
    auto* c = root_exchange(handle);
    return c ? root_put_text(std::string_view(c->input).substr(0, c->request.method_size), out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_exchange_target(OresSourceHttpHandleV1 handle, OresSourceStringHandleV1* out) {
    auto* c = root_exchange(handle);
    return c ? root_put_text(std::string_view(c->input).substr(c->request.method_size + 1, c->request.target_end - c->request.method_size - 1), out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_exchange_operation_id(OresSourceHttpHandleV1 handle, OresSourceStringHandleV1* out) {
    auto* c = root_exchange(handle); return c ? root_put_text(c->metadata.operation_id, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_exchange_pipeline_id(OresSourceHttpHandleV1 handle, int64_t* out) {
    auto* c = root_exchange(handle); return c ? root_put_int(c->metadata.pipeline_id, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_exchange_contract_id(OresSourceHttpHandleV1 handle, int64_t* out) {
    auto* c = root_exchange(handle); return c ? root_put_int(c->metadata.contract_id, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_exchange_path_size(OresSourceHttpHandleV1 handle, int64_t* out) {
    auto* c = root_exchange(handle); return c ? root_put_int(c->metadata.path.size(), out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_exchange_path_at(OresSourceHttpHandleV1 handle, int64_t index, OresSourceStringHandleV1* out) {
    auto* c = root_exchange(handle);
    if (!c || index < 0 || static_cast<std::size_t>(index) >= c->metadata.path.size()) return ORES_HTTP_THROW;
    return root_put_text(c->metadata.path[static_cast<std::size_t>(index)], out);
}
extern "C" int32_t ores_source_http_root_exchange_can_respond(OresSourceHttpHandleV1 handle, int64_t* out) {
    auto* server = root_server();
    if (!server || !handle || current_source_root->exchange_handle != handle) return ORES_HTTP_DENIED;
    return root_put_int(server->root_can_respond(handle), out);
}
extern "C" int32_t ores_source_http_root_exchange_param_at(OresSourceHttpHandleV1 handle, OresSourceStringHandleV1 name, int64_t index, OresSourceStringHandleV1* out) {
    auto* c = root_exchange(handle); std::string_view key;
    if (!c || index < 0 || !root_text(name, key)) return ORES_HTTP_DENIED;
    return root_put_text(find_field(c->metadata.params, key, static_cast<std::size_t>(index)), out);
}
extern "C" int32_t ores_source_http_root_exchange_param(OresSourceHttpHandleV1 handle, OresSourceStringHandleV1 name, OresSourceStringHandleV1* out) {
    return ores_source_http_root_exchange_param_at(handle, name, 0, out);
}
extern "C" int32_t ores_source_http_root_exchange_param_size(OresSourceHttpHandleV1 handle, OresSourceStringHandleV1 name, int64_t* out) {
    auto* c = root_exchange(handle); std::string_view key;
    if (!c || !root_text(name, key)) return ORES_HTTP_DENIED;
    return root_put_int(std::count_if(c->metadata.params.begin(), c->metadata.params.end(), [&](const auto& field) { return field.first == key; }), out);
}
extern "C" int32_t ores_source_http_root_exchange_query(OresSourceHttpHandleV1 handle, OresSourceStringHandleV1 name, OresSourceStringHandleV1* out) {
    auto* c = root_exchange(handle); std::string_view key;
    return c && root_text(name, key) ? root_put_text(find_field(c->metadata.query, key), out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_exchange_header(OresSourceHttpHandleV1 handle, OresSourceStringHandleV1 name, OresSourceStringHandleV1* out) {
    auto* c = root_exchange(handle); std::string_view key;
    return c && root_text(name, key) ? root_put_text(find_field(c->metadata.headers, lower(std::string(key))), out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_exchange_cookie(OresSourceHttpHandleV1 handle, OresSourceStringHandleV1 name, OresSourceStringHandleV1* out) {
    auto* c = root_exchange(handle); std::string_view key;
    if (!c || !root_text(name, key)) return ORES_HTTP_DENIED;
    auto cookies = find_field(c->metadata.headers, "cookie");
    while (!cookies.empty()) {
        const auto next = cookies.find(';');
        const auto item = trim(cookies.substr(0, next));
        const auto eq = item.find('=');
        if (eq != std::string_view::npos && trim(item.substr(0, eq)) == key) return root_put_text(trim(item.substr(eq + 1)), out);
        if (next == std::string_view::npos) break;
        cookies.remove_prefix(next + 1);
    }
    return root_put_text({}, out);
}
extern "C" int32_t ores_source_http_root_exchange_request_id(OresSourceHttpHandleV1 handle, OresSourceStringHandleV1* out) {
    auto* c = root_exchange(handle); return c ? root_put_text(c->metadata.request_id, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_exchange_server_timing(OresSourceHttpHandleV1 handle, OresSourceStringHandleV1* out) {
    auto* c = root_exchange(handle); return c ? root_put_text(c->metadata.server_timing, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_exchange_admitted_ns(OresSourceHttpHandleV1 handle, int64_t* out) {
    auto* c = root_exchange(handle); return c ? root_put_int(c->metadata.admitted_ns, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_exchange_move_to_claim_ns(OresSourceHttpHandleV1 handle, int64_t* out) {
    auto* c = root_exchange(handle); return c ? root_put_int(c->metadata.move_to_claim_ns, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_exchange_http_queued_ns(OresSourceHttpHandleV1 handle, int64_t* out) {
    auto* c = root_exchange(handle); return c ? root_put_int(c->metadata.http_queued_ns, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_exchange_accept_ready_ns(OresSourceHttpHandleV1 handle, int64_t* out) {
    auto* c = root_exchange(handle); return c ? root_put_int(c->metadata.accept_ready_ns, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_exchange_set_route(OresSourceHttpHandleV1 handle, OresSourceStringHandleV1 operation, int64_t pipeline, int64_t contract) {
    auto* c = root_exchange(handle, true); std::string_view text;
    if (!c || !root_text(operation, text)) return ORES_HTTP_DENIED;
    if (text.size() > 256) return ORES_HTTP_THROW;
    c->metadata.operation_id = text; c->metadata.pipeline_id = pipeline; c->metadata.contract_id = contract;
    return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_root_exchange_add_param(OresSourceHttpHandleV1 handle, OresSourceStringHandleV1 name, OresSourceStringHandleV1 value) {
    auto* c = root_exchange(handle, true); std::string_view key, text;
    if (!c || !root_text(name, key) || !root_text(value, text)) return ORES_HTTP_DENIED;
    if (c->metadata.params.size() >= 256 || key.empty()) return ORES_HTTP_THROW;
    c->metadata.params.emplace_back(key, text); return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_root_exchange_set_header(OresSourceHttpHandleV1 handle, OresSourceStringHandleV1 name, OresSourceStringHandleV1 value) {
    auto* c = root_exchange(handle, true); std::string_view key, text;
    if (!c || !root_text(name, key) || !root_text(value, text)) return ORES_HTTP_DENIED;
    if (!root_valid_header(key, text)) return ORES_HTTP_THROW;
    const auto lower_key = lower(std::string(key));
    constexpr std::array<std::string_view, 8> transport{"connection", "content-length", "keep-alive", "proxy-connection", "te", "trailer", "transfer-encoding", "upgrade"};
    if (std::find(transport.begin(), transport.end(), lower_key) != transport.end()) return ORES_HTTP_THROW;
    for (auto& [field, prior] : c->response_headers) if (field == lower_key) { prior = text; return ORES_HTTP_OK; }
    if (c->response_headers.size() >= 64) return ORES_HTTP_THROW;
    c->response_headers.emplace_back(lower_key, text); return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_root_exchange_respond(OresSourceHttpHandleV1 handle, int64_t status,
    OresSourceStringHandleV1 content_type, OresSourceStringHandleV1 body, OresSourceHttpHandleV1* out) {
    auto* server = root_server(); std::string_view type, text;
    if (!server || !server->root_can_respond(handle) || !out || current_source_root->response_future
            || !root_text(content_type, type) || !root_text(body, text)) return ORES_HTTP_DENIED;
    if (status < 200 || status > 599 || !root_valid_header("content-type", type) || text.size() > 64u * 1024 * 1024) return ORES_HTTP_THROW;
    current_source_root->response_future = server->new_handle();
    current_source_root->future_kind = RootFuture::response;
    *out = current_source_root->response_future;
    server->respond_root(static_cast<int>(status), type, text);
    return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_root_future_await(OresSourceHttpHandleV1 future, int64_t pc) {
    auto* server = root_server();
    if (!server || !future || current_source_root->response_future != future) return ORES_HTTP_AWAIT_DENIED;
    RootAwait kind = RootAwait::none;
    switch (current_source_root->future_kind) {
    case RootFuture::response: if (!server->source_response_done()) kind = RootAwait::response; break;
    case RootFuture::serve: if (!server->source_serve_done()) kind = RootAwait::serve; break;
    case RootFuture::shutdown: if (!server->source_shutdown_done()) kind = RootAwait::shutdown; break;
    case RootFuture::text: case RootFuture::bytes: break;
    default: return ORES_HTTP_AWAIT_DENIED;
    }
    if (kind == RootAwait::none) return ORES_HTTP_AWAIT_READY;
    return server->stage_root_wait(kind, pc) ? ORES_HTTP_AWAIT_PARKED : ORES_HTTP_AWAIT_DENIED;
}
extern "C" int32_t ores_source_http_root_future_take_void(OresSourceHttpHandleV1 future) {
    auto* server = root_server();
    if (!server || !future || current_source_root->response_future != future) return ORES_HTTP_DENIED;
    bool success;
    switch (current_source_root->future_kind) {
    case RootFuture::response:
        if (!server->source_response_done()) return ORES_HTTP_DENIED;
        success = server->source_response_outcome() == ORES_NATIVE_WAKE_READY;
        current_source_root->client_fault = !success;
        break;
    case RootFuture::serve:
        if (!server->source_serve_done()) return ORES_HTTP_DENIED;
        success = server->source_serve_success();
        break;
    case RootFuture::shutdown:
        if (!server->source_shutdown_done()) return ORES_HTTP_DENIED;
        success = true;
        break;
    default: return ORES_HTTP_DENIED;
    }
    current_source_root->response_future = 0; current_source_root->future_kind = RootFuture::none; current_source_root->future_bytes.clear();
    return success ? ORES_HTTP_OK : ORES_HTTP_THROW;
}
extern "C" int32_t ores_source_http_root_future_discard(OresSourceHttpHandleV1 future) {
    if (!root_server() || !future || current_source_root->response_future != future) return ORES_HTTP_DENIED;
    current_source_root->response_future = 0; current_source_root->future_kind = RootFuture::none; current_source_root->future_bytes.clear(); return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_root_exchange_abort(OresSourceHttpHandleV1 handle) {
    auto* server = root_server();
    if (!server || !root_exchange(handle)) return ORES_HTTP_DENIED;
    server->abort_root(); return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_root_exchange_body_text(OresSourceHttpHandleV1 handle, OresSourceHttpHandleV1* out) {
    auto* server = root_server(); auto* c = root_exchange(handle, true);
    if (!server || !c || !out || current_source_root->response_future || current_source_root->body_offset) return ORES_HTTP_DENIED;
    auto body = std::string_view(c->input).substr(c->request.body_offset, c->request.body_size);
    if (!ores_source_actor_string_valid_utf8(body.data(), body.size())) {
        current_source_root->client_fault = true;
        return ORES_HTTP_THROW;
    }
    current_source_root->body_offset = body.size();
    current_source_root->future_bytes = body;
    current_source_root->response_future = server->new_handle();
    current_source_root->future_kind = RootFuture::text;
    *out = current_source_root->response_future; return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_root_exchange_read_chunk(OresSourceHttpHandleV1 handle, int64_t limit, OresSourceHttpHandleV1* out) {
    auto* server = root_server(); auto* c = root_exchange(handle);
    if (!server || !c || !out || current_source_root->response_future || limit <= 0) return ORES_HTTP_DENIED;
    auto body = std::string_view(c->input).substr(c->request.body_offset + current_source_root->body_offset,
        std::min(c->request.body_size - current_source_root->body_offset, static_cast<std::size_t>(limit)));
    current_source_root->body_offset += body.size();
    current_source_root->future_bytes = body;
    current_source_root->response_future = server->new_handle();
    current_source_root->future_kind = RootFuture::bytes;
    *out = current_source_root->response_future; return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_root_future_take_string(OresSourceHttpHandleV1 future, OresSourceStringHandleV1* out) {
    if (!root_server() || !future || current_source_root->response_future != future || current_source_root->future_kind != RootFuture::text) return ORES_HTTP_DENIED;
    auto status = root_put_text(current_source_root->future_bytes, out);
    if (status == ORES_HTTP_OK) ores_source_http_root_future_discard(future);
    return status;
}
extern "C" int32_t ores_source_http_root_future_byte_count(OresSourceHttpHandleV1 future, uint64_t* out) {
    if (!root_server() || !out || !future || current_source_root->response_future != future || current_source_root->future_kind != RootFuture::bytes) return ORES_HTTP_DENIED;
    *out = current_source_root->future_bytes.size(); return ORES_HTTP_OK;
}
extern "C" int32_t ores_source_http_root_future_take_bytes(OresSourceHttpHandleV1 future, uint8_t* destination, uint64_t capacity, uint64_t* out) {
    uint64_t length;
    if (ores_source_http_root_future_byte_count(future, &length) != ORES_HTTP_OK || !out || capacity < length || (!destination && length)) return ORES_HTTP_DENIED;
    if (length) std::memcpy(destination, current_source_root->future_bytes.data(), length);
    *out = length; return ores_source_http_root_future_discard(future);
}
extern "C" int32_t ores_source_http_root_exchange_start(OresSourceHttpHandleV1 handle, int64_t status,
        OresSourceStringHandleV1 content_type, OresSourceHttpHandleV1* out) {
    auto* server = root_server(); std::string_view type;
    if (!server || !root_text(content_type, type)) return ORES_HTTP_DENIED;
    if (status < 200 || status > 599 || status == 204 || status == 205 || status == 304
            || type.empty() || !root_valid_header("content-type", type)) return ORES_HTTP_THROW;
    return server->source_stream(handle, NativeHttpWireAction::stream_start, static_cast<int>(status), type, {}, out);
}
extern "C" int32_t ores_source_http_root_exchange_write_bytes(OresSourceHttpHandleV1 handle, const uint8_t* bytes, uint64_t size, OresSourceHttpHandleV1* out) {
    auto* server = root_server();
    if (!server || (!bytes && size)) return ORES_HTTP_DENIED;
    if (size > 1024 * 1024) return ORES_HTTP_THROW;
    return server->source_stream(handle, NativeHttpWireAction::stream_chunk, 0, {},
        std::string_view(bytes ? reinterpret_cast<const char*>(bytes) : "", static_cast<std::size_t>(size)), out);
}
extern "C" int32_t ores_source_http_root_exchange_write_text(OresSourceHttpHandleV1 handle, OresSourceStringHandleV1 value, OresSourceHttpHandleV1* out) {
    auto* server = root_server(); std::string_view text;
    if (!server || !root_text(value, text)) return ORES_HTTP_DENIED;
    if (text.size() > 1024 * 1024) return ORES_HTTP_THROW;
    return server->source_stream(handle, NativeHttpWireAction::stream_chunk, 0, {}, text, out);
}
extern "C" int32_t ores_source_http_root_exchange_finish(OresSourceHttpHandleV1 handle, OresSourceHttpHandleV1* out) {
    auto* server = root_server();
    return server ? server->source_stream(handle, NativeHttpWireAction::stream_finish, 0, {}, {}, out) : ORES_HTTP_DENIED;
}
extern "C" int32_t ores_source_http_root_println(OresSourceStringHandleV1 value, int64_t pc) {
    auto* server = root_server(); std::string_view text;
    return server && root_text(value, text) ? server->source_println(text, pc) : ORES_HTTP_AWAIT_DENIED;
}
extern "C" int32_t ores_source_http_root_log(OresSourceStringHandleV1 value, int64_t pc) {
    auto* server = root_server(); std::string_view text;
    return server && root_text(value, text) ? server->source_println(text, pc, 2) : ORES_HTTP_AWAIT_DENIED;
}
extern "C" int32_t ores_source_http_root_println_result(void) {
    if (!root_server() || !current_source_root->output_channel || current_source_root->resumed != RootAwait::output) return ORES_HTTP_DENIED;
    current_source_root->output_channel = 0;
    current_source_root->output.clear();
    return ORES_HTTP_OK;
}
#endif
int main(int argc, char** argv) {
    try {
        if (argc < 4) throw std::invalid_argument("usage: native-http-server PORT ACTORS CARRIERS [network grants]");
        auto port = number(argv[1], 65535), actors = number(argv[2], 1024), carriers = number(argv[3], 64);
        if (!actors || !carriers) throw std::invalid_argument("actors/carriers must be positive");
        sigset_t shutdown_signals;
        sigemptyset(&shutdown_signals);
        sigaddset(&shutdown_signals, SIGTERM); sigaddset(&shutdown_signals, SIGINT);
        require(::pthread_sigmask(SIG_BLOCK, &shutdown_signals, nullptr) == 0);
        std::vector<http_client::Endpoint> connect_grants;
        std::set<unsigned> listen_grants;
#if defined(ATTO_HTTP_ACTOR_UPGRADE)
        int actor_control = -1;
        std::string actor_control_socket, actor_control_service;
#endif
        for (int i = 4; i < argc; ++i) {
            std::string_view arg(argv[i]);
#if defined(ATTO_HTTP_ACTOR_UPGRADE)
            if (arg == "--actor-control-fd" && i + 1 < argc) {
                actor_control = static_cast<int>(number(argv[++i], 65535));
                if (actor_control < 3) throw std::invalid_argument("invalid actor control descriptor");
                continue;
            }
            // Written as `--name VALUE` or `--name=VALUE`.
            bool taken = false;
            for (auto [name, value] : {std::pair{std::string_view("--actor-control-socket"), &actor_control_socket},
                                       std::pair{std::string_view("--actor-control-service"), &actor_control_service}}) {
                if (arg == name && i + 1 < argc) *value = argv[++i];
                else if (arg.size() > name.size() && arg.substr(0, name.size()) == name && arg[name.size()] == '=') *value = arg.substr(name.size() + 1);
                else continue;
                if (value->empty()) throw std::invalid_argument("empty actor control option");
                taken = true;
                break;
            }
            if (taken) continue;
#endif
            constexpr std::string_view connect = "--allow-net-connect=", listen = "--allow-net-listen=", legacy = "--allow-net=";
            if (arg.substr(0, connect.size()) == connect) {
                auto endpoint = http_client::numeric_endpoint(arg.substr(connect.size()));
                if (!endpoint) throw std::invalid_argument("invalid network connect grant");
                connect_grants.push_back(*endpoint);
            } else if (arg.substr(0, listen.size()) == listen || arg.substr(0, legacy.size()) == legacy) {
                auto endpoint = arg.substr(arg.substr(0, listen.size()) == listen ? listen.size() : legacy.size());
                constexpr std::string_view loopback = "127.0.0.1:";
                if (endpoint.substr(0, loopback.size()) != loopback) throw std::invalid_argument("invalid network listen grant");
                listen_grants.insert(number(std::string(endpoint.substr(loopback.size())).c_str(), 65535));
            } else throw std::invalid_argument("unknown network permission option");
        }
#if defined(ATTO_HTTP_ACTOR_UPGRADE)
        if ((actor_control >= 0) + !actor_control_socket.empty() + !actor_control_service.empty() > 1)
            throw std::invalid_argument("use one of --actor-control-fd, --actor-control-socket and --actor-control-service");
#endif
        auto server = std::make_unique<Server>(port, actors, carrier_profile_from_environment(carriers),
            connect_grants, std::move(listen_grants));
#if defined(ATTO_HTTP_ACTOR_UPGRADE)
        if (actor_control >= 0) server->serve_operator(actor_control);
        if (!actor_control_socket.empty() || !actor_control_service.empty())
            server->serve_deploys(actor_control_socket, actor_control_service);
#endif
        return server->run(shutdown_signals);
    } catch (const std::exception& e) { std::cerr << e.what() << std::endl; return 1; }
}
